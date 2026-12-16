// Prospero Receiver App 0.4 - the picture on the PS5's screen.
// SPDX-License-Identifier: GPL-3.0-or-later
// The VideoOut set-up and the tiled frame layout follow examples/common/demo_renderer.cpp of
// this tree (Copyright (C) 2026 BlackBearReloaded, GPL-3.0-or-later).
//
// viz.c draws a 1920x1080 frame into ordinary memory, in five vertical strips on five threads
// (0.8: the tiny planet costs more to draw than the flat city did, so five, not four);
// here the frame is copied into the console's frame buffer and shown, about 30 times a second.
// A file /data/prospero-sender/viz-off.conf turns the picture off (the screen stays black).
//
// 0.34: the controller is read here too, once a frame on the picture's own thread, for Datapede
// (the game in the picture: viz.c, datapede.inc). See "the controller" below for how it is loaded
// so that it can't cost the receiver anything. A file /data/prospero-sender/datapede-off.conf turns
// the game off: the controller is then never loaded or read.
#include "viz.h"

#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <atomic>
#define VIZ_APP_VERSION "0.57"      /* as APP_VERSION in main.cpp: the export's first line */
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

extern "C"
{
    void viz_start(void);
    void viz_note_file(const char *path, uint64_t size);
    void viz_note_written(const char *path, uint64_t total, uint64_t bytes);
    void receiver_viz_counters(uint64_t *written, int *connections);
    int receiver_viz_links(char *lines, int max, int size);
    int log_export_run(const char *version, char *out_path, size_t out_size);    /* log_export.c, 0.51 */
    void app_memory_stats(uint64_t *direct_now, uint64_t *mapped_now, uint64_t *peak, uint64_t *failed);

    size_t sceKernelGetDirectMemorySize();
    int sceKernelAllocateDirectMemory(int64_t search_start, int64_t search_end, size_t length, size_t alignment,
                                      int memory_type, int64_t *physical_address);
    int sceKernelMapDirectMemory(void **address, size_t length, int protection, int flags, int64_t physical_address,
                                 size_t alignment);
    int sceKernelUsleep(uint32_t microseconds);
    int sceSystemServiceHideSplashScreen();
    int sceVideoOutOpen(int32_t user_id, int32_t bus_type, int32_t index, const void *param);
    int sceVideoOutSetFlipRate(int32_t handle, int32_t rate);
    int sceVideoOutSubmitFlip(int32_t handle, int32_t buffer_index, uint32_t flip_mode, int64_t flip_argument);
    int sceVideoOutWaitVblank(int32_t handle);

    // 0.39: pad + user service, linked directly (not dlopen — the sandbox blocks dlopen)
    int sceUserServiceInitialize(const void *params);
    int sceUserServiceGetInitialUser(int32_t *userId);
    int scePadInit(void);
    int scePadOpen(int32_t userId, int32_t type, int32_t index, const void *param);
    int scePadReadState(int32_t handle, void *data);

    // 0.40: audio stems
    #include "audio_stems.h"
}

namespace
{
constexpr size_t frame_bytes = 0x1000000;
constexpr size_t memory_bytes = frame_bytes * 2;
constexpr size_t memory_alignment = 0x200000;
constexpr int memory_type_wc_garlic = 3;
constexpr int map_protection = 0x33;
constexpr uint64_t pixel_format_rgba8_srgb = UINT64_C(0x8000000022000000);
constexpr int strips = 5;
constexpr int strip_edge[strips + 1] = {0, 384, 768, 1152, 1536, 1920}; // whole 128-pixel tiles each
constexpr float cache_max_mb = 10000.0f;

struct VideoBuffer
{
    void *data;
    void *metadata;
    void *reserved0;
    void *reserved1;
};

struct VideoAttribute
{
    uint8_t reserved[80];
};

extern "C" void sceVideoOutSetBufferAttribute2(VideoAttribute *attribute, uint64_t pixel_format, uint32_t tiling_mode,
                                               uint32_t width, uint32_t height, uint64_t option, uint32_t dcc_control,
                                               uint64_t dcc_clear_color);
extern "C" int sceVideoOutRegisterBuffers2(int32_t handle, int32_t set_index, int32_t buffer_index_start,
                                           VideoBuffer *buffers, int32_t buffer_count, VideoAttribute *attribute,
                                           int32_t category, void *option);

void say(const char *format, ...) __attribute__((format(printf, 1, 2)));
void say(const char *format, ...)
{
    char line[300];
    va_list args;
    va_start(args, format);
    int length = vsnprintf(line, sizeof(line) - 1, format, args);
    va_end(args);
    if (length < 0)
        return;
    if (length > (int)sizeof(line) - 2)
        length = (int)sizeof(line) - 2;
    line[length++] = '\n';
    int fd = open("/data/prospero-sender/receiver-app-report.txt", O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd < 0)
        return;
    if (write(fd, line, (size_t)length) == length)
        fsync(fd);
    close(fd);
}

double seconds()
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (double)now.tv_sec + (double)now.tv_nsec / 1e9;
}

// Where a pixel of a 128x128 tile lies in the frame buffer (the console's layout), and the other
// way round: tile_pixel[n] is the pixel (y << 8 | x) stored n-th, so a tile is written in the
// order its memory runs.
uint32_t tiled_offset(unsigned x, unsigned y)
{
    return ((y << 4) & 0x70U) ^ ((y << 5) & 0xf00U) ^ ((y << 9) & 0x1000U) ^ ((y << 8) & 0x4000U) ^ ((x << 2) & 0xcU) ^
           ((x << 5) & 0x380U) ^ ((x << 4) & 0x400U) ^ ((x << 6) & 0x800U) ^ ((x << 9) & 0xa000U);
}
uint16_t tile_pixel[128 * 128];

void flush_range(void *address, size_t length)
{
    auto *at = static_cast<uint8_t *>(address);
    const auto *end = at + length;
    for (; at < end; at += 64)
        __asm__ volatile("clflush (%0)" : : "r"(at) : "memory");
    __asm__ volatile("mfence" ::: "memory");
}

// ---- the files the receiver opens ----
pthread_mutex_t files_lock = PTHREAD_MUTEX_INITIALIZER;
char file_names[VIZ_FILES][VIZ_NAME];
float file_sizes[VIZ_FILES];
int file_count;
uint32_t file_serial;

// Large files on their way: how much of each is written. One that becomes whole is a firework.
constexpr uint64_t firework_bytes = 100ull << 20;
struct Growing
{
    uint32_t key;       // of its path; 0: a free place
    uint64_t total, written;
};
Growing growing[96];
float bursts_due[16];   // sizes (0..1) of the files that became whole since the last frame
int bursts_count;

// ---- 0.12: how far the send is ----
// Prospero Sender Ultra 0.32 writes the send's size into the profile it writes at every send's start
// ("send_bytes = N" in receiver-profile.conf). From there to the receiver's count of bytes written is
// how far the send is: the towers' inner light, and the starburst when it is whole.
constexpr const char *profile_path = "/data/prospero-sender/receiver-profile.conf";

int64_t profile_stamp()
{
    struct stat st;
    return stat(profile_path, &st) == 0 ? (int64_t)st.st_mtim.tv_sec * 1000000000 + (int64_t)st.st_mtim.tv_nsec : 0;
}

uint64_t profile_send_bytes()
{
    uint64_t bytes = 0;
    FILE *f = fopen(profile_path, "r");
    if (!f)
        return 0;
    char line[160];
    while (fgets(line, sizeof(line), f))
    {
        unsigned long long value;
        if (sscanf(line, " send_bytes = %llu", &value) == 1)
            bytes = value;
    }
    fclose(f);
    return bytes;
}

// ---- 0.39: the controller (direct link, like Quantum Slipstream) ----
// The pad library is linked at build time via the SDK's libScePad.so stub, so the
// sandbox loads it as a dependency. No dlopen, no proxy. Same approach as QS.
// A file /data/prospero-sender/datapede-off.conf turns the game off.

constexpr const char *pad_off_path = "/data/prospero-sender/datapede-off.conf";

int pad_state;          // 0: not tried yet; 1: loaded; -1: off
int pad_handle = -1;
int pad_user = -1;
int pad_said = 0;
double pad_next_open;

void pad_load()
{
    pad_state = -1;
    if (access(pad_off_path, F_OK) == 0)
    {
        say("Datapede: off (datapede-off.conf is there)");
        return;
    }

    int ur = sceUserServiceInitialize(NULL);
    int pr = scePadInit();
    say("Datapede v4: sceUserServiceInitialize=0x%08x scePadInit=0x%08x", (unsigned)ur, (unsigned)pr);

    sceUserServiceGetInitialUser(&pad_user);
    say("Datapede v4: user=%d (0x%08x)", pad_user, (unsigned)pad_user);

    if (pad_user >= 0)
    {
        pad_handle = scePadOpen(pad_user, 0, 0, NULL);
        say("Datapede v4: scePadOpen(user=%d, type=0)=%d (0x%08x)", pad_user, pad_handle, (unsigned)pad_handle);
    }

    pad_state = 1;
}

void pad_open()
{
    if (pad_user < 0) sceUserServiceGetInitialUser(&pad_user);
    if (pad_user < 0) return;
    int result = scePadOpen(pad_user, 0, 0, NULL);
    if (result >= 0)
    {
        pad_handle = result;
        if (pad_said <= 0)
        {
            say("Datapede: controller opened (user %d, handle %d). X starts the game", pad_user, result);
            pad_said = result;
        }
    }
    else if (pad_said != -1)
    {
        say("Datapede: no controller yet (user %d, 0x%08x); retrying", pad_user, (unsigned)result);
        pad_said = -1;
    }
}

// 0.51: Triangle (outside Datapede) writes the log export; the line under the adapters says so, and where it went
std::atomic<int> export_state{0};       // 0: never, 1: running, 2: done, 3: failed
char export_path[400];
double export_done_at;
bool export_asked;                      // Triangle went down this frame (pad_read)
bool export_held;

void *export_thread(void *)
{
    char path[400];
    const int rc = log_export_run(VIZ_APP_VERSION, path, sizeof(path));
    snprintf(export_path, sizeof(export_path), "%s", path);
    say("export logs: %s%s%s", rc ? "failed: " : "written to ", rc ? strerror(rc) : path, "");
    export_state.store(rc ? 3 : 2);
    return nullptr;
}

void export_start()
{
    int idle = export_state.load();
    if (idle == 1)
        return;
    export_state.store(1);
    pthread_t t;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 256u << 10);  /* 0.55: 256 KB — log_export.c uses large static buffers */
    int rc = pthread_create(&t, &attr, export_thread, nullptr);
    pthread_attr_destroy(&attr);
    if (rc == 0)
        pthread_detach(t);
    else
        export_state.store(3);
}

viz_pad_t pad_read()
{
    viz_pad_t out{};
    if (pad_handle < 0) return out;

    alignas(16) uint8_t state[256];
    memset(state, 0, sizeof(state));
    if (scePadReadState(pad_handle, state) != 0)
        return out;

    uint32_t buttons;
    memcpy(&buttons, state, 4);
    if (!buttons && !state[4] && !state[5] && !state[6] && !state[7])
        return out;
    out.present = 1;
    auto stick = [](uint8_t value) {
        const float v = ((float)value - 128.0f) / 127.0f;
        return v > -0.12f && v < 0.12f ? 0.0f : v < -1.0f ? -1.0f : v;
    };
    out.lx = stick(state[4]), out.ly = stick(state[5]), out.rx = stick(state[6]), out.ry = stick(state[7]);
    out.l2 = (float)state[8] / 255.0f, out.r2 = (float)state[9] / 255.0f;
    if ((buttons & 0x100) && out.l2 < 0.5f) out.l2 = 1.0f;
    if ((buttons & 0x200) && out.r2 < 0.5f) out.r2 = 1.0f;
    const bool triangle = (buttons & 0x1000) != 0;
    export_asked = triangle && !export_held;
    export_held = triangle;
    out.buttons = (buttons & 0x4000 ? VIZ_PAD_CROSS : 0) | (buttons & 0x2000 ? VIZ_PAD_CIRCLE : 0) |
                  (buttons & 0x80 ? VIZ_PAD_LEFT : 0) | (buttons & 0x20 ? VIZ_PAD_RIGHT : 0) |
                  (buttons & 0x10 ? VIZ_PAD_UP : 0) | (buttons & 0x40 ? VIZ_PAD_DOWN : 0) |
                  (buttons & 0x8 ? VIZ_PAD_OPTIONS : 0) | (buttons & 0x4 ? VIZ_PAD_R3 : 0);
    return out;
}

// once a frame: sets the controller up when it is safe to, and hands viz.c what it says
void pad_frame(int64_t number, double now, int connections)
{
    if (pad_state == 0 && number > 150 && connections == 0)
        pad_load();
    if (pad_state != 1)
        return;
    if (pad_handle < 0 && now >= pad_next_open && connections == 0)
    {
        pad_next_open = now + 3.0;
        pad_open();
    }
    export_asked = false;
    const viz_pad_t pad = pad_read();
    viz_pad(&pad);
    if (export_asked && !viz_game_on())
        export_start();
}

uint32_t *frame;        // the picture, row after row
uint32_t *back_buffer;  // the console's buffer being filled
viz_input_t input;

struct Strip
{
    int index;
    int phase;
};

void *strip_thread(void *arg)
{
    const Strip *strip = static_cast<const Strip *>(arg);
    const int xa = strip_edge[strip->index], xb = strip_edge[strip->index + 1];
    if (strip->phase == 0)
    {
        viz_render(frame, &input, xa, xb);
        return nullptr;
    }
    viz_glow_add(frame, xa, xb);
    for (int tile_y = 0; tile_y < (VIZ_H + 127) / 128; tile_y++)
        for (int tile_x = xa / 128; tile_x < xb / 128; tile_x++)
        {
            uint32_t *out = back_buffer + ((size_t)(tile_y * (VIZ_W / 128) + tile_x) << 14);
            const uint32_t *in = frame + (size_t)tile_y * 128 * VIZ_W + tile_x * 128;
            const int rows = VIZ_H - tile_y * 128;      // the last row of tiles is cut by the frame's bottom
            for (int n = 0; n < 128 * 128; n++)
            {
                const int y = tile_pixel[n] >> 8, x = tile_pixel[n] & 255;
                out[n] = y < rows ? in[(size_t)y * VIZ_W + x] : 0xff000000u;
            }
        }
    return nullptr;
}

void run_strips(int phase)
{
    pthread_t threads[strips];
    Strip jobs[strips];
    bool started[strips];
    for (int i = 0; i < strips; i++)
    {
        jobs[i] = {i, phase};
        started[i] = pthread_create(&threads[i], nullptr, strip_thread, &jobs[i]) == 0;
        if (!started[i])
            strip_thread(&jobs[i]);
    }
    for (int i = 0; i < strips; i++)
        if (started[i])
            pthread_join(threads[i], nullptr);
}

void *picture_thread(void *)
{
    if (access("/data/prospero-sender/viz-off.conf", F_OK) == 0)
    {
        say("picture: off (viz-off.conf is there)");
        return nullptr;
    }
    for (unsigned y = 0; y < 128; y++)
        for (unsigned x = 0; x < 128; x++)
            tile_pixel[tiled_offset(x, y) >> 2] = (uint16_t)(y << 8 | x);

    (void)sceSystemServiceHideSplashScreen();
    const int video = sceVideoOutOpen(0xff, 0, 0, nullptr);
    if (video < 0)
    {
        say("picture: sceVideoOutOpen failed 0x%08x: no picture, the receiver runs on", (unsigned)video);
        return nullptr;
    }
    int64_t physical = 0;
    int result = sceKernelAllocateDirectMemory(0, (int64_t)sceKernelGetDirectMemorySize(), memory_bytes, memory_alignment,
                                               memory_type_wc_garlic, &physical);
    void *mapped = nullptr;
    if (result >= 0)
        result = sceKernelMapDirectMemory(&mapped, memory_bytes, map_protection, 0, physical, memory_alignment);
    frame = static_cast<uint32_t *>(malloc((size_t)VIZ_W * VIZ_H * 4));
    if (result < 0 || !mapped || !frame)
    {
        say("picture: no memory for the frame buffers (0x%08x): no picture, the receiver runs on", (unsigned)result);
        return nullptr;
    }
    memset(mapped, 0, memory_bytes);
    flush_range(mapped, memory_bytes);
    VideoBuffer buffers[2] = {{mapped, nullptr, nullptr, nullptr},
                              {static_cast<uint8_t *>(mapped) + frame_bytes, nullptr, nullptr, nullptr}};
    VideoAttribute attribute{};
    (void)sceVideoOutSetFlipRate(video, 0);
    sceVideoOutSetBufferAttribute2(&attribute, pixel_format_rgba8_srgb, 0, VIZ_W, VIZ_H, 0, 0, 0);
    result = sceVideoOutRegisterBuffers2(video, 0, 0, buffers, 2, &attribute, 0, nullptr);
    if (result < 0)
    {
        say("picture: buffer registration failed 0x%08x: no picture, the receiver runs on", (unsigned)result);
        return nullptr;
    }
    (void)sceVideoOutSubmitFlip(video, 0, 1, 1);
    (void)sceVideoOutWaitVblank(video);
    say("picture: on, 1920x1080, drawn on %d threads", strips);

    // 0.40: load audio stems from /data/homebrew/PPSA99999/music/
    {
        static const char *stem_files[STEM_COUNT] = {
            "/data/homebrew/PPSA99999/music/bass.mp3",
            "/data/homebrew/PPSA99999/music/drums.mp3",
            "/data/homebrew/PPSA99999/music/guitar.mp3",
            "/data/homebrew/PPSA99999/music/keys.mp3",
            "/data/homebrew/PPSA99999/music/other.mp3",
        };
        int loaded = 0;
        for (int s = 0; s < STEM_COUNT; s++) {
            int fd = open(stem_files[s], O_RDONLY);
            if (fd < 0) { say("audio: %s not found", stem_files[s]); continue; }
            struct stat st;
            fstat(fd, &st);
            uint8_t *data = static_cast<uint8_t *>(malloc((size_t)st.st_size));
            if (data) {
                ssize_t total = 0;
                while (total < st.st_size) {
                    ssize_t n = read(fd, data + total, (size_t)(st.st_size - total));
                    if (n <= 0) break;
                    total += n;
                }
                if (audio_load_stem(s, data, (uint32_t)total)) {
                    loaded++;
                    say("audio: stem %d loaded (%s, %lld bytes)", s, stem_files[s], (long long)total);
                } else {
                    say("audio: stem %d decode failed (%s)", s, stem_files[s]);
                }
                free(data);  // audio_load_stem makes its own copy (decoded PCM)
            }
            close(fd);
        }
        if (loaded > 0) {
            audio_start();
            say("audio: %d/%d stems, 128 BPM, playing", loaded, STEM_COUNT);
        } else {
            say("audio: no stems found in /data/homebrew/PPSA99999/music/");
        }
    }

    uint64_t last_written = 0;
    int connections = 0;
    receiver_viz_counters(&last_written, &connections);
    double last = seconds(), last_cache_mb = 0, rate = 0, written_rate = 0, spent = 0;
    int64_t send_stamp = profile_stamp();       // the profile as it was at the start: not a send
    uint64_t send_total = 0, send_base = 0;
    bool send_on = false;
    double send_idle = 0, send_waited = 0;
    int reported = 0;
    for (int64_t number = 2;; number++)
    {
        const double began = seconds();
        double dt = began - last;
        last = began;
        if (dt <= 0)
            dt = 1.0 / 30.0;

        uint64_t written, direct, in_mmap, peak, failed;
        receiver_viz_counters(&written, &connections);
        app_memory_stats(&direct, &in_mmap, &peak, &failed);
        const double cache_mb = (double)(direct + in_mmap) / 1048576.0;
        const double wrote = (double)(written - last_written) / 1048576.0 / dt;
        double arrived = wrote + (cache_mb - last_cache_mb) / dt;      // what was written, plus what the memory gained
        if (arrived < 0)
            arrived = 0;
        last_written = written;
        last_cache_mb = cache_mb;
        const double ease = dt * 2.5 > 1 ? 1 : dt * 2.5;
        rate += (arrived - rate) * ease;
        written_rate += (wrote - written_rate) * ease;

        input.rate = (float)rate;
        input.written = (float)written_rate;
        input.cache_mb = (float)cache_mb;
        input.cache_max_mb = cache_max_mb;
        input.connections = connections;
        // 0.12: a new profile is a send starting; its size is in it
        if (number % 15 == 3)
        {
            const int64_t stamp = profile_stamp();
            if (stamp != send_stamp)
            {
                send_stamp = stamp;
                const uint64_t total = profile_send_bytes();
                send_on = total > 0;
                send_total = total;
                send_base = written;
                send_idle = send_waited = 0;
            }
        }
        input.progress = -1;
        input.remaining_s = -1;
        if (send_on)
        {
            const uint64_t done = written - send_base;
            const double part = (double)done / (double)send_total;
            send_idle = connections == 0 && done > 0 ? send_idle + dt : 0;      // its connections are closed
            send_waited = done == 0 ? send_waited + dt : 0;                     // it never began
            if (part >= 0.999 || (send_idle > 3.0 && part >= 0.9))
            {
                viz_finale();           // whole (or as good as: files the PS5 already had are skipped)
                send_on = false;
            }
            else if (send_idle > 3.0 || send_waited > 120.0)
            {
                send_on = false;        // stopped, or cancelled
            }
            else
            {
                input.progress = (float)part;
                input.remaining_s = (float)((double)(send_total - done) / 1048576.0 / (written_rate > 20 ? written_rate : 20));
            }
        }
        if (number % 30 == 2)       // 0.11: about once a second, the adapters and their addresses
        {
            input.link_count = receiver_viz_links(input.links[0], VIZ_LINKS, VIZ_LINK);
            if (input.link_count < VIZ_LINKS)       // 0.51: one more line: the export
            {
                const int state = export_state.load();
                char *line = input.links[input.link_count++];
                if (state == 1)
                    snprintf(line, VIZ_LINK, "Export logs: writing...");
                else if (state == 2)
                    snprintf(line, VIZ_LINK, "Logs: /data/prospero-sender/export/prospero-logs-latest.txt");
                else if (state == 3)
                    snprintf(line, VIZ_LINK, "Export logs: failed (see receiver-app-report.txt)");
                else
                    snprintf(line, VIZ_LINK, "Triangle: export logs");
            }
        }
        pthread_mutex_lock(&files_lock);
        input.file_count = file_count;
        input.file_serial = file_serial;
        memcpy(input.names, file_names, sizeof(file_names));
        memcpy(input.sizes, file_sizes, sizeof(file_sizes));
        float due[16];
        const int due_count = bursts_count;
        memcpy(due, bursts_due, sizeof(due));
        bursts_count = 0;
        pthread_mutex_unlock(&files_lock);
        for (int i = 0; i < due_count; i++)
            viz_firework(due[i]);

        pad_frame(number, began, connections);      // 0.34: the controller, for Datapede

        // 0.40: beat sync and stem volume modulation
        {
            float phase = 0;
            audio_on_beat(&phase);
            viz_beat(phase);

            int game = viz_game_on();

            // 0.40: music only plays during Datapede
            if (game) {
                audio_master_volume(0.8f);
                audio_stem_volume(STEM_BASS,   0.9f);
                audio_stem_volume(STEM_DRUMS,  0.9f);
                audio_stem_volume(STEM_GUITAR, 0.7f);
                audio_stem_volume(STEM_KEYS,   0.6f);
                audio_stem_volume(STEM_OTHER,  0.6f);
            } else {
                audio_master_volume(0.0f);
            }
        }

        viz_advance(&input, dt);
        const int back = (int)(number & 1);
        back_buffer = static_cast<uint32_t *>(buffers[back].data);
        run_strips(0);
        viz_glow_prepare(frame);
        run_strips(1);
        flush_range(buffers[back].data, frame_bytes);
        spent += seconds() - began;
        if (number == 200 && !reported)
        {
            reported = 1;
            say("picture: %.1f ms a frame to draw", spent * 1000.0 / 199.0);
        }
        if (sceVideoOutSubmitFlip(video, back, 1, number) < 0)
            (void)sceKernelUsleep(4000);        // the flip before this one is still queued
        (void)sceVideoOutWaitVblank(video);
        if (seconds() - began < 0.030)
            (void)sceVideoOutWaitVblank(video); // 30 pictures a second are enough, and leave the cores to the transfer
    }
    return nullptr;
}
} // namespace

extern "C" void viz_note_file(const char *path, uint64_t size)
{
    const char *name = strrchr(path, '/');
    name = name ? name + 1 : path;
    if (!*name)
        return;
    char shown[VIZ_NAME];
    snprintf(shown, sizeof(shown), "%s", name);
    pthread_mutex_lock(&files_lock);
    bool known = false;
    for (int i = 0; i < file_count && !known; i++)
        known = strcmp(file_names[i], shown) == 0;
    if (!known)
    {
        if (file_count == VIZ_FILES)
        {
            memmove(file_names[0], file_names[1], sizeof(file_names[0]) * (VIZ_FILES - 1));
            memmove(&file_sizes[0], &file_sizes[1], sizeof(file_sizes[0]) * (VIZ_FILES - 1));
            file_count--;
        }
        snprintf(file_names[file_count], VIZ_NAME, "%s", shown);
        // 64 KB and under: 0; 8 GB and over: 1
        double scale = size > 65536 ? log2((double)size / 65536.0) / 17.0 : 0.0;
        file_sizes[file_count] = (float)(scale > 1 ? 1 : scale);
        file_count++;
        file_serial++;
    }
    pthread_mutex_unlock(&files_lock);
}

extern "C" void viz_note_written(const char *path, uint64_t total, uint64_t bytes)
{
    if (total < firework_bytes)
        return;
    uint32_t key = 2166136261u;
    for (const char *c = path; *c; c++)
        key = (key ^ (uint8_t)*c) * 16777619u;
    if (!key)
        key = 1;
    pthread_mutex_lock(&files_lock);
    Growing *found = nullptr, *spare = nullptr;
    for (Growing &g : growing)
    {
        if (g.key == key && g.total == total)
            found = &g;
        else if (!g.key && !spare)
            spare = &g;
    }
    if (!found && spare)
    {
        found = spare;
        found->key = key;
        found->total = total;
        found->written = 0;
    }
    if (found)
    {
        found->written += bytes;
        if (found->written >= found->total)
        {
            found->key = 0;
            if (bursts_count < 16)
            {
                // 100 MB: 0; 8 GB and over: 1
                double scale = log2((double)total / (double)firework_bytes) / 6.3;
                bursts_due[bursts_count++] = (float)(scale > 1 ? 1 : scale < 0 ? 0 : scale);
            }
        }
    }
    pthread_mutex_unlock(&files_lock);
}

extern "C" void viz_start(void)
{
    pthread_t thread;
    if (pthread_create(&thread, nullptr, picture_thread, nullptr) == 0)
        pthread_detach(thread);
}

/* 0.42: Bug 2 — stop video output before clean exit on suspend */
extern "C" void viz_stop(void)
{
    /* Nothing to unmap here: the framebuffer memory is owned by the picture thread's
     * local variables. Setting a flag would let the thread exit cleanly, but for
     * the suspend path _exit(0) follows immediately, so just stop flipping. */
}

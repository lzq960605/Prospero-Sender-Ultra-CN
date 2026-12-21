// Prospero Receiver App 0.2 - the bonded receiver (receiver 87) as a PS5 title.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Started from the home screen it: asks for elevation (the boilerplate's Lapy
// client), writes what it was given to /data/prospero-sender/receiver-app-report.txt
// (rights, devices, how much game memory it can take), ends a payload receiver
// that holds port 9030, and then runs the receiver in this process, where its
// frame buffers come from the title's direct memory (app_memory.cpp).
#include "../elevation.hpp"

#include <arpa/inet.h>
#include <cerrno>
#include <csignal>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define APP_VERSION "0.57"
#define REPORT_PATH "/data/prospero-sender/receiver-app-report.txt"

extern "C"
{
    int receiver_main(void);
    extern int g_receiver_cleanup_complete;
    void receiver_app_note(const char *text);
    void drive_bench_start(void);
    void playgo_start(void);
    void viz_start(void);
    void suspend_watch_start(void);         /* 0.42: bug2_suspend_exit.cpp */
    extern int app_direct_type;
    void receiver_pump_held(uint64_t *now_mb, uint64_t *peak_mb, uint64_t *waits);   /* mux_receiver.c, 0.49 */
    void app_memory_stats(uint64_t *direct_now, uint64_t *mapped_now, uint64_t *peak,
                          uint64_t *failed);

    int sceKernelSendNotificationRequest(uint32_t device, void *request, size_t size, int blocking);
    int sceKernelUsleep(uint32_t microseconds);
    int sceKernelAllocateMainDirectMemory(size_t length, size_t alignment, int type, off_t *start);
    int sceKernelMapDirectMemory(void **address, size_t length, int protection, int flags,
                                 off_t start, size_t alignment);
    int sceKernelReleaseDirectMemory(off_t start, size_t length);
    size_t sceKernelGetDirectMemorySize(void);
    int sceKernelAvailableDirectMemorySize(off_t start, off_t end, size_t alignment, off_t *where,
                                           size_t *size);
    int sceKernelAvailableFlexibleMemorySize(size_t *size);
}

namespace
{
constexpr size_t MB = 1024 * 1024;

struct NotificationRequest
{
    uint8_t reserved[45];
    char message[3075];
};

void notify(const char *format, ...) __attribute__((format(printf, 1, 2)));
void notify(const char *format, ...)
{
    static NotificationRequest request;
    memset(&request, 0, sizeof(request));
    va_list args;
    va_start(args, format);
    vsnprintf(request.message, sizeof(request.message), format, args);
    va_end(args);
    sceKernelSendNotificationRequest(0, &request, sizeof(request), 0);
}

// The report: kept in memory until /data can be written, then every line is
// written and synced at once, so a line that precedes a crash is in the file.
char early[8192];
size_t earlyLength;
int reportFd = -1;

void say(const char *format, ...) __attribute__((format(printf, 1, 2)));
void say(const char *format, ...)
{
    char line[700];
    va_list args;
    va_start(args, format);
    int length = vsnprintf(line, sizeof(line) - 1, format, args);
    va_end(args);
    if (length < 0)
        return;
    if (length > (int)sizeof(line) - 2)
        length = (int)sizeof(line) - 2;
    line[length++] = '\n';
    if (reportFd >= 0)
    {
        if (write(reportFd, line, (size_t)length) == length)
            fsync(reportFd);
    }
    else if (earlyLength + (size_t)length < sizeof(early))
    {
        memcpy(early + earlyLength, line, (size_t)length);
        earlyLength += (size_t)length;
    }
}

/* 0.42: Bug 2 — route bug2_suspend_exit.cpp logs straight into the fsync'd report */
extern "C" void receiver_app_log_line(const char *line) { say("%s", line); }

void openReport()
{
    mkdir("/data/prospero-sender", 0777);
    rename(REPORT_PATH, "/data/prospero-sender/receiver-app-report.prev.txt");
    reportFd = open(REPORT_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (reportFd >= 0 && earlyLength)
    {
        if (write(reportFd, early, earlyLength) == (ssize_t)earlyLength)
            fsync(reportFd);
    }
}

double seconds()
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (double)now.tv_sec + (double)now.tv_nsec / 1e9;
}

// ---- what the elevated title may touch ------------------------------------
bool canWrite(const char *folder)
{
    char path[200];
    snprintf(path, sizeof(path), "%s/.pw-app-test-%d", folder, (int)getpid());
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0)
    {
        say("  write %s: no (errno %d %s)", folder, errno, strerror(errno));
        return false;
    }
    const bool wrote = write(fd, "test", 4) == 4;
    close(fd);
    unlink(path);
    say("  write %s: %s", folder, wrote ? "yes" : "created, but the write failed");
    return wrote;
}

void checkRights()
{
    say("rights: uid %d gid %d pid %d", (int)getuid(), (int)getgid(), (int)getpid());
    canWrite("/data");
    canWrite("/data/prospero-sender");
    canWrite("/mnt/ext1");
    canWrite("/mnt/usb0");

    // the USB lanes (bridge cable, Ethernet dongles) are /dev/ugenN.M
    DIR *dev = opendir("/dev");
    if (!dev)
    {
        say("  /dev: can't be listed (errno %d %s): USB lanes would not work", errno,
            strerror(errno));
        return;
    }
    int seen = 0, opened = 0, lastErrno = 0;
    struct dirent *entry;
    while ((entry = readdir(dev)) != nullptr)
    {
        if (strncmp(entry->d_name, "ugen", 4) != 0)
            continue;
        seen++;
        char path[300];
        snprintf(path, sizeof(path), "/dev/%s", entry->d_name);
        int fd = open(path, O_RDWR);
        if (fd >= 0)
        {
            opened++;
            close(fd);
        }
        else
            lastErrno = errno;
    }
    closedir(dev);
    if (seen && opened == seen)
        say("  /dev/ugen*: %d found, all open for read and write: USB lanes can work", seen);
    else if (seen)
        say("  /dev/ugen*: %d found, %d opened (last errno %d %s)", seen, opened, lastErrno,
            strerror(lastErrno));
    else
        say("  /dev/ugen*: none listed: USB lanes would not work from this app");
}

// ---- how much memory the title can take -----------------------------------
bool tryDirectType(int type, size_t length)
{
    off_t start = 0;
    int rc = sceKernelAllocateMainDirectMemory(length, 0x10000, type, &start);
    if (rc != 0)
    {
        say("  direct type %d: allocate failed 0x%08x", type, (unsigned)rc);
        return false;
    }
    void *address = nullptr;
    rc = sceKernelMapDirectMemory(&address, length, PROT_READ | PROT_WRITE, 0, start, 0x10000);
    bool good = rc == 0 && address;
    if (good)
    {
        volatile unsigned char *bytes = static_cast<volatile unsigned char *>(address);
        bytes[0] = 0x5a;
        bytes[length - 1] = 0xa5;
        good = bytes[0] == 0x5a && bytes[length - 1] == 0xa5;
        munmap(address, length);
        say("  direct type %d: allocated and mapped%s", type, good ? ", read back" : ", but the read-back failed");
    }
    else
        say("  direct type %d: allocated, map failed 0x%08x", type, (unsigned)rc);
    sceKernelReleaseDirectMemory(start, length);
    return good;
}

void checkMemory()
{
    size_t flexible = 0;
    const int flexRc = sceKernelAvailableFlexibleMemorySize(&flexible);
    const size_t directTotal = sceKernelGetDirectMemorySize();
    off_t where = 0;
    size_t largest = 0;
    const int directRc = directTotal
                             ? sceKernelAvailableDirectMemorySize(0, (off_t)directTotal, 0, &where, &largest)
                             : -1;
    say("memory: direct total %zu MB, largest free piece %zu MB (rc 0x%08x); flexible free %zu MB (rc 0x%08x)",
        directTotal / MB, largest / MB, (unsigned)directRc, flexible / MB, (unsigned)flexRc);

    // which direct-memory type this firmware gives a title for plain read/write
    static const int types[] = {0, 11, 12, 10, 3, 1, 2, 4, 5, 6, 7, 8, 9, 13, 14, 15};
    int chosen = -1;
    for (int type : types)
    {
        if (tryDirectType(type, 16 * MB))
        {
            chosen = type;
            break;
        }
    }
    if (chosen < 0)
    {
        say("  no direct-memory type worked: large buffers will come from flexible memory only");
        return;
    }

    // take it in 256 MB pieces, write to every page, stop at 10 GB or 256 MB short of what is free
    constexpr size_t piece = 256 * MB;
    constexpr int piecesMax = 40;
    static off_t starts[piecesMax];
    static void *addresses[piecesMax];
    size_t limit = largest > 512 * MB ? largest - 256 * MB : 0;
    if (directRc != 0)
        limit = 4096 * MB;
    int taken = 0;
    const double began = seconds();
    while (taken < piecesMax && (size_t)(taken + 1) * piece <= limit)
    {
        off_t start = 0;
        if (sceKernelAllocateMainDirectMemory(piece, 0x10000, chosen, &start) != 0)
            break;
        void *address = nullptr;
        if (sceKernelMapDirectMemory(&address, piece, PROT_READ | PROT_WRITE, 0, start, 0x10000) != 0 || !address)
        {
            sceKernelReleaseDirectMemory(start, piece);
            break;
        }
        unsigned char *bytes = static_cast<unsigned char *>(address);
        for (size_t offset = 0; offset < piece; offset += 0x4000)
            bytes[offset] = (unsigned char)taken;
        starts[taken] = start;
        addresses[taken] = address;
        taken++;
        if (taken % 4 == 0)
            say("  direct test: %d MB taken and written", (int)(taken * (piece / MB)));
    }
    const double took = seconds() - began;
    for (int i = 0; i < taken; i++)
    {
        munmap(addresses[i], piece);
        sceKernelReleaseDirectMemory(starts[i], piece);
    }
    say("memory result: %d MB of direct memory (type %d) taken, written and released in %.2f s",
        (int)(taken * (piece / MB)), chosen, took);
    if (taken >= 2)
        app_direct_type = chosen;
    else
        say("  under 512 MB of direct memory: large buffers stay on flexible memory");
}

// ---- a payload receiver that already holds the port ------------------------
bool portAnswers()
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return false;
    struct sockaddr_in address;
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_port = htons(9030);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    const bool answers = connect(fd, (struct sockaddr *)&address, sizeof(address)) == 0;
    close(fd);
    return answers;
}

void endPayloadReceiver()
{
    if (!portAnswers())
    {
        say("port 9030: free");
        return;
    }
    long pid = 0, boot = 0;
    FILE *file = fopen("/data/prospero-sender/receiver.pid", "r");
    if (file)
    {
        if (fscanf(file, "%ld %ld", &pid, &boot) != 2)
            pid = 0;
        fclose(file);
    }
    if (pid <= 1 || pid == (long)getpid())
    {
        say("port 9030: taken, and receiver.pid names no other process: the receiver here will not start");
        return;
    }
    const int rc = kill((pid_t)pid, SIGKILL);
    const int killErrno = errno;
    bool freed = false;
    for (int i = 0; i < 60 && !freed; i++)
    {
        sceKernelUsleep(100000);
        freed = !portAnswers();
    }
    say("port 9030: the payload receiver (pid %ld) held it; kill %s; port %s", pid,
        rc == 0 ? "sent" : strerror(killErrno), freed ? "is free now" : "is still taken");
}

void *statsThread(void *)
{
    uint64_t reported = 0;
    for (;;)
    {
        sceKernelUsleep(5000000);
        uint64_t direct, mapped, peak, failed;
        app_memory_stats(&direct, &mapped, &peak, &failed);
        if (peak >= reported + 256 * MB || (failed && peak != reported))
        {
            reported = peak;
            uint64_t heldNow = 0, heldPeak = 0, heldWaits = 0;
            receiver_pump_held(&heldNow, &heldPeak, &heldWaits);
            say("buffers: peak %d MB (now %d MB direct, %d MB flexible), failed allocations %d; the connections' frames: %d MB now, "
                "%d MB at most, waited for room %d times",
                (int)(peak / MB), (int)(direct / MB), (int)(mapped / MB), (int)failed, (int)heldNow, (int)heldPeak, (int)heldWaits);
        }
    }
    return nullptr;
}

[[noreturn]] void stay()
{
    for (;;)
        sceKernelUsleep(2000000);
}
} // namespace

int main()
{
    notify("Prospero Receiver App " APP_VERSION ": starting");
    say("Prospero Receiver App " APP_VERSION " (receiver 91 as a title)");

    const auto result = elevation::request(elevation::Capability::filesystem);
    if (result != elevation::Status::ok)
    {
        notify("Receiver App: elevation failed (status %u). Is the ELF loader on port 9021 running? Close this app.",
               static_cast<unsigned>(result));
        stay();
    }
    openReport();
    suspend_watch_start();      // 0.42: Bug 2 — log system events, clean exit on suspend
    say("elevation: granted (%s)", elevation::path());

    checkRights();
    checkMemory();
    endPayloadReceiver();

    uint64_t direct, mapped, peak, failed;
    app_memory_stats(&direct, &mapped, &peak, &failed);
    say("starting the receiver; large buffers from %s",
        app_direct_type >= 0 ? "direct memory" : "flexible memory (mmap)");
    notify("Receiver App " APP_VERSION ": receiver 91 starting, buffers from %s memory. Report: " REPORT_PATH,
           app_direct_type >= 0 ? "game (direct)" : "flexible");

    viz_start();                // 0.4: the picture (viz_ps5.cpp), on threads of its own
    drive_bench_start();        // 0.2: the M.2 write test, run when bench-request.conf is written
    playgo_start();             // 0.13: a Sony install finished by a hardlink, not its copy (playgo_fill.c)
    pthread_t thread;
    if (pthread_create(&thread, nullptr, statsThread, nullptr) == 0)
        pthread_detach(thread);

    receiver_app_note(app_direct_type >= 0
                          ? "receiver app " APP_VERSION ": running as title PPSA99999, buffers from direct memory"
                          : "receiver app " APP_VERSION ": running as title PPSA99999, buffers from flexible memory");
    const int code = receiver_main();
    if (__atomic_load_n(&g_receiver_cleanup_complete, __ATOMIC_ACQUIRE))
        return 0;
    say("the receiver returned %d", code);
    notify("Receiver App: the receiver stopped (%d). Close this app.", code);
    stay();
}

// Prospero Receiver App 0.2 - memory for a receiver that runs as a PS5 title.
// SPDX-License-Identifier: GPL-3.0-or-later
// The large-block registry follows src/ps5_compat.cpp of this tree
// (Copyright (C) 2026 Andrei Kvapil, GPL-3.0-or-later).
//
// A title's libc heap stops at about 16 MiB. Blocks of 256 KiB and more (the
// receiver's frames and write buffers) come from the title's direct memory
// instead, the pool a game gets, or from mmap when direct memory isn't usable.
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/types.h>

extern "C"
{
    void *__real_malloc(size_t);
    void __real_free(void *);
    void *__real_calloc(size_t, size_t);
    void *__real_realloc(void *, size_t);
    int __real_posix_memalign(void **, size_t, size_t);
    size_t malloc_usable_size(void *);

    int sceKernelAllocateMainDirectMemory(size_t length, size_t alignment, int type, off_t *start);
    int sceKernelMapDirectMemory(void **address, size_t length, int protection, int flags,
                                 off_t start, size_t alignment);
    int sceKernelReleaseDirectMemory(off_t start, size_t length);

    // the direct-memory type main.cpp found usable; -1: large blocks come from mmap
    int app_direct_type = -1;
    void app_memory_stats(uint64_t *direct_now, uint64_t *mapped_now, uint64_t *peak,
                          uint64_t *failed);
}

namespace
{
constexpr size_t kLargeThreshold = 256 << 10;
constexpr size_t kGrain = 0x10000; // 64 KiB: what the receiver's O_DIRECT buffers ask for
constexpr size_t kBlocksMax = 16384;

struct Block
{
    void *base;
    size_t size;
    off_t start; // direct memory offset, or -1 for an mmap block
};

Block blocks[kBlocksMax];
size_t blockCount;
std::atomic_flag blockLock = ATOMIC_FLAG_INIT;
std::atomic<uint64_t> directNow{0}, mappedNow{0}, peakNow{0}, failedCount{0};

struct Guard
{
    Guard()
    {
        while (blockLock.test_and_set(std::memory_order_acquire))
        {
        }
    }
    ~Guard()
    {
        blockLock.clear(std::memory_order_release);
    }
};

void unmapBlock(const Block &block)
{
    munmap(block.base, block.size);
    if (block.start >= 0)
    {
        sceKernelReleaseDirectMemory(block.start, block.size);
        directNow -= block.size;
    }
    else
        mappedNow -= block.size;
}

// zeroed: the caller needs zero bytes (calloc). alignment: a power of two.
void *mapBlock(size_t size, size_t alignment, bool zeroed)
{
    if (alignment < kGrain)
        alignment = kGrain;
    if (size > SIZE_MAX - kGrain * 2)
        return nullptr;
    size = (size + kGrain - 1) & ~(kGrain - 1);
    Block block{nullptr, size, -1};

    const int type = app_direct_type;
    if (type >= 0)
    {
        off_t start = 0;
        if (sceKernelAllocateMainDirectMemory(size, alignment, type, &start) == 0)
        {
            void *address = nullptr;
            if (sceKernelMapDirectMemory(&address, size, PROT_READ | PROT_WRITE, 0, start,
                                         alignment) == 0 &&
                address)
            {
                block.base = address;
                block.start = start;
                if (zeroed)
                    memset(address, 0, size);
            }
            else
                sceKernelReleaseDirectMemory(start, size);
        }
    }
    if (!block.base)
    {
        if (alignment > kGrain)
        {
            failedCount++;
            return nullptr;
        }
        // mmap aligns to 16 KiB: map 64 KiB more and give the unused ends back
        const size_t total = size + kGrain;
        void *raw = mmap(nullptr, total, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
        if (raw == MAP_FAILED)
        {
            failedCount++;
            return nullptr;
        }
        const uintptr_t from = reinterpret_cast<uintptr_t>(raw);
        const uintptr_t aligned = (from + kGrain - 1) & ~(uintptr_t(kGrain) - 1);
        if (aligned > from)
            munmap(raw, aligned - from);
        if (from + total > aligned + size)
            munmap(reinterpret_cast<void *>(aligned + size), from + total - (aligned + size));
        block.base = reinterpret_cast<void *>(aligned);
    }

    bool kept = false;
    {
        Guard guard;
        if (blockCount < kBlocksMax)
        {
            blocks[blockCount++] = block;
            kept = true;
        }
    }
    if (block.start >= 0)
        directNow += size;
    else
        mappedNow += size;
    if (!kept)
    {
        unmapBlock(block);
        failedCount++;
        return nullptr;
    }
    const uint64_t now = directNow.load() + mappedNow.load();
    uint64_t peak = peakNow.load();
    while (now > peak && !peakNow.compare_exchange_weak(peak, now))
    {
    }
    return block.base;
}

// The size of a large block, or 0 when the heap owns the pointer; release takes it out
size_t findBlock(void *pointer, bool release, Block *out)
{
    Guard guard;
    for (size_t i = 0; i < blockCount; i++)
    {
        if (blocks[i].base != pointer)
            continue;
        const Block found = blocks[i];
        if (release)
            blocks[i] = blocks[--blockCount];
        if (out)
            *out = found;
        return found.size;
    }
    return 0;
}
} // namespace

extern "C"
{
    void app_memory_stats(uint64_t *direct_now, uint64_t *mapped_now, uint64_t *peak,
                          uint64_t *failed)
    {
        *direct_now = directNow.load();
        *mapped_now = mappedNow.load();
        *peak = peakNow.load();
        *failed = failedCount.load();
    }

    /* 0.42: release all direct memory blocks (called by suspend_exit before _exit) */
    void app_memory_release_all(void)
    {
        Guard guard;
        extern void receiver_exit_trace(const char *fmt, ...) __attribute__((weak, format(printf, 1, 2)));
        size_t total = blockCount;
        if (receiver_exit_trace)
            receiver_exit_trace("app_memory_release_all: ENTER blocks=%zu direct=%lluMB mapped=%lluMB",
                                total, (unsigned long long)(directNow.load() >> 20),
                                (unsigned long long)(mappedNow.load() >> 20));
        for (size_t i = 0; i < total; i++)
        {
            if (receiver_exit_trace && (i == 0 || i == total - 1 || (i % 16) == 0))
                receiver_exit_trace("app_memory_release_all: unmap [%zu/%zu] base=%p size=%zu start=0x%llx",
                                    i, total, blocks[i].base, blocks[i].size,
                                    (unsigned long long)blocks[i].start);
            unmapBlock(blocks[i]);
        }
        blockCount = 0;
        if (receiver_exit_trace)
            receiver_exit_trace("app_memory_release_all: DONE (all %zu blocks released)", total);
    }

    void *__wrap_malloc(size_t size)
    {
        if (size >= kLargeThreshold)
            return mapBlock(size, kGrain, false);
        return __real_malloc(size);
    }

    void __wrap_free(void *pointer)
    {
        if (!pointer)
            return;
        /* Large direct/mapped blocks are always kGrain (64 KB) aligned; reject
         * heap pointers immediately without taking blockLock. */
        if ((reinterpret_cast<uintptr_t>(pointer) & (kGrain - 1)) != 0)
        {
            __real_free(pointer);
            return;
        }
        Block block;
        if (findBlock(pointer, true, &block))
            unmapBlock(block);
        else
            __real_free(pointer);
    }

    void *__wrap_calloc(size_t count, size_t size)
    {
        if (size && count > SIZE_MAX / size)
            return nullptr;
        if (count * size >= kLargeThreshold)
            return mapBlock(count * size, kGrain, true);
        return __real_calloc(count, size);
    }

    void *__wrap_realloc(void *pointer, size_t size)
    {
        if (!pointer)
            return __wrap_malloc(size);
        size_t old = findBlock(pointer, false, nullptr);
        if (!old && size < kLargeThreshold)
            return __real_realloc(pointer, size);
        if (old && size <= old)
            return pointer;
        if (!old)
            old = malloc_usable_size(pointer);
        void *moved = __wrap_malloc(size);
        if (!moved)
            return nullptr;
        memcpy(moved, pointer, old < size ? old : size);
        __wrap_free(pointer);
        return moved;
    }

    int __wrap_posix_memalign(void **result, size_t alignment, size_t size)
    {
        if (size >= kLargeThreshold && alignment >= sizeof(void *) &&
            (alignment & (alignment - 1)) == 0)
        {
            void *block = mapBlock(size, alignment, false);
            if (block)
            {
                *result = block;
                return 0;
            }
            if (alignment <= kGrain)
                return ENOMEM;
        }
        return __real_posix_memalign(result, alignment, size);
    }

    // A title is started without an environment. The receiver's settings come
    // from its file; the one switch set here turns "slipstream" (the one-a-boot
    // install of its own tiny pkg) to "games": the app itself is the running game
    // that pkg stood in for, so it isn't installed, but 0.15 loads Sony's installer
    // when a sender first asks for a game install (slipstream.c, slip_load).
    char *__wrap_getenv(const char *name)
    {
        static char off[] = "games";
        if (name && !strcmp(name, "MUX_SLIPSTREAM"))
            return off;
        return nullptr;
    }
}

// ---- __thread for the receiver's C code -----------------------------------
// The tree compiles with -femulated-tls and links no libc.a, so the compiler's
// helper is provided here (the layout is the compiler's ABI).
namespace
{
struct EmutlsControl
{
    size_t size;
    size_t align;
    union
    {
        uintptr_t index;
        void *address;
    } object;
    void *value;
};

struct EmutlsArray
{
    uintptr_t count;
    void **slots;
};

pthread_key_t emutlsKey;
pthread_once_t emutlsOnce = PTHREAD_ONCE_INIT;
pthread_mutex_t emutlsMutex = PTHREAD_MUTEX_INITIALIZER;
uintptr_t emutlsNext;

void emutlsFree(void *value)
{
    EmutlsArray *array = static_cast<EmutlsArray *>(value);
    for (uintptr_t i = 0; i < array->count; i++)
        __real_free(array->slots[i]);
    __real_free(array->slots);
    __real_free(array);
}

void emutlsInit()
{
    pthread_key_create(&emutlsKey, emutlsFree);
}
} // namespace

extern "C" void *__emutls_get_address(void *raw)
{
    EmutlsControl *control = static_cast<EmutlsControl *>(raw);
    pthread_once(&emutlsOnce, emutlsInit);
    uintptr_t index = __atomic_load_n(&control->object.index, __ATOMIC_ACQUIRE);
    if (!index)
    {
        pthread_mutex_lock(&emutlsMutex);
        index = control->object.index;
        if (!index)
        {
            index = ++emutlsNext;
            __atomic_store_n(&control->object.index, index, __ATOMIC_RELEASE);
        }
        pthread_mutex_unlock(&emutlsMutex);
    }
    EmutlsArray *array = static_cast<EmutlsArray *>(pthread_getspecific(emutlsKey));
    if (!array)
    {
        array = static_cast<EmutlsArray *>(__real_calloc(1, sizeof(EmutlsArray)));
        if (!array)
            abort();
        pthread_setspecific(emutlsKey, array);
    }
    if (array->count < index)
    {
        const uintptr_t count = index + 16;
        void **slots = static_cast<void **>(__real_calloc(count, sizeof(void *)));
        if (!slots)
            abort();
        if (array->slots)
        {
            memcpy(slots, array->slots, array->count * sizeof(void *));
            __real_free(array->slots);
        }
        array->slots = slots;
        array->count = count;
    }
    void *&slot = array->slots[index - 1];
    if (!slot)
    {
        size_t align = control->align < sizeof(void *) ? sizeof(void *) : control->align;
        void *memory = nullptr;
        if (__real_posix_memalign(&memory, align, control->size ? control->size : 1) != 0)
            abort();
        if (control->value)
            memcpy(memory, control->value, control->size);
        else
            memset(memory, 0, control->size);
        slot = memory;
    }
    return slot;
}

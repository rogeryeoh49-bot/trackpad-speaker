#pragma once
#include <CoreAudio/CoreAudioTypes.h>
#include <mach/mach_time.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <time.h>

#define SERVICE "org.rogeryeoh.trackpad-speaker.relay"
#define DEVICE_UID "org.rogeryeoh.trackpad-speaker.output.48k.v1"
#define DEVICE_NAME "Trackpad Speaker"
enum { Rate = 48000, Slice = 720, RealtimeFrames = 48, Capacity = 4096, PacketFrames = 2048, Protocol = 1 };
typedef struct { float left, right; } Frame;
_Static_assert(sizeof(Frame) == 8 && ATOMIC_LLONG_LOCK_FREE == 2, "PCM and lock-free atomics");
static const AudioStreamBasicDescription PCMFormat = {
    Rate, kAudioFormatLinearPCM, kAudioFormatFlagsNativeFloatPacked,
    sizeof(Frame), 1, sizeof(Frame), 2, 32, 0
};

typedef struct {
    _Atomic unsigned long long write, read, lost;
    Frame frames[Capacity];
} Ring;

// Single producer and single consumer. Only the consumer advances read.
static inline void ringWrite(Ring *ring, const Frame *pcm, size_t count) {
    uint64_t write = atomic_load_explicit(&ring->write, memory_order_relaxed);
    uint64_t read = atomic_load_explicit(&ring->read, memory_order_acquire);
    if (count > Capacity - (write - read)) {
        atomic_fetch_add_explicit(&ring->lost, count, memory_order_relaxed);
        return;
    }
    size_t offset = write & (Capacity - 1);
    size_t first = count < Capacity - offset ? count : Capacity - offset;
    memcpy(ring->frames + offset, pcm, first * sizeof(Frame));
    memcpy(ring->frames, pcm + first, (count - first) * sizeof(Frame));
    atomic_store_explicit(&ring->write, write + count, memory_order_release);
}

static inline size_t ringRead(Ring *ring, Frame *pcm, size_t limit,
                              size_t minimum, size_t maxPending, bool flush) {
    uint64_t read = atomic_load_explicit(&ring->read, memory_order_relaxed);
    uint64_t write = atomic_load_explicit(&ring->write, memory_order_acquire);
    size_t count = write - read;
    if (flush) {
        atomic_store_explicit(&ring->read, write, memory_order_release);
        return 0;
    }
    if (count < minimum) return 0;
    if (count > maxPending) {
        atomic_fetch_add_explicit(&ring->lost, count - limit, memory_order_relaxed);
        read = write - limit;
        count = limit;
    }
    if (count > limit) count = limit;
    if (count == 0) return 0;
    size_t offset = read & (Capacity - 1);
    size_t first = count < Capacity - offset ? count : Capacity - offset;
    memcpy(pcm, ring->frames + offset, first * sizeof(Frame));
    memcpy(pcm + first, ring->frames, (count - first) * sizeof(Frame));
    atomic_store_explicit(&ring->read, read + count, memory_order_release);
    return count;
}

static inline uint64_t clockNS(void) {
    return clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
}

static inline bool fresh(uint64_t stamp, uint64_t now, uint64_t age) {
    return stamp != 0 && now >= stamp && now - stamp <= age;
}

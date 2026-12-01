// A ring buffer of Float32 samples for one writer thread and one reader thread.
//
// The writer is the thread on which Core Audio sets the samples property. The reader is the
// real-time IO thread. The reader never takes a lock and never allocates memory.
//
// The reader keeps a fixed fill level, `target`, after each read:
//
// - At the start, the reader plays silence until `target + n` samples wait. Then it starts to play.
// - If fewer than `n` samples wait, the reader plays the samples that wait, then silence, and it starts again.
// - If more than `target + n + excess` samples wait, the reader drops the oldest samples.
//   This keeps the latency fixed when the clock of the source runs faster than the clock of the Mac.

#ifndef SampleRing_h
#define SampleRing_h

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

// The capacity must be a power of 2. 65,536 samples is 1.4 seconds at 48 kHz.
#define kSampleRingCapacity 65536u
#define kSampleRingMask (kSampleRingCapacity - 1u)

typedef struct {
    float samples[kSampleRingCapacity];
    _Atomic uint64_t writeIndex;
    _Atomic uint64_t readIndex;
    // Only the reader uses these fields.
    bool playing;
    uint64_t underflows;
    uint64_t drops;
} SampleRing;

static inline void SampleRingReset(SampleRing *ring) {
    atomic_store(&ring->writeIndex, 0);
    atomic_store(&ring->readIndex, 0);
    ring->playing = false;
    ring->underflows = 0;
    ring->drops = 0;
}

// Adds samples. If the ring is full, it drops the samples that do not fit. Returns the number it added.
static inline uint32_t SampleRingWrite(SampleRing *ring, const float *samples, uint32_t count) {
    uint64_t write = atomic_load_explicit(&ring->writeIndex, memory_order_relaxed);
    uint64_t read = atomic_load_explicit(&ring->readIndex, memory_order_acquire);
    uint64_t free = kSampleRingCapacity - (write - read);
    if (count > free) count = (uint32_t)free;
    for (uint32_t i = 0; i < count; i++) {
        ring->samples[(write + i) & kSampleRingMask] = samples[i];
    }
    atomic_store_explicit(&ring->writeIndex, write + count, memory_order_release);
    return count;
}

// Reads exactly `count` samples into `output`. It writes silence where no samples wait.
static inline void SampleRingRead(SampleRing *ring, float *output, uint32_t count, uint32_t target, uint32_t excess) {
    uint64_t write = atomic_load_explicit(&ring->writeIndex, memory_order_acquire);
    uint64_t read = atomic_load_explicit(&ring->readIndex, memory_order_relaxed);
    uint64_t waiting = write - read;

    if (!ring->playing) {
        if (waiting < (uint64_t)target + count) {
            memset(output, 0, count * sizeof(float));
            return;
        }
        ring->playing = true;
        read = write - target - count;
        waiting = (uint64_t)target + count;
    } else if (waiting > (uint64_t)target + count + excess) {
        ring->drops += waiting - target - count;
        read = write - target - count;
        waiting = (uint64_t)target + count;
    }

    uint32_t available = waiting < count ? (uint32_t)waiting : count;
    for (uint32_t i = 0; i < available; i++) {
        output[i] = ring->samples[(read + i) & kSampleRingMask];
    }
    if (available < count) {
        memset(output + available, 0, (count - available) * sizeof(float));
        ring->playing = false;
        ring->underflows += 1;
    }
    atomic_store_explicit(&ring->readIndex, read + available, memory_order_release);
}

#endif

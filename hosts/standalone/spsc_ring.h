#pragma once

#include <atomic>
#include <cstddef>
#include <vector>

namespace hexcaster {

/**
 * SpscRing: lock-free single-producer/single-consumer float ring buffer.
 *
 * Decouples the capture and playback clock domains. The capture thread pushes
 * post-DSP samples; the playback thread pulls them through the resampler. With
 * exactly one thread on each side no mutex is needed, so neither thread can
 * ever block the other -- required in a realtime path.
 *
 * Capacity is rounded up to a power of two so index wrapping is a mask rather
 * than a division. One slot is left unused to distinguish full from empty, so
 * usable capacity is (capacity - 1).
 *
 * Memory ordering: the producer releases its write index after the samples are
 * written; the consumer acquires it before reading them. That pairing is what
 * guarantees the consumer never sees an index newer than the data behind it.
 * Each side reads its own index with relaxed ordering, since it is the only
 * writer of it.
 *
 * All methods except prepare() are realtime safe.
 */
class SpscRing {
public:
    /**
     * Allocate the ring. Not realtime safe -- call before the threads start.
     *
     * @param minCapacity Minimum usable frame count; rounded up to a power of
     *                    two, which yields (rounded - 1) usable slots.
     */
    void prepare(std::size_t minCapacity)
    {
        std::size_t cap = 1;
        while (cap < minCapacity + 1) cap <<= 1;

        buffer_.assign(cap, 0.f);
        mask_ = cap - 1;
        writeIndex_.store(0, std::memory_order_relaxed);
        readIndex_.store(0, std::memory_order_relaxed);
    }

    /** Usable frame count. One slot is reserved to separate full from empty. */
    std::size_t capacity() const { return buffer_.empty() ? 0 : buffer_.size() - 1; }

    /** Frames currently readable. Safe from either thread. */
    std::size_t size() const
    {
        const std::size_t w = writeIndex_.load(std::memory_order_acquire);
        const std::size_t r = readIndex_.load(std::memory_order_acquire);
        return (w - r) & mask_;
    }

    /** Frames that can be pushed before the ring is full. */
    std::size_t space() const { return capacity() - size(); }

    bool empty() const { return size() == 0; }

    /**
     * Push `count` frames. Producer thread only.
     *
     * Returns the number actually written, which is less than `count` when the
     * ring is nearly full. A short write means the consumer has fallen behind;
     * the caller decides whether to drop the remainder or report it.
     */
    std::size_t push(const float* src, std::size_t count)
    {
        const std::size_t w = writeIndex_.load(std::memory_order_relaxed);
        const std::size_t r = readIndex_.load(std::memory_order_acquire);

        const std::size_t used  = (w - r) & mask_;
        const std::size_t avail = capacity() - used;
        const std::size_t n     = count < avail ? count : avail;

        for (std::size_t i = 0; i < n; ++i)
            buffer_[(w + i) & mask_] = src[i];

        // Release: the samples above must be visible before the consumer can
        // see the index that exposes them.
        writeIndex_.store((w + n) & mask_, std::memory_order_release);
        return n;
    }

    /**
     * Pop `count` frames. Consumer thread only.
     *
     * Returns the number actually read. A short read means the ring ran dry;
     * the caller is responsible for filling the remainder (with silence, or by
     * holding the last value).
     */
    std::size_t pop(float* dst, std::size_t count)
    {
        const std::size_t r = readIndex_.load(std::memory_order_relaxed);
        const std::size_t w = writeIndex_.load(std::memory_order_acquire);

        const std::size_t used = (w - r) & mask_;
        const std::size_t n    = count < used ? count : used;

        for (std::size_t i = 0; i < n; ++i)
            dst[i] = buffer_[(r + i) & mask_];

        readIndex_.store((r + n) & mask_, std::memory_order_release);
        return n;
    }

    /**
     * Read one frame without consuming it, `offset` frames ahead of the read
     * position. Consumer thread only. The caller must have checked that
     * `offset` is within size(); this does not re-check, because the resampler
     * needs it in its inner loop.
     */
    float peek(std::size_t offset) const
    {
        const std::size_t r = readIndex_.load(std::memory_order_relaxed);
        return buffer_[(r + offset) & mask_];
    }

    /** Discard `count` frames without reading them. Consumer thread only. */
    std::size_t discard(std::size_t count)
    {
        const std::size_t r = readIndex_.load(std::memory_order_relaxed);
        const std::size_t w = writeIndex_.load(std::memory_order_acquire);

        const std::size_t used = (w - r) & mask_;
        const std::size_t n    = count < used ? count : used;

        readIndex_.store((r + n) & mask_, std::memory_order_release);
        return n;
    }

    /**
     * Drop everything currently queued. Intended for startup and teardown, not
     * steady state: calling it while both threads run races the producer.
     */
    void clear()
    {
        readIndex_.store(writeIndex_.load(std::memory_order_acquire),
                         std::memory_order_release);
    }

private:
    std::vector<float>       buffer_;
    std::size_t              mask_ = 0;

    // Kept on separate cache lines: these are written by different threads
    // every block, and sharing a line would cause false sharing between them.
    alignas(64) std::atomic<std::size_t> writeIndex_{ 0 };
    alignas(64) std::atomic<std::size_t> readIndex_ { 0 };
};

} // namespace hexcaster

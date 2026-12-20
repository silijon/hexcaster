#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace hexcaster {

/** Fixed-capacity single-producer/single-consumer mono float ring. */
class AuxAudioRing {
public:
    bool configure(std::size_t requestedCapacity)
    {
        if (requestedCapacity < 2)
            return false;

        std::size_t capacity = 1;
        while (capacity < requestedCapacity)
            capacity <<= 1;

        storage_.assign(capacity, 0.f);
        mask_ = capacity - 1;
        readSequence_.store(0, std::memory_order_relaxed);
        writeSequence_.store(0, std::memory_order_relaxed);
        return true;
    }

    std::size_t capacity() const noexcept { return storage_.size(); }

    std::size_t occupancy() const noexcept
    {
        const uint64_t write = writeSequence_.load(std::memory_order_acquire);
        const uint64_t read = readSequence_.load(std::memory_order_acquire);
        return static_cast<std::size_t>(write - read);
    }

    std::size_t write(const float* source, std::size_t frames) noexcept
    {
        if (storage_.empty() || source == nullptr || frames == 0)
            return 0;

        const uint64_t write = writeSequence_.load(std::memory_order_relaxed);
        const uint64_t read = readSequence_.load(std::memory_order_acquire);
        const std::size_t available = storage_.size() -
            static_cast<std::size_t>(write - read);
        const std::size_t count = std::min(frames, available);

        for (std::size_t i = 0; i < count; ++i)
            storage_[(write + i) & mask_] = source[i];

        writeSequence_.store(write + count, std::memory_order_release);
        return count;
    }

    std::size_t read(float* destination, std::size_t frames) noexcept
    {
        if (storage_.empty() || destination == nullptr || frames == 0)
            return 0;

        const uint64_t read = readSequence_.load(std::memory_order_relaxed);
        const uint64_t write = writeSequence_.load(std::memory_order_acquire);
        const std::size_t count = std::min(
            frames, static_cast<std::size_t>(write - read));

        for (std::size_t i = 0; i < count; ++i)
            destination[i] = storage_[(read + i) & mask_];

        readSequence_.store(read + count, std::memory_order_release);
        return count;
    }

    /** Consumer-only: discard oldest data until exactly target frames remain. */
    std::size_t discardTo(std::size_t targetFrames) noexcept
    {
        const uint64_t read = readSequence_.load(std::memory_order_relaxed);
        const uint64_t write = writeSequence_.load(std::memory_order_acquire);
        const std::size_t current = static_cast<std::size_t>(write - read);
        if (current <= targetFrames)
            return 0;

        const std::size_t discarded = current - targetFrames;
        readSequence_.store(read + discarded, std::memory_order_release);
        return discarded;
    }

    std::size_t discardAll() noexcept { return discardTo(0); }

private:
    std::vector<float> storage_;
    std::size_t mask_ = 0;
    alignas(64) std::atomic<uint64_t> readSequence_{0};
    alignas(64) std::atomic<uint64_t> writeSequence_{0};
};

} // namespace hexcaster

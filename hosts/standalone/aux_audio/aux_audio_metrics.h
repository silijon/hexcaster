#pragma once

#include <atomic>
#include <cstdint>
#include <limits>

namespace hexcaster {

enum class AuxAudioState : uint8_t {
    Disabled,
    WaitingForDevice,
    Priming,
    Running,
};

struct AuxAudioMetricsSnapshot {
    AuxAudioState state = AuxAudioState::Disabled;
    uint64_t currentOccupancy = 0;
    uint64_t minimumOccupancy = 0;
    uint64_t maximumOccupancy = 0;
    uint64_t underruns = 0;
    uint64_t overruns = 0;
    uint64_t resets = 0;
    uint64_t discardedFrames = 0;
    uint64_t insertedSilenceFrames = 0;
    uint64_t recoveries = 0;
    uint64_t reconnects = 0;
    uint64_t openFailures = 0;
    uint64_t clippedSamples = 0;
    float hostVolumeDb = 0.f;
    bool hostMuted = false;
};

class AuxAudioMetrics {
public:
    AuxAudioMetricsSnapshot snapshot() const noexcept
    {
        AuxAudioMetricsSnapshot out;
        out.state = static_cast<AuxAudioState>(state.load(std::memory_order_relaxed));
        out.currentOccupancy = currentOccupancy.load(std::memory_order_relaxed);
        const uint64_t minimum = minimumOccupancy.load(std::memory_order_relaxed);
        out.minimumOccupancy = minimum == std::numeric_limits<uint64_t>::max()
            ? 0 : minimum;
        out.maximumOccupancy = maximumOccupancy.load(std::memory_order_relaxed);
        out.underruns = underruns.load(std::memory_order_relaxed);
        out.overruns = overruns.load(std::memory_order_relaxed);
        out.resets = resets.load(std::memory_order_relaxed);
        out.discardedFrames = discardedFrames.load(std::memory_order_relaxed);
        out.insertedSilenceFrames = insertedSilenceFrames.load(std::memory_order_relaxed);
        out.recoveries = recoveries.load(std::memory_order_relaxed);
        out.reconnects = reconnects.load(std::memory_order_relaxed);
        out.openFailures = openFailures.load(std::memory_order_relaxed);
        out.clippedSamples = clippedSamples.load(std::memory_order_relaxed);
        out.hostVolumeDb = hostVolumeDb.load(std::memory_order_relaxed);
        out.hostMuted = hostMuted.load(std::memory_order_relaxed);
        return out;
    }

    void observeOccupancy(uint64_t value) noexcept
    {
        currentOccupancy.store(value, std::memory_order_relaxed);

        uint64_t minimum = minimumOccupancy.load(std::memory_order_relaxed);
        while (value < minimum &&
               !minimumOccupancy.compare_exchange_weak(
                   minimum, value, std::memory_order_relaxed)) {}

        uint64_t maximum = maximumOccupancy.load(std::memory_order_relaxed);
        while (value > maximum &&
               !maximumOccupancy.compare_exchange_weak(
                   maximum, value, std::memory_order_relaxed)) {}
    }

    void resetOccupancyExtrema(uint64_t value) noexcept
    {
        currentOccupancy.store(value, std::memory_order_relaxed);
        minimumOccupancy.store(value, std::memory_order_relaxed);
        maximumOccupancy.store(value, std::memory_order_relaxed);
    }

    std::atomic<uint8_t> state{static_cast<uint8_t>(AuxAudioState::Disabled)};
    std::atomic<uint64_t> currentOccupancy{0};
    std::atomic<uint64_t> minimumOccupancy{std::numeric_limits<uint64_t>::max()};
    std::atomic<uint64_t> maximumOccupancy{0};
    std::atomic<uint64_t> underruns{0};
    std::atomic<uint64_t> overruns{0};
    std::atomic<uint64_t> resets{0};
    std::atomic<uint64_t> discardedFrames{0};
    std::atomic<uint64_t> insertedSilenceFrames{0};
    std::atomic<uint64_t> recoveries{0};
    std::atomic<uint64_t> reconnects{0};
    std::atomic<uint64_t> openFailures{0};
    std::atomic<uint64_t> clippedSamples{0};
    std::atomic<float> hostVolumeDb{0.f};
    std::atomic<bool> hostMuted{false};
};

} // namespace hexcaster

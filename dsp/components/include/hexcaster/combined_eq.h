#pragma once

#include "hexcaster/eq.h"
#include "hexcaster/param_smoother.h"

#include <array>
#include <atomic>

namespace hexcaster {

// Three post-NAM bands built from the existing shelf and peaking filters.
// Retains the shelf stage's high -> low order, then applies the mid band.
// Owns one mono channel's filter state; use a separate instance per channel.
class CombinedEQ : public ProcessorStage {
    static_assert(std::atomic<float>::is_always_lock_free);

public:
    struct Settings {
        float lowGainDb = 0.f;
        float lowHz = 175.f;
        float lowBandwidth = 1.5f;
        float midGainDb = 0.f;
        float midHz = 1000.f;
        float midQ = 1.f;
        float highGainDb = 0.f;
        float highHz = 3000.f;
        float highBandwidth = 1.5f;
    };

    CombinedEQ();

    // Atomic handoff. Clamp to the legacy ranges; ignore non-finite fields.
    void setParameters(const Settings& settings);
    // Supports rates >= 8 kHz; invalid rates fall back to 48 kHz.
    // The host rejects unsupported requested/negotiated rates at startup.
    void prepare(float sampleRate, int maxBlockSize) override;
    void process(float* buffer, int numSamples) override;
    void reset() override;

private:
    enum { LowGain, LowHz, LowBw, MidGain, MidHz, MidQ, HighGain, HighHz, HighBw, Count };
    static constexpr int kUpdateSamples = 16;
    static constexpr float kSmoothingMs = 10.f;

    std::array<std::atomic<float>, Count> targets_{};
    std::array<ParamSmoother, Count> smoothers_;
    ShelfEQ shelf_;
    MidSweepEQ mid_;
    float sampleRate_ = 48000.f;
    int samplesUntilUpdate_ = 0;

    void applyParameters();
};

} // namespace hexcaster

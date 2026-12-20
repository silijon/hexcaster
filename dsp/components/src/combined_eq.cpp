#include "hexcaster/combined_eq.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>

#if defined(__SSE__)
#include <xmmintrin.h>
#endif

namespace hexcaster {
namespace {
// Release uses -ffast-math, so std::isfinite cannot be relied upon here.
bool finite(float value)
{
    return (std::bit_cast<std::uint32_t>(value) & 0x7f800000u) != 0x7f800000u;
}

// Keep silent IIR tails out of denormal arithmetic without changing the
// caller's floating-point environment or adding a DC offset to the signal.
class ScopedFlushToZero {
public:
    ScopedFlushToZero()
    {
#if defined(__SSE__)
        saved_ = _mm_getcsr();
        _mm_setcsr(saved_ | 0x8040u); // FTZ and DAZ
#elif defined(__aarch64__)
        asm volatile("mrs %0, fpcr" : "=r"(saved_));
        const auto enabled = saved_ | (std::uint64_t{1} << 24);
        asm volatile("msr fpcr, %0" : : "r"(enabled));
#endif
    }
    ~ScopedFlushToZero()
    {
#if defined(__SSE__)
        _mm_setcsr(saved_);
#elif defined(__aarch64__)
        asm volatile("msr fpcr, %0" : : "r"(saved_));
#endif
    }
private:
#if defined(__SSE__)
    unsigned int saved_;
#elif defined(__aarch64__)
    std::uint64_t saved_;
#endif
};
}

CombinedEQ::CombinedEQ()
{
    setParameters(Settings{});
}

void CombinedEQ::setParameters(const Settings& s)
{
    const std::array<float, Count> values{
        s.lowGainDb, s.lowHz, s.lowBandwidth, s.midGainDb, s.midHz, s.midQ,
        s.highGainDb, s.highHz, s.highBandwidth
    };
    constexpr std::array<float, Count> minimum{-32.f, 40.f, 0.1f, -12.f, 100.f, 0.3f, -32.f, 1000.f, 0.1f};
    constexpr std::array<float, Count> maximum{12.f, 1000.f, 4.f, 12.f, 2500.f, 10.f, 12.f, 16000.f, 4.f};
    for (int i = 0; i < Count; ++i) {
        if (finite(values[i]))
            targets_[i].store(std::clamp(values[i], minimum[i], maximum[i]),
                              std::memory_order_relaxed);
    }
}

void CombinedEQ::prepare(float sampleRate, int maxBlockSize)
{
    sampleRate_ = finite(sampleRate) && sampleRate >= 8000.f ? sampleRate : 48000.f;
    for (int i = 0; i < Count; ++i) {
        // Advance the existing EMA smoother once every 16 audio samples.
        smoothers_[i].prepare(sampleRate_ / kUpdateSamples, kSmoothingMs);
        smoothers_[i].snap(targets_[i].load(std::memory_order_relaxed));
    }
    applyParameters();
    shelf_.prepare(sampleRate_, maxBlockSize);
    mid_.prepare(sampleRate_, maxBlockSize);
    samplesUntilUpdate_ = 0;
}

void CombinedEQ::reset()
{
    shelf_.reset();
    mid_.reset();
    for (int i = 0; i < Count; ++i)
        smoothers_[i].snap(targets_[i].load(std::memory_order_relaxed));
    applyParameters();
    samplesUntilUpdate_ = 0;
}

void CombinedEQ::applyParameters()
{
    auto value = [&](int i) { return smoothers_[i].getCurrentValue(); };
    // Stay below Nyquist with margin for the existing octave-bandwidth shelf
    // formula (sinh grows rapidly near Nyquist). No effect at the Pi's 48 kHz.
    const float maximumHz = 0.4f * sampleRate_;
    shelf_.setLowShelfGainDb(value(LowGain));
    shelf_.setLowShelfHz(std::min(value(LowHz), maximumHz));
    shelf_.setLowShelfBw(value(LowBw));
    mid_.setGainDb(value(MidGain));
    mid_.setSweepHz(std::min(value(MidHz), maximumHz));
    mid_.setQ(value(MidQ));
    shelf_.setHighShelfGainDb(value(HighGain));
    shelf_.setHighShelfHz(std::min(value(HighHz), maximumHz));
    shelf_.setHighShelfBw(value(HighBw));
}

void CombinedEQ::process(float* buffer, int numSamples)
{
    const ScopedFlushToZero flushToZero;
    for (int i = 0; i < Count; ++i)
        smoothers_[i].setTarget(targets_[i].load(std::memory_order_relaxed));

    for (int offset = 0; offset < numSamples;) {
        if (samplesUntilUpdate_ == 0) {
            for (auto& smoother : smoothers_) {
                const float target = smoother.getTargetValue();
                const float current = smoother.getCurrentValue();
                // Settle exactly, avoiding perpetual coefficient recalculation
                // from floating-point EMA residuals once a control stops moving.
                if (std::abs(current - target) <= 1.e-5f * std::max(1.f, std::abs(target)))
                    smoother.snap(target);
                else
                    smoother.next();
            }
            // Recompute from smoothed physical parameters, never interpolate
            // arbitrary coefficient sets. Ordinary updates preserve filter state.
            applyParameters();
            samplesUntilUpdate_ = kUpdateSamples;
        }
        const int count = std::min(samplesUntilUpdate_, numSamples - offset);
        shelf_.process(buffer + offset, count);
        mid_.process(buffer + offset, count);
        samplesUntilUpdate_ -= count;
        offset += count;
    }
}

} // namespace hexcaster

#pragma once

#include "spsc_ring.h"

#include <cstddef>

namespace hexcaster {

/**
 * AdaptiveResampler: pulls from an SpscRing at a servoed rate.
 *
 * The iRig capture clock and HiFiBerry playback clock differ by roughly 51 ppm
 * on the measured hardware (see docs/PI5_I2S_DMA_FAILURE.md), so a loop that
 * moves the same frame count both ways drains the playback buffer until it
 * starves. This consumes input at a slightly different rate than it produces
 * output, generating the missing samples so the deficit never accumulates.
 *
 * Interpolation is 4-point Catmull-Rom. The correction is a few tens of ppm,
 * so the resampling ratio sits at 1.000051 and the interpolation error is far
 * below a 16-bit noise floor -- heavier filtering would cost Pi 5 cycles to
 * fix distortion that is not audible here.
 *
 * The ratio is found by a PI servo on ring occupancy rather than configured:
 * the true offset varies with temperature and between devices. The measured
 * figure is only a starting point, so the loop begins already close and then
 * tracks. Seeding matters because an unseeded servo has to hunt for the ratio,
 * and the fill excursions while it searches are what cause the starvations
 * this exists to prevent.
 *
 * Realtime safe after prepare(): no allocation, no locks, no I/O.
 */
class AdaptiveResampler {
public:
    /**
     * Configure the resampler. Not realtime safe.
     *
     * @param targetFill  Ring occupancy the servo holds, in frames. This is
     *                    the added latency, so keep it inside the project's
     *                    5 ms budget: 64-96 frames at 48 kHz is 1.3-2.0 ms.
     * @param initialPpm  Measured clock offset, negative when playback runs
     *                    faster than capture. Seeds the ratio so the servo
     *                    starts locked instead of searching.
     */
    void prepare(double targetFill, double initialPpm = 0.0)
    {
        targetFill_ = targetFill;

        // Playback consuming faster (negative ppm) means input must be read
        // more slowly than output is produced, i.e. a ratio below one.
        nominalRatio_ = 1.0 + initialPpm * 1e-6;
        ratio_        = nominalRatio_;
        integrator_   = 0.0;
        position_     = 0.0;

        history_[0] = history_[1] = history_[2] = history_[3] = 0.f;
        primed_     = false;
    }

    /** Current resampling ratio: input frames consumed per output frame. */
    double ratio() const { return ratio_; }

    /** Ratio expressed as a clock offset in ppm, for logging. */
    double ppm() const { return (ratio_ - 1.0) * 1e6; }

    /**
     * Update the ratio from current ring occupancy. Call once per block,
     * before process().
     *
     * `currentFill` is the occupancy left once this block has been consumed,
     * i.e. ring.size() minus the frames about to be pulled. Measuring it that
     * way keeps the setpoint independent of where in the push/pull cycle the
     * servo happens to run; feeding raw post-push occupancy instead would
     * offset the error by a whole block and drive the ratio the wrong way.
     *
     * Draining below target means playback is winning, so the ratio falls and
     * input is consumed more slowly, letting occupancy recover. The integral
     * term is what settles on the exact offset; the proportional term absorbs
     * short-term jitter. Both are deliberately slow, because a twitchy ratio
     * would be audible as pitch wobble.
     */
    void updateRatio(double currentFill)
    {
        const double error = currentFill - targetFill_;

        integrator_ += error * kKi;
        if (integrator_ >  kIntegratorLimit) integrator_ =  kIntegratorLimit;
        if (integrator_ < -kIntegratorLimit) integrator_ = -kIntegratorLimit;

        double r = nominalRatio_ + error * kKp + integrator_;

        // Never stray far from unity: a large ratio would be a bug elsewhere
        // (a stalled producer, say) and would pitch-shift audibly rather than
        // correct anything.
        if (r > kMaxRatio) r = kMaxRatio;
        if (r < kMinRatio) r = kMinRatio;
        ratio_ = r;
    }

    /**
     * Produce `numFrames` output samples, consuming from `ring` at the current
     * ratio. Returns the number produced; a shortfall means the ring ran dry,
     * and the caller should emit silence for the remainder.
     *
     * Catmull-Rom needs one sample behind and two ahead of the interpolation
     * point, so this keeps a 4-sample history across calls and holds back
     * until the ring can supply the lookahead.
     */
    std::size_t process(SpscRing& ring, float* out, std::size_t numFrames)
    {
        if (!primed_) {
            // Fill the history before the first output so the interpolator has
            // its lookahead; without this the first frames would extrapolate
            // from zeros and click.
            if (ring.size() < kHistory) return 0;
            for (std::size_t i = 0; i < kHistory; ++i)
                ring.pop(&history_[i], 1);
            position_ = 0.0;
            primed_   = true;
        }

        for (std::size_t produced = 0; produced < numFrames; ++produced) {
            // Advance until the fractional position lies inside the history
            // window, pulling one new sample per whole step.
            while (position_ >= 1.0) {
                if (ring.empty()) return produced;

                history_[0] = history_[1];
                history_[1] = history_[2];
                history_[2] = history_[3];
                ring.pop(&history_[3], 1);

                position_ -= 1.0;
            }

            out[produced] = interpolate(static_cast<float>(position_));
            position_ += ratio_;
        }

        return numFrames;
    }

    /** Discard interpolator state. Use on device reconfiguration. */
    void reset()
    {
        history_[0] = history_[1] = history_[2] = history_[3] = 0.f;
        position_   = 0.0;
        primed_     = false;
    }

private:
    /**
     * 4-point Catmull-Rom at fractional position `t` in [0, 1), interpolating
     * between history_[1] and history_[2].
     */
    float interpolate(float t) const
    {
        const float y0 = history_[0];
        const float y1 = history_[1];
        const float y2 = history_[2];
        const float y3 = history_[3];

        const float a = -0.5f * y0 + 1.5f * y1 - 1.5f * y2 + 0.5f * y3;
        const float b =         y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3;
        const float c = -0.5f * y0              + 0.5f * y2;

        return ((a * t + b) * t + c) * t + y1;
    }

    static constexpr std::size_t kHistory = 4;

    // Servo gains. Small because occupancy is measured in frames while the
    // correction is in parts per million; the integrator carries the steady
    // state and the proportional term only damps.
    //
    // Tuned against the measured -51 ppm offset: these settle within about a
    // ppm of the true value and hold occupancy in a +/-1 frame band with no
    // starvation. Raising them tightens tracking but makes the ratio, and so
    // the pitch, twitchier.
    static constexpr double kKp              = 1.0e-7;
    static constexpr double kKi              = 1.0e-8;
    static constexpr double kIntegratorLimit = 500.0e-6;   // 500 ppm
    static constexpr double kMaxRatio        = 1.01;       // +1%
    static constexpr double kMinRatio        = 0.99;       // -1%

    double targetFill_   = 0.0;
    double nominalRatio_ = 1.0;
    double ratio_        = 1.0;
    double integrator_   = 0.0;
    double position_     = 0.0;
    float  history_[kHistory]{};
    bool   primed_       = false;
};

} // namespace hexcaster

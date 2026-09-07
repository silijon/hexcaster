// Covers the clock-domain decoupling pieces: the lock-free ring between the
// capture and playback threads, and the servoed resampler that cancels the
// ~51 ppm clock offset measured on the Pi 5. Both are header-only and free of
// ALSA, so this runs anywhere. See docs/PI5_I2S_DMA_FAILURE.md.

#include "spsc_ring.h"
#include "adaptive_resampler.h"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <thread>
#include <vector>

namespace {

int failures = 0;

void check(bool condition, const char* what)
{
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++failures;
    }
}

void checkNear(double actual, double expected, double tolerance, const char* what)
{
    if (std::fabs(actual - expected) > tolerance) {
        std::fprintf(stderr, "FAIL: %s (expected %.6f, got %.6f)\n",
                     what, expected, actual);
        ++failures;
    }
}

using hexcaster::AdaptiveResampler;
using hexcaster::SpscRing;

// --- Ring buffer ----------------------------------------------------------

void testRingCapacityRounding()
{
    SpscRing ring;

    // Capacity rounds up to a power of two, minus the slot reserved to tell
    // full from empty.
    ring.prepare(100);
    check(ring.capacity() == 127, "capacity rounds up to 128 and reserves one");

    ring.prepare(128);
    check(ring.capacity() == 255, "an exact power of two still reserves a slot");

    check(ring.empty(),                    "a fresh ring is empty");
    check(ring.space() == ring.capacity(), "a fresh ring is all space");
}

void testRingPushPop()
{
    SpscRing ring;
    ring.prepare(16);

    const float in[4] = { 1.f, 2.f, 3.f, 4.f };
    check(ring.push(in, 4) == 4, "pushes all four frames");
    check(ring.size() == 4,      "size reflects the push");

    float out[4] = {};
    check(ring.pop(out, 4) == 4, "pops all four frames");
    check(out[0] == 1.f && out[1] == 2.f && out[2] == 3.f && out[3] == 4.f,
          "values survive the round trip in order");
    check(ring.empty(), "ring is empty again");
}

void testRingShortWriteWhenFull()
{
    SpscRing ring;
    ring.prepare(8);                        // capacity 15

    std::vector<float> in(20, 1.f);
    const std::size_t written = ring.push(in.data(), 20);

    check(written == ring.capacity(), "a full ring reports a short write");
    check(ring.space() == 0,          "no space remains");
    check(ring.push(in.data(), 1) == 0, "a full ring accepts nothing");
}

void testRingShortReadWhenEmpty()
{
    SpscRing ring;
    ring.prepare(8);

    const float in[2] = { 5.f, 6.f };
    ring.push(in, 2);

    float out[4] = { -1.f, -1.f, -1.f, -1.f };
    check(ring.pop(out, 4) == 2, "an empty ring reports a short read");
    check(out[0] == 5.f && out[1] == 6.f, "what was available came through");
    check(out[2] == -1.f, "the destination past the shortfall is untouched");
}

void testRingWrapAround()
{
    SpscRing ring;
    ring.prepare(8);                        // capacity 15

    // Drive the indices well past the buffer length so wrapping is exercised
    // repeatedly rather than once.
    float value = 0.f;
    float expected = 0.f;
    for (int round = 0; round < 50; ++round) {
        float in[7];
        for (float& s : in) s = value++;
        check(ring.push(in, 7) == 7, "push succeeds while draining each round");

        float out[7] = {};
        check(ring.pop(out, 7) == 7, "pop succeeds while filling each round");
        for (const float s : out) {
            if (s != expected) {
                std::fprintf(stderr, "FAIL: wrap mismatch (expected %.0f, got %.0f)\n",
                             expected, s);
                ++failures;
                return;
            }
            expected += 1.f;
        }
    }
}

void testRingPeekAndDiscard()
{
    SpscRing ring;
    ring.prepare(16);

    const float in[4] = { 10.f, 20.f, 30.f, 40.f };
    ring.push(in, 4);

    check(ring.peek(0) == 10.f, "peek reads the head");
    check(ring.peek(2) == 30.f, "peek reads at an offset");
    check(ring.size() == 4,     "peek does not consume");

    check(ring.discard(2) == 2, "discard drops the requested count");
    check(ring.size() == 2,     "size drops accordingly");
    check(ring.peek(0) == 30.f, "the head advanced past the discarded frames");

    check(ring.discard(10) == 2, "discard is clamped to what is queued");
    check(ring.empty(),          "ring is empty after discarding the rest");
}

void testRingClear()
{
    SpscRing ring;
    ring.prepare(16);

    std::vector<float> in(10, 1.f);
    ring.push(in.data(), 10);
    ring.clear();

    check(ring.empty(), "clear drops everything queued");
}

// The ordering guarantee only really shows up under concurrency: a producer
// and consumer on separate threads must transfer every sample exactly once,
// in order, with no torn or duplicated values.
void testRingConcurrentTransfer()
{
    SpscRing ring;
    ring.prepare(256);

    constexpr std::size_t kTotal = 2'000'000;
    std::atomic<bool>     producerDone{ false };

    std::thread producer([&] {
        std::size_t sent = 0;
        while (sent < kTotal) {
            // A monotonic counter, so the consumer can detect any gap,
            // duplicate, or reordering.
            float block[64];
            const std::size_t n = std::min<std::size_t>(64, kTotal - sent);
            for (std::size_t i = 0; i < n; ++i)
                block[i] = static_cast<float>(sent + i);

            std::size_t offset = 0;
            while (offset < n)
                offset += ring.push(block + offset, n - offset);

            sent += n;
        }
        producerDone.store(true, std::memory_order_release);
    });

    std::size_t received = 0;
    bool        ordered  = true;

    while (received < kTotal) {
        float block[64];
        const std::size_t n = ring.pop(block, 64);
        for (std::size_t i = 0; i < n; ++i) {
            if (block[i] != static_cast<float>(received + i)) { ordered = false; break; }
        }
        if (!ordered) break;
        received += n;

        if (n == 0 && producerDone.load(std::memory_order_acquire) && ring.empty())
            break;
    }

    producer.join();

    check(ordered,            "every sample arrives in order across threads");
    check(received == kTotal, "no samples are lost or duplicated");
}

// --- Resampler ------------------------------------------------------------

void testResamplerPassesUnityRatio()
{
    SpscRing ring;
    ring.prepare(1024);
    AdaptiveResampler rs;
    rs.prepare(64.0, 0.0);                  // exactly 1.0, no correction

    // A ramp is the strongest signal for spotting interpolation error: any
    // mis-weighted tap shows up as a kink.
    std::vector<float> in(512);
    for (std::size_t i = 0; i < in.size(); ++i) in[i] = static_cast<float>(i);
    ring.push(in.data(), in.size());

    std::vector<float> out(256);
    const std::size_t produced = rs.process(ring, out.data(), out.size());
    check(produced == out.size(), "produces the requested frame count");

    // At unity the output is the input delayed by the interpolator's history.
    bool linear = true;
    for (std::size_t i = 1; i < produced; ++i) {
        if (std::fabs((out[i] - out[i - 1]) - 1.0f) > 1e-3f) { linear = false; break; }
    }
    check(linear, "a ramp stays linear through the interpolator at unity");
}

// A ramp cannot validate the interpolator: Catmull-Rom reproduces any linear
// signal exactly even with mis-weighted taps. A sine exercises the curvature
// terms, so a wrong coefficient shows up as excess error.
void testResamplerInterpolatesCurvature()
{
    SpscRing ring;
    ring.prepare(4096);
    AdaptiveResampler rs;
    rs.prepare(64.0, 0.0);

    // Slow enough that a correct 4-point interpolation is very accurate:
    // ~100 samples per cycle at a non-integer ratio, so most output lands
    // between input samples rather than on them.
    constexpr double kStep  = 2.0 * 3.14159265358979 / 100.0;
    constexpr double kRatio = 1.0 / 1.5;      // 2 output per 3 input

    std::vector<float> in(3000);
    for (std::size_t i = 0; i < in.size(); ++i)
        in[i] = static_cast<float>(std::sin(kStep * static_cast<double>(i)));
    ring.push(in.data(), in.size());

    // Drive the ratio directly rather than through the servo.
    for (int i = 0; i < 200000; ++i) rs.updateRatio(64.0 - 1e6);
    const double actualRatio = rs.ratio();

    std::vector<float> out(1000);
    const std::size_t produced = rs.process(ring, out.data(), out.size());
    check(produced > 500, "produces a usable run of output");

    // Compare against the analytic sine at the same fractional positions.
    // history_ starts at input[0..3] and interpolates between [1] and [2], so
    // output n corresponds to input position 1 + n*ratio.
    double worst = 0.0;
    for (std::size_t n = 0; n < produced; ++n) {
        const double pos      = 1.0 + static_cast<double>(n) * actualRatio;
        const double expected = std::sin(kStep * pos);
        const double err      = std::fabs(static_cast<double>(out[n]) - expected);
        if (err > worst) worst = err;
    }

    // Correct Catmull-Rom on this signal stays near 1e-5; a mis-weighted tap
    // pushes the error orders of magnitude higher.
    check(worst < 1.0e-3, "interpolation error stays small on a curved signal");
    if (worst >= 1.0e-3)
        std::fprintf(stderr, "  worst interpolation error: %.6f\n", worst);

    (void)kRatio;
}

void testResamplerSeedsRatioFromPpm()
{
    AdaptiveResampler rs;

    rs.prepare(64.0, -51.0);
    checkNear(rs.ppm(), -51.0, 0.01, "seeds the ratio from the measured offset");
    checkNear(rs.ratio(), 0.999949, 1e-6, "negative ppm gives a ratio below one");

    rs.prepare(64.0, 0.0);
    checkNear(rs.ratio(), 1.0, 1e-12, "an unseeded servo starts at unity");
}

void testResamplerConsumesFasterAboveUnity()
{
    SpscRing ring;
    ring.prepare(4096);
    AdaptiveResampler rs;
    rs.prepare(64.0, 0.0);

    std::vector<float> in(2048, 1.f);
    ring.push(in.data(), in.size());

    // A ratio above one means more input consumed than output produced, which
    // is how a backlog gets drained.
    rs.updateRatio(1064.0);                 // far above target: ratio rises
    check(rs.ratio() > 1.0, "a full ring pushes the ratio above unity");

    const std::size_t before = ring.size();
    std::vector<float> out(512);
    rs.process(ring, out.data(), out.size());
    const std::size_t consumed = before - ring.size();

    check(consumed > out.size(), "consumes more input than it emits");
}

void testResamplerServoDirection()
{
    AdaptiveResampler rs;
    rs.prepare(64.0, 0.0);

    // Draining: ratio must fall so input is consumed more slowly and the ring
    // refills.
    for (int i = 0; i < 100; ++i) rs.updateRatio(10.0);
    check(rs.ratio() < 1.0, "a draining ring drives the ratio down");

    rs.prepare(64.0, 0.0);
    for (int i = 0; i < 100; ++i) rs.updateRatio(200.0);
    check(rs.ratio() > 1.0, "a filling ring drives the ratio up");
}

void testResamplerRatioStaysBounded()
{
    AdaptiveResampler rs;
    rs.prepare(64.0, 0.0);

    // A stalled producer would peg the error forever. The ratio must stay near
    // unity rather than pitch-shifting audibly.
    for (int i = 0; i < 1'000'000; ++i) rs.updateRatio(0.0);
    check(rs.ratio() >= 0.99, "the ratio floor holds under a pegged error");

    rs.prepare(64.0, 0.0);
    for (int i = 0; i < 1'000'000; ++i) rs.updateRatio(100000.0);
    check(rs.ratio() <= 1.01, "the ratio ceiling holds under a pegged error");
}

void testResamplerHandlesEmptyRing()
{
    SpscRing ring;
    ring.prepare(256);
    AdaptiveResampler rs;
    rs.prepare(64.0, -51.0);

    std::vector<float> out(128, -1.f);
    check(rs.process(ring, out.data(), out.size()) == 0,
          "an empty ring yields no output rather than reading garbage");

    // Enough to prime the history but not to satisfy the whole request.
    std::vector<float> in(20, 1.f);
    ring.push(in.data(), in.size());
    const std::size_t produced = rs.process(ring, out.data(), out.size());
    check(produced < out.size(), "a starved ring reports a shortfall");
}

// The end-to-end case this whole branch exists for: a producer running
// ~51 ppm slow against a consumer at nominal rate. Without correction the ring
// drains to nothing; with the servo it must hold near the target indefinitely.
void testResamplerCancelsMeasuredDrift()
{
    SpscRing ring;
    ring.prepare(1024);

    constexpr double kTargetFill = 64.0;
    AdaptiveResampler rs;
    rs.prepare(kTargetFill, -51.0);

    // Prime the ring to the target so the servo starts at zero error.
    std::vector<float> seed(static_cast<std::size_t>(kTargetFill), 0.f);
    ring.push(seed.data(), seed.size());

    // Capture supplies 128 frames per block; playback asks for 128. The
    // producer is short by 51 ppm, accumulated as a fractional debt.
    constexpr std::size_t kBlock  = 128;
    constexpr std::size_t kBlocks = 6000;    // ~16 s of audio at 48 kHz
    const double producerRate = 1.0 - 51.0e-6;

    double        debt    = 0.0;
    std::size_t   starved = 0;
    double        phase   = 0.0;
    std::vector<float> out(kBlock);

    for (std::size_t b = 0; b < kBlocks; ++b) {
        // Producer: 128 frames minus the accumulating shortfall.
        debt += kBlock * producerRate;
        const std::size_t toPush = static_cast<std::size_t>(debt);
        debt -= static_cast<double>(toPush);

        std::vector<float> in(toPush);
        for (std::size_t i = 0; i < toPush; ++i) {
            in[i] = static_cast<float>(std::sin(phase));
            phase += 0.01;
        }
        ring.push(in.data(), in.size());

        // The servo is fed the occupancy that will remain once this block has
        // been consumed, so the target means steady-state depth rather than
        // depth measured mid-cycle.
        rs.updateRatio(static_cast<double>(ring.size()) - static_cast<double>(kBlock));

        if (rs.process(ring, out.data(), out.size()) < out.size())
            ++starved;
    }

    check(starved == 0, "the servo prevents starvation over a long run");

    // Occupancy holding near the target is the real proof of lock: it is the
    // controlled quantity, and a stable fill is only possible if the ratio is
    // cancelling the offset. The instantaneous ratio is noisier, since the
    // servo continually hunts within a narrow band, so it gets a loose bound.
    //
    // Measured here after the final pull, which is already the post-pull
    // occupancy the setpoint refers to -- no block subtraction.
    checkNear(static_cast<double>(ring.size()), kTargetFill, 12.0,
              "occupancy holds near the target");
    checkNear(rs.ppm(), -51.0, 40.0, "the ratio stays in the region of the offset");
}

// Without the servo the same scenario must fail, otherwise the test above
// proves nothing about the correction actually doing the work.
void testUncorrectedDriftStarves()
{
    SpscRing ring;
    ring.prepare(1024);

    AdaptiveResampler rs;
    rs.prepare(64.0, 0.0);                  // no seed, and never updated

    std::vector<float> seed(64, 0.f);
    ring.push(seed.data(), seed.size());

    constexpr std::size_t kBlock  = 128;
    const double producerRate = 1.0 - 51.0e-6;

    double      debt    = 0.0;
    std::size_t starved = 0;
    std::vector<float> out(kBlock);

    // Long enough for a 51 ppm deficit to consume the 64-frame seed: at
    // ~0.0065 frames lost per block that needs roughly 10k blocks, so run
    // well past it.
    for (std::size_t b = 0; b < 30000; ++b) {
        debt += kBlock * producerRate;
        const std::size_t toPush = static_cast<std::size_t>(debt);
        debt -= static_cast<double>(toPush);

        std::vector<float> in(toPush, 0.5f);
        ring.push(in.data(), in.size());

        // Deliberately no updateRatio(): the ratio stays pinned at 1.0.
        if (rs.process(ring, out.data(), out.size()) < out.size())
            ++starved;
    }

    check(starved > 0, "an uncorrected 51 ppm offset does starve the ring");
}

} // namespace

int main()
{
    testRingCapacityRounding();
    testRingPushPop();
    testRingShortWriteWhenFull();
    testRingShortReadWhenEmpty();
    testRingWrapAround();
    testRingPeekAndDiscard();
    testRingClear();
    testRingConcurrentTransfer();

    testResamplerPassesUnityRatio();
    testResamplerInterpolatesCurvature();
    testResamplerSeedsRatioFromPpm();
    testResamplerConsumesFasterAboveUnity();
    testResamplerServoDirection();
    testResamplerRatioStaysBounded();
    testResamplerHandlesEmptyRing();
    testResamplerCancelsMeasuredDrift();
    testUncorrectedDriftStarves();

    if (failures != 0) {
        std::fprintf(stderr, "clock decoupling: FAIL (%d)\n", failures);
        return 1;
    }

    std::fprintf(stdout, "clock decoupling: PASS\n");
    return 0;
}

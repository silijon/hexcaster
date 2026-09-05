// Covers the realtime-safe observation pieces behind the Pi 5 I2S DMA
// mitigation: the event ring the audio thread publishes into, and the drift
// estimator that reads it. Both are header-only and free of ALSA, so this
// runs anywhere. See docs/PI5_I2S_DMA_FAILURE.md.

#include "engine_stats.h"
#include "drift_monitor.h"

#include <cmath>
#include <cstdio>
#include <cstring>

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
        std::fprintf(stderr, "FAIL: %s (expected %.4f, got %.4f)\n",
                     what, expected, actual);
        ++failures;
    }
}

using hexcaster::EngineEvent;
using hexcaster::EngineEventKind;
using hexcaster::EngineStats;

// --- Counters -------------------------------------------------------------

void testCounters()
{
    EngineStats stats;

    check(stats.captureXruns() == 0,        "counters start at zero");
    check(stats.playbackRestarts() == 0,    "restart counter starts at zero");

    stats.countCaptureXrun();
    stats.countCaptureXrun();
    stats.countPlaybackStarved();
    check(stats.captureXruns() == 2,        "capture xruns accumulate");
    check(stats.playbackStarvations() == 1, "starvations accumulate");
    check(stats.forwards() == 0,            "unrelated counters stay put");
}

void testCycleTiming()
{
    EngineStats stats;

    stats.recordCycle(1000);
    stats.recordCycle(5000);
    stats.recordCycle(2000);

    check(stats.lastCycleNs() == 2000, "last cycle is the most recent");
    check(stats.maxCycleNs()  == 5000, "max cycle is the peak, not the last");

    // Taking the max resets it, so each report window measures its own peak.
    check(stats.takeMaxCycleNs() == 5000, "take returns the peak");
    check(stats.maxCycleNs()     == 0,    "take resets the peak");

    stats.recordCycle(3000);
    check(stats.maxCycleNs() == 3000, "peak rebuilds after a reset");
}

void testPlaybackFill()
{
    EngineStats stats;

    stats.recordPlaybackFill(256);
    stats.recordPlaybackFill(64);
    stats.recordPlaybackFill(192);

    check(stats.lastPlaybackFill() == 192, "last fill is the most recent");
    check(stats.minPlaybackFill()  == 64,  "min fill is the trough");
}

// --- Event ring -----------------------------------------------------------

void testEventRingBasics()
{
    EngineStats stats;
    EngineEvent out[8];
    uint64_t    dropped = 0;

    check(stats.drain(out, 8, dropped) == 0, "empty ring drains nothing");
    check(dropped == 0,                      "empty ring drops nothing");

    stats.pushEvent(111, EngineEventKind::CaptureXrun, -32, 7);
    stats.pushEvent(222, EngineEventKind::PlaybackStarved, 0, 64);

    const unsigned n = stats.drain(out, 8, dropped);
    check(n == 2,       "drains both events");
    check(dropped == 0, "no drops within capacity");

    check(out[0].timestampNs == 111,                            "first timestamp");
    check(out[0].kind == EngineEventKind::CaptureXrun,           "first kind");
    check(out[0].err == -32,                                    "first errno");
    check(out[0].detail == 7,                                   "first detail");
    check(out[1].kind == EngineEventKind::PlaybackStarved,       "second kind");
    check(out[1].detail == 64,                                  "second detail");

    // Draining consumes: a second drain sees nothing new.
    check(stats.drain(out, 8, dropped) == 0, "drain consumes events");
}

void testEventRingPartialDrain()
{
    EngineStats stats;
    EngineEvent out[2];
    uint64_t    dropped = 0;

    for (int i = 0; i < 5; ++i)
        stats.pushEvent(static_cast<uint64_t>(i), EngineEventKind::ShortRead, 0, i);

    check(stats.drain(out, 2, dropped) == 2, "honors the caller's max");
    check(out[0].detail == 0 && out[1].detail == 1, "drains oldest first");

    check(stats.drain(out, 2, dropped) == 2, "continues from where it stopped");
    check(out[0].detail == 2 && out[1].detail == 3, "order is preserved");

    check(stats.drain(out, 2, dropped) == 1, "drains the remainder");
    check(out[0].detail == 4,                "last event is the newest");
}

void testEventRingOverflow()
{
    EngineStats stats;
    const unsigned capacity = EngineStats::kEventCapacity;

    // Overrun the ring by 10 events without draining. The audio thread must
    // never block, so the oldest unread entries are overwritten instead.
    const unsigned pushed = capacity + 10;
    for (unsigned i = 0; i < pushed; ++i)
        stats.pushEvent(i, EngineEventKind::Interrupted, 0, static_cast<long>(i));

    EngineEvent out[EngineStats::kEventCapacity];
    uint64_t    dropped = 0;
    const unsigned n = stats.drain(out, capacity, dropped);

    check(n == capacity, "overflowed ring drains a full capacity");
    check(dropped == 10, "reports exactly the number of lost events");

    // What survives is the newest window, so the most recent evidence is kept.
    check(out[0].detail == 10,
          "oldest surviving event follows the dropped ones");
    check(out[n - 1].detail == static_cast<long>(pushed - 1),
          "newest event survives overflow");

    uint64_t dropped2 = 0;
    check(stats.drain(out, capacity, dropped2) == 0, "ring is empty after drain");
    check(dropped2 == 0,                             "drop count is not resurfaced");
}

void testEventNames()
{
    // The monitor logs these strings; an unnamed kind would print "unknown".
    const EngineEventKind kinds[] = {
        EngineEventKind::CaptureXrun,
        EngineEventKind::CaptureRecoverFailed,
        EngineEventKind::PlaybackStarved,
        EngineEventKind::PlaybackError,
        EngineEventKind::Suspended,
        EngineEventKind::ShortRead,
        EngineEventKind::Interrupted,
    };

    for (const auto k : kinds) {
        const char* name = EngineStats::eventName(k);
        check(name != nullptr && name[0] != '\0' &&
              std::strcmp(name, "unknown") != 0,
              "every event kind has a name");
    }
}

// --- Drift estimation -----------------------------------------------------

// The slope fit is private to DriftMonitor, so exercise it the way the
// monitor does: feed samples and read back the reported ppm.
class SlopeProbe final : public hexcaster::DriftMonitor {
public:
    SlopeProbe(EngineStats& stats, unsigned int rate)
        : hexcaster::DriftMonitor(stats, rate) {}

    using hexcaster::DriftMonitor::pushSample;
    using hexcaster::DriftMonitor::estimatePpm;
};

void testDriftNeedsEnoughSamples()
{
    EngineStats stats;
    SlopeProbe  probe(stats, 48000);
    double      ppm = 0.0;

    check(!probe.estimatePpm(ppm), "no estimate without samples");

    // A handful of samples is not enough to trust a slope.
    for (int i = 0; i < 5; ++i)
        probe.pushSample(static_cast<double>(i), 128.0, 0);

    check(!probe.estimatePpm(ppm), "no estimate below the sample floor");
}

void testDriftMeasuresSlope()
{
    EngineStats stats;
    SlopeProbe  probe(stats, 48000);

    // Playback occupancy falling by 0.48 frames/s at 48 kHz is -10 ppm:
    // the DAC is consuming faster than capture supplies.
    for (int i = 0; i < 60; ++i) {
        const double t = static_cast<double>(i);
        probe.pushSample(t, 256.0 - 0.48 * t, 0);
    }

    double ppm = 0.0;
    check(probe.estimatePpm(ppm), "estimates a slope from a full window");
    checkNear(ppm, -10.0, 0.01, "negative drift when playback outruns capture");
}

void testDriftIgnoresResyncDiscontinuity()
{
    EngineStats stats;
    SlopeProbe  probe(stats, 48000);

    // A starvation resync jumps occupancy back up. Fitting across that step
    // would measure the correction rather than the clock difference, so a
    // window containing one must not report a drift figure.
    for (int i = 0; i < 30; ++i)
        probe.pushSample(static_cast<double>(i), 256.0 - 2.0 * i, 0);
    for (int i = 30; i < 60; ++i)
        probe.pushSample(static_cast<double>(i), 256.0 - 2.0 * (i - 30), 1);

    double ppm = 0.0;
    check(!probe.estimatePpm(ppm), "no estimate across a pointer resync");

    // Once the resync scrolls out of the window, estimates resume.
    for (int i = 60; i < 200; ++i)
        probe.pushSample(static_cast<double>(i), 100.0 + 0.48 * (i - 60), 1);

    check(probe.estimatePpm(ppm), "estimates resume past the discontinuity");
    checkNear(ppm, 10.0, 0.01, "positive drift when capture outruns playback");
}

void testDriftFlatSignal()
{
    EngineStats stats;
    SlopeProbe  probe(stats, 48000);

    // Matched clocks: occupancy holds steady, so drift is ~0 ppm. This is the
    // signature that says the first xrun was a scheduling miss, not drift.
    for (int i = 0; i < 60; ++i)
        probe.pushSample(static_cast<double>(i), 192.0, 0);

    double ppm = 0.0;
    check(probe.estimatePpm(ppm), "estimates a slope for a flat signal");
    checkNear(ppm, 0.0, 1e-9, "flat occupancy reports no drift");
}

} // namespace

int main()
{
    testCounters();
    testCycleTiming();
    testPlaybackFill();

    testEventRingBasics();
    testEventRingPartialDrain();
    testEventRingOverflow();
    testEventNames();

    testDriftNeedsEnoughSamples();
    testDriftMeasuresSlope();
    testDriftIgnoresResyncDiscontinuity();
    testDriftFlatSignal();

    if (failures != 0) {
        std::fprintf(stderr, "engine stats and drift estimation: FAIL (%d)\n", failures);
        return 1;
    }

    std::fprintf(stdout, "engine stats and drift estimation: PASS\n");
    return 0;
}

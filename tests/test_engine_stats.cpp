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

// The estimator is private to DriftMonitor, so exercise it the way the monitor
// does: feed resync events and read back the reported ppm.
class DriftProbe final : public hexcaster::DriftMonitor {
public:
    DriftProbe(EngineStats& stats, unsigned int rate)
        : hexcaster::DriftMonitor(stats, rate) {}

    using hexcaster::DriftMonitor::pushResync;
    using hexcaster::DriftMonitor::estimatePpm;
};

void testDriftNeedsTwoIntervals()
{
    EngineStats stats;
    DriftProbe  probe(stats, 48000);
    double      ppm = 0.0;

    check(!probe.estimatePpm(ppm), "no estimate before any resync");

    probe.pushResync(100.0, 128.0);
    check(!probe.estimatePpm(ppm), "one resync gives no interval");

    probe.pushResync(152.8, 128.0);
    check(!probe.estimatePpm(ppm), "one interval is not yet enough");

    probe.pushResync(205.6, 128.0);
    check(probe.estimatePpm(ppm), "two intervals support an estimate");
}

// The measured hardware behaviour: 128 frames of headroom lost every 52.8 s is
// 2.42 frames/s, which is -50.5 ppm. Playback outruns capture, so the sign is
// negative. See docs/PI5_I2S_DMA_FAILURE.md.
void testDriftFrom128FrameRun()
{
    EngineStats stats;
    DriftProbe  probe(stats, 48000);

    double t = 4130.758;
    probe.pushResync(t, 144.0);
    for (const double interval : { 52.89, 52.22, 52.28, 52.15 }) {
        t += interval;
        probe.pushResync(t, 128.0);
    }

    double ppm = 0.0;
    check(probe.estimatePpm(ppm), "estimates from the 128-frame run");
    checkNear(ppm, -50.5, 1.0, "recovers roughly -50 ppm at 128 frames");
}

// The same clocks at 64 frames: half the headroom, so half the interval. The
// ppm figure must come out the same, which is what makes it a property of the
// hardware rather than of the buffer size.
void testDriftIsIndependentOfBufferSize()
{
    EngineStats stats;
    DriftProbe  probe(stats, 48000);

    double t = 4407.919;
    probe.pushResync(t, 64.0);
    for (const double interval : { 26.20, 26.04, 25.99, 26.05, 25.97, 25.85 }) {
        t += interval;
        probe.pushResync(t, 64.0);
    }

    double ppm = 0.0;
    check(probe.estimatePpm(ppm), "estimates from the 64-frame run");
    checkNear(ppm, -50.5, 1.5, "same drift reported at half the buffer size");
}

// The run rarely begins exactly at a resync, so the first interval is short by
// however far into it the process started. A mean would be dragged toward the
// truncated value; the median discards it.
void testDriftIgnoresTruncatedFirstInterval()
{
    EngineStats stats;
    DriftProbe  probe(stats, 48000);

    double t = 4392.540;
    probe.pushResync(t, 80.0);
    t += 15.38;                       // short: the run started mid-interval
    probe.pushResync(t, 64.0);
    for (const double interval : { 26.20, 26.04, 25.99, 26.05, 25.97 }) {
        t += interval;
        probe.pushResync(t, 64.0);
    }

    double ppm = 0.0;
    check(probe.estimatePpm(ppm), "estimates despite a truncated first interval");
    checkNear(ppm, -50.5, 1.5, "startup transient does not skew the estimate");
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

    testDriftNeedsTwoIntervals();
    testDriftFrom128FrameRun();
    testDriftIsIndependentOfBufferSize();
    testDriftIgnoresTruncatedFirstInterval();

    if (failures != 0) {
        std::fprintf(stderr, "engine stats and drift estimation: FAIL (%d)\n", failures);
        return 1;
    }

    std::fprintf(stdout, "engine stats and drift estimation: PASS\n");
    return 0;
}

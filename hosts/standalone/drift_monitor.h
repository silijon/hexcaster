#pragma once

#include "engine_stats.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <thread>

namespace hexcaster {

/**
 * DriftMonitor: estimates the capture-vs-playback clock offset.
 *
 * The iRig (USB) and HiFiBerry (I2S) have independent hardware clocks. Both
 * nominally run at 48 kHz, but their true rates differ by some parts per
 * million. The audio loop reads and writes the same frame count every cycle,
 * so that difference shows up as a steady drift in playback buffer occupancy
 * until the buffer runs dry.
 *
 * The offset is measured from how often the buffer starves. Each starvation
 * arrives after the drift has eaten one buffer's worth of headroom, so the
 * headroom divided by the interval between starvations is the rate difference
 * directly. Regular intervals mean clock drift; irregular ones mean scheduling
 * misses. Answering that question is the point of the exercise -- see
 * docs/PI5_I2S_DMA_FAILURE.md.
 *
 * Occupancy is deliberately not fitted. It is sampled at an arbitrary point in
 * the read/write cycle, so it reads as a quantized near-constant and its slope
 * is noise; the first hardware runs produced estimates scattered from 0 to
 * -77 ppm that way, against a true value near -51 ppm.
 *
 * Runs on its own thread at a low rate. Never touches the audio thread beyond
 * relaxed atomic loads, and does all logging itself so the audio path stays
 * free of I/O.
 */
class DriftMonitor {
public:
    DriftMonitor(EngineStats& stats, unsigned int sampleRate)
        : stats_(stats), sampleRate_(sampleRate ? sampleRate : 48000) {}

    // Not virtual: this is never owned or deleted through a base pointer.
    // Tests derive from it only to reach the pushSample/estimatePpm seam.
    ~DriftMonitor() { stop(); }

    DriftMonitor(const DriftMonitor&)            = delete;
    DriftMonitor& operator=(const DriftMonitor&) = delete;

    void start()
    {
        if (thread_.joinable()) return;
        running_.store(true, std::memory_order_release);
        thread_ = std::thread([this]{ loop(); });
    }

    void stop()
    {
        if (!thread_.joinable()) return;
        running_.store(false, std::memory_order_release);
        thread_.join();
        reportSummary();
    }

protected:
    /**
     * Record a pointer resync: `skipped` frames were dropped to re-seat the
     * application pointer after the buffer ran dry, at `seconds`.
     */
    void pushResync(double seconds, double skipped)
    {
        if (haveLastResync_) {
            const double interval = seconds - lastResyncSeconds_;
            if (interval > 0.0) {
                // Each interval drains one buffer's worth of headroom, so the
                // headroom divided by the time to lose it is the rate at which
                // playback outruns capture.
                const double framesPerSecond = lastResyncSkipped_ / interval;
                if (resyncCount_ < kResyncWindow) {
                    rates_[resyncCount_++] = framesPerSecond;
                } else {
                    for (unsigned i = 1; i < kResyncWindow; ++i)
                        rates_[i - 1] = rates_[i];
                    rates_[kResyncWindow - 1] = framesPerSecond;
                }
            }
        }

        lastResyncSeconds_ = seconds;
        lastResyncSkipped_ = skipped;
        haveLastResync_    = true;
    }

    /**
     * Current drift estimate in ppm, or false when there is not yet enough
     * evidence for one.
     *
     * The estimate comes from how often the buffer starves, not from a slope
     * through occupancy. Occupancy is sampled at an arbitrary point in the
     * read/write cycle, so it reads as a quantized near-constant (one period,
     * jumping to a full buffer around a resync) and carries almost no usable
     * slope. The interval between resyncs, by contrast, is the drift integrated
     * over a whole buffer of headroom, and measures it directly.
     *
     * A negative figure means playback consumes faster than capture supplies.
     */
    bool estimatePpm(double& ppm) const
    {
        if (resyncCount_ < kMinResyncs) return false;

        // Median rather than mean: the first interval after startup is
        // truncated by however far into it the run began.
        double sorted[kResyncWindow];
        for (unsigned i = 0; i < resyncCount_; ++i) sorted[i] = rates_[i];
        for (unsigned i = 1; i < resyncCount_; ++i) {
            const double key = sorted[i];
            unsigned j = i;
            while (j > 0 && sorted[j - 1] > key) { sorted[j] = sorted[j - 1]; --j; }
            sorted[j] = key;
        }

        const double median = (resyncCount_ % 2 == 1)
            ? sorted[resyncCount_ / 2]
            : 0.5 * (sorted[resyncCount_ / 2 - 1] + sorted[resyncCount_ / 2]);

        ppm = -median / static_cast<double>(sampleRate_) * 1e6;
        return true;
    }

private:

    void loop()
    {
        const uint64_t startNs = nowNs();
        uint64_t nextReportNs  = startNs + kReportIntervalNs;

        while (running_.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(kSampleIntervalMs));
            if (!running_.load(std::memory_order_acquire)) break;

            const uint64_t t = nowNs();

            // Draining the ring is what advances the drift estimate: resync
            // events carry the timing it is built from.
            drainEvents();

            if (t >= nextReportNs) {
                report();
                nextReportNs = t + kReportIntervalNs;
            }
        }
    }

    /** Drain the audio thread's event ring and log each entry. */
    void drainEvents()
    {
        EngineEvent buf[32];
        uint64_t    dropped = 0;

        while (true) {
            const unsigned n = stats_.drain(buf, 32, dropped);

            if (dropped > 0) {
                std::fprintf(stderr, "[drift] %llu event(s) lost to ring overflow\n",
                             static_cast<unsigned long long>(dropped));
            }
            if (n == 0) break;

            for (unsigned i = 0; i < n; ++i) {
                const double seconds =
                    static_cast<double>(buf[i].timestampNs) / 1e9;

                std::fprintf(stderr, "[drift] t=%.3fs %s err=%d detail=%ld\n",
                             seconds, EngineStats::eventName(buf[i].kind),
                             buf[i].err, buf[i].detail);

                // Resync spacing is what the drift estimate is built from.
                if (buf[i].kind == EngineEventKind::PlaybackStarved) {
                    pushResync(seconds, static_cast<double>(buf[i].detail));
                }
            }
            if (n < 32) break;
        }
    }

    void report()
    {
        const uint64_t maxCycleNs = stats_.takeMaxCycleNs();

        double ppm = 0.0;
        if (estimatePpm(ppm)) {
            const double fps = ppm * static_cast<double>(sampleRate_) / 1e6;
            lastPpm_    = ppm;
            havePpm_    = true;
            std::fprintf(stderr,
                "[drift] drift=%+.2f ppm (%+.2f frames/s)  fill=%ld min=%ld  "
                "starved=%llu forwards=%llu capture-xruns=%llu  peak-cycle=%.2f ms\n",
                ppm, fps, stats_.lastPlaybackFill(), stats_.minPlaybackFill(),
                static_cast<unsigned long long>(stats_.playbackStarvations()),
                static_cast<unsigned long long>(stats_.forwards()),
                static_cast<unsigned long long>(stats_.captureXruns()),
                static_cast<double>(maxCycleNs) / 1e6);
        } else {
            std::fprintf(stderr,
                "[drift] drift=(pending)  fill=%ld min=%ld  "
                "starved=%llu forwards=%llu capture-xruns=%llu  peak-cycle=%.2f ms\n",
                stats_.lastPlaybackFill(), stats_.minPlaybackFill(),
                static_cast<unsigned long long>(stats_.playbackStarvations()),
                static_cast<unsigned long long>(stats_.forwards()),
                static_cast<unsigned long long>(stats_.captureXruns()),
                static_cast<double>(maxCycleNs) / 1e6);
        }

        // Decoupled mode only: the resampler servo's view. A held ring fill
        // and a servo ppm near the measured offset are what "locked" looks
        // like in a soak log.
        if (stats_.lastRingFill() != 0 || stats_.servoPpm() != 0.0) {
            std::fprintf(stderr,
                "[drift] servo=%+.2f ppm  ring=%ld  ring-starved=%llu ring-overrun=%llu\n",
                stats_.servoPpm(), stats_.lastRingFill(),
                static_cast<unsigned long long>(stats_.ringStarvations()),
                static_cast<unsigned long long>(stats_.ringOverruns()));
        }
    }

    void reportSummary()
    {
        drainEvents();

        std::fprintf(stderr,
            "[drift] summary: capture-xruns=%llu playback-starvations=%llu "
            "forwards=%llu short-reads=%llu interrupts=%llu suspends=%llu\n",
            static_cast<unsigned long long>(stats_.captureXruns()),
            static_cast<unsigned long long>(stats_.playbackStarvations()),
            static_cast<unsigned long long>(stats_.forwards()),
            static_cast<unsigned long long>(stats_.shortReads()),
            static_cast<unsigned long long>(stats_.interrupts()),
            static_cast<unsigned long long>(stats_.suspends()));

        if (havePpm_) {
            std::fprintf(stderr, "[drift] summary: last drift estimate %+.2f ppm\n",
                         lastPpm_);
        }

        std::fprintf(stderr,
            "[drift] summary: frames read=%llu written=%llu  min playback fill=%ld\n",
            static_cast<unsigned long long>(stats_.framesRead()),
            static_cast<unsigned long long>(stats_.framesWritten()),
            stats_.minPlaybackFill());

        if (stats_.lastRingFill() != 0 || stats_.servoPpm() != 0.0) {
            std::fprintf(stderr,
                "[drift] summary: servo=%+.2f ppm  ring-starved=%llu ring-overrun=%llu\n",
                stats_.servoPpm(),
                static_cast<unsigned long long>(stats_.ringStarvations()),
                static_cast<unsigned long long>(stats_.ringOverruns()));
        }

        // This must be zero. A non-zero value means the playback stream was
        // restarted, which is the sequence that oopses the Pi 5 kernel.
        const uint64_t restarts = stats_.playbackRestarts();
        std::fprintf(stderr, "[drift] summary: playback DMA restarts=%llu%s\n",
                     static_cast<unsigned long long>(restarts),
                     restarts == 0 ? " (expected)" : "  *** UNSAFE ***");
    }

    static uint64_t nowNs()
    {
        struct timespec ts{};
        clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
        return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull +
               static_cast<uint64_t>(ts.tv_nsec);
    }

    static constexpr unsigned kSampleIntervalMs = 1000;
    static constexpr uint64_t kReportIntervalNs = 30ull * 1000000000ull;

    // Resync intervals retained for the drift estimate, and the minimum needed
    // before reporting one. Two intervals require three resyncs.
    static constexpr unsigned kResyncWindow = 16;
    static constexpr unsigned kMinResyncs   = 2;

    double   rates_[kResyncWindow]{};
    unsigned resyncCount_       = 0;
    double   lastResyncSeconds_ = 0.0;
    double   lastResyncSkipped_ = 0.0;
    bool     haveLastResync_    = false;

    EngineStats&      stats_;
    unsigned int      sampleRate_;
    double            lastPpm_  = 0.0;
    bool              havePpm_  = false;
    std::atomic<bool> running_{ false };
    std::thread       thread_;
};

} // namespace hexcaster

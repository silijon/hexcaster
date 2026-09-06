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
 * This samples the occupancy the audio thread publishes and fits a line to it.
 * The slope in frames per second, divided by the sample rate, is the offset in
 * ppm. A monotonic slope means clock drift; a flat trend punctuated by sudden
 * drops means scheduling misses instead. Answering that question is the point
 * of the exercise -- see docs/PI5_I2S_DMA_FAILURE.md.
 *
 * Runs on its own thread at a low rate. Never touches the audio thread beyond
 * relaxed atomic loads, and does all logging itself so the audio path stays
 * free of I/O.
 */
class DriftMonitor {
public:
    /** Samples retained for the fit. At 1 Hz this is a 120-second window. */
    static constexpr unsigned kWindow = 120;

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
    struct Sample {
        double   seconds = 0.0;
        double   fill    = 0.0;
        uint64_t forwards = 0;
    };

    /** Append one occupancy observation to the fit window. */
    void pushSample(double seconds, double fill, uint64_t forwards)
    {
        push(Sample{ seconds, fill, forwards });
    }

    /**
     * Current drift estimate in ppm, or false when the window cannot support
     * one (too few samples, or a pointer resync inside it).
     */
    bool estimatePpm(double& ppm) const
    {
        double framesPerSecond = 0.0;
        if (!slope(framesPerSecond)) return false;
        ppm = framesPerSecond / static_cast<double>(sampleRate_) * 1e6;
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
            push(Sample{
                static_cast<double>(t - startNs) / 1e9,
                static_cast<double>(stats_.lastPlaybackFill()),
                stats_.forwards()
            });

            drainEvents();

            if (t >= nextReportNs) {
                report();
                nextReportNs = t + kReportIntervalNs;
            }
        }
    }

    void push(const Sample& s)
    {
        if (count_ < kWindow) {
            samples_[count_++] = s;
        } else {
            for (unsigned i = 1; i < kWindow; ++i)
                samples_[i - 1] = samples_[i];
            samples_[kWindow - 1] = s;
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
                std::fprintf(stderr, "[drift] t=%.3fs %s err=%d detail=%ld\n",
                             static_cast<double>(buf[i].timestampNs) / 1e9,
                             EngineStats::eventName(buf[i].kind),
                             buf[i].err, buf[i].detail);
            }
            if (n < 32) break;
        }
    }

    /**
     * Least-squares slope of fill over the window, in frames per second.
     *
     * A resync is a step discontinuity in occupancy, so fitting across one
     * would measure the correction rather than the clock difference. Rather
     * than discard any window containing one, this fits the longest run of
     * samples between resyncs. That matters because a large drift starves the
     * buffer more often than the window is long: refusing to fit across a
     * resync would then never produce an estimate at exactly the times the
     * drift is worth reporting.
     */
    bool slope(double& framesPerSecond) const
    {
        if (count_ < kMinSamples) return false;

        // Find the longest span sharing a single forward count. The counter is
        // monotonic, so equal endpoints imply no resync anywhere between them.
        unsigned bestBegin = 0, bestLen = 0;
        unsigned runBegin  = 0;
        for (unsigned i = 1; i <= count_; ++i) {
            if (i == count_ || samples_[i].forwards != samples_[runBegin].forwards) {
                const unsigned len = i - runBegin;
                if (len > bestLen) { bestLen = len; bestBegin = runBegin; }
                runBegin = i;
            }
        }

        if (bestLen < kMinSamples) return false;

        double sumX = 0, sumY = 0, sumXX = 0, sumXY = 0;
        for (unsigned i = bestBegin; i < bestBegin + bestLen; ++i) {
            const double x = samples_[i].seconds;
            const double y = samples_[i].fill;
            sumX += x; sumY += y; sumXX += x * x; sumXY += x * y;
        }

        const double n     = static_cast<double>(bestLen);
        const double denom = n * sumXX - sumX * sumX;
        if (denom == 0.0) return false;

        framesPerSecond = (n * sumXY - sumX * sumY) / denom;
        return true;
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
    static constexpr unsigned kMinSamples       = 20;

    EngineStats&      stats_;
    unsigned int      sampleRate_;
    Sample            samples_[kWindow]{};
    unsigned          count_    = 0;
    double            lastPpm_  = 0.0;
    bool              havePpm_  = false;
    std::atomic<bool> running_{ false };
    std::thread       thread_;
};

} // namespace hexcaster

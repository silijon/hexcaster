#pragma once

#include <atomic>
#include <cstdint>

namespace hexcaster {

/**
 * EngineStats: real-time-safe observation of the ALSA audio loop.
 *
 * Follows the LevelMeter idiom: the audio thread only performs relaxed atomic
 * stores/increments; any thread may read. No allocation, no locks, no I/O.
 *
 * Two kinds of state live here:
 *   - Counters and gauges, published per block for the TUI and drift monitor.
 *   - A fixed-capacity event ring, so the audio thread can record *why*
 *     something happened without calling fprintf. The monitor thread drains it.
 *
 * The counters exist to answer the two questions in
 * docs/PI5_I2S_DMA_FAILURE.md: whether the playback stream ever starves, and
 * whether the DMA restart path was ever entered.
 */

/** Why an event was recorded. Kept small and POD for the lock-free ring. */
enum class EngineEventKind : uint8_t {
    CaptureXrun,          // capture overrun (-EPIPE), recovered by prepare
    CaptureRecoverFailed, // capture prepare failed -- fatal
    PlaybackStarved,      // playback ran dry; appl_ptr resynced via forward
    PlaybackError,        // unexpected playback error -- fatal, never recovered
    Suspended,            // -ESTRPIPE; resume attempted
    ShortRead,            // partial capture block, dropped
    Interrupted,          // -EINTR / -EAGAIN, retried
};

/** One recorded event. POD so the ring needs no construction or destruction. */
struct EngineEvent {
    uint64_t        timestampNs = 0;
    EngineEventKind kind        = EngineEventKind::CaptureXrun;
    int             err         = 0;   // ALSA/errno code, 0 when not applicable
    long            detail      = 0;   // kind-specific (e.g. frames skipped)
};

class EngineStats {
public:
    /** Ring capacity. Power of two; overflow drops oldest-unread events. */
    static constexpr unsigned kEventCapacity = 256;

    // --- Counters (audio thread increments, any thread reads) ---------------

    void countCaptureXrun()       { bump(captureXruns_); }
    void countPlaybackStarved()   { bump(playbackStarvations_); }
    void countForward()           { bump(forwards_); }
    void countShortRead()         { bump(shortReads_); }
    void countInterrupted()       { bump(interrupts_); }
    void countSuspend()           { bump(suspends_); }

    /**
     * Records that the playback stream was dropped/prepared/restarted.
     *
     * This must stay zero for the lifetime of the process. A non-zero value
     * means the Pi 5 RP1 DesignWare DMA restart path was entered, which is the
     * exact sequence that oopses the kernel (raspberrypi/linux#7320, #7322).
     * The soak tests assert on this counter.
     */
    void countPlaybackRestart()   { bump(playbackRestarts_); }

    uint64_t captureXruns()       const { return load(captureXruns_); }
    uint64_t playbackStarvations() const { return load(playbackStarvations_); }
    uint64_t forwards()           const { return load(forwards_); }
    uint64_t shortReads()         const { return load(shortReads_); }
    uint64_t interrupts()         const { return load(interrupts_); }
    uint64_t suspends()           const { return load(suspends_); }
    uint64_t playbackRestarts()   const { return load(playbackRestarts_); }

    // --- Cycle timing -------------------------------------------------------

    /** Publish the duration of one read+DSP+write cycle. */
    void recordCycle(uint64_t ns)
    {
        lastCycleNs_.store(ns, std::memory_order_relaxed);
        // Monotonic max; only the audio thread writes, so a plain compare is safe.
        if (ns > maxCycleNs_.load(std::memory_order_relaxed))
            maxCycleNs_.store(ns, std::memory_order_relaxed);
    }

    uint64_t lastCycleNs() const { return lastCycleNs_.load(std::memory_order_relaxed); }
    uint64_t maxCycleNs()  const { return maxCycleNs_.load(std::memory_order_relaxed); }

    /** Reset the running maximum, so the monitor can report per-window peaks. */
    uint64_t takeMaxCycleNs()
    {
        return maxCycleNs_.exchange(0, std::memory_order_relaxed);
    }

    // --- Playback fill ------------------------------------------------------

    /**
     * Publish the current playback buffer occupancy in frames.
     * This is the signal the drift monitor differentiates to estimate the
     * capture-vs-playback clock offset.
     */
    void recordPlaybackFill(long frames)
    {
        lastPlaybackFill_.store(frames, std::memory_order_relaxed);
        if (frames < minPlaybackFill_.load(std::memory_order_relaxed))
            minPlaybackFill_.store(frames, std::memory_order_relaxed);
    }

    long lastPlaybackFill() const { return lastPlaybackFill_.load(std::memory_order_relaxed); }
    long minPlaybackFill()  const { return minPlaybackFill_.load(std::memory_order_relaxed); }

    // --- Cumulative frame counts (feed the drift estimate) ------------------

    void addFramesRead(long n)
    {
        framesRead_.store(framesRead_.load(std::memory_order_relaxed) + n,
                          std::memory_order_relaxed);
    }

    void addFramesWritten(long n)
    {
        framesWritten_.store(framesWritten_.load(std::memory_order_relaxed) + n,
                             std::memory_order_relaxed);
    }

    uint64_t framesRead()    const { return load(framesRead_); }
    uint64_t framesWritten() const { return load(framesWritten_); }

    // --- Event ring ---------------------------------------------------------

    /**
     * Record an event from the audio thread. Wait-free: a single relaxed
     * increment plus a POD store. If the reader falls behind by more than
     * kEventCapacity events, the oldest unread entries are overwritten and
     * drain() reports the gap.
     */
    void pushEvent(uint64_t timestampNs, EngineEventKind kind, int err, long detail = 0)
    {
        const uint64_t seq = writeSeq_.load(std::memory_order_relaxed);
        events_[seq & (kEventCapacity - 1)] = EngineEvent{ timestampNs, kind, err, detail };
        // Release: the slot contents must be visible before the reader sees the
        // sequence number that exposes it.
        writeSeq_.store(seq + 1, std::memory_order_release);
    }

    /**
     * Drain up to `max` events into `out` from the monitor thread.
     * Returns the number written. `dropped` receives the count of events lost
     * to overflow since the previous drain.
     */
    unsigned drain(EngineEvent* out, unsigned max, uint64_t& dropped)
    {
        const uint64_t writeSeq = writeSeq_.load(std::memory_order_acquire);
        uint64_t       readSeq  = readSeq_;

        dropped = 0;
        if (writeSeq - readSeq > kEventCapacity) {
            dropped = (writeSeq - readSeq) - kEventCapacity;
            readSeq = writeSeq - kEventCapacity;
        }

        unsigned n = 0;
        while (readSeq < writeSeq && n < max)
            out[n++] = events_[readSeq++ & (kEventCapacity - 1)];

        readSeq_ = readSeq;
        return n;
    }

    /** Human-readable name for an event kind, for log lines. */
    static const char* eventName(EngineEventKind kind)
    {
        switch (kind) {
            case EngineEventKind::CaptureXrun:          return "capture-xrun";
            case EngineEventKind::CaptureRecoverFailed: return "capture-recover-failed";
            case EngineEventKind::PlaybackStarved:      return "playback-starved";
            case EngineEventKind::PlaybackError:        return "playback-error";
            case EngineEventKind::Suspended:            return "suspended";
            case EngineEventKind::ShortRead:            return "short-read";
            case EngineEventKind::Interrupted:          return "interrupted";
        }
        return "unknown";
    }

private:
    static void bump(std::atomic<uint64_t>& c)
    {
        // Only the audio thread writes these, so a load/store pair is enough
        // and avoids a lock-prefixed read-modify-write in the hot path.
        c.store(c.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    }

    static uint64_t load(const std::atomic<uint64_t>& c)
    {
        return c.load(std::memory_order_relaxed);
    }

    std::atomic<uint64_t> captureXruns_        { 0 };
    std::atomic<uint64_t> playbackStarvations_ { 0 };
    std::atomic<uint64_t> forwards_            { 0 };
    std::atomic<uint64_t> shortReads_          { 0 };
    std::atomic<uint64_t> interrupts_          { 0 };
    std::atomic<uint64_t> suspends_            { 0 };
    std::atomic<uint64_t> playbackRestarts_    { 0 };

    std::atomic<uint64_t> lastCycleNs_         { 0 };
    std::atomic<uint64_t> maxCycleNs_          { 0 };

    std::atomic<long>     lastPlaybackFill_    { 0 };
    std::atomic<long>     minPlaybackFill_     { 1L << 30 };

    std::atomic<uint64_t> framesRead_          { 0 };
    std::atomic<uint64_t> framesWritten_       { 0 };

    EngineEvent           events_[kEventCapacity]{};
    std::atomic<uint64_t> writeSeq_            { 0 };
    uint64_t              readSeq_             = 0;   // monitor thread only
};

} // namespace hexcaster

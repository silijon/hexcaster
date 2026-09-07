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
    RingStarved,          // decoupling ring ran dry; silence emitted
    RingOverrun,          // decoupling ring was full; capture frames dropped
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
    void countRingStarved()       { bump(ringStarvations_); }
    void countRingOverrun()       { bump(ringOverruns_); }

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
    uint64_t ringStarvations()    const { return load(ringStarvations_); }
    uint64_t ringOverruns()       const { return load(ringOverruns_); }
    uint64_t playbackRestarts()   const { return load(playbackRestarts_); }

    // --- Decoupling gauges (zero when the synchronous path is running) ------

    void recordRingFill(long frames)
    {
        lastRingFill_.store(frames, std::memory_order_relaxed);
    }

    void recordServoPpm(double ppm)
    {
        servoPpm_.store(ppm, std::memory_order_relaxed);
    }

    long   lastRingFill() const { return lastRingFill_.load(std::memory_order_relaxed); }
    double servoPpm()     const { return servoPpm_.load(std::memory_order_relaxed); }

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
     * Record an event from a realtime thread. Lock-free and non-blocking.
     *
     * Multi-producer: in decoupled mode the capture and playback threads both
     * push, so a slot is claimed with an atomic increment and published with a
     * per-slot ready sequence. The reader only consumes a slot whose ready
     * marker matches the sequence it expects, so it can never observe a slot
     * that a writer is still filling.
     */
    void pushEvent(uint64_t timestampNs, EngineEventKind kind, int err, long detail = 0)
    {
        const uint64_t seq  = writeSeq_.fetch_add(1, std::memory_order_relaxed);
        Slot&          slot = slots_[seq & (kEventCapacity - 1)];

        // Relaxed atomic fields: a lapping writer can race a slow reader on
        // these, and the reader discards anything a writer could have touched
        // (see drain), but the accesses themselves must still be atomic so
        // that race is defined behaviour. Plain word stores on the targets.
        slot.timestampNs.store(timestampNs, std::memory_order_relaxed);
        slot.kindAndErr.store(packKindErr(kind, err), std::memory_order_relaxed);
        slot.detail.store(detail, std::memory_order_relaxed);

        // Release: the event fields must be visible before the ready marker
        // that exposes them.
        slot.ready.store(seq + 1, std::memory_order_release);
    }

    /**
     * Drain up to `max` events into `out` from the monitor thread.
     * Returns the number written. `dropped` receives the count of events lost
     * to overflow since the previous drain.
     *
     * A slot whose ready marker lags is either still being written or has been
     * lapped; draining stops there and picks up next time.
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

        const uint64_t firstSeq = readSeq;

        unsigned n = 0;
        while (readSeq < writeSeq && n < max) {
            Slot& slot = slots_[readSeq & (kEventCapacity - 1)];

            if (slot.ready.load(std::memory_order_acquire) != readSeq + 1)
                break;   // writer not finished with this slot yet

            out[n].timestampNs = slot.timestampNs.load(std::memory_order_relaxed);
            unpackKindErr(slot.kindAndErr.load(std::memory_order_relaxed),
                          out[n].kind, out[n].err);
            out[n].detail      = slot.detail.load(std::memory_order_relaxed);
            ++n;
            ++readSeq;
        }

        // A copy can only be torn by a writer lapping the slot, and a lap
        // means the write sequence has advanced at least a full capacity past
        // that entry. Re-read the write sequence after copying and discard any
        // copied entries a writer could have reached: they are reported as
        // dropped instead of delivered possibly-garbled.
        const uint64_t writeSeqAfter = writeSeq_.load(std::memory_order_acquire);
        if (writeSeqAfter > kEventCapacity) {
            const uint64_t safeFrom = writeSeqAfter - kEventCapacity;
            if (safeFrom > firstSeq) {
                const uint64_t suspectWide = safeFrom - firstSeq;
                const unsigned suspect = suspectWide < n
                    ? static_cast<unsigned>(suspectWide) : n;
                for (unsigned i = suspect; i < n; ++i)
                    out[i - suspect] = out[i];
                n       -= suspect;
                dropped += suspect;
            }
        }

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
            case EngineEventKind::RingStarved:          return "ring-starved";
            case EngineEventKind::RingOverrun:          return "ring-overrun";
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
    std::atomic<uint64_t> ringStarvations_     { 0 };
    std::atomic<uint64_t> ringOverruns_        { 0 };
    std::atomic<uint64_t> playbackRestarts_    { 0 };

    std::atomic<long>     lastRingFill_        { 0 };
    std::atomic<double>   servoPpm_            { 0.0 };

    std::atomic<uint64_t> lastCycleNs_         { 0 };
    std::atomic<uint64_t> maxCycleNs_          { 0 };

    std::atomic<long>     lastPlaybackFill_    { 0 };
    std::atomic<long>     minPlaybackFill_     { 1L << 30 };

    std::atomic<uint64_t> framesRead_          { 0 };
    std::atomic<uint64_t> framesWritten_       { 0 };

    static uint64_t packKindErr(EngineEventKind kind, int err)
    {
        return (static_cast<uint64_t>(static_cast<uint8_t>(kind)) << 32) |
               static_cast<uint32_t>(err);
    }

    static void unpackKindErr(uint64_t packed, EngineEventKind& kind, int& err)
    {
        kind = static_cast<EngineEventKind>(static_cast<uint8_t>(packed >> 32));
        err  = static_cast<int>(static_cast<uint32_t>(packed));
    }

    struct Slot {
        std::atomic<uint64_t> timestampNs{ 0 };
        std::atomic<uint64_t> kindAndErr { 0 };
        std::atomic<long>     detail     { 0 };
        std::atomic<uint64_t> ready      { 0 };   // seq+1 once complete
    };

    Slot                  slots_[kEventCapacity]{};
    std::atomic<uint64_t> writeSeq_            { 0 };
    uint64_t              readSeq_             = 0;   // monitor thread only
};

} // namespace hexcaster

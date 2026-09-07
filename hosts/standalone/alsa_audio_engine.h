#pragma once

#include "audio_engine.h"
#include "engine_stats.h"
#include "spsc_ring.h"
#include "adaptive_resampler.h"

#include <atomic>
#include <string>
#include <vector>

// Forward-declare ALSA types to avoid pulling alsa/asoundlib.h into consumer headers
struct _snd_pcm;
typedef struct _snd_pcm snd_pcm_t;

namespace hexcaster {

/**
 * AlsaAudioEngine: direct ALSA PCM backend.
 *
 * Opens separate capture and playback handles on independent devices.
 * HexCaster always uses separate ADC (USB input) and DAC (amp board output)
 * devices, so snd_pcm_link() is not used.
 * Runs a blocking read/write loop on the calling thread with optional
 * SCHED_FIFO real-time priority.
 *
 * Channel handling:
 *   - Capture: reads N-channel interleaved audio, extracts config.inputChannel
 *              to a mono float buffer.
 *   - Playback: takes mono float buffer, writes to channels selected by
 *               config.outputChannels bitmask. Unused channels get silence.
 *
 * Sample format negotiation:
 *   Probes S24_3LE first (the iRig capture format), then S16_LE, S32_LE and
 *   FLOAT_LE. S24_3LE is skipped for playback. Conversion to/from float is
 *   handled internally -- the ProcessCallback always sees float.
 *
 * Xrun handling:
 *   The playback stream is opened free-running: stop_threshold is set to the
 *   ALSA boundary so the kernel never issues trigger(STOP) on underrun, and
 *   silence_size covers the buffer so a starved stream plays silence rather
 *   than stale ring content. Starvation is detected in software via
 *   snd_pcm_avail_update() and corrected with snd_pcm_forward(), which is
 *   pure appl_ptr arithmetic and never touches the DMA engine.
 *
 *   This exists because the Pi 5 RP1 DesignWare I2S DMA restart path oopses
 *   the kernel (raspberrypi/linux#7320, #7322). Once started, the playback
 *   stream is therefore never dropped, prepared or restarted; the only STOP
 *   is the final one in close(). See docs/PI5_I2S_DMA_FAILURE.md.
 *
 *   Capture runs through snd-usb-audio, which is not affected, so a capture
 *   overrun is recovered normally with snd_pcm_prepare() and never disturbs
 *   the playback stream.
 */
class AlsaAudioEngine : public AudioEngine {
public:
    /**
     * What to do on the first xrun.
     *
     * Freewheel is the operating policy: keep running, count the event, let
     * the free-running playback stream self-heal.
     *
     * FailFast is the diagnostic policy from docs/PI5_I2S_DMA_FAILURE.md: stop
     * the loop at the first xrun so the failure state can be inspected without
     * further audio activity. Both are kernel-safe -- neither restarts the
     * playback DMA.
     */
    enum class XrunPolicy { Freewheel, FailFast };

    AlsaAudioEngine() = default;
    ~AlsaAudioEngine() override;

    AlsaAudioEngine(const AlsaAudioEngine&)            = delete;
    AlsaAudioEngine& operator=(const AlsaAudioEngine&) = delete;

    bool open(const Config& config) override;
    void setCallback(ProcessCallback cb) override;
    void run() override;
    void stop() override;
    void close() override;

    const std::string& errorMessage() const override { return errorMsg_; }
    unsigned int actualSampleRate()   const override { return captureRate_; }
    unsigned int actualBufferFrames() const override { return transferFrames_; }

    /** Select the xrun policy. Must be called before run(). */
    void setXrunPolicy(XrunPolicy policy) { xrunPolicy_ = policy; }

    /**
     * Enable clock-domain decoupling. Must be called before open().
     *
     * When enabled, run() splits into a capture thread (read, DSP, push to a
     * lock-free ring) and a playback thread (pull through an adaptive
     * resampler, write), each paced by its own device clock. The resampler's
     * servo cancels the clock offset that otherwise drains the playback
     * buffer -- measured at roughly -51 ppm on the Pi 5 rig, one starvation
     * per ~52 s at 128 frames. See docs/PI5_I2S_DMA_FAILURE.md.
     *
     * When disabled (the default), run() is the original synchronous loop,
     * kept intact so the two modes can be A/B tested on the same build.
     *
     * @param seedPpm Measured clock offset used to seed the servo, negative
     *                when playback consumes faster than capture supplies.
     *                Zero starts the servo unseeded; it still converges, but
     *                hunts for tens of seconds first.
     */
    void setClockDecoupling(bool enabled, double seedPpm = 0.0)
    {
        decouple_ = enabled;
        seedPpm_  = seedPpm;
    }

    /** Observation counters and the deferred event ring. Safe to read anywhere. */
    EngineStats&       stats()       { return stats_; }
    const EngineStats& stats() const { return stats_; }

    /** True when run() exited because of a fatal error rather than stop(). */
    bool failed() const { return failed_; }

private:
    enum class SampleFormat { 
        Int24Packed, 
        Float32, 
        Int32, 
        Int16 
    };

    static int bytesPerSample(SampleFormat fmt);

    bool openHandle(const std::string& device, bool isCapture,
                    snd_pcm_t*& handle, unsigned int& channels,
                    SampleFormat& fmt);

    /**
     * Recover the capture stream after an overrun. Touches only the capture
     * handle -- the playback stream must never be dropped or restarted.
     * Returns false if the stream could not be recovered.
     */
    bool recoverCapture();

    /**
     * Resume a suspended stream (-ESTRPIPE), typically after system sleep.
     * Falls back to snd_pcm_prepare() for capture only; a playback stream
     * that cannot be resumed is fatal, since preparing it would restart DMA.
     */
    bool resumeStream(snd_pcm_t* handle, bool isCapture);

    /**
     * Check playback buffer occupancy and, if the hardware pointer has caught
     * up with the application pointer, skip the application pointer forward to
     * re-establish the target fill. Pure pointer arithmetic -- no DMA trigger.
     * Returns false on a fatal error.
     */
    bool servicePlaybackFill(uint64_t nowNs);

    void primePlayback();

    /** Record a fatal condition and stop the loop. */
    void fail(const std::string& message);

    static uint64_t nowNs();

    /** Best-effort SCHED_FIFO self-promotion for the calling thread. */
    static void setRtPriority(int priority, const char* threadName);

    // Outcome of one capture read attempt.
    enum class ReadStatus {
        Ok,      // captureRaw_ holds a full block
        Retry,   // transient (EINTR, xrun recovered, short read) -- next cycle
        Fatal,   // fail() has been called; leave the loop
    };

    /**
     * Read one block into captureRaw_, with the full error discrimination
     * (EINTR retry, ESTRPIPE resume, EPIPE capture-only recovery). Shared by
     * the synchronous loop and the decoupled capture thread.
     */
    ReadStatus readCapture(int frames, uint64_t cycleStart);

    /**
     * Service playback occupancy and write one block from playbackRaw_.
     * Returns false on a fatal error. Shared by the synchronous loop and the
     * decoupled playback thread. A transient EINTR/EAGAIN drops the block and
     * returns true -- the free-running stream plays kernel silence for it.
     */
    bool writePlayback(int frames, uint64_t cycleStart);

    // The original single-thread loop, and the two halves of decoupled mode.
    void runSynchronous(int frames);
    void captureLoop(int frames);
    void playbackLoop(int frames);

    // Interleaved raw buffer -> mono float (extract one channel)
    void deinterleaveCapture(const void* raw, float* mono,
                              int frames, int totalChannels, int channel);

    // Mono float -> interleaved raw buffer (write selected channels)
    void interleavePlayback(const float* mono, void* raw,
                             int frames, int totalChannels, int channelMask);

    snd_pcm_t*    captureHandle_  = nullptr;
    snd_pcm_t*    playbackHandle_ = nullptr;

    Config        config_;
    SampleFormat  captureFmt_       = SampleFormat::Int16;
    SampleFormat  playbackFmt_      = SampleFormat::Int16;
    unsigned int  captureChannels_  = 2;
    unsigned int  playbackChannels_ = 2;

    // Negotiated per handle. Kept separate because the two devices negotiate
    // independently; a rate mismatch fails open(), a period mismatch is
    // reconciled through transferFrames_. A single shared field used to hide
    // both.
    unsigned int  captureRate_      = 0;
    unsigned int  playbackRate_     = 0;
    unsigned int  capturePeriod_    = 0;
    unsigned int  playbackPeriod_   = 0;
    unsigned long captureBuffer_    = 0;   // frames
    unsigned long playbackBuffer_   = 0;   // frames

    // Frames moved per cycle: the smaller of the two granted period sizes.
    unsigned int  transferFrames_   = 0;

    // Playback occupancy to restore after a starvation, in frames.
    unsigned long playbackTargetFill_ = 0;

    // Raw interleaved capture/playback buffers (allocated at open time)
    std::vector<uint8_t> captureRaw_;
    std::vector<uint8_t> playbackRaw_;

    // Silence buffer for playback priming (same size as playbackRaw_)
    std::vector<uint8_t> silenceRaw_;

    // Mono float working buffer
    std::vector<float> monoBuffer_;

    ProcessCallback   callback_;
    std::atomic<bool> running_{ false };
    std::string       errorMsg_;

    XrunPolicy        xrunPolicy_ = XrunPolicy::Freewheel;
    bool              failed_     = false;
    std::atomic<bool> failFlag_{ false };   // claims the right to set errorMsg_
    EngineStats       stats_;

    // Clock-domain decoupling (setClockDecoupling). The ring carries post-DSP
    // mono float from the capture thread to the playback thread; the resampler
    // cancels the clock offset between the two devices.
    bool              decouple_   = false;
    double            seedPpm_    = 0.0;
    SpscRing          ring_;
    AdaptiveResampler resampler_;

    // Playback thread's mono working buffer -- monoBuffer_ belongs to the
    // capture side in decoupled mode, so the two threads never share one.
    std::vector<float> playbackMono_;
};

} // namespace hexcaster

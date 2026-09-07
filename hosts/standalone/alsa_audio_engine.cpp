#include "alsa_audio_engine.h"

#include <alsa/asoundlib.h>
#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>
#include <time.h>

#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <thread>

// Linux-only errno values that ALSA reports. Defined here so this file still
// compiles on hosts whose <cerrno> lacks them; the Pi build uses the real ones.
#ifndef ESTRPIPE
#define ESTRPIPE ESPIPE
#endif
#ifndef EBADFD
#define EBADFD EBADF
#endif

namespace hexcaster {

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

int AlsaAudioEngine::bytesPerSample(SampleFormat fmt)
{
    switch (fmt) {
        case SampleFormat::Float32:         return 4;
        case SampleFormat::Int32:           return 4;
        case SampleFormat::Int24Packed:     return 3;
        case SampleFormat::Int16:           return 2;
    }
    return 2;
}

// ---------------------------------------------------------------------------
// Destructor
// ---------------------------------------------------------------------------

AlsaAudioEngine::~AlsaAudioEngine()
{
    close();
}

// ---------------------------------------------------------------------------
// open()
// ---------------------------------------------------------------------------

bool AlsaAudioEngine::open(const Config& config)
{
    config_ = config;
    captureChannels_  = 1;
    playbackChannels_ = 2;

    if (!openHandle(config_.inputDevice,  true,  captureHandle_,  captureChannels_,  captureFmt_))
        return false;

    if (!openHandle(config_.outputDevice, false, playbackHandle_, playbackChannels_, playbackFmt_))
        return false;

    // The two handles negotiate independently, even on the same card, so their
    // results have to be reconciled before the loop can transfer a fixed frame
    // count each cycle.

    // A rate disagreement is unrecoverable here: the loop moves equal frame
    // counts both ways, so mismatched rates would drift without bound. This
    // used to be hidden by a single shared field that playback overwrote.
    if (captureRate_ != playbackRate_) {
        char buf[160];
        std::snprintf(buf, sizeof(buf),
            "Capture rate %u Hz does not match playback rate %u Hz",
            captureRate_, playbackRate_);
        errorMsg_ = buf;
        return false;
    }

    // A period disagreement is survivable: transfer the smaller of the two per
    // cycle. Differing channel counts can lead the same card to grant
    // different period sizes on each handle, so this must not be fatal.
    transferFrames_ = capturePeriod_ < playbackPeriod_
        ? capturePeriod_ : playbackPeriod_;

    if (capturePeriod_ != playbackPeriod_) {
        std::fprintf(stderr,
            "Note: capture period %u frames, playback period %u frames; "
            "transferring %u frames per cycle.\n",
            capturePeriod_, playbackPeriod_, transferFrames_);
    }

    // Keep roughly one transfer queued ahead of the DAC: enough to absorb
    // scheduling jitter, small enough to stay inside the latency budget.
    // Clamped below the buffer so a starvation skip is always positive.
    playbackTargetFill_ = transferFrames_;
    if (playbackTargetFill_ >= playbackBuffer_ && playbackBuffer_ > 1)
        playbackTargetFill_ = playbackBuffer_ / 2;

    // Pre-allocate raw interleaved buffers using actual negotiated format sizes
    const int frames = static_cast<int>(transferFrames_);
    captureRaw_.assign(
        static_cast<std::size_t>(frames) * captureChannels_ * bytesPerSample(captureFmt_), 0);
    playbackRaw_.assign(
        static_cast<std::size_t>(frames) * playbackChannels_ * bytesPerSample(playbackFmt_), 0);
    silenceRaw_.assign(playbackRaw_.size(), 0);
    monoBuffer_.assign(static_cast<std::size_t>(frames), 0.f);

    if (decouple_) {
        // Target fill is half a block: the ring's added latency is roughly
        // target plus half a block on average, and the servo tuning was
        // validated at exactly this depth against the measured offset.
        // Capacity leaves room for the target, a block in flight, and slack
        // for scheduling jitter.
        const std::size_t f = static_cast<std::size_t>(frames);
        ring_.prepare(f * 4 < 256 ? 256 : f * 4);
        resampler_.prepare(static_cast<double>(f) / 2.0, seedPpm_);
        playbackMono_.assign(f, 0.f);
    }

    return true;
}

// ---------------------------------------------------------------------------
// openHandle()
//
// Key principle: all constraints are applied to the SAME hw_params object.
// We reset and re-constrain if a format attempt fails.
// ---------------------------------------------------------------------------

bool AlsaAudioEngine::openHandle(const std::string& device, bool isCapture,
                                   snd_pcm_t*& handle, unsigned int& channels,
                                   SampleFormat& fmt)
{
    const snd_pcm_stream_t stream = isCapture
        ? SND_PCM_STREAM_CAPTURE
        : SND_PCM_STREAM_PLAYBACK;

    int err = snd_pcm_open(&handle, device.c_str(), stream, 0);
    if (err < 0) {
        errorMsg_ = std::string("Failed to open ")
                  + (isCapture ? "capture" : "playback")
                  + " device '" + device + "': " + snd_strerror(err);
        return false;
    }

    // Format probe list -- S24_3LE first (the iRig capture format), falling
    // back to formats with universal support. S24_3LE is skipped for playback.
    // The ProcessCallback always receives float; conversion happens at the edge.
    const struct { snd_pcm_format_t alsa; SampleFormat our; const char* name; } formats[] = {
        { SND_PCM_FORMAT_S24_3LE,  SampleFormat::Int24Packed,   "S24_3LE"  },
        { SND_PCM_FORMAT_S16_LE,   SampleFormat::Int16,         "S16_LE"   },
        { SND_PCM_FORMAT_S32_LE,   SampleFormat::Int32,         "S32_LE"   },
        { SND_PCM_FORMAT_FLOAT_LE, SampleFormat::Float32,       "FLOAT_LE" },
    };

    snd_pcm_hw_params_t* hw = nullptr;
    snd_pcm_hw_params_alloca(&hw);
    bool configured = false;

    for (auto& f : formats) {
        // Start fresh each attempt
        snd_pcm_hw_params_any(handle, hw);

        if (!isCapture && f.alsa == SND_PCM_FORMAT_S24_3LE)
            continue; // Don't accept the 3-byte packed format on playback
        if (snd_pcm_hw_params_set_access(handle, hw, SND_PCM_ACCESS_RW_INTERLEAVED) < 0)
            continue;
        if (snd_pcm_hw_params_set_format(handle, hw, f.alsa) < 0)
            continue;

        // Rate
        unsigned int rate = config_.sampleRate;
        if (snd_pcm_hw_params_set_rate_near(handle, hw, &rate, nullptr) < 0)
            continue;

        // Channels -- try requested count, fall back to min/max
        if (snd_pcm_hw_params_set_channels(handle, hw, channels) < 0) {
            unsigned int minCh = 1, maxCh = 2;
            snd_pcm_hw_params_get_channels_min(hw, &minCh);
            snd_pcm_hw_params_get_channels_max(hw, &maxCh);
            channels = isCapture ? (unsigned int)(config_.inputChannel + 1) : 2u;
            channels = std::max(channels, minCh);
            channels = std::min(channels, maxCh);
            if (snd_pcm_hw_params_set_channels(handle, hw, channels) < 0)
                continue;
        }

        // Period size
        snd_pcm_uframes_t periodSize = config_.bufferFrames;
        if (snd_pcm_hw_params_set_period_size_near(handle, hw, &periodSize, nullptr) < 0)
            continue;

        // Number of periods (buffer = periods * period_size)
        unsigned int periods = config_.periods;
        snd_pcm_hw_params_set_periods_near(handle, hw, &periods, nullptr);

        // Commit
        err = snd_pcm_hw_params(handle, hw);
        if (err < 0) {
            std::fprintf(stderr, "hw_params commit failed for %s with %s: %s\n",
                         device.c_str(), f.name, snd_strerror(err));
            continue;
        }

        // Read back what the device actually granted rather than assuming the
        // requested values took: the buffer size in particular is needed to
        // detect playback starvation, and periods_near may be adjusted.
        snd_pcm_uframes_t grantedPeriod = periodSize;
        snd_pcm_uframes_t grantedBuffer = 0;
        snd_pcm_hw_params_get_period_size(hw, &grantedPeriod, nullptr);
        snd_pcm_hw_params_get_buffer_size(hw, &grantedBuffer);

        fmt = f.our;
        if (isCapture) {
            captureRate_   = rate;
            capturePeriod_ = static_cast<unsigned int>(grantedPeriod);
            captureBuffer_ = static_cast<unsigned long>(grantedBuffer);
        } else {
            playbackRate_   = rate;
            playbackPeriod_ = static_cast<unsigned int>(grantedPeriod);
            playbackBuffer_ = static_cast<unsigned long>(grantedBuffer);
        }
        configured = true;

        std::fprintf(stderr,
            "ALSA %s: device=%s format=%s channels=%u rate=%u period=%lu buffer=%lu\n",
            isCapture ? "capture " : "playback",
            device.c_str(), f.name, channels, rate,
            static_cast<unsigned long>(grantedPeriod),
            static_cast<unsigned long>(grantedBuffer));
        break;
    }

    if (!configured) {
        errorMsg_ = std::string("Could not configure ") +
                    (isCapture ? "capture" : "playback") +
                    " device '" + device + "' with any supported format";
        snd_pcm_close(handle);
        handle = nullptr;
        return false;
    }

    // SW params: start when the first period is written/read
    const snd_pcm_uframes_t period =
        isCapture ? capturePeriod_ : playbackPeriod_;

    snd_pcm_sw_params_t* sw = nullptr;
    snd_pcm_sw_params_alloca(&sw);
    snd_pcm_sw_params_current(handle, sw);
    snd_pcm_sw_params_set_start_threshold(handle, sw, period);
    snd_pcm_sw_params_set_avail_min(handle, sw, period);

    if (!isCapture) {
        // Free-running playback. With stop_threshold at the boundary the
        // kernel never issues trigger(STOP) on underrun, so writei never
        // returns -EPIPE and the RP1 DesignWare DMA restart path -- which
        // oopses this kernel (raspberrypi/linux#7320, #7322) -- cannot be
        // reached from an xrun. Starvation is instead detected in software
        // and corrected with snd_pcm_forward().
        snd_pcm_uframes_t boundary = 0;
        int err = snd_pcm_sw_params_get_boundary(sw, &boundary);
        if (err < 0 || boundary == 0) {
            errorMsg_ = std::string("Could not query ALSA boundary for '")
                      + device + "': " + snd_strerror(err);
            snd_pcm_close(handle);
            handle = nullptr;
            return false;
        }

        err = snd_pcm_sw_params_set_stop_threshold(handle, sw, boundary);
        if (err < 0) {
            errorMsg_ = std::string("Could not disable playback auto-stop on '")
                      + device + "': " + snd_strerror(err);
            snd_pcm_close(handle);
            handle = nullptr;
            return false;
        }

        // Silence-fill played-out ring space so a starved stream emits silence
        // instead of replaying stale audio while it free-runs. A silence_size
        // of boundary (paired with a zero threshold) is ALSA's idiom for
        // "always silence-fill everything ahead of appl_ptr"; a smaller value
        // would only fill up to that many frames and let stale audio through.
        snd_pcm_sw_params_set_silence_threshold(handle, sw, 0);
        snd_pcm_sw_params_set_silence_size(handle, sw, boundary);
    }

    const int swErr = snd_pcm_sw_params(handle, sw);
    if (swErr < 0) {
        // For playback this is fatal: without the settings above, an underrun
        // stops the stream and the next write restarts DMA.
        if (!isCapture) {
            errorMsg_ = std::string("sw_params failed for playback device '")
                      + device + "': " + snd_strerror(swErr);
            snd_pcm_close(handle);
            handle = nullptr;
            return false;
        }
        std::fprintf(stderr, "Warning: sw_params failed for %s: %s\n",
                     device.c_str(), snd_strerror(swErr));
    }

    return true;
}

// ---------------------------------------------------------------------------
// setCallback()
// ---------------------------------------------------------------------------

void AlsaAudioEngine::setCallback(ProcessCallback cb)
{
    callback_ = std::move(cb);
}

// ---------------------------------------------------------------------------
// run()
// ---------------------------------------------------------------------------

void AlsaAudioEngine::run()
{
    if (!captureHandle_ || !playbackHandle_) {
        errorMsg_ = "run() called before open()";
        return;
    }
    if (!callback_) {
        errorMsg_ = "run() called without a process callback";
        return;
    }

    failed_ = false;
    failFlag_.store(false, std::memory_order_relaxed);

    // Lock the process image into RAM. The service unit already grants
    // LimitMEMLOCK=infinity; a major fault mid-block costs far more than the
    // 128-frame period budget of 2.67 ms.
    if (mlockall(MCL_CURRENT | MCL_FUTURE) != 0) {
        std::fprintf(stderr, "Warning: mlockall failed (%s); page faults may cause xruns.\n",
                     std::strerror(errno));
    }

    // The main thread promotes itself for the synchronous path; the decoupled
    // threads each promote themselves on entry.
    if (!decouple_) setRtPriority(70, "audio");

    // Streams are always on separate devices -- prepare both independently.
    // This is the one permitted playback prepare: the stream is in SETUP and
    // has never been started, so no DMA restart is involved.
    snd_pcm_prepare(captureHandle_);
    snd_pcm_prepare(playbackHandle_);

    // Prime the playback buffer to prevent underrun before the first read
    primePlayback();

    running_.store(true, std::memory_order_release);

    const int frames = static_cast<int>(transferFrames_);

    std::fprintf(stderr,
        "Audio engine running: in=%s out=%s rate=%u frames=%d policy=%s mode=%s\n",
        config_.inputDevice.c_str(), config_.outputDevice.c_str(),
        captureRate_, frames,
        xrunPolicy_ == XrunPolicy::FailFast ? "fail-fast" : "freewheel",
        decouple_ ? "decoupled" : "synchronous");

    if (decouple_) {
        std::fprintf(stderr,
            "Clock decoupling: ring=%zu frames, target fill=%zu, servo seed=%+.1f ppm\n",
            ring_.capacity(),
            static_cast<std::size_t>(transferFrames_ / 2), seedPpm_);

        // Playback gets the higher priority: its deadline is the one the DAC
        // enforces, and its work (resample + convert + write) is far lighter
        // than the capture side's NAM inference.
        std::thread capture([this, frames]  { captureLoop(frames); });
        std::thread playback([this, frames] { playbackLoop(frames); });
        capture.join();
        playback.join();
    } else {
        runSynchronous(frames);
    }

    std::fprintf(stderr, "Audio engine stopped.\n");
}

// ---------------------------------------------------------------------------
// Shared per-block helpers
// ---------------------------------------------------------------------------

AlsaAudioEngine::ReadStatus AlsaAudioEngine::readCapture(int frames,
                                                         uint64_t cycleStart)
{
    const snd_pcm_sframes_t n =
        snd_pcm_readi(captureHandle_, captureRaw_.data(), frames);

    if (n < 0) {
        const int err = static_cast<int>(n);

        if (err == -EINTR || err == -EAGAIN) {
            stats_.countInterrupted();
            stats_.pushEvent(cycleStart, EngineEventKind::Interrupted, err);
            return ReadStatus::Retry;
        }

        if (err == -ESTRPIPE) {
            stats_.countSuspend();
            stats_.pushEvent(cycleStart, EngineEventKind::Suspended, err);
            return resumeStream(captureHandle_, true) ? ReadStatus::Retry
                                                      : ReadStatus::Fatal;
        }

        if (err == -EPIPE) {
            stats_.countCaptureXrun();
            stats_.pushEvent(cycleStart, EngineEventKind::CaptureXrun, err);
            if (xrunPolicy_ == XrunPolicy::FailFast) {
                fail("Capture overrun with --xrun-policy=fail-fast");
                return ReadStatus::Fatal;
            }
            return recoverCapture() ? ReadStatus::Retry : ReadStatus::Fatal;
        }

        fail(std::string("Capture failed: ") + snd_strerror(err));
        stats_.pushEvent(cycleStart, EngineEventKind::CaptureRecoverFailed, err);
        return ReadStatus::Fatal;
    }

    // Short read -- skip block, don't hand garbage downstream
    if (n != frames) {
        stats_.countShortRead();
        stats_.pushEvent(cycleStart, EngineEventKind::ShortRead, 0, n);
        return ReadStatus::Retry;
    }

    stats_.addFramesRead(n);
    return ReadStatus::Ok;
}

bool AlsaAudioEngine::writePlayback(int frames, uint64_t cycleStart)
{
    // Playback occupancy: detect and correct starvation before writing
    if (!servicePlaybackFill(cycleStart)) return false;

    const snd_pcm_sframes_t n =
        snd_pcm_writei(playbackHandle_, playbackRaw_.data(), frames);

    if (n < 0) {
        const int err = static_cast<int>(n);

        if (err == -EINTR || err == -EAGAIN) {
            stats_.countInterrupted();
            stats_.pushEvent(cycleStart, EngineEventKind::Interrupted, err);
            return true;   // dropped block; the free-running stream plays silence
        }

        // Any other playback error is fatal by design. Recovering would mean
        // dropping and re-preparing the stream, which is exactly the DMA
        // restart that crashes this kernel. -EPIPE in particular should be
        // unreachable now that stop_threshold is at the boundary; seeing it
        // means the sw_params did not take effect.
        stats_.pushEvent(cycleStart, EngineEventKind::PlaybackError, err);
        fail(std::string("Playback failed: ") + snd_strerror(err) +
             " (not recovered -- restarting I2S DMA is unsafe on this kernel)");
        return false;
    }

    stats_.addFramesWritten(n);
    return true;
}

// ---------------------------------------------------------------------------
// Synchronous loop (the original single-thread path, kept for A/B testing)
// ---------------------------------------------------------------------------

void AlsaAudioEngine::runSynchronous(int frames)
{
    while (running_.load(std::memory_order_acquire)) {

        const uint64_t cycleStart = nowNs();

        switch (readCapture(frames, cycleStart)) {
            case ReadStatus::Ok:    break;
            case ReadStatus::Retry: continue;
            case ReadStatus::Fatal: return;
        }

        deinterleaveCapture(captureRaw_.data(), monoBuffer_.data(),
                             frames, captureChannels_, config_.inputChannel);

        callback_(monoBuffer_.data(), frames);

        interleavePlayback(monoBuffer_.data(), playbackRaw_.data(),
                            frames, playbackChannels_, config_.outputChannels);

        if (!writePlayback(frames, cycleStart)) return;

        stats_.recordCycle(nowNs() - cycleStart);
    }
}

// ---------------------------------------------------------------------------
// Decoupled mode: capture thread
//
// Paced by the iRig's clock through the blocking read. Owns the DSP: NAM runs
// here, so this thread carries the heavy work at slightly lower priority than
// the playback deadline.
// ---------------------------------------------------------------------------

void AlsaAudioEngine::captureLoop(int frames)
{
    setRtPriority(70, "capture");

    while (running_.load(std::memory_order_acquire)) {

        const uint64_t cycleStart = nowNs();

        switch (readCapture(frames, cycleStart)) {
            case ReadStatus::Ok:    break;
            case ReadStatus::Retry: continue;
            case ReadStatus::Fatal: return;
        }

        deinterleaveCapture(captureRaw_.data(), monoBuffer_.data(),
                             frames, captureChannels_, config_.inputChannel);

        callback_(monoBuffer_.data(), frames);

        // Hand the block to the playback thread. A short push means the
        // consumer has stalled and the ring is full; drop the tail and count
        // it rather than block a realtime thread.
        const std::size_t pushed =
            ring_.push(monoBuffer_.data(), static_cast<std::size_t>(frames));
        if (pushed < static_cast<std::size_t>(frames)) {
            stats_.countRingOverrun();
            stats_.pushEvent(cycleStart, EngineEventKind::RingOverrun, 0,
                             static_cast<long>(frames - pushed));
        }

        stats_.recordCycle(nowNs() - cycleStart);
    }
}

// ---------------------------------------------------------------------------
// Decoupled mode: playback thread
//
// Paced by the HiFiBerry's clock through the blocking write. Pulls from the
// ring through the adaptive resampler, whose servo holds ring occupancy at the
// target by trimming the consumption rate -- that is what cancels the ~51 ppm
// clock offset instead of letting it drain the buffer.
// ---------------------------------------------------------------------------

void AlsaAudioEngine::playbackLoop(int frames)
{
    setRtPriority(72, "playback");

    while (running_.load(std::memory_order_acquire)) {

        const uint64_t cycleStart = nowNs();

        // The servo convention is occupancy after this block is consumed.
        // Measured before the pull, that is current size minus one block; the
        // capture thread's pushes land at arbitrary points against this, and
        // the servo's slow gains average that jitter out.
        const long fillNow = static_cast<long>(ring_.size());
        resampler_.updateRatio(static_cast<double>(fillNow) -
                               static_cast<double>(frames));
        stats_.recordRingFill(fillNow);
        stats_.recordServoPpm(resampler_.ppm());

        const std::size_t got =
            resampler_.process(ring_, playbackMono_.data(),
                               static_cast<std::size_t>(frames));

        if (got < static_cast<std::size_t>(frames)) {
            // Ring ran dry (capture stalled, or startup before the first
            // block). Pad with silence and keep the write cadence -- the
            // stream must keep running.
            for (std::size_t i = got; i < static_cast<std::size_t>(frames); ++i)
                playbackMono_[i] = 0.f;

            // Startup produces one expected shortfall before capture's first
            // push; only count starvation once real audio has flowed.
            if (stats_.framesRead() > 0) {
                stats_.countRingStarved();
                stats_.pushEvent(cycleStart, EngineEventKind::RingStarved, 0,
                                 static_cast<long>(frames - got));
                if (xrunPolicy_ == XrunPolicy::FailFast) {
                    fail("Decoupling ring starved with --xrun-policy=fail-fast");
                    return;
                }
            }
        }

        interleavePlayback(playbackMono_.data(), playbackRaw_.data(),
                            frames, playbackChannels_, config_.outputChannels);

        if (!writePlayback(frames, cycleStart)) return;
    }
}

// ---------------------------------------------------------------------------
// stop() / close()
// ---------------------------------------------------------------------------

void AlsaAudioEngine::stop()
{
    running_.store(false, std::memory_order_release);
    // Abort any in-progress snd_pcm_readi so the audio loop unblocks
    // immediately rather than waiting for the next period to arrive.
    //
    // Deliberately no drop on the playback handle: dropping it is the DMA
    // STOP this whole design exists to avoid, and it is not needed to unblock
    // anything -- with stop_threshold at the boundary (openHandle sw params)
    // the stream keeps consuming, so a blocked writei always returns within a
    // period and both the synchronous loop and the playback thread observe
    // running_ == false. Changing either end of that pairing breaks shutdown.
    if (captureHandle_) snd_pcm_drop(captureHandle_);
}

void AlsaAudioEngine::close()
{
    running_.store(false, std::memory_order_release);

    if (captureHandle_) {
        snd_pcm_drop(captureHandle_);
        snd_pcm_close(captureHandle_);
        captureHandle_ = nullptr;
    }
    if (playbackHandle_) {
        snd_pcm_drop(playbackHandle_);
        snd_pcm_close(playbackHandle_);
        playbackHandle_ = nullptr;
    }
}

// ---------------------------------------------------------------------------
// Fatal error handling
// ---------------------------------------------------------------------------

uint64_t AlsaAudioEngine::nowNs()
{
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull +
           static_cast<uint64_t>(ts.tv_nsec);
}

void AlsaAudioEngine::fail(const std::string& message)
{
    // Not RT-safe (allocates), but only ever runs on the way out of a loop.
    // In decoupled mode both threads can fail concurrently: claim the flag
    // atomically so exactly one of them writes errorMsg_ -- two unsynchronized
    // std::string assignments would race. errorMsg_ is only read after run()
    // has joined both threads.
    if (!failFlag_.exchange(true, std::memory_order_acq_rel)) {
        errorMsg_ = message;
        failed_   = true;
    }
    running_.store(false, std::memory_order_release);
}

void AlsaAudioEngine::setRtPriority(int priority, const char* threadName)
{
    struct sched_param sp{};
    sp.sched_priority = priority;
    if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) != 0) {
        std::fprintf(stderr,
            "Warning: could not set RT priority for %s thread (SCHED_FIFO %d). "
            "Run as root or add to 'audio' group with RT limits.\n",
            threadName, priority);
    } else {
        std::fprintf(stderr, "RT priority set for %s thread (SCHED_FIFO %d).\n",
                      threadName, priority);
    }
}

// ---------------------------------------------------------------------------
// recoverCapture()
//
// Capture runs through snd-usb-audio, which does not share the RP1 DesignWare
// DMA path, so preparing it is safe. The playback stream is deliberately left
// alone: it free-runs and emits kernel-supplied silence until capture resumes.
// ---------------------------------------------------------------------------

bool AlsaAudioEngine::recoverCapture()
{
    int err = snd_pcm_prepare(captureHandle_);

    if (err == -EBADFD) {
        // Stream is not in a preparable state; drop it back to SETUP first.
        snd_pcm_drop(captureHandle_);
        err = snd_pcm_prepare(captureHandle_);
    }

    if (err < 0) {
        fail(std::string("Capture prepare failed: ") + snd_strerror(err));
        return false;
    }

    return true;
}

// ---------------------------------------------------------------------------
// resumeStream()
// ---------------------------------------------------------------------------

bool AlsaAudioEngine::resumeStream(snd_pcm_t* handle, bool isCapture)
{
    // snd_pcm_resume() returns -EAGAIN while the driver is still suspended.
    // Bound the retries so a stuck device cannot spin the audio thread.
    int err = -EAGAIN;
    for (int attempt = 0; attempt < 100 && err == -EAGAIN; ++attempt) {
        err = snd_pcm_resume(handle);
        if (err == -EAGAIN) {
            struct timespec ts{ 0, 10 * 1000 * 1000 }; // 10 ms
            nanosleep(&ts, nullptr);
        }
    }

    if (err == 0)
        return true;

    if (isCapture)
        return recoverCapture();

    // Preparing a suspended playback stream would restart the I2S DMA.
    fail(std::string("Playback suspended and could not be resumed: ") +
         snd_strerror(err) +
         " (not prepared -- restarting I2S DMA is unsafe on this kernel)");
    return false;
}

// ---------------------------------------------------------------------------
// servicePlaybackFill()
//
// With stop_threshold at the boundary the stream never stops, so an underrun
// shows up as the hardware pointer overtaking the application pointer:
// avail rises to or past the buffer size. Writing at that point would queue
// audio into already-played space, where it is discarded. snd_pcm_forward()
// skips the application pointer to the target fill instead. It only advances
// appl_ptr -- no trigger, no DMA interaction.
// ---------------------------------------------------------------------------

bool AlsaAudioEngine::servicePlaybackFill(uint64_t nowNsValue)
{
    const snd_pcm_sframes_t avail = snd_pcm_avail_update(playbackHandle_);

    if (avail < 0) {
        const int err = static_cast<int>(avail);

        if (err == -EINTR || err == -EAGAIN) {
            stats_.countInterrupted();
            return true;
        }

        if (err == -ESTRPIPE) {
            stats_.countSuspend();
            stats_.pushEvent(nowNsValue, EngineEventKind::Suspended, err);
            return resumeStream(playbackHandle_, false);
        }

        stats_.pushEvent(nowNsValue, EngineEventKind::PlaybackError, err);
        fail(std::string("Playback avail_update failed: ") + snd_strerror(err) +
             " (not recovered -- restarting I2S DMA is unsafe on this kernel)");
        return false;
    }

    // Occupancy is what the DAC still has left to play.
    const long fill = static_cast<long>(playbackBuffer_) - static_cast<long>(avail);
    stats_.recordPlaybackFill(fill);

    if (static_cast<unsigned long>(avail) < playbackBuffer_)
        return true;   // healthy: the buffer still holds unplayed audio

    // Starved. Re-seat the application pointer one target fill behind the
    // hardware pointer so the next write lands in space the DAC has not
    // reached yet. open() clamps the target below the buffer size, and this
    // point is only reached when avail >= buffer, so the difference is
    // positive and the unsigned subtraction cannot wrap.
    assert(static_cast<unsigned long>(avail) > playbackTargetFill_);
    const snd_pcm_uframes_t skip =
        static_cast<snd_pcm_uframes_t>(avail) -
        static_cast<snd_pcm_uframes_t>(playbackTargetFill_);

    stats_.countPlaybackStarved();
    stats_.pushEvent(nowNsValue, EngineEventKind::PlaybackStarved, 0,
                     static_cast<long>(skip));

    if (xrunPolicy_ == XrunPolicy::FailFast) {
        fail("Playback starvation with --xrun-policy=fail-fast");
        return false;
    }

    if (skip > 0) {
        const snd_pcm_sframes_t moved = snd_pcm_forward(playbackHandle_, skip);
        if (moved < 0) {
            stats_.pushEvent(nowNsValue, EngineEventKind::PlaybackError,
                             static_cast<int>(moved));
            fail(std::string("Playback forward failed: ") +
                 snd_strerror(static_cast<int>(moved)) +
                 " (not recovered -- restarting I2S DMA is unsafe on this kernel)");
            return false;
        }
        stats_.countForward();
    }

    return true;
}

void AlsaAudioEngine::primePlayback()
{
    // Fill the playback buffer with silence before capture starts, so the
    // output never starves on the first block. Sized from the buffer the
    // device actually granted rather than the requested period count.
    const unsigned int blocks = playbackPeriod_ > 0
        ? static_cast<unsigned int>(playbackBuffer_ / playbackPeriod_)
        : 0;

    for (unsigned int p = 0; p < blocks; ++p) {
        const snd_pcm_sframes_t n =
            snd_pcm_writei(playbackHandle_, silenceRaw_.data(),
                           static_cast<snd_pcm_uframes_t>(playbackPeriod_));
        if (n < 0) {
            std::fprintf(stderr, "Warning: playback priming write failed: %s\n",
                         snd_strerror(static_cast<int>(n)));
            break;
        }
    }
}

// ---------------------------------------------------------------------------
// Format conversion helpers
// ---------------------------------------------------------------------------

void AlsaAudioEngine::deinterleaveCapture(const void* raw, float* mono,
                                            int frames, int totalChannels,
                                            int channel)
{
    switch (captureFmt_) {
        case SampleFormat::Int24Packed: {
            const uint8_t* src = static_cast<const uint8_t*>(raw);
            constexpr float kScale = 1.f / 8388608.f; // 2^23

            for (int i = 0; i < frames; ++i) {
                const int sampleIndex = i * totalChannels + channel;
                const uint8_t* p = src + sampleIndex * 3;

                int32_t value =
                    static_cast<int32_t>(p[0]) |
                    (static_cast<int32_t>(p[1]) << 8) |
                    (static_cast<int32_t>(p[2]) << 16);

                // Sign-extend 24-bit signed value to 32 bits.
                if (value & 0x00800000)
                    value |= 0xFF000000;

                mono[i] = static_cast<float>(value) * kScale;
            }
            break;
        }
        case SampleFormat::Int16: {
            const int16_t* src = static_cast<const int16_t*>(raw);
            constexpr float kScale = 1.f / 32768.f;
            for (int i = 0; i < frames; ++i)
                mono[i] = static_cast<float>(src[i * totalChannels + channel]) * kScale;
            break;
        }
        case SampleFormat::Int32: {
            const int32_t* src = static_cast<const int32_t*>(raw);
            constexpr float kScale = 1.f / 2147483648.f;
            for (int i = 0; i < frames; ++i)
                mono[i] = static_cast<float>(src[i * totalChannels + channel]) * kScale;
            break;
        }
        case SampleFormat::Float32: {
            const float* src = static_cast<const float*>(raw);
            for (int i = 0; i < frames; ++i)
                mono[i] = src[i * totalChannels + channel];
            break;
        }
    }
}

namespace {

/** Clamp to the valid PCM range. Out-of-range input wraps on integer casts. */
inline float clipSample(float s)
{
    if (s >  1.f) return  1.f;
    if (s < -1.f) return -1.f;
    return s;
}

} // namespace

void AlsaAudioEngine::interleavePlayback(const float* mono, void* raw,
                                          int frames, int totalChannels,
                                          int channelMask)
{
    switch (playbackFmt_) {
        case SampleFormat::Int24Packed: {
            uint8_t* dst = static_cast<uint8_t*>(raw);

            std::memset(
                dst,
                0,
                static_cast<std::size_t>(frames) * totalChannels * 3);

            constexpr float kScale = 8388607.f; // 2^23 - 1

            for (int i = 0; i < frames; ++i) {
                for (int c = 0; c < totalChannels; ++c) {
                    if (!(channelMask & (1 << c)))
                        continue;

                    const int32_t value =
                        static_cast<int32_t>(clipSample(mono[i]) * kScale);

                    const std::size_t sampleIndex =
                        static_cast<std::size_t>(i) * totalChannels + c;

                    uint8_t* p = dst + sampleIndex * 3;

                    p[0] = static_cast<uint8_t>(value & 0xff);
                    p[1] = static_cast<uint8_t>((value >> 8) & 0xff);
                    p[2] = static_cast<uint8_t>((value >> 16) & 0xff);
                }
            }
            break;
        }
        case SampleFormat::Int16: {
            int16_t* dst = static_cast<int16_t*>(raw);
            std::memset(dst, 0,
                static_cast<std::size_t>(frames) * totalChannels * sizeof(int16_t));
            constexpr float kScale = 32767.f;
            for (int i = 0; i < frames; ++i)
                for (int c = 0; c < totalChannels; ++c)
                    if (channelMask & (1 << c))
                        dst[i * totalChannels + c] =
                            static_cast<int16_t>(clipSample(mono[i]) * kScale);
            break;
        }
        case SampleFormat::Int32: {
            int32_t* dst = static_cast<int32_t*>(raw);
            std::memset(dst, 0,
                static_cast<std::size_t>(frames) * totalChannels * sizeof(int32_t));
            constexpr float kScale = 2147483647.f;
            for (int i = 0; i < frames; ++i)
                for (int c = 0; c < totalChannels; ++c)
                    if (channelMask & (1 << c))
                        dst[i * totalChannels + c] =
                            static_cast<int32_t>(clipSample(mono[i]) * kScale);
            break;
        }
        case SampleFormat::Float32: {
            float* dst = static_cast<float*>(raw);
            std::memset(dst, 0,
                static_cast<std::size_t>(frames) * totalChannels * sizeof(float));
            for (int i = 0; i < frames; ++i)
                for (int c = 0; c < totalChannels; ++c)
                    if (channelMask & (1 << c))
                        dst[i * totalChannels + c] = mono[i];
            break;
        }
    }
}

} // namespace hexcaster

#include "aux_audio_source.h"

#include <alsa/asoundlib.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

namespace hexcaster {

namespace {

std::size_t framesForMs(unsigned int sampleRate, unsigned int milliseconds)
{
    return std::max<std::size_t>(
        1, (static_cast<std::size_t>(sampleRate) * milliseconds) / 1000);
}

std::string controlDeviceForPcm(const std::string& pcmDevice)
{
    const std::size_t comma = pcmDevice.find(',');
    return comma == std::string::npos ? pcmDevice : pcmDevice.substr(0, comma);
}

class HostVolumeReader {
public:
    ~HostVolumeReader()
    {
        if (handle_ != nullptr)
            snd_ctl_close(handle_);
    }

    bool open(const std::string& pcmDevice)
    {
        const std::string controlDevice = controlDeviceForPcm(pcmDevice);
        if (snd_ctl_open(&handle_, controlDevice.c_str(), SND_CTL_NONBLOCK) < 0) {
            handle_ = nullptr;
            return false;
        }
        return true;
    }

    void read(float& volumeDb, bool& muted)
    {
        volumeDb = 0.f;
        muted = false;
        if (handle_ == nullptr)
            return;

        snd_ctl_elem_id_t* id = nullptr;
        snd_ctl_elem_value_t* value = nullptr;
        snd_ctl_elem_id_alloca(&id);
        snd_ctl_elem_value_alloca(&value);

        snd_ctl_elem_id_set_interface(id, SND_CTL_ELEM_IFACE_MIXER);
        snd_ctl_elem_id_set_name(id, "PCM Capture Volume");
        snd_ctl_elem_value_set_id(value, id);
        if (snd_ctl_elem_read(handle_, value) >= 0) {
            const long raw = snd_ctl_elem_value_get_integer(value, 0);
            long hundredthsDb = 0;
            if (snd_ctl_convert_to_dB(handle_, id, raw, &hundredthsDb) >= 0)
                volumeDb = static_cast<float>(hundredthsDb) / 100.f;
        }

        snd_ctl_elem_id_clear(id);
        snd_ctl_elem_id_set_interface(id, SND_CTL_ELEM_IFACE_MIXER);
        snd_ctl_elem_id_set_name(id, "PCM Capture Switch");
        snd_ctl_elem_value_clear(value);
        snd_ctl_elem_value_set_id(value, id);
        if (snd_ctl_elem_read(handle_, value) >= 0)
            muted = snd_ctl_elem_value_get_boolean(value, 0) == 0;
    }

private:
    snd_ctl_t* handle_ = nullptr;
};

bool configureCapturePcm(snd_pcm_t* pcm,
                         unsigned int requestedRate,
                         unsigned int requestedPeriod,
                         unsigned int& actualPeriod,
                         std::string& error)
{
    snd_pcm_hw_params_t* params = nullptr;
    snd_pcm_hw_params_alloca(&params);

    int result = snd_pcm_hw_params_any(pcm, params);
    if (result >= 0)
        result = snd_pcm_hw_params_set_access(
            pcm, params, SND_PCM_ACCESS_RW_INTERLEAVED);
    if (result >= 0)
        result = snd_pcm_hw_params_set_format(pcm, params, SND_PCM_FORMAT_S16_LE);
    if (result >= 0)
        result = snd_pcm_hw_params_set_channels(pcm, params, 2);

    unsigned int rate = requestedRate;
    int direction = 0;
    if (result >= 0)
        result = snd_pcm_hw_params_set_rate_near(pcm, params, &rate, &direction);
    if (result >= 0 && rate != requestedRate) {
        error = "UAC2 device did not grant the required 48 kHz rate";
        return false;
    }

    snd_pcm_uframes_t period = requestedPeriod;
    direction = 0;
    if (result >= 0)
        result = snd_pcm_hw_params_set_period_size_near(
            pcm, params, &period, &direction);

    snd_pcm_uframes_t buffer = period * 4;
    if (result >= 0)
        result = snd_pcm_hw_params_set_buffer_size_near(pcm, params, &buffer);
    if (result >= 0)
        result = snd_pcm_hw_params(pcm, params);
    if (result >= 0)
        result = snd_pcm_prepare(pcm);

    if (result < 0) {
        error = snd_strerror(result);
        return false;
    }

    actualPeriod = static_cast<unsigned int>(period);
    return true;
}

} // namespace

AuxAudioSource::~AuxAudioSource()
{
    stop();
}

bool AuxAudioSource::start(const Config& config)
{
    stop();
    if (config.device.empty() || config.device == "none")
        return true;

    AuxAudioMixer::Config mixerConfig;
    mixerConfig.sampleRate = config.sampleRate;
    mixerConfig.maxBlockFrames = config.maxBlockFrames;
    mixerConfig.capacityFrames = framesForMs(config.sampleRate, config.bufferMs);
    mixerConfig.targetFrames = framesForMs(config.sampleRate, config.targetMs);
    mixerConfig.lowWaterFrames = framesForMs(config.sampleRate, config.lowWaterMs);
    mixerConfig.highWaterFrames = framesForMs(config.sampleRate, config.highWaterMs);
    if (!mixer_.configure(mixerConfig))
        return false;

    config_ = config;
    userGainDb_.store(config.initialGainDb, std::memory_order_relaxed);
    publishEffectiveGain(0.f, false);
    enabled_ = true;
    running_.store(true, std::memory_order_release);
    worker_ = std::thread(&AuxAudioSource::workerLoop, this);
    return true;
}

void AuxAudioSource::stop()
{
    running_.store(false, std::memory_order_release);
    if (worker_.joinable())
        worker_.join();
    mixer_.metrics().state.store(
        static_cast<uint8_t>(AuxAudioState::Disabled),
        std::memory_order_relaxed);
    enabled_ = false;
}

void AuxAudioSource::setGainDb(float gainDb) noexcept
{
    userGainDb_.store(std::clamp(gainDb, -60.f, 6.f),
                      std::memory_order_relaxed);
}

void AuxAudioSource::mixInto(float* guitar, int frameCount) noexcept
{
    if (enabled_)
        mixer_.mixInto(guitar, frameCount);
}

void AuxAudioSource::recordPostMasterClips(const float* output,
                                           int frameCount) noexcept
{
    if (enabled_)
        mixer_.recordPostMasterClips(output, frameCount);
}

void AuxAudioSource::downmixS16Stereo(const int16_t* interleaved,
                                      float* mono,
                                      std::size_t frames) noexcept
{
    if (interleaved == nullptr || mono == nullptr)
        return;
    constexpr float scale = 0.5f / 32768.f;
    for (std::size_t i = 0; i < frames; ++i) {
        const int32_t sum = static_cast<int32_t>(interleaved[i * 2]) +
                            static_cast<int32_t>(interleaved[i * 2 + 1]);
        mono[i] = static_cast<float>(sum) * scale;
    }
}

bool AuxAudioSource::waitForStop(unsigned int milliseconds) const
{
    constexpr unsigned int quantumMs = 25;
    for (unsigned int elapsed = 0; elapsed < milliseconds; elapsed += quantumMs) {
        if (!running_.load(std::memory_order_acquire))
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(quantumMs));
    }
    return !running_.load(std::memory_order_acquire);
}

void AuxAudioSource::publishEffectiveGain(float hostVolumeDb,
                                          bool hostMuted) noexcept
{
    mixer_.metrics().hostVolumeDb.store(hostVolumeDb, std::memory_order_relaxed);
    mixer_.metrics().hostMuted.store(hostMuted, std::memory_order_relaxed);
    const float userGainDb = userGainDb_.load(std::memory_order_relaxed);
    if (hostMuted || userGainDb <= -60.f) {
        mixer_.setTargetGainLinear(0.f);
        return;
    }

    const float totalDb = userGainDb + hostVolumeDb;
    mixer_.setTargetGainLinear(std::pow(10.f, totalDb / 20.f));
}

void AuxAudioSource::workerLoop()
{
    using Clock = std::chrono::steady_clock;
    auto lastOpenWarning = Clock::time_point::min();

    while (running_.load(std::memory_order_acquire)) {
        mixer_.metrics().state.store(
            static_cast<uint8_t>(AuxAudioState::WaitingForDevice),
            std::memory_order_relaxed);

        snd_pcm_t* pcm = nullptr;
        const int openResult = snd_pcm_open(
            &pcm, config_.device.c_str(), SND_PCM_STREAM_CAPTURE, SND_PCM_NONBLOCK);
        if (openResult < 0) {
            mixer_.metrics().openFailures.fetch_add(1, std::memory_order_relaxed);
            const auto now = Clock::now();
            if (lastOpenWarning == Clock::time_point::min() ||
                now - lastOpenWarning >= std::chrono::seconds(30)) {
                std::fprintf(stderr, "Aux audio: waiting for %s: %s\n",
                             config_.device.c_str(), snd_strerror(openResult));
                lastOpenWarning = now;
            }
            if (waitForStop(500))
                break;
            continue;
        }

        unsigned int periodFrames = config_.capturePeriodFrames;
        std::string configureError;
        if (!configureCapturePcm(pcm, config_.sampleRate,
                                 config_.capturePeriodFrames,
                                 periodFrames, configureError)) {
            std::fprintf(stderr, "Aux audio: cannot configure %s: %s\n",
                         config_.device.c_str(), configureError.c_str());
            snd_pcm_close(pcm);
            if (waitForStop(500))
                break;
            continue;
        }

        std::vector<int16_t> interleaved(
            static_cast<std::size_t>(periodFrames) * 2);
        std::vector<float> mono(periodFrames);
        HostVolumeReader hostVolume;
        const bool haveHostVolume = config_.followHostVolume &&
                                    hostVolume.open(config_.device);

        std::fprintf(stdout,
            "Aux audio: opened %s rate=%u channels=2 format=S16_LE period=%u"
            " host-volume=%s\n",
            config_.device.c_str(), config_.sampleRate, periodFrames,
            haveHostVolume ? "on" : "unavailable");

        mixer_.beginStream();
        auto nextVolumeRead = Clock::now();
        auto nextSummary = Clock::now() + std::chrono::seconds(30);
        bool reopen = false;

        while (running_.load(std::memory_order_acquire) && !reopen) {
            const int waitResult = snd_pcm_wait(pcm, 250);
            if (waitResult == 0)
                continue;
            if (waitResult < 0) {
                if (waitResult == -EPIPE) {
                    if (snd_pcm_prepare(pcm) >= 0) {
                        mixer_.metrics().recoveries.fetch_add(
                            1, std::memory_order_relaxed);
                        continue;
                    }
                }
                reopen = true;
                continue;
            }

            const snd_pcm_sframes_t frames = snd_pcm_readi(
                pcm, interleaved.data(), periodFrames);
            if (frames == -EAGAIN || frames == -EINTR)
                continue;
            if (frames == -EPIPE) {
                if (snd_pcm_prepare(pcm) >= 0) {
                    mixer_.metrics().recoveries.fetch_add(
                        1, std::memory_order_relaxed);
                    continue;
                }
                reopen = true;
                continue;
            }
            if (frames < 0) {
                reopen = true;
                continue;
            }
            if (frames == 0)
                continue;

            const std::size_t count = static_cast<std::size_t>(frames);
            downmixS16Stereo(interleaved.data(), mono.data(), count);
            mixer_.producerWrite(mono.data(), count);

            const auto now = Clock::now();
            if (now >= nextVolumeRead) {
                float hostVolumeDb = 0.f;
                bool hostMuted = false;
                if (haveHostVolume)
                    hostVolume.read(hostVolumeDb, hostMuted);
                publishEffectiveGain(hostVolumeDb, hostMuted);
                nextVolumeRead = now + std::chrono::milliseconds(100);
            }

            if (now >= nextSummary) {
                const auto m = metrics();
                std::fprintf(stderr,
                    "[aux] fill=%llu min=%llu max=%llu underruns=%llu "
                    "overruns=%llu resets=%llu discarded=%llu inserted=%llu "
                    "host=%+.1f dB%s clips=%llu\n",
                    static_cast<unsigned long long>(m.currentOccupancy),
                    static_cast<unsigned long long>(m.minimumOccupancy),
                    static_cast<unsigned long long>(m.maximumOccupancy),
                    static_cast<unsigned long long>(m.underruns),
                    static_cast<unsigned long long>(m.overruns),
                    static_cast<unsigned long long>(m.resets),
                    static_cast<unsigned long long>(m.discardedFrames),
                    static_cast<unsigned long long>(m.insertedSilenceFrames),
                    m.hostVolumeDb, m.hostMuted ? " muted" : "",
                    static_cast<unsigned long long>(m.clippedSamples));
                nextSummary = now + std::chrono::seconds(30);
            }
        }

        mixer_.endStream();
        snd_pcm_drop(pcm);
        snd_pcm_close(pcm);
        if (reopen)
            std::fprintf(stderr, "Aux audio: stream unavailable; reopening\n");
        if (running_.load(std::memory_order_acquire) && waitForStop(500))
            break;
    }
}

} // namespace hexcaster

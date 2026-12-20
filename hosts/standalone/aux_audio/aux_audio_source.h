#pragma once

#include "aux_audio_mixer.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <thread>

namespace hexcaster {

/**
 * Optional, isolated USB play-along source.
 *
 * Its worker owns all auxiliary ALSA operations. The guitar thread sees only
 * mixInto(), which consumes an already-converted mono float FIFO without
 * blocking, allocating or touching ALSA.
 */
class AuxAudioSource {
public:
    struct Config {
        std::string device;
        unsigned int sampleRate = 48000;
        std::size_t maxBlockFrames = 128;
        unsigned int capturePeriodFrames = 480;
        unsigned int bufferMs = 340;
        unsigned int targetMs = 100;
        unsigned int lowWaterMs = 50;
        unsigned int highWaterMs = 150;
        float initialGainDb = -30.f;
        bool followHostVolume = true;
    };

    AuxAudioSource() = default;
    ~AuxAudioSource();

    AuxAudioSource(const AuxAudioSource&) = delete;
    AuxAudioSource& operator=(const AuxAudioSource&) = delete;

    bool start(const Config& config);
    void stop();

    void setGainDb(float gainDb) noexcept;
    void mixInto(float* guitar, int frameCount) noexcept;
    void recordPostMasterClips(const float* output, int frameCount) noexcept;

    bool enabled() const noexcept { return enabled_; }
    AuxAudioMetricsSnapshot metrics() const noexcept
    {
        return mixer_.metrics().snapshot();
    }

    static void downmixS16Stereo(const int16_t* interleaved,
                                 float* mono,
                                 std::size_t frames) noexcept;

private:
    void workerLoop();
    bool waitForStop(unsigned int milliseconds) const;
    void publishEffectiveGain(float hostVolumeDb, bool hostMuted) noexcept;

    Config config_;
    AuxAudioMixer mixer_;
    std::atomic<bool> running_{false};
    std::atomic<float> userGainDb_{-30.f};
    std::thread worker_;
    bool enabled_ = false;
};

} // namespace hexcaster

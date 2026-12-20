#pragma once

#include "aux_audio_metrics.h"
#include "aux_audio_ring.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace hexcaster {

class AuxAudioMixer {
public:
    struct Config {
        unsigned int sampleRate = 48000;
        std::size_t maxBlockFrames = 128;
        std::size_t capacityFrames = 16384;
        std::size_t targetFrames = 4800;
        std::size_t lowWaterFrames = 2400;
        std::size_t highWaterFrames = 7200;
        float smoothingMs = 15.f;
    };

    bool configure(const Config& config);

    std::size_t producerWrite(const float* mono, std::size_t frames) noexcept;
    void beginStream() noexcept;
    void endStream() noexcept;

    void setTargetGainLinear(float gain) noexcept;
    void mixInto(float* guitar, int frameCount) noexcept;
    void recordPostMasterClips(const float* output, int frameCount) noexcept;

    AuxAudioMetrics& metrics() noexcept { return metrics_; }
    const AuxAudioMetrics& metrics() const noexcept { return metrics_; }

    std::size_t occupancy() const noexcept { return ring_.occupancy(); }

private:
    AuxAudioRing ring_;
    AuxAudioMetrics metrics_;
    Config config_;
    std::vector<float> scratch_;

    std::atomic<uint64_t> streamGeneration_{0};
    std::atomic<bool> producerActive_{false};
    std::atomic<float> targetGainLinear_{0.f};

    uint64_t consumerGeneration_ = 0;
    bool primed_ = false;
    float currentGainLinear_ = 0.f;
    float smoothingCoefficient_ = 0.f;
};

} // namespace hexcaster

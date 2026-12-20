#include "aux_audio_mixer.h"

#include <algorithm>
#include <cmath>

namespace hexcaster {

namespace {

void increment(std::atomic<uint64_t>& counter, uint64_t amount = 1) noexcept
{
    counter.fetch_add(amount, std::memory_order_relaxed);
}

} // namespace

bool AuxAudioMixer::configure(const Config& config)
{
    if (config.sampleRate == 0 || config.maxBlockFrames == 0 ||
        config.lowWaterFrames >= config.targetFrames ||
        config.targetFrames >= config.highWaterFrames ||
        config.highWaterFrames >= config.capacityFrames)
        return false;

    if (!ring_.configure(config.capacityFrames))
        return false;

    config_ = config;
    scratch_.assign(config.maxBlockFrames, 0.f);
    const float seconds = std::max(config.smoothingMs, 0.f) / 1000.f;
    smoothingCoefficient_ = seconds > 0.f
        ? std::exp(-1.f / (seconds * static_cast<float>(config.sampleRate)))
        : 0.f;
    currentGainLinear_ = 0.f;
    primed_ = false;
    streamGeneration_.store(0, std::memory_order_relaxed);
    producerActive_.store(false, std::memory_order_relaxed);
    consumerGeneration_ = 0;
    metrics_.state.store(static_cast<uint8_t>(AuxAudioState::Priming),
                         std::memory_order_relaxed);
    return true;
}

std::size_t AuxAudioMixer::producerWrite(const float* mono,
                                         std::size_t frames) noexcept
{
    const std::size_t written = ring_.write(mono, frames);
    if (written < frames) {
        increment(metrics_.overruns);
        increment(metrics_.discardedFrames, frames - written);
    }
    metrics_.observeOccupancy(ring_.occupancy());
    return written;
}

void AuxAudioMixer::beginStream() noexcept
{
    streamGeneration_.fetch_add(1, std::memory_order_acq_rel);
    // Publish the new generation before activity. An acquire load that sees
    // producerActive_ true must also see the generation change and flush any
    // samples left by a previous host connection.
    producerActive_.store(true, std::memory_order_release);
    increment(metrics_.reconnects);
    metrics_.state.store(static_cast<uint8_t>(AuxAudioState::Priming),
                         std::memory_order_relaxed);
}

void AuxAudioMixer::endStream() noexcept
{
    producerActive_.store(false, std::memory_order_release);
    streamGeneration_.fetch_add(1, std::memory_order_acq_rel);
    metrics_.state.store(static_cast<uint8_t>(AuxAudioState::WaitingForDevice),
                         std::memory_order_relaxed);
}

void AuxAudioMixer::setTargetGainLinear(float gain) noexcept
{
    targetGainLinear_.store(std::max(gain, 0.f), std::memory_order_relaxed);
}

void AuxAudioMixer::mixInto(float* guitar, int frameCount) noexcept
{
    if (guitar == nullptr || frameCount <= 0)
        return;

    const std::size_t frames = static_cast<std::size_t>(frameCount);
    if (frames > scratch_.size()) {
        increment(metrics_.insertedSilenceFrames, frames);
        return;
    }

    const uint64_t generation = streamGeneration_.load(std::memory_order_acquire);
    if (generation != consumerGeneration_) {
        // Generation 1 is the first stream and its producer may have filled the
        // FIFO before this callback runs. Any later generation follows at
        // least one disconnect and must flush samples from the old host stream.
        if (generation > 1) {
            const std::size_t discarded = ring_.discardAll();
            increment(metrics_.discardedFrames, discarded);
        }
        consumerGeneration_ = generation;
        primed_ = false;
        currentGainLinear_ = 0.f;
    }

    if (!producerActive_.load(std::memory_order_acquire)) {
        metrics_.observeOccupancy(ring_.occupancy());
        return;
    }

    std::size_t available = ring_.occupancy();
    if (available > config_.highWaterFrames) {
        const std::size_t discarded = ring_.discardTo(config_.targetFrames);
        increment(metrics_.discardedFrames, discarded);
        increment(metrics_.resets);
        available -= discarded;
    }

    if (!primed_) {
        if (available < config_.targetFrames) {
            increment(metrics_.insertedSilenceFrames, frames);
            metrics_.observeOccupancy(available);
            metrics_.state.store(static_cast<uint8_t>(AuxAudioState::Priming),
                                 std::memory_order_relaxed);
            return;
        }
        primed_ = true;
        currentGainLinear_ = 0.f;
        // Startup fill is not clock-drift data. Start the useful min/max
        // window when consumption begins; a later depletion can still record
        // zero and remains visible as an underrun.
        metrics_.resetOccupancyExtrema(available);
    }

    if (available < frames || available < config_.lowWaterFrames) {
        const std::size_t discarded = ring_.discardAll();
        increment(metrics_.discardedFrames, discarded);
        increment(metrics_.underruns);
        increment(metrics_.insertedSilenceFrames, frames);
        primed_ = false;
        currentGainLinear_ = 0.f;
        metrics_.observeOccupancy(0);
        metrics_.state.store(static_cast<uint8_t>(AuxAudioState::Priming),
                             std::memory_order_relaxed);
        return;
    }

    const std::size_t read = ring_.read(scratch_.data(), frames);
    if (read != frames) {
        increment(metrics_.underruns);
        increment(metrics_.insertedSilenceFrames, frames);
        primed_ = false;
        currentGainLinear_ = 0.f;
        return;
    }

    const float target = targetGainLinear_.load(std::memory_order_relaxed);
    const float oneMinusCoefficient = 1.f - smoothingCoefficient_;
    for (std::size_t i = 0; i < frames; ++i) {
        currentGainLinear_ = smoothingCoefficient_ * currentGainLinear_ +
                             oneMinusCoefficient * target;
        if (target == 0.f && currentGainLinear_ < 1.0e-7f)
            currentGainLinear_ = 0.f;
        guitar[i] += scratch_[i] * currentGainLinear_;
    }

    metrics_.observeOccupancy(ring_.occupancy());
    metrics_.state.store(static_cast<uint8_t>(AuxAudioState::Running),
                         std::memory_order_relaxed);
}

void AuxAudioMixer::recordPostMasterClips(const float* output,
                                          int frameCount) noexcept
{
    if (output == nullptr || frameCount <= 0)
        return;

    uint64_t clipped = 0;
    for (int i = 0; i < frameCount; ++i)
        if (output[i] > 1.f || output[i] < -1.f)
            ++clipped;
    if (clipped > 0)
        increment(metrics_.clippedSamples, clipped);
}

} // namespace hexcaster

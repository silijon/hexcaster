#include "hexcaster/param_registry.h"
#include <algorithm>

namespace hexcaster {

// Static parameter metadata: {defaultValue, minValue, maxValue}
// Index must match ParamId enum values.
const std::array<ParamRegistry::ParamInfo, ParamRegistry::kNumParams>
ParamRegistry::kParamInfo = []() {
    std::array<ParamInfo, kNumParams> info{};

    // Initialise all to a safe default
    for (auto& p : info) {
        p = {0.f, -1e9f, 1e9f};
    }

    auto idx = [](ParamId id) { return static_cast<int>(id); };

    // Bloom
    info[idx(ParamId::BloomBasePre_dB)]  = { 0.f,  -24.f, 24.f };
    info[idx(ParamId::BloomBasePost_dB)] = { 0.f,  -24.f, 24.f };
    info[idx(ParamId::BloomDepth_dB)]      = { 20.f,   0.f,  32.f };
    info[idx(ParamId::BloomCompensation)] = { 0.33f,  0.f,   2.f };
    info[idx(ParamId::BloomAttackMs)]     = { 1.f,  0.1f, 10.f };
    info[idx(ParamId::BloomReleaseMs)]    = { 1.f,  0.1f, 10.f };
    info[idx(ParamId::BloomSensitivity_dB)]     = { 20.f,  0.f,  40.f };

    // Model-relative input trim. MIDI CC 64 is exactly 0 dB/reference level.
    info[idx(ParamId::InputGain_dB)]     = { 0.f, -12.f, 12.f };

    // Noise Gate
    info[idx(ParamId::NoiseGateThreshold_dB)] = { -60.f, -80.f,   0.f };
    info[idx(ParamId::NoiseGateAttackMs)]     = {   0.5f,  0.1f,  10.f };
    info[idx(ParamId::NoiseGateReleaseMs)]    = {  50.f,   5.f,  500.f };
    info[idx(ParamId::NoiseGateHoldMs)]       = {  50.f,   0.f,  500.f };

    // Mid-Sweep EQ
    info[idx(ParamId::EqGain_dB)]  = {    0.f, -12.f,  12.f };
    info[idx(ParamId::EqSweepHz)]  = { 1000.f, 300.f, 4500.f };
    info[idx(ParamId::EqQ)]        = {    0.8f,  0.3f,   3.f };

    // Master Volume
    info[idx(ParamId::MasterVolume_dB)] = { 0.f, -60.f, 24.f };

    // Shelf EQ
    info[idx(ParamId::HighShelfHz)]      = { 3000.f, 1000.f, 16000.f };
    info[idx(ParamId::HighShelfGain_dB)] = {    0.f,  -32.f,    12.f };
    info[idx(ParamId::HighShelfBw)]      = {    1.5f,   0.1f,     4.f };
    info[idx(ParamId::LowShelfHz)]       = {  175.f,   40.f,   1000.f };
    info[idx(ParamId::LowShelfGain_dB)]  = {    0.f,  -32.f,     12.f };
    info[idx(ParamId::LowShelfBw)]       = {    1.5f,   0.1f,     4.f };

    // Play-along audio starts deliberately quiet. Host volume is applied by
    // the standalone auxiliary source in addition to this user trim.
    info[idx(ParamId::AuxGain_dB)]       = {  -30.f,  -60.f,      6.f };

    return info;
}();

ParamRegistry::ParamRegistry()
{
    resetToDefaults();
}

void ParamRegistry::set(ParamId id, float value)
{
    const int i = static_cast<int>(id);
    if (i < 0 || i >= kNumParams) return;

    const auto& info = kParamInfo[i];
    const float clamped = std::clamp(value, info.minValue, info.maxValue);
    values_[i].store(clamped, std::memory_order_relaxed);
}

float ParamRegistry::get(ParamId id) const
{
    const int i = static_cast<int>(id);
    if (i < 0 || i >= kNumParams) return 0.f;
    return values_[i].load(std::memory_order_relaxed);
}

void ParamRegistry::resetToDefaults()
{
    for (int i = 0; i < kNumParams; ++i) {
        values_[i].store(kParamInfo[i].defaultValue, std::memory_order_relaxed);
    }
}

float ParamRegistry::getDefault(ParamId id)
{
    const int i = static_cast<int>(id);
    if (i < 0 || i >= kNumParams) return 0.f;
    return kParamInfo[i].defaultValue;
}

ParamRegistry::Range ParamRegistry::getRange(ParamId id) const
{
    const int i = static_cast<int>(id);
    if (i < 0 || i >= kNumParams) return {0.f, 1.f};
    return {kParamInfo[i].minValue, kParamInfo[i].maxValue};
}

} // namespace hexcaster

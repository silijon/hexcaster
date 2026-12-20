#pragma once

#include "eq_mode.h"
#include "hexcaster/combined_eq.h"
#include "hexcaster/param_registry.h"

namespace hexcaster {

// Host-owned EQs. Selection is fixed before pipeline preparation; only the
// selected stage is processed. Sync performs bounded atomic parameter reads.
class StandaloneEq {
public:
    explicit StandaloneEq(EqMode mode = EqMode::Shelf) : mode_(mode) {}

    ProcessorStage& stage()
    {
        if (mode_ == EqMode::Combined) return combined_;
        if (mode_ == EqMode::Sweep) return mid_;
        return shelf_;
    }

    void sync(const ParamRegistry& params)
    {
        if (mode_ == EqMode::Combined) {
            CombinedEQ::Settings settings;
            settings.lowGainDb = params.get(ParamId::LowShelfGain_dB);
            settings.lowHz = params.get(ParamId::LowShelfHz);
            settings.lowBandwidth = params.get(ParamId::LowShelfBw);
            settings.midGainDb = params.get(ParamId::EqGain_dB);
            settings.midHz = params.get(ParamId::EqSweepHz);
            settings.midQ = params.get(ParamId::EqQ);
            settings.highGainDb = params.get(ParamId::HighShelfGain_dB);
            settings.highHz = params.get(ParamId::HighShelfHz);
            settings.highBandwidth = params.get(ParamId::HighShelfBw);
            combined_.setParameters(settings);
        } else if (mode_ == EqMode::Sweep) {
            mid_.setGainDb(params.get(ParamId::EqGain_dB));
            mid_.setSweepHz(params.get(ParamId::EqSweepHz));
            mid_.setQ(params.get(ParamId::EqQ));
        } else {
            shelf_.setHighShelfGainDb(params.get(ParamId::HighShelfGain_dB));
            shelf_.setHighShelfHz(params.get(ParamId::HighShelfHz));
            shelf_.setHighShelfBw(params.get(ParamId::HighShelfBw));
            shelf_.setLowShelfGainDb(params.get(ParamId::LowShelfGain_dB));
            shelf_.setLowShelfHz(params.get(ParamId::LowShelfHz));
            shelf_.setLowShelfBw(params.get(ParamId::LowShelfBw));
        }
    }

private:
    const EqMode mode_;
    CombinedEQ combined_;
    MidSweepEQ mid_;
    ShelfEQ shelf_;
};

} // namespace hexcaster

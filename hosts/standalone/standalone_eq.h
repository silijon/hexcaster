#pragma once

#include "hexcaster/eq.h"
#include "hexcaster/param_registry.h"

namespace hexcaster {

// Host-owned EQs. Selection is fixed before pipeline preparation; only the
// selected stage is processed. Sync performs bounded atomic parameter reads.
class StandaloneEq {
public:
    explicit StandaloneEq(bool sweep = false) : sweep_(sweep) {}

    ProcessorStage& stage() { return sweep_ ? static_cast<ProcessorStage&>(mid_)
                                           : static_cast<ProcessorStage&>(shelf_); }

    void sync(const ParamRegistry& params)
    {
        if (sweep_) {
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
    const bool sweep_;
    MidSweepEQ mid_;
    ShelfEQ shelf_;
};

} // namespace hexcaster

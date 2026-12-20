#include "eq_screen.h"
#include "meter_widget.h"

#include <ftxui/dom/elements.hpp>

namespace hexcaster::tui {

std::vector<MeterDesc> buildEqScreenMeters(bool sweepEq)
{
    if (sweepEq) return {
        MeterDesc::fromParam("Gain", ParamId::EqGain_dB, " dB"),
        MeterDesc::fromParam("Sweep", ParamId::EqSweepHz, " Hz"),
        MeterDesc::fromParam("Q", ParamId::EqQ, ""),
    };
    return {
        MeterDesc::fromParam("Lo Shelf Gain", ParamId::LowShelfGain_dB,  " dB"),
        MeterDesc::fromParam("Hi Shelf Gain", ParamId::HighShelfGain_dB, " dB"),
    };
}

ftxui::Element renderEqScreen(const MeterData&              data,
                              const std::vector<MeterDesc>& meters,
                              int                           selectedIdx,
                              const ParamRegistry&          registry,
                              const MidiMap&                midiMap,
                              bool                          sweepEq)
{
    using namespace ftxui;
    (void)data;

    auto infoRow = hbox(Elements{
        text(sweepEq
            ? " Range: Gain [-12, +12] dB  |  Sweep [100, 2500] Hz  |  Q [0.3, 10.0]"
            : " Range: Gain [-32, +12] dB  |  Lo shelf @ 175 Hz  |  Hi shelf @ 3000 Hz") | dim,
    });
    return vbox(Elements{
        text(sweepEq ? " EQ: Mid Sweep" : " EQ: High + Low Shelf") | bold,
        text(""),
        makeMeterRow(meters, selectedIdx, data, registry, midiMap),
        text(""),
        infoRow,
    });
}

} // namespace hexcaster::tui

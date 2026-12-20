#include "eq_screen.h"
#include "meter_widget.h"

#include <ftxui/dom/elements.hpp>

namespace hexcaster::tui {

std::vector<MeterDesc> buildEqScreenMeters(EqMode mode)
{
    if (mode == EqMode::Combined) return {
        MeterDesc::fromParam("Bass", ParamId::LowShelfGain_dB, " dB"),
        MeterDesc::fromParam("Mid", ParamId::EqGain_dB, " dB"),
        MeterDesc::fromParam("Mid Freq", ParamId::EqSweepHz, " Hz"),
        MeterDesc::fromParam("Mid Q", ParamId::EqQ, ""),
        MeterDesc::fromParam("Treble", ParamId::HighShelfGain_dB, " dB"),
    };
    if (mode == EqMode::Sweep) return {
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
                              EqMode                        mode)
{
    using namespace ftxui;
    (void)data;

    const bool hasShelves = mode != EqMode::Sweep;
    Elements info;
    if (hasShelves) {
        info.push_back(text(" Shelves: " + std::to_string(static_cast<int>(registry.get(ParamId::LowShelfHz)))
            + " Hz / " + std::to_string(static_cast<int>(registry.get(ParamId::HighShelfHz)))
            + " Hz  |  Gain [-32, +12] dB") | dim);
    }
    if (mode != EqMode::Shelf) {
        info.push_back(text(" Mid: Gain [-12, +12] dB  |  Sweep [100, 2500] Hz  |  Q [0.3, 10.0]") | dim);
    }
    const char* title = mode == EqMode::Combined ? " EQ: Bass + Mid Sweep + Treble"
        : mode == EqMode::Sweep ? " EQ: Mid Sweep" : " EQ: High + Low Shelf";
    return vbox(Elements{
        text(title) | bold,
        text(""),
        makeMeterRow(meters, selectedIdx, data, registry, midiMap),
        text(""),
        vbox(std::move(info)),
    });
}

} // namespace hexcaster::tui

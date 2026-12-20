#include "main_screen.h"
#include "meter_widget.h"

#include <ftxui/dom/elements.hpp>
#include <string>

namespace hexcaster::tui {

std::vector<MeterDesc> buildMainScreenMeters()
{
    return {
        // Gate activity: observation-only (gate gain [0,1])
        MeterDesc::fromObservation("Gate",
            [](const MeterData& d) { return d.gateGain; },
            ""),

        // Gate threshold: registry param (dB)
        MeterDesc::fromParam("Threshold", ParamId::NoiseGateThreshold_dB, " dB"),

        MeterDesc::fromParam("In Trim", ParamId::InputGain_dB, " dB"),

        MeterDesc::fromObservationRanged("NAM Cal",
            [](const MeterData& d) { return d.modelCalibration; }, -24.f, 24.f, " dB"),

        MeterDesc::fromObservationRanged("NAM In",
            [](const MeterData& d) { return d.effectiveInputGain; }, -36.f, 36.f, " dB"),

        // Master volume: registry param (dB)
        MeterDesc::fromParam("Out Vol", ParamId::MasterVolume_dB, " dB"),

        MeterDesc::fromParam("Aux", ParamId::AuxGain_dB, " dB"),
    };
}

ftxui::Element renderMainScreen(const MeterData&              data,
                                const std::vector<MeterDesc>& meters,
                                int                           selectedIdx,
                                const ParamRegistry&          registry,
                                const MidiMap&                midiMap)
{
    using namespace ftxui;

    // Gate state text row
    const char* stateLabel = gateStateStr(data.gateState);

    auto stateRow = hbox(Elements{
        text(" Gate state: "),
        text(stateLabel) | bold,
    });
    const char* auxState = "off";
    switch (data.auxState) {
        case 1: auxState = "waiting"; break;
        case 2: auxState = "priming"; break;
        case 3: auxState = "running"; break;
        default: break;
    }
    auto auxRow = hbox(Elements{
        text(" Aux: "), text(auxState) | bold,
        text("  fill=" + std::to_string(data.auxOccupancy)),
        text("  underruns=" + std::to_string(data.auxUnderruns)),
        text("  resets=" + std::to_string(data.auxResets)),
    });
    return vbox(Elements{
        text(" Main: Noise Gate + Levels") | bold,
        text(""),
        makeMeterRow(meters, selectedIdx, data, registry, midiMap),
        text(""),
        stateRow,
        auxRow,
    });
}

} // namespace hexcaster::tui

#include "tui/screens/eq_screen.h"

#include <ftxui/screen/screen.hpp>
#include <array>
#include <cstdio>
#include <string>

int main()
{
    using namespace hexcaster;
    using namespace hexcaster::tui;
    const auto meters = buildEqScreenMeters(EqMode::Combined);
    const std::array<ParamId, 5> expected{
        ParamId::LowShelfGain_dB, ParamId::EqGain_dB, ParamId::EqSweepHz,
        ParamId::EqQ, ParamId::HighShelfGain_dB
    };
    if (meters.size() != expected.size()) return 1;
    for (std::size_t i = 0; i < expected.size(); ++i)
        if (meters[i].paramId != expected[i]) return 1;
    if (buildEqScreenMeters(EqMode::Shelf).size() != 2 ||
        buildEqScreenMeters(EqMode::Sweep).size() != 3) return 1;

    ParamRegistry registry;
    MidiMap midi;
    registry.set(ParamId::LowShelfHz, 180);
    registry.set(ParamId::HighShelfHz, 2200);
    registry.set(ParamId::EqSweepHz, 270);
    registry.set(ParamId::EqGain_dB, -4);
    midi.map(4, ParamId::EqQ);
    midi.dispatch(4, 127, registry);
    MeterData snapshot;
    auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(110), ftxui::Dimension::Fixed(30));
    ftxui::Render(screen, renderEqScreen(snapshot, meters, 0, registry, midi, EqMode::Combined));
    auto text = screen.ToString();
    for (const auto* value : {"Bass", "Mid", "Mid Freq", "Mid Q", "Treble", "270.0 Hz",
                              "-4.0 dB", "10.0", "[MIDI]", "180 Hz / 2200 Hz"}) {
        if (text.find(value) == std::string::npos) {
            std::fprintf(stderr, "EQ screen missing '%s'\n%s\n", value, text.c_str());
            return 1;
        }
    }
    midi.dispatch(4, 0, registry);
    ftxui::Render(screen, renderEqScreen(snapshot, meters, 0, registry, midi, EqMode::Combined));
    if (screen.ToString().find("0.3") == std::string::npos) return 1;
    return 0;
}

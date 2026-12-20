#pragma once

#include "../meter_data.h"
#include "../../eq_mode.h"
#include "hexcaster/param_registry.h"
#include "hexcaster/midi_map.h"

#include <ftxui/dom/elements.hpp>
#include <vector>

namespace hexcaster::tui {

/**
 * EQ screen: controls for the EQ selected at startup.
 */

std::vector<MeterDesc> buildEqScreenMeters(EqMode mode);

ftxui::Element renderEqScreen(const MeterData&              data,
                              const std::vector<MeterDesc>& meters,
                              int                           selectedIdx,
                              const ParamRegistry&          registry,
                              const MidiMap&                midiMap,
                              EqMode                        mode);

} // namespace hexcaster::tui

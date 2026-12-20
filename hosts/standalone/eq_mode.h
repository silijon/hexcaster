#pragma once

namespace hexcaster {

enum class EqMode { Shelf, Sweep, Combined };

inline const char* eqModeName(EqMode mode)
{
    switch (mode) {
    case EqMode::Shelf: return "shelf";
    case EqMode::Sweep: return "sweep";
    case EqMode::Combined: return "combined";
    }
    return "shelf";
}

} // namespace hexcaster

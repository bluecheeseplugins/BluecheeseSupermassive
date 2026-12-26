#pragma once

// ============================================================================
//  Parameters.h
//  Single source of truth for parameter IDs, ranges, defaults and the
//  factory preset table.  The processor, editor and tests all read from
//  here — no string literals are scattered through the code base.
//
//  IDs carry an explicit version (ParameterID{"decay", 1}) so that a future
//  incompatible layout change can be migrated instead of silently breaking
//  saved sessions.
// ============================================================================

#include <JuceHeader.h>

#include <array>

#include "Dsp/ParameterRanges.h"

namespace bluecheese::param
{

inline constexpr const char* kDecay = "decay";
inline constexpr const char* kMix = "mix";
inline constexpr const char* kBypass = "bypass";

// One factory preset, in parameter units (seconds / percent).
struct Preset final
{
    const char* name;
    float decaySeconds; // 0.5..20 (RT60)
    float mixPct;       // 0..100
};

// Factory presets (UI prototype).  Entry 0 is the "Init" state of a fresh
// instance; it is built from the same default constants (4.0 s / 35%) as
// the parameter layout, so the two cannot drift apart.
inline constexpr std::array<Preset, 7> kPresets
{
    Preset { "Init",      bluecheese::dsp::kDefaultDecaySeconds, bluecheese::dsp::kDefaultMixPct },
    Preset { "Massive",   10.0f, 45.0f },
    Preset { "Dream",      7.0f, 40.0f },
    Preset { "Hall",       5.0f, 38.0f },
    Preset { "Cathedral", 14.0f, 42.0f },
    Preset { "Dark",       8.0f, 50.0f },
    Preset { "Ethereal",  12.0f, 32.0f },
};

[[nodiscard]] juce::AudioProcessorValueTreeState::ParameterLayout createParameterLayout();

} // namespace bluecheese::param

#include "Parameters.h"

#include <cmath>

namespace bluecheese::param
{
namespace
{

[[nodiscard]] juce::String formatSeconds (float value, int /*decimalPlaces*/)
{
    return juce::String (value, 2) + " s";
}

[[nodiscard]] juce::String formatPercent (float value, int /*decimalPlaces*/)
{
    return juce::String (static_cast<int> (std::round (value))) + " %";
}

} // namespace

juce::AudioProcessorValueTreeState::ParameterLayout createParameterLayout()
{
    using namespace juce;
    namespace ranges = bluecheese::dsp;

    // Decay: 0.5..20 s with a logarithmic feel (data-log="1" in the
    // prototype).  JUCE's skew maps the normalised knob position to
    // value = min + (max - min) * n^(1/skew); with skew 0.42 the midpoint
    // of the travel lands near the geometric mean (~3.2 s), so the
    // musically dense 1-8 s region gets a fair share of the knob while
    // 20 s stays reachable at the top.
    auto decayRange = NormalisableRange<float> (ranges::kDecayMinSeconds, ranges::kDecayMaxSeconds, 0.01f, 0.42f);

    const auto mixRange = NormalisableRange<float> (ranges::kMixMinPct, ranges::kMixMaxPct, 0.1f);

    const auto percentAttributes = AudioParameterFloatAttributes()
                                       .withStringFromValueFunction (formatPercent)
                                       .withLabel (" %");

    return {
        std::make_unique<AudioParameterFloat> (ParameterID { kDecay, 1 }, "Decay", decayRange,
                                               ranges::kDefaultDecaySeconds,
                                               AudioParameterFloatAttributes()
                                                   .withStringFromValueFunction (formatSeconds)
                                                   .withLabel ("s")),

        std::make_unique<AudioParameterFloat> (ParameterID { kMix, 1 }, "Mix", mixRange,
                                               ranges::kDefaultMixPct, percentAttributes),

        // The JUCE bypass parameter: getBypassParameter() returns it, the
        // host drives it, and processBlock honours it (JUCE 8 contract).
        std::make_unique<AudioParameterBool> (ParameterID { kBypass, 1 }, "Bypass", false),
    };
}

} // namespace bluecheese::param

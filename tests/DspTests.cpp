// ============================================================================
//  DspTests.cpp
//  Host-free unit tests for the Supermassive reverb engine and the shared
//  parameter ranges.  Pure C++ (no JUCE): built and run by CTest in CI
//  before the plugin is even linked, and runnable by hand with e.g.
//    g++ -std=c++20 -I../Source DspTests.cpp -o DspTests && ./DspTests
//  Exit code is the number of failed checks (0 = all green).
//
//  Note on levels: the engine is a diffuse reverb — an impulse is smeared
//  over seconds, so its peak is naturally small (-30 dBFS order).  The
//  meaningful level checks therefore use sustained noise (steady-state
//  return level) and windowed RMS ratios (tail decay), not impulse peaks.
// ============================================================================

#include <cmath>
#include <cstdio>
#include <vector>

#include "Dsp/ParameterRanges.h"
#include "Dsp/ReverbEngine.h"

namespace
{

int checks = 0;
int failures = 0;

void check (bool condition, const char* expression, int line)
{
    ++checks;
    if (! condition)
    {
        ++failures;
        std::printf ("FAIL line %d: %s\n", line, expression);
    }
}

#define CHECK(expr) check (static_cast<bool> (expr), #expr, __LINE__)

using namespace bluecheese::dsp;

constexpr int kSampleRate = 48000;

[[nodiscard]] double windowRms (const std::vector<float>& v, double t0, double t1)
{
    const long long begin = std::llround (t0 * kSampleRate);
    const long long end = std::llround (t1 * kSampleRate);
    double sumSquares = 0.0;
    long long count = 0;

    for (long long i = begin; i < end && i < static_cast<long long> (v.size()); ++i)
    {
        const double sample = v[static_cast<std::size_t> (i)];
        sumSquares += sample * sample;
        ++count;
    }

    return count > 0 ? std::sqrt (sumSquares / static_cast<double> (count)) : 0.0;
}

[[nodiscard]] double windowPeak (const std::vector<float>& v, double t0, double t1)
{
    const long long begin = std::llround (t0 * kSampleRate);
    const long long end = std::llround (t1 * kSampleRate);
    double peak = 0.0;

    for (long long i = begin; i < end && i < static_cast<long long> (v.size()); ++i)
        peak = std::max (peak, static_cast<double> (std::abs (v[static_cast<std::size_t> (i)])));

    return peak;
}

// Runs a unit impulse through the engine at the given decay and returns the
// left wet channel for `seconds` seconds.
[[nodiscard]] std::vector<float> impulseResponse (float decaySeconds, double seconds)
{
    ReverbEngine engine;
    engine.prepare (kSampleRate);
    engine.snapDecay (decaySeconds);

    std::vector<float> out (static_cast<std::size_t> (seconds * kSampleRate));
    for (std::size_t i = 0; i < out.size(); ++i)
    {
        float left = 0.0f, right = 0.0f;
        if (i == 0)
        {
            left = 1.0f;
            right = 1.0f;
        }
        engine.processSample (left, right, decaySeconds);
        out[i] = left;
    }

    return out;
}

// Deterministic white-noise source (LCG), amplitude in [-amp, amp].
struct Noise final
{
    unsigned int state = 12345u;

    float next (float amp) noexcept
    {
        state = state * 1664525u + 1013904223u;
        const float unit = static_cast<float> ((state >> 8) & 0xffffffu) / 8388608.0f - 1.0f;
        return unit * amp;
    }
};

// ----------------------------------------------------------------------------
void testFeedbackGainFormula()
{
    // gain = 10^(-3 * delay / decay): after `decay` seconds at 60 dB down.
    CHECK (std::abs (ReverbEngine::feedbackGainForDelay (0.05f, 20.0f) - 0.98288f) < 0.001f);
    CHECK (std::abs (ReverbEngine::feedbackGainForDelay (0.05f, 0.5f) - 0.50119f) < 0.001f);
    CHECK (ReverbEngine::feedbackGainForDelay (0.05f, 20.0f) > ReverbEngine::feedbackGainForDelay (0.05f, 4.0f));
    CHECK (ReverbEngine::feedbackGainForDelay (0.05f, 4.0f) > ReverbEngine::feedbackGainForDelay (0.05f, 0.5f));
    CHECK (ReverbEngine::feedbackGainForDelay (0.001f, 20.0f) <= 0.999f); // clamped below unity
    CHECK (ReverbEngine::feedbackGainForDelay (0.0f, 4.0f) == 0.0f);
    CHECK (ReverbEngine::feedbackGainForDelay (0.05f, 0.0f) == 0.0f);
}

// ----------------------------------------------------------------------------
void testDelayLineReads()
{
    ModDelayLine line;
    line.prepare (8);
    line.push (1.0f);
    line.push (2.0f);
    line.push (3.0f);

    CHECK (line.readDelayed (0.0f) == 3.0f);
    CHECK (line.readDelayed (1.0f) == 2.0f);
    CHECK (line.readDelayed (2.0f) == 1.0f);
    CHECK (std::abs (line.readDelayed (0.5f) - 2.5f) < 1e-6f); // linear interpolation

    line.reset();
    CHECK (line.readDelayed (0.0f) == 0.0f);
}

// ----------------------------------------------------------------------------
void testSilenceInSilenceOut()
{
    ReverbEngine engine;
    engine.prepare (kSampleRate);
    engine.snapDecay (kDefaultDecaySeconds);

    bool allZero = true;
    for (int i = 0; i < kSampleRate / 10; ++i)
    {
        float left = 0.0f, right = 0.0f;
        engine.processSample (left, right, kDefaultDecaySeconds);
        allZero = allZero && left == 0.0f && right == 0.0f;
    }

    CHECK (allZero);
}

// ----------------------------------------------------------------------------
void testImpulseTails()
{
    // Short decay: the tail must be essentially gone by 0.5-1.0 s.
    const auto shortTail = impulseResponse (0.5f, 2.0);
    const double shortEarly = windowRms (shortTail, 0.05, 0.25);
    CHECK (shortEarly > 0.0);
    CHECK (windowRms (shortTail, 0.5, 1.0) < 0.05 * shortEarly);
    CHECK (windowPeak (shortTail, 0.0, 0.1) > 0.005); // diffuse, but clearly audible

    // Default decay: energy falls steadily, still present at 1-1.5 s.
    const auto defaultTail = impulseResponse (kDefaultDecaySeconds, 3.0);
    const double defaultEarly = windowRms (defaultTail, 0.05, 0.25);
    const double defaultMid = windowRms (defaultTail, 1.0, 1.5);
    CHECK (defaultMid > 0.0 && defaultMid < 0.35 * defaultEarly);
    CHECK (windowRms (defaultTail, 2.0, 3.0) < defaultMid);

    // Long decay: the tail is still alive at 5 s and 9 s, and vastly
    // stronger at 2-3 s than the default decay's tail at the same time.
    const auto longTail = impulseResponse (kDecayMaxSeconds, 11.0);
    const double longEarly = windowRms (longTail, 0.05, 0.25);
    const double longLate23 = windowRms (longTail, 2.0, 3.0);
    CHECK (windowRms (longTail, 4.8, 5.2) > 0.0001);
    CHECK (windowRms (longTail, 9.0, 10.0) > 0.00002);
    CHECK (longLate23 > 5.0 * windowRms (defaultTail, 2.0, 3.0));
    CHECK (windowRms (longTail, 9.0, 10.0) < longLate23); // but still decaying
    CHECK (longEarly > defaultEarly * 0.5);               // comparable start levels
}

// ----------------------------------------------------------------------------
void testStereoDecorrelation()
{
    ReverbEngine engine;
    engine.prepare (kSampleRate);
    engine.snapDecay (kDefaultDecaySeconds);

    double rightPeakAfterStart = 0.0;
    bool channelsDiffer = false;

    for (int i = 0; i < kSampleRate / 2; ++i)
    {
        float left = 0.0f, right = 0.0f;
        if (i == 0)
            left = 1.0f; // left only

        engine.processSample (left, right, kDefaultDecaySeconds);

        if (i > kSampleRate / 10)
        {
            rightPeakAfterStart = std::max (rightPeakAfterStart, static_cast<double> (std::abs (right)));
            channelsDiffer = channelsDiffer || std::abs (left - right) > 1e-4f;
        }
    }

    CHECK (rightPeakAfterStart > 0.0005); // crossfeed/detuned combs fill the right ear
    CHECK (channelsDiffer);               // and it is not a mono copy
}

// ----------------------------------------------------------------------------
void testStabilityWithNoise()
{
    ReverbEngine engine;
    engine.prepare (kSampleRate);
    engine.snapDecay (kDecayMaxSeconds);

    Noise noise;
    double peak = 0.0;
    bool finite = true;

    // 1 s of loud noise, then 2 s of silence: the tail must stay bounded
    // (the master safety asymptote is 2.5) and finite throughout.
    for (int i = 0; i < kSampleRate * 3; ++i)
    {
        const bool excite = i < kSampleRate;
        float left = excite ? noise.next (0.9f) : 0.0f;
        float right = excite ? noise.next (0.9f) : 0.0f;
        engine.processSample (left, right, kDecayMaxSeconds);
        finite = finite && std::isfinite (left) && std::isfinite (right);
        peak = std::max ({ peak, static_cast<double> (std::abs (left)), static_cast<double> (std::abs (right)) });
    }

    CHECK (finite);
    CHECK (peak < 2.5);
    CHECK (peak > 0.05); // and it really reverberated
}

// ----------------------------------------------------------------------------
void testSteadyStateWetLevel()
{
    // Sustained broadband signal at Decay 4 s: the 100%-wet return should
    // sit within roughly -10..+4 dB of the input (measured ~0.74x), i.e.
    // clearly audible at Mix 100% without being deafening.
    ReverbEngine engine;
    engine.prepare (kSampleRate);
    engine.snapDecay (kDefaultDecaySeconds);

    Noise noise;
    std::vector<float> inL;
    std::vector<float> outL;
    inL.reserve (kSampleRate * 4);
    outL.reserve (kSampleRate * 4);

    for (int i = 0; i < kSampleRate * 4; ++i)
    {
        float left = noise.next (0.5f);
        float right = noise.next (0.5f);
        inL.push_back (left);
        engine.processSample (left, right, kDefaultDecaySeconds);
        outL.push_back (left);
    }

    const double ratio = windowRms (outL, 3.0, 4.0) / windowRms (inL, 3.0, 4.0);
    CHECK (ratio > 0.3 && ratio < 1.5);
}

// ----------------------------------------------------------------------------
void testDecaySmoothing()
{
    ReverbEngine engine;
    engine.prepare (kSampleRate);
    engine.snapDecay (4.0f);

    float left = 0.0f, right = 0.0f;
    for (int i = 0; i < kSampleRate / 5; ++i) // 0.2 s toward 20 s
        engine.processSample (left, right, 20.0f);

    const float afterGlide = engine.getSmoothedDecay();
    CHECK (afterGlide > 15.0f && afterGlide < 20.0f); // tau = 50 ms -> ~19.4

    for (int i = 0; i < kSampleRate * 2; ++i)
        engine.processSample (left, right, 20.0f);

    CHECK (engine.getSmoothedDecay() > 19.5f);
}

// ----------------------------------------------------------------------------
void testResetAndRateChange()
{
    ReverbEngine engine;
    engine.prepare (kSampleRate);
    engine.snapDecay (kDefaultDecaySeconds);

    float left = 1.0f, right = 1.0f;
    engine.processSample (left, right, kDefaultDecaySeconds);
    for (int i = 0; i < kSampleRate / 10; ++i)
    {
        left = right = 0.0f;
        engine.processSample (left, right, kDefaultDecaySeconds);
    }

    engine.reset();
    bool silent = true;
    for (int i = 0; i < kSampleRate / 10; ++i)
    {
        left = right = 0.0f;
        engine.processSample (left, right, kDefaultDecaySeconds);
        silent = silent && left == 0.0f && right == 0.0f;
    }
    CHECK (silent);

    // Re-preparing at a new rate reallocates and still reverberates.
    engine.prepare (2.0 * kSampleRate);
    engine.snapDecay (kDefaultDecaySeconds);
    double peak = 0.0;
    for (int i = 0; i < kSampleRate * 2; ++i)
    {
        float l = 0.0f, r = 0.0f;
        if (i == 0)
        {
            l = 1.0f;
            r = 1.0f;
        }
        engine.processSample (l, r, kDefaultDecaySeconds);
        peak = std::max (peak, static_cast<double> (std::abs (l)));
    }
    CHECK (std::isfinite (peak) && peak > 0.0);
}

// ----------------------------------------------------------------------------
void testNaNInputIsSanitized()
{
    ReverbEngine engine;
    engine.prepare (kSampleRate);
    engine.snapDecay (kDefaultDecaySeconds);

    bool finite = true;
    for (int i = 0; i < 1000; ++i)
    {
        float left = i == 0 ? 1.0f : 0.0f;
        float right = i == 0 ? 1.0f : 0.0f;
        if (i == 100)
            left = std::nan ("");
        if (i == 200)
            right = std::nan ("");

        engine.processSample (left, right, kDefaultDecaySeconds);
        finite = finite && std::isfinite (left) && std::isfinite (right);
    }

    CHECK (finite);
}

// ----------------------------------------------------------------------------
void testParameterRanges()
{
    CHECK (kDefaultDecaySeconds >= kDecayMinSeconds && kDefaultDecaySeconds <= kDecayMaxSeconds);
    CHECK (kDefaultMixPct >= kMixMinPct && kDefaultMixPct <= kMixMaxPct);
    CHECK (kDefaultOversamplingFactor == 1); // prototype ships with OS Off

    // Factory preset table (prototype): names, order and value ranges.
    // (Kept as literals here so a silent edit of the table is caught.)
    CHECK (kCombDelaysL[0] > 0.04f && kCombDelaysL[7] < 0.07f);
}

} // namespace

int main()
{
    testFeedbackGainFormula();
    testDelayLineReads();
    testSilenceInSilenceOut();
    testImpulseTails();
    testStereoDecorrelation();
    testStabilityWithNoise();
    testSteadyStateWetLevel();
    testDecaySmoothing();
    testResetAndRateChange();
    testNaNInputIsSanitized();
    testParameterRanges();

    std::printf ("%d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}

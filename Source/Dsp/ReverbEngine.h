#pragma once

// ============================================================================
//  ReverbEngine.h
//  Host-free stereo reverb: the "supermassive" tail (UI prototype).
//
//  Signal flow (per channel, L/R are detuned copies of each other):
//    input -> predelay (25 ms) -> 4 modulated input-diffusion allpasses ->
//    bank of 8 parallel feedback combs (mutually prime 45-66 ms delays,
//    one-pole damping inside every loop) -> crossfeed mix with the other
//    channel's comb sum -> 4 modulated output-diffusion allpasses -> out.
//
//  The Decay parameter is a true RT60: every comb's feedback gain is
//  derived from its own delay time, gain = 10^(-3 * delay / decayTime), so
//  the -60 dB time of the whole network tracks the knob (the fixed loop
//  damping darkens repeats over time on top of that, like air absorption).
//  Slow detuned sine modulation on every delay gives the tail its drifting,
//  chorus-like movement without any tempo sync.
//
//  The engine is 100% wet: the dry/wet Mix lives in the processor, which
//  blends this return against a latency-aligned dry line.  All state is
//  sized in prepare(); processSample() performs no allocation.
// ============================================================================

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <numbers>
#include <vector>

#include "OnePole.h"
#include "ParameterRanges.h"
#include "Safety.h"
#include "Smoother.h"

namespace bluecheese::dsp
{

// Parameter snapshot handed to the engine once per block by the processor.
struct EngineTargets final
{
    float decaySeconds = kDefaultDecaySeconds;
};

// ============================================================================
//  ModDelayLine
//  Fixed-capacity circular buffer with fractional (linear-interpolated)
//  reads.  Read semantics: readDelayed(d) returns the sample written d+1
//  pushes ago (d = 0 reads the most recent sample), which is exactly the
//  read-before-push convention the allpass/comb loops below expect.
// ============================================================================
class ModDelayLine final
{
public:
    void prepare (int capacityPow2)
    {
        buffer_.assign (static_cast<std::size_t> (capacityPow2), 0.0f);
        mask_ = capacityPow2 - 1;
        writePos_ = 0;
    }

    void reset() noexcept
    {
        std::fill (buffer_.begin(), buffer_.end(), 0.0f);
        writePos_ = 0;
    }

    void push (float sample) noexcept
    {
        if (buffer_.empty())
            return;

        buffer_[static_cast<std::size_t> (writePos_ & mask_)] = sample;
        ++writePos_;
    }

    [[nodiscard]] float readDelayed (float delaySamples) const noexcept
    {
        if (buffer_.empty())
            return 0.0f;

        const double position = static_cast<double> (writePos_ - 1) - static_cast<double> (delaySamples);
        const double floorPosition = std::floor (position);
        const auto index0 = static_cast<std::int64_t> (floorPosition);
        const auto fraction = static_cast<float> (position - floorPosition);

        const float first = buffer_[static_cast<std::size_t> (index0 & mask_)];
        const float second = buffer_[static_cast<std::size_t> ((index0 + 1) & mask_)];
        return first + (second - first) * fraction;
    }

private:
    std::vector<float> buffer_;
    int mask_ = 0;
    std::int64_t writePos_ = 0;
};

// ============================================================================
//  ReverbEngine
// ============================================================================
class ReverbEngine final
{
public:
    // (Re)sizes every delay line for the given internal sample rate.
    // Calling prepare() again with the rate it is already prepared for is
    // a no-op, so host block-size renegotiations never wipe a live tail;
    // a rate change reallocates and clears (the processor crossfades
    // across the transition).
    void prepare (double sampleRateHz)
    {
        if (sampleRateHz <= 0.0 || (prepared_ && sampleRateHz == sampleRate_))
            return;

        sampleRate_ = sampleRateHz;
        decaySmoother_.prepare (kDecaySmoothingTauSeconds, sampleRateHz);

        predelaySamples_ = static_cast<float> (kPredelaySeconds * sampleRateHz);
        const float combModSamples = kCombModulationDepthSeconds * static_cast<float> (sampleRateHz);
        const float allpassModSamples = kAllpassModulationDepthSeconds * static_cast<float> (sampleRateHz);

        for (int channel = 0; channel < 2; ++channel)
        {
            predelay_[channel].prepare (nextPow2 (static_cast<int> (predelaySamples_) + 4096));

            const float* inputDelays = channel == 0 ? kInputDiffusionDelaysL : kInputDiffusionDelaysR;
            const float* outputDelays = channel == 0 ? kOutputDiffusionDelaysL : kOutputDiffusionDelaysR;

            for (int i = 0; i < 4; ++i)
            {
                inputDiffusion_[channel][i].prepare (
                    nextPow2 (static_cast<int> (inputDelays[i] * sampleRateHz + allpassModSamples) + 4096));
                outputDiffusion_[channel][i].prepare (
                    nextPow2 (static_cast<int> (outputDelays[i] * sampleRateHz + allpassModSamples) + 4096));
            }

            for (int i = 0; i < 8; ++i)
            {
                const float delaySeconds = kCombDelaysL[i] * (channel == 0 ? 1.0f : kCombRightScale);
                auto& comb = combs_[channel][i];
                comb.delaySeconds = delaySeconds;
                comb.damping.prepare (kCombDampingCutoffHz, sampleRateHz);
                comb.line.prepare (nextPow2 (static_cast<int> (delaySeconds * sampleRateHz + combModSamples) + 4096));
            }
        }

        prepared_ = true;
    }

    void reset() noexcept
    {
        for (int channel = 0; channel < 2; ++channel)
        {
            predelay_[channel].reset();

            for (auto& line : inputDiffusion_[channel])
                line.reset();
            for (auto& line : outputDiffusion_[channel])
                line.reset();

            for (auto& comb : combs_[channel])
            {
                comb.line.reset();
                comb.damping.reset();
            }

        }
    }

    // Alias matching the processor's vocabulary (voices = delay lines).
    void clearVoices() noexcept { reset(); }

    void snapDecay (float decaySeconds) noexcept
    {
        decaySmoother_.snap (clampDecay (decaySeconds));
    }

    [[nodiscard]] float getSmoothedDecay() const noexcept { return decaySmoother_.current(); }
    [[nodiscard]] double getSampleRate() const noexcept { return sampleRate_; }

    // Feedback gain of a comb with the given delay time at the given RT60
    // decay time: after decayTime/delayTime repetitions the level has
    // fallen by exactly 60 dB.  Public for the unit tests.
    [[nodiscard]] static float feedbackGainForDelay (float delaySeconds, float decaySeconds) noexcept
    {
        if (delaySeconds <= 0.0f || decaySeconds <= 0.0f)
            return 0.0f;

        const float exponent = -3.0f * delaySeconds / decaySeconds;
        return std::clamp (std::pow (10.0f, exponent), 0.0f, 0.999f);
    }

    // Processes one stereo sample in place (input = dry source, output =
    // 100% wet reverb return).  decayTargetSeconds is smoothed in the log
    // domain, so preset jumps and automation glide without zipper noise.
    void processSample (float& left, float& right, float decayTargetSeconds) noexcept
    {
        float io[2] = { sanitizeSample (left), sanitizeSample (right) };
        const float decaySeconds = decaySmoother_.next (clampDecay (decayTargetSeconds));

        const float fs = static_cast<float> (sampleRate_);
        const float combModSamples = kCombModulationDepthSeconds * fs;
        const float allpassModSamples = kAllpassModulationDepthSeconds * fs;

        advanceModulationPhases();

        // Predelay + input diffusion.
        float diffusionOut[2] = {};
        for (int channel = 0; channel < 2; ++channel)
        {
            predelay_[channel].push (io[channel]);
            float x = predelay_[channel].readDelayed (std::max (0.0f, predelaySamples_ - 1.0f));

            const float* gains = kInputDiffusionGains;
            for (int i = 0; i < 4; ++i)
            {
                const float baseSeconds = channel == 0 ? kInputDiffusionDelaysL[i] : kInputDiffusionDelaysR[i];
                const float mod = std::sin (static_cast<float> (modPhaseIn_[channel]) + kDiffusionPhaseOffsets[i]
                                                + (channel == 0 ? 0.0f : static_cast<float> (std::numbers::pi)))
                                  * allpassModSamples;
                x = processAllpass (inputDiffusion_[channel][i], x,
                                    baseSeconds * fs + mod, gains[i]);
            }

            diffusionOut[channel] = x;
        }

        // Feedback comb banks.
        float combSum[2] = {};
        for (int channel = 0; channel < 2; ++channel)
        {
            const float drive = diffusionOut[channel] * kCombInputGain;
            float sum = 0.0f;

            for (int i = 0; i < 8; ++i)
            {
                auto& comb = combs_[channel][i];
                const float mod = std::sin (static_cast<float> (modPhaseComb_[channel]) + kCombPhaseOffsets[i]
                                                + (channel == 0 ? 0.0f : static_cast<float> (std::numbers::pi)))
                                  * combModSamples;
                const float readDelay = comb.delaySeconds * fs - 1.0f + mod;
                const float read = comb.line.readDelayed (std::max (1.0f, readDelay));
                const float filtered = comb.damping.process (read);
                const float feedback = feedbackGainForDelay (comb.delaySeconds, decaySeconds);
                comb.line.push (softSafetyLoop (drive + feedback * filtered));
                sum += read;
            }

            combSum[channel] = sum * kCombSumGain;
        }

        // Crossfeed + output diffusion.
        const float mixed[2] = { combSum[0] + kCrossfeedAmount * combSum[1],
                                 combSum[1] + kCrossfeedAmount * combSum[0] };

        for (int channel = 0; channel < 2; ++channel)
        {
            float x = mixed[channel];

            for (int i = 0; i < 4; ++i)
            {
                const float baseSeconds = channel == 0 ? kOutputDiffusionDelaysL[i] : kOutputDiffusionDelaysR[i];
                const float mod = std::sin (static_cast<float> (modPhaseOut_[channel]) + kDiffusionPhaseOffsets[i]
                                                + (channel == 0 ? 0.0f : static_cast<float> (std::numbers::pi)))
                                  * allpassModSamples;
                x = processAllpass (outputDiffusion_[channel][i], x,
                                    baseSeconds * fs + mod, kOutputDiffusionGain);
            }

            io[channel] = softSafetyMaster (sanitizeSample (x));
        }

        left = io[0];
        right = io[1];
    }

private:
    struct CombVoice final
    {
        ModDelayLine line;
        OnePoleLowPass damping;
        float delaySeconds = 0.05f;
    };

    [[nodiscard]] static float clampDecay (float decaySeconds) noexcept
    {
        return std::isfinite (decaySeconds)
                   ? std::clamp (decaySeconds, kDecayMinSeconds, kDecayMaxSeconds)
                   : kDefaultDecaySeconds;
    }

    [[nodiscard]] static int nextPow2 (int atLeast) noexcept
    {
        int capacity = 1;
        while (capacity < atLeast)
            capacity <<= 1;

        return capacity;
    }

    static float processAllpass (ModDelayLine& line, float input, float delaySamples, float gain) noexcept
    {
        const float read = line.readDelayed (std::max (0.0f, delaySamples));
        const float output = -gain * input + read;
        line.push (input + gain * output);
        return output;
    }

    void advancePhase (double& phase, double rateHz) noexcept
    {
        phase += 2.0 * std::numbers::pi * rateHz / sampleRate_;
        if (phase >= 2.0 * std::numbers::pi)
            phase -= 2.0 * std::numbers::pi;
    }

    void advanceModulationPhases() noexcept
    {
        advancePhase (modPhaseComb_[0], kModulationRateCombLHz);
        advancePhase (modPhaseComb_[1], kModulationRateCombRHz);
        advancePhase (modPhaseIn_[0], kModulationRateInLHz);
        advancePhase (modPhaseIn_[1], kModulationRateInRHz);
        advancePhase (modPhaseOut_[0], kModulationRateOutLHz);
        advancePhase (modPhaseOut_[1], kModulationRateOutRHz);
    }

    // Fixed per-tap LFO phase offsets (radians), decorrelating the taps.
    static constexpr float kCombPhaseOffsets[8] = { 0.0f, 1.73f, 3.46f, 5.19f, 0.91f, 2.64f, 4.37f, 6.10f };
    static constexpr float kDiffusionPhaseOffsets[4] = { 0.0f, 2.11f, 4.22f, 1.05f };

    double sampleRate_ = kFallbackSampleRateHz;
    bool prepared_ = false;
    float predelaySamples_ = 0.0f;

    LogSmoother decaySmoother_ { LogSmoother::Domain::log };

    ModDelayLine predelay_[2];
    ModDelayLine inputDiffusion_[2][4];
    ModDelayLine outputDiffusion_[2][4];
    CombVoice combs_[2][8];

    double modPhaseComb_[2] = {};
    double modPhaseIn_[2] = {};
    double modPhaseOut_[2] = {};
};

} // namespace bluecheese::dsp

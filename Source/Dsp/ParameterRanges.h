#pragma once

// ============================================================================
//  ParameterRanges.h
//  Single source of truth for the parameter ranges/defaults and for the
//  DSP constants shared between translation units (reverb tuning,
//  modulation, smoothing time constants, ...).
//
//  Deliberately JUCE-free: the host-free DSP engine, the JUCE parameter
//  layout and the processor all read their numbers from here, so a range
//  can never be edited in one place and silently diverge in another.
//  Mix is stored by the parameter in percent (0..100) and converted to
//  0..1 by the processor before reaching the mix stage; the engine itself
//  is a 100% wet reverb return with no mix control.
// ============================================================================

namespace bluecheese::dsp
{

// Decay time (seconds): the -60 dB (RT60) tail time of the reverb, and its
// default.  The knob is logarithmic (see the layout skew in Parameters.cpp),
// matching data-log="1" in the UI prototype.
inline constexpr float kDecayMinSeconds = 0.5f;
inline constexpr float kDecayMaxSeconds = 20.0f;
inline constexpr float kDefaultDecaySeconds = 4.0f;

// Wet/dry mix (percent) and its default.
inline constexpr float kMixMinPct = 0.0f;
inline constexpr float kMixMaxPct = 100.0f;
inline constexpr float kDefaultMixPct = 35.0f;

// Oversampling factor of a fresh instance.  The prototype ships with the
// segment on "Off" (1x); the reverb is essentially linear (its only
// nonlinearity is the far-away safety limiter), so OS mainly buys extra
// aliasing headroom for extreme inputs at real CPU cost.
inline constexpr int kDefaultOversamplingFactor = 1;

// Sample rate assumed before the first prepare() (placeholder only; the
// host rate replaces it in prepareToPlay).
inline constexpr double kFallbackSampleRateHz = 48000.0;

// ----------------------------------------------------------------------------
//  Engine tuning constants
// ----------------------------------------------------------------------------

// Fixed predelay between the dry input and the diffusion network.  It keeps
// the attack/transient of the source clear of the wet return; 25 ms reads
// as "large room" without detaching the tail from the performance.
inline constexpr float kPredelaySeconds = 0.025f;

// Input-diffusion allpass chain (before the feedback combs): four gentle
// allpasses per channel spread the first reflections into a dense cloud.
// Delays are in seconds; the right channel is deliberately detuned so the
// two ears never see identical early reflections.
inline constexpr float kInputDiffusionDelaysL[4] = { 0.0013f, 0.0029f, 0.0053f, 0.0091f };
inline constexpr float kInputDiffusionDelaysR[4] = { 0.0017f, 0.0034f, 0.0061f, 0.0103f };
inline constexpr float kInputDiffusionGains[4] = { 0.78f, 0.72f, 0.66f, 0.60f };

// Output-diffusion allpass chain (after the feedback combs): the classic
// Freeverb-style vertical allpasses that smear the comb repetitions into a
// continuous tail.  Unity-ish gain (0.5) keeps them tasteful.
inline constexpr float kOutputDiffusionDelaysL[4] = { 0.0051f, 0.0126f, 0.0100f, 0.0077f };
inline constexpr float kOutputDiffusionDelaysR[4] = { 0.0054f, 0.0131f, 0.0096f, 0.0081f };
inline constexpr float kOutputDiffusionGain = 0.5f;

// Feedback comb bank: eight parallel combs per channel with mutually prime
// delay times around 45-66 ms (the Freeverb tuning set scaled by 1.8 for a
// bigger space).  The right channel set is the left set scaled by 1.008 so
// the ears decorrelate without either side sounding out of tune with the
// other.  Each comb's feedback gain is derived from its own delay time and
// the Decay knob so that the measured -60 dB time tracks the knob:
//   gain = 10^(-3 * delayTime / decayTime).
inline constexpr float kCombDelaysL[8] = { 0.0452f, 0.0481f, 0.0515f, 0.0546f,
                                           0.0573f, 0.0600f, 0.0627f, 0.0651f };
inline constexpr float kCombRightScale = 1.008f;

// Comb-loop damping: a one-pole low-pass inside every feedback loop.  A
// fixed 14 kHz cutoff darkens the tail progressively with each repetition
// (like air absorption in a real hall) without needing a Tone knob.
inline constexpr double kCombDampingCutoffHz = 14000.0;

// Crossfeed between the comb banks: a fraction of the opposite channel's
// comb sum is added before the output diffusion, which welds the two ears
// into one space instead of two independent mono reverbs.
inline constexpr float kCrossfeedAmount = 0.18f;

// Level staging: the diffusion output drives the comb bank at this gain,
// and the comb sum is scaled by this factor afterwards.  Calibrated so a
// sustained broadband signal returns at roughly -3 dB (Decay 4 s) to
// +2 dB (Decay 20 s) relative to the input at 100% wet, with the loop
// safety limiter still essentially transparent.
inline constexpr float kCombInputGain = 0.25f;
inline constexpr float kCombSumGain = 1.00f;

// Slow modulation ("supermassive" drift): every diffusion allpass and comb
// delay is gently modulated by detuned sine LFOs in the 0.05-0.17 Hz range.
// Depths are in seconds; comb modulation of +/-0.35 ms is subtle wow on the
// repeats, allpass modulation spreads the smear over time.
inline constexpr float kCombModulationDepthSeconds = 0.00035f;
inline constexpr float kAllpassModulationDepthSeconds = 0.00025f;
inline constexpr double kModulationRateCombLHz = 0.07;
inline constexpr double kModulationRateCombRHz = 0.09;
inline constexpr double kModulationRateInLHz = 0.11;
inline constexpr double kModulationRateInRHz = 0.13;
inline constexpr double kModulationRateOutLHz = 0.05;
inline constexpr double kModulationRateOutRHz = 0.06;

// Parameter smoothing time constant for Decay (log domain, seconds).  A
// 50 ms tau glides between presets without zipper noise or pitch smear in
// the tail.
inline constexpr double kDecaySmoothingTauSeconds = 0.050;

} // namespace bluecheese::dsp

#pragma once

// ============================================================================
//  PluginProcessor.h
//  JUCE/VST3 glue around the host-free reverb engine (see Dsp/ReverbEngine.h).
//
//  Responsibilities:
//    * parameter definitions and state (APVTS + GLOBAL oversampling tree)
//    * prepare/process lifecycle, oversampling, latency reporting
//    * latency-aligned dry line for the Mix blend and for the
//      latency-exact bypass crossfades
//
//  The audio thread performs no allocation, locking or logging.  All
//  buffers are sized in prepareToPlay().  There is deliberately no
//  idle-silence gate: a reverb tail must keep ringing after the input
//  ends, up to the full 20 s Decay.
// ============================================================================

#include <JuceHeader.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

#include "Dsp/ReverbEngine.h"
#include "Dsp/Smoother.h"
#include "Parameters.h"

class SupermassiveAudioProcessorEditor;

class SupermassiveAudioProcessor final : public juce::AudioProcessor,
                                         private juce::AudioProcessorValueTreeState::Listener,
                                         private juce::AsyncUpdater
{
public:
    SupermassiveAudioProcessor();
    ~SupermassiveAudioProcessor() override;

    // ---- AudioProcessor identity / MIDI / programs ------------------------
    // Pure-virtual interface needing no behaviour beyond making the class
    // instantiable: no MIDI in/out and a single host program at index 0
    // (our presets are internal, see applyPreset(), not host programs).
    const juce::String getName() const override { return JucePlugin_Name; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const juce::String getProgramName (int) override { return {}; }
    void changeProgramName (int, const juce::String&) override {}

    // ---- AudioProcessor lifecycle ----------------------------------------
    void prepareToPlay (double sampleRate, int maximumBlockSize) override;
    void releaseResources() override;
    void processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midiMessages) override;
    void processBlockBypassed (juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midiMessages) override;
    bool isBusesLayoutSupported (const BusesLayout& layouts) const override;
    double getTailLengthSeconds() const override { return kTailLengthSeconds; }

    // JUCE 8 bypass contract: returning a parameter means processBlock is
    // responsible for honouring it; processBlockBypassed is kept as a
    // defensive path for hosts/wrappers that call it anyway.
    juce::AudioProcessorParameter* getBypassParameter() const override;

    // ---- State ------------------------------------------------------------
    void getStateInformation (juce::MemoryBlock& destData) override;
    void setStateInformation (const void* data, int sizeInBytes) override;

    // ---- Editor -----------------------------------------------------------
    bool hasEditor() const override { return true; }
    juce::AudioProcessorEditor* createEditor() override;

    // ---- Plugin-specific API used by the editor ---------------------------
    [[nodiscard]] juce::AudioProcessorValueTreeState& getValueTreeState() noexcept { return apvts; }

    void setOversamplingFactor (int factor); // one of {1, 2, 4, 8}; message thread
    [[nodiscard]] int getOversamplingFactor() const noexcept { return oversamplingFactor_.load(); }
    [[nodiscard]] double getHostSampleRate() const noexcept { return hostSampleRate_.load(); }
    [[nodiscard]] double getInternalSampleRate() const noexcept
    {
        return hostSampleRate_.load() * static_cast<double> (oversamplingFactor_.load());
    }

    void applyPreset (int presetIndex); // message thread
    [[nodiscard]] int getCurrentPresetIndex() const noexcept { return presetIndex_.load(); }
    [[nodiscard]] bool isPresetModified() const noexcept { return presetModified_.load(); }

    // ---- User presets (message thread only) ------------------------------
    // Stored as XML documents in <userAppData>/Bluecheese/Supermassive/Presets.
    // The file format mirrors the session state tree (PARAMETERS + GLOBAL)
    // under a dedicated root element, so loading a user preset exercises
    // exactly the same restore path as a DAW session recall.
    // Pure path query (creates nothing); ensureUserPresetsDirectory()
    // additionally creates the directory and returns the same path.
    [[nodiscard]] juce::File getUserPresetsDirectory() const;
    [[nodiscard]] juce::File ensureUserPresetsDirectory() const;
    [[nodiscard]] std::vector<juce::File> getUserPresetFiles() const;
    bool saveCurrentStateAsUserPreset (const juce::File& file);
    bool loadUserPreset (const juce::File& file);
    bool deleteUserPreset (const juce::File& file);
    [[nodiscard]] juce::File getCurrentUserPresetFile() const { return currentUserPresetFile_; }
    [[nodiscard]] bool isUserPresetActive() const noexcept { return currentUserPresetFile_ != juce::File{}; }
    // Message-thread only (name is mutated by applyPreset / state restore).
    [[nodiscard]] const juce::String& getCurrentPresetName() const noexcept { return presetName_; }

    // Audio thread safe (plain atomic load).
    [[nodiscard]] bool getIsBypassed() const noexcept
    {
        return bypassParam_ != nullptr && bypassParam_->load (std::memory_order_relaxed) > 0.5f;
    }

private:
    // Integer ring buffer used for the latency-aligned dry/bypass path.
    struct DelayedLine final
    {
        void prepare (int capacityPow2);
        void clear() noexcept;
        void push (float sample) noexcept;
        [[nodiscard]] float readDelayed (int latencySamples) const noexcept;

        std::vector<float> buffer_;
        int mask_ = 0;
        std::int64_t writePos_ = 0;
    };

    // APVTS listener: any user tweak marks the preset as modified.
    void parameterChanged (const juce::String& parameterID, float newValue) override;

    // Applies a pending oversampling factor on the message thread
    // (setStateInformation is not guaranteed to run there).
    void handleAsyncUpdate() override;

    [[nodiscard]] bluecheese::dsp::EngineTargets readTargets() const noexcept;
    [[nodiscard]] float readClamped (const std::atomic<float>* parameter, float fallback,
                                     float minimum, float maximum) const noexcept;

    void computeDryDelayed (const juce::AudioBuffer<float>& input, int numChannels, int numSamples) noexcept;
    [[nodiscard]] std::array<float*, 2> processWetEngine (juce::AudioBuffer<float>& buffer, int numChannels,
                                                          int numSamples,
                                                          const bluecheese::dsp::EngineTargets& targets) noexcept;
    void applyMix (juce::AudioBuffer<float>& buffer, int numChannels, int numSamples,
                   const std::array<float*, 2>& wetPointers) noexcept;
    void advanceTransition (juce::AudioBuffer<float>& buffer, int numChannels, int numSamples) noexcept;
    void applyPostPrepareFade (juce::AudioBuffer<float>& buffer, int numChannels, int numSamples) noexcept;
    void snapHostSmoothers() noexcept;

    // Builds the <PARAMETERS> + <GLOBAL> state tree.  includeSessionSettings
    // selects the session flavour (root BluecheeseSupermassiveState, GLOBAL
    // also carries oversampling/presetModified/userPreset) versus the
    // user-preset flavour (root BluecheeseSupermassivePreset, GLOBAL carries
    // only the name: the oversampling factor is a machine/host preference
    // and must never travel inside a preset file).
    [[nodiscard]] juce::ValueTree createStateTree (bool includeSessionSettings) const;

    // Mutable because getStateInformation() is const by the JUCE host
    // contract, yet correct snapshotting must go through copyState(), which
    // is non-const in JUCE 8 (it locks and flushes pending parameter values
    // into the tree).  Logical constness is preserved: the flush only
    // mirrors the parameters' current values into the tree copy.
    mutable juce::AudioProcessorValueTreeState apvts;

    // Cached raw parameter pointers (JUCE 8: std::atomic<float>*).
    std::atomic<float>* decayParam_ = nullptr;
    std::atomic<float>* mixParam_ = nullptr;
    std::atomic<float>* bypassParam_ = nullptr;

    bluecheese::dsp::ReverbEngine engine_;
    std::unique_ptr<juce::dsp::Oversampling<float>> oversampler_;

    juce::AudioBuffer<float> wetBuffer_;     // oversampling staging (always stereo)
    juce::AudioBuffer<float> dryDelayed_;    // host-rate dry, delayed by the plugin latency

    std::array<DelayedLine, 2> dryLines_;

    // Host-rate smoother for the Mix blend (the Decay glide lives in the
    // engine, at the internal rate).
    bluecheese::dsp::OnePoleSmoother mixSmoother_;

    std::atomic<int> oversamplingFactor_ { bluecheese::dsp::kDefaultOversamplingFactor };
    std::atomic<int> pendingOversamplingFactor_ { -1 };
    std::atomic<double> hostSampleRate_ { bluecheese::dsp::kFallbackSampleRateHz };
    std::atomic<int> maximumBlockSize_ { 1024 };
    std::atomic<bool> snapRequested_ { true };
    std::atomic<int> presetIndex_ { 0 };
    std::atomic<bool> presetModified_ { false };

    juce::String presetName_ { bluecheese::param::kPresets.front().name };
    juce::File currentUserPresetFile_; // message thread only; empty for factory presets
    bool loadingPreset_ = false; // message thread only

    int latencySamples_ = 0; // oversampler latency (the engine itself adds none)
    double preparedInternalSampleRate_ = 0.0;
    bool prepared_ = false; // true between prepareToPlay and releaseResources (host-synchronised)

    // Bypass crossfade state (audio thread only): committedBypass_ is the
    // settled state; while transitionActive_ the output crossfades between
    // the active graph and the latency-aligned dry line over ~5 ms.
    bool bypassCommitted_ = false;
    bool transitionActive_ = false;
    bool transitionToBypass_ = false;
    int transitionPosition_ = 0;
    int transitionDurationSamples_ = 1;
    int postPrepareFadePosition_ = 0;       // anti-click fade after rate/OS changes
    int postPrepareFadeDurationSamples_ = 0;

    static constexpr double kTailLengthSeconds = bluecheese::dsp::kDecayMaxSeconds;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (SupermassiveAudioProcessor)
};

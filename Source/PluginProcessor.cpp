#include "PluginProcessor.h"

#include "Parameters.h"
#include "PluginEditor.h"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace
{
// ---- State-tree vocabulary -------------------------------------------------
// Every type/property name that is written by one function and read back by
// another is defined exactly once, here.
const juce::Identifier kSessionRootId { "BluecheeseSupermassiveState" };
const juce::Identifier kUserPresetRootId { "BluecheeseSupermassivePreset" };
const juce::Identifier kParametersId { "PARAMETERS" };
const juce::Identifier kGlobalId { "GLOBAL" };
const juce::Identifier kVersionPropertyId { "version" };
const juce::Identifier kOversamplingPropertyId { "oversampling" };
const juce::Identifier kPresetNamePropertyId { "presetName" };
const juce::Identifier kPresetModifiedPropertyId { "presetModified" };
const juce::Identifier kUserPresetPropertyId { "userPreset" };
constexpr int kStateFormatVersion = 1;

// ---- Timing / sizing constants ----------------------------------------------
constexpr double kBypassCrossfadeSeconds = 0.005;
constexpr double kPostPrepareFadeSeconds = 0.005;
constexpr double kDryHeadroomSeconds = 0.008;
constexpr int kDelayLineSlackSamples = 4096;

// Raised-cosine ramp: 0 at t = 0, 1 at t = 1 (bypass crossfade, fades).
[[nodiscard]] float raisedCosine (double t) noexcept
{
    return static_cast<float> (0.5 - 0.5 * std::cos (std::numbers::pi * t));
}

// RAII guard for the "a preset load is in flight" flag: set on construction,
// cleared on destruction, so the pairing cannot be missed on any path.
class ScopedFlag final
{
public:
    explicit ScopedFlag (bool& flagToSet) noexcept : flag_ (flagToSet) { flag_ = true; }
    ~ScopedFlag() { flag_ = false; }

    ScopedFlag (const ScopedFlag&) = delete;
    ScopedFlag& operator= (const ScopedFlag&) = delete;

private:
    bool& flag_;
};

// Parses a state document and validates its root type and format version.
// Returns an invalid tree for anything that is not exactly the expected
// document kind (session state vs. user preset).
[[nodiscard]] juce::ValueTree parseStateTree (const juce::XmlElement& xml, const juce::Identifier& expectedRootType)
{
    juce::ValueTree tree = juce::ValueTree::fromXml (xml);
    if (! tree.isValid() || ! tree.hasType (expectedRootType))
        return {};

    if (static_cast<int> (tree.getProperty (kVersionPropertyId, 0)) != kStateFormatVersion)
        return {};

    return tree;
}

bool isValidOversamplingFactor (int factor) noexcept
{
    return factor == 1 || factor == 2 || factor == 4 || factor == 8;
}

int exponentForFactor (int factor) noexcept
{
    int exponent = 0;
    for (int f = factor; f > 1; f >>= 1)
        ++exponent;
    return exponent;
}

[[nodiscard]] int nextPow2 (int atLeast) noexcept
{
    int capacity = 1;
    while (capacity < atLeast)
        capacity <<= 1;

    return capacity;
}
} // namespace

// ============================================================================
//  DelayedLine
// ============================================================================

void SupermassiveAudioProcessor::DelayedLine::prepare (int capacityPow2)
{
    buffer_.assign (static_cast<std::size_t> (capacityPow2), 0.0f);
    mask_ = capacityPow2 - 1;
    writePos_ = 0;
}

void SupermassiveAudioProcessor::DelayedLine::clear() noexcept
{
    std::fill (buffer_.begin(), buffer_.end(), 0.0f);
    writePos_ = 0;
}

void SupermassiveAudioProcessor::DelayedLine::push (float sample) noexcept
{
    if (buffer_.empty())
        return; // never touch memory before prepareToPlay

    buffer_[static_cast<std::size_t> (writePos_ & mask_)] = sample;
    ++writePos_;
}

float SupermassiveAudioProcessor::DelayedLine::readDelayed (int latencySamples) const noexcept
{
    if (buffer_.empty())
        return 0.0f;

    const std::int64_t index = writePos_ - 1 - latencySamples;
    return buffer_[static_cast<std::size_t> (index & mask_)];
}

// ============================================================================
//  Construction
// ============================================================================

SupermassiveAudioProcessor::SupermassiveAudioProcessor()
    : juce::AudioProcessor (juce::AudioProcessor::BusesProperties()
                                .withInput ("Input", juce::AudioChannelSet::stereo())
                                .withOutput ("Output", juce::AudioChannelSet::stereo())),
      apvts (*this, nullptr, kParametersId, bluecheese::param::createParameterLayout())
{
    using namespace bluecheese::param;

    decayParam_ = apvts.getRawParameterValue (kDecay);
    mixParam_ = apvts.getRawParameterValue (kMix);
    bypassParam_ = apvts.getRawParameterValue (kBypass);

    // Every parameter except bypass (which the host owns) marks the preset
    // as modified when touched.  IDs are listed explicitly: in JUCE 8,
    // addParameterListener("") registers nothing.
    for (const char* id : { kDecay, kMix })
        apvts.addParameterListener (id, this);
}

SupermassiveAudioProcessor::~SupermassiveAudioProcessor() = default;

juce::AudioProcessorParameter* SupermassiveAudioProcessor::getBypassParameter() const
{
    return apvts.getParameter (bluecheese::param::kBypass);
}

// ============================================================================
//  Lifecycle
// ============================================================================

void SupermassiveAudioProcessor::prepareToPlay (double sampleRate, int maximumBlockSize)
{
    if (sampleRate <= 0.0 || maximumBlockSize <= 0)
        return; // a zero rate/block size can only be a host error; ignore it

    hostSampleRate_.store (sampleRate);
    maximumBlockSize_.store (maximumBlockSize);

    const int factor = oversamplingFactor_.load();
    const double internalRate = sampleRate * static_cast<double> (factor);
    const int channels = juce::jmax (1, getTotalNumInputChannels());
    const bool internalRateChanged = preparedInternalSampleRate_ != internalRate;

    int oversamplingLatencySamples = 0;
    oversampler_.reset();

    if (factor > 1)
    {
        // The wet staging buffer is always stereo (a mono input is mirrored
        // into both reverb ears), so the oversampler is built for 2 channels
        // regardless of the host bus layout.
        oversampler_ = std::make_unique<juce::dsp::Oversampling<float>> (
            static_cast<std::size_t> (2),
            static_cast<std::size_t> (exponentForFactor (factor)),
            juce::dsp::Oversampling<float>::filterHalfBandFIREquiripple,
            true,  // maximum quality FIRs
            true); // integer latency: the dry line stays sample-exact

        oversampler_->reset();
        oversampler_->initProcessing (static_cast<std::size_t> (maximumBlockSize));
        oversamplingLatencySamples = static_cast<int> (std::lround (static_cast<double> (oversampler_->getLatencyInSamples())));
    }

    wetBuffer_.setSize (2, maximumBlockSize, false, false);
    dryDelayed_.setSize (channels, maximumBlockSize, false, false);

    engine_.prepare (internalRate);

    latencySamples_ = oversamplingLatencySamples; // the engine itself adds no latency

    const int dryCapacity = nextPow2 (latencySamples_
                                      + static_cast<int> (kDryHeadroomSeconds * sampleRate)
                                      + kDelayLineSlackSamples);
    for (auto& line : dryLines_)
        line.prepare (dryCapacity);

    mixSmoother_.prepare (0.010, sampleRate);

    setLatencySamples (latencySamples_);

    if (internalRateChanged && preparedInternalSampleRate_ > 0.0)
    {
        engine_.clearVoices();

        // 5 ms raised-cosine fade-in of the whole output: with every delay
        // line cleared, the first post-resume samples would otherwise step
        // from full level to near-zero.
        postPrepareFadeDurationSamples_ = std::max (1, static_cast<int> (kPostPrepareFadeSeconds * sampleRate));
        postPrepareFadePosition_ = 0;
    }

    preparedInternalSampleRate_ = internalRate;

    if (snapRequested_.exchange (false))
    {
        engine_.snapDecay (readTargets().decaySeconds);
        snapHostSmoothers();
    }

    prepared_ = true;
}

void SupermassiveAudioProcessor::releaseResources()
{
    prepared_ = false;
    oversampler_.reset();
    wetBuffer_.setSize (0, 0, false, false);
    dryDelayed_.setSize (0, 0, false, false);
}

bool SupermassiveAudioProcessor::isBusesLayoutSupported (const BusesLayout& layouts) const
{
    const auto mainInput = layouts.getMainInputChannelSet();
    const auto mainOutput = layouts.getMainOutputChannelSet();

    return layouts.inputBuses.size() == 1
        && layouts.outputBuses.size() == 1
        && mainInput == mainOutput
        && (mainInput == juce::AudioChannelSet::mono() || mainInput == juce::AudioChannelSet::stereo());
}

void SupermassiveAudioProcessor::setOversamplingFactor (int factor)
{
    if (! isValidOversamplingFactor (factor) || factor == oversamplingFactor_.load())
        return;

    suspendProcessing (true);
    oversamplingFactor_.store (factor);
    prepareToPlay (hostSampleRate_.load(), maximumBlockSize_.load());
    suspendProcessing (false);
}

// ============================================================================
//  Parameter access (audio-thread safe: atomic loads + clamps only)
// ============================================================================

float SupermassiveAudioProcessor::readClamped (const std::atomic<float>* parameter, float fallback,
                                               float minimum, float maximum) const noexcept
{
    if (parameter == nullptr)
        return fallback;

    const float value = parameter->load (std::memory_order_relaxed);
    return std::isfinite (value) ? std::clamp (value, minimum, maximum) : fallback;
}

bluecheese::dsp::EngineTargets SupermassiveAudioProcessor::readTargets() const noexcept
{
    using namespace bluecheese::dsp;

    EngineTargets targets;
    targets.decaySeconds = readClamped (decayParam_, kDefaultDecaySeconds, kDecayMinSeconds, kDecayMaxSeconds);
    return targets;
}

void SupermassiveAudioProcessor::snapHostSmoothers() noexcept
{
    using namespace bluecheese::dsp;

    mixSmoother_.snap (readClamped (mixParam_, kDefaultMixPct, kMixMinPct, kMixMaxPct) / 100.0f);
}

void SupermassiveAudioProcessor::parameterChanged (const juce::String& /*parameterID*/, float /*newValue*/)
{
    // Bypass is deliberately not registered as a listener (the host owns
    // it), so every notification reaching here is a user tweak.
    if (loadingPreset_)
        return;

    presetModified_.store (true);
}

// ============================================================================
//  Presets
// ============================================================================

void SupermassiveAudioProcessor::applyPreset (int presetIndex)
{
    if (presetIndex < 0 || presetIndex >= static_cast<int> (bluecheese::param::kPresets.size()))
        return;

    const auto& preset = bluecheese::param::kPresets[static_cast<std::size_t> (presetIndex)];

    {
        // The guard suppresses the "modified" marking while the preset's own
        // parameter writes propagate through the APVTS listeners.
        const ScopedFlag presetLoadGuard { loadingPreset_ };

        const auto setFloat = [this] (const char* id, float value)
        {
            if (auto* parameter = apvts.getParameter (id))
                parameter->setValueNotifyingHost (parameter->convertTo0to1 (value));
        };

        using namespace bluecheese::param;
        setFloat (kDecay, preset.decaySeconds);
        setFloat (kMix, preset.mixPct);
    }

    presetName_ = preset.name;
    currentUserPresetFile_ = juce::File{};
    presetIndex_.store (presetIndex);
    presetModified_.store (false);
    // Smoothers intentionally glide to the preset values instead of
    // snapping — the Decay glide is 50 ms in the log domain, Mix 10 ms.
}

// ============================================================================
//  State (two-tree layout: <PARAMETERS> + <GLOBAL>, root version="1")
// ============================================================================

void SupermassiveAudioProcessor::getStateInformation (juce::MemoryBlock& destData)
{
    if (auto xml = createStateTree (true).createXml())
        juce::AudioProcessor::copyXmlToBinary (*xml, destData);
}

juce::ValueTree SupermassiveAudioProcessor::createStateTree (bool includeSessionSettings) const
{
    juce::ValueTree root (includeSessionSettings ? kSessionRootId : kUserPresetRootId);
    root.setProperty (kVersionPropertyId, kStateFormatVersion, nullptr);
    root.addChild (apvts.copyState(), -1, nullptr);

    juce::ValueTree global (kGlobalId);
    if (includeSessionSettings)
        global.setProperty (kOversamplingPropertyId, oversamplingFactor_.load(), nullptr);
    global.setProperty (kPresetNamePropertyId, presetName_, nullptr);
    if (includeSessionSettings)
    {
        global.setProperty (kPresetModifiedPropertyId, presetModified_.load(), nullptr);
        if (currentUserPresetFile_ != juce::File{})
            global.setProperty (kUserPresetPropertyId, currentUserPresetFile_.getFileName(), nullptr);
    }
    root.addChild (global, -1, nullptr);
    return root;
}

void SupermassiveAudioProcessor::setStateInformation (const void* data, int sizeInBytes)
{
    const auto xml = juce::XmlDocument::parse (juce::String (static_cast<const char*> (data), sizeInBytes));
    if (xml == nullptr)
        return;

    const auto tree = parseStateTree (*xml, kSessionRootId);
    if (! tree.isValid())
        return;

    {
        const ScopedFlag loadingGuard { loadingPreset_ };

        if (const auto parameters = tree.getChildWithName (kParametersId); parameters.isValid())
            apvts.replaceState (parameters);
    }

    int factor = bluecheese::dsp::kDefaultOversamplingFactor;
    bool hasStoredFactor = false;
    if (const auto global = tree.getChildWithName (kGlobalId); global.isValid())
    {
        factor = static_cast<int> (global.getProperty (kOversamplingPropertyId, factor));
        hasStoredFactor = global.hasProperty (kOversamplingPropertyId);
        presetName_ = global.getProperty (kPresetNamePropertyId,
                                          juce::String (bluecheese::param::kPresets.front().name)).toString();
        presetModified_.store (static_cast<bool> (global.getProperty (kPresetModifiedPropertyId, false)));

        // Re-link to the user-preset file this session was saved with, when
        // it still exists; the sound itself comes from PARAMETERS above.
        juce::File linkedUserPreset;
        const auto userPresetName = global.getProperty (kUserPresetPropertyId).toString();
        if (userPresetName.isNotEmpty())
        {
            const auto candidate = getUserPresetsDirectory().getChildFile (userPresetName);
            if (candidate.existsAsFile())
                linkedUserPreset = candidate;
        }
        currentUserPresetFile_ = linkedUserPreset;
    }

    snapRequested_.store (true);

    // Only a state that actually stored a factor may change it: a partial
    // or foreign state without GLOBAL must not reset the user's choice.
    if (hasStoredFactor && isValidOversamplingFactor (factor))
    {
        pendingOversamplingFactor_.store (factor);
        triggerAsyncUpdate(); // applied on the message thread in handleAsyncUpdate()
    }
}

void SupermassiveAudioProcessor::handleAsyncUpdate()
{
    const int factor = pendingOversamplingFactor_.exchange (-1);
    if (! isValidOversamplingFactor (factor))
        return;

    if (getSampleRate() > 0.0)
        setOversamplingFactor (factor);
    else
        oversamplingFactor_.store (factor); // picked up by the next prepareToPlay
}

// ============================================================================
//  User presets (message thread only; file IO lives here, never in audio)
// ============================================================================

juce::File SupermassiveAudioProcessor::getUserPresetsDirectory() const
{
    return juce::File::getSpecialLocation (juce::File::userApplicationDataDirectory)
        .getChildFile ("Bluecheese").getChildFile ("Supermassive").getChildFile ("Presets");
}

juce::File SupermassiveAudioProcessor::ensureUserPresetsDirectory() const
{
    const auto directory = getUserPresetsDirectory();
    directory.createDirectory(); // creates parents as needed; harmless if it exists
    return directory;
}

std::vector<juce::File> SupermassiveAudioProcessor::getUserPresetFiles() const
{
    std::vector<juce::File> result;
    for (auto& file : getUserPresetsDirectory().findChildFiles (juce::File::findFiles, false, "*.xml"))
        result.push_back (file);

    std::sort (result.begin(), result.end(),
               [] (const juce::File& a, const juce::File& b)
               {
                   return a.getFileName().compareIgnoreCase (b.getFileName()) < 0;
               });

    return result;
}

bool SupermassiveAudioProcessor::saveCurrentStateAsUserPreset (const juce::File& file)
{
    if (file == juce::File{})
        return false;

    const auto target = file.withFileExtension ("xml");
    if (! target.getParentDirectory().createDirectory().wasOk())
        return false;

    // Preset flavour of the state tree: PARAMETERS + presetName only.  The
    // oversampling factor is a machine/host preference and is deliberately
    // not written into preset files.
    const auto xml = createStateTree (false).createXml();
    if (xml == nullptr || ! target.replaceWithText (xml->toString()))
        return false;

    presetName_ = target.getFileNameWithoutExtension();
    currentUserPresetFile_ = target;
    presetIndex_.store (-1);
    presetModified_.store (false);
    return true;
}

bool SupermassiveAudioProcessor::loadUserPreset (const juce::File& file)
{
    if (file == juce::File{} || ! file.existsAsFile())
        return false;

    const auto xml = juce::XmlDocument::parse (file);
    if (xml == nullptr)
        return false;

    const auto tree = parseStateTree (*xml, kUserPresetRootId);
    if (! tree.isValid())
        return false;

    const auto parameters = tree.getChildWithName (kParametersId);
    if (! parameters.isValid())
        return false;

    {
        const ScopedFlag loadingGuard { loadingPreset_ };
        apvts.replaceState (parameters);
    }

    presetName_ = file.getFileNameWithoutExtension();
    currentUserPresetFile_ = file;
    presetIndex_.store (-1);
    presetModified_.store (false);
    return true;
}

bool SupermassiveAudioProcessor::deleteUserPreset (const juce::File& file)
{
    if (file == juce::File{} || ! file.existsAsFile() || ! file.deleteFile())
        return false;

    if (file == currentUserPresetFile_)
    {
        // The sound is still loaded; only its file is gone.
        currentUserPresetFile_ = juce::File{};
        presetModified_.store (true);
    }

    return true;
}

// ============================================================================
//  Editor factory
// ============================================================================

juce::AudioProcessorEditor* SupermassiveAudioProcessor::createEditor()
{
    return new SupermassiveAudioProcessorEditor (*this);
}

// ============================================================================
//  Audio processing graph pieces
// ============================================================================

void SupermassiveAudioProcessor::computeDryDelayed (const juce::AudioBuffer<float>& input, int numChannels,
                                                    int numSamples) noexcept
{
    const int channelsToProcess = std::min ({ numChannels, 2, dryDelayed_.getNumChannels() });

    for (int channel = 0; channel < channelsToProcess; ++channel)
    {
        const float* in = input.getReadPointer (channel);
        float* out = dryDelayed_.getWritePointer (channel);
        auto& line = dryLines_[static_cast<std::size_t> (channel)];

        for (int i = 0; i < numSamples; ++i)
        {
            line.push (bluecheese::dsp::sanitizeSample (in[i]));
            out[i] = line.readDelayed (latencySamples_);
        }
    }
}

std::array<float*, 2> SupermassiveAudioProcessor::processWetEngine (juce::AudioBuffer<float>& buffer, int numChannels,
                                                                   int numSamples,
                                                                   const bluecheese::dsp::EngineTargets& targets) noexcept
{
    float* wet0 = wetBuffer_.getWritePointer (0);
    float* wet1 = wetBuffer_.getWritePointer (1);

    const float* in0 = buffer.getReadPointer (0);
    const float* in1 = numChannels > 1 ? buffer.getReadPointer (1) : in0; // mono mirrors into both ears

    std::copy (in0, in0 + numSamples, wet0);
    std::copy (in1, in1 + numSamples, wet1);

    if (oversampler_ != nullptr)
    {
        auto block = juce::dsp::AudioBlock<float> (wetBuffer_.getArrayOfWritePointers(),
                                                   static_cast<std::size_t> (2),
                                                   static_cast<std::size_t> (numSamples));
        auto upBlock = oversampler_->processSamplesUp (block);

        float* up0 = upBlock.getChannelPointer (0);
        float* up1 = upBlock.getChannelPointer (1);
        const std::size_t upCount = upBlock.getNumSamples();

        for (std::size_t i = 0; i < upCount; ++i)
            engine_.processSample (up0[i], up1[i], targets.decaySeconds);

        oversampler_->processSamplesDown (upBlock);

        // After downsampling, the wet signal lives in the first numSamples
        // entries of each channel of upBlock (JUCE Oversampling contract).
        std::copy (up0, up0 + numSamples, wet0);
        std::copy (up1, up1 + numSamples, wet1);
    }
    else
    {
        for (int i = 0; i < numSamples; ++i)
            engine_.processSample (wet0[i], wet1[i], targets.decaySeconds);
    }

    return { wet0, wet1 };
}

void SupermassiveAudioProcessor::applyMix (juce::AudioBuffer<float>& buffer, int numChannels, int numSamples,
                                           const std::array<float*, 2>& wetPointers) noexcept
{
    using namespace bluecheese::dsp;

    const float mixTarget = readClamped (mixParam_, kDefaultMixPct, kMixMinPct, kMixMaxPct) / 100.0f;

    float* out0 = buffer.getWritePointer (0);
    float* out1 = numChannels > 1 ? buffer.getWritePointer (1) : nullptr;
    const float* dry0 = dryDelayed_.getNumChannels() > 0 ? dryDelayed_.getReadPointer (0) : nullptr;
    const float* dry1 = dryDelayed_.getNumChannels() > 1 ? dryDelayed_.getReadPointer (1) : nullptr;

    for (int i = 0; i < numSamples; ++i)
    {
        const float mix = mixSmoother_.next (mixTarget);
        const float dryGain = 1.0f - mix;

        if (out0 != nullptr && wetPointers[0] != nullptr && dry0 != nullptr)
            out0[i] = softSafetyMaster (sanitizeSample (dry0[i] * dryGain + wetPointers[0][i] * mix));

        if (out1 != nullptr && wetPointers[1] != nullptr && dry1 != nullptr)
            out1[i] = softSafetyMaster (sanitizeSample (dry1[i] * dryGain + wetPointers[1][i] * mix));
    }
}

void SupermassiveAudioProcessor::advanceTransition (juce::AudioBuffer<float>& buffer, int numChannels,
                                                    int numSamples) noexcept
{
    if (! transitionActive_)
        return;

    float* out0 = buffer.getWritePointer (0);
    float* out1 = numChannels > 1 ? buffer.getWritePointer (1) : nullptr;
    const float* dry0 = dryDelayed_.getNumChannels() > 0 ? dryDelayed_.getReadPointer (0) : nullptr;
    const float* dry1 = dryDelayed_.getNumChannels() > 1 ? dryDelayed_.getReadPointer (1) : nullptr;

    for (int i = 0; i < numSamples; ++i)
    {
        const double t = std::clamp (static_cast<double> (transitionPosition_ + i)
                                         / static_cast<double> (transitionDurationSamples_),
                                     0.0, 1.0);
        const float alpha = raisedCosine (t);
        const float bypassWeight = transitionToBypass_ ? alpha : 1.0f - alpha;
        const float activeWeight = 1.0f - bypassWeight;

        if (out0 != nullptr && dry0 != nullptr)
            out0[i] = out0[i] * activeWeight + dry0[i] * bypassWeight;
        if (out1 != nullptr && dry1 != nullptr)
            out1[i] = out1[i] * activeWeight + dry1[i] * bypassWeight;
    }

    transitionPosition_ += numSamples;
    if (transitionPosition_ >= transitionDurationSamples_)
    {
        transitionActive_ = false;
        bypassCommitted_ = transitionToBypass_;
    }
}

void SupermassiveAudioProcessor::applyPostPrepareFade (juce::AudioBuffer<float>& buffer, int numChannels,
                                                       int numSamples) noexcept
{
    for (int i = 0; i < numSamples && postPrepareFadePosition_ < postPrepareFadeDurationSamples_; ++i)
    {
        const double t = std::clamp (static_cast<double> (postPrepareFadePosition_)
                                         / static_cast<double> (std::max (1, postPrepareFadeDurationSamples_)),
                                     0.0, 1.0);
        const float gain = raisedCosine (t);
        ++postPrepareFadePosition_;

        for (int channel = 0; channel < numChannels; ++channel)
            buffer.getWritePointer (channel)[i] *= gain;
    }
}

// ============================================================================
//  processBlock
// ============================================================================

void SupermassiveAudioProcessor::processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midiMessages)
{
    juce::ScopedNoDenormals noDenormals;
    juce::ignoreUnused (midiMessages);

    const int numChannels = buffer.getNumChannels();
    const int numSamples = buffer.getNumSamples();
    if (numChannels == 0 || numSamples == 0)
        return;

    // Defensive: never dereference prepare-sized buffers outside the
    // prepareToPlay/releaseResources window (strict hosts may probe this).
    if (! prepared_)
        return;

    const auto targets = readTargets();
    const bool wantBypass = bypassParam_ != nullptr && bypassParam_->load (std::memory_order_relaxed) > 0.5f;
    const double hostRate = hostSampleRate_.load();

    // Bypass crossfade detection (5 ms raised-cosine between the active
    // graph and the latency-aligned dry line).
    if (! transitionActive_ && wantBypass != bypassCommitted_)
    {
        transitionActive_ = true;
        transitionToBypass_ = wantBypass;
        transitionPosition_ = 0;
        transitionDurationSamples_ = std::max (1, static_cast<int> (kBypassCrossfadeSeconds * hostRate));
    }

    // The dry line is fed every block (even in bypass) so that re-entry
    // never plays stale audio and the Mix blend is always aligned.
    computeDryDelayed (buffer, numChannels, numSamples);

    const bool useBypassOnly = bypassCommitted_ && ! transitionActive_;
    if (useBypassOnly)
    {
        for (int channel = 0; channel < numChannels; ++channel)
        {
            if (channel < dryDelayed_.getNumChannels())
                buffer.copyFrom (channel, 0, dryDelayed_, channel, 0, numSamples);
        }

        applyPostPrepareFade (buffer, numChannels, numSamples);
        return;
    }

    if (snapRequested_.exchange (false))
    {
        engine_.snapDecay (targets.decaySeconds);
        snapHostSmoothers();
    }

    const auto wetPointers = processWetEngine (buffer, numChannels, numSamples, targets);
    applyMix (buffer, numChannels, numSamples, wetPointers);

    if (transitionActive_)
        advanceTransition (buffer, numChannels, numSamples);

    applyPostPrepareFade (buffer, numChannels, numSamples);
}

void SupermassiveAudioProcessor::processBlockBypassed (juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midiMessages)
{
    // Defensive path: with getBypassParameter() implemented, JUCE hosts are
    // not expected to call this, but if one does, the behaviour is identical
    // to the in-processBlock bypass (latency-aligned dry copy).
    juce::ScopedNoDenormals noDenormals;
    juce::ignoreUnused (midiMessages);

    const int numChannels = buffer.getNumChannels();
    const int numSamples = buffer.getNumSamples();
    if (numChannels == 0 || numSamples == 0)
        return;

    if (! prepared_)
        return; // see processBlock()

    computeDryDelayed (buffer, numChannels, numSamples);

    for (int channel = 0; channel < numChannels; ++channel)
    {
        if (channel < dryDelayed_.getNumChannels())
            buffer.copyFrom (channel, 0, dryDelayed_, channel, 0, numSamples);
    }

    applyPostPrepareFade (buffer, numChannels, numSamples);
    bypassCommitted_ = true;
    transitionActive_ = false;
}

// ============================================================================
//  JUCE plugin-client entry point. The VST3/AU/AAX client code calls
//  this factory to create the processor instance; ownership of the
//  returned pointer transfers to the host wrapper (JUCE deletes it).
// ============================================================================
juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new SupermassiveAudioProcessor();
}

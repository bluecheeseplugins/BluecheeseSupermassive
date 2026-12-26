#pragma once

// ============================================================================
//  PluginEditor.h
//  WebView editor (same approach as Bluecheese UberMod): the interface is
//  an HTML/CSS/JS page (Assets/index.html, embedded via BinaryData) drawn
//  by juce::WebBrowserComponent — WebView2 on Windows, the platform
//  WebKit/WKWebView elsewhere.  Frontend and backend exchange custom
//  events directly through window.__JUCE__.backend:
//
//    JS -> native  "bluecheeseCommand"  (ready, setParam, loadPreset,
//                                        savePreset, deletePreset,
//                                        openFolder, setOversampling,
//                                        setBypass)
//    native -> JS  "bluecheeseState"    (full, param, presetList, preset,
//                                        oversampling)
//
//  The initial snapshot travels as initialisationData ("state") plus a
//  fresh snapshot in reply to the frontend's "ready" command.  Parameter
//  changes are mirrored from APVTS::Listener so host automation moves the
//  web knobs too.  If the platform WebView runtime is unavailable the
//  editor shows an explanatory message instead of a blank window (no
//  native fallback UI, by design).
// ============================================================================

#include <JuceHeader.h>

#include <array>
#include <memory>
#include <optional>
#include <vector>

#include "PluginProcessor.h"

class SupermassiveAudioProcessorEditor final : public juce::AudioProcessorEditor,
                                               private juce::AudioProcessorValueTreeState::Listener,
                                               private juce::Timer
{
public:
    explicit SupermassiveAudioProcessorEditor (SupermassiveAudioProcessor& processorToEdit);
    ~SupermassiveAudioProcessorEditor() override;

    void paint (juce::Graphics& g) override;
    void resized() override;

private:
    // ---- frontend <-> backend protocol -----------------------------------
    void emitToJS (const juce::var& payload);
    void handleCommand (const juce::var& payload);
    void parameterChanged (const juce::String& parameterID, float newValue) override;

    // ---- state construction ------------------------------------------------
    [[nodiscard]] juce::var buildFullState();
    [[nodiscard]] juce::var buildPresetListVar() const;
    [[nodiscard]] juce::var buildPresetStateVar() const;
    [[nodiscard]] int presetComboId() const;
    [[nodiscard]] juce::String sampleRateText() const;
    void refreshUserPresetFiles();

    void sendFullState();
    void sendPresetList();
    void sendPresetState (bool force);
    void sendOversamplingState (bool force);

    // ---- BinaryData resource provider ---------------------------------------
    [[nodiscard]] std::optional<juce::WebBrowserComponent::Resource> loadResource (const juce::String& url) const;

    // ---- timer: preset/oversampling change detection ------------------------
    void timerCallback() override;

    SupermassiveAudioProcessor& processor_;

    // Null only when the platform WebView runtime is unavailable; paint()
    // then draws the explanatory fallback screen.
    std::unique_ptr<juce::WebBrowserComponent> webView_;

    std::vector<juce::File> userPresetFiles_;

    // Change-detection caches for the timer-polled state events.
    std::optional<int> lastPresetComboId_;
    juce::String lastPresetDisplayName_;
    bool lastPresetModified_ = false;
    bool lastCanDeletePreset_ = false;
    bool presetStateSent_ = false;

    int lastOversamplingFactor_ = 0;
    juce::String lastSampleRateText_;
    bool oversamplingSent_ = false;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (SupermassiveAudioProcessorEditor)
};

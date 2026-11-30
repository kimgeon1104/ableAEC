#pragma once
// AbleVoice plugin: own-voice gate after AbleAEC (see src/dsp/VoiceCore.h for the algorithm).
//
// Buses: main in/out (mono or stereo, processed in place) + optional sidechain (the speaker signal,
// as for AbleAEC). With the sidechain connected, nothing is learned while the speaker plays.
//
// The voice model lives inside the core on the audio thread. It is saved with the project:
// the audio thread copies it into a snapshot about once a second (try-lock, never blocks), and the
// host's state call reads that snapshot. A model restored from a project is handed to the audio
// thread the same way.

#include <juce_audio_processors/juce_audio_processors.h>

#include <atomic>
#include <vector>

#include "VoiceCore.h"
#include "VoiceStrings.h"

class AbleVoiceProcessor final : public juce::AudioProcessor
{
public:
    AbleVoiceProcessor();

    void prepareToPlay (double sampleRate, int samplesPerBlock) override;
    void releaseResources() override {}
    bool isBusesLayoutSupported (const BusesLayout& layouts) const override;
    void processBlock (juce::AudioBuffer<float>&, juce::MidiBuffer&) override;
    using AudioProcessor::processBlock;

    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }

    const juce::String getName() const override { return "AbleVoice"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 0.0; }

    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const juce::String getProgramName (int) override { return {}; }
    void changeProgramName (int, const juce::String&) override {}

    void getStateInformation (juce::MemoryBlock& destData) override;
    void setStateInformation (const void* data, int sizeInBytes) override;

    juce::AudioProcessorValueTreeState apvts;

    // UI
    void requestResetModel() noexcept { resetRequested.store (true); }
    vui::Lang getUiLanguage() const;
    void setUiLanguage (vui::Lang l);

    struct Meters
    {
        std::atomic<int> state { 0 };          // ableaec::VoiceState
        std::atomic<float> progress { 0.0f }, match { 0.0f }, learnedSec { 0.0f };
        std::atomic<float> gainDb { 0.0f }, inDb { -120.0f };
        std::atomic<bool> voiced { false }, gateClosed { false }, usable { false };
        std::atomic<int> relearns { 0 };
        std::atomic<bool> sidechainConnected { false }, sidechainActive { false };
        std::atomic<int> latencySamples { 0 };
    } meters;

private:
    static juce::AudioProcessorValueTreeState::ParameterLayout createLayout();
    ableaec::VoiceSettings readSettings() const noexcept;

    ableaec::VoiceCore core;
    double sampleRate = 48000.0;
    int latency = -1;
    std::atomic<bool> resetRequested { false };

    // model snapshot (audio thread -> host state) and a restored model (host state -> audio thread)
    juce::SpinLock modelLock;
    std::vector<float> snapshot, snapshotTmp, pendingModel;
    bool hasPending = false;
    bool clearSnapshot = false;
    int snapshotCounter = 0;
    float inPeak = 0.0f;
    int meterCounter = 0;

    std::atomic<float>* pLearn = nullptr;
    std::atomic<float>* pSens = nullptr;
    std::atomic<float>* pReduction = nullptr;
    std::atomic<float>* pLookahead = nullptr;
    std::atomic<float>* pBypass = nullptr;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (AbleVoiceProcessor)
};

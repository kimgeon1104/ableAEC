#include "VoiceProcessor.h"

#include "VoiceEditor.h"

namespace
{
constexpr float kModelHeader = 3.0f; // matches VoiceCore's model version; older ones are ignored by setModel
} // namespace

AbleVoiceProcessor::AbleVoiceProcessor()
    : AudioProcessor (BusesProperties()
                          .withInput ("Input", juce::AudioChannelSet::stereo(), true)
                          .withOutput ("Output", juce::AudioChannelSet::stereo(), true)
                          .withInput ("Sidechain", juce::AudioChannelSet::stereo(), true)),
      apvts (*this, nullptr, "AbleVoice", createLayout())
{
    pLearn = apvts.getRawParameterValue ("learn");
    pSens = apvts.getRawParameterValue ("sensitivity");
    pReduction = apvts.getRawParameterValue ("reduction");
    pLookahead = apvts.getRawParameterValue ("lookahead");
    pBypass = apvts.getRawParameterValue ("bypass");
}

juce::AudioProcessorValueTreeState::ParameterLayout AbleVoiceProcessor::createLayout()
{
    using namespace juce;
    AudioProcessorValueTreeState::ParameterLayout layout;
    layout.add (std::make_unique<AudioParameterBool> (ParameterID { "learn", 1 }, "Learning", true));
    layout.add (std::make_unique<AudioParameterFloat> (
        ParameterID { "sensitivity", 1 }, "Sensitivity", NormalisableRange<float> (0.0f, 100.0f, 1.0f), 50.0f,
        AudioParameterFloatAttributes().withLabel ("%")));
    layout.add (std::make_unique<AudioParameterFloat> (
        ParameterID { "reduction", 1 }, "Reduction", NormalisableRange<float> (0.0f, 40.0f, 0.5f), 20.0f,
        AudioParameterFloatAttributes().withLabel ("dB")));
    layout.add (std::make_unique<AudioParameterFloat> (
        ParameterID { "lookahead", 1 }, "Lookahead",
        NormalisableRange<float> (0.0f, ableaec::VoiceCore::kMaxLookaheadMs, 1.0f), 100.0f,
        AudioParameterFloatAttributes().withLabel ("ms")));
    layout.add (std::make_unique<AudioParameterBool> (ParameterID { "bypass", 1 }, "Off", false));
    return layout;
}

ableaec::VoiceSettings AbleVoiceProcessor::readSettings() const noexcept
{
    ableaec::VoiceSettings s;
    s.learn = pLearn->load() > 0.5f;
    s.sensitivity = pSens->load() * 0.01f;
    s.reductionDb = pReduction->load();
    s.lookaheadMs = pLookahead->load();
    s.bypass = pBypass->load() > 0.5f;
    return s;
}

void AbleVoiceProcessor::prepareToPlay (double sr, int)
{
    sampleRate = sr;
    core.setSettings (readSettings());
    core.prepare (sr);
    const size_t cap = 4096; // > the model's size (~2.6k floats): the audio thread never allocates for it
    snapshotTmp.reserve (cap);
    {
        const juce::SpinLock::ScopedLockType lock (modelLock);
        snapshot.reserve (cap);
    }
    latency = core.getLatencySamples();
    setLatencySamples (latency);
    meters.latencySamples.store (latency);
}

bool AbleVoiceProcessor::isBusesLayoutSupported (const BusesLayout& layouts) const
{
    const auto in = layouts.getMainInputChannelSet();
    const auto out = layouts.getMainOutputChannelSet();
    if (in != out) return false;
    if (in != juce::AudioChannelSet::mono() && in != juce::AudioChannelSet::stereo()) return false;
    if (layouts.inputBuses.size() > 1)
    {
        const auto sc = layouts.getChannelSet (true, 1);
        if (! sc.isDisabled() && sc != juce::AudioChannelSet::mono() && sc != juce::AudioChannelSet::stereo())
            return false;
    }
    return true;
}

void AbleVoiceProcessor::processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midi)
{
    juce::ScopedNoDenormals noDenormals;
    midi.clear();
    const int n = buffer.getNumSamples();

    if (resetRequested.exchange (false))
    {
        core.resetModel();
        clearSnapshot = true;
    }

    // a model restored from the project (never blocks: tried again next block if the lock is busy)
    {
        const juce::SpinLock::ScopedTryLockType lock (modelLock);
        if (lock.isLocked() && hasPending)
        {
            core.setModel (pendingModel.data(), pendingModel.size());
            hasPending = false;
        }
    }

    core.setSettings (readSettings());
    if (core.getLatencySamples() != latency)
    {
        latency = core.getLatencySamples();
        setLatencySamples (latency);
        meters.latencySamples.store (latency);
    }

    // sidechain: is the speaker playing?
    bool scConnected = false, refActive = false;
    if (getBusCount (true) > 1 && getBus (true, 1) != nullptr && getBus (true, 1)->isEnabled())
    {
        auto sc = getBusBuffer (buffer, true, 1);
        scConnected = sc.getNumChannels() > 0;
        float peak = 0.0f;
        for (int c = 0; c < sc.getNumChannels(); ++c)
            peak = juce::jmax (peak, sc.getMagnitude (c, 0, n));
        refActive = peak > 1.0e-3f; // -60 dBFS
    }

    auto main = getBusBuffer (buffer, true, 0);
    const int nc = juce::jmin (ableaec::VoiceCore::kMaxChannels, main.getNumChannels());
    for (int c = 0; c < nc; ++c)
        inPeak = juce::jmax (inPeak, main.getMagnitude (c, 0, n));
    if (nc > 0)
        core.process (main.getArrayOfReadPointers(), main.getArrayOfWritePointers(), nc, n, refActive);
    auto out = getBusBuffer (buffer, false, 0);
    for (int c = nc; c < out.getNumChannels(); ++c)
        out.clear (c, 0, n);

    // meters (~30 Hz) and the model snapshot (~1 Hz)
    meterCounter += n;
    if (meterCounter >= (int) (sampleRate / 30.0))
    {
        meterCounter = 0;
        meters.state.store ((int) core.getState());
        meters.progress.store (core.getProgress());
        meters.match.store (core.getMatch());
        meters.learnedSec.store (core.getLearnedSeconds());
        meters.gainDb.store (core.getGainDb());
        meters.voiced.store (core.isVoiced());
        meters.gateClosed.store (core.isGateClosed());
        meters.usable.store (core.isUsable());
        meters.relearns.store (core.getRelearnCount());
        meters.sidechainConnected.store (scConnected);
        meters.sidechainActive.store (refActive);
        const float db = 20.0f * std::log10 (juce::jmax (1.0e-6f, inPeak));
        const float prev = meters.inDb.load();
        meters.inDb.store (db > prev ? db : juce::jmax (db, prev - 1.0f));
        inPeak = 0.0f;
    }
    snapshotCounter += n;
    if (snapshotCounter >= (int) sampleRate)
    {
        // the last usable model is kept (a relearn in progress has none yet); only Reset Voice clears it
        core.getModel (snapshotTmp); // capacity reserved in prepareToPlay: no allocation
        if (! snapshotTmp.empty() || clearSnapshot)
        {
            const juce::SpinLock::ScopedTryLockType lock (modelLock);
            if (lock.isLocked())
            {
                std::swap (snapshot, snapshotTmp);
                snapshotCounter = 0;
                clearSnapshot = false;
            }
        }
        else
            snapshotCounter = 0;
    }
}

juce::AudioProcessorEditor* AbleVoiceProcessor::createEditor() { return new AbleVoiceEditor (*this); }

vui::Lang AbleVoiceProcessor::getUiLanguage() const
{
    const auto v = apvts.state.getProperty ("uiLanguage").toString();
    if (v == "ko") return vui::Lang::ko;
    if (v == "en") return vui::Lang::en;
    return juce::SystemStats::getUserLanguage().startsWithIgnoreCase ("ko")
                   || juce::SystemStats::getDisplayLanguage().startsWithIgnoreCase ("ko")
               ? vui::Lang::ko
               : vui::Lang::en;
}

void AbleVoiceProcessor::setUiLanguage (vui::Lang l)
{
    apvts.state.setProperty ("uiLanguage", l == vui::Lang::ko ? "ko" : "en", nullptr);
}

void AbleVoiceProcessor::getStateInformation (juce::MemoryBlock& destData)
{
    auto state = apvts.copyState();
    std::vector<float> model;
    {
        const juce::SpinLock::ScopedLockType lock (modelLock);
        model = hasPending ? pendingModel : snapshot; // a restored model not yet applied counts too
    }
    if (! model.empty())
        state.setProperty ("voiceModel", juce::Base64::toBase64 (model.data(), model.size() * sizeof (float)), nullptr);
    else
        state.removeProperty ("voiceModel", nullptr);
    if (auto xml = state.createXml())
        copyXmlToBinary (*xml, destData);
}

void AbleVoiceProcessor::setStateInformation (const void* data, int sizeInBytes)
{
    auto xml = getXmlFromBinary (data, sizeInBytes);
    if (xml == nullptr || ! xml->hasTagName (apvts.state.getType()))
        return;
    auto state = juce::ValueTree::fromXml (*xml);
    const auto encoded = state.getProperty ("voiceModel").toString();
    state.removeProperty ("voiceModel", nullptr);
    apvts.replaceState (state);

    juce::MemoryOutputStream bytes;
    std::vector<float> model;
    if (encoded.isNotEmpty() && juce::Base64::convertFromBase64 (bytes, encoded) && bytes.getDataSize() % sizeof (float) == 0)
    {
        model.resize (bytes.getDataSize() / sizeof (float));
        std::memcpy (model.data(), bytes.getData(), bytes.getDataSize());
        if (model.empty() || std::abs (model[0] - kModelHeader) > 0.5f)
            model.clear();
    }
    const juce::SpinLock::ScopedLockType lock (modelLock);
    pendingModel = std::move (model);
    hasPending = ! pendingModel.empty();
    snapshot = pendingModel; // saving again before audio runs keeps the model
    snapshot.reserve (4096);
}

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new AbleVoiceProcessor(); }

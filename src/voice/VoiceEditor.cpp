#include "VoiceEditor.h"

#include "BinaryData.h"

namespace
{
const juce::Colour kBg { 0xff1e2126 };
const juce::Colour kPanel { 0xff2a2e35 };
const juce::Colour kAccent { 0xff5ab4ff };
const juce::Colour kGood { 0xff4cd17a };
const juce::Colour kWarn { 0xffffa31a };
const juce::Colour kText { 0xffe6e6e6 };
} // namespace

AbleVoiceEditor::AbleVoiceEditor (AbleVoiceProcessor& p) : AudioProcessorEditor (&p), proc (p)
{
    typeRegular = juce::Typeface::createSystemTypefaceFor (BinaryData::AbleAECUiKRRegular_ttf,
                                                           (size_t) BinaryData::AbleAECUiKRRegular_ttfSize);
    typeBold = juce::Typeface::createSystemTypefaceFor (BinaryData::AbleAECUiKRBold_ttf,
                                                        (size_t) BinaryData::AbleAECUiKRBold_ttfSize);
    if (typeRegular != nullptr)
        juce::LookAndFeel::getDefaultLookAndFeel().setDefaultSansSerifTypeface (typeRegular);

    lang = proc.getUiLanguage();

    setupKnob (sens, "sensitivity");
    setupKnob (reduction, "reduction");
    setupKnob (lookahead, "lookahead");
    sens.slider.setTextValueSuffix (" %");
    reduction.slider.setTextValueSuffix (" dB");
    lookahead.slider.setTextValueSuffix (" ms");

    for (auto* b : { &learnButton, &bypassButton })
    {
        b->setColour (juce::ToggleButton::textColourId, kText);
        b->setColour (juce::ToggleButton::tickColourId, kAccent);
        addAndMakeVisible (*b);
    }
    learnButton.setColour (juce::ToggleButton::tickColourId, kGood);
    learnAtt = std::make_unique<juce::AudioProcessorValueTreeState::ButtonAttachment> (proc.apvts, "learn", learnButton);
    bypassAtt = std::make_unique<juce::AudioProcessorValueTreeState::ButtonAttachment> (proc.apvts, "bypass", bypassButton);

    resetButton.onClick = [this]
    {
        juce::AlertWindow::showOkCancelBox (juce::MessageBoxIconType::QuestionIcon, t (vui::Str::resetTitle),
                                            t (vui::Str::resetText), t (vui::Str::resetOk), t (vui::Str::cancel), this,
                                            juce::ModalCallbackFunction::create ([this] (int r)
                                                                                 {
                                                                                     if (r != 0) proc.requestResetModel();
                                                                                 }));
    };
    addAndMakeVisible (resetButton);

    langBox.addItem ("English", 1);
    langBox.addItem (juce::String::fromUTF8 ("한국어"), 2);
    langBox.setSelectedId (lang == vui::Lang::ko ? 2 : 1, juce::dontSendNotification);
    langBox.onChange = [this]
    {
        lang = langBox.getSelectedId() == 2 ? vui::Lang::ko : vui::Lang::en;
        proc.setUiLanguage (lang);
        applyLanguage();
    };
    addAndMakeVisible (langBox);

    applyLanguage();
    setSize (600, 380);
    startTimerHz (15);
}

AbleVoiceEditor::~AbleVoiceEditor() { stopTimer(); }

juce::FontOptions AbleVoiceEditor::font (float height, bool bold) const
{
    if (auto tf = bold ? typeBold : typeRegular)
        return juce::FontOptions (tf).withHeight (height);
    return juce::FontOptions (height, bold ? juce::Font::bold : juce::Font::plain);
}

void AbleVoiceEditor::setupKnob (Knob& k, const juce::String& paramId)
{
    k.slider.setColour (juce::Slider::rotarySliderFillColourId, kAccent);
    k.slider.setColour (juce::Slider::textBoxOutlineColourId, juce::Colours::transparentBlack);
    k.slider.setTextBoxStyle (juce::Slider::TextBoxBelow, false, 80, 18);
    addAndMakeVisible (k.slider);
    k.label.setJustificationType (juce::Justification::centred);
    k.label.setColour (juce::Label::textColourId, kText);
    addAndMakeVisible (k.label);
    k.attachment = std::make_unique<juce::AudioProcessorValueTreeState::SliderAttachment> (proc.apvts, paramId, k.slider);
}

void AbleVoiceEditor::applyLanguage()
{
    using vui::Str;
    const std::pair<Knob*, std::pair<Str, Str>> knobs[] = {
        { &sens, { Str::knobSens, Str::tipSens } },
        { &reduction, { Str::knobReduction, Str::tipReduction } },
        { &lookahead, { Str::knobLookahead, Str::tipLookahead } },
    };
    for (auto& [k, s] : knobs)
    {
        k->label.setText (t (s.first), juce::dontSendNotification);
        k->label.setFont (font (14.0f));
        k->slider.setTooltip (t (s.second));
        k->label.setTooltip (t (s.second));
    }
    learnButton.setButtonText (t (Str::learn));
    learnButton.setTooltip (t (Str::tipLearn));
    bypassButton.setButtonText (t (Str::bypass));
    bypassButton.setTooltip (t (Str::tipBypass));
    resetButton.setButtonText (t (Str::resetVoice));
    resetButton.setTooltip (t (Str::tipReset));
    langBox.setTooltip (t (Str::tipLanguage));
    repaint();
}

void AbleVoiceEditor::timerCallback()
{
    auto& m = proc.meters;
    state = m.state.load();
    progress = m.progress.load();
    match = m.match.load();
    learnedSec = m.learnedSec.load();
    gainDb = m.gainDb.load();
    inDb = m.inDb.load();
    voiced = m.voiced.load();
    gateClosed = m.gateClosed.load();
    usable = m.usable.load();
    relearns = m.relearns.load();
    scConnected = m.sidechainConnected.load();
    scActive = m.sidechainActive.load();
    latencySamples = m.latencySamples.load();
    bypassed = bypassButton.getToggleState();
    repaint (statusArea.getUnion (nowArea).expanded (2));
    repaint (getLocalBounds().removeFromBottom (34));
}

void AbleVoiceEditor::paint (juce::Graphics& g)
{
    using vui::Str;
    using ableaec::VoiceState;
    g.fillAll (kBg);

    auto header = getLocalBounds().reduced (12, 0).removeFromTop (54);
    g.setColour (kAccent);
    g.setFont (font (22.0f, true));
    g.drawText ("AbleVoice", header.removeFromTop (34).withTrimmedTop (6), juce::Justification::centredLeft);
    g.setColour (kText.withAlpha (0.6f));
    g.setFont (font (12.0f));
    g.drawText (t (Str::subtitle), header, juce::Justification::centredLeft);

    // ---- learning status
    g.setColour (kPanel);
    g.fillRoundedRectangle (statusArea.toFloat(), 6.0f);
    auto s = statusArea.reduced (12, 10);
    const auto st = (VoiceState) state;
    juce::String title;
    juce::Colour tc = kText;
    switch (st)
    {
        case VoiceState::empty: title = t (Str::stEmpty); tc = kWarn; break;
        case VoiceState::learning: title = t (Str::stLearning); tc = kWarn; break;
        case VoiceState::converged: title = t (Str::stConverged); tc = kGood; break;
        case VoiceState::relearning: title = t (Str::stRelearning); tc = kWarn; break;
        case VoiceState::locked: title = usable ? t (Str::stLocked) : t (Str::stLockedEmpty); tc = kAccent; break;
    }
    g.setColour (tc);
    g.setFont (font (16.0f, true));
    g.drawText (title, s.removeFromTop (24), juce::Justification::centredLeft);
    s.removeFromTop (6);

    auto line = [&] (const juce::String& name, const juce::String& value)
    {
        auto row = s.removeFromTop (20);
        g.setColour (kText.withAlpha (0.7f));
        g.setFont (font (13.0f));
        g.drawText (name, row.removeFromLeft (110), juce::Justification::centredLeft);
        g.setColour (kText);
        g.drawText (value, row, juce::Justification::centredLeft);
    };
    {
        auto row = s.removeFromTop (20);
        g.setColour (kText.withAlpha (0.7f));
        g.setFont (font (13.0f));
        g.drawText (t (Str::lblProgress), row.removeFromLeft (110), juce::Justification::centredLeft);
        auto bar = row.removeFromLeft (row.getWidth() - 44).reduced (0, 5);
        g.setColour (juce::Colours::black.withAlpha (0.4f));
        g.fillRoundedRectangle (bar.toFloat(), 3.0f);
        g.setColour (st == VoiceState::converged ? kGood : kWarn);
        g.fillRoundedRectangle (bar.withWidth ((int) (bar.getWidth() * juce::jlimit (0.0f, 1.0f, progress))).toFloat(), 3.0f);
        g.setColour (kText);
        g.drawText (juce::String (juce::roundToInt (progress * 100.0f)) + " %", row, juce::Justification::centredRight);
    }
    line (t (Str::lblLearned), juce::String (learnedSec, 1) + " " + t (Str::unitSec));
    line (t (Str::lblMatch), usable ? juce::String (juce::roundToInt (match * 100.0f)) + " %" : juce::String ("-"));
    line (t (Str::lblRelearns), juce::String (relearns) + " " + t (Str::unitTimes));

    // ---- what is happening now
    g.setColour (kPanel);
    g.fillRoundedRectangle (nowArea.toFloat(), 6.0f);
    auto n = nowArea.reduced (12, 10);
    juce::String now;
    juce::Colour nc = kText;
    if (bypassed) { now = t (Str::nowOff); nc = kText.withAlpha (0.6f); }
    else if (! usable) { now = t (Str::nowNotReady); nc = kText.withAlpha (0.6f); }
    else if (gateClosed) { now = t (Str::nowOther); nc = kWarn; }
    else if (voiced) { now = t (Str::nowMe); nc = kGood; }
    else now = t (Str::nowQuiet);
    auto big = n.removeFromTop (44);
    g.setColour (nc.withAlpha (0.18f));
    g.fillRoundedRectangle (big.toFloat(), 5.0f);
    g.setColour (nc);
    g.setFont (font (15.0f, true));
    g.drawFittedText (now, big.reduced (6, 0), juce::Justification::centred, 2);
    n.removeFromTop (10);

    auto bar = [&] (const juce::String& name, float frac, const juce::String& value, juce::Colour c)
    {
        auto row = n.removeFromTop (20);
        n.removeFromTop (6);
        g.setColour (kText);
        g.setFont (font (12.0f));
        g.drawText (name, row.removeFromLeft (50), juce::Justification::centredLeft);
        g.drawText (value, row.removeFromRight (64), juce::Justification::centredRight);
        g.setColour (juce::Colours::black.withAlpha (0.4f));
        g.fillRect (row);
        g.setColour (c);
        g.fillRect (row.withWidth ((int) (row.getWidth() * juce::jlimit (0.0f, 1.0f, frac))));
    };
    bar (t (Str::meterIn), (inDb + 80.0f) / 80.0f, inDb <= -119.0f ? juce::String ("-inf") : juce::String (inDb, 1) + " dB",
         juce::Colours::skyblue);
    bar (t (Str::meterCut), -gainDb / 40.0f, juce::String (gainDb, 1) + " dB", kWarn);

    // ---- footer: sidechain and latency
    auto f = getLocalBounds().reduced (12, 0).removeFromBottom (30);
    f.removeFromRight (130); // language box
    g.setFont (font (12.0f));
    g.setColour (kText.withAlpha (0.7f));
    const juce::String sc = ! scConnected ? t (Str::scNone) : (scActive ? t (Str::scPlaying) : t (Str::scIdle));
    const double ms = latencySamples * 1000.0 / juce::jmax (1.0, proc.getSampleRate());
    g.drawText (sc + "    " + t (Str::lblLatency) + " " + juce::String (latencySamples) + " (" + juce::String (ms, 1) + " ms)",
                f, juce::Justification::centredLeft);
}

void AbleVoiceEditor::resized()
{
    auto r = getLocalBounds().reduced (12, 0);
    auto header = r.removeFromTop (54);
    langBox.setBounds (header.removeFromRight (120).withSizeKeepingCentre (120, 24));
    r.removeFromBottom (34);

    auto top = r.removeFromTop (150);
    statusArea = top.removeFromLeft (top.getWidth() / 2 + 20).withTrimmedRight (6);
    nowArea = top.withTrimmedLeft (6);

    r.removeFromTop (12);
    auto controls = r;
    auto right = controls.removeFromRight (150);
    const int kw = controls.getWidth() / 3;
    for (auto* k : { &sens, &reduction, &lookahead })
    {
        auto c = controls.removeFromLeft (kw);
        k->label.setBounds (c.removeFromTop (20));
        k->slider.setBounds (c.reduced (6, 0));
    }
    right.removeFromTop (14);
    learnButton.setBounds (right.removeFromTop (28));
    bypassButton.setBounds (right.removeFromTop (28));
    right.removeFromTop (10);
    resetButton.setBounds (right.removeFromTop (28));
    langBox.toFront (false);
}

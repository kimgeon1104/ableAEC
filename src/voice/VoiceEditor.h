#pragma once

#include <juce_audio_processors/juce_audio_processors.h>

#include "VoiceProcessor.h"

class AbleVoiceEditor final : public juce::AudioProcessorEditor, private juce::Timer
{
public:
    explicit AbleVoiceEditor (AbleVoiceProcessor&);
    ~AbleVoiceEditor() override;

    void paint (juce::Graphics&) override;
    void resized() override;

private:
    void timerCallback() override;
    void applyLanguage();
    juce::String t (vui::Str s) const { return vui::text (s, lang); }
    juce::FontOptions font (float height, bool bold = false) const;

    struct Knob
    {
        juce::Slider slider { juce::Slider::RotaryHorizontalVerticalDrag, juce::Slider::TextBoxBelow };
        juce::Label label;
        std::unique_ptr<juce::AudioProcessorValueTreeState::SliderAttachment> attachment;
    };
    void setupKnob (Knob& k, const juce::String& paramId);

    AbleVoiceProcessor& proc;
    vui::Lang lang = vui::Lang::en;
    juce::Typeface::Ptr typeRegular, typeBold;
    juce::TooltipWindow tooltips { this, 500 };

    Knob sens, reduction, lookahead;
    juce::ToggleButton learnButton, bypassButton;
    std::unique_ptr<juce::AudioProcessorValueTreeState::ButtonAttachment> learnAtt, bypassAtt;
    juce::TextButton resetButton;
    juce::ComboBox langBox;

    juce::Rectangle<int> statusArea, nowArea;

    // meter snapshot
    int state = 0;
    float progress = 0, match = 0, learnedSec = 0, gainDb = 0, inDb = -120;
    bool voiced = false, gateClosed = false, usable = false, bypassed = false;
    bool scConnected = false, scActive = false;
    int relearns = 0, latencySamples = 0;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (AbleVoiceEditor)
};

// End-to-end test of the built AbleVoice VST3, hosted like a DAW does.
//
// Voices are synthetic (a glottal pulse train through three formant resonances that change every
// ~0.2 s, with pauses), so the test does not need TTS: "me" is a low voice with one set of vowels,
// "other" a higher voice with different vowels.
//
// Checks: buses / layout, reported latency follows Lookahead, the plugin learns "me" from its own
// input and then turns "other" down while leaving "me" alone, the learned voice is saved with the
// state and works right after loading it into a new instance, and Off passes the input (delayed by
// the reported latency) unchanged.

#include <juce_audio_processors/juce_audio_processors.h>

#include <array>
#include <cmath>
#include <cstdio>
#include <vector>

namespace
{
constexpr double kSr = 48000.0;
constexpr int kBlock = 480;
int failures = 0;

void check (bool ok, const char* what)
{
    std::printf ("%s %s\n", ok ? "  ok  " : "  FAIL", what);
    if (! ok) ++failures;
}

struct Voice
{
    double f0;
    std::vector<std::array<double, 3>> vowels; // formant frequencies
};

// one voice: talk spurts (with vowel changes) and pauses
std::vector<float> synth (const Voice& v, double seconds, unsigned seed, double level)
{
    const size_t n = (size_t) (seconds * kSr);
    std::vector<float> x (n, 0.0f);
    juce::Random rnd ((juce::int64) seed);
    double phase = 0.0;
    std::array<std::array<double, 2>, 3> st {}; // resonator states
    size_t i = 0;
    while (i < n)
    {
        const size_t talk = (size_t) ((1.5 + 2.0 * rnd.nextDouble()) * kSr);
        const size_t pause = (size_t) ((0.3 + 0.5 * rnd.nextDouble()) * kSr);
        for (size_t k = 0; k < talk && i < n; ++k, ++i)
        {
            const auto& vw = v.vowels[(size_t) ((i / 9600 + seed) % v.vowels.size())]; // a new vowel every 0.2 s
            const double f0 = v.f0 * (1.0 + 0.08 * std::sin (2.0 * 3.14159 * 3.0 * (double) i / kSr));
            phase += f0 / kSr;
            double src = 0.0;
            if (phase >= 1.0) { phase -= 1.0; src = 1.0; }
            src += 0.02 * (rnd.nextDouble() - 0.5);
            double y = 0.0;
            for (int f = 0; f < 3; ++f)
            {
                const double r = 0.985, w = 2.0 * 3.14159265 * vw[(size_t) f] / kSr;
                const double out = src + 2.0 * r * std::cos (w) * st[(size_t) f][0] - r * r * st[(size_t) f][1];
                st[(size_t) f][1] = st[(size_t) f][0];
                st[(size_t) f][0] = out;
                y += out / (1.0 + f);
            }
            x[i] = (float) y;
        }
        i += pause;
    }
    double e = 0.0;
    size_t cnt = 0;
    for (float s : x) if (s != 0.0f) { e += (double) s * s; ++cnt; }
    const double g = level / std::sqrt (e / (double) std::max<size_t> (1, cnt));
    for (auto& s : x) s = (float) (s * g);
    return x;
}

juce::AudioProcessorParameter* param (juce::AudioPluginInstance& p, const juce::String& name)
{
    for (auto* prm : p.getParameters())
        if (prm->getName (100) == name) return prm;
    return nullptr;
}

// runs x through the plugin (mono signal on both channels), returns channel 0 of the output
std::vector<float> run (juce::AudioPluginInstance& p, const std::vector<float>& x)
{
    juce::AudioBuffer<float> buf (4, kBlock);
    juce::MidiBuffer midi;
    std::vector<float> y (x.size(), 0.0f);
    for (size_t pos = 0; pos + kBlock <= x.size(); pos += kBlock)
    {
        buf.clear();
        for (int i = 0; i < kBlock; ++i)
        {
            buf.setSample (0, i, x[pos + (size_t) i]);
            buf.setSample (1, i, x[pos + (size_t) i]);
        }
        p.processBlock (buf, midi);
        for (int i = 0; i < kBlock; ++i) y[pos + (size_t) i] = buf.getSample (0, i);
    }
    return y;
}

double levelChangeDb (const std::vector<float>& x, const std::vector<float>& y, size_t from, size_t to, int latency)
{
    double ex = 0.0, ey = 0.0;
    for (size_t i = from; i < to && i + (size_t) latency < y.size(); ++i)
    {
        ex += (double) x[i] * x[i];
        ey += (double) y[i + (size_t) latency] * y[i + (size_t) latency];
    }
    return 10.0 * std::log10 ((ey + 1e-20) / (ex + 1e-20));
}

std::unique_ptr<juce::AudioPluginInstance> load (juce::VST3PluginFormat& format, const juce::PluginDescription& d)
{
    juce::String error;
    auto p = format.createInstanceFromDescription (d, kSr, kBlock, error);
    if (p == nullptr) return nullptr;
    auto layout = p->getBusesLayout();
    if (layout.inputBuses.size() >= 2) layout.inputBuses.getReference (1) = juce::AudioChannelSet::stereo();
    p->setBusesLayout (layout);
    p->prepareToPlay (kSr, kBlock);
    return p;
}
} // namespace

int main (int argc, char** argv)
{
    if (argc < 2)
    {
        std::printf ("usage: %s <AbleVoice.vst3>\n", argv[0]);
        return 2;
    }
    juce::ScopedJuceInitialiser_GUI juceInit;
    juce::VST3PluginFormat format;
    juce::OwnedArray<juce::PluginDescription> types;
    format.findAllTypesForFile (types, juce::File::getCurrentWorkingDirectory().getChildFile (argv[1]).getFullPathName());
    if (types.isEmpty())
    {
        std::printf ("FAIL: no plugin found in %s\n", argv[1]);
        return 1;
    }
    auto p = load (format, *types[0]);
    if (p == nullptr) { std::printf ("FAIL: could not instantiate\n"); return 1; }
    std::printf ("Loaded %s\n", p->getName().toRawUTF8());
    check (p->getBusCount (true) == 2, "main input + optional sidechain");
    check (p->getLatencySamples() == 4800, "default Lookahead 100 ms reported as 4800 samples latency");

    const Voice me { 115.0, { { 700, 1200, 2500 }, { 300, 2300, 3000 }, { 450, 900, 2400 }, { 350, 1700, 2600 } } };
    const Voice other { 210.0, { { 850, 1600, 2900 }, { 400, 2700, 3300 }, { 600, 1050, 2700 } } };

    // 1) learn "me" (90 s), then a test: me / other / me / other
    const auto learn = synth (me, 90.0, 1, 0.05);
    run (*p, learn);
    const auto meTest = synth (me, 12.0, 7, 0.05);
    const auto otherTest = synth (other, 12.0, 8, 0.05 * 0.3);
    std::vector<float> test;
    for (int r = 0; r < 2; ++r)
    {
        test.insert (test.end(), meTest.begin(), meTest.end());
        test.insert (test.end(), otherTest.begin(), otherTest.end());
    }
    const int lat = p->getLatencySamples();
    const auto out = run (*p, test);
    run (*p, std::vector<float> ((size_t) kSr * 2, 0.0f)); // ~2 s more so the plugin refreshes its saved copy
    const size_t seg = meTest.size();
    const double meLoss = 0.5 * (levelChangeDb (test, out, 0, seg, lat) + levelChangeDb (test, out, 2 * seg, 3 * seg, lat));
    const double otherCut = -0.5 * (levelChangeDb (test, out, seg, 2 * seg, lat) + levelChangeDb (test, out, 3 * seg, 4 * seg, lat));
    std::printf ("        after learning: my voice %.1f dB, other voice turned down by %.1f dB\n", meLoss, otherCut);
    check (meLoss > -1.0, "my voice passes (within 1 dB)");
    check (otherCut > 8.0, "the other voice is turned down (> 8 dB)");

    // 2) the learned voice is saved with the state: a new instance cuts the other voice at once
    juce::MemoryBlock state;
    p->getStateInformation (state);
    std::printf ("        state %d bytes\n", (int) state.getSize());
    check (state.getSize() > 10000, "state carries the learned voice (~14 kB of model)");
    auto q = load (format, *types[0]);
    q->setStateInformation (state.getData(), (int) state.getSize());
    if (auto* prm = param (*q, "Learning")) prm->setValueNotifyingHost (0.0f); // locked: nothing new is learned
    const auto out2 = run (*q, test);
    const double otherCut2 = -0.5 * (levelChangeDb (test, out2, seg, 2 * seg, lat) + levelChangeDb (test, out2, 3 * seg, 4 * seg, lat));
    const double meLoss2 = 0.5 * (levelChangeDb (test, out2, 0, seg, lat) + levelChangeDb (test, out2, 2 * seg, 3 * seg, lat));
    std::printf ("        restored, learning off: my voice %.1f dB, other voice turned down by %.1f dB\n", meLoss2, otherCut2);
    check (otherCut2 > 8.0 && meLoss2 > -2.0, "restored voice works without learning again");

    // 3) Lookahead 0: no latency; Off: input passes unchanged (delayed by the latency)
    if (auto* prm = param (*q, "Lookahead")) prm->setValueNotifyingHost (0.0f);
    run (*q, std::vector<float> (kBlock * 2, 0.0f));
    check (q->getLatencySamples() == 0, "Lookahead 0 ms -> latency 0");
    if (auto* prm = param (*q, "Off")) prm->setValueNotifyingHost (1.0f);
    const auto out3 = run (*q, test);
    double maxErr = 0.0;
    for (size_t i = 0; i < test.size(); ++i) maxErr = std::max (maxErr, (double) std::abs (out3[i] - test[i]));
    check (maxErr < 1e-6, "Off passes the input unchanged");

    p.reset();
    q.reset();
    std::printf (failures == 0 ? "ALL PASSED\n" : "%d FAILURE(S)\n", failures);
    return failures == 0 ? 0 : 1;
}

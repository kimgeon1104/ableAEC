// End-to-end test: loads the built AbleAEC.vst3 the way a DAW does, enables the sidechain bus,
// feeds mic (main input) + speaker (sidechain) signals in host-sized blocks and checks
//   1. bus layout (main stereo in/out + stereo sidechain) is accepted
//   2. reported latency matches the actual output alignment (Raw mic mode)
//   3. echo is cancelled through the real plugin wrapper (Clean mode)
//   4. with the sidechain bus disabled the plugin is a transparent (delayed) pass-through
//   5. stereo mic (L != R, the two channel cores run half a hop apart): latency, alignment and
//      echo cancellation of both channels
//   6. CPU smoothing: one hop more latency, alignment, and output identical to smoothing off
//      delayed by that hop; state, MIDI and switching it on/off while playing
//
// usage: AbleAecHostTest <path/to/AbleAEC.vst3>
//        AbleAecHostTest <path/to/AbleAEC.vst3> --bench [--block 96] [--seconds 10] [--mono-mic]
//                        [--latency quality|low] [--echo] [--repeat 3] [--smooth] [--pace] [--rt]
//   --bench measures the time of each processBlock call like a DAW at a small buffer size:
//   by default independent white noise (+-0.1) on all four inputs, as in the performance report.
//   --smooth turns CPU Smoothing on; it implies --pace (blocks are fed in real time, as a DAW
//   does, so the worker thread gets the time it would get there). --rt runs the calling thread
//   with real-time priority like a DAW's audio thread (Linux, needs the permission), so other
//   processes on a busy machine do not show up as spikes; it implies --pace.

#include "SimSignals.h"

#include <juce_audio_processors/juce_audio_processors.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <functional>
#include <memory>
#include <random>
#include <thread>

#if JUCE_LINUX
 #include <pthread.h>
 #include <sched.h>
#endif

using namespace sim;

namespace
{
int failures = 0;
void check (bool ok, const char* what)
{
    std::printf ("  [%s] %s\n", ok ? " OK " : "FAIL", what);
    if (! ok) ++failures;
}

juce::AudioProcessorParameter* findParam (juce::AudioPluginInstance& p, const juce::String& name)
{
    for (auto* prm : p.getParameters())
        if (prm->getName (64) == name) return prm;
    return nullptr;
}

struct Result
{
    std::vector<float> out, outR; // main output channels 0 and 1
    int latency = 0;
};

struct RunOptions
{
    const std::vector<float>* micR = nullptr; // channel 1 of the mic (default: same as channel 0)
    bool smooth = false;                      // CPU Smoothing parameter
    bool offline = false;                     // host renders offline (non-realtime)
    bool pace = false;                        // feed blocks in real time
    std::function<void (int pos)> beforeBlock; // e.g. move parameters while playing
};

void setChoice (juce::AudioPluginInstance& plugin, const juce::String& name, int index)
{
    if (auto* p = findParam (plugin, name))
        p->setValueNotifyingHost ((float) index / (float) juce::jmax (1, p->getNumSteps() - 1));
}

// mic goes to both main channels unless opt.micR is given; refL / refR feed the stereo sidechain
Result run (juce::AudioPluginInstance& plugin, const std::vector<float>& mic, const std::vector<float>& refL,
            const std::vector<float>& refR, int modeIndex, bool sidechainOn, int hostBlock, int latencyMode = 0,
            const RunOptions& opt = {})
{
    auto layout = plugin.getBusesLayout();
    layout.inputBuses.getReference (1) = sidechainOn ? juce::AudioChannelSet::stereo() : juce::AudioChannelSet::disabled();
    plugin.setBusesLayout (layout);

    setChoice (plugin, "Output", modeIndex);
    setChoice (plugin, "Latency", latencyMode);
    setChoice (plugin, "CPU Smoothing", opt.smooth ? 1 : 0);

    plugin.setNonRealtime (opt.offline);
    plugin.prepareToPlay (kSr, hostBlock);
    Result r;
    r.latency = plugin.getLatencySamples();
    r.out.assign (mic.size(), 0.0f);
    r.outR.assign (mic.size(), 0.0f);
    const auto& micR = opt.micR != nullptr ? *opt.micR : mic;
    const auto start = std::chrono::steady_clock::now();

    const int numCh = juce::jmax (plugin.getTotalNumInputChannels(), plugin.getTotalNumOutputChannels());
    juce::AudioBuffer<float> buf (numCh, hostBlock);
    juce::MidiBuffer midi;
    const int total = (int) mic.size();
    for (int pos = 0; pos < total; pos += hostBlock)
    {
        const int n = juce::jmin (hostBlock, total - pos);
        buf.setSize (numCh, n, false, false, true);
        buf.clear();
        buf.copyFrom (0, 0, mic.data() + pos, n);
        buf.copyFrom (1, 0, micR.data() + pos, n);
        if (sidechainOn && numCh >= 4)
        {
            buf.copyFrom (2, 0, refL.data() + pos, n);
            buf.copyFrom (3, 0, refR.data() + pos, n);
        }
        if (opt.pace)
            std::this_thread::sleep_until (start + std::chrono::duration<double> (pos / kSr));
        if (opt.beforeBlock) opt.beforeBlock (pos);
        plugin.processBlock (buf, midi);
        std::copy (buf.getReadPointer (0), buf.getReadPointer (0) + n, r.out.begin() + pos);
        std::copy (buf.getReadPointer (1), buf.getReadPointer (1) + n, r.outR.begin() + pos);
    }
    plugin.releaseResources();
    plugin.setNonRealtime (false);
    return r;
}

// Per-call timing at a small host block size. Returns 0, or 1 on bad arguments.
int bench (juce::AudioPluginInstance& plugin, int argc, char** argv)
{
    int block = 96, repeat = 3;
    double seconds = 10.0;
    bool monoMic = false, echo = false, smooth = false, pace = false, rt = false;
    int latencyMode = 0;
    for (int i = 3; i < argc; ++i)
    {
        const juce::String a (argv[i]);
        if (a == "--block" && i + 1 < argc) block = juce::String (argv[++i]).getIntValue();
        else if (a == "--seconds" && i + 1 < argc) seconds = juce::String (argv[++i]).getDoubleValue();
        else if (a == "--repeat" && i + 1 < argc) repeat = juce::String (argv[++i]).getIntValue();
        else if (a == "--mono-mic") monoMic = true;
        else if (a == "--echo") echo = true;
        else if (a == "--smooth") smooth = pace = true;
        else if (a == "--pace") pace = true;
        else if (a == "--rt") rt = pace = true; // an unpaced real-time thread at 100 % gets throttled by the kernel
        else if (a == "--latency" && i + 1 < argc) latencyMode = juce::String (argv[++i]) == "low" ? 1 : 0;
        else { std::printf ("unknown bench option %s\n", argv[i]); return 1; }
    }

    auto layout = plugin.getBusesLayout();
    layout.inputBuses.getReference (1) = juce::AudioChannelSet::stereo();
    plugin.setBusesLayout (layout);
    setChoice (plugin, "Latency", latencyMode);
    setChoice (plugin, "Output", 0);
    setChoice (plugin, "CPU Smoothing", smooth ? 1 : 0);

    const int total = (int) (seconds * kSr);
    std::vector<std::vector<float>> in (4, std::vector<float> ((size_t) total));
    std::mt19937 rng (42);
    std::uniform_real_distribution<float> u (-0.1f, 0.1f);
    if (echo) // speech-like stereo playback, its echo + a little noise on the mic
    {
        in[2] = speechLike (total, 11);
        in[3] = speechLike (total, 12);
        const auto eL = convolve (in[2], roomImpulse (18.0, 0.12, 5), 0, total);
        const auto eR = convolve (in[3], roomImpulse (24.0, 0.12, 6), 0, total);
        for (int i = 0; i < total; ++i) in[0][(size_t) i] = eL[(size_t) i] + eR[(size_t) i] + 0.001f * u (rng);
        in[1] = in[0];
    }
    else
        for (auto& ch : in)
            for (auto& v : ch) v = u (rng);
    if (monoMic) in[1] = in[0];

    if (rt)
    {
       #if JUCE_LINUX
        sched_param sp {};
        sp.sched_priority = 70;
        if (pthread_setschedparam (pthread_self(), SCHED_FIFO, &sp) != 0)
            std::printf ("  (--rt: could not get real-time priority, continuing without)\n");
       #else
        std::printf ("  (--rt is only implemented on Linux)\n");
       #endif
    }

    const double budgetUs = 1.0e6 * block / kSr;
    std::printf ("bench: %d-sample blocks (%.2f ms budget), %.0f s, %s mic, %s input, %s latency, smoothing %s%s%s\n", block,
                 budgetUs / 1000.0, seconds, monoMic || echo ? "mono (L=R)" : "stereo (L!=R)", echo ? "echo" : "noise",
                 latencyMode == 0 ? "quality" : "low", smooth ? "on" : "off", pace ? ", real-time paced" : "",
                 rt ? ", real-time priority" : "");
    const int numCh = juce::jmax (plugin.getTotalNumInputChannels(), plugin.getTotalNumOutputChannels());
    juce::AudioBuffer<float> buf (numCh, block);
    juce::MidiBuffer midi;
    for (int rep = 0; rep < repeat; ++rep)
    {
        plugin.prepareToPlay (kSr, block);
        if (rep == 0) std::printf ("  reported latency %d samples\n", plugin.getLatencySamples());
        std::vector<double> t;
        const auto start = std::chrono::steady_clock::now();
        t.reserve ((size_t) (total / block + 1));
        for (int pos = 0; pos + block <= total; pos += block)
        {
            for (int c = 0; c < 4 && c < numCh; ++c) buf.copyFrom (c, 0, in[(size_t) c].data() + pos, block);
            if (pace)
                std::this_thread::sleep_until (start + std::chrono::duration<double> (pos / kSr));
            const auto t0 = std::chrono::steady_clock::now();
            plugin.processBlock (buf, midi);
            const auto t1 = std::chrono::steady_clock::now();
            t.push_back (std::chrono::duration<double, std::micro> (t1 - t0).count());
        }
        plugin.releaseResources();
        const double first = t.front();
        double sum = 0;
        for (double v : t) sum += v;
        const double avg = sum / (double) t.size();
        std::vector<double> rest (t.begin() + 1, t.end());
        std::sort (rest.begin(), rest.end());
        const double p99 = rest[(size_t) (0.99 * (double) (rest.size() - 1))];
        const double p999 = rest[(size_t) (0.999 * (double) (rest.size() - 1))];
        const double mx = rest.back();
        std::printf ("  run %d: avg %7.1f us (%5.1f %%) | p99 %7.1f us (%5.1f %%) | p99.9 %7.1f us | max %7.1f us (%5.1f %%) | first block %7.1f us\n",
                     rep + 1, avg, 100.0 * avg / budgetUs, p99, 100.0 * p99 / budgetUs, p999, mx, 100.0 * mx / budgetUs, first);
    }
    return 0;
}

double pw (const std::vector<float>& v, int a, int b)
{
    double s = 0;
    for (int i = a; i < b; ++i) s += (double) v[(size_t) i] * v[(size_t) i];
    return s / (b - a) + 1e-20;
}
} // namespace

int main (int argc, char** argv)
{
    if (argc < 2)
    {
        std::printf ("usage: %s <AbleAEC.vst3>\n", argv[0]);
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

    juce::String error;
    auto plugin = format.createInstanceFromDescription (*types[0], kSr, 480, error);
    if (plugin == nullptr)
    {
        std::printf ("FAIL: could not instantiate: %s\n", error.toRawUTF8());
        return 1;
    }
    std::printf ("Loaded %s (%d input buses, %d output buses)\n", plugin->getName().toRawUTF8(),
                 plugin->getBusCount (true), plugin->getBusCount (false));

    check (plugin->getBusCount (true) == 2, "plugin exposes main input + sidechain input");
    auto layout = plugin->getBusesLayout();
    if (layout.inputBuses.size() >= 2)
        layout.inputBuses.getReference (1) = juce::AudioChannelSet::stereo();
    check (plugin->checkBusesLayoutSupported (layout), "stereo main + stereo sidechain layout supported");
    check (plugin->setBusesLayout (layout), "layout applied");
    if (failures > 0) return 1;

    if (argc >= 3 && juce::String (argv[2]) == "--bench")
    {
        const int rc = bench (*plugin, argc, argv);
        plugin.reset();
        return rc;
    }

    // signals: 14 s, two different loudspeaker signals (stereo backing) through two room paths
    const int total = (int) (14 * kSr);
    const auto refL = speechLike (total, 11);
    const auto refR = speechLike (total, 12);
    const auto echoL = convolve (refL, roomImpulse (18.0, 0.12, 5), 0, total);
    const auto echoR = convolve (refR, roomImpulse (24.0, 0.12, 6), 0, total);
    std::vector<float> mic ((size_t) total);
    for (int i = 0; i < total; ++i)
        mic[(size_t) i] = echoL[(size_t) i] + echoR[(size_t) i] + 1.0e-4f * std::sin ((float) i * 0.01f);

    auto erleOf = [&] (const Result& r)
    {
        const int a = (int) (10 * kSr), b = total - 1;
        double num = 0;
        for (int i = a; i < b; ++i) num += (double) mic[(size_t) (i - r.latency)] * mic[(size_t) (i - r.latency)];
        return 10.0 * std::log10 ((num / (b - a) + 1e-20) / pw (r.out, a, b));
    };
    auto alignmentError = [&] (const Result& r)
    {
        double maxErr = 0;
        for (int i = r.latency; i < total; ++i)
            maxErr = std::max (maxErr, (double) std::abs (r.out[(size_t) i] - mic[(size_t) (i - r.latency)]));
        return maxErr;
    };

    // 1. latency / alignment in Raw mic mode, odd host block size, both latency modes
    for (int lm = 0; lm < 2; ++lm)
    {
        const auto r = run (*plugin, mic, refL, refR, 3, true, 441, lm);
        const double maxErr = alignmentError (r);
        const int expected = lm == 0 ? 1024 : 512;
        std::printf ("  [%s] reported latency %d samples, max alignment error %.2e\n",
                     lm == 0 ? "Quality" : "Low", r.latency, maxErr);
        check (r.latency == expected, lm == 0 ? "Quality mode reports 1024 samples" : "Low mode reports 512 samples");
        check (maxErr < 1e-6, "Raw mic output == input delayed by reported latency");
    }

    // 2. echo cancellation through the wrapper with a stereo (L != R) sidechain
    {
        const auto stereo = run (*plugin, mic, refL, refR, 0, true, 480);
        const double erleStereo = erleOf (stereo);
        setChoice (*plugin, "Reference", 1);
        const auto mono = run (*plugin, mic, refL, refR, 0, true, 480);
        setChoice (*plugin, "Reference", 0);
        const double erleMono = erleOf (mono);
        std::printf ("  ERLE through plugin (10-14 s): stereo reference %.1f dB, mono-sum reference %.1f dB\n",
                     erleStereo, erleMono);
        check (erleStereo > 25.0, "stereo-reference echo reduced by more than 25 dB");
        check (erleStereo > erleMono + 6.0, "stereo reference clearly beats mono sum for L != R playback");
    }

    // 3. sidechain disabled -> transparent
    {
        const auto r = run (*plugin, mic, refL, refR, 0, false, 512);
        const double maxErr = alignmentError (r);
        std::printf ("  no-sidechain max deviation %.2e\n", maxErr);
        check (maxErr < 1e-4, "without sidechain the plugin passes the mic through");
    }

    auto maxDev = [] (const std::vector<float>& out, const std::vector<float>& in, int delay)
    {
        double m = 0;
        for (int i = delay; i < (int) out.size(); ++i)
            m = std::max (m, (double) std::abs (out[(size_t) i] - in[(size_t) (i - delay)]));
        return m;
    };
    auto erleCh = [&] (const std::vector<float>& in, const std::vector<float>& out, int latency)
    {
        const int a = (int) (10 * kSr), b = total - 1;
        double num = 0;
        for (int i = a; i < b; ++i) num += (double) in[(size_t) (i - latency)] * in[(size_t) (i - latency)];
        return 10.0 * std::log10 ((num / (b - a) + 1e-20) / pw (out, a, b));
    };

    // channel 1 of a stereo mic: the same echo plus its own faint noise, so L != R in every hop and
    // both channel cores run (half a hop apart)
    std::vector<float> micR (mic);
    {
        std::mt19937 rng (7);
        std::uniform_real_distribution<float> u (-1.0e-4f, 1.0e-4f);
        for (auto& v : micR) v += u (rng);
    }
    RunOptions stereoMic;
    stereoMic.micR = &micR;

    // 5. stereo mic: latency and alignment of both channels, echo cancelled on both
    for (int lm = 0; lm < 2; ++lm)
    {
        const auto r = run (*plugin, mic, refL, refR, 3, true, 441, lm, stereoMic);
        const double e0 = maxDev (r.out, mic, r.latency), e1 = maxDev (r.outR, micR, r.latency);
        std::printf ("  [%s, stereo mic] reported latency %d samples, max alignment error L %.2e, R %.2e\n",
                     lm == 0 ? "Quality" : "Low", r.latency, e0, e1);
        check (r.latency == (lm == 0 ? 1024 : 512), "stereo mic: latency unchanged by the channel stagger");
        check (e0 < 1e-6 && e1 < 1e-6, "stereo mic: both channels == input delayed by reported latency");
    }
    {
        const auto r = run (*plugin, mic, refL, refR, 0, true, 96, 0, stereoMic);
        const double eL = erleCh (mic, r.out, r.latency), eR = erleCh (micR, r.outR, r.latency);
        std::printf ("  stereo mic ERLE (10-14 s, 96-sample blocks): L %.1f dB, R %.1f dB\n", eL, eR);
        check (eL > 25.0 && eR > 25.0, "stereo mic: echo reduced by more than 25 dB on both channels");
    }

    // 6. CPU smoothing
    for (int lm = 0; lm < 2; ++lm)
    {
        auto o = stereoMic;
        o.smooth = true;
        o.offline = true; // the audio thread waits for the worker: exact timing
        const auto r = run (*plugin, mic, refL, refR, 3, true, 441, lm, o);
        const double e0 = maxDev (r.out, mic, r.latency), e1 = maxDev (r.outR, micR, r.latency);
        std::printf ("  [%s, smoothing] reported latency %d samples, max alignment error L %.2e, R %.2e\n",
                     lm == 0 ? "Quality" : "Low", r.latency, e0, e1);
        check (r.latency == (lm == 0 ? 1536 : 768), "smoothing adds one hop of reported latency");
        check (e0 < 1e-6 && e1 < 1e-6, "smoothing: both channels == input delayed by reported latency");
    }
    {
        // same input with smoothing off and on: identical after aligning by the reported latency.
        // Each run gets a fresh instance: AecCore::reset() keeps a few counters (e.g. which filter
        // partition is constrained next), so a reused instance depends on what it processed before.
        auto fresh = [&]
        {
            juce::String err;
            auto p = format.createInstanceFromDescription (*types[0], kSr, 480, err);
            if (p != nullptr)
            {
                auto l = p->getBusesLayout();
                l.inputBuses.getReference (1) = juce::AudioChannelSet::stereo();
                p->setBusesLayout (l);
            }
            return p;
        };
        struct Case { int lm, block; bool stereo; const char* name; };
        for (const auto& c : { Case { 0, 96, true, "Quality, stereo mic, 96" }, Case { 1, 441, true, "Low, stereo mic, 441" },
                               Case { 0, 128, false, "Quality, mono mic, 128" } })
        {
            const RunOptions off = c.stereo ? stereoMic : RunOptions {};
            auto on = off;
            on.smooth = true;
            on.offline = true;
            auto pa = fresh(), pb = fresh();
            if (pa == nullptr || pb == nullptr) { check (false, "second instance"); break; }
            const auto a = run (*pa, mic, refL, refR, 0, true, c.block, c.lm, off);
            const auto b = run (*pb, mic, refL, refR, 0, true, c.block, c.lm, on);
            const int d = b.latency - a.latency;
            const double dev = std::max (maxDev (b.out, a.out, d), maxDev (b.outR, a.outR, d));
            std::printf ("  [%s] smoothing on vs off (shifted %d samples): max deviation %.2e\n", c.name, d, dev);
            check (d == (c.lm == 0 ? 512 : 256) && dev <= 1e-6, "smoothing output == smoothing off delayed by one hop");
        }

        // the same in real time (worker thread racing the audio thread); a late worker would show
        // here, but on a loaded machine that can happen, so it is only reported
        const int n = (int) (3 * kSr);
        const std::vector<float> m3 (mic.begin(), mic.begin() + n), r3 (micR.begin(), micR.begin() + n);
        const std::vector<float> l3 (refL.begin(), refL.begin() + n), rr3 (refR.begin(), refR.begin() + n);
        RunOptions off;
        off.micR = &r3;
        auto on = off;
        on.smooth = on.pace = true;
        auto pa = fresh(), pb = fresh();
        const auto a = run (*pa, m3, l3, rr3, 0, true, 256, 0, off);
        const auto b = run (*pb, m3, l3, rr3, 0, true, 256, 0, on);
        std::printf ("  real-time paced smoothing run (3 s, 256-sample blocks): max deviation %.2e (informational)\n",
                     std::max (maxDev (b.out, a.out, b.latency - a.latency), maxDev (b.outR, a.outR, b.latency - a.latency)));
    }
    {
        // switch smoothing and the latency mode while playing (in-flight jobs are dropped safely)
        auto* smoothP = findParam (*plugin, "CPU Smoothing");
        auto* latP = findParam (*plugin, "Latency");
        auto o = stereoMic;
        int flips = 0;
        o.beforeBlock = [&] (int pos)
        {
            if (pos % 7 == 0 && smoothP != nullptr) smoothP->setValueNotifyingHost (smoothP->getValue() > 0.5f ? 0.0f : 1.0f);
            if (pos % 11 == 0 && latP != nullptr) latP->setValueNotifyingHost (latP->getValue() > 0.5f ? 0.0f : 1.0f);
            ++flips;
        };
        const std::vector<float> m4 (mic.begin(), mic.begin() + (int) (4 * kSr)), r4 (micR.begin(), micR.begin() + (int) (4 * kSr));
        o.micR = &r4;
        const auto r = run (*plugin, m4, refL, refR, 0, true, 97, 0, o);
        bool finite = true;
        for (size_t i = 0; i < r.out.size(); ++i) finite = finite && std::isfinite (r.out[i]) && std::isfinite (r.outR[i]);
        std::printf ("  %d blocks with smoothing / latency switching\n", flips);
        check (finite, "switching smoothing and latency mode while playing: output stays finite");
        setChoice (*plugin, "Latency", 0);
    }
    {
        // saved with the state, and MIDI CC 34 toggles it
        auto* smoothP = findParam (*plugin, "CPU Smoothing");
        setChoice (*plugin, "CPU Smoothing", 1);
        juce::MemoryBlock state;
        plugin->getStateInformation (state);
        setChoice (*plugin, "CPU Smoothing", 0);
        plugin->setStateInformation (state.getData(), (int) state.getSize());
        const bool restored = smoothP != nullptr && smoothP->getValue() > 0.5f;
        setChoice (*plugin, "CPU Smoothing", 0);

        plugin->prepareToPlay (kSr, 512);
        const int numCh = juce::jmax (plugin->getTotalNumInputChannels(), plugin->getTotalNumOutputChannels());
        juce::AudioBuffer<float> buf (numCh, 512);
        buf.clear();
        juce::MidiBuffer midi;
        midi.addEvent (juce::MidiMessage::controllerEvent (1, 34, 127), 0);
        plugin->processBlock (buf, midi);
        const bool viaMidi = smoothP != nullptr && smoothP->getValue() > 0.5f;
        buf.clear();
        plugin->processBlock (buf, midi); // the next block applies it
        const int lat = plugin->getLatencySamples();
        plugin->releaseResources();
        setChoice (*plugin, "CPU Smoothing", 0);
        std::printf ("  smoothing restored from state: %s, after CC34=127: %s, latency %d\n", restored ? "on" : "off",
                     viaMidi ? "on" : "off", lat);
        check (restored, "CPU Smoothing is saved with the state");
        check (viaMidi && lat == 1536, "MIDI CC 34 turns CPU Smoothing on (latency 1536)");
    }

    // 4. presets (host programs) and MIDI control
    {
        auto* res = findParam (*plugin, "Residual Suppression");
        auto* autoP = findParam (*plugin, "Auto");
        const int programs = plugin->getNumPrograms();
        std::printf ("  programs: %d (", programs);
        for (int i = 0; i < juce::jmin (programs, 7); ++i)
            std::printf ("%s%s", i ? ", " : "", plugin->getProgramName (i).toRawUTF8());
        std::printf (")\n");
        check (programs >= 7, "built-in presets are exposed as host programs");

        plugin->setCurrentProgram (2); // Talk / call
        const auto talkRes = res != nullptr ? res->getText (res->getValue(), 32) : juce::String();
        plugin->setCurrentProgram (1); // Singing
        const auto singRes = res != nullptr ? res->getText (res->getValue(), 32) : juce::String();
        const bool singAuto = autoP != nullptr && autoP->getValue() > 0.5f;
        std::printf ("  Talk/call residual suppression %s, Singing %s (Auto %s)\n", talkRes.toRawUTF8(), singRes.toRawUTF8(),
                     singAuto ? "on" : "off");
        check (talkRes == "40 %" && singRes == "15 %" && singAuto, "presets set their values");

        // MIDI CC 23 (default: Residual Supp.) and CC 25 (Auto)
        plugin->prepareToPlay (kSr, 512);
        const int numCh = juce::jmax (plugin->getTotalNumInputChannels(), plugin->getTotalNumOutputChannels());
        juce::AudioBuffer<float> buf (numCh, 512);
        buf.clear();
        juce::MidiBuffer midi;
        midi.addEvent (juce::MidiMessage::controllerEvent (1, 23, 127), 0);
        midi.addEvent (juce::MidiMessage::controllerEvent (1, 25, 0), 1);
        plugin->processBlock (buf, midi);
        plugin->releaseResources();
        const auto midiRes = res != nullptr ? res->getText (res->getValue(), 32) : juce::String();
        std::printf ("  after CC23=127, CC25=0: residual suppression %s, Auto %s\n", midiRes.toRawUTF8(),
                     autoP != nullptr && autoP->getValue() > 0.5f ? "on" : "off");
        check (midiRes == "100 %" && autoP != nullptr && autoP->getValue() < 0.5f, "MIDI CC moves the mapped controls");
    }

    plugin.reset();
    std::printf (failures == 0 ? "ALL PASSED\n" : "%d FAILURE(S)\n", failures);
    return failures == 0 ? 0 : 1;
}

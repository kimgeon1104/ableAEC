// voice_wav: run the AbleVoice algorithm (own-voice gate) offline on a WAV file.
//
//   voice_wav <in.wav> <out.wav> [options]
//
//   in.wav   the echo-cancelled mic (e.g. AbleAEC output); first channel is used
//   out.wav  processed signal, 32-bit float, same length (AbleVoice adds no latency)
//
// options
//   --ref <wav>        speaker signal (what the optional sidechain would receive): no learning while it plays
//   --sens <0..1>      sensitivity (default 0.5)
//   --reduction <dB>   how far "not me" is turned down (default 20)
//   --nolearn          learning off: the model is locked (use with --load)
//   --lookahead <ms>   delay the audio so the gate decides first (0..250, default 0); the output is
//                      written time-aligned with the input (the delay removed)
//   --load <file>      start from a saved model (raw float32)
//   --save <file>      save the model at the end
//   --block <n>        host block size (default 480)
//   --trace <csv>      one row per host block: time, state, voiced, score, threshold, gate, gain dB,
//                      progress, match, learned seconds, relearns
//
// The input must be mono or stereo WAV (PCM 16/24/32-bit or float).

#include "VoiceCore.h"
#include "WavIO.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <vector>

namespace
{
const char* stateName (ableaec::VoiceState s)
{
    switch (s)
    {
        case ableaec::VoiceState::empty: return "empty";
        case ableaec::VoiceState::learning: return "learning";
        case ableaec::VoiceState::converged: return "converged";
        case ableaec::VoiceState::relearning: return "relearning";
        case ableaec::VoiceState::locked: return "locked";
    }
    return "?";
}
} // namespace

int main (int argc, char** argv)
{
    if (argc < 3)
    {
        std::fprintf (stderr, "usage: %s <in.wav> <out.wav> [--ref wav] [--sens x] [--reduction dB] [--nolearn] "
                              "[--load file] [--save file] [--block n] [--trace csv]\n", argv[0]);
        return 2;
    }
    ableaec::VoiceSettings s;
    std::string refPath, loadPath, savePath, tracePath;
    int block = 480;
    for (int i = 3; i < argc; ++i)
    {
        const std::string k = argv[i];
        const char* v = i + 1 < argc ? argv[i + 1] : "";
        if (k == "--ref") { refPath = v; ++i; }
        else if (k == "--sens") { s.sensitivity = (float) std::atof (v); ++i; }
        else if (k == "--reduction") { s.reductionDb = (float) std::atof (v); ++i; }
        else if (k == "--nolearn") s.learn = false;
        else if (k == "--lookahead") { s.lookaheadMs = (float) std::atof (v); ++i; }
        else if (k == "--load") { loadPath = v; ++i; }
        else if (k == "--save") { savePath = v; ++i; }
        else if (k == "--block") { block = std::max (1, std::atoi (v)); ++i; }
        else if (k == "--trace") { tracePath = v; ++i; }
        else { std::fprintf (stderr, "unknown option %s\n", k.c_str()); return 2; }
    }

    wavio::Wav in, ref;
    if (! wavio::readWav (argv[1], in)) return 1;
    if (! refPath.empty())
    {
        if (! wavio::readWav (refPath, ref)) return 1;
        if (ref.sampleRate != in.sampleRate) { std::fprintf (stderr, "sample rates differ\n"); return 1; }
    }

    ableaec::VoiceCore core;
    core.prepare (in.sampleRate);
    if (! loadPath.empty())
    {
        std::ifstream f (loadPath, std::ios::binary);
        std::vector<float> m;
        float v;
        while (f.read (reinterpret_cast<char*> (&v), sizeof (v))) m.push_back (v);
        if (! core.setModel (m.data(), m.size())) { std::fprintf (stderr, "cannot load model %s\n", loadPath.c_str()); return 1; }
    }
    core.setSettings (s);

    const auto& x = in.data[0];
    const size_t n = x.size();
    std::vector<float> out (n);
    std::FILE* trace = tracePath.empty() ? nullptr : std::fopen (tracePath.c_str(), "w");
    if (trace != nullptr)
        std::fprintf (trace, "t,state,voiced,score,threshold,gate,gain_db,progress,match,learned_s,relearns,drift\n");

    for (size_t pos = 0; pos < n; pos += (size_t) block)
    {
        const int len = (int) std::min<size_t> ((size_t) block, n - pos);
        bool refActive = false;
        if (! ref.data.empty())
        {
            double e = 0.0;
            int cnt = 0;
            for (const auto& ch : ref.data)
                for (int i = 0; i < len && pos + (size_t) i < ch.size(); ++i, ++cnt)
                    e += (double) ch[pos + (size_t) i] * ch[pos + (size_t) i];
            refActive = cnt > 0 && 10.0 * std::log10 (e / cnt + 1e-20) > -60.0;
        }
        core.process (x.data() + pos, out.data() + pos, len, refActive);
        if (trace != nullptr)
            std::fprintf (trace, "%.4f,%s,%d,%.3f,%.3f,%d,%.2f,%.3f,%.3f,%.2f,%d,%.3f\n", (double) (pos + (size_t) len) / in.sampleRate,
                          stateName (core.getState()), core.isVoiced() ? 1 : 0, core.getScore(), core.getThreshold(),
                          core.isGateClosed() ? 1 : 0, core.getGainDb(), core.getProgress(), core.getMatch(),
                          core.getLearnedSeconds(), core.getRelearnCount(), core.getLastDrift());
    }
    if (trace != nullptr) std::fclose (trace);

    const int lat = core.getLatencySamples();
    if (lat > 0)
    {
        out.erase (out.begin(), out.begin() + std::min<size_t> ((size_t) lat, out.size()));
        out.resize (n, 0.0f);
    }
    if (! wavio::writeWav (argv[2], out, in.sampleRate)) { std::fprintf (stderr, "cannot write %s\n", argv[2]); return 1; }
    if (! savePath.empty())
    {
        std::vector<float> m;
        core.getModel (m);
        std::ofstream f (savePath, std::ios::binary);
        f.write (reinterpret_cast<const char*> (m.data()), (std::streamsize) (m.size() * sizeof (float)));
    }
    std::printf ("state %s | learned %.1f s of voice | progress %.0f %% | match %.0f %% | relearns %d\n",
                 stateName (core.getState()), core.getLearnedSeconds(), core.getProgress() * 100.0f,
                 core.getMatch() * 100.0f, core.getRelearnCount());
    return 0;
}

#pragma once
// AbleVoice core: learns the user's own voice from the (echo-cancelled) mic signal and turns down
// everything that does not sound like it.
//
// Idea: after AbleAEC most of the sound in the mic channel is the user's voice. VoiceCore therefore
// learns a model of "what my voice sounds like" from that signal itself, with no separate enrolment:
//
//   frame (~21 ms, hop ~10 ms) -> voice activity (level above the tracked noise floor)
//   -> timbre features (19 mel-cepstral coefficients and their frame-to-frame change)
//   -> diagonal Gaussian mixture model (32 components) = the voice model, scored against one broad
//      Gaussian over the same frames (likelihood ratio)
//
// Learning: voiced frames (not while the optional sidechain / speaker signal plays) go into a
// buffer of the last ~40 s of voice. The model is re-fitted over that buffer again and again (EM),
// a slice of it per audio block so the CPU load stays flat. Each pass leaves out the worst-fitting
// 15 % of the buffer, and once the model is usable a frame whose last ~0.25 s clearly does not sound
// like the user never enters the buffer: the occasional residual echo or other voice is a minority
// and gets trimmed. Learning stops by itself once the model stops changing ("converged"). It starts
// again by itself (fresh buffer, new model) when, over the last ~30 s of voice, most of it no
// longer fits: another mic, another room, a cold. The user's premise is that most of the voiced
// sound is the user. With learning switched off the model is locked: it never changes and never
// relearns.
//
// Gate: each voiced frame is scored against the model (log-likelihood ratio, normalised by the spread
// of the user's own frames). If the ~0.25 s average falls below a threshold set by Sensitivity, the
// output is turned down by Reduction dB; a short (~0.08 s) average close to the user's reopens it.
// A pause longer than ~0.8 s reopens the gate, so the first syllable after a pause is never cut.
// The decision needs ~0.1-0.3 s of a voice; Lookahead delays the audio by up to 250 ms so the gate
// has decided before a voice is heard (that delay is the plugin's latency; 0 = no latency).
//
// It is a gate, not a separator: sound that overlaps the user's voice passes with it. What it
// removes is what leaks through while the user is NOT talking (residual far-end voice in a call,
// someone else in the room, keyboard).
//
// No allocation after prepare(). Not thread-safe: one thread calls everything.

#include <array>
#include <cstdint>
#include <vector>

#include "Fft.h"

namespace ableaec
{
struct VoiceSettings
{
    bool learn = true;          // false: the model is locked (no learning, no automatic relearn)
    float sensitivity = 0.5f;   // 0..1, higher = stricter (more is treated as "not me")
    float reductionDb = 20.0f;  // how far "not me" is turned down, 0..60 dB
    bool bypass = false;        // pass the input through (analysis and learning keep running)
    float lookaheadMs = 0.0f;   // delay the audio so the gate decides before a voice is heard (0..kMaxLookaheadMs)
};

enum class VoiceState
{
    empty,      // no model yet, collecting the first seconds of voice (gate inactive)
    learning,   // model exists and is being refined (gate active once usable)
    converged,  // model stopped changing; learning paused until the voice drifts
    relearning, // the voice no longer fits; learning again
    locked      // learning switched off by the user
};

class VoiceCore
{
public:
    static constexpr int kCep = 19;          // cepstral coefficients c1..c19 (c0 = level, left out)
    static constexpr int kDim = 2 * kCep;    // + their change from the previous frame (deltas)
    static constexpr int kComp = 32;         // mixture components
    static constexpr int kMel = 26;   // mel bands
    static constexpr float kMaxLookaheadMs = 250.0f;

    void prepare (double sampleRate);
    void resetModel() noexcept;       // forget the voice (state -> empty)
    void setSettings (const VoiceSettings& s) noexcept;
    int getLatencySamples() const noexcept { return delaySamples; } // = lookahead

    // In-place or out-of-place, 1 or 2 channels (analysed as their average, both get the same gain).
    // refActive: the speaker signal (sidechain) is playing during this block; such frames are not
    // learned from and do not count toward relearning.
    static constexpr int kMaxChannels = 2;
    void process (const float* const* in, float* const* out, int numChannels, int numSamples, bool refActive) noexcept;
    void process (const float* in, float* out, int numSamples, bool refActive) noexcept
    {
        process (&in, &out, 1, numSamples, refActive);
    }

    // --- meters
    VoiceState getState() const noexcept;
    float getLearnedSeconds() const noexcept { return (float) learnedFrames * hopSec; }
    float getProgress() const noexcept;        // 0..1 toward convergence (1 when converged)
    float getMatch() const noexcept;           // 0..1, share of recent voice that fits the model
    float getScore() const noexcept { return score; } // ~0.25 s average, in units of the user's own spread
    float getThreshold() const noexcept;
    bool isVoiced() const noexcept { return voicedNow; }
    bool isGateClosed() const noexcept { return gateClosed; }
    float getGainDb() const noexcept;
    int getRelearnCount() const noexcept { return relearnCount; }
    bool isUsable() const noexcept { return usable(); }

    // --- model persistence (plain floats; layout versioned by the first value)
    void getModel (std::vector<float>& out) const;
    bool setModel (const float* data, size_t size) noexcept; // false: ignored (bad size/version)

    // for tests / tools: the per-frame log-likelihood of the last voiced frame, per dimension
    float getLastLogLik() const noexcept { return lastLL; }
    float getLastDrift() const noexcept { return lastDrift; }

private:
    using Vec = std::array<float, kDim>;

    void analyseFrame() noexcept;
    void computeFeatures (Vec& x, float& levelDb) noexcept;
    float logLik (const Vec& x, float* resp) const noexcept; // per-dimension log-likelihood ratio
    void addToBuffer (const Vec& x) noexcept;
    void initModel() noexcept;              // first model from the buffer (no heavy work)
    void emStep() noexcept;                 // a slice of the current EM pass over the buffer
    void finishPass() noexcept;
    void setParams (const double* n, const double (*sx)[kDim], const double (*sxx)[kDim], const double* gx,
                    const double* gxx, double gn) noexcept;
    void recomputeConstants() noexcept;
    void startRelearn() noexcept;
    void updateGate (bool voiced) noexcept;
    bool usable() const noexcept;

    double fs = 48000.0;
    int N = 1024, hop = 512;
    float hopSec = 0.0107f;
    VoiceSettings settings;

    // analysis
    Fft fft;
    std::vector<float> ring, frame, window, power;
    std::vector<cpx> spec;
    int ringPos = 0, sinceHop = 0;
    std::vector<int> melLo, melHi;
    std::vector<std::vector<float>> melW;   // weights from melLo[m] to melHi[m]
    std::array<std::array<float, kMel>, kCep> dct {};
    std::array<float, kCep> prevCep {};
    bool prevVoiced = false;
    float noiseFloorDb = -60.0f;
    bool refInHop = false;
    int refHangFrames = 0;

    // model: mixture, and one broad Gaussian over the same frames ("any voice"; scores are likelihood
    // ratios against it)
    std::array<float, kComp> w {};
    std::array<Vec, kComp> mu {}, var {}, ivar {};
    std::array<float, kComp> logC {};
    Vec gMean {}, gVar {}, gIvar {};
    float gLogC = 0.0f;
    bool hasModel = false;

    // learning buffer (ring of the most recent frames) and the EM pass over it
    std::vector<Vec> buf;
    int bufHead = 0, bufCount = 0;
    int passPos = 0, passSize = 0;
    std::vector<float> passLL, scratch;     // per-frame score of this pass (for trimming / spread)
    bool freshBuffer = false;               // relearning: collecting new voice, the old model is not used
    std::array<Vec, kComp> muSnap {};
    std::array<double, kComp> aN {};
    std::array<std::array<double, kDim>, kComp> aX {}, aXX {};
    std::array<double, kDim> agX {}, agXX {};
    double agN = 0.0;
    float trimLL = -1e30f;                  // frames scoring below this are left out of the pass
    int passes = 0;

    // learning state
    bool converged = false, relearning = false;
    int64_t learnedFrames = 0;
    int stablePasses = 0;
    float lastDrift = 1.0f;
    double llMean = 0.0, llVar = 1.0;       // spread of the user's own per-frame scores
    float badShare = 0.0f;                  // share of recent voice that does not fit
    int relearnCount = 0;

    // gate: averages of the last kLong / kShort voiced frame scores, and their spread on the user's own voice
    static constexpr int kLong = 25, kShort = 8;
    std::array<float, kLong> zHist {};
    int zCount = 0, zPos = 0;
    double longMean = 0.0, longVar = 1.0, shortMean = 0.0, shortVar = 1.0;
    float shortScore = 0.0f;
    float lastLong = 0.0f, lastShort = 0.0f;
    // gate
    float score = 0.0f;
    bool gateClosed = false, voicedNow = false;
    int silenceFrames = 0;
    float gain = 1.0f, gainTarget = 1.0f;
    float attackCoef = 0.0f, releaseCoef = 0.0f;
    float lastLL = 0.0f;

    // lookahead delay line
    std::array<std::vector<float>, kMaxChannels> delay;
    int delayPos = 0, delaySamples = 0;
};
} // namespace ableaec

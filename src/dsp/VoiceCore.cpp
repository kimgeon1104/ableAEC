#include "VoiceCore.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace ableaec
{
namespace
{
constexpr double kTwoPi = 6.283185307179586;

constexpr int kInitFrames = 300;          // ~3 s of voice before the first model
constexpr int kBufFrames = 4000;          // the model is fitted to the last ~40 s of voice
constexpr int kPassChunk = 100;           // frames of an EM pass done per audio hop (~1-2 % CPU)
constexpr float kTrimShare = 0.15f;       // each pass leaves out the worst-fitting 15 %
constexpr float kConvDrift = 0.05f;       // mean shift per pass (in std units) counted as "stable"
constexpr int kConvPasses = 3;            // ... this many passes in a row
constexpr int64_t kMinLearn = 3000;       // at least ~30 s of voice before converging
constexpr int64_t kUsableFrames = 600;    // the gate acts after ~6 s of voice
constexpr float kLearnScore = -1.5f;      // a frame whose ~0.25 s average is below this is not learned
constexpr float kBadScore = -1.5f;        // ... and counts as "does not fit"
constexpr double kBadMemory = 3000.0;     // ~30 s of voice for the share of voice that does not fit
constexpr float kRelearnShare = 0.6f;     // relearn when most recent voice does not fit
constexpr float kHoldSec = 0.8f;          // silence longer than this reopens the gate (shorter pauses keep its state)
constexpr float kReopen = -1.0f;          // the ~0.08 s average this close to the user's own reopens

float hzToMel (float f) { return 2595.0f * std::log10 (1.0f + f / 700.0f); }
float melToHz (float m) { return 700.0f * (std::pow (10.0f, m / 2595.0f) - 1.0f); }
} // namespace

void VoiceCore::prepare (double sampleRate)
{
    fs = sampleRate > 0 ? sampleRate : 48000.0;
    N = 256;
    while (N < (int) (0.021 * fs)) N <<= 1;
    hop = N / 2;
    hopSec = (float) (hop / fs);

    fft.prepare (N);
    ring.assign ((size_t) N, 0.0f);
    frame.assign ((size_t) N, 0.0f);
    window.resize ((size_t) N);
    for (int i = 0; i < N; ++i)
        window[(size_t) i] = (float) (0.5 - 0.5 * std::cos (kTwoPi * i / N));
    power.assign ((size_t) N / 2 + 1, 0.0f);
    spec.assign ((size_t) N / 2 + 1, cpx {});

    // triangular mel filters, 80 Hz .. 7.6 kHz
    const float fLo = 80.0f, fHi = (float) std::min (7600.0, 0.45 * fs);
    const float mLo = hzToMel (fLo), mHi = hzToMel (fHi);
    std::array<float, kMel + 2> edges {};
    for (int m = 0; m < kMel + 2; ++m)
        edges[(size_t) m] = melToHz (mLo + (mHi - mLo) * (float) m / (float) (kMel + 1));
    melLo.assign (kMel, 0);
    melHi.assign (kMel, 0);
    melW.assign (kMel, {});
    const float binHz = (float) (fs / N);
    for (int m = 0; m < kMel; ++m)
    {
        const float a = edges[(size_t) m], c = edges[(size_t) m + 1], b = edges[(size_t) m + 2];
        int lo = std::max (1, (int) std::floor (a / binHz));
        int hi = std::min (N / 2, (int) std::ceil (b / binHz));
        if (hi <= lo) hi = lo + 1;
        melLo[(size_t) m] = lo;
        melHi[(size_t) m] = hi;
        auto& wts = melW[(size_t) m];
        wts.assign ((size_t) (hi - lo), 0.0f);
        for (int k = lo; k < hi; ++k)
        {
            const float f = (float) k * binHz;
            float v = f < c ? (f - a) / std::max (1e-3f, c - a) : (b - f) / std::max (1e-3f, b - c);
            wts[(size_t) (k - lo)] = std::max (0.0f, v);
        }
        // every band gets at least its nearest bin (narrow low bands at small N)
        float sum = 0.0f;
        for (float v : wts) sum += v;
        if (sum <= 0.0f) wts[0] = 1.0f;
    }
    for (int j = 0; j < kCep; ++j)
        for (int m = 0; m < kMel; ++m)
            dct[(size_t) j][(size_t) m] = (float) (std::cos (3.141592653589793 * (j + 1) * (m + 0.5) / kMel)
                                                   * std::sqrt (2.0 / kMel));

    attackCoef = (float) std::exp (-1.0 / (0.020 * fs));  // closing
    releaseCoef = (float) std::exp (-1.0 / (0.005 * fs)); // opening
    for (auto& d : delay) d.assign ((size_t) std::ceil (kMaxLookaheadMs * 0.001 * fs) + 1, 0.0f);
    delayPos = 0;
    delaySamples = std::min ((int) delay[0].size() - 1, (int) std::lround (settings.lookaheadMs * 0.001 * fs));
    buf.assign ((size_t) kBufFrames, Vec {});
    passLL.assign ((size_t) kBufFrames, 0.0f);
    scratch.assign ((size_t) kBufFrames, 0.0f);

    ringPos = 0;
    sinceHop = 0;
    noiseFloorDb = -60.0f;
    refInHop = false;
    refHangFrames = 0;
    gain = gainTarget = 1.0f;
    score = 0.0f;
    gateClosed = false;
    voicedNow = false;
    silenceFrames = 0;
    if (! hasModel)
        resetModel();
}

void VoiceCore::setSettings (const VoiceSettings& s) noexcept
{
    settings = s;
    if (! delay[0].empty())
    {
        const int want = std::clamp ((int) std::lround (s.lookaheadMs * 0.001 * fs), 0, (int) delay[0].size() - 1);
        if (want != delaySamples)
        {
            delaySamples = want;
            for (auto& d : delay) std::fill (d.begin(), d.end(), 0.0f);
            delayPos = 0;
        }
    }
}

void VoiceCore::process (const float* const* in, float* const* out, int numChannels, int numSamples,
                         bool refActive) noexcept
{
    const int nc = std::clamp (numChannels, 1, kMaxChannels);
    const float norm = 1.0f / (float) nc;
    const int dlen = (int) delay[0].size();
    refInHop = refInHop || refActive;
    for (int i = 0; i < numSamples; ++i)
    {
        float m = 0.0f;
        for (int c = 0; c < nc; ++c) m += in[c][i];
        ring[(size_t) ringPos] = m * norm;
        if (++ringPos == N) ringPos = 0;
        if (++sinceHop == hop)
        {
            sinceHop = 0;
            analyseFrame();
        }
        const float coef = gainTarget < gain ? attackCoef : releaseCoef;
        gain = gainTarget + (gain - gainTarget) * coef;
        const float g = settings.bypass ? 1.0f : gain;
        // the gain now applies to the sample delaySamples ago (lookahead)
        int r = delayPos - delaySamples;
        if (r < 0) r += dlen;
        for (int c = 0; c < nc; ++c)
        {
            const float x = in[c][i];
            float d = x;
            if (delaySamples > 0)
            {
                delay[(size_t) c][(size_t) delayPos] = x;
                d = delay[(size_t) c][(size_t) r];
            }
            out[c][i] = d * g;
        }
        if (delaySamples > 0 && ++delayPos == dlen) delayPos = 0;
    }
}

void VoiceCore::computeFeatures (Vec& x, float& levelDb) noexcept
{
    double ms = 0.0, wsum = 0.0;
    for (int i = 0; i < N; ++i)
    {
        const float s = ring[(size_t) ((ringPos + i) % N)];
        const float wv = window[(size_t) i];
        frame[(size_t) i] = s * wv;
        ms += (double) frame[(size_t) i] * frame[(size_t) i];
        wsum += (double) wv * wv;
    }
    levelDb = (float) (10.0 * std::log10 (ms / wsum + 1e-12));

    fft.forward (frame.data(), spec.data());
    for (size_t k = 0; k < spec.size(); ++k)
        power[k] = norm2 (spec[k]);

    std::array<float, kMel> logE {};
    for (int m = 0; m < kMel; ++m)
    {
        float e = 0.0f;
        const auto& wts = melW[(size_t) m];
        for (int k = melLo[(size_t) m]; k < melHi[(size_t) m]; ++k)
            e += wts[(size_t) (k - melLo[(size_t) m])] * power[(size_t) k];
        logE[(size_t) m] = std::log (e + 1e-10f);
    }
    for (int j = 0; j < kCep; ++j)
    {
        float c = 0.0f;
        for (int m = 0; m < kMel; ++m) c += dct[(size_t) j][(size_t) m] * logE[(size_t) m];
        x[(size_t) j] = c;
    }
}

void VoiceCore::resetModel() noexcept
{
    hasModel = false;
    freshBuffer = false;
    converged = relearning = false;
    bufHead = bufCount = 0;
    passPos = passSize = 0;
    passes = 0;
    trimLL = -1e30f;
    learnedFrames = 0;
    stablePasses = 0;
    lastDrift = 1.0f;
    llMean = 0.0;
    llVar = 1.0;
    longMean = shortMean = 0.0;
    longVar = shortVar = 1.0;
    badShare = 0.0f;
    relearnCount = 0;
    zCount = zPos = 0;
    score = shortScore = 0.0f;
    gateClosed = false;
    gainTarget = 1.0f;
}

void VoiceCore::analyseFrame() noexcept
{
    // the model keeps being re-fitted in the background (also during pauses)
    if (settings.learn && hasModel && ! converged && ! freshBuffer && bufCount >= kInitFrames)
        emStep();

    Vec x {};
    float levelDb = -120.0f;
    computeFeatures (x, levelDb);

    // noise floor: follows dips quickly, rises ~3 dB/s
    if (levelDb < noiseFloorDb) noiseFloorDb += 0.2f * (levelDb - noiseFloorDb);
    else noiseFloorDb += 3.0f * hopSec;
    noiseFloorDb = std::max (-100.0f, noiseFloorDb);
    const bool voiced = levelDb > noiseFloorDb + 9.0f && levelDb > -60.0f;

    // deltas: change from the previous frame (0 at the start of a voiced stretch)
    for (int j = 0; j < kCep; ++j)
    {
        x[(size_t) (kCep + j)] = prevVoiced ? 2.0f * (x[(size_t) j] - prevCep[(size_t) j]) : 0.0f;
        prevCep[(size_t) j] = x[(size_t) j];
    }
    prevVoiced = voiced;

    // speaker playing (plus a short tail for the room)
    if (refInHop) refHangFrames = (int) std::ceil (0.3f / hopSec);
    else if (refHangFrames > 0) --refHangFrames;
    const bool refFrame = refInHop || refHangFrames > 0;
    refInHop = false;

    if (! voiced)
    {
        updateGate (false);
        return;
    }

    // score: per frame, then averaged over the last ~0.25 s / ~0.08 s of voice
    const bool modelValid = hasModel && ! freshBuffer && passes > 0;
    if (modelValid)
    {
        const float ll = logLik (x, nullptr);
        lastLL = ll;
        const float z = (float) ((ll - llMean) / std::sqrt (llVar));
        zHist[(size_t) zPos] = z;
        zPos = (zPos + 1) % kLong;
        zCount = std::min (zCount + 1, kLong);
        auto average = [&] (int len)
        {
            const int cnt = std::min (len, zCount);
            float sum = 0.0f;
            for (int j = 1; j <= cnt; ++j) sum += zHist[(size_t) ((zPos - j + kLong) % kLong)];
            return sum / (float) std::max (1, cnt);
        };
        lastLong = average (kLong);
        lastShort = average (kShort);
        score = (float) ((lastLong - longMean) / std::sqrt (longVar));
        shortScore = (float) ((lastShort - shortMean) / std::sqrt (shortVar));
        if (! refFrame)
            badShare += (float) (((score < kBadScore) ? 1.0f : 0.0f) - badShare) / (float) kBadMemory;
    }

    if (settings.learn && ! refFrame)
    {
        if (converged)
        {
            if (badShare > kRelearnShare) startRelearn();
        }
        else
        {
            // once the model is usable, what clearly does not sound like the user is not learned
            const bool notMe = modelValid && usable() && zCount >= kShort && score < kLearnScore;
            if (! notMe)
            {
                addToBuffer (x);
                ++learnedFrames;
                if (modelValid)
                {
                    // the spread of the user's own scores, from frames the model has not been fitted to yet
                    const double a = 1.0 / 500.0;
                    auto track = [a] (double v, double& mean, double& varOut)
                    {
                        const double d = v - mean;
                        mean += a * d;
                        varOut = std::max (1e-3, (1.0 - a) * (varOut + a * d * d));
                    };
                    track (lastLL, llMean, llVar);
                    if (zCount >= kLong) track (lastLong, longMean, longVar);
                    if (zCount >= kShort) track (lastShort, shortMean, shortVar);
                }
            }
            if ((! hasModel || freshBuffer) && bufCount >= kInitFrames)
                initModel();
        }
    }

    updateGate (true);
}

void VoiceCore::addToBuffer (const Vec& x) noexcept
{
    buf[(size_t) bufHead] = x;
    bufHead = (bufHead + 1) % kBufFrames;
    bufCount = std::min (bufCount + 1, kBufFrames);
}

float VoiceCore::logLik (const Vec& x, float* resp) const noexcept
{
    float lk[kComp];
    float mx = -std::numeric_limits<float>::infinity();
    for (int k = 0; k < kComp; ++k)
    {
        float q = 0.0f;
        const auto& m = mu[(size_t) k];
        const auto& iv = ivar[(size_t) k];
        for (int d = 0; d < kDim; ++d)
        {
            const float e = x[(size_t) d] - m[(size_t) d];
            q += e * e * iv[(size_t) d];
        }
        lk[k] = logC[(size_t) k] - 0.5f * q;
        mx = std::max (mx, lk[k]);
    }
    float sum = 0.0f;
    for (int k = 0; k < kComp; ++k)
    {
        const float e = std::exp (lk[k] - mx);
        if (resp != nullptr) resp[k] = e;
        sum += e;
    }
    if (resp != nullptr)
        for (int k = 0; k < kComp; ++k) resp[k] /= sum;
    float qg = 0.0f;
    for (int d = 0; d < kDim; ++d)
    {
        const float e = x[(size_t) d] - gMean[(size_t) d];
        qg += e * e * gIvar[(size_t) d];
    }
    return (mx + std::log (sum) - (gLogC - 0.5f * qg)) / (float) kDim;
}

void VoiceCore::recomputeConstants() noexcept
{
    double gLogDet = 0.0;
    for (int d = 0; d < kDim; ++d)
    {
        gIvar[(size_t) d] = 1.0f / gVar[(size_t) d];
        gLogDet += std::log (kTwoPi * gVar[(size_t) d]);
    }
    gLogC = (float) (-0.5 * gLogDet);
    for (int k = 0; k < kComp; ++k)
    {
        double logDet = 0.0;
        for (int d = 0; d < kDim; ++d)
        {
            ivar[(size_t) k][(size_t) d] = 1.0f / var[(size_t) k][(size_t) d];
            logDet += std::log (kTwoPi * var[(size_t) k][(size_t) d]);
        }
        logC[(size_t) k] = (float) (std::log (std::max (1e-4f, w[(size_t) k])) - 0.5 * logDet);
    }
}

void VoiceCore::initModel() noexcept
{
    // broad Gaussian over the buffer, and the mixture seeded with frames spread over it; the EM passes
    // that follow do the real fitting (no heavy work in one audio block)
    const int n = bufCount;
    const int first = (bufHead - n + kBufFrames) % kBufFrames;
    auto at = [&] (int i) -> const Vec& { return buf[(size_t) ((first + i) % kBufFrames)]; };
    Vec mean {};
    for (int i = 0; i < n; ++i)
        for (int d = 0; d < kDim; ++d) mean[(size_t) d] += at (i)[(size_t) d] / (float) n;
    Vec v {};
    for (int i = 0; i < n; ++i)
        for (int d = 0; d < kDim; ++d)
        {
            const float e = at (i)[(size_t) d] - mean[(size_t) d];
            v[(size_t) d] += e * e / (float) n;
        }
    for (auto& e : v) e = std::max (e, 1e-4f);
    gMean = mean;
    gVar = v;
    for (int k = 0; k < kComp; ++k)
    {
        w[(size_t) k] = 1.0f / kComp;
        mu[(size_t) k] = at ((int) (((int64_t) k * n + n / 2) / kComp));
        for (int d = 0; d < kDim; ++d) var[(size_t) k][(size_t) d] = 0.5f * v[(size_t) d];
    }
    recomputeConstants();
    hasModel = true;
    freshBuffer = false;
    passes = 0;
    passPos = 0;
    trimLL = -1e30f;
    stablePasses = 0;
    muSnap = mu;
    zCount = 0;
}

void VoiceCore::emStep() noexcept
{
    if (passPos == 0)
    {
        passSize = bufCount;
        aN.fill (0.0);
        for (auto& r : aX) r.fill (0.0);
        for (auto& r : aXX) r.fill (0.0);
        agX.fill (0.0);
        agXX.fill (0.0);
        agN = 0.0;
    }
    const int first = (bufHead - bufCount + kBufFrames) % kBufFrames;
    const int end = std::min (passSize, passPos + kPassChunk);
    float resp[kComp];
    for (int i = passPos; i < end; ++i)
    {
        const Vec& x = buf[(size_t) ((first + i) % kBufFrames)];
        const float ll = logLik (x, resp);
        passLL[(size_t) i] = ll;
        if (ll < trimLL) continue; // trimmed: fits worst (other voices, leftovers)
        agN += 1.0;
        for (int d = 0; d < kDim; ++d)
        {
            const double v = x[(size_t) d];
            agX[(size_t) d] += v;
            agXX[(size_t) d] += v * v;
        }
        for (int k = 0; k < kComp; ++k)
        {
            const double r = resp[k];
            if (r < 1e-6) continue;
            aN[(size_t) k] += r;
            auto& sx = aX[(size_t) k];
            auto& sxx = aXX[(size_t) k];
            for (int d = 0; d < kDim; ++d)
            {
                const double v = x[(size_t) d];
                sx[(size_t) d] += r * v;
                sxx[(size_t) d] += r * v * v;
            }
        }
    }
    passPos = end;
    if (passPos >= passSize)
    {
        finishPass();
        passPos = 0;
    }
}

void VoiceCore::finishPass() noexcept
{
    if (agN < 10.0) return;
    // new parameters
    for (int d = 0; d < kDim; ++d)
    {
        const double m = agX[(size_t) d] / agN;
        gMean[(size_t) d] = (float) m;
        gVar[(size_t) d] = (float) std::max (agXX[(size_t) d] / agN - m * m, 1e-4);
    }
    double total = 0.0;
    for (double nk : aN) total += nk;
    for (int k = 0; k < kComp; ++k)
    {
        const double nk = aN[(size_t) k];
        if (nk < 2.0)
        {
            // starved component: re-seed it on a frame the model explains worst among the kept ones
            int worst = 0;
            float worstLL = 1e30f;
            for (int i = 0; i < passSize; i += 7)
                if (passLL[(size_t) i] >= trimLL && passLL[(size_t) i] < worstLL) { worstLL = passLL[(size_t) i]; worst = i; }
            const int first = (bufHead - bufCount + kBufFrames) % kBufFrames;
            mu[(size_t) k] = buf[(size_t) ((first + worst) % kBufFrames)];
            for (int d = 0; d < kDim; ++d) var[(size_t) k][(size_t) d] = 0.5f * gVar[(size_t) d];
            w[(size_t) k] = 1.0f / kComp;
            continue;
        }
        w[(size_t) k] = (float) (nk / total);
        for (int d = 0; d < kDim; ++d)
        {
            const double m = aX[(size_t) k][(size_t) d] / nk;
            const double v = aXX[(size_t) k][(size_t) d] / nk - m * m;
            mu[(size_t) k][(size_t) d] = (float) m;
            var[(size_t) k][(size_t) d] = (float) std::max (v, 0.01 * gVar[(size_t) d] + 1e-4);
        }
    }
    float wsum = 0.0f;
    for (float v : w) wsum += v;
    for (float& v : w) v /= wsum;
    recomputeConstants();

    // trimming threshold for the next pass, and the spread of the user's own scores
    std::copy (passLL.begin(), passLL.begin() + passSize, scratch.begin());
    const int q = (int) (kTrimShare * (float) passSize);
    std::nth_element (scratch.begin(), scratch.begin() + q, scratch.begin() + passSize);
    const float newTrim = scratch[(size_t) q];
    double m = 0.0, m2 = 0.0;
    int cnt = 0;
    for (int i = 0; i < passSize; ++i)
        if (passLL[(size_t) i] >= newTrim) { m += passLL[(size_t) i]; m2 += (double) passLL[(size_t) i] * passLL[(size_t) i]; ++cnt; }
    if (cnt > 10 && passes == 0) // first pass: bootstrap; afterwards live (out-of-sample) frames set the spread
    {
        llMean = m / cnt;
        llVar = std::max (1e-3, m2 / cnt - llMean * llMean);
    }
    // spread of the gate's averages over the kept frames, in order
    auto avgStats = [&] (int len, double& meanOut, double& varOut)
    {
        double sum = 0.0, a = 0.0, a2 = 0.0;
        int c = 0, k = 0;
        std::array<float, kLong> h {};
        for (int i = 0; i < passSize; ++i)
        {
            if (passLL[(size_t) i] < newTrim) continue;
            const float z = (float) ((passLL[(size_t) i] - llMean) / std::sqrt (llVar));
            sum += z - h[(size_t) (k % len)];
            h[(size_t) (k % len)] = z;
            if (++k >= len)
            {
                const double v = sum / len;
                a += v;
                a2 += v * v;
                ++c;
            }
        }
        if (c > 10)
        {
            meanOut = a / c;
            varOut = std::max (1e-3, a2 / c - meanOut * meanOut);
        }
    };
    if (passes == 0)
    {
        avgStats (kLong, longMean, longVar);
        avgStats (kShort, shortMean, shortVar);
    }
    trimLL = newTrim;
    ++passes;

    // convergence: the mixture stopped moving
    double drift = 0.0;
    for (int k = 0; k < kComp; ++k)
    {
        double sd = 0.0;
        for (int d = 0; d < kDim; ++d)
            sd += std::abs (mu[(size_t) k][(size_t) d] - muSnap[(size_t) k][(size_t) d]) / std::sqrt (var[(size_t) k][(size_t) d]);
        drift += w[(size_t) k] * sd / kDim;
    }
    lastDrift = (float) drift;
    muSnap = mu;
    if (lastDrift < kConvDrift && learnedFrames >= kMinLearn) ++stablePasses;
    else stablePasses = 0;
    if (stablePasses >= kConvPasses)
    {
        converged = true;
        relearning = false;
        badShare = 0.0f;
    }
}

void VoiceCore::startRelearn() noexcept
{
    converged = false;
    relearning = true;
    freshBuffer = true; // the old model does not fit the user any more: new model from new voice
    ++relearnCount;
    bufHead = bufCount = 0;
    passPos = 0;
    passes = 0;
    learnedFrames = 0;
    stablePasses = 0;
    badShare = 0.0f;
    zCount = 0;
}

bool VoiceCore::usable() const noexcept
{
    if (! hasModel || freshBuffer) return false;
    return converged || (passes >= 2 && learnedFrames >= kUsableFrames);
}

float VoiceCore::getThreshold() const noexcept
{
    // in units of the spread of the ~0.25 s average on the user's own voice
    return -3.0f + 2.0f * std::clamp (settings.sensitivity, 0.0f, 1.0f);
}

void VoiceCore::updateGate (bool voiced) noexcept
{
    voicedNow = voiced;
    if (! usable())
    {
        gateClosed = false;
        gainTarget = 1.0f;
        return;
    }
    if (voiced)
    {
        silenceFrames = 0;
        // close on the long average (reliable), reopen on the short one (the user is never cut for long)
        if (! gateClosed && zCount >= kShort && score < getThreshold()) gateClosed = true;
        else if (gateClosed && shortScore > kReopen) gateClosed = false;
    }
    else if ((float) (++silenceFrames) * hopSec > kHoldSec)
    {
        zCount = 0; // a pause: the next voice is judged afresh, and the gate is open meanwhile
        score = shortScore = 0.0f;
        gateClosed = false;
    }
    gainTarget = gateClosed ? std::pow (10.0f, -std::max (0.0f, settings.reductionDb) / 20.0f) : 1.0f;
}

VoiceState VoiceCore::getState() const noexcept
{
    if (! settings.learn) return VoiceState::locked;
    if (relearning) return VoiceState::relearning;
    if (! hasModel) return VoiceState::empty;
    if (converged) return VoiceState::converged;
    return VoiceState::learning;
}

float VoiceCore::getProgress() const noexcept
{
    if (! hasModel || freshBuffer) return 0.2f * (float) bufCount / (float) kInitFrames;
    if (converged) return 1.0f;
    const float a = std::min (1.0f, (float) learnedFrames / (float) kMinLearn);
    return std::min (0.99f, 0.2f + 0.5f * a + 0.3f * (float) stablePasses / (float) kConvPasses);
}

float VoiceCore::getMatch() const noexcept
{
    return hasModel && ! freshBuffer ? 1.0f - badShare : 0.0f;
}

float VoiceCore::getGainDb() const noexcept
{
    return 20.0f * std::log10 (std::max (1e-6f, gain));
}

// ---------------------------------------------------------------- persistence
namespace
{
constexpr float kModelVersion = 3.0f;
constexpr size_t kModelSize = 3 + (size_t) VoiceCore::kComp * (1 + 2 * VoiceCore::kDim) // w, mu, var
                              + 2 * (size_t) VoiceCore::kDim                            // gMean, gVar
                              + 10;                                                     // llMean ... badShare
} // namespace

void VoiceCore::getModel (std::vector<float>& out) const
{
    out.clear();
    if (! hasModel || freshBuffer || passes == 0) return;
    out.reserve (kModelSize);
    out.push_back (kModelVersion);
    out.push_back ((float) kDim);
    out.push_back ((float) kComp);
    for (int k = 0; k < kComp; ++k)
    {
        out.push_back (w[(size_t) k]);
        for (float v : mu[(size_t) k]) out.push_back (v);
        for (float v : var[(size_t) k]) out.push_back (v);
    }
    for (float v : gMean) out.push_back (v);
    for (float v : gVar) out.push_back (v);
    out.push_back ((float) llMean);
    out.push_back ((float) llVar);
    out.push_back ((float) longMean);
    out.push_back ((float) longVar);
    out.push_back ((float) shortMean);
    out.push_back ((float) shortVar);
    out.push_back (converged ? 1.0f : 0.0f);
    out.push_back ((float) learnedFrames);
    out.push_back ((float) relearnCount);
    out.push_back (badShare);
}

bool VoiceCore::setModel (const float* p, size_t size) noexcept
{
    if (p == nullptr || size != kModelSize || p[0] != kModelVersion || p[1] != (float) kDim || p[2] != (float) kComp)
        return false;
    for (size_t i = 0; i < size; ++i)
        if (! std::isfinite (p[i])) return false;
    size_t i = 3;
    for (int k = 0; k < kComp; ++k)
    {
        w[(size_t) k] = p[i++];
        for (auto& v : mu[(size_t) k]) v = p[i++];
        for (auto& v : var[(size_t) k]) v = std::max (1e-6f, p[i++]);
    }
    for (auto& v : gMean) v = p[i++];
    for (auto& v : gVar) v = std::max (1e-6f, p[i++]);
    llMean = p[i++];
    llVar = std::max (1e-3f, p[i++]);
    longMean = p[i++];
    longVar = std::max (1e-3f, p[i++]);
    shortMean = p[i++];
    shortVar = std::max (1e-3f, p[i++]);
    converged = p[i++] > 0.5f;
    learnedFrames = (int64_t) p[i++];
    relearnCount = (int) p[i++];
    badShare = p[i++];
    recomputeConstants();
    hasModel = true;
    freshBuffer = false;
    relearning = false;
    passes = std::max (passes, 2);
    bufHead = bufCount = 0;
    passPos = 0;
    trimLL = -1e30f;
    stablePasses = 0;
    muSnap = mu;
    score = shortScore = 0.0f;
    zCount = zPos = 0;
    gateClosed = false;
    gainTarget = 1.0f;
    return true;
}
} // namespace ableaec

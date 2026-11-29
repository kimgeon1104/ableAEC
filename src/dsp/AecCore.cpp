#include "AecCore.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>

#if defined(_MSC_VER)
 #define AEC_RESTRICT __restrict
#else
 #define AEC_RESTRICT __restrict__
#endif

namespace ableaec
{
namespace
{
constexpr float kRefActiveThreshold = 1.0e-8f; // mean square, ~ -80 dBFS
constexpr float kMinLeak = 0.005f;
constexpr float kEps = 1.0e-10f;

// Kalman filter tuning. Per-hop constants are specified for a 512-sample hop at 48 kHz (~10.7 ms)
// and rescaled to the actual hop duration in processBlock().
constexpr double kKalmanA = 0.999;          // state transition per reference hop (echo-path drift)
constexpr float kKalmanQ = 1.0e-8f;         // process-noise floor (keeps the filter able to track)
constexpr float kKalmanP0 = 1.0f;           // initial state uncertainty
constexpr float kPathChangeLeak = 0.5f;     // leakage above which the echo path is assumed to have changed
constexpr double kPathChangeInflate = 1.5;  // growth of the state uncertainty per reference hop after a path change
constexpr float kPathChangeMinEcho = 0.05f; // ... only while the filter predicts a real echo (>= -13 dB of the mic)
constexpr double kPromoteSignificance = 4.0; // background must beat the foreground by ~2 sigma ...
constexpr double kPromoteMinGain = 0.9;      // ... and by at least ~0.5 dB

// Delay-jump tracker
constexpr double kDlyWindowSec = 0.15;    // analysis window (mic and echo estimate)
constexpr double kDlyMaxLagSec = 0.03;    // largest jump that is followed (+-30 ms)
constexpr float kDlyMinEchoRatio = 0.1f;  // echo estimate must be >= -10 dB of the mic in the window
constexpr float kDlyMinCorr = 0.3f;       // normalised correlation at the new lag ...
constexpr float kDlyMinCorrGain = 0.02f;  // ... and how much better it must be than at the current alignment
constexpr float kDlyMinPhatRatio = 1.5f;  // GCC-PHAT peak vs its value at the current alignment
constexpr float kPauseBelowPeak = 1.0e-3f; // reference 30 dB below its recent level = far end paused
constexpr double kPauseMinSec = 0.2;       // pause long enough for a playback stream to restart
constexpr double kOnsetWindowSec = 0.6;    // a jump found within this time after an onset undoes the adaptation since the onset

template <typename T>
void zero (std::vector<T>& v) { std::fill (v.begin(), v.end(), T {}); }

float energy (const float* x, int n) noexcept
{
    float s = 0.0f;
    for (int i = 0; i < n; ++i) s += x[i] * x[i];
    return s;
}

int pow2Near (double target)
{
    int b = 64;
    while (b * 2 <= (int) (target * 1.25)) b *= 2;
    return b;
}

bool allZero (const float* x, int n) noexcept
{
    for (int i = 0; i < n; ++i)
        if (x[i] != 0.0f) return false;
    return true;
}

// interleaved complex <-> split real / imaginary arrays
void deinterleave (const cpx* s, float* AEC_RESTRICT re, float* AEC_RESTRICT im, int n) noexcept
{
    const float* AEC_RESTRICT f = reinterpret_cast<const float*> (s);
    for (int k = 0; k < n; ++k)
    {
        re[k] = f[2 * k];
        im[k] = f[2 * k + 1];
    }
}

void interleave (const float* AEC_RESTRICT re, const float* AEC_RESTRICT im, cpx* s, int n) noexcept
{
    float* AEC_RESTRICT f = reinterpret_cast<float*> (s);
    for (int k = 0; k < n; ++k)
    {
        f[2 * k] = re[k];
        f[2 * k + 1] = im[k];
    }
}

// --- per-bin kernels (separate functions with restrict-qualified parameters so that they vectorise)

// acc += W * X (complex, split arrays)
void macKernel (int n, const float* AEC_RESTRICT xr, const float* AEC_RESTRICT xi,
                const float* AEC_RESTRICT wr, const float* AEC_RESTRICT wi,
                float* AEC_RESTRICT ar, float* AEC_RESTRICT ai) noexcept
{
    for (int k = 0; k < n; ++k)
    {
        const float a = xr[k], b = xi[k];
        ar[k] += wr[k] * a - wi[k] * b;
        ai[k] += wr[k] * b + wi[k] * a;
    }
}

// foreground and background at once (X is loaded once)
void macKernel2 (int n, const float* AEC_RESTRICT xr, const float* AEC_RESTRICT xi,
                 const float* AEC_RESTRICT wr, const float* AEC_RESTRICT wi,
                 const float* AEC_RESTRICT vr, const float* AEC_RESTRICT vi,
                 float* AEC_RESTRICT ar, float* AEC_RESTRICT ai,
                 float* AEC_RESTRICT br, float* AEC_RESTRICT bi) noexcept
{
    for (int k = 0; k < n; ++k)
    {
        const float a = xr[k], b = xi[k];
        ar[k] += wr[k] * a - wi[k] * b;
        ai[k] += wr[k] * b + wi[k] * a;
        br[k] += vr[k] * a - vi[k] * b;
        bi[k] += vr[k] * b + vi[k] * a;
    }
}

void norm2Kernel (int n, const float* AEC_RESTRICT re, const float* AEC_RESTRICT im, float* AEC_RESTRICT out) noexcept
{
    for (int k = 0; k < n; ++k) out[k] = re[k] * re[k] + im[k] * im[k];
}

// den += Pc |X|^2, optionally re-opening Pc first (echo-path change)
void denKernel (int n, float* AEC_RESTRICT pc, const float* AEC_RESTRICT x2, float* AEC_RESTRICT den,
                bool inflate, float infl, float p0) noexcept
{
    if (inflate)
        for (int k = 0; k < n; ++k)
        {
            const float v = std::min (p0, pc[k] * infl + 1.0e-6f);
            pc[k] = v;
            den[k] += v * x2[k];
        }
    else
        for (int k = 0; k < n; ++k) den[k] += pc[k] * x2[k];
}

// GCC-PHAT weighting: a := a conj(b) / |a conj(b)| (interleaved complex)
void phatKernel (int n, float* AEC_RESTRICT a, const float* AEC_RESTRICT b) noexcept
{
    for (int k = 0; k < n; ++k)
    {
        const float ar = a[2 * k], ai = a[2 * k + 1], br = b[2 * k], bi = b[2 * k + 1];
        const float gr = ar * br + ai * bi;
        const float gi = ai * br - ar * bi;
        const double mag = std::sqrt ((double) gr * gr + (double) gi * gi);
        const double inv = mag > 1.0e-20 ? 1.0 / mag : 0.0;
        a[2 * k] = (float) (gr * inv);
        a[2 * k + 1] = (float) (gi * inv);
    }
}

// Kalman update of one (channel, partition): W += 2 mu Pc / den conj(X) E, then the Pc recursion
void kalmanKernel (int n, const float* AEC_RESTRICT xr, const float* AEC_RESTRICT xi, const float* AEC_RESTRICT x2,
                   const float* AEC_RESTRICT er, const float* AEC_RESTRICT ei, const float* AEC_RESTRICT den,
                   float* AEC_RESTRICT wr, float* AEC_RESTRICT wi, float* AEC_RESTRICT pc,
                   float gainScale, float obsFrac, float a2, float q) noexcept
{
    for (int k = 0; k < n; ++k)
    {
        const float p = pc[k];
        const float g = p * den[k];              // Kalman gain / conj(X)
        const float s = gainScale * g;
        const float nr = wr[k] + (xr[k] * er[k] + xi[k] * ei[k]) * s;
        const float ni = wi[k] + (xr[k] * ei[k] - xi[k] * er[k]) * s;
        wr[k] = nr;
        wi[k] = ni;
        const float shrink = std::max (0.0f, 1.0f - obsFrac * g * x2[k]);
        pc[k] = a2 * shrink * p + (1.0f - a2) * (nr * nr + ni * ni) + q;
    }
}
} // namespace

int AecCore::blockSizeFor (double sampleRate, bool lowLatency) noexcept
{
    return pow2Near ((lowLatency ? 256.0 : 512.0) * sampleRate / 48000.0);
}

int AecCore::partitionSizeFor (double sampleRate, bool lowLatency) noexcept
{
    (void) lowLatency; // both modes use ~43 ms partitions (frequency resolution ~23 Hz)
    return pow2Near (2048.0 * sampleRate / 48000.0);
}

void AecCore::prepare (double sampleRate, float maxFilterLengthMs, int blockSize, int numRefs, int partitionSize)
{
    stage = Stage::idle; // drop unfinished work of the previous configuration
    shiftPending = realignPending = false;
    sr = sampleRate > 0.0 ? sampleRate : 48000.0;
    B = std::max (32, blockSize);
    L = std::max (B, partitionSize > 0 ? partitionSize : B);
    O = L / B;
    N = 2 * L;
    K = L + 1;
    C = std::clamp (numRefs, 1, kMaxRefs);
    Ca = C;
    Pmax = std::max (1, (int) std::ceil (maxFilterLengthMs * 0.001 * sr / L));
    R = (Pmax - 1) * O + 1;

    Ks = (K + 7) & ~7;

    // per-hop constants: time constants are tuned for a 512-sample hop at 48 kHz
    hopScale = (double) B * 48000.0 / (512.0 * sr);
    hopsPerDecision = std::max (1, (int) std::lround (1.0 / hopScale));
    cGuard = 1.0 - std::pow (0.75, hopScale);
    cLeakF = (float) (1.0 - std::pow (0.95, hopScale));
    cLeak = 1.0 - std::pow (0.95, hopScale);
    cMeter = 1.0 - std::pow (0.97, hopScale);
    cA2 = (float) std::pow (kKalmanA, 2.0 * hopScale);
    cQ = kKalmanQ * (float) hopScale;
    cInflate = (float) std::pow (kPathChangeInflate, hopScale);
    cPsi = (float) std::pow (0.5, hopScale);
    cRefDecay = std::pow (0.1, (B / sr) / 10.0);

    fft.prepare (N);
    X.assign ((size_t) C * (size_t) R * 2 * (size_t) Ks, 0.0f);
    X2.assign ((size_t) C * (size_t) R * (size_t) Ks, 0.0f);
    const size_t wsize = (size_t) C * (size_t) Pmax * 2 * (size_t) Ks;
    const size_t psize = (size_t) C * (size_t) Pmax * (size_t) Ks;
    Wfg.assign (wsize, 0.0f);
    Wbg.assign (wsize, 0.0f);
    Pcov.assign (psize, kKalmanP0);
    refHist.assign ((size_t) C * (size_t) N, 0.0f);
    frame.assign ((size_t) N, 0.0f);
    for (auto* v : { &yF, &yB, &eF, &eB, &micCopy, &scratch, &prevMic, &prevY }) v->assign ((size_t) B, 0.0f);
    for (auto* v : { &spec, &EF, &EB, &YF }) v->assign ((size_t) K, cpx {});
    for (auto* v : { &accF, &accB, &ebS }) v->assign (2 * (size_t) Ks, 0.0f);
    for (auto* v : { &kalDen, &psiS, &meanE, &meanY }) v->assign ((size_t) K, 0.0f);

    Nr = 2 * B;
    Kr = B + 1;
    fftRes.prepare (Nr);
    window.resize ((size_t) Nr);
    for (int i = 0; i < Nr; ++i) // periodic sqrt-Hann -> perfect reconstruction at 50 % overlap
        window[(size_t) i] = (float) std::sqrt (0.5 - 0.5 * std::cos (2.0 * 3.14159265358979323846 * i / Nr));
    for (auto* v : { &resE, &resY, &ola, &resFrame }) v->assign ((size_t) Nr, 0.0f);
    RE.assign ((size_t) Kr, cpx {});
    RY.assign ((size_t) Kr, cpx {});
    gain.assign ((size_t) Kr, 1.0f);

    Md = 1;
    while (Md < (int) (kDlyWindowSec * sr)) Md *= 2;
    Nd = 2 * Md;
    maxLag = std::min (Md / 2, (int) std::lround (kDlyMaxLagSec * sr));
    fftDly.prepare (Nd);
    dlyWork = (float) ((Nd * std::log2 ((double) Nd)) / (N * std::log2 ((double) N))) + 0.3f;
    dlyMic.assign ((size_t) Md, 0.0f);
    dlyY.assign ((size_t) Md, 0.0f);
    dlyLinM.assign ((size_t) Md, 0.0f);
    dlyLinY.assign ((size_t) Md, 0.0f);
    dlyFrame.assign ((size_t) Nd, 0.0f);
    DM.assign ((size_t) Md + 1, cpx {});
    DY.assign ((size_t) Md + 1, cpx {});
    shiftBuf.assign ((size_t) (Pmax + 1) * (size_t) L, 0.0f);
    ckWfg.assign (wsize, 0.0f);
    ckWbg.assign (wsize, 0.0f);
    ckPc.assign (psize, kKalmanP0);
    estOrder.assign ((size_t) C * (size_t) Pmax, EstBlock {});

    P = 1;
    applyFilterLength (settings.autoTune ? autoFilterMs : settings.filterLengthMs);
    reset();
}

void AecCore::reset()
{
    finishBlock();
    zero (X);
    zero (X2);
    zeroHops = 0;
    zero (refHist);
    zero (resE);
    zero (resY);
    zero (ola);
    zero (prevMic);
    zero (prevY);
    zero (dlyMic);
    zero (dlyY);
    dlyPos = dlyFill = dlyCounter = 0;
    dlyStage = 0;
    lagVote = lagVotes = 0;
    realignCount = 0;
    refLevel = 0.0;
    pauseSec = sinceOnsetSec = 0.0;
    haveCheckpoint = false;
    std::fill (gain.begin(), gain.end(), 1.0f);
    xHead = 0;
    resetFilter();
}

void AecCore::resetFilter() noexcept
{
    finishBlock(); // (no-op when called from inside beginBlock)
    zero (Wfg);
    zero (Wbg);
    fgDirty = true;
    std::fill (Pcov.begin(), Pcov.end(), kKalmanP0);
    zero (psiS);
    zero (meanE);
    zero (meanY);
    pey = 0.0;
    pyy = 1.0;
    leak = 1.0f;
    sFF = sDD = 0.0;
    davg1 = davg2 = dvar1 = dvar2 = 0.0;
    accSf = accSb = accDbf = 0.0;
    accCount = 0;
    micPowS = errPowS = 1e-9;
    erleDb = 0.0f;
    echoDelayMs = 0.0f;
    erlePeak = 0.0;
    echoRatioS = 0.0;
    activeSeconds = 0.0;
    echoPresent = false;
    growVotes = shrinkVotes = 0;
    haveCheckpoint = false; // never bring back a filter from before the reset
    lagVotes = 0;
    dlyStage = 0;           // drop a delay-jump check that refers to the old filter
    estCursor = 0;
    estCount = 0;
    estBestTap = -1;
    estBestKey = 1 << 30;
    estPeak = 0.0f;
}

void AecCore::setActiveRefs (int n) noexcept
{
    n = std::clamp (n, 1, C);
    if (n == Ca) return;
    finishBlock();
    Ca = n;
    zero (X);
    zero (X2);
    zeroHops = 0;
    zero (refHist);
    resetFilter();
}

void AecCore::setSettings (const AecSettings& s) noexcept
{
    const bool same = s.filterLengthMs == settings.filterLengthMs && s.stepSize == settings.stepSize
                      && s.resAmount == settings.resAmount && s.resFloorDb == settings.resFloorDb
                      && s.freeze == settings.freeze && s.autoTune == settings.autoTune && s.mode == settings.mode;
    if (same) return; // (called for every host block by the plugin)
    finishBlock();    // settings take effect from the next hop on
    if (s.autoTune && ! settings.autoTune) // entering auto: start from the user's values
    {
        autoFilterMs = s.filterLengthMs;
        autoRes = s.resAmount;
        autoFloorDb = s.resFloorDb;
        growVotes = shrinkVotes = 0;
    }
    settings = s;
    applyFilterLength (s.autoTune ? autoFilterMs : s.filterLengthMs);
}

void AecCore::applyFilterLength (float ms) noexcept
{
    const int newP = std::clamp ((int) std::ceil (ms * 0.001 * sr / L), 1, Pmax);
    if (newP < P) // discard taps that are no longer used
        for (int c = 0; c < C; ++c)
            for (int p = newP; p < P; ++p)
            {
                std::fill (Wf (c, p), Wf (c, p) + 2 * Ks, 0.0f);
                std::fill (Wb (c, p), Wb (c, p) + 2 * Ks, 0.0f);
                std::fill (Pc (c, p), Pc (c, p) + Ks, kKalmanP0);
            }
    if (newP != P) fgDirty = true;
    P = newP;
    constrainIdx %= P;
}

void AecCore::toSpec (const float* planar) noexcept { interleave (planar, planar + Ks, spec.data(), K); }
void AecCore::fromSpec (float* planar) noexcept { deinterleave (spec.data(), planar, planar + Ks, K); }

// Copies the active partitions (channels < Ca, partitions < parts) of a per-(channel, partition) array.
void AecCore::copyActive (const std::vector<float>& src, std::vector<float>& dst, size_t perPartition, int parts) noexcept
{
    for (int c = 0; c < Ca; ++c)
    {
        const size_t o = (size_t) c * (size_t) Pmax * perPartition;
        std::memcpy (dst.data() + o, src.data() + o, sizeof (float) * perPartition * (size_t) parts);
    }
}

// Foreground (and optionally background) echo estimates in one pass over the reference spectra.
void AecCore::filterOutputs (bool withBackground) noexcept
{
    float* AEC_RESTRICT fr = accF.data();
    float* AEC_RESTRICT fi = accF.data() + Ks;
    float* AEC_RESTRICT br = accB.data();
    float* AEC_RESTRICT bi = accB.data() + Ks;
    std::fill (accF.begin(), accF.end(), 0.0f);
    if (withBackground) std::fill (accB.begin(), accB.end(), 0.0f);
    for (int c = 0; c < Ca; ++c)
        for (int p = 0; p < P; ++p)
        {
            const float* xr = Xp (c, p);
            const float* wr = Wf (c, p);
            if (withBackground)
            {
                const float* vr = Wb (c, p);
                macKernel2 (K, xr, xr + Ks, wr, wr + Ks, vr, vr + Ks, fr, fi, br, bi);
            }
            else
                macKernel (K, xr, xr + Ks, wr, wr + Ks, fr, fi);
        }
    // newest B of the L valid output samples
    interleave (fr, fi, spec.data(), K);
    fft.inverse (spec.data(), frame.data());
    std::copy (frame.end() - B, frame.end(), yF.begin());
    if (withBackground)
    {
        interleave (br, bi, spec.data(), K);
        fft.inverse (spec.data(), frame.data());
        std::copy (frame.end() - B, frame.end(), yB.begin());
    }
}

void AecCore::processBlock (const float* const* refs, const float* mic, float* out) noexcept
{
    beginBlock (refs, mic, out);
    finishBlock();
}

void AecCore::finishBlock() noexcept
{
    while (continueBlock()) {}
}

// Output-critical part of a hop: reference spectra, both filters, two-path control, leakage, residual
// suppression. Everything that only prepares the next hop (Kalman update, constraint, delay-jump
// tracker, delay meter, auto filter length) is left to continueBlock(), in the original order.
void AecCore::beginBlock (const float* const* refs, const float* mic, float* out) noexcept
{
    finishBlock(); // the previous hop must be complete

    float* curMic = micCopy.data(); // `out` may alias `mic`
    std::copy (mic, mic + B, curMic);

    // ---------------------------------------------------------------- 1. reference spectra
    xHead = (xHead - 1 + R) % R; // newest spectrum lives at hop 0
    bool zeroIn = true;
    for (int c = 0; c < Ca; ++c) zeroIn = zeroIn && allZero (refs[c], B);
    zeroHops = zeroIn ? std::min (zeroHops + 1, 1 << 30) : 0;
    const bool histZero = zeroHops >= N / B;                    // the newest N reference samples are all zero
    const bool filterZero = zeroHops >= N / B + (P - 1) * O;   // ... and so is every spectrum the filters use
    float sx = 0.0f;
    for (int c = 0; c < Ca; ++c)
    {
        float* hist = refHist.data() + (size_t) c * (size_t) N;
        std::copy (hist + B, hist + N, hist); // slide by one hop
        std::copy (refs[c], refs[c] + B, hist + N - B);
        float* xr = Xp (c, 0);
        float* x2 = X2p (c, 0);
        if (histZero) // spectrum of silence: skip the FFT
        {
            std::fill (xr, xr + 2 * Ks, 0.0f);
            std::fill (x2, x2 + Ks, 0.0f);
        }
        else
        {
            fft.forward (hist, spec.data());
            fromSpec (xr);
            norm2Kernel (K, xr, xr + Ks, x2);
        }
        sx += energy (refs[c], B);
    }
    refActive = sx / (float) (B * Ca) > kRefActiveThreshold;
    detectOnset (sx / (float) (B * Ca));

    // The background filter, its error spectrum and the leakage spectra are only used while the
    // reference is active (and, for the background, while adapting).
    const bool adapt = refActive && ! settings.freeze;

    // ---------------------------------------------------------------- 2. both filters
    if (filterZero)
    {
        std::fill (yF.begin(), yF.end(), 0.0f);
        std::fill (yB.begin(), yB.end(), 0.0f);
    }
    else
        filterOutputs (adapt);
    for (int i = 0; i < B; ++i) eF[(size_t) i] = curMic[i] - yF[(size_t) i];
    if (adapt)
        for (int i = 0; i < B; ++i) eB[(size_t) i] = curMic[i] - yB[(size_t) i];
    const float sd = energy (curMic, B);
    float sf = energy (eF.data(), B);
    ebIsEf = false; // eB == eF after a promotion / background reset: share the spectrum

    // ---------------------------------------------------------------- 3. two-path control
    // Statistical foreground/background decision (as in Speex mdf.c): an improvement of the background
    // filter only counts when it is large compared with what near-end sound could cause by chance,
    // which scales with the energy of the difference between the two echo estimates (Dbf).
    if (adapt)
    {
        const float sb = energy (eB.data(), B);
        double dbf = 0.0;
        for (int i = 0; i < B; ++i)
        {
            const double d = (double) yF[(size_t) i] - yB[(size_t) i];
            dbf += d * d;
        }
        // Accumulate over ~10.7 ms regardless of the hop size so that short hops do not get more
        // chances to pass the test by luck.
        accSf += sf;
        accSb += sb;
        accDbf += dbf;
        if (++accCount >= hopsPerDecision)
        {
            const double Sf = accSf, Sb = accSb, Dbf = accDbf + 1.0e-9 * B * accCount;
            accSf = accSb = accDbf = 0.0;
            accCount = 0;

            const double diff = Sf - Sb; // > 0: background better
            davg1 = 0.6 * davg1 + 0.4 * diff;
            davg2 = 0.85 * davg2 + 0.15 * diff;
            dvar1 = 0.36 * dvar1 + 0.16 * Sf * Dbf;
            dvar2 = 0.7225 * dvar2 + 0.0225 * Sf * Dbf;

            // Strict: with no (or very weak) echo the background can only "improve" by chasing the
            // performer's voice by chance; promoting that would carve pieces out of the vocal.
            const double sig = kPromoteSignificance;
            const bool promote = Sb < kPromoteMinGain * Sf
                                 && (diff * std::abs (diff) > sig * Sf * Dbf
                                     || davg1 * std::abs (davg1) > sig * 0.5 * dvar1
                                     || davg2 * std::abs (davg2) > sig * 0.25 * dvar2);
            if (promote)
            {
                copyActive (Wbg, Wfg, 2 * (size_t) Ks, P);
                fgDirty = true;
                std::copy (yB.begin(), yB.end(), yF.begin());
                std::copy (eB.begin(), eB.end(), eF.begin());
                sf = sb;
                davg1 = davg2 = dvar1 = dvar2 = 0.0;
                ebIsEf = true;
            }
            else
            {
                constexpr double backtrack = 64.0; // lenient: Kalman steps can briefly raise the error while learning fast
                const bool resetBg = -diff * std::abs (diff) > backtrack * Sf * Dbf
                                     || -davg1 * std::abs (davg1) > backtrack * dvar1
                                     || -davg2 * std::abs (davg2) > backtrack * dvar2;
                if (resetBg) // background disturbed (typically by double-talk): restart from foreground
                {
                    copyActive (Wfg, Wbg, 2 * (size_t) Ks, P);
                    std::copy (eF.begin(), eF.end(), eB.begin());
                    davg1 = davg2 = dvar1 = dvar2 = 0.0;
                    ebIsEf = true;
                }
            }
        }

        // foreground divergence guard (should never trigger in normal operation)
        const double a = cGuard;
        sFF = (1.0 - a) * sFF + a * sf;
        sDD = (1.0 - a) * sDD + a * sd;
        if (sFF > 8.0 * sDD + 1.0e-6 * B)
        {
            resetFilter();
            std::fill (yF.begin(), yF.end(), 0.0f);
            std::copy (curMic, curMic + B, eF.begin());
            std::copy (curMic, curMic + B, eB.begin());
            sf = sd;
            ebIsEf = true;
        }
    }

    // ---------------------------------------------------------------- 4. spectra (error in the newest B of N)
    if (refActive)
    {
        std::fill (frame.begin(), frame.end() - B, 0.0f);
        std::copy (eF.begin(), eF.end(), frame.end() - B);
        fft.forward (frame.data(), EF.data());
        std::copy (yF.begin(), yF.end(), frame.end() - B);
        fft.forward (frame.data(), YF.data());

        // ------------------------------------------------------------ 5. leakage + meters (foreground)
        double peyInst = 0.0, pyyInst = 0.0;
        const float am = cLeakF;
        for (int k = 0; k < K; ++k)
        {
            const float e2 = norm2 (EF[(size_t) k]);
            const float y2 = norm2 (YF[(size_t) k]);
            meanE[(size_t) k] += am * (e2 - meanE[(size_t) k]);
            meanY[(size_t) k] += am * (y2 - meanY[(size_t) k]);
            const double de = e2 - meanE[(size_t) k];
            const double dy = y2 - meanY[(size_t) k];
            peyInst += de * dy;
            pyyInst += dy * dy;
        }
        const double a = cLeak;
        pey = (1.0 - a) * pey + a * peyInst;
        pyy = (1.0 - a) * pyy + a * pyyInst;
        leak = (float) std::clamp (pyy > 1e-20 ? pey / pyy : 1.0, (double) kMinLeak, 1.0);

        const double am2 = cMeter;
        micPowS = (1.0 - am2) * micPowS + am2 * sd;
        errPowS = (1.0 - am2) * errPowS + am2 * sf;
        erleDb = (float) (10.0 * std::log10 ((micPowS + 1e-12) / (errPowS + 1e-12)));
    }

    // ---------------------------------------------------------------- 6. plan the deferred work
    hopAdapt = adapt;
    hopTrack = ! settings.freeze;
    hopMicEnergy = sd;
    hopAutoLength = settings.autoTune && autoTuneStep (sd);
    stage = nextStage (Stage::idle);
    stageSub = 0;

    // ---------------------------------------------------------------- 7. output
    switch (settings.mode)
    {
        case OutputMode::Clean:
            residualSuppress (eF.data(), yF.data(), out, getEffectiveResAmount() <= 0.0f);
            break;
        case OutputMode::LinearOnly:
            residualSuppress (eF.data(), yF.data(), out, true);
            break;
        case OutputMode::EchoEstimate:
        case OutputMode::RawMic:
        {
            // keep the suppressor state running so that switching modes is seamless
            residualSuppress (eF.data(), yF.data(), scratch.data(), true);
            const auto& src = settings.mode == OutputMode::RawMic ? prevMic : prevY;
            std::copy (src.begin(), src.end(), out);
            break;
        }
    }
    std::copy (yF.begin(), yF.end(), prevY.begin());
    std::copy (curMic, curMic + B, prevMic.begin());
}

// The deferred part of a hop, in steps of about one or two FFTs:
//   track, trackCheck   delay-jump tracker: ring buffers, GCC-PHAT check (3 FFTs) and decision
//   kalmanPrep/Update   background filter adaptation
//   constrain           gradient constraint, 2 partitions per channel
//   realign, shift      apply a confirmed delay jump: checkpoint restore, filter shift (1 FFT per step)
//   delayEstimate       echo delay meter
//   autoLength          auto mode: filter length
// The tracker check only reads the mic, the echo estimate and its own state, so it can run before the
// adaptation (and its decision is known early); everything that changes the filters runs in the
// original order (Kalman update, constraint, realignment), so the result is identical to the
// original single-pass hop.
AecCore::Stage AecCore::nextStage (Stage s) const noexcept
{
    switch (s)
    {
        case Stage::idle:          return hopTrack ? Stage::track : nextStage (Stage::trackCheck);
        case Stage::track:         return dlyStage != 0 ? Stage::trackCheck : nextStage (Stage::trackCheck);
        case Stage::trackCheck:    return hopAdapt ? Stage::kalmanPrep : nextStage (Stage::constrain);
        case Stage::kalmanPrep:    return Stage::kalmanUpdate;
        case Stage::kalmanUpdate:  return Stage::constrain;
        case Stage::constrain:     return realignPending ? Stage::realign : Stage::delayEstimate;
        case Stage::realign:       return Stage::shift;
        case Stage::shift:         return Stage::delayEstimate;
        case Stage::delayEstimate: return hopAutoLength ? Stage::autoLength : Stage::idle;
        case Stage::autoLength:    return Stage::idle;
    }
    return Stage::idle;
}

// One step of the deferred part of the hop. Returns true while more remains.
bool AecCore::continueBlock() noexcept
{
    switch (stage)
    {
        case Stage::idle:
            return false;
        case Stage::track:
            trackDelayJump (micCopy.data(), yF.data()); // may start a check (the first of its three FFTs)
            stage = nextStage (stage);
            break;
        case Stage::trackCheck: // the rest of the check, always within the hop (deciding later costs ERLE)
            delayCheckStep();
            if (dlyStage == 0) stage = nextStage (stage);
            break;
        case Stage::kalmanPrep:
            kalmanPrep();
            stage = nextStage (stage);
            break;
        case Stage::kalmanUpdate:
            kalmanUpdate();
            stage = nextStage (stage);
            stageSub = 0;
            break;
        case Stage::constrain:
            // gradient constraint (time-domain causality), round-robin, 2 partitions per hop, every channel
            constrainPartition (stageSub % Ca, constrainIdx);
            if (++stageSub % Ca == 0) constrainIdx = (constrainIdx + 1) % P;
            if (stageSub >= 2 * Ca) stage = nextStage (stage);
            break;
        case Stage::realign:
            applyRealign();
            stage = nextStage (stage);
            break;
        case Stage::shift:
            if (! shiftStep()) stage = nextStage (stage);
            break;
        case Stage::delayEstimate:
            delayEstimateStep();
            stage = nextStage (stage);
            break;
        case Stage::autoLength:
            autoTuneLength();
            stage = nextStage (stage);
            break;
    }
    return stage != Stage::idle;
}

// Approximate cost of the steps, in units of one filter FFT (size N), for scheduling them.
float AecCore::stageWork (Stage s, bool current) const noexcept
{
    const float cp = (float) (Ca * P);
    switch (s)
    {
        case Stage::idle:          return 0.0f;
        case Stage::track:         return 0.1f + (delayCheckDue() ? dlyWork : 0.0f);
        case Stage::trackCheck:    return current ? dlyWork : 0.0f;
        case Stage::kalmanPrep:    return 1.0f + 0.015f * cp;
        case Stage::kalmanUpdate:  return 0.07f * cp;
        case Stage::constrain:     return 2.1f;
        case Stage::realign:       return 0.3f;
        case Stage::shift:         return 1.0f;
        case Stage::delayEstimate: return estSkip && blockCounter > 0 ? 0.05f : 1.0f;
        case Stage::autoLength:    return 0.2f;
    }
    return 0.0f;
}

// Work left in this hop (a delay-jump realignment is only counted once it has been decided).
float AecCore::getDeferredWork() const noexcept
{
    float w = 0.0f;
    Stage s = stage;
    switch (stage) // the current, possibly partly done stage
    {
        case Stage::idle:       return 0.0f;
        case Stage::track:      w += stageWork (Stage::track, true) + (delayCheckDue() ? 2.0f * dlyWork : 0.0f);
                                s = nextStage (Stage::trackCheck); break;
        case Stage::trackCheck: w += (dlyStage == 1 ? 2.0f : 1.0f) * dlyWork;  s = nextStage (Stage::trackCheck); break;
        case Stage::constrain:  w += (float) (2 * Ca - stageSub) * 2.1f;      s = nextStage (Stage::constrain); break;
        case Stage::shift:      w += (float) shiftStepsLeft();                s = nextStage (Stage::shift); break;
        case Stage::kalmanPrep:
        case Stage::kalmanUpdate:
        case Stage::realign:
        case Stage::delayEstimate:
        case Stage::autoLength: break;
    }
    for (; s != Stage::idle; s = nextStage (s))
    {
        if (s == Stage::constrain) w += (float) (2 * Ca) * stageWork (s, false);
        else if (s == Stage::realign) w += stageWork (s, false) + (float) (2 * Ca * 2 * P); // with the shift that follows
        else if (s != Stage::shift) w += stageWork (s, false);
    }
    return w;
}

bool AecCore::continueBlock (float maxWork) noexcept
{
    float done = 0.0f;
    while (stage != Stage::idle)
    {
        const float w = stageWork (stage, true);
        if (done > 0.0f && done + w > maxWork) break;
        continueBlock();
        done += w;
    }
    return stage != Stage::idle;
}

void AecCore::kalmanPrep() noexcept
{
    // error spectrum of the background filter (newest B of N)
    if (ebIsEf)
        std::copy (EF.begin(), EF.end(), EB.begin());
    else
    {
        std::fill (frame.begin(), frame.end() - B, 0.0f);
        std::copy (eB.begin(), eB.end(), frame.end() - B);
        fft.forward (frame.data(), EB.data());
    }

    // Diagonalised frequency-domain Kalman filter (Kuech, Mabande & Enzner 2014) for the GMDF.
    // The observation is the newest B of N samples, hence the B/N and N/B factors.
    // Every (channel, partition, bin) keeps its own state uncertainty Pc: bins that have never been
    // excited (e.g. a new chord in the backing track) learn at full speed as soon as they appear,
    // while near-end sound (raising the observation noise psiS) automatically slows adaptation.
    const float psiScale = (float) N / (float) B; // N/B

    // Echo-path change (mic / speaker moved): the error is still strongly correlated with the echo
    // estimate, unlike near-end singing. Re-open the state uncertainty so the filter re-learns fast.
    // The leakage estimate is meaningless while the echo estimate is ~0 (no echo reaches the mic),
    // so this only applies when the foreground predicts a real echo.
    // (Only the active partitions are touched: the others stay at kKalmanP0, which the inflation
    // would leave unchanged.)
    const bool inflate = leak > kPathChangeLeak && energy (yF.data(), B) > kPathChangeMinEcho * hopMicEnergy;

    const float ap = cPsi;
    float* AEC_RESTRICT den = kalDen.data();
    float* AEC_RESTRICT ps = psiS.data();
    for (int k = 0; k < K; ++k)
    {
        ps[k] = ap * ps[k] + (1.0f - ap) * norm2 (EB[(size_t) k]);
        den[k] = 0.0f;
    }
    deinterleave (EB.data(), ebS.data(), ebS.data() + Ks, K);
    for (int c = 0; c < Ca; ++c)
        for (int p = 0; p < P; ++p)
            denKernel (K, Pc (c, p), X2p (c, p), den, inflate, cInflate, kKalmanP0);
    const float delta = (float) N * 1.0e-9f;
    for (int k = 0; k < K; ++k) // kalDen := 1 / (sum Pc|X|^2 + psi)
        den[k] = 1.0f / (den[k] + psiScale * ps[k] + delta);
}

void AecCore::kalmanUpdate() noexcept
{
    const float gainScale = 2.0f * settings.stepSize; // default 0.5 -> 1
    const float obsFrac = (float) B / (float) N;      // B/N
    const float* er = ebS.data();
    const float* ei = ebS.data() + Ks;
    for (int c = 0; c < Ca; ++c)
        for (int p = 0; p < P; ++p)
        {
            const float* xr = Xp (c, p);
            float* wr = Wb (c, p);
            kalmanKernel (K, xr, xr + Ks, X2p (c, p), er, ei, kalDen.data(), wr, wr + Ks, Pc (c, p),
                          gainScale, obsFrac, cA2, cQ);
        }
}

// Where the learned echo tail meets the filter's estimation-noise floor, as a partition index.
// After the strongest partition the energy decays with the room's reverb until it reaches a floor
// set by estimation noise (singing, background noise), typically -20..-30 dB. The floor is the
// 25th percentile of the partitions after the peak; the tail ends at the first partition within
// 3 dB of it. Returns P - 1 when the decay has not reached a clear floor (the filter is too short).
// By Parseval, a partition's frequency-domain energy is its impulse response energy.
int AecCore::tailPartition() noexcept
{
    double perPart[512], sorted[512];
    const int np = std::min (P, 512);
    int peakIdx = 0;
    for (int p = 0; p < np; ++p)
    {
        double e = 0.0;
        for (int c = 0; c < Ca; ++c)
        {
            const float* wr = Wf (c, p);
            const float* wi = wr + Ks;
            for (int k = 0; k < K; ++k) e += wr[k] * wr[k] + wi[k] * wi[k];
        }
        perPart[p] = e;
        if (e > perPart[peakIdx]) peakIdx = p;
    }
    if (perPart[peakIdx] <= 0.0) return -1;
    const int n = np - peakIdx - 1;
    if (n < 3) return np - 1;
    for (int i = 0; i < n; ++i) sorted[i] = perPart[peakIdx + 1 + i];
    std::sort (sorted, sorted + n);
    const double floorE = sorted[n / 4];
    if (floorE > perPart[peakIdx] * 0.03) // no decay of at least 15 dB: no clear floor
    {
        // A real reverb tail that is longer than the filter decays smoothly right up to the end.
        // Ill-conditioned material (identical L/R, pure tones) leaves irregular, non-decaying energy
        // in the late partitions instead; growing the filter for that only makes things worse.
        const bool smoothDecayToEnd = perPart[np - 1] < perPart[np - 2] && perPart[np - 2] < perPart[np - 3];
        return smoothDecayToEnd ? np - 1 : -1;
    }
    for (int p = peakIdx + 1; p < np; ++p)
        if (perPart[p] < 2.0 * floorE) return p;
    return np - 1;
}

// Auto mode: adjusts filter length and residual suppression from what the filter has learned.
//  - Filter length: grows one partition (up to 500 ms) when the learned echo tail still decays
//    smoothly at the end of the filter, i.e. the room's reverb is longer than the filter. It never
//    goes below the knob value. Each step needs three agreeing checks ~0.5 s apart.
//  - Residual suppression: follows how much echo is in the mic (echo estimate vs mic over ~2 s).
//    Plenty of echo -> the standard 20 % / -18 dB; the weaker the echo, the gentler, down to off
//    when no echo reaches the mic, so the voice is never processed harder than the echo warrants.
//  - The filter only grows while the echo is not yet well cancelled (< 15 dB): if it is, the
//    filter length is not what limits it. Length changes start after ~8 s of speaker sound.
bool AecCore::autoTuneStep (float micEnergy) noexcept
{
    const double hopSec = (double) B / sr;
    erlePeak = std::max ((double) erleDb, erlePeak - 1.0 * hopSec); // decays 1 dB/s
    if (refActive)
    {
        activeSeconds += hopSec;
        const double ratio = (energy (yF.data(), B) + 1e-12) / (micEnergy + 1e-12);
        const double a = std::min (1.0, hopSec / 2.0); // ~2 s
        echoRatioS += a * (ratio - echoRatioS);
    }
    // echo estimate within 30 dB of the mic, with hysteresis
    echoPresent = echoPresent ? echoRatioS > 1.0e-3 * 0.5 : echoRatioS > 1.0e-3;

    if (++autoCounter < std::max (1, (int) std::lround (0.5 / hopSec)))
        return false;
    autoCounter = 0;

    // residual suppression
    if (! echoPresent)
    {
        autoRes = 0.0f;
        autoFloorDb = -12.0f;
    }
    else
    {
        const double ratioDb = 10.0 * std::log10 (echoRatioS + 1e-12);           // echo share of the mic
        autoRes = 0.2f * (float) std::clamp ((ratioDb + 20.0) / 12.0, 0.0, 1.0); // >= -8 dB -> 20 %, <= -20 dB -> 0
        autoFloorDb = -18.0f;
    }

    // filter length (only once the filter has learned something)
    // ... and only after ~8 s of speaker sound, when the filter has settled
    return refActive && ! settings.freeze && erlePeak >= 10.0 && echoPresent && activeSeconds >= 8.0;
}

// second half of the auto-mode step (deferred): the filter length
void AecCore::autoTuneLength() noexcept
{
    const int tail = tailPartition();
    if (tail < 0) { growVotes = shrinkVotes = 0; return; } // no reliable reading
    const double partMs = (double) L * 1000.0 / sr;
    const int wanted = std::clamp (tail + 2, (int) std::ceil (100.0 / partMs), Pmax); // + one partition of margin
    // Grow only, never below the knob: shrinking saves little CPU and in tests cost up to 3 dB.
    if (wanted > P && erlePeak < 15.0) // and only while cancellation is still poor
    {
        if (++growVotes >= 3) { autoFilterMs = (float) ((P + 1) * partMs); growVotes = 0; }
    }
    else
    {
        growVotes = 0;
    }
    autoFilterMs = std::clamp (autoFilterMs, settings.filterLengthMs, 500.0f);
    applyFilterLength (autoFilterMs);
}

void AecCore::constrainPartition (int c, int p) noexcept
{
    float* w = Wb (c, p);
    toSpec (w);
    fft.inverse (spec.data(), frame.data());
    std::fill (frame.begin() + L, frame.end(), 0.0f);
    fft.forward (frame.data(), spec.data());
    fromSpec (w);
}

void AecCore::detectOnset (float refPow) noexcept
{
    // Talk-spurt onsets after a pause are where a playback stream restart shows up as a delay jump.
    // The filter state at the onset is kept so that, if a jump is found shortly after, the few
    // hundred ms of adaptation on misaligned data can be undone before the filter is shifted.
    const double hopSec = B / sr;
    refLevel = std::max ((double) refPow, refLevel * cRefDecay); // falls 10 dB per 10 s
    const bool paused = ! refActive || refPow < kPauseBelowPeak * refLevel;
    if (paused)
    {
        pauseSec += hopSec;
        return;
    }
    if (pauseSec >= kPauseMinSec && ! settings.freeze)
    {
        // only the active partitions: the others are zero / kKalmanP0 (restored as such)
        copyActive (Wfg, ckWfg, 2 * (size_t) Ks, P);
        copyActive (Wbg, ckWbg, 2 * (size_t) Ks, P);
        copyActive (Pcov, ckPc, (size_t) Ks, P);
        ckP = P;
        sinceOnsetSec = 0.0;
        haveCheckpoint = true;
    }
    pauseSec = 0.0;
    sinceOnsetSec += hopSec;
}

void AecCore::trackDelayJump (const float* mic, const float* y) noexcept
{
    // ring buffers of the newest Md samples
    for (int i = 0; i < B;)
    {
        const int n = std::min (B - i, Md - dlyPos);
        std::copy (mic + i, mic + i + n, dlyMic.begin() + dlyPos);
        std::copy (y + i, y + i + n, dlyY.begin() + dlyPos);
        dlyPos = (dlyPos + n) % Md;
        i += n;
    }
    dlyFill = std::min (Md, dlyFill + B);
    dlyCounter += B;

    // GCC-PHAT between mic and echo estimate (oldest sample first, zero padded to 2 Md), in three steps
    // of one FFT each: mic spectrum here, then delayCheckStep() twice
    while (dlyStage != 0) delayCheckStep(); // (a check is always completed within its hop)

    if (dlyFill < Md || dlyCounter < delayCheckInterval())
        return;
    dlyCounter = 0;

    double em = 0.0, ey = 0.0;
    for (int i = 0; i < Md; ++i)
    {
        em += (double) dlyMic[(size_t) i] * dlyMic[(size_t) i];
        ey += (double) dlyY[(size_t) i] * dlyY[(size_t) i];
    }
    if (ey < kDlyMinEchoRatio * em || ey < 1.0e-7 * Md)
    {
        lagVotes = 0;
        return;
    }
    dlyEm = em;
    dlyEy = ey;

    // the window, oldest sample first (FFT input; the correlation below then needs no ring indexing)
    auto linearise = [this] (const std::vector<float>& ring, std::vector<float>& lin)
    {
        std::copy (ring.begin() + dlyPos, ring.end(), lin.begin());
        std::copy (ring.begin(), ring.begin() + dlyPos, lin.begin() + (Md - dlyPos));
    };
    linearise (dlyMic, dlyLinM);
    linearise (dlyY, dlyLinY);
    std::copy (dlyLinM.begin(), dlyLinM.end(), dlyFrame.begin());
    std::fill (dlyFrame.begin() + Md, dlyFrame.end(), 0.0f);
    fftDly.forward (dlyFrame.data(), DM.data());
    dlyStage = 1;
}

// Jumps happen at talk-spurt onsets, so check often (every quarter window) during the first second
// after one and only every two windows otherwise.
int AecCore::delayCheckInterval() const noexcept { return sinceOnsetSec < 1.0 ? Md / 4 : 2 * Md; }

// whether the next trackDelayJump() call starts a check
bool AecCore::delayCheckDue() const noexcept
{
    return std::min (Md, dlyFill + B) >= Md && dlyCounter + B >= delayCheckInterval();
}

void AecCore::delayCheckStep() noexcept
{
    if (dlyStage == 1)
    {
        std::copy (dlyLinY.begin(), dlyLinY.end(), dlyFrame.begin());
        std::fill (dlyFrame.begin() + Md, dlyFrame.end(), 0.0f);
        fftDly.forward (dlyFrame.data(), DY.data());
        phatKernel (Md + 1, reinterpret_cast<float*> (DM.data()), reinterpret_cast<const float*> (DY.data()));
        dlyStage = 2;
        return;
    }
    dlyStage = 0;
    checkDelayJump();
}

void AecCore::checkDelayJump() noexcept
{
    fftDly.inverse (DM.data(), dlyFrame.data()); // r[l] = sum m(t + l) y(t); negative lags wrap
    int best = 0;
    const float phat0 = dlyFrame[0];
    float bestVal = phat0;
    for (int l = -maxLag; l <= maxLag; ++l)
    {
        const float v = dlyFrame[(size_t) (l >= 0 ? l : Nd + l)];
        if (v > bestVal) { bestVal = v; best = l; }
    }
    // +-1 sample is left to the adaptation (a fractional delay would make the peak flicker)
    if (std::abs (best) <= 1 || bestVal < kDlyMinPhatRatio * std::max (phat0, 0.0f))
    {
        lagVotes = 0;
        return;
    }

    // confirm with the plain normalised correlation (PHAT peaks can be spurious)
    const double em = dlyEm, ey = dlyEy;
    auto corr = [this, em, ey] (int lag)
    {
        const float* m = dlyLinM.data();
        const float* yy = dlyLinY.data();
        double s = 0.0;
        for (int t = std::max (0, -lag); t < Md - std::max (0, lag); ++t)
            s += (double) m[t + lag] * yy[t];
        return (float) (s / std::sqrt (em * ey + 1.0e-30));
    };
    const float cBest = corr (best), cZero = corr (0);
    if (cBest < kDlyMinCorr || cBest < cZero + kDlyMinCorrGain)
    {
        lagVotes = 0;
        return;
    }

    // two consecutive checks must agree (to within a sample)
    if (lagVotes > 0 && std::abs (best - lagVote) <= 1)
        ++lagVotes;
    else
    {
        lagVote = best;
        lagVotes = 1;
    }
    if (lagVotes < 2)
        return;

    // confirmed: the filters are realigned after this hop's adaptation (applyRealign)
    realignPending = true;
    realignLag = best;
    realignRestore = haveCheckpoint && sinceOnsetSec < kOnsetWindowSec;
    haveCheckpoint = false;
    ++realignCount;
    lagVotes = 0;
    // the history no longer matches the shifted filter
    zero (dlyMic);
    zero (dlyY);
    dlyFill = 0;
}

void AecCore::applyRealign() noexcept
{
    realignPending = false;
    if (realignRestore) // undo the adaptation on misaligned data since the talk-spurt onset
    {
        const int n = std::min (ckP, P);
        copyActive (ckWfg, Wfg, 2 * (size_t) Ks, n);
        copyActive (ckWbg, Wbg, 2 * (size_t) Ks, n);
        copyActive (ckPc, Pcov, (size_t) Ks, n);
        for (int c = 0; c < Ca; ++c) // partitions added after the checkpoint (auto mode) start fresh
            for (int p = n; p < P; ++p)
            {
                std::fill (Wf (c, p), Wf (c, p) + 2 * Ks, 0.0f);
                std::fill (Wb (c, p), Wb (c, p) + 2 * Ks, 0.0f);
                std::fill (Pc (c, p), Pc (c, p) + Ks, kKalmanP0);
            }
    }
    startShift (realignLag);
}

// Delays every learned impulse response by d samples (d < 0: advance) and re-partitions it.
// Done in steps of one transform: per (filter, channel) P inverse FFTs, the shift, P forward FFTs.
void AecCore::startShift (int d) noexcept
{
    shiftLag = d;
    shiftSame = true; // foreground == background (common right after a promotion): shift once and copy
    for (int c = 0; c < Ca && shiftSame; ++c)
    {
        const size_t o = widx (c, 0);
        shiftSame = std::memcmp (Wfg.data() + o, Wbg.data() + o, sizeof (float) * 2 * (size_t) Ks * (size_t) P) == 0;
    }
    shiftPending = true;
    shiftIdx = 0;
    fgDirty = true;
    // statistics that refer to the old alignment
    davg1 = davg2 = dvar1 = dvar2 = 0.0;
    accSf = accSb = accDbf = 0.0;
    accCount = 0;
    zero (meanE);
    zero (meanY);
    pey = 0.0;
    pyy = 1.0;
}

int AecCore::shiftStepsLeft() const noexcept
{
    return (shiftSame ? 1 : 2) * Ca * 2 * P - shiftIdx;
}

bool AecCore::shiftStep() noexcept
{
    const int perChannel = 2 * P;
    const int perFilter = Ca * perChannel;
    const int f = shiftIdx / perFilter;
    const int c = (shiftIdx % perFilter) / perChannel;
    const int j = shiftIdx % perChannel;
    std::vector<float>& W = f == 0 ? Wfg : Wbg;
    float* h = shiftBuf.data();
    const int total = P * L;
    if (j < P) // impulse response of partition j
    {
        toSpec (W.data() + widx (c, j));
        fft.inverse (spec.data(), frame.data());
        std::copy (frame.begin(), frame.begin() + L, h + (size_t) j * (size_t) L);
        if (j == P - 1) // the whole response is in h: shift it
        {
            const int d = shiftLag;
            if (d > 0)
            {
                std::copy_backward (h, h + total - d, h + total);
                std::fill (h, h + d, 0.0f);
            }
            else
            {
                std::copy (h - d, h + total, h);
                std::fill (h + total + d, h + total, 0.0f);
            }
        }
    }
    else // re-partition
    {
        const int p = j - P;
        std::copy (h + (size_t) p * (size_t) L, h + (size_t) (p + 1) * (size_t) L, frame.begin());
        std::fill (frame.begin() + L, frame.end(), 0.0f);
        fft.forward (frame.data(), spec.data());
        fromSpec (W.data() + widx (c, p));
    }
    ++shiftIdx;
    if (shiftIdx == perFilter && shiftSame)
    {
        copyActive (Wfg, Wbg, 2 * (size_t) Ks, P);
        shiftIdx = 2 * perFilter;
    }
    if (shiftIdx >= 2 * perFilter)
        shiftPending = false;
    return shiftPending;
}

// Echo delay meter: global peak of the foreground impulse responses, refreshed every ~8192 samples.
// The inverse FFTs of the (channel, partition) blocks are spread over the hops of the period and
// done strongest first; a block whose energy (Parseval) cannot hold a tap above the peak found so
// far is skipped, and so is a whole period in which the foreground did not change.
void AecCore::delayEstimateStep() noexcept
{
    const int period = std::max (1, 8192 / B);
    if (blockCounter == 0) // start of a period
    {
        estSkip = ! fgDirty;
        fgDirty = false;
        estCount = 0;
        estP = P;
        if (! estSkip)
        {
            for (int c = 0; c < Ca; ++c)
                for (int p = 0; p < P; ++p)
                {
                    const float* wr = Wf (c, p);
                    const float* wi = wr + Ks;
                    double e = 0.0;
                    for (int k = 1; k < K - 1; ++k) e += wr[k] * wr[k] + wi[k] * wi[k];
                    e = 2.0 * e + wr[0] * wr[0] + wr[K - 1] * wr[K - 1] + wi[0] * wi[0] + wi[K - 1] * wi[K - 1];
                    // max |h| <= sqrt (sum h^2) = sqrt (e / N); 1 % margin for rounding
                    estOrder[(size_t) estCount] = { (float) (1.01 * std::sqrt (e / N)) + 1.0e-30f, c * P + p };
                    ++estCount;
                }
            std::sort (estOrder.begin(), estOrder.begin() + estCount,
                       [] (const EstBlock& x, const EstBlock& y) { return x.bound > y.bound || (x.bound == y.bound && x.key < y.key); });
        }
    }
    if (! estSkip)
    {
        const int perHop = (estCount + period - 1) / period;
        for (int n = 0; n < perHop && estCursor < estCount; ++n, ++estCursor)
        {
            const EstBlock blk = estOrder[(size_t) estCursor];
            if (blk.bound < estPeak) { estCursor = estCount; break; } // neither this nor any later block can win
            const int c = blk.key / std::max (1, estP), p = blk.key % std::max (1, estP);
            if (c >= Ca || p >= P) continue;
            toSpec (Wf (c, p));
            fft.inverse (spec.data(), frame.data());
            // ties go to the first tap in (channel, partition, tap) order, as in a sequential scan
            const int keyBase = (c * P + p) * L;
            for (int i = 0; i < L; ++i)
            {
                const float a = std::abs (frame[(size_t) i]);
                if (a > estPeak || (a == estPeak && keyBase + i < estBestKey))
                {
                    estPeak = a;
                    estBestTap = p * L + i;
                    estBestKey = keyBase + i;
                }
            }
        }
    }
    if (++blockCounter >= period)
    {
        blockCounter = 0;
        if (! estSkip)
            echoDelayMs = estBestTap < 0 || estPeak <= 0.0f ? 0.0f : (float) (estBestTap * 1000.0 / sr);
        estCursor = 0;
        estBestTap = -1;
        estBestKey = 1 << 30;
        estPeak = 0.0f;
    }
}

void AecCore::residualSuppress (const float* e, const float* y, float* out, bool bypassGain) noexcept
{
    // slide analysis buffers
    std::copy (resE.begin() + B, resE.end(), resE.begin());
    std::copy (e, e + B, resE.begin() + B);
    std::copy (resY.begin() + B, resY.end(), resY.begin());
    std::copy (y, y + B, resY.begin() + B);

    for (int i = 0; i < Nr; ++i) resFrame[(size_t) i] = resE[(size_t) i] * window[(size_t) i];
    fftRes.forward (resFrame.data(), RE.data());

    if (! bypassGain)
    {
        for (int i = 0; i < Nr; ++i) resFrame[(size_t) i] = resY[(size_t) i] * window[(size_t) i];
        fftRes.forward (resFrame.data(), RY.data());

        const float floorGain = std::pow (10.0f, getEffectiveResFloorDb() / 20.0f);
        const float over = 4.0f * getEffectiveResAmount();
        const float leakRes = std::max (leak, 0.02f);
        for (int k = 0; k < Kr; ++k)
        {
            const float r = over * leakRes * norm2 (RY[(size_t) k]);
            const float g = std::max (floorGain, 1.0f - r / (norm2 (RE[(size_t) k]) + kEps));
            float& gs = gain[(size_t) k];
            gs = g < gs ? 0.5f * gs + 0.5f * g : 0.85f * gs + 0.15f * g; // fast attack, slow release
            RE[(size_t) k] *= gs;
        }
    }
    else
    {
        std::fill (gain.begin(), gain.end(), 1.0f);
    }

    fftRes.inverse (RE.data(), resFrame.data());
    for (int i = 0; i < Nr; ++i) ola[(size_t) i] += resFrame[(size_t) i] * window[(size_t) i];
    std::copy (ola.begin(), ola.begin() + B, out);
    std::copy (ola.begin() + B, ola.end(), ola.begin());
    std::fill (ola.begin() + B, ola.end(), 0.0f);
}
} // namespace ableaec

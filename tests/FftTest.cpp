// Standalone test + micro-benchmark for ableaec::Fft (src/dsp/Fft.h).
//  - forward vs. a double-precision reference DFT, every power of two 4..32768
//  - round trip inverse(forward(x)) == x
//  - inverse vs. the original implementation (also with non-zero imaginary DC / Nyquist parts)
//  - unaligned input / output pointers, copy / move
//  - ns per forward / inverse, old vs. new
// Usage: fft_test [--no-bench]

#include "Fft.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <vector>

namespace
{
using ableaec::cpx;

// The original implementation (commit 2a8f89d), kept verbatim as the reference / baseline.
class OldFft
{
public:
    void prepare (int size)
    {
        n = size;
        m = n / 2;
        twiddle.resize ((size_t) m / 2 + 1);
        for (int k = 0; k <= m / 2; ++k)
        {
            const double a = -2.0 * 3.14159265358979323846 * k / m;
            twiddle[(size_t) k] = { (float) std::cos (a), (float) std::sin (a) };
        }
        split.resize ((size_t) m + 1);
        for (int k = 0; k <= m; ++k)
        {
            const double a = -2.0 * 3.14159265358979323846 * k / n;
            split[(size_t) k] = { (float) std::cos (a), (float) std::sin (a) };
        }
        int bits = 0;
        while ((1 << bits) < m) ++bits;
        bitrev.resize ((size_t) m);
        for (int i = 0; i < m; ++i)
        {
            int r = 0;
            for (int b = 0; b < bits; ++b)
                if (i & (1 << b)) r |= 1 << (bits - 1 - b);
            bitrev[(size_t) i] = r;
        }
        work.assign ((size_t) m, cpx {});
    }

    void forward (const float* in, cpx* out) noexcept
    {
        for (int i = 0; i < m; ++i) work[(size_t) i] = { in[2 * i], in[2 * i + 1] };
        transform (false);
        const cpx z0 = work[0];
        out[0] = { z0.real() + z0.imag(), 0.0f };
        out[m] = { z0.real() - z0.imag(), 0.0f };
        for (int k = 1; k < m; ++k)
        {
            const cpx zk = work[(size_t) k];
            const cpx zc = std::conj (work[(size_t) (m - k)]);
            const cpx fe = 0.5f * (zk + zc);
            const cpx d = 0.5f * (zk - zc);
            const cpx fo = { d.imag(), -d.real() };
            out[k] = fe + ableaec::cmul (split[(size_t) k], fo);
        }
    }

    void inverse (const cpx* in, float* out) noexcept
    {
        for (int k = 0; k < m; ++k)
        {
            const cpx xk = in[k];
            const cpx xc = std::conj (in[m - k]);
            const cpx fe = 0.5f * (xk + xc);
            const cpx fo = ableaec::cmul (0.5f * (xk - xc), std::conj (split[(size_t) k]));
            work[(size_t) k] = fe + cpx { -fo.imag(), fo.real() };
        }
        transform (true);
        const float scale = 1.0f / (float) m;
        for (int i = 0; i < m; ++i)
        {
            out[2 * i] = work[(size_t) i].real() * scale;
            out[2 * i + 1] = work[(size_t) i].imag() * scale;
        }
    }

private:
    void transform (bool inv) noexcept
    {
        cpx* a = work.data();
        for (int i = 0; i < m; ++i)
        {
            const int r = bitrev[(size_t) i];
            if (i < r) std::swap (a[i], a[r]);
        }
        for (int len = 2; len <= m; len <<= 1)
        {
            const int half = len >> 1;
            const int step = m / len;
            for (int i = 0; i < m; i += len)
                for (int j = 0; j < half; ++j)
                {
                    cpx w = twiddle[(size_t) (j * step)];
                    if (inv) w = std::conj (w);
                    const cpx u = a[i + j];
                    const cpx v = ableaec::cmul (a[i + j + half], w);
                    a[i + j] = u + v;
                    a[i + j + half] = u - v;
                }
        }
    }

    int n = 0, m = 0;
    std::vector<cpx> twiddle, split;
    std::vector<int> bitrev;
    std::vector<cpx> work;
};

int failures = 0;

void check (bool ok, const std::string& what, double value, double limit)
{
    if (! ok)
    {
        ++failures;
        std::printf ("  FAIL %-40s %.3e (limit %.1e)\n", what.c_str(), value, limit);
    }
}

// X[k] = sum_t x[t] e^{-2 pi i k t / n}, k = 0..n/2, in double precision.
void referenceDft (const std::vector<float>& x, std::vector<std::complex<double>>& X)
{
    const size_t n = x.size();
    std::vector<double> c (n), s (n);
    for (size_t t = 0; t < n; ++t)
    {
        const double a = -2.0 * 3.14159265358979323846 * (double) t / (double) n;
        c[t] = std::cos (a);
        s[t] = std::sin (a);
    }
    X.assign (n / 2 + 1, {});
    for (size_t k = 0; k <= n / 2; ++k)
    {
        double re = 0, im = 0;
        size_t idx = 0;
        for (size_t t = 0; t < n; ++t)
        {
            re += x[t] * c[idx];
            im += x[t] * s[idx];
            idx += k;
            if (idx >= n) idx -= n;
        }
        X[k] = { re, im };
    }
}

template <typename A, typename B>
double maxDiff (const A* a, const B* b, size_t len)
{
    double d = 0;
    for (size_t i = 0; i < len; ++i) d = std::max (d, (double) std::abs (a[i] - b[i]));
    return d;
}

template <typename A>
double maxAbs (const A* a, size_t len)
{
    double d = 0;
    for (size_t i = 0; i < len; ++i) d = std::max (d, (double) std::abs (a[i]));
    return d;
}

void testSize (int n, std::mt19937& rng)
{
    std::normal_distribution<float> g (0.0f, 1.0f);
    const size_t nb = (size_t) n / 2 + 1;
    std::vector<float> x ((size_t) n);
    for (auto& v : x) v = g (rng);

    ableaec::Fft fft;
    fft.prepare (n);
    OldFft old;
    old.prepare (n);

    // forward vs reference DFT
    std::vector<std::complex<double>> ref;
    referenceDft (x, ref);
    std::vector<cpx> X (nb), Xold (nb);
    fft.forward (x.data(), X.data());
    old.forward (x.data(), Xold.data());
    double peak = 0, err = 0, errOld = 0;
    for (size_t k = 0; k < nb; ++k)
    {
        peak = std::max (peak, std::abs (ref[k]));
        err = std::max (err, std::abs (std::complex<double> (X[k]) - ref[k]));
        errOld = std::max (errOld, std::abs (std::complex<double> (Xold[k]) - ref[k]));
    }
    const double fwdRel = err / peak;
    check (fwdRel < 1e-4, "forward vs DFT n=" + std::to_string (n), fwdRel, 1e-4);
    check (X[0].imag() == 0.0f && X[nb - 1].imag() == 0.0f, "DC/Nyquist imag == 0 n=" + std::to_string (n), 0, 0);

    // round trip
    std::vector<float> y ((size_t) n);
    fft.inverse (X.data(), y.data());
    const double rtRel = maxDiff (y.data(), x.data(), x.size()) / maxAbs (x.data(), x.size());
    check (rtRel < 1e-5, "round trip n=" + std::to_string (n), rtRel, 1e-5);

    // inverse vs old implementation on an arbitrary (non-Hermitian at DC / Nyquist) spectrum
    std::vector<cpx> Z (nb);
    for (auto& z : Z) z = { g (rng), g (rng) };
    std::vector<float> yo ((size_t) n);
    fft.inverse (Z.data(), y.data());
    old.inverse (Z.data(), yo.data());
    const double invRel = maxDiff (y.data(), yo.data(), y.size()) / maxAbs (yo.data(), yo.size());
    check (invRel < 1e-5, "inverse vs old (complex DC/Nyq) n=" + std::to_string (n), invRel, 1e-5);

    // unaligned input / output (offset by one float / one complex bin)
    std::vector<float> xu ((size_t) n + 1);
    std::memcpy (xu.data() + 1, x.data(), x.size() * sizeof (float));
    std::vector<cpx> Xu (nb + 1);
    fft.forward (xu.data() + 1, Xu.data() + 1);
    const double unRel = maxDiff (Xu.data() + 1, X.data(), nb) / peak;
    check (unRel == 0.0, "forward unaligned == aligned n=" + std::to_string (n), unRel, 0);
    std::vector<float> yu ((size_t) n + 1);
    fft.inverse (Xu.data() + 1, yu.data() + 1);
    fft.inverse (X.data(), y.data());
    check (maxDiff (yu.data() + 1, y.data(), y.size()) == 0.0, "inverse unaligned == aligned n=" + std::to_string (n), 0, 0);

    // copies and moves behave like a fresh prepare()
    ableaec::Fft copy (fft), moved;
    moved = std::move (copy);
    std::vector<cpx> Xc (nb);
    moved.forward (x.data(), Xc.data());
    check (maxDiff (Xc.data(), X.data(), nb) == 0.0, "copy/move n=" + std::to_string (n), 0, 0);

    std::printf ("n=%6d  fwd rel err %.2e (old %.2e)  round trip %.2e  inv vs old %.2e\n",
                 n, fwdRel, errOld / peak, rtRel, invRel);
}

template <typename F>
double nsPerCall (F&& f, int n)
{
    using clock = std::chrono::steady_clock;
    const int reps = std::max (20, (int) (40'000'000 / ((long long) n * 12)));
    for (int i = 0; i < reps / 10 + 1; ++i) f();
    double best = 1e30;
    for (int trial = 0; trial < 5; ++trial)
    {
        const auto t0 = clock::now();
        for (int i = 0; i < reps; ++i) f();
        const double ns = std::chrono::duration<double, std::nano> (clock::now() - t0).count() / reps;
        best = std::min (best, ns);
    }
    return best;
}

void bench (int n)
{
    std::mt19937 rng (1);
    std::normal_distribution<float> g;
    // vectors as the AEC uses them (default allocator; spectra at an odd bin offset are unaligned)
    std::vector<float> x ((size_t) n), y ((size_t) n);
    for (auto& v : x) v = g (rng);
    std::vector<cpx> X ((size_t) n / 2 + 1);
    ableaec::Fft fft;
    fft.prepare (n);
    OldFft old;
    old.prepare (n);
    volatile float sink = 0;
    const double of = nsPerCall ([&] { old.forward (x.data(), X.data()); sink = sink + X[1].real(); }, n);
    const double oi = nsPerCall ([&] { old.inverse (X.data(), y.data()); sink = sink + y[1]; }, n);
    const double nf = nsPerCall ([&] { fft.forward (x.data(), X.data()); sink = sink + X[1].real(); }, n);
    const double ni = nsPerCall ([&] { fft.inverse (X.data(), y.data()); sink = sink + y[1]; }, n);
    std::printf ("n=%6d  forward: old %9.0f ns  new %8.0f ns  (x%.1f)   inverse: old %9.0f ns  new %8.0f ns  (x%.1f)\n",
                 n, of, nf, of / nf, oi, ni, oi / ni);
}
} // namespace

int main (int argc, char** argv)
{
    const bool doBench = ! (argc > 1 && std::string (argv[1]) == "--no-bench");
    std::mt19937 rng (12345);
#if defined(PFFFT_SIMD_DISABLE)
    std::printf ("Fft backend: PFFFT scalar\n");
#elif defined(PFFFT_SIMD_SSE)
    std::printf ("Fft backend: PFFFT SSE\n");
#elif defined(PFFFT_SIMD_NEON)
    std::printf ("Fft backend: PFFFT NEON\n");
#endif
    for (int n = 4; n <= 32768; n *= 2)
        testSize (n, rng);

    if (doBench)
    {
        std::printf ("\nmicro-benchmark (best of 5, ns per call)\n");
        for (int n : { 1024, 2048, 4096, 8192, 16384, 32768 })
            bench (n);
    }

    if (failures == 0) std::printf ("\nFFT TEST PASSED\n");
    else std::printf ("\nFFT TEST FAILED (%d checks)\n", failures);
    return failures == 0 ? 0 : 1;
}

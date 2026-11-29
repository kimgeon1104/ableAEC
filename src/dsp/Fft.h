#pragma once
// Real FFT used by the AEC core.
// Real-input helpers return/accept the non-redundant half spectrum (N/2 + 1 bins).
//
// Sizes that are a multiple of 32 (all the sizes the AEC uses) run on PFFFT (vendored, header-only,
// SSE on x86 / x64, NEON on arm64, scalar elsewhere or with ABLEAEC_FFT_NO_SIMD); smaller sizes use
// a plain radix-2 fallback. All memory is allocated in prepare(); forward()/inverse() never allocate.

#include <cmath>
#include <complex>
#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>

#include "third_party/pffft/pffft.hpp"

namespace ableaec
{
using cpx = std::complex<float>;

// Plain complex multiply (avoids the slow NaN-checking path of std::complex operator*).
inline cpx cmul (cpx a, cpx b) noexcept
{
    return { a.real() * b.real() - a.imag() * b.imag(),
             a.real() * b.imag() + a.imag() * b.real() };
}

// conj(a) * b
inline cpx cmulConj (cpx a, cpx b) noexcept
{
    return { a.real() * b.real() + a.imag() * b.imag(),
             a.real() * b.imag() - a.imag() * b.real() };
}

inline float norm2 (cpx a) noexcept { return a.real() * a.real() + a.imag() * a.imag(); }

class Fft
{
public:
    Fft() = default;
    ~Fft() { release(); }
    Fft (const Fft& other) { if (other.n > 0) prepare (other.n); }
    Fft& operator= (const Fft& other)
    {
        if (this != &other) { if (other.n > 0) prepare (other.n); else release(); }
        return *this;
    }
    Fft (Fft&& other) noexcept { swap (other); }
    Fft& operator= (Fft&& other) noexcept { if (this != &other) { release(); swap (other); } return *this; }

    // Real FFT of size n (power of two, >= 4).
    void prepare (int size)
    {
        release();
        n = size;
        m = n / 2;
        if (n % 32 == 0)
            setup = pffft::pffft_new_setup (n, pffft::PFFFT_REAL);

        if (setup != nullptr)
        {
            work = (float*) pffft::pffft_aligned_malloc ((size_t) n * sizeof (float));
            bufA = (float*) pffft::pffft_aligned_malloc ((size_t) n * sizeof (float));
        }
        else
        {
            small.prepare (n);
        }
    }

    int size() const noexcept { return n; }

    // in: n real samples -> out: n/2+1 complex bins (unscaled)
    void forward (const float* in, cpx* out) noexcept
    {
        if (setup == nullptr) { small.forward (in, out); return; }

        const float* src = in;
        if (! isAligned (in))
        {
            std::memcpy (bufA, in, (size_t) n * sizeof (float));
            src = bufA;
        }
        // PFFFT's ordered real output: [r0, r(n/2), re1, im1, re2, im2, ...]
        float* o = reinterpret_cast<float*> (out);
        if (isAligned (o))
        {
            pffft::pffft_transform_ordered (setup, src, o, work, pffft::PFFFT_FORWARD);
            const float nyq = o[1];
            out[0] = { o[0], 0.0f };
            out[m] = { nyq, 0.0f };
        }
        else
        {
            pffft::pffft_transform_ordered (setup, src, bufA, work, pffft::PFFFT_FORWARD);
            out[0] = { bufA[0], 0.0f };
            out[m] = { bufA[1], 0.0f };
            std::memcpy (o + 2, bufA + 2, (size_t) (n - 2) * sizeof (float));
        }
    }

    // in: n/2+1 complex bins -> out: n real samples (scaled by 1/n, so inverse(forward(x)) == x)
    void inverse (const cpx* in, float* out) noexcept
    {
        if (setup == nullptr) { small.inverse (in, out); return; }

        // Pack into PFFFT's ordered layout. The imaginary parts of the DC / Nyquist bins are folded in
        // exactly like the original half-size complex algorithm did (they are ~0 for real signals):
        //   r0' = Re X0 - Im Xm,  rm' = Re Xm - Im X0
        const float* i = reinterpret_cast<const float*> (in);
        bufA[0] = in[0].real() - in[m].imag();
        bufA[1] = in[m].real() - in[0].imag();
        std::memcpy (bufA + 2, i + 2, (size_t) (n - 2) * sizeof (float));
        pffft::pffft_transform_ordered (setup, bufA, bufA, work, pffft::PFFFT_BACKWARD);
        const float scale = 1.0f / (float) n;
        for (int k = 0; k < n; ++k)
            out[k] = bufA[k] * scale;
    }

private:
    // Original scalar radix-2 algorithm (one complex FFT of size n/2), used for n < 32.
    struct Radix2
    {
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
                out[k] = fe + cmul (split[(size_t) k], fo);
            }
        }

        void inverse (const cpx* in, float* out) noexcept
        {
            for (int k = 0; k < m; ++k)
            {
                const cpx xk = in[k];
                const cpx xc = std::conj (in[m - k]);
                const cpx fe = 0.5f * (xk + xc);
                const cpx fo = cmul (0.5f * (xk - xc), std::conj (split[(size_t) k]));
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
                        const cpx v = cmul (a[i + j + half], w);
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

    static bool isAligned (const void* p) noexcept { return (reinterpret_cast<std::uintptr_t> (p) & 15u) == 0; }

    void release() noexcept
    {
        if (setup != nullptr) pffft::pffft_destroy_setup (setup);
        pffft::pffft_aligned_free (work);
        pffft::pffft_aligned_free (bufA);
        setup = nullptr;
        work = bufA = nullptr;
        n = m = 0;
    }

    void swap (Fft& o) noexcept
    {
        std::swap (n, o.n); std::swap (m, o.m);
        std::swap (setup, o.setup); std::swap (work, o.work); std::swap (bufA, o.bufA);
        std::swap (small, o.small);
    }

    int n = 0, m = 0;
    pffft::PFFFT_Setup* setup = nullptr;
    float* work = nullptr; // PFFFT scratch (n floats, 64-byte aligned)
    float* bufA = nullptr; // staging buffer for unaligned input / output (n floats, aligned)
    Radix2 small;
};
} // namespace ableaec

# PFFFT (vendored)

Pretty Fast FFT by Julien Pommier, based on FFTPACKv4 (NCAR). License: FFTPACK (BSD-like), see
`LICENSE.txt`; the notice is also kept at the top of `pffft.hpp`.

- Upstream: https://bitbucket.org/jpommier/pffft, commit `67a4a6a113179ab4ac398298f46fce8dd60498dc`
- `pffft.hpp` is generated from upstream `pffft.c` + `pffft.h` and made header-only for C++:
  namespace `ableaec::pffft`, all functions `inline`, internal macros #undef'd at the end, no VLA /
  printf, `work` buffer mandatory, twiddles evaluated in double precision. The FFT algorithm itself
  is unchanged.
- SIMD: SSE on x86 / x64, NEON on arm64 (selected per architecture by the preprocessor, so an Apple
  universal build gets both), scalar otherwise. Define `ABLEAEC_FFT_NO_SIMD` to force the scalar path.
- Used only through `src/dsp/Fft.h`.

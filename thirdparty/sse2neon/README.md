# sse2neon

`sse2neon.h` is [DLTcollab/sse2neon](https://github.com/DLTcollab/sse2neon) v1.9.1 (MIT, `LICENSE`), unchanged
(SHA-256 `78632498a57bf7e080e84cb8d74c47ce93b204cece77eab79de2908eb8bc92ed`). Only the AArch64 build uses it.

`shim/` holds one-line `xmmintrin.h`, `emmintrin.h`, `pmmintrin.h`, `tmmintrin.h`, `smmintrin.h`, `nmmintrin.h` and
`immintrin.h` that include it. The top-level `CMakeLists.txt` puts `shim/` ahead of the compiler's own headers on
AArch64, so the runtime's SSE code builds unchanged. v1.9 matters here: its `_mm_cvttps_epi32` / `_mm_cvtps_epi32`
give x86's 0x80000000 on overflow and NaN (NEON saturates), which the VU's `ftoi` code relies on, and `_mm_setcsr`
maps MXCSR's rounding and FTZ / DAZ bits onto FPCR (FPCR.FZ covers both).

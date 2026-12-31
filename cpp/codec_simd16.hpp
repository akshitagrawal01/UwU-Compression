#pragma once
// 16-lane integer and float vectors for the photo model. The plain C++ versions give exactly the same
// results as the AVX2 ones, so files do not depend on the processor.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

#if defined(__AVX2__)
#include <immintrin.h>
#elif defined(__wasm_simd128__)
#include <wasm_simd128.h>
#elif defined(__SSE2__)
#include <emmintrin.h>
#elif defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace simd16 {
#define SIMD_INLINE inline __attribute__((always_inline))
#define INLINE_L_SIMD __attribute__((always_inline))

#if defined(__AVX2__)
using V = __m256i;                 // 16 x int16
using D = __m256i;                 // 8 x int32
struct D2 { __m256i a, b; };       // 16 x int32 in the lane order of unpack
struct F2 { __m256 a, b; };        // 16 x float, same order

SIMD_INLINE V load(const void* p) { return _mm256_loadu_si256(static_cast<const __m256i*>(p)); }
SIMD_INLINE void store(void* p, V a) { _mm256_storeu_si256(static_cast<__m256i*>(p), a); }
SIMD_INLINE V set(int v) { return _mm256_set1_epi16(int16_t(v)); }
SIMD_INLINE V add(V a, V b) { return _mm256_add_epi16(a, b); }
SIMD_INLINE V sub(V a, V b) { return _mm256_sub_epi16(a, b); }
SIMD_INLINE V adds(V a, V b) { return _mm256_adds_epi16(a, b); }
SIMD_INLINE V mul(V a, V b) { return _mm256_mullo_epi16(a, b); }
SIMD_INLINE V mulhi_u(V a, V b) { return _mm256_mulhi_epu16(a, b); }
SIMD_INLINE V mulhrs(V a, V b) { return _mm256_mulhrs_epi16(a, b); }
SIMD_INLINE V vmin(V a, V b) { return _mm256_min_epi16(a, b); }
SIMD_INLINE V vmax(V a, V b) { return _mm256_max_epi16(a, b); }
SIMD_INLINE V vabs(V a) { return _mm256_abs_epi16(a); }
SIMD_INLINE V sign(V a, V b) { return _mm256_sign_epi16(a, b); }
SIMD_INLINE V gt(V a, V b) { return _mm256_cmpgt_epi16(a, b); }
SIMD_INLINE V vand(V a, V b) { return _mm256_and_si256(a, b); }
SIMD_INLINE V vxor(V a, V b) { return _mm256_xor_si256(a, b); }
template <int N> SIMD_INLINE V shl(V a) { return _mm256_slli_epi16(a, N); }
template <int N> SIMD_INLINE V sar(V a) { return _mm256_srai_epi16(a, N); }
template <int N> SIMD_INLINE V shr(V a) { return _mm256_srli_epi16(a, N); }
SIMD_INLINE V zip_lo(V a, V b) { return _mm256_unpacklo_epi16(a, b); }
SIMD_INLINE V zip_hi(V a, V b) { return _mm256_unpackhi_epi16(a, b); }
SIMD_INLINE D dset(int v) { return _mm256_set1_epi32(v); }
SIMD_INLINE D dadd(D a, D b) { return _mm256_add_epi32(a, b); }
SIMD_INLINE D madd(V a, V b) { return _mm256_madd_epi16(a, b); }
SIMD_INLINE D madd16(V a, D b) { return _mm256_madd_epi16(a, b); } // b: pairs of int16
template <int N> SIMD_INLINE D dsar(D a) { return _mm256_srai_epi32(a, N); }
SIMD_INLINE V packs(D2 x) { return _mm256_packs_epi32(x.a, x.b); }
SIMD_INLINE int32_t dsum(D a) {
    __m128i s = _mm_add_epi32(_mm256_castsi256_si128(a), _mm256_extracti128_si256(a, 1));
    s = _mm_add_epi32(s, _mm_shuffle_epi32(s, 0x4E));
    return _mm_cvtsi128_si32(_mm_add_epi32(s, _mm_shuffle_epi32(s, 0xB1)));
}
// w += (sums of a, b, c and d) / 64, limited to 24 bits; top: w / 256
SIMD_INLINE void nudge4(int32_t* w, int16_t* top, D a, D b, D c, D d) {
    const __m256i h = _mm256_hadd_epi32(_mm256_hadd_epi32(a, b), _mm256_hadd_epi32(c, d));
    const __m128i s = _mm_srai_epi32(_mm_add_epi32(_mm256_castsi256_si128(h), _mm256_extracti128_si256(h, 1)), 6), m = _mm_set1_epi32(32767 << 8);
    __m128i* p = reinterpret_cast<__m128i*>(w);
    const __m128i x = _mm_max_epi32(_mm_sub_epi32(_mm_setzero_si128(), m), _mm_min_epi32(m, _mm_add_epi32(_mm_load_si128(p), s)));
    _mm_store_si128(p, x);
    const __m128i t = _mm_srai_epi32(x, 8);
    _mm_storel_epi64(reinterpret_cast<__m128i*>(top), _mm_packs_epi32(t, t));
}
// Number of lanes that are set in the result of a comparison
SIMD_INLINE int count(V a) { return __builtin_popcount(unsigned(_mm256_movemask_epi8(a))) / 2; }
SIMD_INLINE F2 from_u16(V x) {
    const V z = _mm256_setzero_si256();
    return {_mm256_cvtepi32_ps(_mm256_unpacklo_epi16(x, z)), _mm256_cvtepi32_ps(_mm256_unpackhi_epi16(x, z))};
}
SIMD_INLINE F2 from_i16(V x) {
    return {_mm256_cvtepi32_ps(_mm256_srai_epi32(_mm256_unpacklo_epi16(x, x), 16)),
            _mm256_cvtepi32_ps(_mm256_srai_epi32(_mm256_unpackhi_epi16(x, x), 16))};
}
SIMD_INLINE F2 from_i32(D2 x) { return {_mm256_cvtepi32_ps(x.a), _mm256_cvtepi32_ps(x.b)}; }
SIMD_INLINE D2 round(F2 f) { return {_mm256_cvtps_epi32(f.a), _mm256_cvtps_epi32(f.b)}; }
SIMD_INLINE F2 fset(float v) { return {_mm256_set1_ps(v), _mm256_set1_ps(v)}; }
SIMD_INLINE F2 operator+(F2 x, F2 y) { return {_mm256_add_ps(x.a, y.a), _mm256_add_ps(x.b, y.b)}; }
SIMD_INLINE F2 operator*(F2 x, F2 y) { return {_mm256_mul_ps(x.a, y.a), _mm256_mul_ps(x.b, y.b)}; }
SIMD_INLINE F2 operator/(F2 x, F2 y) { return {_mm256_div_ps(x.a, y.a), _mm256_div_ps(x.b, y.b)}; }
SIMD_INLINE F2 clamp(F2 x, float m) {
    const __m256 h = _mm256_set1_ps(m), l = _mm256_set1_ps(-m);
    return {_mm256_max_ps(l, _mm256_min_ps(h, x.a)), _mm256_max_ps(l, _mm256_min_ps(h, x.b))};
}
SIMD_INLINE D2 bits(F2 f) { return {_mm256_castps_si256(f.a), _mm256_castps_si256(f.b)}; }
// c - (bits(x) << N) as float
template <int N> SIMD_INLINE F2 bit_power(F2 x, uint32_t c) {
    const __m256i k = _mm256_set1_epi32(int(c));
    return {_mm256_castsi256_ps(_mm256_sub_epi32(k, _mm256_slli_epi32(_mm256_castps_si256(x.a), N))),
            _mm256_castsi256_ps(_mm256_sub_epi32(k, _mm256_slli_epi32(_mm256_castps_si256(x.b), N)))};
}
#elif defined(__SSE2__) || defined(__wasm_simd128__) || defined(__aarch64__)
// Two 128-bit halves, in the lane order of AVX2.
#if defined(__wasm_simd128__)
using I = v128_t;
using F = v128_t;
SIMD_INLINE I iload(const uint8_t* p) { return wasm_v128_load(p); }
SIMD_INLINE void istore(uint8_t* p, I a) { wasm_v128_store(p, a); }
SIMD_INLINE I iset16(int v) { return wasm_i16x8_splat(int16_t(v)); }
SIMD_INLINE I iset32(int v) { return wasm_i32x4_splat(v); }
SIMD_INLINE I iadd16(I a, I b) { return wasm_i16x8_add(a, b); }
SIMD_INLINE I isub16(I a, I b) { return wasm_i16x8_sub(a, b); }
SIMD_INLINE I iadds16(I a, I b) { return wasm_i16x8_add_sat(a, b); }
SIMD_INLINE I imul16(I a, I b) { return wasm_i16x8_mul(a, b); }
SIMD_INLINE I imulhi_u16(I a, I b) {
    return wasm_i16x8_shuffle(wasm_u32x4_extmul_low_u16x8(a, b), wasm_u32x4_extmul_high_u16x8(a, b), 1, 3, 5, 7, 9, 11, 13, 15);
}
SIMD_INLINE I imulhrs16(I a, I b) { return wasm_i16x8_q15mulr_sat(a, b); } // never called with -32768 twice
SIMD_INLINE I imin16(I a, I b) { return wasm_i16x8_min(a, b); }
SIMD_INLINE I imax16(I a, I b) { return wasm_i16x8_max(a, b); }
SIMD_INLINE I igt16(I a, I b) { return wasm_i16x8_gt(a, b); }
SIMD_INLINE I ieq16(I a, I b) { return wasm_i16x8_eq(a, b); }
SIMD_INLINE I iand(I a, I b) { return wasm_v128_and(a, b); }
SIMD_INLINE I iandnot(I a, I b) { return wasm_v128_andnot(b, a); } // ~a & b
SIMD_INLINE I ixor(I a, I b) { return wasm_v128_xor(a, b); }
template <int N> SIMD_INLINE I ishl16(I a) { return wasm_i16x8_shl(a, N); }
template <int N> SIMD_INLINE I isar16(I a) { return wasm_i16x8_shr(a, N); }
template <int N> SIMD_INLINE I ishr16(I a) { return wasm_u16x8_shr(a, N); }
SIMD_INLINE I izip_lo(I a, I b) { return wasm_i16x8_shuffle(a, b, 0, 8, 1, 9, 2, 10, 3, 11); }
SIMD_INLINE I izip_hi(I a, I b) { return wasm_i16x8_shuffle(a, b, 4, 12, 5, 13, 6, 14, 7, 15); }
SIMD_INLINE I iadd32(I a, I b) { return wasm_i32x4_add(a, b); }
SIMD_INLINE I isub32(I a, I b) { return wasm_i32x4_sub(a, b); }
SIMD_INLINE I imadd(I a, I b) { return wasm_i32x4_dot_i16x8(a, b); }
template <int N> SIMD_INLINE I ishl32(I a) { return wasm_i32x4_shl(a, N); }
template <int N> SIMD_INLINE I isar32(I a) { return wasm_i32x4_shr(a, N); }
SIMD_INLINE I ipacks32(I a, I b) { return wasm_i16x8_narrow_i32x4(a, b); }
SIMD_INLINE int isum32(I a) {
    a = iadd32(a, wasm_i32x4_shuffle(a, a, 2, 3, 0, 1));
    return wasm_i32x4_extract_lane(iadd32(a, wasm_i32x4_shuffle(a, a, 1, 0, 3, 2)), 0);
}
SIMD_INLINE int icount(I a, I b) { return __builtin_popcount(wasm_i8x16_bitmask(wasm_i8x16_narrow_i16x8(a, b))); }
SIMD_INLINE F to_f(I a) { return wasm_f32x4_convert_i32x4(a); }
SIMD_INLINE I to_i(F a) { return wasm_i32x4_trunc_sat_f32x4(wasm_f32x4_nearest(a)); }
SIMD_INLINE I f_bits(F a) { return a; }
SIMD_INLINE F bits_f(I a) { return a; }
SIMD_INLINE F fset1(float v) { return wasm_f32x4_splat(v); }
SIMD_INLINE F fadd(F a, F b) { return wasm_f32x4_add(a, b); }
SIMD_INLINE F fmul(F a, F b) { return wasm_f32x4_mul(a, b); }
SIMD_INLINE F fdiv(F a, F b) { return wasm_f32x4_div(a, b); }
SIMD_INLINE F fmin(F a, F b) { return wasm_f32x4_pmin(a, b); }
SIMD_INLINE F fmax(F a, F b) { return wasm_f32x4_pmax(a, b); }
#elif defined(__aarch64__)
using I = int16x8_t; // 32-bit lanes are kept in the same type
using F = float32x4_t;
SIMD_INLINE int32x4_t i32(I a) { return vreinterpretq_s32_s16(a); }
SIMD_INLINE I i16(int32x4_t a) { return vreinterpretq_s16_s32(a); }
SIMD_INLINE uint16x8_t u16(I a) { return vreinterpretq_u16_s16(a); }
SIMD_INLINE I iload(const uint8_t* p) { return vreinterpretq_s16_u8(vld1q_u8(p)); }
SIMD_INLINE void istore(uint8_t* p, I a) { vst1q_u8(p, vreinterpretq_u8_s16(a)); }
SIMD_INLINE I iset16(int v) { return vdupq_n_s16(int16_t(v)); }
SIMD_INLINE I iset32(int v) { return i16(vdupq_n_s32(v)); }
SIMD_INLINE I iadd16(I a, I b) { return vaddq_s16(a, b); }
SIMD_INLINE I isub16(I a, I b) { return vsubq_s16(a, b); }
SIMD_INLINE I iadds16(I a, I b) { return vqaddq_s16(a, b); }
SIMD_INLINE I imul16(I a, I b) { return vmulq_s16(a, b); }
SIMD_INLINE I imulhi_u16(I a, I b) {
    const uint32x4_t lo = vmull_u16(vget_low_u16(u16(a)), vget_low_u16(u16(b))), hi = vmull_high_u16(u16(a), u16(b));
    return vreinterpretq_s16_u16(vuzp2q_u16(vreinterpretq_u16_u32(lo), vreinterpretq_u16_u32(hi)));
}
SIMD_INLINE I imulhrs16(I a, I b) { return vqrdmulhq_s16(a, b); } // never called with -32768 twice
SIMD_INLINE I imin16(I a, I b) { return vminq_s16(a, b); }
SIMD_INLINE I imax16(I a, I b) { return vmaxq_s16(a, b); }
SIMD_INLINE I igt16(I a, I b) { return vreinterpretq_s16_u16(vcgtq_s16(a, b)); }
SIMD_INLINE I ieq16(I a, I b) { return vreinterpretq_s16_u16(vceqq_s16(a, b)); }
SIMD_INLINE I iand(I a, I b) { return vandq_s16(a, b); }
SIMD_INLINE I iandnot(I a, I b) { return vbicq_s16(b, a); } // ~a & b
SIMD_INLINE I ixor(I a, I b) { return veorq_s16(a, b); }
template <int N> SIMD_INLINE I ishl16(I a) { return vshlq_n_s16(a, N); }
template <int N> SIMD_INLINE I isar16(I a) { return vshrq_n_s16(a, N); }
template <int N> SIMD_INLINE I ishr16(I a) { return vreinterpretq_s16_u16(vshrq_n_u16(u16(a), N)); }
SIMD_INLINE I izip_lo(I a, I b) { return vzip1q_s16(a, b); }
SIMD_INLINE I izip_hi(I a, I b) { return vzip2q_s16(a, b); }
SIMD_INLINE I iadd32(I a, I b) { return i16(vaddq_s32(i32(a), i32(b))); }
SIMD_INLINE I isub32(I a, I b) { return i16(vsubq_s32(i32(a), i32(b))); }
SIMD_INLINE I imadd(I a, I b) { return i16(vpaddq_s32(vmull_s16(vget_low_s16(a), vget_low_s16(b)), vmull_high_s16(a, b))); }
template <int N> SIMD_INLINE I ishl32(I a) { return i16(vshlq_n_s32(i32(a), N)); }
template <int N> SIMD_INLINE I isar32(I a) { return i16(vshrq_n_s32(i32(a), N)); }
SIMD_INLINE I ipacks32(I a, I b) { return vqmovn_high_s32(vqmovn_s32(i32(a)), i32(b)); }
SIMD_INLINE int isum32(I a) { return vaddvq_s32(i32(a)); }
SIMD_INLINE int icount(I a, I b) { return -vaddvq_s16(vaddq_s16(a, b)); } // every set lane is -1
SIMD_INLINE F to_f(I a) { return vcvtq_f32_s32(i32(a)); }
SIMD_INLINE I to_i(F a) { return i16(vcvtnq_s32_f32(a)); }
SIMD_INLINE I f_bits(F a) { return vreinterpretq_s16_f32(a); }
SIMD_INLINE F bits_f(I a) { return vreinterpretq_f32_s16(a); }
SIMD_INLINE F fset1(float v) { return vdupq_n_f32(v); }
SIMD_INLINE F fadd(F a, F b) { return vaddq_f32(a, b); }
SIMD_INLINE F fmul(F a, F b) { return vmulq_f32(a, b); }
SIMD_INLINE F fdiv(F a, F b) { return vdivq_f32(a, b); }
SIMD_INLINE F fmin(F a, F b) { return vminq_f32(a, b); }
SIMD_INLINE F fmax(F a, F b) { return vmaxq_f32(a, b); }
#else
using I = __m128i;
using F = __m128;
SIMD_INLINE I iload(const uint8_t* p) { return _mm_loadu_si128(reinterpret_cast<const __m128i*>(p)); }
SIMD_INLINE void istore(uint8_t* p, I a) { _mm_storeu_si128(reinterpret_cast<__m128i*>(p), a); }
SIMD_INLINE I iset16(int v) { return _mm_set1_epi16(int16_t(v)); }
SIMD_INLINE I iset32(int v) { return _mm_set1_epi32(v); }
SIMD_INLINE I iadd16(I a, I b) { return _mm_add_epi16(a, b); }
SIMD_INLINE I isub16(I a, I b) { return _mm_sub_epi16(a, b); }
SIMD_INLINE I iadds16(I a, I b) { return _mm_adds_epi16(a, b); }
SIMD_INLINE I imul16(I a, I b) { return _mm_mullo_epi16(a, b); }
SIMD_INLINE I imulhi_u16(I a, I b) { return _mm_mulhi_epu16(a, b); }
SIMD_INLINE I imulhrs16(I a, I b) { // (a * b + 0x4000) >> 15
    const I lo = _mm_mullo_epi16(a, b), hi = _mm_mulhi_epi16(a, b);
    return _mm_add_epi16(_mm_or_si128(_mm_slli_epi16(hi, 1), _mm_srli_epi16(lo, 15)),
                         _mm_and_si128(_mm_srli_epi16(lo, 14), _mm_set1_epi16(1)));
}
SIMD_INLINE I imin16(I a, I b) { return _mm_min_epi16(a, b); }
SIMD_INLINE I imax16(I a, I b) { return _mm_max_epi16(a, b); }
SIMD_INLINE I igt16(I a, I b) { return _mm_cmpgt_epi16(a, b); }
SIMD_INLINE I ieq16(I a, I b) { return _mm_cmpeq_epi16(a, b); }
SIMD_INLINE I iand(I a, I b) { return _mm_and_si128(a, b); }
SIMD_INLINE I iandnot(I a, I b) { return _mm_andnot_si128(a, b); } // ~a & b
SIMD_INLINE I ixor(I a, I b) { return _mm_xor_si128(a, b); }
template <int N> SIMD_INLINE I ishl16(I a) { return _mm_slli_epi16(a, N); }
template <int N> SIMD_INLINE I isar16(I a) { return _mm_srai_epi16(a, N); }
template <int N> SIMD_INLINE I ishr16(I a) { return _mm_srli_epi16(a, N); }
SIMD_INLINE I izip_lo(I a, I b) { return _mm_unpacklo_epi16(a, b); }
SIMD_INLINE I izip_hi(I a, I b) { return _mm_unpackhi_epi16(a, b); }
SIMD_INLINE I iadd32(I a, I b) { return _mm_add_epi32(a, b); }
SIMD_INLINE I isub32(I a, I b) { return _mm_sub_epi32(a, b); }
SIMD_INLINE I imadd(I a, I b) { return _mm_madd_epi16(a, b); }
template <int N> SIMD_INLINE I ishl32(I a) { return _mm_slli_epi32(a, N); }
template <int N> SIMD_INLINE I isar32(I a) { return _mm_srai_epi32(a, N); }
SIMD_INLINE I ipacks32(I a, I b) { return _mm_packs_epi32(a, b); }
SIMD_INLINE int isum32(I a) {
    a = _mm_add_epi32(a, _mm_shuffle_epi32(a, 0x4E));
    return _mm_cvtsi128_si32(_mm_add_epi32(a, _mm_shuffle_epi32(a, 0xB1)));
}
SIMD_INLINE int icount(I a, I b) { // every set lane is -1
    const I s = _mm_sad_epu8(_mm_sub_epi8(_mm_setzero_si128(), _mm_packs_epi16(a, b)), _mm_setzero_si128());
    return _mm_cvtsi128_si32(s) + _mm_cvtsi128_si32(_mm_unpackhi_epi64(s, s));
}
SIMD_INLINE F to_f(I a) { return _mm_cvtepi32_ps(a); }
SIMD_INLINE I to_i(F a) { return _mm_cvtps_epi32(a); }
SIMD_INLINE I f_bits(F a) { return _mm_castps_si128(a); }
SIMD_INLINE F bits_f(I a) { return _mm_castsi128_ps(a); }
SIMD_INLINE F fset1(float v) { return _mm_set1_ps(v); }
SIMD_INLINE F fadd(F a, F b) { return _mm_add_ps(a, b); }
SIMD_INLINE F fmul(F a, F b) { return _mm_mul_ps(a, b); }
SIMD_INLINE F fdiv(F a, F b) { return _mm_div_ps(a, b); }
SIMD_INLINE F fmin(F a, F b) { return _mm_min_ps(a, b); }
SIMD_INLINE F fmax(F a, F b) { return _mm_max_ps(a, b); }
#endif

struct V { I a, b; };        // 16 x int16
struct D { I a, b; };        // 8 x int32
struct D2 { D a, b; };       // 16 x int32 in the lane order of unpack
struct F2 { F a, b, c, d; }; // 16 x float, same order

SIMD_INLINE V load(const void* p) { const auto* q = static_cast<const uint8_t*>(p); return {iload(q), iload(q + 16)}; }
SIMD_INLINE void store(void* p, V x) { auto* q = static_cast<uint8_t*>(p); istore(q, x.a); istore(q + 16, x.b); }
SIMD_INLINE V set(int v) { const I i = iset16(v); return {i, i}; }
SIMD_INLINE V add(V x, V y) { return {iadd16(x.a, y.a), iadd16(x.b, y.b)}; }
SIMD_INLINE V sub(V x, V y) { return {isub16(x.a, y.a), isub16(x.b, y.b)}; }
SIMD_INLINE V adds(V x, V y) { return {iadds16(x.a, y.a), iadds16(x.b, y.b)}; }
SIMD_INLINE V mul(V x, V y) { return {imul16(x.a, y.a), imul16(x.b, y.b)}; }
SIMD_INLINE V mulhi_u(V x, V y) { return {imulhi_u16(x.a, y.a), imulhi_u16(x.b, y.b)}; }
SIMD_INLINE V mulhrs(V x, V y) { return {imulhrs16(x.a, y.a), imulhrs16(x.b, y.b)}; }
SIMD_INLINE V vmin(V x, V y) { return {imin16(x.a, y.a), imin16(x.b, y.b)}; }
SIMD_INLINE V vmax(V x, V y) { return {imax16(x.a, y.a), imax16(x.b, y.b)}; }
SIMD_INLINE V vabs(V x) { return vmax(x, sub(set(0), x)); }
SIMD_INLINE V gt(V x, V y) { return {igt16(x.a, y.a), igt16(x.b, y.b)}; }
SIMD_INLINE V vand(V x, V y) { return {iand(x.a, y.a), iand(x.b, y.b)}; }
SIMD_INLINE V vxor(V x, V y) { return {ixor(x.a, y.a), ixor(x.b, y.b)}; }
template <int N> SIMD_INLINE V shl(V x) { return {ishl16<N>(x.a), ishl16<N>(x.b)}; }
template <int N> SIMD_INLINE V sar(V x) { return {isar16<N>(x.a), isar16<N>(x.b)}; }
template <int N> SIMD_INLINE V shr(V x) { return {ishr16<N>(x.a), ishr16<N>(x.b)}; }
SIMD_INLINE V sign(V x, V y) {
    const V m = sar<15>(y), s = sub(vxor(x, m), m);
    const I z = iset16(0);
    return {iandnot(ieq16(y.a, z), s.a), iandnot(ieq16(y.b, z), s.b)};
}
SIMD_INLINE V zip_lo(V x, V y) { return {izip_lo(x.a, y.a), izip_lo(x.b, y.b)}; }
SIMD_INLINE V zip_hi(V x, V y) { return {izip_hi(x.a, y.a), izip_hi(x.b, y.b)}; }
SIMD_INLINE D dset(int v) { const I i = iset32(v); return {i, i}; }
SIMD_INLINE D dadd(D x, D y) { return {iadd32(x.a, y.a), iadd32(x.b, y.b)}; }
SIMD_INLINE D madd(V x, V y) { return {imadd(x.a, y.a), imadd(x.b, y.b)}; }
SIMD_INLINE D madd16(V x, D y) { return {imadd(x.a, y.a), imadd(x.b, y.b)}; } // y: pairs of int16
template <int N> SIMD_INLINE D dsar(D x) { return {isar32<N>(x.a), isar32<N>(x.b)}; }
SIMD_INLINE V packs(D2 x) { return {ipacks32(x.a.a, x.b.a), ipacks32(x.a.b, x.b.b)}; }
SIMD_INLINE int32_t dsum(D x) { return isum32(iadd32(x.a, x.b)); }
SIMD_INLINE int count(V x) { return icount(x.a, x.b); }
SIMD_INLINE F2 from_i32(D2 x) { return {to_f(x.a.a), to_f(x.a.b), to_f(x.b.a), to_f(x.b.b)}; }
SIMD_INLINE F2 from_u16(V x) {
    const I z = iset16(0);
    return {to_f(izip_lo(x.a, z)), to_f(izip_lo(x.b, z)), to_f(izip_hi(x.a, z)), to_f(izip_hi(x.b, z))};
}
SIMD_INLINE F2 from_i16(V x) {
    return {to_f(isar32<16>(izip_lo(x.a, x.a))), to_f(isar32<16>(izip_lo(x.b, x.b))),
            to_f(isar32<16>(izip_hi(x.a, x.a))), to_f(isar32<16>(izip_hi(x.b, x.b)))};
}
SIMD_INLINE D2 round(F2 f) { return {{to_i(f.a), to_i(f.b)}, {to_i(f.c), to_i(f.d)}}; }
SIMD_INLINE F2 fset(float v) { const F f = fset1(v); return {f, f, f, f}; }
SIMD_INLINE F2 operator+(F2 x, F2 y) { return {fadd(x.a, y.a), fadd(x.b, y.b), fadd(x.c, y.c), fadd(x.d, y.d)}; }
SIMD_INLINE F2 operator*(F2 x, F2 y) { return {fmul(x.a, y.a), fmul(x.b, y.b), fmul(x.c, y.c), fmul(x.d, y.d)}; }
SIMD_INLINE F2 operator/(F2 x, F2 y) { return {fdiv(x.a, y.a), fdiv(x.b, y.b), fdiv(x.c, y.c), fdiv(x.d, y.d)}; }
SIMD_INLINE F2 clamp(F2 x, float m) {
    const F h = fset1(m), l = fset1(-m);
    return {fmax(l, fmin(h, x.a)), fmax(l, fmin(h, x.b)), fmax(l, fmin(h, x.c)), fmax(l, fmin(h, x.d))};
}
SIMD_INLINE D2 bits(F2 f) { return {{f_bits(f.a), f_bits(f.b)}, {f_bits(f.c), f_bits(f.d)}}; }
// c - (bits(x) << N) as float
template <int N> SIMD_INLINE F2 bit_power(F2 x, uint32_t c) {
    const I k = iset32(int(c));
    const auto f = [&](F v) INLINE_L_SIMD { return bits_f(isub32(k, ishl32<N>(f_bits(v)))); };
    return {f(x.a), f(x.b), f(x.c), f(x.d)};
}
#else
// Compiler vectors, for other processors.
typedef int16_t V __attribute__((vector_size(32)));
typedef uint16_t U __attribute__((vector_size(32)));
typedef int32_t D __attribute__((vector_size(32)));
typedef uint32_t DU __attribute__((vector_size(32)));
typedef float F __attribute__((vector_size(32)));
typedef int32_t W __attribute__((vector_size(64)));
typedef uint32_t WU __attribute__((vector_size(64)));
struct D2 { D a, b; };
struct F2 { F a, b; };

SIMD_INLINE W widen(V a) { return __builtin_convertvector(a, W); }
SIMD_INLINE WU widen_u(V a) { return __builtin_convertvector(U(a), WU); }
SIMD_INLINE V narrow(W a) { return __builtin_convertvector(a, V); }
SIMD_INLINE V select(V m, V a, V b) { return (a & m) | (b & ~m); }

SIMD_INLINE V load(const void* p) { V r; std::memcpy(&r, p, 32); return r; }
SIMD_INLINE void store(void* p, V a) { std::memcpy(p, &a, 32); }
SIMD_INLINE V set(int v) { return V{} + int16_t(v); }
SIMD_INLINE V add(V a, V b) { return V(U(a) + U(b)); }
SIMD_INLINE V sub(V a, V b) { return V(U(a) - U(b)); }
SIMD_INLINE V mul(V a, V b) { return V(U(a) * U(b)); }
SIMD_INLINE V vmin(V a, V b) { return select(V(a < b), a, b); }
SIMD_INLINE V vmax(V a, V b) { return select(V(a > b), a, b); }
SIMD_INLINE V vand(V a, V b) { return a & b; }
SIMD_INLINE V vxor(V a, V b) { return a ^ b; }
SIMD_INLINE V gt(V a, V b) { return V(a > b); }
SIMD_INLINE int count(V a) { int n = 0; for (int i = 0; i < 16; ++i) n -= a[i]; return n; }
SIMD_INLINE V vabs(V a) { const V m = a >> 15; return sub(a ^ m, m); }
SIMD_INLINE V sign(V a, V b) { const V m = b >> 15; return sub(a ^ m, m) & V(b != 0); }
SIMD_INLINE V adds(V a, V b) { // on overflow the sum has another sign than both inputs
    const V s = add(a, b);
    return select(((a ^ s) & (b ^ s)) >> 15, (a >> 15) ^ set(32767), s);
}
SIMD_INLINE V mulhi_u(V a, V b) { return narrow(W((widen_u(a) * widen_u(b)) >> 16)); }
SIMD_INLINE V mulhrs(V a, V b) { return narrow((((widen(a) * widen(b)) >> 14) + 1) >> 1); }
template <int N> SIMD_INLINE V shl(V a) { return V(U(a) << N); }
template <int N> SIMD_INLINE V sar(V a) { return a >> N; }
template <int N> SIMD_INLINE V shr(V a) { return V(U(a) >> N); }
SIMD_INLINE V zip_lo(V a, V b) { return __builtin_shufflevector(a, b, 0, 16, 1, 17, 2, 18, 3, 19, 8, 24, 9, 25, 10, 26, 11, 27); }
SIMD_INLINE V zip_hi(V a, V b) { return __builtin_shufflevector(a, b, 4, 20, 5, 21, 6, 22, 7, 23, 12, 28, 13, 29, 14, 30, 15, 31); }
SIMD_INLINE D dset(int v) { return D{} + v; }
SIMD_INLINE D dadd(D a, D b) { return D(DU(a) + DU(b)); }
SIMD_INLINE D even(V a) { return D(DU(a) << 16) >> 16; } // little-endian
SIMD_INLINE D odd(V a) { return D(a) >> 16; }
SIMD_INLINE D madd(V a, V b) { return dadd(even(a) * even(b), odd(a) * odd(b)); }
SIMD_INLINE D madd16(V a, D b) { return madd(a, V(b)); }
template <int N> SIMD_INLINE D dsar(D a) { return a >> N; }
SIMD_INLINE V packs(D2 x) {
    const auto sat = [](D d) INLINE_L_SIMD {
        const D h = dset(32767), l = dset(-32768), m = D(d < h), c = (d & m) | (h & ~m), k = D(c > l);
        return (c & k) | (l & ~k);
    };
    return __builtin_shufflevector(V(sat(x.a)), V(sat(x.b)), 0, 2, 4, 6, 16, 18, 20, 22, 8, 10, 12, 14, 24, 26, 28, 30);
}
SIMD_INLINE int32_t dsum(D a) { uint32_t s = 0; for (int i = 0; i < 8; ++i) s += uint32_t(a[i]); return int32_t(s); }
SIMD_INLINE F2 from_i32(D2 x) { return {__builtin_convertvector(x.a, F), __builtin_convertvector(x.b, F)}; }
SIMD_INLINE F2 from_u16(V x) { const V z{}; return from_i32({D(zip_lo(x, z)), D(zip_hi(x, z))}); }
SIMD_INLINE F2 from_i16(V x) { return from_i32({D(zip_lo(x, x)) >> 16, D(zip_hi(x, x)) >> 16}); }
SIMD_INLINE D round(F f) { D r; for (int i = 0; i < 8; ++i) r[i] = int32_t(std::lrintf(f[i])); return r; }
SIMD_INLINE D2 round(F2 f) { return {round(f.a), round(f.b)}; }
SIMD_INLINE F2 fset(float v) { return {F{} + v, F{} + v}; }
SIMD_INLINE F2 operator+(F2 x, F2 y) { return {x.a + y.a, x.b + y.b}; }
SIMD_INLINE F2 operator*(F2 x, F2 y) { return {x.a * y.a, x.b * y.b}; }
SIMD_INLINE F2 operator/(F2 x, F2 y) { return {x.a / y.a, x.b / y.b}; }
SIMD_INLINE F clamp(F x, float m) {
    const F h = F{} + m, l = -h;
    const D a = D(x < h), t = (D(x) & a) | (D(h) & ~a), b = D(F(t) > l);
    return F((t & b) | (D(l) & ~b));
}
SIMD_INLINE F2 clamp(F2 x, float m) { return {clamp(x.a, m), clamp(x.b, m)}; }
SIMD_INLINE D2 bits(F2 f) { return {D(f.a), D(f.b)}; }
template <int N> SIMD_INLINE F2 bit_power(F2 x, uint32_t c) { return {F(c - (DU(x.a) << N)), F(c - (DU(x.b) << N))}; }
#endif

template <int N> SIMD_INLINE D2 dsar(D2 x) { return {dsar<N>(x.a), dsar<N>(x.b)}; }
SIMD_INLINE D2 dadd(D2 x, D2 y) { return {dadd(x.a, y.a), dadd(x.b, y.b)}; }
// About 1/x^2 and 1/x^4 for x >= 1, from the bits of the number (exact at powers of two).
SIMD_INLINE D pair(const int16_t* p) { // two values, repeated
    int32_t v;
    std::memcpy(&v, p, 4);
    return dset(v);
}
#if !defined(__AVX2__)
SIMD_INLINE void nudge4(int32_t* w, int16_t* top, const D& a, const D& b, const D& c, const D& d) {
    const int32_t s[4] = {dsum(a), dsum(b), dsum(c), dsum(d)};
    for (int k = 0; k < 4; ++k) {
        w[k] = std::max(-(32767 << 8), std::min(32767 << 8, w[k] + (s[k] >> 6)));
        top[k] = int16_t(w[k] >> 8);
    }
}
#endif
SIMD_INLINE F2 inv2(F2 x) { return bit_power<1>(x, 3u * 0x3F800000u); }
SIMD_INLINE F2 inv4(F2 x) { return bit_power<2>(x, 5u * 0x3F800000u); }

} // namespace simd16

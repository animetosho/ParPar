#ifndef __GF16_SVE_COMMON_H
#define __GF16_SVE_COMMON_H

#include "gf16_global.h"
#include "../src/platform.h"


#if defined(__ARM_FEATURE_SVE)
#define NOMASK(f, ...) f ## _x(svptrue_b8(), __VA_ARGS__)

// headers
# include <arm_sve.h>


static HEDLEY_ALWAYS_INLINE svint16_t gf16_vec_mul2_sve(svint16_t v) {
	return sveor_n_s16_m(
		svcmplt_n_s16(svptrue_b16(), v, 0),
		NOMASK(svadd_s16, v, v),
		GF16_POLYNOMIAL & 0xffff
	);
}

static HEDLEY_ALWAYS_INLINE svuint8_t sve_load_u8(const void* src) {
	return svld1_u8(svptrue_b8(), static_cast<const uint8_t*>(src));
}
static HEDLEY_ALWAYS_INLINE void sve_store_u8(void *HEDLEY_RESTRICT dst, svuint8_t v) {
	svst1_u8(svptrue_b8(), static_cast<uint8_t*>(dst), v);
}

// copying prepare block for both shuffle/clmul
static HEDLEY_ALWAYS_INLINE void gf16_prepare_block_sve(void *HEDLEY_RESTRICT dst, const void *HEDLEY_RESTRICT src) {
	sve_store_u8(dst, sve_load_u8(src));
	svst1_vnum_u8(svptrue_b8(), static_cast<uint8_t*>(dst), 1, svld1_vnum_u8(svptrue_b8(), static_cast<const uint8_t *HEDLEY_RESTRICT>(src), 1));
}
static HEDLEY_ALWAYS_INLINE void gf16_prepare_half_block_sve(void *HEDLEY_RESTRICT dst, const void *HEDLEY_RESTRICT src) {
	sve_store_u8(dst, sve_load_u8(src));
}
// final block
static HEDLEY_ALWAYS_INLINE void gf16_prepare_blocku_sve(void *HEDLEY_RESTRICT dst, const void *HEDLEY_RESTRICT src, size_t remaining) {
	sve_store_u8(dst, svld1_u8(svwhilelt_b8_u64(0, remaining), static_cast<const uint8_t *HEDLEY_RESTRICT>(src)));
	svst1_vnum_u8(svptrue_b8(), static_cast<uint8_t*>(dst), 1, svld1_vnum_u8(svwhilelt_b8_u64(svcntb(), remaining), static_cast<const uint8_t *HEDLEY_RESTRICT>(src), 1));
}
static HEDLEY_ALWAYS_INLINE void gf16_prepare_half_blocku_sve(void *HEDLEY_RESTRICT dst, const void *HEDLEY_RESTRICT src, size_t remaining) {
	sve_store_u8(dst, svld1_u8(svwhilelt_b8_u64(0, remaining), static_cast<const uint8_t *HEDLEY_RESTRICT>(src)));
}
static HEDLEY_ALWAYS_INLINE void gf16_finish_blocku_sve(void *HEDLEY_RESTRICT dst, const void *HEDLEY_RESTRICT src, size_t remaining) {
	svst1_u8(svwhilelt_b8_u64(0, remaining), static_cast<uint8_t*>(dst), sve_load_u8(src));
	svst1_vnum_u8(svwhilelt_b8_u64(svcntb(), remaining), static_cast<uint8_t*>(dst), 1, svld1_vnum_u8(svptrue_b8(), static_cast<const uint8_t *HEDLEY_RESTRICT>(src), 1));
}
static HEDLEY_ALWAYS_INLINE void gf16_finish_half_blocku_sve(void *HEDLEY_RESTRICT dst, const void *HEDLEY_RESTRICT src, size_t remaining) {
	svst1_u8(svwhilelt_b8_u64(0, remaining), static_cast<uint8_t*>(dst), sve_load_u8(src));
}

#if defined(_MSC_VER) && !defined(__clang__)
# include <malloc.h>
#endif
static HEDLEY_ALWAYS_INLINE void gf16_checksum_prepare_sve(void *HEDLEY_RESTRICT dst, void *HEDLEY_RESTRICT checksum, const size_t blockLen, gf16_transform_block_rst prepareBlock) {
#if defined(_MSC_VER) && !defined(__clang__)
	int16_t* tmp = (int16_t*)_alloca(blockLen);
#else
	ALIGN_TO(16, int16_t tmp[blockLen/2]);
#endif
	memset(tmp, 0, blockLen);
	svst1_s16(svptrue_b16(), tmp, *(svint16_t*)checksum);
	
	prepareBlock(dst, tmp);
}
#endif

#endif
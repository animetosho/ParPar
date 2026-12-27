#include "gf16_neon_common.h"
#include "gf16_muladd_multi.h"
#include "gf16_xor.h"

#ifdef __ARM_NEON
static HEDLEY_ALWAYS_INLINE uint8x16x2_t veorq_u8_x2(uint8x16x2_t a, uint8x16x2_t b) {
	uint8x16x2_t result;
	result.val[0] = veorq_u8(a.val[0], b.val[0]);
	result.val[1] = veorq_u8(a.val[1], b.val[1]);
	return result;
}

static HEDLEY_ALWAYS_INLINE void gf_add_x_neon(
	const void *HEDLEY_RESTRICT scratch,
	GF16_BLKMAC_SRCDSTLIST, size_t len,
	const uint16_t *HEDLEY_RESTRICT coefficients,
	const int doPrefetch, const char* _pf
) {
	ASSUME((len & (sizeof(uint8x16_t)*2-1)) == 0);
	ASSUME(((uintptr_t)_dst1 & (sizeof(uint8x16_t)-1)) == 0);
	ASSUME(len > 0);
	
	GF16_BLKMAC_SRCDST_UNUSED(18, 1);
	UNUSED(scratch); UNUSED(coefficients);
	
	#define DO_PROCESS \
		uint8x16x2_t data = vld1q_u8_x2_align(_dst1+ptr*dstScale); \
		data = veorq_u8_x2(data, _vld1q_u8_x2(_src1+ptr*srcScale)); \
		if(srcCount >= 2) \
			data = veorq_u8_x2(data, _vld1q_u8_x2(_src2+ptr*srcScale)); \
		if(srcCount >= 3) \
			data = veorq_u8_x2(data, _vld1q_u8_x2(_src3+ptr*srcScale)); \
		if(srcCount >= 4) \
			data = veorq_u8_x2(data, _vld1q_u8_x2(_src4+ptr*srcScale)); \
		if(srcCount >= 5) \
			data = veorq_u8_x2(data, _vld1q_u8_x2(_src5+ptr*srcScale)); \
		if(srcCount >= 6) \
			data = veorq_u8_x2(data, _vld1q_u8_x2(_src6+ptr*srcScale)); \
		if(srcCount >= 7) \
			data = veorq_u8_x2(data, _vld1q_u8_x2(_src7+ptr*srcScale)); \
		if(srcCount >= 8) \
			data = veorq_u8_x2(data, _vld1q_u8_x2(_src8+ptr*srcScale)); \
		if(srcCount >= 9) \
			data = veorq_u8_x2(data, _vld1q_u8_x2(_src9+ptr*srcScale)); \
		if(srcCount >= 10) \
			data = veorq_u8_x2(data, _vld1q_u8_x2(_src10+ptr*srcScale)); \
		if(srcCount >= 11) \
			data = veorq_u8_x2(data, _vld1q_u8_x2(_src11+ptr*srcScale)); \
		if(srcCount >= 12) \
			data = veorq_u8_x2(data, _vld1q_u8_x2(_src12+ptr*srcScale)); \
		if(srcCount >= 13) \
			data = veorq_u8_x2(data, _vld1q_u8_x2(_src13+ptr*srcScale)); \
		if(srcCount >= 14) \
			data = veorq_u8_x2(data, _vld1q_u8_x2(_src14+ptr*srcScale)); \
		if(srcCount >= 15) \
			data = veorq_u8_x2(data, _vld1q_u8_x2(_src15+ptr*srcScale)); \
		if(srcCount >= 16) \
			data = veorq_u8_x2(data, _vld1q_u8_x2(_src16+ptr*srcScale)); \
		if(srcCount >= 17) \
			data = veorq_u8_x2(data, _vld1q_u8_x2(_src17+ptr*srcScale)); \
		if(srcCount >= 18) \
			data = veorq_u8_x2(data, _vld1q_u8_x2(_src18+ptr*srcScale)); \
		vst1q_u8_x2_align(_dst1+ptr*dstScale, data)
	
	if(doPrefetch) {
		intptr_t ptr = -(intptr_t)len;
		if(doPrefetch == 1)
			PREFETCH_MEM(_pf+(ptr>>1), 1);
		if(doPrefetch == 2)
			PREFETCH_MEM(_pf+(ptr>>1), 0);
		while(ptr & (CACHELINE_SIZE-1)) {
			DO_PROCESS;
			ptr += sizeof(uint8x16_t)*2;
		}
		while(ptr) {
			if(doPrefetch == 1)
				PREFETCH_MEM(_pf+(ptr>>1), 1);
			if(doPrefetch == 2)
				PREFETCH_MEM(_pf+(ptr>>1), 0);
			
			for(size_t iter=0; iter<(CACHELINE_SIZE/(sizeof(uint8x16_t)*2)); iter++) {
				DO_PROCESS;
				ptr += sizeof(uint8x16_t)*2;
			}
		}
	} else {
		for(intptr_t ptr = -(intptr_t)len; ptr; ptr += sizeof(uint8x16_t)*2) {
			DO_PROCESS;
		}
	}
	#undef DO_PROCESS
}

#if defined(__aarch64__) && !defined(PARPAR_SLIM_GF16)
static HEDLEY_ALWAYS_INLINE void gf_add_x16_neon(
	const void *HEDLEY_RESTRICT scratch,
	GF16_BLKMAC_SRCDSTLIST, size_t len,
	const uint16_t *HEDLEY_RESTRICT coefficients,
	const int doPrefetch, const char* _pf
) {
	ASSUME((len & (sizeof(uint8x16_t)*16-1)) == 0);
	ASSUME(((uintptr_t)_dst1 & (sizeof(uint8x16_t)-1)) == 0);
	ASSUME(len > 0);

	GF16_BLKMAC_SRCDST_UNUSED(18, 1);
	UNUSED(scratch); UNUSED(coefficients);

	#define ADD_BLOCK_SRC(sPtr) do { \
		const uint8_t* _s = (sPtr) + ptr*srcScale; \
		for(unsigned l = 0; l < 16; l++) \
			d[l] = veorq_u8(d[l], vld1q_u8(_s + l*sizeof(uint8x16_t))); \
	} while(0)

	// Hold the full 256-byte dst block in v0..v15 and stream each 256-byte source
	// block contiguously (plain NEON veorq_u8; this unit is not compiled with SHA3 flags).
	for(intptr_t ptr = -(intptr_t)len; ptr; ptr += sizeof(uint8x16_t)*16) {
#if !(defined(__APPLE__) && defined(__aarch64__))
		if(doPrefetch == 1) {
			PREFETCH_MEM(_pf+(ptr>>1), 1);
			PREFETCH_MEM(_pf+(ptr>>1)+64, 1);
		}
		if(doPrefetch == 2) {
			PREFETCH_MEM(_pf+(ptr>>1), 0);
			PREFETCH_MEM(_pf+(ptr>>1)+64, 0);
		}
#else
		UNUSED(doPrefetch); UNUSED(_pf);
#endif
		uint8_t* _d = _dst1 + ptr*dstScale;
		uint8x16_t d[16];
		for(unsigned l = 0; l < 16; l++)
			d[l] = vld1q_u8(_d + l*sizeof(uint8x16_t));
		ADD_BLOCK_SRC(_src1);
		if(srcCount >= 2) ADD_BLOCK_SRC(_src2);
		if(srcCount >= 3) ADD_BLOCK_SRC(_src3);
		if(srcCount >= 4) ADD_BLOCK_SRC(_src4);
		if(srcCount >= 5) ADD_BLOCK_SRC(_src5);
		if(srcCount >= 6) ADD_BLOCK_SRC(_src6);
		if(srcCount >= 7) ADD_BLOCK_SRC(_src7);
		if(srcCount >= 8) ADD_BLOCK_SRC(_src8);
		if(srcCount >= 9) ADD_BLOCK_SRC(_src9);
		if(srcCount >= 10) ADD_BLOCK_SRC(_src10);
		if(srcCount >= 11) ADD_BLOCK_SRC(_src11);
		if(srcCount >= 12) ADD_BLOCK_SRC(_src12);
		if(srcCount >= 13) ADD_BLOCK_SRC(_src13);
		if(srcCount >= 14) ADD_BLOCK_SRC(_src14);
		if(srcCount >= 15) ADD_BLOCK_SRC(_src15);
		if(srcCount >= 16) ADD_BLOCK_SRC(_src16);
		if(srcCount >= 17) ADD_BLOCK_SRC(_src17);
		if(srcCount >= 18) ADD_BLOCK_SRC(_src18);
		for(unsigned l = 0; l < 16; l++)
			vst1q_u8(_d + l*sizeof(uint8x16_t), d[l]);
	}
	#undef ADD_BLOCK_SRC
}
#endif
#endif

#ifdef PARPAR_INCLUDE_BASIC_OPS
void gf_add_multi_neon(unsigned regions, size_t offset, void *HEDLEY_RESTRICT dst, const void* const*HEDLEY_RESTRICT src, size_t len) {
#ifdef __ARM_NEON
	gf16_muladd_multi(NULL, &gf_add_x_neon, 4, regions, offset, dst, src, len, NULL);
#else
	UNUSED(regions); UNUSED(offset); UNUSED(dst); UNUSED(src); UNUSED(len);
#endif
}

void gf_add_multi_packed_shuffle_neon(unsigned packedRegions, unsigned regions, void *HEDLEY_RESTRICT dst, const void* HEDLEY_RESTRICT src, size_t len) {
#if defined(__ARM_NEON) && !defined(PARPAR_SLIM_GF16)
# ifdef __aarch64__
	gf16_blkmac_packed(NULL, &gf_add_x_neon, 2, 8, 1, packedRegions, regions, 1, dst, src, len, sizeof(uint8x16_t)*2, NULL);
# else
	gf16_blkmac_packed(NULL, &gf_add_x_neon, 1, 6, 1, packedRegions, regions, 1, dst, src, len, sizeof(uint8x16_t)*2, NULL);
# endif
#else
	UNUSED(packedRegions); UNUSED(regions); UNUSED(dst); UNUSED(src); UNUSED(len);
#endif
}
void gf_add_multi_packed_clmul_neon(unsigned packedRegions, unsigned regions, void *HEDLEY_RESTRICT dst, const void* HEDLEY_RESTRICT src, size_t len) {
#ifdef __ARM_NEON
# ifdef __aarch64__
	gf16_blkmac_packed(NULL, &gf_add_x_neon, 8, 16, 1, packedRegions, regions, 1, dst, src, len, sizeof(uint8x16_t)*2, NULL);
# else
	gf16_blkmac_packed(NULL, &gf_add_x_neon, 3, 12, 1, packedRegions, regions, 1, dst, src, len, sizeof(uint8x16_t)*2, NULL);
# endif
#else
	UNUSED(packedRegions); UNUSED(regions); UNUSED(dst); UNUSED(src); UNUSED(len);
#endif
}
void gf_add_multi_packed_xor_aarch64(unsigned packedRegions, unsigned regions, void *HEDLEY_RESTRICT dst, const void* HEDLEY_RESTRICT src, size_t len) {
#if defined(__ARM_NEON) && defined(__aarch64__) && !defined(PARPAR_SLIM_GF16)
	gf16_blkmac_packed(NULL, &gf_add_x16_neon, GF16_XOR_AARCH64_INTERLEAVE, GF16_XOR_AARCH64_INTERLEAVE, 1, packedRegions, regions, 1, dst, src, len, sizeof(uint8x16_t)*16, NULL);
#else
	UNUSED(packedRegions); UNUSED(regions); UNUSED(dst); UNUSED(src); UNUSED(len);
#endif
}
#endif

void gf_add_multi_packpf_shuffle_neon(unsigned packedRegions, unsigned regions, void *HEDLEY_RESTRICT dst, const void* HEDLEY_RESTRICT src, size_t len, const void* prefetchIn, const void* prefetchOut) {
#if defined(__ARM_NEON) && !defined(PARPAR_SLIM_GF16)
# ifdef __aarch64__
	gf16_blkmac_packpf(NULL, &gf_add_x_neon, 2, 8, 1, packedRegions, regions, 1, dst, src, len, sizeof(uint8x16_t)*2, NULL, 1, prefetchIn, prefetchOut);
# else
	gf16_blkmac_packpf(NULL, &gf_add_x_neon, 1, 6, 1, packedRegions, regions, 1, dst, src, len, sizeof(uint8x16_t)*2, NULL, 1, prefetchIn, prefetchOut);
# endif
#else
	UNUSED(packedRegions); UNUSED(regions); UNUSED(dst); UNUSED(src); UNUSED(len); UNUSED(prefetchIn); UNUSED(prefetchOut);
#endif
}
void gf_add_multi_packpf_clmul_neon(unsigned packedRegions, unsigned regions, void *HEDLEY_RESTRICT dst, const void* HEDLEY_RESTRICT src, size_t len, const void* prefetchIn, const void* prefetchOut) {
#ifdef __ARM_NEON
# ifdef __aarch64__
	gf16_blkmac_packpf(NULL, &gf_add_x_neon, 8, 16, 1, packedRegions, regions, 1, dst, src, len, sizeof(uint8x16_t)*2, NULL, 1, prefetchIn, prefetchOut);
# else
	gf16_blkmac_packpf(NULL, &gf_add_x_neon, 3, 12, 1, packedRegions, regions, 1, dst, src, len, sizeof(uint8x16_t)*2, NULL, 1, prefetchIn, prefetchOut);
# endif
#else
	UNUSED(packedRegions); UNUSED(regions); UNUSED(dst); UNUSED(src); UNUSED(len); UNUSED(prefetchIn); UNUSED(prefetchOut);
#endif
}
void gf_add_multi_packpf_xor_aarch64(unsigned packedRegions, unsigned regions, void *HEDLEY_RESTRICT dst, const void* HEDLEY_RESTRICT src, size_t len, const void* prefetchIn, const void* prefetchOut) {
#if defined(__ARM_NEON) && defined(__aarch64__) && !defined(PARPAR_SLIM_GF16)
	gf16_blkmac_packpf(NULL, &gf_add_x16_neon, GF16_XOR_AARCH64_INTERLEAVE, GF16_XOR_AARCH64_INTERLEAVE, 1, packedRegions, regions, 1, dst, src, len, sizeof(uint8x16_t)*16, NULL, 1, prefetchIn, prefetchOut);
#else
	UNUSED(packedRegions); UNUSED(regions); UNUSED(dst); UNUSED(src); UNUSED(len); UNUSED(prefetchIn); UNUSED(prefetchOut);
#endif
}

#include "gf16_xor.h"
#include "gf16_global.h"
#include "gf16_muladd_multi.h"
#include "gf16_neon_common.h"
#include "../src/cpuid.h"

#include <stdlib.h>
#include <string.h>
#include <limits.h>

#if defined(__aarch64__) && defined(__ARM_NEON) && !defined(_WIN32) && defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__) && (defined(__LP64__) || (defined(UINTPTR_MAX) && UINTPTR_MAX == UINT64_MAX)) && (defined(__APPLE__) || defined(__GNUC__) || defined(__clang__)) && !defined(PARPAR_SLIM_GF16)
# define GF16_XOR_AARCH64_ENABLED 1
# include "gf16_checksum_arm.h"
# include <pthread.h>
# include <sys/mman.h>
# include <unistd.h>
# if defined(__APPLE__)
#  include <libkern/OSCacheControl.h>
# endif
#else
# define GF16_XOR_AARCH64_ENABLED 0
#endif

int gf16_xor_available_aarch64 = 0;

void gf16_xor_aarch64_calc_masks(uint16_t coefficient, uint16_t masks[GF16_XOR_AARCH64_LANES]) {
	for(int i=0; i<GF16_XOR_AARCH64_LANES; i++)
		masks[i] = 0;

	uint16_t col = coefficient;
	for(int inBit=0; inBit<16; inBit++) {
		unsigned srcLane = 15 - inBit;
		for(int outBit=0; outBit<16; outBit++) {
			if(col & (1u << outBit))
				masks[15 - outBit] |= (uint16_t)(1u << srcLane);
		}
		col = GF16_MULTBY_TWO(col);
	}
}

#if GF16_XOR_AARCH64_ENABLED

static pthread_once_t gf16_xor_aarch64_probe_once = PTHREAD_ONCE_INIT;
static int gf16_xor_aarch64_has_sha3 = 0;

#define GF16_XOR_AARCH64_WORDS 128
#define GF16_XOR_AARCH64_RET 0xD65F03C0u
#define GF16_XOR_AARCH64_SAVE_RESTORE_WORDS 10
#define GF16_XOR_AARCH64_MULTI_REGIONS 8
#define GF16_XOR_AARCH64_PACKED_INTERLEAVE 18
#define GF16_XOR_AARCH64_MODE_SET 1
#define GF16_XOR_AARCH64_MODE_APPLY 2
#define GF16_XOR_AARCH64_MAX_CODE_WORDS 4096
#define GF16_XOR_AARCH64_CACHE_ENTRIES 32
#define GF16_XOR_AARCH64_JIT_POOL_SIZE (128 * 1024)

#if defined(__clang__) && defined(__has_attribute)
# if __has_attribute(no_sanitize)
#  define GF16_XOR_AARCH64_NO_SAN_FN __attribute__((no_sanitize("function")))
# else
#  define GF16_XOR_AARCH64_NO_SAN_FN
# endif
#else
# define GF16_XOR_AARCH64_NO_SAN_FN
#endif

typedef void (*gf16_xor_aarch64_jit_probe_fn)(void);
typedef void (*gf16_xor_aarch64_jit_multi_fn)(void *HEDLEY_RESTRICT dst, const void *HEDLEY_RESTRICT srcPtrs, size_t len);
typedef void (*gf16_xor_aarch64_jit_single_fn)(void* dst, const void* src, size_t len);

static HEDLEY_ALWAYS_INLINE GF16_XOR_AARCH64_NO_SAN_FN void gf16_xor_aarch64_call_probe(gf16_xor_aarch64_jit_probe_fn fn) {
	fn();
}
static HEDLEY_ALWAYS_INLINE GF16_XOR_AARCH64_NO_SAN_FN void gf16_xor_aarch64_call_single(
	gf16_xor_aarch64_jit_single_fn fn, void* dst, const void* src, size_t len
) {
	fn(dst, src, len);
}
static HEDLEY_ALWAYS_INLINE GF16_XOR_AARCH64_NO_SAN_FN void gf16_xor_aarch64_call_multi(
	gf16_xor_aarch64_jit_multi_fn fn, void *HEDLEY_RESTRICT dst, const void *HEDLEY_RESTRICT srcPtrs, size_t len
) {
	fn(dst, srcPtrs, len);
}

struct gf16_xor_aarch64_scratch {
	uint16_t nibbleDeps[4][16][GF16_XOR_AARCH64_LANES];
};

struct gf16_xor_aarch64_cache_entry {
	uint8_t valid;
	uint8_t isMulti;
	uint8_t mode;
	uint8_t srcCount;
	unsigned srcScale;
	uint16_t coefficients[GF16_XOR_AARCH64_MULTI_REGIONS];
	size_t offset;
};

struct gf16_xor_aarch64_mutscratch {
	void* jitPage;
	size_t jitLen;
	uint8_t jitPoisoned;
	uint64_t lastSyncToken;
	size_t jitUsed;
	unsigned entryCount;
	struct gf16_xor_aarch64_cache_entry entries[GF16_XOR_AARCH64_CACHE_ENTRIES];
	uint32_t emitBuf[GF16_XOR_AARCH64_MAX_CODE_WORDS];
};

static uint64_t gf16_xor_aarch64_next_thread_token = 0;

static HEDLEY_ALWAYS_INLINE uint64_t gf16_xor_aarch64_thread_token(void) {
	static __thread uint64_t token = 0;
	if(!token)
		token = __atomic_add_fetch(&gf16_xor_aarch64_next_thread_token, 1u, __ATOMIC_RELAXED);
	return token;
}

static HEDLEY_ALWAYS_INLINE void gf16_xor_aarch64_sync_thread(struct gf16_xor_aarch64_mutscratch* cache) {
	uint64_t self = gf16_xor_aarch64_thread_token();
	if(cache->lastSyncToken != self) {
		__asm__ __volatile__("isb" ::: "memory");
		cache->lastSyncToken = self;
	}
}

struct gf16_xor_aarch64_call_ctx {
	const struct gf16_xor_aarch64_scratch* dep;
	struct gf16_xor_aarch64_mutscratch* mut;
};

typedef struct {
	uint64_t lo;
	uint64_t hi;
} gf16_xor_aarch64_vec;

static HEDLEY_ALWAYS_INLINE size_t gf16_xor_aarch64_jit_pagesize(void) {
	long pageSize = sysconf(_SC_PAGESIZE);
	return pageSize > 0 ? (size_t)pageSize : (size_t)16384;
}

static HEDLEY_ALWAYS_INLINE void* gf16_xor_aarch64_jit_alloc_pool(size_t minSize, size_t* len) {
	size_t pageSize = gf16_xor_aarch64_jit_pagesize();
	size_t poolLen = (minSize + pageSize - 1) & ~(pageSize - 1);
#if defined(__APPLE__)
	void* mem = mmap(NULL, poolLen, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE |
# ifdef MAP_ANONYMOUS
		MAP_ANONYMOUS |
# else
		MAP_ANON |
# endif
		MAP_JIT, -1, 0);
	if(mem == MAP_FAILED)
		return NULL;
	*len = poolLen;
	return mem;
#else
	void* mem = mmap(NULL, poolLen, PROT_READ | PROT_WRITE, MAP_PRIVATE |
# ifdef MAP_ANONYMOUS
		MAP_ANONYMOUS,
# else
		MAP_ANON,
# endif
		-1, 0);
	if(mem == MAP_FAILED)
		return NULL;
	*len = poolLen;
	return mem;
#endif
}

static HEDLEY_ALWAYS_INLINE void gf16_xor_aarch64_jit_free_pool(void* page, size_t len) {
	if(page)
		munmap(page, len);
}

#if defined(__APPLE__)
struct gf16_xor_aarch64_jit_write_ctx {
	uint8_t* poolBase;
	size_t poolLen;
	size_t offset;
	const void* src;
	size_t len;
};

#if defined(PTHREAD_JIT_WRITE_ALLOW_CALLBACKS_NP)
static int gf16_xor_aarch64_jit_write_callback(void* ctxPtr) {
	const struct gf16_xor_aarch64_jit_write_ctx* ctx = (const struct gf16_xor_aarch64_jit_write_ctx*)ctxPtr;
	if(!ctx || !ctx->poolBase || !ctx->src || ctx->len == 0)
		return -1;
	if(ctx->offset > ctx->poolLen || ctx->len > ctx->poolLen - ctx->offset)
		return -1;
	memcpy(ctx->poolBase + ctx->offset, ctx->src, ctx->len);
	return 0;
}
PTHREAD_JIT_WRITE_ALLOW_CALLBACKS_NP(gf16_xor_aarch64_jit_write_callback);
#endif

static HEDLEY_ALWAYS_INLINE void gf16_xor_aarch64_set_jit_wp(int enabled) {
# if defined(__has_builtin)
#  if __has_builtin(__builtin_available)
	if(__builtin_available(macOS 11.0, *)) {
		if(pthread_jit_write_protect_supported_np())
			pthread_jit_write_protect_np(enabled);
	}
#  else
	if(pthread_jit_write_protect_supported_np())
		pthread_jit_write_protect_np(enabled);
#  endif
# else
	if(pthread_jit_write_protect_supported_np())
		pthread_jit_write_protect_np(enabled);
# endif
}

static HEDLEY_ALWAYS_INLINE int gf16_xor_aarch64_jit_write_begin(void* page, size_t pageLen) {
	UNUSED(page); UNUSED(pageLen);
	gf16_xor_aarch64_set_jit_wp(0);
	return 1;
}

static HEDLEY_ALWAYS_INLINE int gf16_xor_aarch64_jit_write_end(void* page, size_t pageLen, void* dst, size_t len) {
	UNUSED(page); UNUSED(pageLen);
	gf16_xor_aarch64_set_jit_wp(1);
	sys_icache_invalidate(dst, len);
	return 1;
}
#else
static HEDLEY_ALWAYS_INLINE void gf16_xor_aarch64_jit_flush(void* dst, size_t len) {
# if defined(__GNUC__) || defined(__clang__)
	__builtin___clear_cache((char*)dst, (char*)dst + len);
# else
	UNUSED(dst); UNUSED(len);
# endif
}

static HEDLEY_ALWAYS_INLINE int gf16_xor_aarch64_jit_write_begin(void* page, size_t pageLen) {
	return mprotect(page, pageLen, PROT_READ | PROT_WRITE) == 0;
}

static HEDLEY_ALWAYS_INLINE int gf16_xor_aarch64_jit_write_end(void* page, size_t pageLen, void* dst, size_t len) {
	if(mprotect(page, pageLen, PROT_READ | PROT_EXEC) != 0)
		return 0;
	gf16_xor_aarch64_jit_flush(dst, len);
	return 1;
}
#endif

static HEDLEY_ALWAYS_INLINE int gf16_xor_aarch64_jit_copy(void* page, size_t pageLen, void* dst, const void* src, size_t len) {
	if(!page || !dst || !src || len == 0)
		return 0;
	size_t offset = (size_t)((const uint8_t*)dst - (const uint8_t*)page);
	if((const uint8_t*)dst < (const uint8_t*)page || offset > pageLen || len > pageLen - offset)
		return 0;
#if defined(__APPLE__) && defined(PTHREAD_JIT_WRITE_ALLOW_CALLBACKS_NP)
# if defined(__has_builtin)
#  if __has_builtin(__builtin_available)
	if(__builtin_available(macOS 11.4, *)) {
		struct gf16_xor_aarch64_jit_write_ctx ctx;
		ctx.poolBase = (uint8_t*)page;
		ctx.poolLen = pageLen;
		ctx.offset = offset;
		ctx.src = src;
		ctx.len = len;
		// Returns the callback's return value (0 on success, -1 on bounds failure).
		if(pthread_jit_write_with_callback_np(gf16_xor_aarch64_jit_write_callback, &ctx) == 0) {
			sys_icache_invalidate(dst, len);
			return 1;
		}
		return 0;
	}
#  endif
# endif
#endif
	if(!gf16_xor_aarch64_jit_write_begin(page, pageLen))
		return 0;
	memcpy(dst, src, len);
	return gf16_xor_aarch64_jit_write_end(page, pageLen, dst, len);
}

static int gf16_xor_aarch64_jit_probe(void) {
	size_t len = 0;
	void* page = gf16_xor_aarch64_jit_alloc_pool(sizeof(uint32_t), &len);
	if(!page)
		return 0;
	uint32_t retInstr = GF16_XOR_AARCH64_RET;
	if(!gf16_xor_aarch64_jit_copy(page, len, page, &retInstr, sizeof(retInstr))) {
		gf16_xor_aarch64_jit_free_pool(page, len);
		return 0;
	}
	gf16_xor_aarch64_call_probe((gf16_xor_aarch64_jit_probe_fn)page);
	gf16_xor_aarch64_jit_free_pool(page, len);
	return 1;
}

static void gf16_xor_aarch64_do_probe(void) {
	// Diagnostic toggle for comparing baseline NEON XOR lowering against EOR3 lowering.
	gf16_xor_aarch64_has_sha3 = CPU_HAS_NEON_SHA3 && !getenv("GF16_XOR_AARCH64_NO_EOR3");
	__atomic_store_n(&gf16_xor_available_aarch64, gf16_xor_aarch64_jit_probe(), __ATOMIC_RELEASE);
}

int gf16_xor_is_available_aarch64(void) {
	pthread_once(&gf16_xor_aarch64_probe_once, gf16_xor_aarch64_do_probe);
	return __atomic_load_n(&gf16_xor_available_aarch64, __ATOMIC_ACQUIRE);
}

static HEDLEY_ALWAYS_INLINE void gf16_xor_aarch64_build_masks_with_scratch(
	const struct gf16_xor_aarch64_scratch* scratch, uint16_t coefficient, uint16_t masks[GF16_XOR_AARCH64_LANES]
) {
	if(!scratch) {
		gf16_xor_aarch64_calc_masks(coefficient, masks);
		return;
	}
	memcpy(masks, scratch->nibbleDeps[0][coefficient & 0xfu], sizeof(uint16_t) * GF16_XOR_AARCH64_LANES);
	for(unsigned nibble=1; nibble<4; nibble++) {
		const uint16_t* dep = scratch->nibbleDeps[nibble][(coefficient >> (nibble*4)) & 0xfu];
		for(unsigned lane=0; lane<GF16_XOR_AARCH64_LANES; lane++)
			masks[lane] ^= dep[lane];
	}
}

static HEDLEY_ALWAYS_INLINE uint32_t gf16_xor_aarch64_emit_add_imm(unsigned rd, unsigned rn, unsigned imm12) {
	return 0x91000000u | ((imm12 & 0xfffu) << 10) | ((rn & 31u) << 5) | (rd & 31u);
}

static HEDLEY_ALWAYS_INLINE uint32_t gf16_xor_aarch64_emit_add_reg64(unsigned rd, unsigned rn, unsigned rm) {
	return 0x8B000000u | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u);
}

static HEDLEY_ALWAYS_INLINE uint32_t gf16_xor_aarch64_emit_movz64(unsigned rd, uint16_t imm16, unsigned hw) {
	return 0xD2800000u | ((hw & 3u) << 21) | ((uint32_t)imm16 << 5) | (rd & 31u);
}

static HEDLEY_ALWAYS_INLINE uint32_t gf16_xor_aarch64_emit_movk64(unsigned rd, uint16_t imm16, unsigned hw) {
	return 0xF2800000u | ((hw & 3u) << 21) | ((uint32_t)imm16 << 5) | (rd & 31u);
}

static HEDLEY_ALWAYS_INLINE uint32_t gf16_xor_aarch64_emit_sub_imm(unsigned rd, unsigned rn, unsigned imm12) {
	return 0xD1000000u | ((imm12 & 0xfffu) << 10) | ((rn & 31u) << 5) | (rd & 31u);
}

static HEDLEY_ALWAYS_INLINE uint32_t gf16_xor_aarch64_emit_subs_imm(unsigned rd, unsigned rn, unsigned imm12) {
	return 0xF1000000u | ((imm12 & 0xfffu) << 10) | ((rn & 31u) << 5) | (rd & 31u);
}

static HEDLEY_ALWAYS_INLINE uint32_t gf16_xor_aarch64_emit_ldr64(unsigned rt, unsigned rn, unsigned offsetBytes) {
	return 0xF9400000u | (((offsetBytes >> 3) & 0xfffu) << 10) | ((rn & 31u) << 5) | (rt & 31u);
}

static HEDLEY_ALWAYS_INLINE uint32_t gf16_xor_aarch64_emit_ldpq(unsigned vt, unsigned vt2, unsigned rn, unsigned offsetBytes) {
	return 0xAD400000u | (((offsetBytes >> 4) & 0x7fu) << 15) | ((vt2 & 31u) << 10) | ((rn & 31u) << 5) | (vt & 31u);
}

static HEDLEY_ALWAYS_INLINE uint32_t gf16_xor_aarch64_emit_stpq(unsigned vt, unsigned vt2, unsigned rn, unsigned offsetBytes) {
	return 0xAD000000u | (((offsetBytes >> 4) & 0x7fu) << 15) | ((vt2 & 31u) << 10) | ((rn & 31u) << 5) | (vt & 31u);
}

static HEDLEY_ALWAYS_INLINE uint32_t gf16_xor_aarch64_emit_eor16b(unsigned vd, unsigned vn, unsigned vm) {
	return 0x6E201C00u | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u);
}

static HEDLEY_ALWAYS_INLINE uint32_t gf16_xor_aarch64_emit_eor3_16b(unsigned vd, unsigned vn, unsigned vm, unsigned va) {
	return 0xCE000000u | ((va & 31u) << 10) | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u);
}

static HEDLEY_ALWAYS_INLINE uint32_t gf16_xor_aarch64_emit_mov16b(unsigned vd, unsigned vn) {
	return 0x4EA01C00u | ((vn & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u);
}

static HEDLEY_ALWAYS_INLINE uint32_t gf16_xor_aarch64_emit_b_cond(int32_t wordOffset, unsigned cond) {
	return 0x54000000u | ((((uint32_t)wordOffset) & 0x7ffffu) << 5) | (cond & 0xfu);
}

static HEDLEY_ALWAYS_INLINE void gf16_xor_aarch64_emit_save_preserved(uint32_t** code) {
	write32((*code)++, gf16_xor_aarch64_emit_sub_imm(31, 31, 128));
	for(unsigned lane=8; lane<16; lane += 2)
		write32((*code)++, gf16_xor_aarch64_emit_stpq(lane, lane+1, 31, (lane - 8) * GF16_XOR_AARCH64_WIDTH));
}

static HEDLEY_ALWAYS_INLINE void gf16_xor_aarch64_emit_restore_preserved(uint32_t** code) {
	for(unsigned lane=8; lane<16; lane += 2)
		write32((*code)++, gf16_xor_aarch64_emit_ldpq(lane, lane+1, 31, (lane - 8) * GF16_XOR_AARCH64_WIDTH));
	write32((*code)++, gf16_xor_aarch64_emit_add_imm(31, 31, 128));
}



static HEDLEY_ALWAYS_INLINE void* gf16_xor_aarch64_cache_lookup_single(
	const struct gf16_xor_aarch64_mutscratch* cache, uint16_t coefficient, uint8_t mode
) {
	for(unsigned i=0; i<cache->entryCount; i++) {
		const struct gf16_xor_aarch64_cache_entry* e = &cache->entries[i];
		if(e->valid && !e->isMulti && e->mode == mode && e->coefficients[0] == coefficient)
			return (uint8_t*)cache->jitPage + e->offset;
	}
	return NULL;
}

static HEDLEY_ALWAYS_INLINE void* gf16_xor_aarch64_cache_lookup_multi(
	const struct gf16_xor_aarch64_mutscratch* cache, unsigned srcCount,
	const uint16_t* coefficients, unsigned srcScale, uint8_t mode
) {
	for(unsigned i=0; i<cache->entryCount; i++) {
		const struct gf16_xor_aarch64_cache_entry* e = &cache->entries[i];
		if(!e->valid || !e->isMulti || e->srcCount != srcCount || e->srcScale != srcScale || e->mode != mode)
			continue;
		unsigned match = 1;
		for(unsigned srcIndex=0; srcIndex<srcCount; srcIndex++) {
			if(e->coefficients[srcIndex] != coefficients[srcIndex]) {
				match = 0;
				break;
			}
		}
		if(match)
			return (uint8_t*)cache->jitPage + e->offset;
	}
	return NULL;
}

static HEDLEY_ALWAYS_INLINE void* gf16_xor_aarch64_cache_insert(
	struct gf16_xor_aarch64_mutscratch* cache, uint8_t isMulti, uint8_t mode,
	unsigned srcCount, unsigned srcScale, const uint16_t* coefficients, size_t codeBytes
) {
	if(!cache->jitPage || cache->jitPoisoned || codeBytes > cache->jitLen)
		return NULL;
	size_t alignedBytes = (codeBytes + 15u) & ~(size_t)15u;
	if(alignedBytes > cache->jitLen)
		return NULL;
	if(cache->jitUsed + alignedBytes > cache->jitLen || cache->entryCount >= GF16_XOR_AARCH64_CACHE_ENTRIES) {
		cache->jitUsed = 0;
		cache->entryCount = 0;
		for(unsigned i=0; i<GF16_XOR_AARCH64_CACHE_ENTRIES; i++)
			cache->entries[i].valid = 0;
	}
	size_t offset = cache->jitUsed;
	void* slot = (uint8_t*)cache->jitPage + offset;
	if(!gf16_xor_aarch64_jit_copy(cache->jitPage, cache->jitLen, slot, cache->emitBuf, codeBytes)) {
#if !defined(__APPLE__)
		cache->jitPoisoned = 1;
#endif
		return NULL;
	}
	cache->lastSyncToken = gf16_xor_aarch64_thread_token();
	struct gf16_xor_aarch64_cache_entry* e = &cache->entries[cache->entryCount++];
	e->valid = 1;
	e->isMulti = isMulti;
	e->mode = mode;
	e->srcCount = (uint8_t)srcCount;
	e->srcScale = srcScale;
	memcpy(e->coefficients, coefficients, srcCount * sizeof(uint16_t));
	e->offset = offset;
	cache->jitUsed += alignedBytes;
	return slot;
}

static HEDLEY_ALWAYS_INLINE gf16_xor_aarch64_vec gf16_xor_aarch64_load_lane(const uint8_t* src, uint8_t lane) {
	gf16_xor_aarch64_vec value;
	value.lo = read64(src + lane*GF16_XOR_AARCH64_WIDTH);
	value.hi = read64(src + lane*GF16_XOR_AARCH64_WIDTH + 8);
	return value;
}

static HEDLEY_ALWAYS_INLINE void gf16_xor_aarch64_store_regs(
	uint8_t* dst, const gf16_xor_aarch64_vec regs[GF16_XOR_AARCH64_LANES]
) {
	for(uint8_t lane=0; lane<GF16_XOR_AARCH64_LANES; lane++) {
		write64(dst + lane*GF16_XOR_AARCH64_WIDTH, regs[lane].lo);
		write64(dst + lane*GF16_XOR_AARCH64_WIDTH + 8, regs[lane].hi);
	}
}

static HEDLEY_ALWAYS_INLINE void gf16_xor_aarch64_apply_mask_to_reg(
	gf16_xor_aarch64_vec* dst, uint16_t mask, const uint8_t* src
) {
	while(mask) {
		uint8_t lane = (uint8_t)__builtin_ctz(mask);
		gf16_xor_aarch64_vec srcLane = gf16_xor_aarch64_load_lane(src, lane);
		dst->lo ^= srcLane.lo;
		dst->hi ^= srcLane.hi;
		mask &= (uint16_t)(mask - 1);
	}
}

static HEDLEY_ALWAYS_INLINE void gf16_xor_aarch64_execute_masks(
	const uint16_t masks[GF16_XOR_AARCH64_LANES], uint8_t* dst, const uint8_t* src, int apply
) {
	gf16_xor_aarch64_vec regs[GF16_XOR_AARCH64_LANES];
	for(uint8_t lane=0; lane<GF16_XOR_AARCH64_LANES; lane++) {
		if(apply)
			regs[lane] = gf16_xor_aarch64_load_lane(dst, lane);
		else
			regs[lane].lo = regs[lane].hi = 0;
		gf16_xor_aarch64_apply_mask_to_reg(&regs[lane], masks[lane], src);
	}
	gf16_xor_aarch64_store_regs(dst, regs);
}

static HEDLEY_ALWAYS_INLINE void gf16_xor_aarch64_execute_masks_multi_apply(
	unsigned srcCount, const uint16_t masks[][GF16_XOR_AARCH64_LANES], uint8_t* dst, const uint8_t* const* srcList
) {
	gf16_xor_aarch64_vec regs[GF16_XOR_AARCH64_LANES];
	for(uint8_t lane=0; lane<GF16_XOR_AARCH64_LANES; lane++)
		regs[lane] = gf16_xor_aarch64_load_lane(dst, lane);
	for(unsigned srcIndex=0; srcIndex<srcCount; srcIndex++) {
		for(uint8_t lane=0; lane<GF16_XOR_AARCH64_LANES; lane++)
			gf16_xor_aarch64_apply_mask_to_reg(&regs[lane], masks[srcIndex][lane], srcList[srcIndex]);
	}
	gf16_xor_aarch64_store_regs(dst, regs);
}

// Pure NEON 8x8 bit-transpose on two 8x8 matrices packed in a uint64x2_t (no GPR crossings).
static HEDLEY_ALWAYS_INLINE uint64x2_t gf16_xor_aarch64_transpose8x8_u64x2(uint64x2_t x) {
	const uint64x2_t m0 = vdupq_n_u64(UINT64_C(0x00AA00AA00AA00AA));
	const uint64x2_t m1 = vdupq_n_u64(UINT64_C(0x0000CCCC0000CCCC));
	const uint64x2_t m2 = vdupq_n_u64(UINT64_C(0x00000000F0F0F0F0));
	uint64x2_t t;
	t = vandq_u64(veorq_u64(x, vshrq_n_u64(x, 7)), m0);
	x = veorq_u64(veorq_u64(x, t), vshlq_n_u64(t, 7));
	t = vandq_u64(veorq_u64(x, vshrq_n_u64(x, 14)), m1);
	x = veorq_u64(veorq_u64(x, t), vshlq_n_u64(t, 14));
	t = vandq_u64(veorq_u64(x, vshrq_n_u64(x, 28)), m2);
	x = veorq_u64(veorq_u64(x, t), vshlq_n_u64(t, 28));
	return x;
}

static HEDLEY_ALWAYS_INLINE uint16x8_t gf16_xor_aarch64_pack_byte_bitmasks(uint8x16_t bytes) {
	uint8x16_t t = vrev64q_u8(vreinterpretq_u8_u64(gf16_xor_aarch64_transpose8x8_u64x2(vreinterpretq_u64_u8(bytes))));
	return vreinterpretq_u16_u8(vzip1q_u8(t, vextq_u8(t, t, 8)));
}

static HEDLEY_ALWAYS_INLINE uint8x16_t gf16_xor_aarch64_unpack_byte_bitmasks(uint16x8_t packed) {
	uint8x16_t b = vreinterpretq_u8_u16(packed);
	uint8x16_t lo = vuzp1q_u8(b, b);
	uint8x16_t hi = vuzp2q_u8(b, b);
	uint8x16_t t = vrev64q_u8(vcombine_u8(vget_low_u8(lo), vget_low_u8(hi)));
	return vreinterpretq_u8_u64(gf16_xor_aarch64_transpose8x8_u64x2(vreinterpretq_u64_u8(t)));
}

static HEDLEY_ALWAYS_INLINE uint64x2x2_t gf16_xor_aarch64_trnq_u64(uint64x2_t a, uint64x2_t b) {
	uint64x2x2_t result;
	result.val[0] = vcombine_u64(vget_low_u64(a), vget_low_u64(b));
	result.val[1] = vcombine_u64(vget_high_u64(a), vget_high_u64(b));
	return result;
}

static HEDLEY_ALWAYS_INLINE void gf16_xor_aarch64_transpose8x8_u16(uint16x8_t rows[8]) {
	uint16x8x2_t stage0_01 = vtrnq_u16(rows[0], rows[1]);
	uint16x8x2_t stage0_23 = vtrnq_u16(rows[2], rows[3]);
	uint16x8x2_t stage0_45 = vtrnq_u16(rows[4], rows[5]);
	uint16x8x2_t stage0_67 = vtrnq_u16(rows[6], rows[7]);
	uint32x4x2_t stage1_0123_even = vtrnq_u32(vreinterpretq_u32_u16(stage0_01.val[0]), vreinterpretq_u32_u16(stage0_23.val[0]));
	uint32x4x2_t stage1_0123_odd = vtrnq_u32(vreinterpretq_u32_u16(stage0_01.val[1]), vreinterpretq_u32_u16(stage0_23.val[1]));
	uint32x4x2_t stage1_4567_even = vtrnq_u32(vreinterpretq_u32_u16(stage0_45.val[0]), vreinterpretq_u32_u16(stage0_67.val[0]));
	uint32x4x2_t stage1_4567_odd = vtrnq_u32(vreinterpretq_u32_u16(stage0_45.val[1]), vreinterpretq_u32_u16(stage0_67.val[1]));
	uint64x2x2_t stage2_04 = gf16_xor_aarch64_trnq_u64(vreinterpretq_u64_u32(stage1_0123_even.val[0]), vreinterpretq_u64_u32(stage1_4567_even.val[0]));
	uint64x2x2_t stage2_26 = gf16_xor_aarch64_trnq_u64(vreinterpretq_u64_u32(stage1_0123_even.val[1]), vreinterpretq_u64_u32(stage1_4567_even.val[1]));
	uint64x2x2_t stage2_15 = gf16_xor_aarch64_trnq_u64(vreinterpretq_u64_u32(stage1_0123_odd.val[0]), vreinterpretq_u64_u32(stage1_4567_odd.val[0]));
	uint64x2x2_t stage2_37 = gf16_xor_aarch64_trnq_u64(vreinterpretq_u64_u32(stage1_0123_odd.val[1]), vreinterpretq_u64_u32(stage1_4567_odd.val[1]));
	rows[0] = vreinterpretq_u16_u64(stage2_04.val[0]);
	rows[1] = vreinterpretq_u16_u64(stage2_15.val[0]);
	rows[2] = vreinterpretq_u16_u64(stage2_26.val[0]);
	rows[3] = vreinterpretq_u16_u64(stage2_37.val[0]);
	rows[4] = vreinterpretq_u16_u64(stage2_04.val[1]);
	rows[5] = vreinterpretq_u16_u64(stage2_15.val[1]);
	rows[6] = vreinterpretq_u16_u64(stage2_26.val[1]);
	rows[7] = vreinterpretq_u16_u64(stage2_37.val[1]);
}

static HEDLEY_ALWAYS_INLINE void gf16_xor_aarch64_add_transformed(
	uint8_t *HEDLEY_RESTRICT dstEnd, const uint8_t *HEDLEY_RESTRICT srcEnd, size_t len, unsigned srcScale
) {
	ASSUME((len & (sizeof(uint8x16_t)*2 - 1)) == 0);
	ASSUME(srcScale == 1);
	for(intptr_t ptr = -(intptr_t)len; ptr; ptr += sizeof(uint8x16_t)*2) {
		uint8x16x2_t dst = vld1q_u8_x2_align(dstEnd + ptr);
		uint8x16x2_t src = _vld1q_u8_x2(srcEnd + ptr*srcScale);
		dst.val[0] = veorq_u8(dst.val[0], src.val[0]);
		dst.val[1] = veorq_u8(dst.val[1], src.val[1]);
		vst1q_u8_x2_align(dstEnd + ptr, dst);
	}
}

#ifdef PARPAR_INVERT_SUPPORT
static HEDLEY_ALWAYS_INLINE void gf16_xor_aarch64_run_set_blocks(
	void* dst, const void* src, size_t len, const uint16_t masks[GF16_XOR_AARCH64_LANES]
) {
	uint8_t* out = (uint8_t*)dst + len;
	const uint8_t* in = (const uint8_t*)src + len;
	for(intptr_t ptr = -(intptr_t)len; ptr; ptr += GF16_XOR_AARCH64_STRIDE)
		gf16_xor_aarch64_execute_masks(masks, out + ptr, in + ptr, 0);
}
#endif

static HEDLEY_ALWAYS_INLINE void gf16_xor_aarch64_run_apply_blocks(
	void *HEDLEY_RESTRICT dst, const void *HEDLEY_RESTRICT src, size_t len, const uint16_t masks[GF16_XOR_AARCH64_LANES]
) {
	uint8_t* out = (uint8_t*)dst + len;
	const uint8_t* in = (const uint8_t*)src + len;
	for(intptr_t ptr = -(intptr_t)len; ptr; ptr += GF16_XOR_AARCH64_STRIDE)
		gf16_xor_aarch64_execute_masks(masks, out + ptr, in + ptr, 1);
}

static HEDLEY_ALWAYS_INLINE unsigned gf16_xor_aarch64_mask_emit_words(uint16_t mask, int apply) {
	unsigned count = (unsigned)__builtin_popcount(mask);
	if(!count)
		return apply ? 0 : 1;
	if(!gf16_xor_aarch64_has_sha3)
		return count;
	if(apply)
		return (count + 1) >> 1;
	if(count <= 2)
		return 1;
	count -= 3;
	return 1 + (count >> 1) + (count & 1);
}

// Note: in both MODE_SET and MODE_APPLY, all 32 NEON registers are heavily occupied
// (v0..v15 dst, v16..v31 src), so cross-lane XOR CSE is intentionally omitted to avoid spills.
static HEDLEY_ALWAYS_INLINE void gf16_xor_aarch64_emit_xor_mask(
	uint32_t** code, unsigned dst, uint16_t mask, int apply
) {
	if(!mask) {
		if(!apply)
			write32((*code)++, gf16_xor_aarch64_emit_eor16b(dst, dst, dst));
		return;
	}
	uint8_t srcLanes[GF16_XOR_AARCH64_LANES];
	unsigned srcCount = 0;
	while(mask) {
		srcLanes[srcCount++] = (uint8_t)(16 + __builtin_ctz(mask));
		mask &= (uint16_t)(mask - 1);
	}
	if(apply) {
		if(gf16_xor_aarch64_has_sha3 && srcCount >= 2) {
			unsigned srcIndex = 0;
			for(; srcIndex+1<srcCount; srcIndex += 2)
				write32((*code)++, gf16_xor_aarch64_emit_eor3_16b(dst, dst, srcLanes[srcIndex], srcLanes[srcIndex+1]));
			if(srcIndex < srcCount)
				write32((*code)++, gf16_xor_aarch64_emit_eor16b(dst, dst, srcLanes[srcIndex]));
		} else {
			for(unsigned srcIndex=0; srcIndex<srcCount; srcIndex++)
				write32((*code)++, gf16_xor_aarch64_emit_eor16b(dst, dst, srcLanes[srcIndex]));
		}
		return;
	}
	if(srcCount == 1) {
		write32((*code)++, gf16_xor_aarch64_emit_mov16b(dst, srcLanes[0]));
	} else if(srcCount == 2) {
		write32((*code)++, gf16_xor_aarch64_emit_eor16b(dst, srcLanes[0], srcLanes[1]));
	} else if(gf16_xor_aarch64_has_sha3) {
		write32((*code)++, gf16_xor_aarch64_emit_eor3_16b(dst, srcLanes[0], srcLanes[1], srcLanes[2]));
		unsigned srcIndex = 3;
		for(; srcIndex+1<srcCount; srcIndex += 2)
			write32((*code)++, gf16_xor_aarch64_emit_eor3_16b(dst, dst, srcLanes[srcIndex], srcLanes[srcIndex+1]));
		if(srcIndex < srcCount)
			write32((*code)++, gf16_xor_aarch64_emit_eor16b(dst, dst, srcLanes[srcIndex]));
	} else {
		write32((*code)++, gf16_xor_aarch64_emit_eor16b(dst, srcLanes[0], srcLanes[1]));
		for(unsigned srcIndex=2; srcIndex<srcCount; srcIndex++)
			write32((*code)++, gf16_xor_aarch64_emit_eor16b(dst, dst, srcLanes[srcIndex]));
	}
}

static HEDLEY_ALWAYS_INLINE int gf16_xor_aarch64_stride_scale(unsigned srcScale, unsigned* scaledStride) {
	if(srcScale > UINT_MAX / GF16_XOR_AARCH64_STRIDE)
		return 0;
	*scaledStride = GF16_XOR_AARCH64_STRIDE * srcScale;
	return 1;
}

static HEDLEY_ALWAYS_INLINE unsigned gf16_xor_aarch64_multi_src_reg(unsigned srcIndex) {
	ASSUME(srcIndex < GF16_XOR_AARCH64_MULTI_REGIONS);
	return 9 + srcIndex;
}

static HEDLEY_ALWAYS_INLINE void* gf16_xor_aarch64_get_single_jit(
	const struct gf16_xor_aarch64_scratch* scratch, struct gf16_xor_aarch64_mutscratch* cache,
	uint16_t coefficient, uint8_t mode
) {
	if(!cache->jitPage)
		return NULL;
	void* cached = gf16_xor_aarch64_cache_lookup_single(cache, coefficient, mode);
	if(cached)
		return cached;

	uint16_t masks[GF16_XOR_AARCH64_LANES];
	gf16_xor_aarch64_build_masks_with_scratch(scratch, coefficient, masks);
	int apply = (mode == GF16_XOR_AARCH64_MODE_APPLY);
	size_t words = GF16_XOR_AARCH64_SAVE_RESTORE_WORDS + 8 + 8 + 5;
	if(apply)
		words += 8;
	for(unsigned lane=0; lane<GF16_XOR_AARCH64_LANES; lane++)
		words += gf16_xor_aarch64_mask_emit_words(masks[lane], apply);
	if(words > GF16_XOR_AARCH64_MAX_CODE_WORDS || words * sizeof(uint32_t) > cache->jitLen)
		return NULL;

	uint32_t* code = cache->emitBuf;
	gf16_xor_aarch64_emit_save_preserved(&code);
	uint32_t* loop = code;
	for(unsigned lane=0; lane<GF16_XOR_AARCH64_LANES; lane += 2)
		write32(code++, gf16_xor_aarch64_emit_ldpq(16 + lane, 16 + lane + 1, 1, lane*GF16_XOR_AARCH64_WIDTH));
	if(apply) {
		for(unsigned lane=0; lane<GF16_XOR_AARCH64_LANES; lane += 2)
			write32(code++, gf16_xor_aarch64_emit_ldpq(lane, lane+1, 0, lane*GF16_XOR_AARCH64_WIDTH));
	}
	for(unsigned lane=0; lane<GF16_XOR_AARCH64_LANES; lane++)
		gf16_xor_aarch64_emit_xor_mask(&code, lane, masks[lane], apply);
	for(unsigned lane=0; lane<GF16_XOR_AARCH64_LANES; lane += 2)
		write32(code++, gf16_xor_aarch64_emit_stpq(lane, lane+1, 0, lane*GF16_XOR_AARCH64_WIDTH));
	write32(code++, gf16_xor_aarch64_emit_add_imm(0, 0, GF16_XOR_AARCH64_STRIDE));
	write32(code++, gf16_xor_aarch64_emit_add_imm(1, 1, GF16_XOR_AARCH64_STRIDE));
	write32(code++, gf16_xor_aarch64_emit_subs_imm(2, 2, GF16_XOR_AARCH64_STRIDE));
	int32_t branchOffset = (int32_t)(loop - code);
	write32(code++, gf16_xor_aarch64_emit_b_cond(branchOffset, 1));
	gf16_xor_aarch64_emit_restore_preserved(&code);
	write32(code++, GF16_XOR_AARCH64_RET);

	size_t codeBytes = (size_t)((uint8_t*)code - (uint8_t*)cache->emitBuf);
	ASSUME(codeBytes <= words * sizeof(uint32_t));
	return gf16_xor_aarch64_cache_insert(cache, 0, mode, 1, 1, &coefficient, codeBytes);
}

static HEDLEY_ALWAYS_INLINE void* gf16_xor_aarch64_get_multi_jit(
	const struct gf16_xor_aarch64_scratch* scratch, struct gf16_xor_aarch64_mutscratch* cache,
	unsigned srcCount, const uint16_t* coefficients, unsigned srcScale, uint8_t mode
) {
	if(!cache->jitPage || cache->jitPoisoned || srcCount == 0 || srcCount > GF16_XOR_AARCH64_MULTI_REGIONS)
		return NULL;
	void* cached = gf16_xor_aarch64_cache_lookup_multi(cache, srcCount, coefficients, srcScale, mode);
	if(cached)
		return cached;

	unsigned scaledStride;
	if(!gf16_xor_aarch64_stride_scale(srcScale, &scaledStride))
		return NULL;

	uint16_t masks[GF16_XOR_AARCH64_MULTI_REGIONS][GF16_XOR_AARCH64_LANES];
	int applyMode = (mode == GF16_XOR_AARCH64_MODE_APPLY);
	size_t words = GF16_XOR_AARCH64_SAVE_RESTORE_WORDS + srcCount + 2 + 8 + 4;
	if(applyMode)
		words += 8;
	for(unsigned srcIndex=0; srcIndex<srcCount; srcIndex++) {
		gf16_xor_aarch64_build_masks_with_scratch(scratch, coefficients[srcIndex], masks[srcIndex]);
		int applySrc = applyMode || (srcIndex > 0);
		words += 1 + 8 + 1;
		for(unsigned lane=0; lane<GF16_XOR_AARCH64_LANES; lane++)
			words += gf16_xor_aarch64_mask_emit_words(masks[srcIndex][lane], applySrc);
	}
	if(words > GF16_XOR_AARCH64_MAX_CODE_WORDS || words * sizeof(uint32_t) > cache->jitLen)
		return NULL;

	uint32_t* code = cache->emitBuf;
	gf16_xor_aarch64_emit_save_preserved(&code);
	for(unsigned srcIndex=0; srcIndex<srcCount; srcIndex++)
		write32(code++, gf16_xor_aarch64_emit_ldr64(gf16_xor_aarch64_multi_src_reg(srcIndex), 1, srcIndex * sizeof(void*)));
	// Hoist scaledStride into scratch register x8 once before the loop.
	write32(code++, gf16_xor_aarch64_emit_movz64(8, (uint16_t)(scaledStride & 0xffffu), 0));
	if(scaledStride >> 16)
		write32(code++, gf16_xor_aarch64_emit_movk64(8, (uint16_t)((scaledStride >> 16) & 0xffffu), 1));

	uint32_t* loop = code;
	if(applyMode) {
		for(unsigned lane=0; lane<GF16_XOR_AARCH64_LANES; lane += 2)
			write32(code++, gf16_xor_aarch64_emit_ldpq(lane, lane+1, 0, lane*GF16_XOR_AARCH64_WIDTH));
	}
	for(unsigned srcIndex=0; srcIndex<srcCount; srcIndex++) {
		unsigned srcReg = gf16_xor_aarch64_multi_src_reg(srcIndex);
		int applySrc = applyMode || (srcIndex > 0);
		for(unsigned lane=0; lane<GF16_XOR_AARCH64_LANES; lane += 2)
			write32(code++, gf16_xor_aarch64_emit_ldpq(16 + lane, 16 + lane + 1, srcReg, lane * GF16_XOR_AARCH64_WIDTH));
		for(unsigned lane=0; lane<GF16_XOR_AARCH64_LANES; lane++)
			gf16_xor_aarch64_emit_xor_mask(&code, lane, masks[srcIndex][lane], applySrc);
	}
	for(unsigned lane=0; lane<GF16_XOR_AARCH64_LANES; lane += 2)
		write32(code++, gf16_xor_aarch64_emit_stpq(lane, lane+1, 0, lane*GF16_XOR_AARCH64_WIDTH));
	write32(code++, gf16_xor_aarch64_emit_add_imm(0, 0, GF16_XOR_AARCH64_STRIDE));
	for(unsigned srcIndex=0; srcIndex<srcCount; srcIndex++) {
		unsigned srcReg = gf16_xor_aarch64_multi_src_reg(srcIndex);
		write32(code++, gf16_xor_aarch64_emit_add_reg64(srcReg, srcReg, 8));
	}
	write32(code++, gf16_xor_aarch64_emit_subs_imm(2, 2, GF16_XOR_AARCH64_STRIDE));
	int32_t branchOffset = (int32_t)(loop - code);
	write32(code++, gf16_xor_aarch64_emit_b_cond(branchOffset, 1));
	gf16_xor_aarch64_emit_restore_preserved(&code);
	write32(code++, GF16_XOR_AARCH64_RET);

	size_t codeBytes = (size_t)((uint8_t*)code - (uint8_t*)cache->emitBuf);
	ASSUME(codeBytes <= words * sizeof(uint32_t));
	return gf16_xor_aarch64_cache_insert(cache, 1, mode, srcCount, srcScale, coefficients, codeBytes);
}

// Loads all 256 input bytes before writing any output byte, so dst == src is safe.
static HEDLEY_ALWAYS_INLINE void gf16_xor_prepare_block_impl(void* dst, const void* src) {
	uint16_t* out = (uint16_t*)dst;
	const uint8_t* in = (const uint8_t*)src;
	uint16x8_t hiRows[8];
	uint16x8_t loRows[8];
	for(unsigned group=0; group<8; group++) {
		uint8x16x2_t bytes = vld2q_u8(in + group * 32);
		loRows[group] = gf16_xor_aarch64_pack_byte_bitmasks(bytes.val[0]);
		hiRows[group] = gf16_xor_aarch64_pack_byte_bitmasks(bytes.val[1]);
	}
	gf16_xor_aarch64_transpose8x8_u16(hiRows);
	gf16_xor_aarch64_transpose8x8_u16(loRows);
	for(unsigned row=0; row<8; row++) {
		vst1q_u16(out + row*8, hiRows[row]);
		vst1q_u16(out + 64 + row*8, loRows[row]);
	}
}

static HEDLEY_ALWAYS_INLINE void gf16_xor_prepare_block_aarch64(void *HEDLEY_RESTRICT dst, const void *HEDLEY_RESTRICT src) {
	gf16_xor_prepare_block_impl(dst, src);
}

#ifdef PARPAR_INVERT_SUPPORT
static HEDLEY_ALWAYS_INLINE void gf16_xor_prepare_block_insitu_aarch64(void* dst, const void* src) {
	gf16_xor_prepare_block_impl(dst, src);
}
#endif

static HEDLEY_ALWAYS_INLINE void gf16_xor_prepare_blocku_aarch64(void *HEDLEY_RESTRICT dst, const void *HEDLEY_RESTRICT src, size_t remaining) {
	uint8_t tmp[GF16_XOR_AARCH64_STRIDE];
	memset(tmp, 0, sizeof(tmp));
	memcpy(tmp, src, remaining);
	gf16_xor_prepare_block_impl(dst, tmp);
}

// Loads all 256 input bytes before writing any output byte, so dst == src is safe.
static HEDLEY_ALWAYS_INLINE void gf16_xor_finish_copy_block_impl(void* dst, const void* src) {
	const uint16_t* in = (const uint16_t*)src;
	uint8_t* out = (uint8_t*)dst;
	uint16x8_t hiRows[8];
	uint16x8_t loRows[8];
	for(unsigned row=0; row<8; row++) {
		hiRows[row] = vld1q_u16(in + row*8);
		loRows[row] = vld1q_u16(in + 64 + row*8);
	}
	gf16_xor_aarch64_transpose8x8_u16(hiRows);
	gf16_xor_aarch64_transpose8x8_u16(loRows);
	for(unsigned group=0; group<8; group++) {
		uint8x16x2_t bytes;
		bytes.val[0] = gf16_xor_aarch64_unpack_byte_bitmasks(loRows[group]);
		bytes.val[1] = gf16_xor_aarch64_unpack_byte_bitmasks(hiRows[group]);
		vst2q_u8(out + group * 32, bytes);
	}
}

static void gf16_xor_finish_block_aarch64(void *HEDLEY_RESTRICT dst) {
	gf16_xor_finish_copy_block_impl(dst, dst);
}

static HEDLEY_ALWAYS_INLINE void gf16_xor_finish_copy_block_aarch64(void *HEDLEY_RESTRICT dst, const void *HEDLEY_RESTRICT src) {
	gf16_xor_finish_copy_block_impl(dst, src);
}

static HEDLEY_ALWAYS_INLINE void gf16_xor_finish_copy_blocku_aarch64(void *HEDLEY_RESTRICT dst, const void *HEDLEY_RESTRICT src, size_t bytes) {
	uint8_t block[GF16_XOR_AARCH64_STRIDE];
	gf16_xor_finish_copy_block_impl(block, src);
	memcpy(dst, block, bytes);
}

static HEDLEY_ALWAYS_INLINE void gf16_xor_checksum_prepare_aarch64(
	void *HEDLEY_RESTRICT dst, void *HEDLEY_RESTRICT checksum, const size_t blockLen, gf16_transform_block_rst prepareBlock
) {
	ASSUME(blockLen == GF16_XOR_AARCH64_STRIDE);
	UNUSED(blockLen);
	ALIGN_TO(16, uint8_t tmp[GF16_XOR_AARCH64_STRIDE]);
	memset(tmp, 0, sizeof(tmp));
	vst1q_u8(tmp, gf16_checksum_load(checksum));
	prepareBlock(dst, tmp);
}

#ifdef PARPAR_INVERT_SUPPORT
void gf16_xor_prepare_aarch64(void* dst, const void* src, size_t srcLen) {
	if(dst == src)
		gf16_prepare(dst, src, srcLen, GF16_XOR_AARCH64_STRIDE, &gf16_xor_prepare_block_insitu_aarch64, &gf16_xor_prepare_blocku_aarch64);
	else
		gf16_prepare(dst, src, srcLen, GF16_XOR_AARCH64_STRIDE, &gf16_xor_prepare_block_aarch64, &gf16_xor_prepare_blocku_aarch64);
}

void gf16_xor_finish_aarch64(void *HEDLEY_RESTRICT dst, size_t len) {
	gf16_finish(dst, len, GF16_XOR_AARCH64_STRIDE, &gf16_xor_finish_block_aarch64);
}

uint16_t gf16_xor16_replace_word_aarch64(void* data, size_t index, uint16_t newValue) {
	uint16_t* base = (uint16_t*)data + (index >> 7) * GF16_XOR_AARCH64_WORDS;
	unsigned group = (unsigned)((index >> 4) & 7);
	uint16_t wordMask = (uint16_t)(1u << (index & 15));
	uint16_t oldValue = 0;
	for(unsigned lane=0; lane<8; lane++) {
		uint16_t word = base[lane*8 + group];
		oldValue <<= 1;
		oldValue |= !!(word & wordMask);
		if(newValue & (uint16_t)(1u << (15 - lane)))
			base[lane*8 + group] = word | wordMask;
		else
			base[lane*8 + group] = word & (uint16_t)~wordMask;
	}
	for(unsigned lane=0; lane<8; lane++) {
		uint16_t word = base[64 + lane*8 + group];
		oldValue <<= 1;
		oldValue |= !!(word & wordMask);
		if(newValue & (uint16_t)(1u << (7 - lane)))
			base[64 + lane*8 + group] = word | wordMask;
		else
			base[64 + lane*8 + group] = word & (uint16_t)~wordMask;
	}
	return oldValue;
}
#endif

static HEDLEY_ALWAYS_INLINE void gf16_xor_muladd_x_aarch64(
	const void *HEDLEY_RESTRICT ctxPtr,
	GF16_BLKMAC_SRCDSTLIST,
	size_t len, const uint16_t *HEDLEY_RESTRICT coefficients,
	const int doPrefetch, const char* _pf
) {
	const struct gf16_xor_aarch64_call_ctx* ctx = (const struct gf16_xor_aarch64_call_ctx*)ctxPtr;
	const struct gf16_xor_aarch64_scratch* depScratch = ctx->dep;
	struct gf16_xor_aarch64_mutscratch* cache = ctx->mut;
	GF16_BLKMAC_SRCDST_UNUSED(18, 1);
	UNUSED(dstScale); UNUSED(doPrefetch); UNUSED(_pf);
	if(len == 0)
		return;
	uint8_t *HEDLEY_RESTRICT _dst = _dst1;
	const uint8_t* srcList[18] = {
		_src1, _src2, _src3, _src4, _src5, _src6, _src7, _src8, _src9,
		_src10, _src11, _src12, _src13, _src14, _src15, _src16, _src17, _src18
	};


	unsigned addIndices[18];
	unsigned addCount = 0;
	uint16_t activeCoefficients[18];
	unsigned activeIndices[18];
	unsigned activeCount = 0;
	unsigned fallbackStart = 0;
	for(int srcIndex=0; srcIndex<srcCount; srcIndex++) {
		if(!coefficients[srcIndex])
			continue;
		if(srcScale == 1 && coefficients[srcIndex] == 1) {
			addIndices[addCount++] = (unsigned)srcIndex;
			continue;
		}
		activeCoefficients[activeCount] = coefficients[srcIndex];
		activeIndices[activeCount] = (unsigned)srcIndex;
		activeCount++;
	}

	if(addCount && activeCount) {
		for(unsigned addIndex=0; addIndex<addCount; addIndex++) {
			activeCoefficients[activeCount] = 1;
			activeIndices[activeCount] = addIndices[addIndex];
			activeCount++;
		}
		addCount = 0;
	}

	if(addCount) {
		for(unsigned addIndex=0; addIndex<addCount; addIndex++)
			gf16_xor_aarch64_add_transformed(_dst, srcList[addIndices[addIndex]], len, srcScale);
	}

	if(cache && activeCount) {
		if(cache->jitPage) {
			uint8_t* dstBase = _dst - len;
			unsigned activeIndex = 0;
			for(; activeIndex<activeCount; activeIndex += GF16_XOR_AARCH64_MULTI_REGIONS) {
				unsigned chunkCount = activeCount - activeIndex;
				if(chunkCount > GF16_XOR_AARCH64_MULTI_REGIONS)
					chunkCount = GF16_XOR_AARCH64_MULTI_REGIONS;
				void* fn = gf16_xor_aarch64_get_multi_jit(depScratch, cache, chunkCount, activeCoefficients + activeIndex, srcScale, GF16_XOR_AARCH64_MODE_APPLY);
				if(!fn)
					break;
				const uint8_t* baseSrcList[GF16_XOR_AARCH64_MULTI_REGIONS];
				for(unsigned chunkIndex=0; chunkIndex<chunkCount; chunkIndex++) {
					unsigned srcIndex = activeIndices[activeIndex + chunkIndex];
					baseSrcList[chunkIndex] = srcList[srcIndex] - len*srcScale;
				}
				gf16_xor_aarch64_call_multi((gf16_xor_aarch64_jit_multi_fn)fn, dstBase, baseSrcList, len);
			}
			if(activeIndex >= activeCount)
				return;
			fallbackStart = activeIndex;
		}
		if(srcScale == 1) {
			uint8_t* dstBase = _dst - len;
			for(unsigned srcIndex=fallbackStart; srcIndex<activeCount; srcIndex++) {
				gf16_xor_jit_muladd_aarch64(
					depScratch,
					dstBase,
					srcList[activeIndices[srcIndex]] - len,
					len,
					activeCoefficients[srcIndex],
					cache
				);
			}
			return;
		}
	}

	if(activeCount <= fallbackStart)
		return;

	uint16_t activeMasks[18][GF16_XOR_AARCH64_LANES];
	for(unsigned activeIndex=fallbackStart; activeIndex<activeCount; activeIndex++)
		gf16_xor_aarch64_build_masks_with_scratch(depScratch, activeCoefficients[activeIndex], activeMasks[activeIndex]);

	for(intptr_t ptr = -(intptr_t)len; ptr; ptr += GF16_XOR_AARCH64_STRIDE) {
		uint8_t* dst = _dst + ptr;
		const uint8_t* blockSrcList[18];
		for(unsigned srcIndex=fallbackStart; srcIndex<activeCount; srcIndex++)
			blockSrcList[srcIndex] = srcList[activeIndices[srcIndex]] + ptr*srcScale;
		gf16_xor_aarch64_execute_masks_multi_apply(activeCount - fallbackStart, activeMasks + fallbackStart, dst, blockSrcList + fallbackStart);
	}
}

#ifdef PARPAR_INVERT_SUPPORT
void gf16_xor_jit_mul_aarch64(const void *HEDLEY_RESTRICT scratch, void* dst, const void* src, size_t len, uint16_t coefficient, void *HEDLEY_RESTRICT mutScratch) {
	if(len == 0)
		return;
	if(coefficient == 0) {
		memset(dst, 0, len);
		return;
	}
	const struct gf16_xor_aarch64_scratch* depScratch = (const struct gf16_xor_aarch64_scratch*)scratch;
	if(mutScratch) {
		struct gf16_xor_aarch64_mutscratch* cache = (struct gf16_xor_aarch64_mutscratch*)mutScratch;
		void* fn = gf16_xor_aarch64_get_single_jit(depScratch, cache, coefficient, GF16_XOR_AARCH64_MODE_SET);
		if(fn) {
			gf16_xor_aarch64_call_single((gf16_xor_aarch64_jit_single_fn)fn, dst, src, len);
			return;
		}
	}
	uint16_t masks[GF16_XOR_AARCH64_LANES];
	gf16_xor_aarch64_build_masks_with_scratch(depScratch, coefficient, masks);
	gf16_xor_aarch64_run_set_blocks(dst, src, len, masks);
}
#endif

void gf16_xor_jit_muladd_aarch64(const void *HEDLEY_RESTRICT scratch, void *HEDLEY_RESTRICT dst, const void *HEDLEY_RESTRICT src, size_t len, uint16_t coefficient, void *HEDLEY_RESTRICT mutScratch) {
	if(len == 0 || coefficient == 0)
		return;
	const struct gf16_xor_aarch64_scratch* depScratch = (const struct gf16_xor_aarch64_scratch*)scratch;
	if(mutScratch) {
		struct gf16_xor_aarch64_mutscratch* cache = (struct gf16_xor_aarch64_mutscratch*)mutScratch;
		void* fn = gf16_xor_aarch64_get_single_jit(depScratch, cache, coefficient, GF16_XOR_AARCH64_MODE_APPLY);
		if(fn) {
			gf16_xor_aarch64_call_single((gf16_xor_aarch64_jit_single_fn)fn, dst, src, len);
			return;
		}
	}
	uint16_t masks[GF16_XOR_AARCH64_LANES];
	gf16_xor_aarch64_build_masks_with_scratch(depScratch, coefficient, masks);
	gf16_xor_aarch64_run_apply_blocks(dst, src, len, masks);
}

void gf16_xor_jit_muladd_prefetch_aarch64(const void *HEDLEY_RESTRICT scratch, void *HEDLEY_RESTRICT dst, const void *HEDLEY_RESTRICT src, size_t len, uint16_t coefficient, void *HEDLEY_RESTRICT mutScratch, const void *HEDLEY_RESTRICT prefetch) {
	UNUSED(prefetch);
	gf16_xor_jit_muladd_aarch64(scratch, dst, src, len, coefficient, mutScratch);
}

#ifdef PARPAR_INVERT_SUPPORT
void gf16_xor_jit_muladd_multi_aarch64(const void *HEDLEY_RESTRICT scratch, unsigned regions, size_t offset, void *HEDLEY_RESTRICT dst, const void* const*HEDLEY_RESTRICT src, size_t len, const uint16_t *HEDLEY_RESTRICT coefficients, void *HEDLEY_RESTRICT mutScratch) {
	struct gf16_xor_aarch64_call_ctx ctx;
	ctx.dep = (const struct gf16_xor_aarch64_scratch*)scratch;
	ctx.mut = (struct gf16_xor_aarch64_mutscratch*)mutScratch;
	gf16_muladd_multi(&ctx, &gf16_xor_muladd_x_aarch64, 18, regions, offset, dst, src, len, coefficients);
}

void gf16_xor_jit_muladd_multi_stridepf_aarch64(const void *HEDLEY_RESTRICT scratch, unsigned regions, size_t srcStride, void *HEDLEY_RESTRICT dst, const void *HEDLEY_RESTRICT src, size_t len, const uint16_t *HEDLEY_RESTRICT coefficients, void *HEDLEY_RESTRICT mutScratch, const void* HEDLEY_RESTRICT prefetch) {
	struct gf16_xor_aarch64_call_ctx ctx;
	ctx.dep = (const struct gf16_xor_aarch64_scratch*)scratch;
	ctx.mut = (struct gf16_xor_aarch64_mutscratch*)mutScratch;
	gf16_muladd_multi_stridepf(&ctx, &gf16_xor_muladd_x_aarch64, 18, regions, srcStride, dst, src, len, coefficients, 0, prefetch);
}
#endif

void gf16_xor_jit_blkmac_packed_aarch64(const void *HEDLEY_RESTRICT scratch, unsigned packedRegions, unsigned regions, unsigned dstRegions, void *HEDLEY_RESTRICT dst, const void* HEDLEY_RESTRICT src, size_t len, const uint16_t *HEDLEY_RESTRICT coefficients, void *HEDLEY_RESTRICT mutScratch) {
	struct gf16_xor_aarch64_call_ctx ctx;
	ctx.dep = (const struct gf16_xor_aarch64_scratch*)scratch;
	ctx.mut = (struct gf16_xor_aarch64_mutscratch*)mutScratch;
	gf16_blkmac_packed_xout(&ctx, &gf16_xor_muladd_x_aarch64, 18, packedRegions, regions, 1, dstRegions, dst, src, len, GF16_XOR_AARCH64_STRIDE, coefficients);
}

void gf16_xor_jit_blkmac_packpf_aarch64(const void *HEDLEY_RESTRICT scratch, unsigned packedRegions, unsigned regions, unsigned dstRegions, void *HEDLEY_RESTRICT dst, const void* HEDLEY_RESTRICT src, size_t len, const uint16_t *HEDLEY_RESTRICT coefficients, void *HEDLEY_RESTRICT mutScratch, const void* HEDLEY_RESTRICT prefetchIn, const void* HEDLEY_RESTRICT prefetchOut) {
	struct gf16_xor_aarch64_call_ctx ctx;
	ctx.dep = (const struct gf16_xor_aarch64_scratch*)scratch;
	ctx.mut = (struct gf16_xor_aarch64_mutscratch*)mutScratch;
	gf16_blkmac_packpf_xout(&ctx, &gf16_xor_muladd_x_aarch64, 18, packedRegions, regions, 1, dstRegions, dst, src, len, GF16_XOR_AARCH64_STRIDE, coefficients, 0, prefetchIn, prefetchOut);
}

GF_PREPARE_PACKED_FUNCS(gf16_xor, _aarch64, GF16_XOR_AARCH64_STRIDE, gf16_xor_prepare_block_aarch64, gf16_xor_prepare_blocku_aarch64, GF16_XOR_AARCH64_PACKED_INTERLEAVE, (void)0, uint8x16_t checksum = vdupq_n_u8(0), gf16_checksum_block_neon, gf16_checksum_blocku_neon, gf16_checksum_exp_neon, gf16_xor_checksum_prepare_aarch64, sizeof(uint8x16_t))
GF_FINISH_PACKED_FUNCS(gf16_xor, _aarch64, GF16_XOR_AARCH64_STRIDE, gf16_xor_finish_copy_block_aarch64, gf16_xor_finish_copy_blocku_aarch64, 1, (void)0, gf16_checksum_block_neon, gf16_checksum_blocku_neon, gf16_checksum_exp_neon, &gf16_xor_finish_block_aarch64, sizeof(uint8x16_t))

void* gf16_xor_jit_init_aarch64(int polynomial, int jitOptStrat) {
	UNUSED(jitOptStrat);
	if(polynomial != GF16_POLYNOMIAL)
		return NULL;
	void* raw = NULL;
	ALIGN_ALLOC(raw, sizeof(struct gf16_xor_aarch64_scratch), 16);
	struct gf16_xor_aarch64_scratch* ret = (struct gf16_xor_aarch64_scratch*)raw;
	if(!ret)
		return NULL;
	memset(ret->nibbleDeps, 0, sizeof(ret->nibbleDeps));
	for(unsigned bit=0; bit<16; bit++) {
		uint16_t basisMasks[GF16_XOR_AARCH64_LANES];
		gf16_xor_aarch64_calc_masks((uint16_t)(1u << bit), basisMasks);
		unsigned nibble = bit >> 2;
		unsigned nibbleBit = bit & 3;
		for(unsigned value=0; value<16; value++) {
			if(!(value & (1u << nibbleBit)))
				continue;
			for(unsigned lane=0; lane<GF16_XOR_AARCH64_LANES; lane++)
				ret->nibbleDeps[nibble][value][lane] ^= basisMasks[lane];
		}
	}
	return ret;
}

void* gf16_xor_jit_init_mut_aarch64() {
	void* raw = NULL;
	ALIGN_ALLOC(raw, sizeof(struct gf16_xor_aarch64_mutscratch), 16);
	struct gf16_xor_aarch64_mutscratch* ret = (struct gf16_xor_aarch64_mutscratch*)raw;
	if(!ret)
		return NULL;
	memset(ret, 0, sizeof(*ret));
	if(gf16_xor_is_available_aarch64())
		ret->jitPage = gf16_xor_aarch64_jit_alloc_pool(GF16_XOR_AARCH64_JIT_POOL_SIZE, &ret->jitLen);
	return ret;
}

void gf16_xor_jit_uninit_aarch64(void* scratch) {
	struct gf16_xor_aarch64_mutscratch* cache = (struct gf16_xor_aarch64_mutscratch*)scratch;
	if(!cache)
		return;
	gf16_xor_aarch64_jit_free_pool(cache->jitPage, cache->jitLen);
	ALIGN_FREE(cache);
}

#else

int gf16_xor_is_available_aarch64(void) {
	return 0;
}
void* gf16_xor_jit_init_aarch64(int polynomial, int jitOptStrat) {
	UNUSED(polynomial); UNUSED(jitOptStrat);
	return NULL;
}
void* gf16_xor_jit_init_mut_aarch64() {
	return NULL;
}
void gf16_xor_jit_uninit_aarch64(void* scratch) {
	UNUSED(scratch);
}
void gf16_xor_jit_muladd_aarch64(const void *HEDLEY_RESTRICT scratch, void *HEDLEY_RESTRICT dst, const void *HEDLEY_RESTRICT src, size_t len, uint16_t coefficient, void *HEDLEY_RESTRICT mutScratch) {
	UNUSED(scratch); UNUSED(dst); UNUSED(src); UNUSED(len); UNUSED(coefficient); UNUSED(mutScratch);
}
void gf16_xor_jit_muladd_prefetch_aarch64(const void *HEDLEY_RESTRICT scratch, void *HEDLEY_RESTRICT dst, const void *HEDLEY_RESTRICT src, size_t len, uint16_t coefficient, void *HEDLEY_RESTRICT mutScratch, const void *HEDLEY_RESTRICT prefetch) {
	UNUSED(scratch); UNUSED(dst); UNUSED(src); UNUSED(len); UNUSED(coefficient); UNUSED(mutScratch); UNUSED(prefetch);
}
#ifdef PARPAR_INVERT_SUPPORT
void gf16_xor_prepare_aarch64(void* dst, const void* src, size_t srcLen) {
	UNUSED(dst); UNUSED(src); UNUSED(srcLen);
}
void gf16_xor_finish_aarch64(void *HEDLEY_RESTRICT dst, size_t len) {
	UNUSED(dst); UNUSED(len);
}
void gf16_xor_jit_mul_aarch64(const void *HEDLEY_RESTRICT scratch, void* dst, const void* src, size_t len, uint16_t coefficient, void *HEDLEY_RESTRICT mutScratch) {
	UNUSED(scratch); UNUSED(dst); UNUSED(src); UNUSED(len); UNUSED(coefficient); UNUSED(mutScratch);
}
void gf16_xor_jit_muladd_multi_aarch64(const void *HEDLEY_RESTRICT scratch, unsigned regions, size_t offset, void *HEDLEY_RESTRICT dst, const void* const*HEDLEY_RESTRICT src, size_t len, const uint16_t *HEDLEY_RESTRICT coefficients, void *HEDLEY_RESTRICT mutScratch) {
	UNUSED(scratch); UNUSED(regions); UNUSED(offset); UNUSED(dst); UNUSED(src); UNUSED(len); UNUSED(coefficients); UNUSED(mutScratch);
}
void gf16_xor_jit_muladd_multi_stridepf_aarch64(const void *HEDLEY_RESTRICT scratch, unsigned regions, size_t srcStride, void *HEDLEY_RESTRICT dst, const void *HEDLEY_RESTRICT src, size_t len, const uint16_t *HEDLEY_RESTRICT coefficients, void *HEDLEY_RESTRICT mutScratch, const void* HEDLEY_RESTRICT prefetch) {
	UNUSED(scratch); UNUSED(regions); UNUSED(srcStride); UNUSED(dst); UNUSED(src); UNUSED(len); UNUSED(coefficients); UNUSED(mutScratch); UNUSED(prefetch);
}
uint16_t gf16_xor16_replace_word_aarch64(void* data, size_t index, uint16_t newValue) {
	UNUSED(data); UNUSED(index); UNUSED(newValue);
	return 0;
}
#endif
void gf16_xor_jit_blkmac_packed_aarch64(const void *HEDLEY_RESTRICT scratch, unsigned packedRegions, unsigned regions, unsigned dstRegions, void *HEDLEY_RESTRICT dst, const void* HEDLEY_RESTRICT src, size_t len, const uint16_t *HEDLEY_RESTRICT coefficients, void *HEDLEY_RESTRICT mutScratch) {
	UNUSED(scratch); UNUSED(packedRegions); UNUSED(regions); UNUSED(dstRegions); UNUSED(dst); UNUSED(src); UNUSED(len); UNUSED(coefficients); UNUSED(mutScratch);
}
void gf16_xor_jit_blkmac_packpf_aarch64(const void *HEDLEY_RESTRICT scratch, unsigned packedRegions, unsigned regions, unsigned dstRegions, void *HEDLEY_RESTRICT dst, const void* HEDLEY_RESTRICT src, size_t len, const uint16_t *HEDLEY_RESTRICT coefficients, void *HEDLEY_RESTRICT mutScratch, const void* HEDLEY_RESTRICT prefetchIn, const void* HEDLEY_RESTRICT prefetchOut) {
	UNUSED(scratch); UNUSED(packedRegions); UNUSED(regions); UNUSED(dstRegions); UNUSED(dst); UNUSED(src); UNUSED(len); UNUSED(coefficients); UNUSED(mutScratch); UNUSED(prefetchIn); UNUSED(prefetchOut);
}
GF_PREPARE_PACKED_FUNCS_STUB(gf16_xor, _aarch64)
GF_FINISH_PACKED_FUNCS_STUB(gf16_xor, _aarch64)

#endif

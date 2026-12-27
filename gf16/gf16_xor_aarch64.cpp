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
# elif defined(__linux__)
#  include <sys/syscall.h>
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

#define GF16_XOR_AARCH64_RET 0xD65F03C0u
#define GF16_XOR_AARCH64_SAVE_RESTORE_WORDS 12
#define GF16_XOR_AARCH64_MULTI_REGIONS GF16_XOR_AARCH64_INTERLEAVE
#define GF16_XOR_AARCH64_PACKED_INTERLEAVE GF16_XOR_AARCH64_INTERLEAVE
#define GF16_XOR_AARCH64_MODE_SET 1
#define GF16_XOR_AARCH64_MODE_APPLY 2
#define GF16_XOR_AARCH64_MAX_CODE_WORDS 8192
#define GF16_XOR_AARCH64_CACHE_BANK_ENTRIES 256
#define GF16_XOR_AARCH64_CACHE_ENTRIES (GF16_XOR_AARCH64_CACHE_BANK_ENTRIES * 2)
#define GF16_XOR_AARCH64_HASH_SIZE 1024
#define GF16_XOR_AARCH64_JIT_POOL_SIZE (2 * 1024 * 1024)

// CSE strategy selection:
//   0 = naive (no CSE)
//   2 = symmetric 8+8 half-block CSE (8 free scratch regs per half) for APPLY,
//       and 2-parent Prim MST (zero-peel) for SET (default)
#ifndef GF16_XOR_AARCH64_CSE_STRAT
# define GF16_XOR_AARCH64_CSE_STRAT 2
#endif

#if GF16_XOR_AARCH64_INTERLEAVE != 8 && GF16_XOR_AARCH64_INTERLEAVE != 12 && GF16_XOR_AARCH64_INTERLEAVE != 16
# error "GF16_XOR_AARCH64_INTERLEAVE must be 8, 12, or 16"
#endif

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
	uint32_t hash;
	uint8_t isMulti;
	uint8_t isContiguous;
	uint8_t mode;
	uint8_t srcCount;
	unsigned srcScale;
	uint16_t coefficients[GF16_XOR_AARCH64_MULTI_REGIONS];
	size_t offset;
};

struct gf16_xor_aarch64_mutscratch {
	void* jitPage;
	void* jitWritePage; // non-NULL on Linux dual-mapped W+X pools
	size_t jitLen;
	pid_t ownerPid;
	uint8_t jitPoisoned;
	uint64_t lastSyncToken;
	size_t bankSize;
	size_t bankUsed[2];
	unsigned bankCount[2];
	unsigned activeBank;
	uint16_t hashTab[GF16_XOR_AARCH64_HASH_SIZE]; // 0 = empty, 1..CACHE_ENTRIES = entries[idx-1]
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

static HEDLEY_ALWAYS_INLINE void* gf16_xor_aarch64_jit_alloc_pool(size_t minSize, void** writeOut, size_t* len) {
	size_t pageSize = gf16_xor_aarch64_jit_pagesize();
	size_t poolLen = (minSize + pageSize - 1) & ~(pageSize - 1);
	*writeOut = NULL;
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
# if defined(__linux__) && defined(SYS_memfd_create)
	// Prefer dual-mapped RW/RX aliases on Linux to avoid mprotect TLB shootdowns.
	int fd = (int)syscall(SYS_memfd_create, "gf16_xorjit_aarch64", 1 /* MFD_CLOEXEC */);
	if(fd >= 0) {
		if(ftruncate(fd, (off_t)poolLen) == 0) {
			void* rw = mmap(NULL, poolLen, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
			void* rx = mmap(NULL, poolLen, PROT_READ | PROT_EXEC, MAP_SHARED, fd, 0);
			if(rw != MAP_FAILED && rx != MAP_FAILED) {
				close(fd);
				*writeOut = rw;
				*len = poolLen;
				return rx;
			}
			if(rw != MAP_FAILED) munmap(rw, poolLen);
			if(rx != MAP_FAILED) munmap(rx, poolLen);
		}
		close(fd);
	}
# endif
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

static HEDLEY_ALWAYS_INLINE void gf16_xor_aarch64_jit_free_pool(void* page, void* writePage, size_t len) {
	if(writePage && writePage != page)
		munmap(writePage, len);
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

static HEDLEY_ALWAYS_INLINE int gf16_xor_aarch64_jit_copy(
	void* page, void* writePage, size_t pageLen, size_t offset, const void* src, size_t len
) {
	if(!page || !src || len == 0 || offset > pageLen || len > pageLen - offset)
		return 0;
	void* rxDst = (uint8_t*)page + offset;
#if !defined(__APPLE__)
	if(writePage) {
		memcpy((uint8_t*)writePage + offset, src, len);
		gf16_xor_aarch64_jit_flush(rxDst, len);
		return 1;
	}
#else
	UNUSED(writePage);
#endif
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
			sys_icache_invalidate(rxDst, len);
			return 1;
		}
		return 0;
	}
#  endif
# endif
#endif
	if(!gf16_xor_aarch64_jit_write_begin(page, pageLen))
		return 0;
	memcpy(rxDst, src, len);
	return gf16_xor_aarch64_jit_write_end(page, pageLen, rxDst, len);
}

static int gf16_xor_aarch64_jit_probe(void) {
	size_t len = 0;
	void* writePage = NULL;
	void* page = gf16_xor_aarch64_jit_alloc_pool(sizeof(uint32_t), &writePage, &len);
	if(!page)
		return 0;
	uint32_t retInstr = GF16_XOR_AARCH64_RET;
	if(!gf16_xor_aarch64_jit_copy(page, writePage, len, 0, &retInstr, sizeof(retInstr))) {
		gf16_xor_aarch64_jit_free_pool(page, writePage, len);
		return 0;
	}
	gf16_xor_aarch64_call_probe((gf16_xor_aarch64_jit_probe_fn)page);
	gf16_xor_aarch64_jit_free_pool(page, writePage, len);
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

// Vectorized NEON nibble mask builder (8 loads + 6 EOR + 2 stores vs 48-iter scalar loop).
static HEDLEY_ALWAYS_INLINE void gf16_xor_aarch64_build_masks_with_scratch(
	const struct gf16_xor_aarch64_scratch* scratch, uint16_t coefficient, uint16_t masks[GF16_XOR_AARCH64_LANES]
) {
	if(!scratch) {
		gf16_xor_aarch64_calc_masks(coefficient, masks);
		return;
	}
	const uint16_t* d0 = scratch->nibbleDeps[0][coefficient & 0xfu];
	const uint16_t* d1 = scratch->nibbleDeps[1][(coefficient >> 4) & 0xfu];
	const uint16_t* d2 = scratch->nibbleDeps[2][(coefficient >> 8) & 0xfu];
	const uint16_t* d3 = scratch->nibbleDeps[3][(coefficient >> 12) & 0xfu];
	uint16x8_t lo = veorq_u16(
		veorq_u16(vld1q_u16(d0), vld1q_u16(d1)),
		veorq_u16(vld1q_u16(d2), vld1q_u16(d3))
	);
	uint16x8_t hi = veorq_u16(
		veorq_u16(vld1q_u16(d0 + 8), vld1q_u16(d1 + 8)),
		veorq_u16(vld1q_u16(d2 + 8), vld1q_u16(d3 + 8))
	);
	vst1q_u16(masks, lo);
	vst1q_u16(masks + 8, hi);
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

static HEDLEY_ALWAYS_INLINE uint32_t gf16_xor_aarch64_emit_stpx(unsigned rt, unsigned rt2, unsigned rn, unsigned offsetBytes) {
	return 0xA9000000u | (((offsetBytes >> 3) & 0x7fu) << 15) | ((rt2 & 31u) << 10) | ((rn & 31u) << 5) | (rt & 31u);
}

static HEDLEY_ALWAYS_INLINE uint32_t gf16_xor_aarch64_emit_ldpx(unsigned rt, unsigned rt2, unsigned rn, unsigned offsetBytes) {
	return 0xA9400000u | (((offsetBytes >> 3) & 0x7fu) << 15) | ((rt2 & 31u) << 10) | ((rn & 31u) << 5) | (rt & 31u);
}

static HEDLEY_ALWAYS_INLINE uint32_t gf16_xor_aarch64_emit_stpd(unsigned dt, unsigned dt2, unsigned rn, unsigned offsetBytes) {
	return 0x6D000000u | (((offsetBytes >> 3) & 0x7fu) << 15) | ((dt2 & 31u) << 10) | ((rn & 31u) << 5) | (dt & 31u);
}

static HEDLEY_ALWAYS_INLINE uint32_t gf16_xor_aarch64_emit_ldpd(unsigned dt, unsigned dt2, unsigned rn, unsigned offsetBytes) {
	return 0x6D400000u | (((offsetBytes >> 3) & 0x7fu) << 15) | ((dt2 & 31u) << 10) | ((rn & 31u) << 5) | (dt & 31u);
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

// AAPCS64 requires preserving only the lower 64 bits (d8..d15) of v8..v15.
static HEDLEY_ALWAYS_INLINE void gf16_xor_aarch64_emit_save_preserved(uint32_t** code, int saveX19X20) {
	unsigned stackBytes = saveX19X20 ? 80 : 64;
	write32((*code)++, gf16_xor_aarch64_emit_sub_imm(31, 31, stackBytes));
	for(unsigned lane=8; lane<16; lane += 2)
		write32((*code)++, gf16_xor_aarch64_emit_stpd(lane, lane+1, 31, (lane - 8) * 8));
	if(saveX19X20)
		write32((*code)++, gf16_xor_aarch64_emit_stpx(19, 20, 31, 64));
}

static HEDLEY_ALWAYS_INLINE void gf16_xor_aarch64_emit_restore_preserved(uint32_t** code, int saveX19X20) {
	unsigned stackBytes = saveX19X20 ? 80 : 64;
	if(saveX19X20)
		write32((*code)++, gf16_xor_aarch64_emit_ldpx(19, 20, 31, 64));
	for(unsigned lane=8; lane<16; lane += 2)
		write32((*code)++, gf16_xor_aarch64_emit_ldpd(lane, lane+1, 31, (lane - 8) * 8));
	write32((*code)++, gf16_xor_aarch64_emit_add_imm(31, 31, stackBytes));
}

// General non-contiguous source pointer registers (skips Darwin-reserved x18;
// x19/x20 are saved/restored only when srcCount > 14).
static HEDLEY_ALWAYS_INLINE unsigned gf16_xor_aarch64_multi_src_reg(unsigned srcIndex) {
	static const uint8_t regs[16] = {
		9, 10, 11, 12, 13, 14, 15,
		3, 4, 5, 6, 7,
		16, 17,
		19, 20
	};
	ASSUME(srcIndex < 16);
	return regs[srcIndex];
}



static HEDLEY_ALWAYS_INLINE uint32_t gf16_xor_aarch64_key_hash(
	uint8_t isMulti, uint8_t isContiguous, uint8_t mode,
	unsigned srcCount, unsigned srcScale, const uint16_t* coefficients
) {
	uint32_t h = UINT32_C(2166136261);
	h = (h ^ isMulti) * UINT32_C(16777619);
	h = (h ^ isContiguous) * UINT32_C(16777619);
	h = (h ^ mode) * UINT32_C(16777619);
	h = (h ^ srcCount) * UINT32_C(16777619);
	h = (h ^ srcScale) * UINT32_C(16777619);
	for(unsigned i=0; i<srcCount; i++) {
		h = (h ^ (coefficients[i] & 0xffu)) * UINT32_C(16777619);
		h = (h ^ (coefficients[i] >> 8)) * UINT32_C(16777619);
	}
	return h;
}

static HEDLEY_ALWAYS_INLINE void* gf16_xor_aarch64_cache_lookup_single(
	const struct gf16_xor_aarch64_mutscratch* cache, uint32_t hash, uint16_t coefficient, uint8_t mode
) {
	unsigned slot = hash & (GF16_XOR_AARCH64_HASH_SIZE - 1);
	while(cache->hashTab[slot]) {
		const struct gf16_xor_aarch64_cache_entry* e = &cache->entries[cache->hashTab[slot] - 1];
		if(e->hash == hash && !e->isMulti && e->mode == mode && e->coefficients[0] == coefficient)
			return (uint8_t*)cache->jitPage + e->offset;
		slot = (slot + 1) & (GF16_XOR_AARCH64_HASH_SIZE - 1);
	}
	return NULL;
}

static HEDLEY_ALWAYS_INLINE void* gf16_xor_aarch64_cache_lookup_multi(
	const struct gf16_xor_aarch64_mutscratch* cache, uint32_t hash, uint8_t isContiguous,
	unsigned srcCount, const uint16_t* coefficients, unsigned srcScale, uint8_t mode
) {
	unsigned slot = hash & (GF16_XOR_AARCH64_HASH_SIZE - 1);
	while(cache->hashTab[slot]) {
		const struct gf16_xor_aarch64_cache_entry* e = &cache->entries[cache->hashTab[slot] - 1];
		if(e->hash == hash && e->isMulti && e->isContiguous == isContiguous &&
			e->srcCount == srcCount && e->srcScale == srcScale && e->mode == mode) {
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
		slot = (slot + 1) & (GF16_XOR_AARCH64_HASH_SIZE - 1);
	}
	return NULL;
}

static HEDLEY_ALWAYS_INLINE void* gf16_xor_aarch64_cache_insert(
	struct gf16_xor_aarch64_mutscratch* cache, uint32_t hash, uint8_t isMulti, uint8_t isContiguous,
	uint8_t mode, unsigned srcCount, unsigned srcScale, const uint16_t* coefficients, size_t codeBytes
) {
	if(!cache->jitPage || cache->jitPoisoned || codeBytes > cache->bankSize)
		return NULL;
	size_t alignedBytes = (codeBytes + 15u) & ~(size_t)15u;
	if(alignedBytes > cache->bankSize)
		return NULL;
	unsigned bank = cache->activeBank;
	if(cache->bankUsed[bank] + alignedBytes > cache->bankSize ||
		cache->bankCount[bank] >= GF16_XOR_AARCH64_CACHE_BANK_ENTRIES) {
		// 2-bank flip-flop: evict only the older bank while keeping the active bank live.
		bank ^= 1u;
		cache->activeBank = bank;
		cache->bankUsed[bank] = 0;
		cache->bankCount[bank] = 0;
		memset(cache->hashTab, 0, sizeof(cache->hashTab));
		unsigned keep = bank ^ 1u;
		unsigned keepBase = keep * GF16_XOR_AARCH64_CACHE_BANK_ENTRIES;
		for(unsigned i=0; i<cache->bankCount[keep]; i++) {
			unsigned eIdx = keepBase + i;
			unsigned hs = cache->entries[eIdx].hash & (GF16_XOR_AARCH64_HASH_SIZE - 1);
			while(cache->hashTab[hs])
				hs = (hs + 1) & (GF16_XOR_AARCH64_HASH_SIZE - 1);
			cache->hashTab[hs] = (uint16_t)(eIdx + 1);
		}
	}
	size_t offset = (size_t)bank * cache->bankSize + cache->bankUsed[bank];
	if(!gf16_xor_aarch64_jit_copy(cache->jitPage, cache->jitWritePage, cache->jitLen, offset, cache->emitBuf, codeBytes)) {
#if !defined(__APPLE__)
		if(!cache->jitWritePage)
			cache->jitPoisoned = 1;
#endif
		return NULL;
	}
	cache->lastSyncToken = gf16_xor_aarch64_thread_token();
	void* slot = (uint8_t*)cache->jitPage + offset;
	unsigned idx = bank * GF16_XOR_AARCH64_CACHE_BANK_ENTRIES + cache->bankCount[bank]++;
	struct gf16_xor_aarch64_cache_entry* e = &cache->entries[idx];
	e->hash = hash;
	e->isMulti = isMulti;
	e->isContiguous = isContiguous;
	e->mode = mode;
	e->srcCount = (uint8_t)srcCount;
	e->srcScale = srcScale;
	memcpy(e->coefficients, coefficients, srcCount * sizeof(uint16_t));
	e->offset = offset;
	unsigned hslot = hash & (GF16_XOR_AARCH64_HASH_SIZE - 1);
	while(cache->hashTab[hslot])
		hslot = (hslot + 1) & (GF16_XOR_AARCH64_HASH_SIZE - 1);
	cache->hashTab[hslot] = (uint16_t)(idx + 1);
	cache->bankUsed[bank] += alignedBytes;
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

// Pure NEON vertical 8x8 bit-transpose across 8 uint8x16_t rows (16 matrices in parallel).
// Stage 2 uses single-instruction SLI/SRI (shift-and-insert) instead of shift + BSL.
// Involution: output r'[b] has bit k (0..7) = bit b of input r[k] for every byte column.
static HEDLEY_ALWAYS_INLINE void gf16_xor_aarch64_bit_transpose8x8_u8(uint8x16_t r[8]) {
	const uint8x16_t m1 = vdupq_n_u8(0x55);
	const uint8x16_t m2 = vdupq_n_u8(0x33);
	uint8x16_t a, b;

	#define BIT_SWAP_STAGE(i0, i1, mask, sh) do { \
		a = r[i0]; b = r[i1]; \
		r[i0] = vbslq_u8(mask, a, vshlq_n_u8(b, sh)); \
		r[i1] = vbslq_u8(mask, vshrq_n_u8(a, sh), b); \
	} while(0)

	#define NIBBLE_SWAP_STAGE(i0, i1) do { \
		a = r[i0]; b = r[i1]; \
		r[i0] = vsliq_n_u8(a, b, 4); \
		r[i1] = vsriq_n_u8(b, a, 4); \
	} while(0)

	BIT_SWAP_STAGE(0, 1, m1, 1);
	BIT_SWAP_STAGE(2, 3, m1, 1);
	BIT_SWAP_STAGE(4, 5, m1, 1);
	BIT_SWAP_STAGE(6, 7, m1, 1);

	BIT_SWAP_STAGE(0, 2, m2, 2);
	BIT_SWAP_STAGE(1, 3, m2, 2);
	BIT_SWAP_STAGE(4, 6, m2, 2);
	BIT_SWAP_STAGE(5, 7, m2, 2);

	NIBBLE_SWAP_STAGE(0, 4);
	NIBBLE_SWAP_STAGE(1, 5);
	NIBBLE_SWAP_STAGE(2, 6);
	NIBBLE_SWAP_STAGE(3, 7);

	#undef NIBBLE_SWAP_STAGE
	#undef BIT_SWAP_STAGE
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

// Emits XOR tree for `mask` into `dst` using explicit 16-entry register map `regMap`
// (bit `b` of `mask` maps to NEON vector register `regMap[b]`).
static HEDLEY_ALWAYS_INLINE void gf16_xor_aarch64_emit_xor_mask_map(
	uint32_t** code, unsigned dst, uint32_t mask, int apply, const uint8_t* regMap
) {
	if(!mask) {
		if(!apply)
			write32((*code)++, gf16_xor_aarch64_emit_eor16b(dst, dst, dst));
		return;
	}
	uint8_t srcLanes[20];
	unsigned srcCount = 0;
	while(mask) {
		unsigned bit = (unsigned)__builtin_ctz(mask);
		srcLanes[srcCount++] = regMap ? regMap[bit] : (uint8_t)(16 + bit);
		mask &= mask - 1;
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

#if GF16_XOR_AARCH64_CSE_STRAT > 0
static HEDLEY_ALWAYS_INLINE uint16x8_t gf16_xor_aarch64_vpopcnt16(uint16x8_t v) {
	return vpaddlq_u8(vcntq_u8(vreinterpretq_u8_u16(v)));
}

// Zero-peel 2-parent Prim MST for MODE_SET (NEON-vectorized cost search):
// Computes each lane v[u] either from scratch, as v[p1] ^ diff, or as v[p1] ^ v[p2] ^ diff
// using already-finalized destination lanes as zero-cost shared intermediates.
static void gf16_xor_aarch64_emit_source_set_cse(
	uint32_t** code, unsigned baseReg, unsigned blockOffset, const uint16_t masks16[GF16_XOR_AARCH64_LANES]
) {
	for(unsigned lane=0; lane<GF16_XOR_AARCH64_LANES; lane += 2)
		write32((*code)++, gf16_xor_aarch64_emit_ldpq(16 + lane, 16 + lane + 1, baseReg, blockOffset + lane * GF16_XOR_AARCH64_WIDTH));

	const int hasSha3 = gf16_xor_aarch64_has_sha3;
	const uint16x8_t mLo = vld1q_u16(masks16);
	const uint16x8_t mHi = vld1q_u16(masks16 + 8);
	const uint16x8_t vOne = vdupq_n_u16(1);

	ALIGN_TO(16, uint16_t initPop[GF16_XOR_AARCH64_LANES]);
	vst1q_u16(initPop, gf16_xor_aarch64_vpopcnt16(mLo));
	vst1q_u16(initPop + 8, gf16_xor_aarch64_vpopcnt16(mHi));

	ALIGN_TO(16, uint16_t bestCost[GF16_XOR_AARCH64_LANES]);
	ALIGN_TO(16, uint16_t alive[GF16_XOR_AARCH64_LANES]);
	uint8_t doneList[GF16_XOR_AARCH64_LANES];
	unsigned doneCount = 0;
	uint8_t parentCnt[GF16_XOR_AARCH64_LANES];
	uint8_t parent1[GF16_XOR_AARCH64_LANES];
	uint8_t parent2[GF16_XOR_AARCH64_LANES];
	for(unsigned i=0; i<GF16_XOR_AARCH64_LANES; i++) {
		unsigned p = initPop[i];
		if(!p)
			bestCost[i] = 1;
		else if(hasSha3)
			bestCost[i] = (uint16_t)(p <= 2 ? 1 : (1 + ((p - 2) >> 1)));
		else
			bestCost[i] = (uint16_t)(p > 1 ? p - 1 : 1);
		alive[i] = 0xffffu;
		parentCnt[i] = 0;
		parent1[i] = 0;
		parent2[i] = 0;
	}
	uint16x8_t vBestLo = vld1q_u16(bestCost);
	uint16x8_t vBestHi = vld1q_u16(bestCost + 8);
	uint16x8_t vAliveLo = vdupq_n_u16(0xffffu);
	uint16x8_t vAliveHi = vdupq_n_u16(0xffffu);

	uint8_t regMap[18];
	for(unsigned i=0; i<16; i++)
		regMap[i] = (uint8_t)(16 + i);

	for(unsigned step=0; step<GF16_XOR_AARCH64_LANES; step++) {
		unsigned u = 0;
		unsigned uCost = UINT_MAX;
		for(unsigned i=0; i<GF16_XOR_AARCH64_LANES; i++) {
			if(alive[i] && bestCost[i] < uCost) {
				uCost = bestCost[i];
				u = i;
			}
		}
		alive[u] = 0;
		if(u < 8) vAliveLo = vld1q_u16(alive);
		else vAliveHi = vld1q_u16(alive + 8);

		if(parentCnt[u] == 0) {
			gf16_xor_aarch64_emit_xor_mask_map(code, u, masks16[u], 0, NULL);
		} else if(parentCnt[u] == 1) {
			uint8_t p1 = parent1[u];
			uint32_t diff = (uint32_t)(masks16[u] ^ masks16[p1]);
			regMap[16] = p1;
			gf16_xor_aarch64_emit_xor_mask_map(code, u, diff | (1u << 16), 0, regMap);
		} else {
			uint8_t p1 = parent1[u];
			uint8_t p2 = parent2[u];
			uint32_t diff = (uint32_t)(masks16[u] ^ masks16[p1] ^ masks16[p2]);
			regMap[16] = p1;
			regMap[17] = p2;
			gf16_xor_aarch64_emit_xor_mask_map(code, u, diff | (3u << 16), 0, regMap);
		}

		// 1-parent update across all 16 lanes in NEON.
		uint16x8_t vMaskU = vdupq_n_u16(masks16[u]);
		uint16x8_t p1Lo = gf16_xor_aarch64_vpopcnt16(veorq_u16(vMaskU, mLo));
		uint16x8_t p1Hi = gf16_xor_aarch64_vpopcnt16(veorq_u16(vMaskU, mHi));
		uint16x8_t c1Lo = hasSha3 ? vmaxq_u16(vOne, vshrq_n_u16(vaddq_u16(p1Lo, vOne), 1)) : vmaxq_u16(vOne, p1Lo);
		uint16x8_t c1Hi = hasSha3 ? vmaxq_u16(vOne, vshrq_n_u16(vaddq_u16(p1Hi, vOne), 1)) : vmaxq_u16(vOne, p1Hi);
		uint16x8_t imp1Lo = vandq_u16(vcltq_u16(c1Lo, vBestLo), vAliveLo);
		uint16x8_t imp1Hi = vandq_u16(vcltq_u16(c1Hi, vBestHi), vAliveHi);
		if(vmaxvq_u16(vorrq_u16(imp1Lo, imp1Hi))) {
			ALIGN_TO(16, uint16_t c1[GF16_XOR_AARCH64_LANES]);
			vst1q_u16(c1, c1Lo);
			vst1q_u16(c1 + 8, c1Hi);
			for(unsigned v=0; v<GF16_XOR_AARCH64_LANES; v++) {
				if(alive[v] && c1[v] < bestCost[v]) {
					bestCost[v] = c1[v];
					parentCnt[v] = 1;
					parent1[v] = (uint8_t)u;
				}
			}
			vBestLo = vld1q_u16(bestCost);
			vBestHi = vld1q_u16(bestCost + 8);
		}

		// 2-parent update across all 16 lanes in NEON for each previously finalized lane w.
		for(unsigned d=0; d<doneCount; d++) {
			uint8_t w = doneList[d];
			uint16x8_t vBase = vdupq_n_u16((uint16_t)(masks16[u] ^ masks16[w]));
			uint16x8_t p2Lo = gf16_xor_aarch64_vpopcnt16(veorq_u16(vBase, mLo));
			uint16x8_t p2Hi = gf16_xor_aarch64_vpopcnt16(veorq_u16(vBase, mHi));
			uint16x8_t c2Lo = hasSha3 ? vaddq_u16(vshrq_n_u16(p2Lo, 1), vOne) : vaddq_u16(p2Lo, vOne);
			uint16x8_t c2Hi = hasSha3 ? vaddq_u16(vshrq_n_u16(p2Hi, 1), vOne) : vaddq_u16(p2Hi, vOne);
			uint16x8_t imp2Lo = vandq_u16(vcltq_u16(c2Lo, vBestLo), vAliveLo);
			uint16x8_t imp2Hi = vandq_u16(vcltq_u16(c2Hi, vBestHi), vAliveHi);
			if(vmaxvq_u16(vorrq_u16(imp2Lo, imp2Hi))) {
				ALIGN_TO(16, uint16_t c2[GF16_XOR_AARCH64_LANES]);
				vst1q_u16(c2, c2Lo);
				vst1q_u16(c2 + 8, c2Hi);
				for(unsigned v=0; v<GF16_XOR_AARCH64_LANES; v++) {
					if(alive[v] && c2[v] < bestCost[v]) {
						bestCost[v] = c2[v];
						parentCnt[v] = 2;
						parent1[v] = (uint8_t)u;
						parent2[v] = w;
					}
				}
				vBestLo = vld1q_u16(bestCost);
				vBestHi = vld1q_u16(bestCost + 8);
			}
		}
		doneList[doneCount++] = (uint8_t)u;
	}
}

// Half-block CSE for MODE_APPLY with dead-slot reclamation and zero-mov cross-half/cross-input
// odd-bit EOR3 carry (raw OR temp regs), using NEON-vectorized 16-lane popcount search.
// Loads 4 aligned lane pairs into regMap[0..7] (never overwriting carried regs in regMap[8..8+carryIn-1]).
static void gf16_xor_aarch64_emit_half_apply(
	uint32_t** code, unsigned baseReg, unsigned blockOffset, const uint8_t pairOffsets[4],
	uint16_t rem[GF16_XOR_AARCH64_LANES], const uint8_t regMap[16],
	unsigned carryMax, const uint16_t* nextHalfMasks,
	uint16_t* carryDstMasks, uint16_t* carriedRegMaskOut,
	uint8_t* carryRegsOut, unsigned* carryCountOut
) {
	static const uint16_t gtMaskTbl[16][16] = {
		{0,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff},
		{0,0,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff},
		{0,0,0,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff},
		{0,0,0,0,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff},
		{0,0,0,0,0,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff},
		{0,0,0,0,0,0,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff},
		{0,0,0,0,0,0,0,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff},
		{0,0,0,0,0,0,0,0,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff},
		{0,0,0,0,0,0,0,0,0,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff},
		{0,0,0,0,0,0,0,0,0,0,0xffff,0xffff,0xffff,0xffff,0xffff,0xffff},
		{0,0,0,0,0,0,0,0,0,0,0,0xffff,0xffff,0xffff,0xffff,0xffff},
		{0,0,0,0,0,0,0,0,0,0,0,0,0xffff,0xffff,0xffff,0xffff},
		{0,0,0,0,0,0,0,0,0,0,0,0,0,0xffff,0xffff,0xffff},
		{0,0,0,0,0,0,0,0,0,0,0,0,0,0,0xffff,0xffff},
		{0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0xffff},
		{0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0}
	};

	for(unsigned p=0; p<4; p++)
		write32((*code)++, gf16_xor_aarch64_emit_ldpq(
			regMap[2 * p], regMap[2 * p + 1], baseReg, blockOffset + pairOffsets[p] * GF16_XOR_AARCH64_WIDTH
		));

	ALIGN_TO(16, uint16_t col[16]);
	ALIGN_TO(16, uint16_t remPop[GF16_XOR_AARCH64_LANES]);
	vst1q_u16(remPop, gf16_xor_aarch64_vpopcnt16(vld1q_u16(rem)));
	vst1q_u16(remPop + 8, gf16_xor_aarch64_vpopcnt16(vld1q_u16(rem + 8)));

	uint16_t oddMask = 0;
	memset(col, 0, sizeof(col));
	for(unsigned i=0; i<GF16_XOR_AARCH64_LANES; i++) {
		uint16_t r = rem[i];
		if(remPop[i] & 1u)
			oddMask |= (uint16_t)(1u << i);
		while(r) {
			unsigned b = (unsigned)__builtin_ctz(r);
			col[b] |= (uint16_t)(1u << i);
			r &= (uint16_t)(r - 1);
		}
	}

	const int hasSha3 = gf16_xor_aarch64_has_sha3;
	for(unsigned round=0; round<16; round++) {
		int freeSlot = -1;
		for(unsigned s=0; s<16; s++) {
			if(col[s] == 0) {
				freeSlot = (int)s;
				break;
			}
		}
		uint16x8_t colLo = vld1q_u16(col);
		uint16x8_t colHi = vld1q_u16(col + 8);
		ALIGN_TO(16, uint16_t colPop[16]);
		vst1q_u16(colPop, gf16_xor_aarch64_vpopcnt16(colLo));
		vst1q_u16(colPop + 8, gf16_xor_aarch64_vpopcnt16(colHi));
		uint16x8_t vOdd = vdupq_n_u16(oddMask);

		int bestGain = 0;
		uint16_t bestPat = 0;
		uint16_t bestUsers = 0;
		int bestDst = -1;
		for(unsigned b1=0; b1<16; b1++) {
			if((int)colPop[b1] <= bestGain + 1) continue;
			uint16_t c1 = col[b1];
			uint16_t m1 = (uint16_t)(1u << b1);
			uint16x8_t vc1 = vdupq_n_u16(c1);
			uint16x8_t c12Lo = vandq_u16(vc1, colLo);
			uint16x8_t c12Hi = vandq_u16(vc1, colHi);
			uint16x8_t gt1Lo = vld1q_u16(gtMaskTbl[b1]);
			uint16x8_t gt1Hi = vld1q_u16(gtMaskTbl[b1] + 8);
			uint16x8_t p12Lo = vandq_u16(gf16_xor_aarch64_vpopcnt16(c12Lo), gt1Lo);
			uint16x8_t p12Hi = vandq_u16(gf16_xor_aarch64_vpopcnt16(c12Hi), gt1Hi);
			uint16_t maxP12 = vmaxvq_u16(vmaxq_u16(p12Lo, p12Hi));
			if((int)maxP12 <= bestGain + 1) continue;

			if(!hasSha3) {
				ALIGN_TO(16, uint16_t p12[16]);
				vst1q_u16(p12, p12Lo);
				vst1q_u16(p12 + 8, p12Hi);
				for(unsigned b2=b1+1; b2<16; b2++) {
					int g2 = (int)p12[b2] - 1;
					if(g2 <= bestGain) continue;
					uint16_t c12 = (uint16_t)(c1 & col[b2]);
					int dst = freeSlot;
					if(dst < 0) {
						if(col[b1] == c12) dst = (int)b1;
						else if(col[b2] == c12) dst = (int)b2;
					}
					if(dst >= 0) {
						bestGain = g2;
						bestPat = (uint16_t)(m1 | (1u << b2));
						bestUsers = c12;
						bestDst = dst;
					}
				}
				continue;
			}

			ALIGN_TO(16, uint16_t p12[16]);
			ALIGN_TO(16, uint16_t o12[16]);
			vst1q_u16(p12, p12Lo);
			vst1q_u16(p12 + 8, p12Hi);
			vst1q_u16(o12, gf16_xor_aarch64_vpopcnt16(vandq_u16(c12Lo, vOdd)));
			vst1q_u16(o12 + 8, gf16_xor_aarch64_vpopcnt16(vandq_u16(c12Hi, vOdd)));

			for(unsigned b2=b1+1; b2<16; b2++) {
				if((int)p12[b2] <= bestGain + 1) continue;
				uint16_t c12 = (uint16_t)(c1 & col[b2]);
				uint16_t pat2 = (uint16_t)(m1 | (1u << b2));
				int g2 = (int)o12[b2] - 1;
				if(g2 > bestGain) {
					int dst = freeSlot;
					if(dst < 0) {
						if(col[b1] == c12) dst = (int)b1;
						else if(col[b2] == c12) dst = (int)b2;
					}
					if(dst >= 0) {
						bestGain = g2;
						bestPat = pat2;
						bestUsers = c12;
						bestDst = dst;
					}
				}
				if(b2 + 1 >= 16) continue;

				// Evaluate popcount(c12 & col[b3]) for all b3 > b2 simultaneously in NEON.
				uint16x8_t vc12 = vdupq_n_u16(c12);
				uint16x8_t p123Lo = vandq_u16(gf16_xor_aarch64_vpopcnt16(vandq_u16(vc12, colLo)), vld1q_u16(gtMaskTbl[b2]));
				uint16x8_t p123Hi = vandq_u16(gf16_xor_aarch64_vpopcnt16(vandq_u16(vc12, colHi)), vld1q_u16(gtMaskTbl[b2] + 8));
				uint16_t maxP123 = vmaxvq_u16(vmaxq_u16(p123Lo, p123Hi));
				if((int)maxP123 - 1 > bestGain) {
					ALIGN_TO(16, uint16_t p123[16]);
					vst1q_u16(p123, p123Lo);
					vst1q_u16(p123 + 8, p123Hi);
					for(unsigned b3=b2+1; b3<16; b3++) {
						int g3 = (int)p123[b3] - 1;
						if(g3 <= bestGain) continue;
						uint16_t c123 = (uint16_t)(c12 & col[b3]);
						int dst = freeSlot;
						if(dst < 0) {
							if(col[b1] == c123) dst = (int)b1;
							else if(col[b2] == c123) dst = (int)b2;
							else if(col[b3] == c123) dst = (int)b3;
						}
						if(dst >= 0) {
							bestGain = g3;
							bestPat = (uint16_t)(pat2 | (1u << b3));
							bestUsers = c123;
							bestDst = dst;
							if(p123[b3] == maxP123) break;
						}
					}
				}
			}
		}
		if(bestGain <= 0 || bestDst < 0) break;
		gf16_xor_aarch64_emit_xor_mask_map(code, regMap[bestDst], bestPat, 0, regMap);
		uint16_t tmpBit = (uint16_t)(1u << bestDst);
		uint16_t pRem = (uint16_t)(bestPat & (bestPat - 1));
		int flipParity = pRem ? ((pRem & (pRem - 1)) ? 2 : 1) : 0;
		uint16_t pm = bestPat;
		while(pm) {
			unsigned b = (unsigned)__builtin_ctz(pm);
			col[b] &= (uint16_t)~bestUsers;
			pm &= (uint16_t)(pm - 1);
		}
		col[bestDst] = bestUsers;
		if(flipParity & 1)
			oddMask ^= bestUsers;
		uint16_t u = bestUsers;
		while(u) {
			unsigned i = (unsigned)__builtin_ctz(u);
			rem[i] = (uint16_t)((rem[i] & ~bestPat) | tmpBit);
			u &= (uint16_t)(u - 1);
		}
	}

	if(carryMax && hasSha3 && oddMask) {
		uint16_t nextOddMask = 0;
		if(nextHalfMasks) {
			ALIGN_TO(16, uint16_t nextPop[GF16_XOR_AARCH64_LANES]);
			vst1q_u16(nextPop, gf16_xor_aarch64_vpopcnt16(vld1q_u16(nextHalfMasks)));
			vst1q_u16(nextPop + 8, gf16_xor_aarch64_vpopcnt16(vld1q_u16(nextHalfMasks + 8)));
			for(unsigned i=0; i<GF16_XOR_AARCH64_LANES; i++) {
				if(nextPop[i] & 1u)
					nextOddMask |= (uint16_t)(1u << i);
			}
		}
		uint16_t pickedBits = 0;
		uint16_t carriedRegMask = 0;
		unsigned carryCount = 0;
		uint16x8_t colLo = vld1q_u16(col);
		uint16x8_t colHi = vld1q_u16(col + 8);
		for(unsigned c=0; c<carryMax && oddMask; c++) {
			uint16_t bothMask = (uint16_t)(oddMask & nextOddMask);
			uint16_t oddOnlyMask = (uint16_t)(oddMask & (uint16_t)~nextOddMask);
			uint16x8_t vBoth = vdupq_n_u16(bothMask);
			uint16x8_t vOddOnly = vdupq_n_u16(oddOnlyMask);
			uint16x8_t scLo = vaddq_u16(
				vshlq_n_u16(gf16_xor_aarch64_vpopcnt16(vandq_u16(colLo, vBoth)), 2),
				gf16_xor_aarch64_vpopcnt16(vandq_u16(colLo, vOddOnly))
			);
			uint16x8_t scHi = vaddq_u16(
				vshlq_n_u16(gf16_xor_aarch64_vpopcnt16(vandq_u16(colHi, vBoth)), 2),
				gf16_xor_aarch64_vpopcnt16(vandq_u16(colHi, vOddOnly))
			);
			ALIGN_TO(16, uint16_t sc[16]);
			vst1q_u16(sc, scLo);
			vst1q_u16(sc + 8, scHi);
			unsigned bestBit = 0;
			uint16_t bestScore = 0;
			for(unsigned b=0; b<16; b++) {
				if(pickedBits & (1u << b)) continue;
				if(sc[b] > bestScore) {
					bestScore = sc[b];
					bestBit = b;
				}
			}
			if(bestScore == 0) break;
			pickedBits |= (uint16_t)(1u << bestBit);
			uint8_t physReg = regMap[bestBit];
			carryRegsOut[carryCount] = physReg;
			carriedRegMask |= (uint16_t)(1u << (physReg - 16));
			uint16_t users = (uint16_t)(col[bestBit] & oddMask);
			oddMask &= (uint16_t)~users;
			uint16_t srcBit = (uint16_t)(1u << bestBit);
			uint16_t dstBit = (uint16_t)(1u << (8 + carryCount));
			uint16_t u = users;
			while(u) {
				unsigned i = (unsigned)__builtin_ctz(u);
				rem[i] &= (uint16_t)~srcBit;
				carryDstMasks[i] |= dstBit;
				u &= (uint16_t)(u - 1);
			}
			carryCount++;
		}
		*carriedRegMaskOut = carriedRegMask;
		*carryCountOut = carryCount;
	}
	for(unsigned i=0; i<GF16_XOR_AARCH64_LANES; i++) {
		if(rem[i])
			gf16_xor_aarch64_emit_xor_mask_map(code, i, rem[i], 1, regMap);
	}
}

// Even/odd aligned-pair 8+8 split: pairs (0,2,4,6) -> lanes {0,1,4,5,8,9,12,13},
// pairs (1,3,5,7) -> lanes {2,3,6,7,10,11,14,15}. Optimal across all 35 aligned-pair splits
// for GF(2^16) polynomial 0x1100b.
static HEDLEY_ALWAYS_INLINE void gf16_xor_aarch64_split_even_odd_pairs(
	const uint16_t masks16[GF16_XOR_AARCH64_LANES],
	uint16_t halfA[GF16_XOR_AARCH64_LANES],
	uint16_t halfB[GF16_XOR_AARCH64_LANES]
) {
	for(unsigned i=0; i<GF16_XOR_AARCH64_LANES; i++) {
		uint16_t m = masks16[i];
		halfA[i] = (uint16_t)((m & 0x0003u) | ((m >> 2) & 0x000cu) | ((m >> 4) & 0x0030u) | ((m >> 6) & 0x00c0u));
		halfB[i] = (uint16_t)(((m >> 2) & 0x0003u) | ((m >> 4) & 0x000cu) | ((m >> 6) & 0x0030u) | ((m >> 8) & 0x00c0u));
	}
}

static HEDLEY_ALWAYS_INLINE void gf16_xor_aarch64_build_half_regmap(
	uint16_t carriedRegMask, const uint8_t* carryRegs, unsigned carryCount, uint8_t regMap[16]
) {
	unsigned nextLoad = 0;
	unsigned nextScratch = 8 + carryCount;
	for(unsigned c=0; c<carryCount; c++)
		regMap[8 + c] = carryRegs[c];
	for(unsigned r=0; r<16; r++) {
		if(carriedRegMask & (1u << r)) continue;
		if(nextLoad < 8)
			regMap[nextLoad++] = (uint8_t)(16 + r);
		else
			regMap[nextScratch++] = (uint8_t)(16 + r);
	}
}
#endif

// Emits loads + XOR network for one GF16 source block (single-source path).
static void gf16_xor_aarch64_emit_source(
	uint32_t** code, unsigned baseReg, unsigned blockOffset,
	const uint16_t masks16[GF16_XOR_AARCH64_LANES], int applySrc
) {
#if GF16_XOR_AARCH64_CSE_STRAT == 0
	for(unsigned lane=0; lane<GF16_XOR_AARCH64_LANES; lane += 2)
		write32((*code)++, gf16_xor_aarch64_emit_ldpq(16 + lane, 16 + lane + 1, baseReg, blockOffset + lane * GF16_XOR_AARCH64_WIDTH));
	for(unsigned lane=0; lane<GF16_XOR_AARCH64_LANES; lane++)
		gf16_xor_aarch64_emit_xor_mask_map(code, lane, masks16[lane], applySrc, NULL);
#else
	if(!applySrc) {
		gf16_xor_aarch64_emit_source_set_cse(code, baseReg, blockOffset, masks16);
		return;
	}
	static const uint8_t pairOffsetsA[4] = {0, 4, 8, 12};
	static const uint8_t pairOffsetsB[4] = {2, 6, 10, 14};
	ALIGN_TO(16, uint16_t halfA[GF16_XOR_AARCH64_LANES]);
	ALIGN_TO(16, uint16_t halfB[GF16_XOR_AARCH64_LANES]);
	gf16_xor_aarch64_split_even_odd_pairs(masks16, halfA, halfB);

	uint8_t regMap1[16];
	for(unsigned i=0; i<16; i++)
		regMap1[i] = (uint8_t)(16 + i);
	uint16_t carriedRegMask = 0;
	uint8_t carryRegs[4] = {0, 0, 0, 0};
	unsigned carryCount = 0;
	ALIGN_TO(16, uint16_t carryDstMasks[GF16_XOR_AARCH64_LANES]);
	memset(carryDstMasks, 0, sizeof(carryDstMasks));
	gf16_xor_aarch64_emit_half_apply(
		code, baseReg, blockOffset, pairOffsetsA, halfA, regMap1,
		4, halfB, carryDstMasks, &carriedRegMask, carryRegs, &carryCount
	);
	for(unsigned i=0; i<GF16_XOR_AARCH64_LANES; i++)
		halfB[i] |= carryDstMasks[i];
	uint8_t regMap2[16];
	gf16_xor_aarch64_build_half_regmap(carriedRegMask, carryRegs, carryCount, regMap2);
	gf16_xor_aarch64_emit_half_apply(
		code, baseReg, blockOffset, pairOffsetsB, halfB, regMap2,
		0, NULL, NULL, NULL, NULL, NULL
	);
#endif
}

static HEDLEY_ALWAYS_INLINE int gf16_xor_aarch64_stride_scale(unsigned srcScale, unsigned* scaledStride) {
	if(srcScale > UINT_MAX / GF16_XOR_AARCH64_STRIDE)
		return 0;
	*scaledStride = GF16_XOR_AARCH64_STRIDE * srcScale;
	return 1;
}

static HEDLEY_ALWAYS_INLINE void* gf16_xor_aarch64_get_single_jit(
	const struct gf16_xor_aarch64_scratch* scratch, struct gf16_xor_aarch64_mutscratch* cache,
	uint16_t coefficient, uint8_t mode
) {
	if(!cache->jitPage)
		return NULL;
	uint32_t hash = gf16_xor_aarch64_key_hash(0, 0, mode, 1, 1, &coefficient);
	void* cached = gf16_xor_aarch64_cache_lookup_single(cache, hash, coefficient, mode);
	if(cached)
		return cached;

	uint16_t masks[GF16_XOR_AARCH64_LANES];
	gf16_xor_aarch64_build_masks_with_scratch(scratch, coefficient, masks);
	int apply = (mode == GF16_XOR_AARCH64_MODE_APPLY);

	uint32_t* code = cache->emitBuf;
	uint32_t* codeLimit = cache->emitBuf + GF16_XOR_AARCH64_MAX_CODE_WORDS - 64;
	gf16_xor_aarch64_emit_save_preserved(&code, 0);
	uint32_t* loop = code;
	if(apply) {
		for(unsigned lane=0; lane<GF16_XOR_AARCH64_LANES; lane += 2)
			write32(code++, gf16_xor_aarch64_emit_ldpq(lane, lane+1, 0, lane*GF16_XOR_AARCH64_WIDTH));
	}
	gf16_xor_aarch64_emit_source(&code, 1, 0, masks, apply);
	if(code > codeLimit)
		return NULL;
	for(unsigned lane=0; lane<GF16_XOR_AARCH64_LANES; lane += 2)
		write32(code++, gf16_xor_aarch64_emit_stpq(lane, lane+1, 0, lane*GF16_XOR_AARCH64_WIDTH));
	write32(code++, gf16_xor_aarch64_emit_add_imm(0, 0, GF16_XOR_AARCH64_STRIDE));
	write32(code++, gf16_xor_aarch64_emit_add_imm(1, 1, GF16_XOR_AARCH64_STRIDE));
	write32(code++, gf16_xor_aarch64_emit_subs_imm(2, 2, GF16_XOR_AARCH64_STRIDE));
	int32_t branchOffset = (int32_t)(loop - code);
	write32(code++, gf16_xor_aarch64_emit_b_cond(branchOffset, 1));
	gf16_xor_aarch64_emit_restore_preserved(&code, 0);
	write32(code++, GF16_XOR_AARCH64_RET);

	size_t codeBytes = (size_t)((uint8_t*)code - (uint8_t*)cache->emitBuf);
	ASSUME(codeBytes <= sizeof(cache->emitBuf));
	return gf16_xor_aarch64_cache_insert(cache, hash, 0, 0, mode, 1, 1, &coefficient, codeBytes);
}

static HEDLEY_ALWAYS_INLINE void* gf16_xor_aarch64_get_multi_jit(
	const struct gf16_xor_aarch64_scratch* scratch, struct gf16_xor_aarch64_mutscratch* cache,
	unsigned srcCount, const uint16_t* coefficients, unsigned srcScale, uint8_t mode, uint8_t isContiguous
) {
	if(!cache->jitPage || cache->jitPoisoned || srcCount == 0 || srcCount > GF16_XOR_AARCH64_MULTI_REGIONS)
		return NULL;
	uint32_t hash = gf16_xor_aarch64_key_hash(1, isContiguous, mode, srcCount, srcScale, coefficients);
	void* cached = gf16_xor_aarch64_cache_lookup_multi(cache, hash, isContiguous, srcCount, coefficients, srcScale, mode);
	if(cached)
		return cached;

	unsigned scaledStride;
	if(!gf16_xor_aarch64_stride_scale(srcScale, &scaledStride))
		return NULL;

	uint16_t masks[GF16_XOR_AARCH64_MULTI_REGIONS][GF16_XOR_AARCH64_LANES];
	int applyMode = (mode == GF16_XOR_AARCH64_MODE_APPLY);
	unsigned numBaseRegs = isContiguous ? ((srcCount + 3) >> 2) : srcCount;
	int saveX19X20 = !isContiguous && srcCount > 14;
	for(unsigned srcIndex=0; srcIndex<srcCount; srcIndex++)
		gf16_xor_aarch64_build_masks_with_scratch(scratch, coefficients[srcIndex], masks[srcIndex]);

	uint32_t* code = cache->emitBuf;
	uint32_t* codeLimit = cache->emitBuf + GF16_XOR_AARCH64_MAX_CODE_WORDS - 64;
	gf16_xor_aarch64_emit_save_preserved(&code, saveX19X20);
	if(isContiguous) {
		// Contiguous packed blocks: ldp q,q,[xR,#imm] reaches +1008 B (4 full 256 B blocks per GPR),
		// so 8/12/16 inputs use only 2/3/4 base pointers (x9..x12).
		write32(code++, gf16_xor_aarch64_emit_ldr64(9, 1, 0));
		for(unsigned g=1; g<numBaseRegs; g++)
			write32(code++, gf16_xor_aarch64_emit_add_imm(9 + g, 9, g * 4 * GF16_XOR_AARCH64_STRIDE));
	} else {
		for(unsigned srcIndex=0; srcIndex<srcCount; srcIndex++)
			write32(code++, gf16_xor_aarch64_emit_ldr64(gf16_xor_aarch64_multi_src_reg(srcIndex), 1, srcIndex * sizeof(void*)));
	}
	// Hoist scaledStride into scratch register x8 once before the loop.
	write32(code++, gf16_xor_aarch64_emit_movz64(8, (uint16_t)(scaledStride & 0xffffu), 0));
	if(scaledStride >> 16)
		write32(code++, gf16_xor_aarch64_emit_movk64(8, (uint16_t)((scaledStride >> 16) & 0xffffu), 1));

	uint32_t* loop = code;
	if(applyMode) {
		for(unsigned lane=0; lane<GF16_XOR_AARCH64_LANES; lane += 2)
			write32(code++, gf16_xor_aarch64_emit_ldpq(lane, lane+1, 0, lane*GF16_XOR_AARCH64_WIDTH));
	}
#if GF16_XOR_AARCH64_CSE_STRAT > 0
	unsigned applyStart = 0;
	if(!applyMode) {
		unsigned baseReg = isContiguous ? 9 : gf16_xor_aarch64_multi_src_reg(0);
		if(code + 320 > codeLimit)
			return NULL;
		gf16_xor_aarch64_emit_source_set_cse(&code, baseReg, 0, masks[0]);
		applyStart = 1;
	}
	if(applyStart < srcCount) {
		// Continuous 2*(srcCount-applyStart)-half pipeline across all APPLY inputs:
		// every half (except the final half) carries up to 4 odd-row raw/temp registers
		// directly into the next half (including across input boundaries) with zero MOV/LDP.
		static const uint8_t pairOffsets[2][4] = {
			{0, 4, 8, 12},
			{2, 6, 10, 14}
		};
		const unsigned numApplyInputs = srcCount - applyStart;
		const unsigned totalHalves = numApplyInputs * 2;
		ALIGN_TO(16, uint16_t halfMasks[2 * GF16_XOR_AARCH64_MULTI_REGIONS][GF16_XOR_AARCH64_LANES]);
		for(unsigned idx=0; idx<numApplyInputs; idx++)
			gf16_xor_aarch64_split_even_odd_pairs(masks[applyStart + idx], halfMasks[2 * idx], halfMasks[2 * idx + 1]);

		ALIGN_TO(16, uint16_t carriedMasks[GF16_XOR_AARCH64_LANES]);
		memset(carriedMasks, 0, sizeof(carriedMasks));
		uint16_t carriedRegMask = 0;
		uint8_t carryRegs[4] = {0, 0, 0, 0};
		unsigned carryCount = 0;

		for(unsigned h=0; h<totalHalves; h++) {
			if(code + 180 > codeLimit)
				return NULL;
			unsigned srcIndex = applyStart + (h >> 1);
			unsigned baseReg;
			unsigned blockOffset;
			if(isContiguous) {
				baseReg = 9 + (srcIndex >> 2);
				blockOffset = (srcIndex & 3) * GF16_XOR_AARCH64_STRIDE;
			} else {
				baseReg = gf16_xor_aarch64_multi_src_reg(srcIndex);
				blockOffset = 0;
			}
			uint8_t regMap[16];
			gf16_xor_aarch64_build_half_regmap(carriedRegMask, carryRegs, carryCount, regMap);
			ALIGN_TO(16, uint16_t rem[GF16_XOR_AARCH64_LANES]);
			for(unsigned i=0; i<GF16_XOR_AARCH64_LANES; i++)
				rem[i] = (uint16_t)(halfMasks[h][i] | carriedMasks[i]);

			ALIGN_TO(16, uint16_t nextCarriedMasks[GF16_XOR_AARCH64_LANES]);
			memset(nextCarriedMasks, 0, sizeof(nextCarriedMasks));
			uint16_t nextCarriedRegMask = 0;
			uint8_t nextCarryRegs[4] = {0, 0, 0, 0};
			unsigned nextCarryCount = 0;
			int hasNext = (h + 1 < totalHalves);
			gf16_xor_aarch64_emit_half_apply(
				&code, baseReg, blockOffset, pairOffsets[h & 1], rem, regMap,
				hasNext ? 4 : 0, hasNext ? halfMasks[h + 1] : NULL,
				nextCarriedMasks, &nextCarriedRegMask, nextCarryRegs, &nextCarryCount
			);
			memcpy(carriedMasks, nextCarriedMasks, sizeof(carriedMasks));
			carriedRegMask = nextCarriedRegMask;
			memcpy(carryRegs, nextCarryRegs, sizeof(carryRegs));
			carryCount = nextCarryCount;
		}
	}
#else
	for(unsigned srcIndex=0; srcIndex<srcCount; srcIndex++) {
		if(code + 320 > codeLimit)
			return NULL;
		unsigned baseReg;
		unsigned blockOffset;
		if(isContiguous) {
			baseReg = 9 + (srcIndex >> 2);
			blockOffset = (srcIndex & 3) * GF16_XOR_AARCH64_STRIDE;
		} else {
			baseReg = gf16_xor_aarch64_multi_src_reg(srcIndex);
			blockOffset = 0;
		}
		int applySrc = applyMode || (srcIndex > 0);
		gf16_xor_aarch64_emit_source(&code, baseReg, blockOffset, masks[srcIndex], applySrc);
	}
#endif
	for(unsigned lane=0; lane<GF16_XOR_AARCH64_LANES; lane += 2)
		write32(code++, gf16_xor_aarch64_emit_stpq(lane, lane+1, 0, lane*GF16_XOR_AARCH64_WIDTH));
	write32(code++, gf16_xor_aarch64_emit_add_imm(0, 0, GF16_XOR_AARCH64_STRIDE));
	if(isContiguous) {
		for(unsigned g=0; g<numBaseRegs; g++)
			write32(code++, gf16_xor_aarch64_emit_add_reg64(9 + g, 9 + g, 8));
	} else {
		for(unsigned srcIndex=0; srcIndex<srcCount; srcIndex++) {
			unsigned srcReg = gf16_xor_aarch64_multi_src_reg(srcIndex);
			write32(code++, gf16_xor_aarch64_emit_add_reg64(srcReg, srcReg, 8));
		}
	}
	write32(code++, gf16_xor_aarch64_emit_subs_imm(2, 2, GF16_XOR_AARCH64_STRIDE));
	int32_t branchOffset = (int32_t)(loop - code);
	write32(code++, gf16_xor_aarch64_emit_b_cond(branchOffset, 1));
	gf16_xor_aarch64_emit_restore_preserved(&code, saveX19X20);
	write32(code++, GF16_XOR_AARCH64_RET);

	size_t codeBytes = (size_t)((uint8_t*)code - (uint8_t*)cache->emitBuf);
	ASSUME(codeBytes <= sizeof(cache->emitBuf));
	return gf16_xor_aarch64_cache_insert(cache, hash, 1, isContiguous, mode, srcCount, srcScale, coefficients, codeBytes);
}

// Zero-byte-transpose bit-plane layout (256 B = 16 lanes x 16 bytes):
// Load 16 raw vectors with vld1q_u8 (8x ldp) and de-interleave lo/hi via 16x trn1/trn2
// (eliminating ld2 and the 48-op 8x8 byte transpose completely).
// For word w = index & 127 (0..127):
//   byteOff = ((w & 7) << 1) | ((w >> 3) & 1)
//   bitPos  = (w >> 4) & 7
//   lanes 0..7  hold bits 15..8 (MSB->LSB, high byte of each uint16_t)
//   lanes 8..15 hold bits 7..0  (MSB->LSB, low byte of each uint16_t)
// Loads all 256 input bytes before writing any output byte, so dst == src is safe.
static HEDLEY_ALWAYS_INLINE void gf16_xor_prepare_block_impl(void* dst, const void* src) {
	uint8_t* out = (uint8_t*)dst;
	const uint8_t* in = (const uint8_t*)src;
	uint8x16_t lo[8], hi[8];
	for(unsigned k=0; k<8; k++) {
		uint8x16_t raw0 = vld1q_u8(in + k * 32);
		uint8x16_t raw1 = vld1q_u8(in + k * 32 + 16);
		lo[k] = vtrn1q_u8(raw0, raw1);
		hi[k] = vtrn2q_u8(raw0, raw1);
	}
	gf16_xor_aarch64_bit_transpose8x8_u8(hi);
	for(unsigned b=0; b<8; b++)
		vst1q_u8(out + (7 - b) * 16, hi[b]);

	gf16_xor_aarch64_bit_transpose8x8_u8(lo);
	for(unsigned b=0; b<8; b++)
		vst1q_u8(out + (15 - b) * 16, lo[b]);
}

static HEDLEY_ALWAYS_INLINE void gf16_xor_prepare_block_aarch64(void *HEDLEY_RESTRICT dst, const void *HEDLEY_RESTRICT src) {
	gf16_xor_prepare_block_impl(dst, src);
}

static HEDLEY_ALWAYS_INLINE void gf16_xor_prepare_blocku_aarch64(void *HEDLEY_RESTRICT dst, const void *HEDLEY_RESTRICT src, size_t remaining) {
	uint8_t tmp[GF16_XOR_AARCH64_STRIDE];
	memset(tmp, 0, sizeof(tmp));
	memcpy(tmp, src, remaining);
	gf16_xor_prepare_block_impl(dst, tmp);
}

#ifdef PARPAR_INVERT_SUPPORT
static HEDLEY_ALWAYS_INLINE void gf16_xor_prepare_block_insitu_aarch64(void* dst, const void* src) {
	gf16_xor_prepare_block_impl(dst, src);
}

static HEDLEY_ALWAYS_INLINE void gf16_xor_prepare_blocku_insitu_aarch64(void* dst, const void* src, size_t remaining) {
	uint8_t tmp[GF16_XOR_AARCH64_STRIDE];
	memset(tmp, 0, sizeof(tmp));
	memcpy(tmp, src, remaining);
	gf16_xor_prepare_block_impl(dst, tmp);
}
#endif

// Exact inverse of gf16_xor_prepare_block_impl (both bit-transpose and trn1/trn2 are involutions).
// Loads all 256 input bytes before writing any output byte, so dst == src is safe.
static HEDLEY_ALWAYS_INLINE void gf16_xor_finish_copy_block_impl(void* dst, const void* src) {
	const uint8_t* in = (const uint8_t*)src;
	uint8_t* out = (uint8_t*)dst;
	uint8x16_t hi[8], lo[8];
	for(unsigned b=0; b<8; b++) {
		hi[b] = vld1q_u8(in + (7 - b) * 16);
		lo[b] = vld1q_u8(in + (15 - b) * 16);
	}
	gf16_xor_aarch64_bit_transpose8x8_u8(hi);
	gf16_xor_aarch64_bit_transpose8x8_u8(lo);
	for(unsigned k=0; k<8; k++) {
		vst1q_u8(out + k * 32,      vtrn1q_u8(lo[k], hi[k]));
		vst1q_u8(out + k * 32 + 16, vtrn2q_u8(lo[k], hi[k]));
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

// Parallel 3-way tree reduction for 256-byte blocks: breaks the 16-deep serial
// XOR chain in gf16_checksum_block_neon (8 serial EOR3s -> 1 EOR3 on the
// loop-carried critical path) and lowers cleanly to EOR3 when SHA3 is targeted.
static HEDLEY_ALWAYS_INLINE void gf16_xor_checksum_block_aarch64(
	const void *HEDLEY_RESTRICT src, void *HEDLEY_RESTRICT checksum, const size_t blockLen, const int aligned
) {
	UNUSED(aligned);
	ASSUME(blockLen == GF16_XOR_AARCH64_STRIDE);
	const uint8_t* _src = (const uint8_t*)src;
	uint8x16_t t0 = veorq_u8(veorq_u8(vld1q_u8(_src +   0), vld1q_u8(_src +  16)), vld1q_u8(_src +  32));
	uint8x16_t t1 = veorq_u8(veorq_u8(vld1q_u8(_src +  48), vld1q_u8(_src +  64)), vld1q_u8(_src +  80));
	uint8x16_t t2 = veorq_u8(veorq_u8(vld1q_u8(_src +  96), vld1q_u8(_src + 112)), vld1q_u8(_src + 128));
	uint8x16_t t3 = veorq_u8(veorq_u8(vld1q_u8(_src + 144), vld1q_u8(_src + 160)), vld1q_u8(_src + 176));
	uint8x16_t t4 = veorq_u8(veorq_u8(vld1q_u8(_src + 192), vld1q_u8(_src + 208)), vld1q_u8(_src + 224));
	uint8x16_t u0 = veorq_u8(veorq_u8(t0, t1), t2);
	uint8x16_t u1 = veorq_u8(veorq_u8(t3, t4), vld1q_u8(_src + 240));
	uint8x16_t v = gf16_vec_mul2_neon(gf16_checksum_load(checksum));
	gf16_checksum_store(checksum, veorq_u8(veorq_u8(v, u0), u1));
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
		gf16_prepare(dst, src, srcLen, GF16_XOR_AARCH64_STRIDE, &gf16_xor_prepare_block_insitu_aarch64, &gf16_xor_prepare_blocku_insitu_aarch64);
	else
		gf16_prepare(dst, src, srcLen, GF16_XOR_AARCH64_STRIDE, &gf16_xor_prepare_block_aarch64, &gf16_xor_prepare_blocku_aarch64);
}

void gf16_xor_finish_aarch64(void *HEDLEY_RESTRICT dst, size_t len) {
	gf16_finish(dst, len, GF16_XOR_AARCH64_STRIDE, &gf16_xor_finish_block_aarch64);
}

uint16_t gf16_xor16_replace_word_aarch64(void* data, size_t index, uint16_t newValue) {
	uint8_t* base = (uint8_t*)data + (index >> 7) * GF16_XOR_AARCH64_STRIDE;
	unsigned w = (unsigned)(index & 127);
	unsigned byteOff = ((w & 7) << 1) | ((w >> 3) & 1);
	uint8_t bitMask = (uint8_t)(1u << ((w >> 4) & 7));
	uint16_t oldValue = 0;
	for(unsigned lane=0; lane<GF16_XOR_AARCH64_LANES; lane++) {
		uint8_t* ptr = base + lane * GF16_XOR_AARCH64_WIDTH + byteOff;
		uint8_t byteVal = *ptr;
		oldValue = (uint16_t)((oldValue << 1) | !!(byteVal & bitMask));
		if(newValue & (uint16_t)(1u << (15 - lane)))
			*ptr = (uint8_t)(byteVal | bitMask);
		else
			*ptr = (uint8_t)(byteVal & (uint8_t)~bitMask);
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
	GF16_BLKMAC_SRCDST_UNUSED(GF16_XOR_AARCH64_MULTI_REGIONS, 1);
	UNUSED(dstScale); UNUSED(doPrefetch); UNUSED(_pf);
	if(len == 0)
		return;
	uint8_t *HEDLEY_RESTRICT _dst = _dst1;
	const uint8_t* srcList[GF16_XOR_AARCH64_MULTI_REGIONS] = {
		_src1, _src2, _src3, _src4, _src5, _src6, _src7, _src8
#if GF16_XOR_AARCH64_MULTI_REGIONS >= 12
		, _src9, _src10, _src11, _src12
#endif
#if GF16_XOR_AARCH64_MULTI_REGIONS >= 16
		, _src13, _src14, _src15, _src16
#endif
	};


	unsigned addIndices[GF16_XOR_AARCH64_MULTI_REGIONS];
	unsigned addCount = 0;
	uint16_t activeCoefficients[GF16_XOR_AARCH64_MULTI_REGIONS];
	unsigned activeIndices[GF16_XOR_AARCH64_MULTI_REGIONS];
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
			const uint8_t* baseSrcList[GF16_XOR_AARCH64_MULTI_REGIONS];
			uint8_t isContiguous = (activeCount >= 2 && srcScale > 1);
			for(unsigned i=0; i<activeCount; i++) {
				baseSrcList[i] = srcList[activeIndices[i]] - len*srcScale;
				if(isContiguous && i > 0 && baseSrcList[i] != baseSrcList[0] + (size_t)i * GF16_XOR_AARCH64_STRIDE)
					isContiguous = 0;
			}
			void* fn = gf16_xor_aarch64_get_multi_jit(depScratch, cache, activeCount, activeCoefficients, srcScale, GF16_XOR_AARCH64_MODE_APPLY, isContiguous);
			if(fn) {
				gf16_xor_aarch64_call_multi((gf16_xor_aarch64_jit_multi_fn)fn, dstBase, baseSrcList, len);
				return;
			}
			fallbackStart = 0;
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

	uint16_t activeMasks[GF16_XOR_AARCH64_MULTI_REGIONS][GF16_XOR_AARCH64_LANES];
	for(unsigned activeIndex=fallbackStart; activeIndex<activeCount; activeIndex++)
		gf16_xor_aarch64_build_masks_with_scratch(depScratch, activeCoefficients[activeIndex], activeMasks[activeIndex]);

	for(intptr_t ptr = -(intptr_t)len; ptr; ptr += GF16_XOR_AARCH64_STRIDE) {
		uint8_t* dst = _dst + ptr;
		const uint8_t* blockSrcList[GF16_XOR_AARCH64_MULTI_REGIONS];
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
	gf16_muladd_multi(&ctx, &gf16_xor_muladd_x_aarch64, GF16_XOR_AARCH64_MULTI_REGIONS, regions, offset, dst, src, len, coefficients);
}

void gf16_xor_jit_muladd_multi_stridepf_aarch64(const void *HEDLEY_RESTRICT scratch, unsigned regions, size_t srcStride, void *HEDLEY_RESTRICT dst, const void *HEDLEY_RESTRICT src, size_t len, const uint16_t *HEDLEY_RESTRICT coefficients, void *HEDLEY_RESTRICT mutScratch, const void* HEDLEY_RESTRICT prefetch) {
	struct gf16_xor_aarch64_call_ctx ctx;
	ctx.dep = (const struct gf16_xor_aarch64_scratch*)scratch;
	ctx.mut = (struct gf16_xor_aarch64_mutscratch*)mutScratch;
	gf16_muladd_multi_stridepf(&ctx, &gf16_xor_muladd_x_aarch64, GF16_XOR_AARCH64_MULTI_REGIONS, regions, srcStride, dst, src, len, coefficients, 0, prefetch);
}
#endif

void gf16_xor_jit_blkmac_packed_aarch64(const void *HEDLEY_RESTRICT scratch, unsigned packedRegions, unsigned regions, unsigned dstRegions, void *HEDLEY_RESTRICT dst, const void* HEDLEY_RESTRICT src, size_t len, const uint16_t *HEDLEY_RESTRICT coefficients, void *HEDLEY_RESTRICT mutScratch) {
	struct gf16_xor_aarch64_call_ctx ctx;
	ctx.dep = (const struct gf16_xor_aarch64_scratch*)scratch;
	ctx.mut = (struct gf16_xor_aarch64_mutscratch*)mutScratch;
	gf16_blkmac_packed_xout(&ctx, &gf16_xor_muladd_x_aarch64, GF16_XOR_AARCH64_MULTI_REGIONS, packedRegions, regions, 1, dstRegions, dst, src, len, GF16_XOR_AARCH64_STRIDE, coefficients);
}

void gf16_xor_jit_blkmac_packpf_aarch64(const void *HEDLEY_RESTRICT scratch, unsigned packedRegions, unsigned regions, unsigned dstRegions, void *HEDLEY_RESTRICT dst, const void* HEDLEY_RESTRICT src, size_t len, const uint16_t *HEDLEY_RESTRICT coefficients, void *HEDLEY_RESTRICT mutScratch, const void* HEDLEY_RESTRICT prefetchIn, const void* HEDLEY_RESTRICT prefetchOut) {
	struct gf16_xor_aarch64_call_ctx ctx;
	ctx.dep = (const struct gf16_xor_aarch64_scratch*)scratch;
	ctx.mut = (struct gf16_xor_aarch64_mutscratch*)mutScratch;
	gf16_blkmac_packpf_xout(&ctx, &gf16_xor_muladd_x_aarch64, GF16_XOR_AARCH64_MULTI_REGIONS, packedRegions, regions, 1, dstRegions, dst, src, len, GF16_XOR_AARCH64_STRIDE, coefficients, 0, prefetchIn, prefetchOut);
}

GF_PREPARE_PACKED_FUNCS(gf16_xor, _aarch64, GF16_XOR_AARCH64_STRIDE, gf16_xor_prepare_block_aarch64, gf16_xor_prepare_blocku_aarch64, GF16_XOR_AARCH64_PACKED_INTERLEAVE, (void)0, uint8x16_t checksum = vdupq_n_u8(0), gf16_xor_checksum_block_aarch64, gf16_checksum_blocku_neon, gf16_checksum_exp_neon, gf16_xor_checksum_prepare_aarch64, sizeof(uint8x16_t))
GF_FINISH_PACKED_FUNCS(gf16_xor, _aarch64, GF16_XOR_AARCH64_STRIDE, gf16_xor_finish_copy_block_aarch64, gf16_xor_finish_copy_blocku_aarch64, 1, (void)0, gf16_xor_checksum_block_aarch64, gf16_checksum_blocku_neon, gf16_checksum_exp_neon, &gf16_xor_finish_block_aarch64, sizeof(uint8x16_t))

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
	if(gf16_xor_is_available_aarch64()) {
		ret->jitPage = gf16_xor_aarch64_jit_alloc_pool(GF16_XOR_AARCH64_JIT_POOL_SIZE, &ret->jitWritePage, &ret->jitLen);
		if(ret->jitWritePage)
			ret->ownerPid = getpid();
		ret->bankSize = (ret->jitLen >> 1) & ~(size_t)15u;
	}
	return ret;
}

void gf16_xor_jit_uninit_aarch64(void* scratch) {
	struct gf16_xor_aarch64_mutscratch* cache = (struct gf16_xor_aarch64_mutscratch*)scratch;
	if(!cache)
		return;
	gf16_xor_aarch64_jit_free_pool(cache->jitPage, cache->jitWritePage, cache->jitLen);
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

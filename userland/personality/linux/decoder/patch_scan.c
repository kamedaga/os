#include "patch_scan.h"

#include <emmintrin.h>
#include <Zydis/Zydis.h>
#ifdef LPR_TRAP_ENTRY
/* 先頭ページを予約したまま、同じ2バイト幅のUD2へ置き換える。 */
#define LPR_ZPOLINE_PATCH_FROM0 0x0f
#define LPR_ZPOLINE_PATCH_FROM1 0x05
#define LPR_ZPOLINE_PATCH_TO0 0x0f
#define LPR_ZPOLINE_PATCH_TO1 0x0b
#else
#include <personality/zpoline.h>
#endif

#define LPR_RESYNC_WINDOW_BYTES 256u
#define LPR_SITE_PLAN_BYTES 256u
#define LPR_SITE_PLAN_BITS (LPR_SITE_PLAN_BYTES * 8u)
#define LPR_DECODE_CACHE_SLOTS 512u
#define LPR_DECODE_CACHE_VALID 0x80u
#define LPR_DECODE_CACHE_SYSCALL 0x40u
#define LPR_DECODE_CACHE_LENGTH_MASK 0x1fu

typedef enum lpr_candidate_class {
    LPR_CANDIDATE_INTERIOR,
    LPR_CANDIDATE_SITE,
    LPR_CANDIDATE_AMBIGUOUS,
} lpr_candidate_class_t;

typedef struct lpr_decode_cache {
    uint64_t positions[LPR_DECODE_CACHE_SLOTS];
    uint8_t summaries[LPR_DECODE_CACHE_SLOTS];
} lpr_decode_cache_t;

static int lpr_decode(const ZydisDecoder *decoder, const uint8_t *bytes,
                      uint64_t size, uint64_t pos,
                      ZydisDecodedInstruction *instruction)
{
    if (decoder == 0 || bytes == 0 || instruction == 0 || pos >= size) return 0;
    if (ZYAN_FAILED(ZydisDecoderDecodeInstruction(
            decoder, ZYAN_NULL, bytes + pos, size - pos, instruction)) ||
        instruction->length == 0 || instruction->length > size - pos)
    {
        return 0;
    }
    return (int)instruction->length;
}
static int lpr_is_syscall(const ZydisDecodedInstruction *instruction)
{
    return instruction->mnemonic == ZYDIS_MNEMONIC_SYSCALL;
}

/* Candidate validation follows as many as sixteen overlapping instruction
 * streams through the same 256-byte window. Cache the decode summary by byte
 * position so converged streams and nearby candidates do not ask Zydis to
 * decode the same instruction repeatedly. The input remains immutable while
 * a local patch plan is built, so cached summaries cannot observe patched
 * bytes. Direct-mapped collisions only lose a cache hit. */
static int lpr_decode_cached(const ZydisDecoder *decoder,
                             const uint8_t *bytes,
                             uint64_t size,
                             uint64_t pos,
                             lpr_decode_cache_t *cache,
                             int *out_syscall)
{
    if (out_syscall != 0) {
        *out_syscall = 0;
    }
#if defined(LPR_PATCH_DISABLE_DECODE_CACHE)
    (void)cache;
    ZydisDecodedInstruction instruction;
    const int uncached_length = lpr_decode(
        decoder, bytes, size, pos, &instruction);
    if (uncached_length > 0 && out_syscall != 0) {
        *out_syscall = lpr_is_syscall(&instruction);
    }
    return uncached_length;
#else
    if (cache == 0 || pos >= size) {
        ZydisDecodedInstruction instruction;
        const int length = lpr_decode(decoder, bytes, size, pos, &instruction);
        if (length > 0 && out_syscall != 0) {
            *out_syscall = lpr_is_syscall(&instruction);
        }
        return length;
    }
    const uint64_t slot = pos & (LPR_DECODE_CACHE_SLOTS - 1u);
    const uint8_t summary = cache->summaries[slot];
    if ((summary & LPR_DECODE_CACHE_VALID) != 0 &&
        cache->positions[slot] == pos)
    {
        if (out_syscall != 0) {
            *out_syscall =
                (summary & LPR_DECODE_CACHE_SYSCALL) != 0;
        }
        return (int)(summary & LPR_DECODE_CACHE_LENGTH_MASK);
    }
    ZydisDecodedInstruction instruction;
    const int length = lpr_decode(decoder, bytes, size, pos, &instruction);
    cache->positions[slot] = pos;
    cache->summaries[slot] =
        LPR_DECODE_CACHE_VALID |
        (length > 0 && lpr_is_syscall(&instruction)
            ? LPR_DECODE_CACHE_SYSCALL
            : 0u) |
        (uint8_t)(length > 0 ? length : 0);
    if (length > 0 && out_syscall != 0) {
        *out_syscall = lpr_is_syscall(&instruction);
    }
    return length;
#endif
}

static int lpr_is_raw_candidate(const uint8_t *bytes, uint64_t size, uint64_t pos)
{
    return pos + 1u < size && bytes[pos] == LPR_ZPOLINE_PATCH_FROM0 &&
           bytes[pos + 1u] == LPR_ZPOLINE_PATCH_FROM1;
}

/* This is only a byte prefilter. A match is never patched until Zydis proves
 * that the bytes terminate a decoded SYSCALL instruction. */
static uint64_t lpr_find_raw_candidate(const uint8_t *bytes, uint64_t size,
                                       uint64_t start)
{
#if defined(LPR_PATCH_DISABLE_SIMD_PREFILTER)
    typedef uint64_t lpr_unaligned_u64
        __attribute__((__aligned__(1), __may_alias__));
    const uint64_t ones = UINT64_C(0x0101010101010101);
    const uint64_t highs = UINT64_C(0x8080808080808080);
    const uint64_t needle = UINT64_C(0x0f0f0f0f0f0f0f0f);
    uint64_t pos = start;
    while (pos <= size && size - pos >= sizeof(uint64_t)) {
        const uint64_t word =
            *(const lpr_unaligned_u64 *)(const void *)(bytes + pos);
        const uint64_t different = word ^ needle;
        if (((different - ones) & ~different & highs) == 0) {
            pos += sizeof(uint64_t);
            continue;
        }
        for (uint64_t lane = 0; lane < sizeof(uint64_t); ++lane) {
            if (lpr_is_raw_candidate(bytes, size, pos + lane)) {
                return pos + lane;
            }
        }
        pos += sizeof(uint64_t);
    }
    while (pos + 1u < size) {
        if (lpr_is_raw_candidate(bytes, size, pos)) return pos;
        pos++;
    }
    return UINT64_MAX;
#else
    const __m128i needle = _mm_set1_epi8((char)LPR_ZPOLINE_PATCH_FROM0);
    const __m128i second = _mm_set1_epi8((char)LPR_ZPOLINE_PATCH_FROM1);
    uint64_t pos = start;
    while (pos <= size && size - pos >= 4u * sizeof(__m128i)) {
        const __m128i block0 =
            _mm_loadu_si128((const __m128i *)(const void *)(bytes + pos));
        const __m128i block1 =
            _mm_loadu_si128((const __m128i *)(const void *)(bytes + pos + 16u));
        const __m128i block2 =
            _mm_loadu_si128((const __m128i *)(const void *)(bytes + pos + 32u));
        const __m128i block3 =
            _mm_loadu_si128((const __m128i *)(const void *)(bytes + pos + 48u));
        const uint64_t first_bytes =
            (uint64_t)(uint32_t)_mm_movemask_epi8(
                _mm_cmpeq_epi8(block0, needle)) |
            ((uint64_t)(uint32_t)_mm_movemask_epi8(
                _mm_cmpeq_epi8(block1, needle)) << 16) |
            ((uint64_t)(uint32_t)_mm_movemask_epi8(
                _mm_cmpeq_epi8(block2, needle)) << 32) |
            ((uint64_t)(uint32_t)_mm_movemask_epi8(
                _mm_cmpeq_epi8(block3, needle)) << 48);
        const uint64_t second_bytes =
            (uint64_t)(uint32_t)_mm_movemask_epi8(
                _mm_cmpeq_epi8(block0, second)) |
            ((uint64_t)(uint32_t)_mm_movemask_epi8(
                _mm_cmpeq_epi8(block1, second)) << 16) |
            ((uint64_t)(uint32_t)_mm_movemask_epi8(
                _mm_cmpeq_epi8(block2, second)) << 32) |
            ((uint64_t)(uint32_t)_mm_movemask_epi8(
                _mm_cmpeq_epi8(block3, second)) << 48);
        /* Include a pair crossing the block end without reading past size. */
        const uint64_t continuation = size - pos > 64u &&
            bytes[pos + 64u] == LPR_ZPOLINE_PATCH_FROM1 ? UINT64_C(1) << 63 : 0;
        const uint64_t candidates = first_bytes & ((second_bytes >> 1) | continuation);
        if (candidates == 0) {
            pos += 4u * sizeof(__m128i);
            continue;
        }
        return pos + (uint32_t)__builtin_ctzll(candidates);
    }
    while (pos <= size && size - pos >= sizeof(__m128i)) {
        const __m128i block =
            _mm_loadu_si128((const __m128i *)(const void *)(bytes + pos));
        uint32_t candidates = (uint32_t)_mm_movemask_epi8(
            _mm_cmpeq_epi8(block, needle));
        while (candidates != 0) {
            const uint32_t lane = (uint32_t)__builtin_ctz(candidates);
            if (lpr_is_raw_candidate(bytes, size, pos + lane)) {
                return pos + lane;
            }
            candidates &= candidates - 1u;
        }
        pos += sizeof(__m128i);
    }
    while (pos + 1u < size) {
        if (lpr_is_raw_candidate(bytes, size, pos)) return pos;
        pos++;
    }
    return UINT64_MAX;
#endif
}

static lpr_candidate_class_t lpr_classify_candidate(
    const ZydisDecoder *decoder, const uint8_t *bytes, uint64_t size,
    uint64_t candidate, uint64_t *decoded_bytes,
    lpr_decode_cache_t *decode_cache)
{
    /* The mapping might not begin at an instruction boundary. For contiguous
     * code, one of the first 16 offsets in this window is a genuine boundary
     * because an x86-64 instruction is at most 15 bytes. A path that reaches
     * an invalid encoding is not a surviving instruction stream. Accept a
     * site only when every path that reaches the candidate agrees. */
    const uint64_t window = candidate > LPR_RESYNC_WINDOW_BYTES
        ? candidate - LPR_RESYNC_WINDOW_BYTES
        : 0;
    const uint64_t last_start = window == 0 ? 0 : window + 15u;
    uint64_t site_paths = 0;
    uint64_t interior_paths = 0;
    for (uint64_t start = window; start <= last_start && start <= candidate; ++start) {
        uint64_t pos = start;
        while (pos < candidate + 2u) {
            int is_syscall = 0;
            const int instruction_length = lpr_decode_cached(
                decoder, bytes, size, pos, decode_cache, &is_syscall);
            if (instruction_length <= 0) break;
            if (decoded_bytes != 0) {
                const uint64_t length = (uint64_t)instruction_length;
                *decoded_bytes = *decoded_bytes > UINT64_MAX - length
                    ? UINT64_MAX
                    : *decoded_bytes + length;
            }
            const uint64_t end = pos + (uint64_t)instruction_length;
            if (end <= candidate) {
                pos = end;
                continue;
            }
            if (end == candidate + 2u && is_syscall &&
                bytes[end - 2u] == LPR_ZPOLINE_PATCH_FROM0 &&
                bytes[end - 1u] == LPR_ZPOLINE_PATCH_FROM1)
            {
                site_paths++;
            } else {
                interior_paths++;
            }
            break;
        }
    }
    if (site_paths != 0 && interior_paths == 0) return LPR_CANDIDATE_SITE;
    if (site_paths == 0 && interior_paths != 0) return LPR_CANDIDATE_INTERIOR;
    return LPR_CANDIDATE_AMBIGUOUS;
}

static int lpr_site_has_decodable_successor(const ZydisDecoder *decoder,
                                            const uint8_t *bytes,
                                            uint64_t size, uint64_t opcode,
                                            lpr_decode_cache_t *decode_cache)
{
    return opcode + 2u < size &&
        lpr_decode_cached(
            decoder, bytes, size, opcode + 2u, decode_cache, 0) > 0;
}

static void lpr_plan_set(uint8_t plan[LPR_SITE_PLAN_BYTES], uint64_t index)
{
    plan[index >> 3] |= (uint8_t)(1u << (index & 7u));
}

static int lpr_plan_get(const uint8_t plan[LPR_SITE_PLAN_BYTES], uint64_t index)
{
    return (plan[index >> 3] & (uint8_t)(1u << (index & 7u))) != 0;
}

static uint64_t lpr_count_raw_candidates(const uint8_t *bytes, uint64_t size)
{
    uint64_t count = 0;
    uint64_t search = 0;
    for (;;) {
        const uint64_t candidate = lpr_find_raw_candidate(bytes, size, search);
        if (candidate == UINT64_MAX) return count;
        count++;
        search = candidate + 2u;
    }
}

#ifndef LPR_TRAP_ENTRY
static int lpr_bytes_equal(const uint8_t *left, const uint8_t *right,
                           uint64_t size)
{
    for (uint64_t i = 0; i < size; ++i) {
        if (left[i] != right[i]) return 0;
    }
    return 1;
}

/* zpoline's two-byte CALL replacement writes its return address to
 * [rsp-8, rsp). Rustix has two leaf wrappers which deliberately place a
 * syscall input in that part of the SysV red zone. Keep the zpoline entry
 * mechanism intact and move only those fully matched inputs down by one
 * qword before replacing SYSCALL. The LPR entry immediately switches to its
 * reserved stack, so [rsp-128, rsp-8) remains untouched until dispatch has
 * consumed the syscall arguments. */
static void lpr_relocate_known_call_red_zone_input(uint8_t *bytes,
                                                   uint64_t size,
                                                   uint64_t candidate)
{
    static const uint8_t rustix_epoll_ctl_prefix[] = {
        0x4c, 0x8d, 0x54, 0x24, 0xf4, /* lea -12(%rsp), %r10 */
        0x41, 0x89, 0x0a,             /* mov %ecx, (%r10) */
        0x49, 0x89, 0x42, 0x04,       /* mov %rax, 4(%r10) */
        0x89, 0xf2,                   /* mov %esi, %edx */
        0xb8, 0xe9, 0x00, 0x00, 0x00, /* mov $233, %eax */
        0xbe, 0x03, 0x00, 0x00, 0x00, /* mov $3, %esi */
    };
    const uint64_t epoll_size = sizeof(rustix_epoll_ctl_prefix);
    if (candidate >= epoll_size && candidate + 2u <= size &&
        lpr_bytes_equal(bytes + candidate - epoll_size,
                        rustix_epoll_ctl_prefix, epoll_size))
    {
        /* packed epoll_event: [rsp-12, rsp) -> [rsp-20, rsp-8) */
        bytes[candidate - epoll_size + 4u] = 0xec;
        return;
    }

    static const uint8_t rust_write_prefix[] = {
        0x48, 0x8d, 0x74, 0x24, 0xf8, /* lea -8(%rsp), %rsi */
        0x48, 0xc7, 0x06, 0x01, 0x00, 0x00, 0x00,
        0x8b, 0x3d, /* mov disp32(%rip), %edi; displacement follows */
    };
    static const uint8_t rust_write_suffix[] = {
        0xb8, 0x01, 0x00, 0x00, 0x00, /* mov $1, %eax */
        0xba, 0x08, 0x00, 0x00, 0x00, /* mov $8, %edx */
    };
    const uint64_t write_size = 28u;
    const uint64_t write_start = candidate >= write_size
        ? candidate - write_size
        : UINT64_MAX;
    if (write_start != UINT64_MAX && candidate + 2u <= size &&
        lpr_bytes_equal(bytes + write_start, rust_write_prefix,
                        sizeof(rust_write_prefix)) &&
        lpr_bytes_equal(bytes + write_start + 18u, rust_write_suffix,
                        sizeof(rust_write_suffix)))
    {
        /* eight-byte write input: [rsp-8, rsp) -> [rsp-16, rsp-8) */
        bytes[write_start + 4u] = 0xf0;
    }
}

#endif

static void lpr_apply_site(uint8_t *bytes, uint64_t size, uint64_t candidate,
                           lpr_patch_scan_result_t *result)
{
#ifdef LPR_TRAP_ENTRY
    (void)size;
#else
    lpr_relocate_known_call_red_zone_input(bytes, size, candidate);
#endif
    bytes[candidate] = LPR_ZPOLINE_PATCH_TO0;
    bytes[candidate + 1u] = LPR_ZPOLINE_PATCH_TO1;
    result->patched_sites++;
}

/* Build a complete plan before changing bytes. This keeps a decode failure or
 * ambiguous candidate transactional even though LPR has no allocator. The
 * small plan covers normal Linux images; larger inputs use a verified second
 * pass rather than acquiring a fixed capacity limit. */
static int lpr_plan_local(const ZydisDecoder *decoder, const uint8_t *bytes,
                          uint64_t size, uint8_t *plan,
                          uint64_t *out_skipped,
                          lpr_patch_scan_ambiguous_fn ambiguous,
                          void *context)
{
    lpr_decode_cache_t decode_cache = {0};
    uint64_t candidate_index = 0;
    uint64_t search = 0;
    *out_skipped = 0;
    for (;;) {
        const uint64_t candidate = lpr_find_raw_candidate(bytes, size, search);
        if (candidate == UINT64_MAX) return 0;
        const lpr_candidate_class_t classification = lpr_classify_candidate(
            decoder, bytes, size, candidate, 0, &decode_cache);
        if (classification == LPR_CANDIDATE_AMBIGUOUS &&
            (ambiguous == 0 || !ambiguous(context, candidate))) return -1;
        if (classification == LPR_CANDIDATE_SITE) {
            if (lpr_site_has_decodable_successor(
                    decoder, bytes, size, candidate, &decode_cache))
            {
                if (plan != 0) lpr_plan_set(plan, candidate_index);
            } else {
                (*out_skipped)++;
            }
        }
        candidate_index++;
        search = candidate + 2u;
    }
}

static int lpr_plan_full(const ZydisDecoder *decoder, const uint8_t *bytes,
                         uint64_t size, uint8_t *plan,
                         uint64_t *out_skipped)
{
    uint64_t candidate = lpr_find_raw_candidate(bytes, size, 0);
    uint64_t candidate_index = 0;
    uint64_t pending_site = UINT64_MAX;
    *out_skipped = 0;
    for (uint64_t pos = 0; pos < size;) {
        ZydisDecodedInstruction instruction;
        const int decoded = lpr_decode(decoder, bytes, size, pos, &instruction);
        if (decoded <= 0) return -1;
        if (pending_site != UINT64_MAX) {
            if (plan != 0) lpr_plan_set(plan, pending_site);
            pending_site = UINT64_MAX;
        }
        const uint64_t end = pos + (uint64_t)decoded;
        while (candidate != UINT64_MAX && candidate < end) {
            if (candidate >= pos && candidate + 2u == end &&
                lpr_is_syscall(&instruction))
            {
                pending_site = candidate_index;
            }
            candidate_index++;
            candidate = lpr_find_raw_candidate(bytes, size, candidate + 2u);
        }
        pos = end;
    }
    if (pending_site != UINT64_MAX) (*out_skipped)++;
    return candidate == UINT64_MAX ? 0 : -1;
}

static void lpr_apply_plan(uint8_t *bytes, uint64_t size,
                           const uint8_t plan[LPR_SITE_PLAN_BYTES],
                           lpr_patch_scan_result_t *result)
{
    uint64_t candidate_index = 0;
    uint64_t search = 0;
    for (;;) {
        const uint64_t candidate = lpr_find_raw_candidate(bytes, size, search);
        if (candidate == UINT64_MAX) return;
        if (lpr_plan_get(plan, candidate_index)) {
            lpr_apply_site(bytes, size, candidate, result);
        }
        candidate_index++;
        search = candidate + 2u;
    }
}

static int lpr_apply_local_second_pass(const ZydisDecoder *decoder,
                                       uint8_t *bytes, uint64_t size,
                                       lpr_patch_scan_ambiguous_fn ambiguous,
                                       void *context,
                                       lpr_patch_scan_result_t *result)
{
    uint64_t search = 0;
    for (;;) {
        const uint64_t candidate = lpr_find_raw_candidate(bytes, size, search);
        if (candidate == UINT64_MAX) return 0;
        const lpr_candidate_class_t classification = lpr_classify_candidate(
            decoder, bytes, size, candidate, 0, 0);
        if (classification == LPR_CANDIDATE_AMBIGUOUS &&
            (ambiguous == 0 || !ambiguous(context, candidate))) return -1;
        if (classification == LPR_CANDIDATE_SITE &&
            lpr_site_has_decodable_successor(
                decoder, bytes, size, candidate, 0))
        {
            lpr_apply_site(bytes, size, candidate, result);
        }
        search = candidate + 2u;
    }
}

static int lpr_apply_full_second_pass(const ZydisDecoder *decoder,
                                      uint8_t *bytes, uint64_t size,
                                      lpr_patch_scan_result_t *result)
{
    uint64_t pending_opcode = UINT64_MAX;
    for (uint64_t pos = 0; pos < size;) {
        ZydisDecodedInstruction instruction;
        const int decoded = lpr_decode(decoder, bytes, size, pos, &instruction);
        if (decoded <= 0) return -1;
        if (pending_opcode != UINT64_MAX) {
            lpr_apply_site(bytes, size, pending_opcode, result);
            pending_opcode = UINT64_MAX;
        }
        const uint64_t end = pos + (uint64_t)decoded;
        if (lpr_is_syscall(&instruction) && end >= 2u &&
            lpr_is_raw_candidate(bytes, size, end - 2u))
        {
            pending_opcode = end - 2u;
        }
        pos = end;
    }
    return 0;
}

int lpr_patch_scan_syscalls(uint8_t *bytes, uint64_t size, uint64_t flags,
                            lpr_patch_scan_result_t *result)
{
    return lpr_patch_scan_syscalls_resolved(bytes, size, flags, 0, 0, result);
}

int lpr_patch_scan_syscalls_resolved(uint8_t *bytes, uint64_t size,
                                     uint64_t flags,
                                     lpr_patch_scan_ambiguous_fn ambiguous,
                                     void *context,
                                     lpr_patch_scan_result_t *result)
{
    if (bytes == 0 || result == 0) return -1;
    result->patched_sites = 0;
    result->skipped_sites = 0;
    result->failed_sites = 0;
    if (size < 2u) return 0;
    ZydisDecoder decoder;
    if (ZYAN_FAILED(ZydisDecoderInit(&decoder, ZYDIS_MACHINE_MODE_LONG_64,
                                     ZYDIS_STACK_WIDTH_64)))
    {
        result->failed_sites = 1;
        return -1;
    }
    const uint64_t candidate_count = lpr_count_raw_candidates(bytes, size);
    if (candidate_count == 0) return 0;
    uint8_t site_plan[LPR_SITE_PLAN_BYTES] = {0};
    uint8_t *const plan = candidate_count <= LPR_SITE_PLAN_BITS ? site_plan : 0;
    uint64_t skipped = 0;
    const int start_is_boundary = (flags & LPR_PATCH_SCAN_START_BOUNDARY) != 0;
    const int plan_status = start_is_boundary
        ? lpr_plan_full(&decoder, bytes, size, plan, &skipped)
        : lpr_plan_local(&decoder, bytes, size, plan, &skipped,
                         ambiguous, context);
    if (plan_status != 0) {
        result->failed_sites = 1;
        return -1;
    }
    result->skipped_sites = skipped;
    if (plan != 0) {
        lpr_apply_plan(bytes, size, plan, result);
        return 0;
    }
    const int apply_status = start_is_boundary
        ? lpr_apply_full_second_pass(&decoder, bytes, size, result)
        : lpr_apply_local_second_pass(&decoder, bytes, size, ambiguous,
                                      context, result);
    if (apply_status != 0) {
        result->failed_sites = 1;
        return -1;
    }
    return 0;
}

/* ISOLATION.md "Guest executable memory". Every resynchronized decode path
 * that reaches the WRPKRU candidate at `candidate` must end an instruction
 * exactly at its 0F and decode `01 EF` (ADD %ebp,%edi) as the next one; then
 * that ADD is the same instruction as `03 FD` (ADD %edi <- %ebp, same flags).
 * One disagreeing path leaves the bytes, and the caller's scan refuses the
 * range: the scan, not this decoder, is the security property. */
static int lpr_wrpkru_split_add(const ZydisDecoder *decoder, const uint8_t *bytes,
                                uint64_t size, uint64_t candidate,
                                lpr_decode_cache_t *cache)
{
    if (candidate + 3u > size) return 0;
    ZydisDecodedInstruction add;
    if (lpr_decode(decoder, bytes, size, candidate + 1u, &add) != 2 ||
        add.mnemonic != ZYDIS_MNEMONIC_ADD)
        return 0;
    const uint64_t window = candidate > LPR_RESYNC_WINDOW_BYTES
        ? candidate - LPR_RESYNC_WINDOW_BYTES
        : 0;
    const uint64_t last_start = window == 0 ? 0 : window + 15u;
    uint64_t split_paths = 0;
    for (uint64_t start = window; start <= last_start && start <= candidate; ++start) {
        uint64_t pos = start;
        while (pos <= candidate) {
            const int length = lpr_decode_cached(decoder, bytes, size, pos, cache, 0);
            if (length <= 0) break;
            pos += (uint64_t)length;
        }
        if (pos <= candidate) continue; /* not a surviving instruction stream */
        if (pos != candidate + 1u) return 0;
        split_paths++;
    }
    return split_paths != 0;
}

int lpr_patch_scan_wrpkru(uint8_t *bytes, uint64_t size, uint64_t *rewritten)
{
    if (rewritten) *rewritten = 0;
    if (bytes == 0 && size != 0) return -1;
    ZydisDecoder decoder;
    if (ZYAN_FAILED(ZydisDecoderInit(&decoder, ZYDIS_MACHINE_MODE_LONG_64,
                                     ZYDIS_STACK_WIDTH_64)))
        return -1;
    lpr_decode_cache_t cache;
    for (uint64_t i = 0; i < LPR_DECODE_CACHE_SLOTS; ++i) cache.summaries[i] = 0;
    uint64_t remaining = 0;
    for (uint64_t pos = 0; pos + 3u <= size; ++pos) {
        if (bytes[pos] != 0x0f || bytes[pos + 1u] != 0x01 || bytes[pos + 2u] != 0xef)
            continue;
        if (lpr_wrpkru_split_add(&decoder, bytes, size, pos, &cache)) {
            /* The cache describes the old bytes only around this site; the
             * rewrite keeps every instruction length, so it stays valid. */
            bytes[pos + 1u] = 0x03;
            bytes[pos + 2u] = 0xfd;
            if (rewritten) ++*rewritten;
        } else {
            ++remaining;
        }
    }
    return remaining ? 1 : 0;
}

#include "fork-memory.h"
#include "patch.h"
#include <windows.h>

#include <Zydis/Zydis.h>
#include "patch_scan.h"
#include "thread.h"

static struct win7_fs_site *fs_sites;
static size_t fs_site_count;
static size_t fs_site_capacity;
static SRWLOCK fs_lock = SRWLOCK_INIT;

enum { BLOCK_BYTES = 65536, CODE_OFFSET = 4096, THUNK_BOUND = 48 };

struct tls_block {
    struct tls_block *next;
    uintptr_t section;
    size_t section_size;
    size_t used;
};
static struct tls_block *live_blocks;

static bool near_jump(uintptr_t instruction, uintptr_t target, uint32_t *displacement)
{
    int64_t distance = (int64_t)target - (int64_t)(instruction + 5);
    if (distance < INT32_MIN || distance > INT32_MAX) return false;
    *displacement = (uint32_t)(int32_t)distance;
    return true;
}

static void write_u32(uint8_t *bytes, uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i) bytes[i] = (uint8_t)(value >> (i * 8));
}

static struct tls_block *allocate_tls_block(uintptr_t site)
{
    SYSTEM_INFO system;
    GetSystemInfo(&system);
    uintptr_t granularity = system.dwAllocationGranularity;
    uintptr_t candidate = (site + granularity) & ~(granularity - 1);
    /* Leave low addresses clear for the Windows loader and its shared views.
       Fork restores the guest's direct branches to these same addresses. */
    if (candidate < 0x10000000u) candidate = 0x10000000u;
    MEMORY_BASIC_INFORMATION region;
    while (candidate - site <= 0x70000000u &&
           VirtualQuery((void *)candidate, &region, sizeof(region))) {
        uintptr_t base = (uintptr_t)region.BaseAddress;
        if (region.State == MEM_FREE && region.RegionSize >= candidate - base + BLOCK_BYTES) {
            struct tls_block *block = VirtualAlloc((void *)candidate, BLOCK_BYTES,
                                                   MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            if (block) return block;
        }
        uintptr_t end = base + region.RegionSize;
        if (end <= candidate || end > UINTPTR_MAX - granularity) break;
        candidate = (end + granularity - 1) & ~(granularity - 1);
    }
    return NULL;
}

static bool emit_tls_thunk(const struct win7_fs_site *site, uint32_t tls_offset,
                            uintptr_t section, size_t size, struct tls_block **blocks)
{
    if (site->reg == 4) return false; /* The thunk borrows the stack pointer. */
    struct tls_block *block = *blocks;
    if (!block || block->used + THUNK_BOUND > BLOCK_BYTES) {
        block = allocate_tls_block(site->address);
        if (!block) return false;
        *block = (struct tls_block) {*blocks, section, size, CODE_OFFSET};
        *blocks = block;
    }

    uint8_t *start = (uint8_t *)block + block->used, *out = start;
    uint32_t to_thunk, from_thunk;
    if (!near_jump(site->address, (uintptr_t)start, &to_thunk)) return false;
    unsigned scratch = site->reg == 11 ? 2 : 3; /* r10 or r11 */

    /* Preserve arithmetic flags and the guest's red zone around the scratch
       spill. The memory instruction below is the only one that changes flags. */
    static const uint8_t lower[] = {0x48, 0x8d, 0x64, 0x24, 0x80};
    for (unsigned i = 0; i < sizeof(lower); ++i) *out++ = lower[i];
    *out++ = 0x41; *out++ = 0x50 + scratch;
    *out++ = 0x65; *out++ = 0x4c; *out++ = 0x8b;
    *out++ = (scratch << 3) | 4; *out++ = 0x25;
    write_u32(out, tls_offset);
    out += 4;

    *out++ = 0x41 | (site->width == 8 ? 8 : 0) | (site->reg >= 8 ? 4 : 0);
    *out++ = site->operation;
    *out++ = 0x80 | ((site->reg & 7) << 3) | scratch;
    write_u32(out, (uint32_t)site->displacement);
    out += 4;
    if (site->operation == 0xc7) {
        write_u32(out, site->immediate);
        out += 4;
    } else if (site->operation == 0x83) {
        *out++ = (uint8_t)site->immediate;
    }

    *out++ = 0x41; *out++ = 0x58 + scratch;
    static const uint8_t raise[] = {0x48, 0x8d, 0xa4, 0x24, 0x80, 0, 0, 0};
    for (unsigned i = 0; i < sizeof(raise); ++i) *out++ = raise[i];
    if (!near_jump((uintptr_t)out, site->address + site->length, &from_thunk)) return false;
    *out++ = 0xe9;
    write_u32(out, from_thunk);
    out += 4;

    uint8_t *original = (uint8_t *)site->address;
    original[0] = 0xe9;
    write_u32(original + 1, to_thunk);
    for (unsigned i = 5; i < site->length; ++i) original[i] = 0x90;
    block->used += out - start;
    return true;
}

static bool finish_tls_blocks(struct tls_block *blocks, bool ok)
{
    for (struct tls_block *block = blocks; ok && block; block = block->next) {
        uint8_t *code = (uint8_t *)block + CODE_OFFSET;
        size_t size = block->used - CODE_OFFSET;
        DWORD old;
        if (size && (!VirtualProtect(code, size, PAGE_EXECUTE_READ, &old) ||
                     !FlushInstructionCache(GetCurrentProcess(), code, size)))
            ok = false;
    }
    AcquireSRWLockExclusive(&fs_lock);
    while (blocks) {
        struct tls_block *next = blocks->next;
        if (ok && blocks->used > CODE_OFFSET) {
            blocks->next = live_blocks;
            live_blocks = blocks;
        } else {
            VirtualFree(blocks, 0, MEM_RELEASE);
        }
        blocks = next;
    }
    ReleaseSRWLockExclusive(&fs_lock);
    return ok;
}

static size_t fs_site_position(uintptr_t address)
{
    size_t low = 0, high = fs_site_count;
    while (low < high) {
        size_t middle = low + (high - low) / 2;
        if (fs_sites[middle].address < address) low = middle + 1;
        else high = middle;
    }
    return low;
}

bool win7_find_fs_site(uintptr_t address, struct win7_fs_site *site)
{
    AcquireSRWLockShared(&fs_lock);
    size_t index = fs_site_position(address);
    bool found = index < fs_site_count && fs_sites[index].address == address;
    if (found) *site = fs_sites[index];
    ReleaseSRWLockShared(&fs_lock);
    return found;
}

static bool insert_fs_site(const struct win7_fs_site *site)
{
    if (fs_site_count == fs_site_capacity) {
        if (fs_site_capacity > SIZE_MAX / 2 / sizeof(*fs_sites)) return false;
        size_t capacity = fs_site_capacity ? fs_site_capacity * 2 : 2048;
        struct win7_fs_site *grown = VirtualAlloc(NULL, capacity * sizeof(*grown),
                                                 MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!grown) return false;
        for (size_t i = 0; i < fs_site_count; ++i) grown[i] = fs_sites[i];
        if (fs_sites) VirtualFree(fs_sites, 0, MEM_RELEASE);
        fs_sites = grown;
        fs_site_capacity = capacity;
    }
    size_t index = fs_site_position(site->address);
    if (index < fs_site_count && fs_sites[index].address == site->address) return false;
    for (size_t i = fs_site_count; i > index; --i) fs_sites[i] = fs_sites[i - 1];
    fs_sites[index] = *site;
    ++fs_site_count;
    return true;
}

void win7_forget_fs_sites(uintptr_t start, size_t size)
{
    AcquireSRWLockExclusive(&fs_lock);
    size_t used = 0;
    for (size_t i = 0; i < fs_site_count; ++i) {
        uintptr_t address = fs_sites[i].address;
        if (address < start || address - start >= size) fs_sites[used++] = fs_sites[i];
    }
    fs_site_count = used;
    struct tls_block **entry = &live_blocks;
    while (*entry) {
        struct tls_block *block = *entry;
        if (block->section >= start && block->section - start <= size &&
            block->section_size <= size - (block->section - start)) {
            *entry = block->next;
            VirtualFree(block, 0, MEM_RELEASE);
        } else entry = &block->next;
    }
    ReleaseSRWLockExclusive(&fs_lock);
}

/* The static guests use MOV and SUB with an absolute, signed disp32 relative to FS.
   Reject other FS forms before making the image executable. */
static bool patch_fs_move(uint8_t *code, unsigned length, uint32_t tls_offset,
                          uintptr_t section, size_t size, struct tls_block **blocks)
{
    if (length < 8 || length > 12 || code[0] != 0x64) return false;
    bool wide = code[1] == 0x48 || code[1] == 0x4c;
    unsigned op = wide ? 2 : 1;
    uint8_t rex = wide ? code[1] : 0;
    uint8_t operation = code[op];
    uint8_t modrm = code[op + 1];
    if ((modrm & 0xc7) != 4 || code[op + 2] != 0x25) return false;

    uint32_t immediate = 0;
    if (operation == 0xc7 && !wide && modrm == 4 && length == 12) {
        for (unsigned i = 0; i < 4; ++i)
            immediate |= (uint32_t)code[op + 7 + i] << (i * 8);
    } else if (operation == 0x83 && !wide && modrm == 0x3c && length == 9) {
        immediate = (uint32_t)(int32_t)(int8_t)code[op + 7];
    } else if (length != op + 7 ||
               (operation != 0x8b && operation != 0x89 && (operation != 0x2b || !wide))) {
        return false;
    }

    uint32_t displacement = 0;
    for (unsigned i = 0; i < 4; ++i)
        displacement |= (uint32_t)code[op + 3 + i] << (i * 8);

    struct win7_fs_site site = {
        .address = (uintptr_t)code,
        .displacement = (int32_t)displacement,
        .immediate = immediate,
        .length = length,
        .reg = ((code[op + 1] >> 3) & 7) | ((rex & 4) << 1),
        .width = wide ? 8 : 4,
        .operation = code[op],
    };
    if (tls_offset && emit_tls_thunk(&site, tls_offset, section, size, blocks)) return true;
    AcquireSRWLockExclusive(&fs_lock);
    bool added = insert_fs_site(&site);
    ReleaseSRWLockExclusive(&fs_lock);
    if (!added) return false;
    code[0] = 0x0f;
    code[1] = 0x0b;
    return true;
}

bool win7_patch_code(uint8_t *code, size_t size, uintptr_t *failure_address)
{
    *failure_address = (uintptr_t)code;
    lpr_patch_scan_result_t result;
    if (lpr_patch_scan_syscalls(code, size, LPR_PATCH_SCAN_START_BOUNDARY, &result) != 0)
        return false;

    ZydisDecoder decoder;
    if (ZYAN_FAILED(ZydisDecoderInit(&decoder, ZYDIS_MACHINE_MODE_LONG_64,
                                     ZYDIS_STACK_WIDTH_64)))
        return false;

    uint32_t tls_offset = win7_fast_fs_offset();
    struct tls_block *blocks = NULL;
    for (size_t offset = 0; offset < size;) {
        uint8_t *instruction_bytes = code + offset;
        *failure_address = (uintptr_t)instruction_bytes;
        ZydisDecodedInstruction instruction;
        if (ZYAN_FAILED(ZydisDecoderDecodeInstruction(&decoder, NULL, instruction_bytes,
                                                      size - offset, &instruction)))
            return finish_tls_blocks(blocks, false);
        for (unsigned i = 0; i < instruction.raw.prefix_count; ++i) {
            if (instruction.raw.prefixes[i].value != 0x64) continue;
            if (!patch_fs_move(instruction_bytes, instruction.length, tls_offset,
                               (uintptr_t)code, size, &blocks))
                return finish_tls_blocks(blocks, false);
            break;
        }
        offset += instruction.length;
    }
    return finish_tls_blocks(blocks, true);
}

bool win7_patch_fork_save(struct win7_fork_memory *memory)
{
    if (!win7_fork_memory_write(memory, &fs_site_count, sizeof(fs_site_count)) ||
        !win7_fork_memory_write(memory, fs_sites, fs_site_count * sizeof(*fs_sites)) ||
        !win7_fork_memory_write(memory, &live_blocks, sizeof(live_blocks))) return false;
    for (struct tls_block *block = live_blocks; block; block = block->next)
        if (!win7_fork_memory_save_region(memory, (uintptr_t)block, BLOCK_BYTES, true)) return false;
    return true;
}

bool win7_patch_fork_load(struct win7_fork_memory *memory)
{
    if (!win7_fork_memory_read(memory, &fs_site_count, sizeof(fs_site_count)) ||
        fs_site_count > (memory->size - memory->used) / sizeof(*fs_sites)) return false;
    if (fs_site_count) {
        size_t size = fs_site_count * sizeof(*fs_sites);
        fs_sites = VirtualAlloc(NULL, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!fs_sites || !win7_fork_memory_read(memory, fs_sites, size)) return false;
        fs_site_capacity = fs_site_count;
    }
    if (!win7_fork_memory_read(memory, &live_blocks, sizeof(live_blocks))) return false;
    for (struct tls_block *block = live_blocks; block; block = block->next)
        if (!win7_fork_memory_load_region(memory, (uintptr_t)block, BLOCK_BYTES, true)) return false;
    return true;
}

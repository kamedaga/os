#include "lpr_seccomp_bpf.h"
#include <pacha/status.h>

/* Instruction classes, sizes, modes and operations of classic BPF. */
enum {
    LD = 0x00, LDX = 0x01, ST = 0x02, STX = 0x03, ALU = 0x04, JMP = 0x05, RET = 0x06, MISC = 0x07,
    W = 0x00, H = 0x08, B = 0x10,
    IMM = 0x00, ABS = 0x20, IND = 0x40, MEM = 0x60, LEN = 0x80, MSH = 0xa0,
    ADD = 0x00, SUB = 0x10, MUL = 0x20, DIV = 0x30, OR = 0x40, AND = 0x50,
    LSH = 0x60, RSH = 0x70, NEG = 0x80, MOD = 0x90, XOR = 0xa0,
    JA = 0x00, JEQ = 0x10, JGT = 0x20, JGE = 0x30, JSET = 0x40,
    K = 0x00, X = 0x08, RET_A = 0x10,
    TAX = 0x00, TXA = 0x80,
    MEMWORDS = 16,
};

static int conditional_jump(uint16_t code)
{
    switch (code) {
    case JMP | JEQ | K: case JMP | JEQ | X:
    case JMP | JGT | K: case JMP | JGT | X:
    case JMP | JGE | K: case JMP | JGE | X:
    case JMP | JSET | K: case JMP | JSET | X:
        return 1;
    }
    return 0;
}

/* seccomp_check_filter(): the codes a seccomp filter may use. Linux checks
 * bpf_check_classic() first; every code here is also allowed there, so this
 * set alone decides which codes pass both. MOD and the packet loads (H/B ABS,
 * IND, MSH) pass the classic check but not this one. */
static int seccomp_code(uint16_t code)
{
    switch (code) {
    case LD | W | ABS: case LD | W | LEN: case LDX | W | LEN:
    case RET | K: case RET | RET_A:
    case ALU | ADD | K: case ALU | ADD | X:
    case ALU | SUB | K: case ALU | SUB | X:
    case ALU | MUL | K: case ALU | MUL | X:
    case ALU | DIV | K: case ALU | DIV | X:
    case ALU | AND | K: case ALU | AND | X:
    case ALU | OR | K: case ALU | OR | X:
    case ALU | XOR | K: case ALU | XOR | X:
    case ALU | LSH | K: case ALU | LSH | X:
    case ALU | RSH | K: case ALU | RSH | X:
    case ALU | NEG:
    case LD | IMM: case LDX | IMM:
    case MISC | TAX: case MISC | TXA:
    case LD | MEM: case LDX | MEM: case ST: case STX:
    case JMP | JA:
        return 1;
    }
    return conditional_jump(code);
}

/* check_load_and_stores(): a scratch word is read only after a store to it
 * on every path. As in Linux, a jump resets the running set (its fallthrough
 * is never taken), while the instruction after a RET inherits the RET's set. */
static int scratch_ok(const struct lpr_seccomp_insn *prog, uint32_t len)
{
    uint16_t masks[LPR_SECCOMP_MAX_INSNS];
    uint16_t valid = 0;
    for (uint32_t pc = 0; pc < len; ++pc) masks[pc] = 0xffff;
    for (uint32_t pc = 0; pc < len; ++pc) {
        const struct lpr_seccomp_insn *insn = &prog[pc];
        valid &= masks[pc];
        switch (insn->code) {
        case ST: case STX:
            valid |= (uint16_t)(1u << insn->k);
            break;
        case LD | MEM: case LDX | MEM:
            if (!(valid & (1u << insn->k))) return 0;
            break;
        case JMP | JA:
            masks[pc + 1 + insn->k] &= valid;
            valid = 0xffff;
            break;
        default:
            if (conditional_jump(insn->code)) {
                masks[pc + 1 + insn->jt] &= valid;
                masks[pc + 1 + insn->jf] &= valid;
                valid = 0xffff;
            }
        }
    }
    return 1;
}

int lpr_seccomp_bpf_check(const struct lpr_seccomp_insn *prog, uint32_t len)
{
    if (!prog || !len || len > LPR_SECCOMP_MAX_INSNS) return -LPR_LINUX_EINVAL;
    for (uint32_t pc = 0; pc < len; ++pc) {
        const struct lpr_seccomp_insn *insn = &prog[pc];
        if (!seccomp_code(insn->code)) return -LPR_LINUX_EINVAL;
        switch (insn->code) {
        case ALU | DIV | K:
            if (!insn->k) return -LPR_LINUX_EINVAL;
            break;
        case ALU | LSH | K: case ALU | RSH | K:
            if (insn->k >= 32) return -LPR_LINUX_EINVAL;
            break;
        case LD | MEM: case LDX | MEM: case ST: case STX:
            if (insn->k >= MEMWORDS) return -LPR_LINUX_EINVAL;
            break;
        case JMP | JA:
            /* Forward only and inside the program: no loops. */
            if (insn->k >= len - pc - 1) return -LPR_LINUX_EINVAL;
            break;
        case LD | W | ABS:
            /* Aligned and inside struct seccomp_data. */
            if (insn->k >= sizeof(struct lpr_seccomp_data) || insn->k & 3)
                return -LPR_LINUX_EINVAL;
            break;
        default:
            if (conditional_jump(insn->code) &&
                (pc + insn->jt + 1 >= len || pc + insn->jf + 1 >= len))
                return -LPR_LINUX_EINVAL;
        }
    }
    uint16_t last = prog[len - 1].code;
    if (last != (RET | K) && last != (RET | RET_A)) return -LPR_LINUX_EINVAL;
    return scratch_ok(prog, len) ? 0 : -LPR_LINUX_EINVAL;
}

static uint32_t data_word(const struct lpr_seccomp_data *data, uint32_t offset)
{
    const uint8_t *bytes = (const uint8_t *)data + offset;
    return (uint32_t)bytes[0] | (uint32_t)bytes[1] << 8 |
        (uint32_t)bytes[2] << 16 | (uint32_t)bytes[3] << 24;
}

uint32_t lpr_seccomp_bpf_run(const struct lpr_seccomp_insn *prog, uint32_t len,
    const struct lpr_seccomp_data *data)
{
    uint32_t a = 0, x = 0, mem[MEMWORDS] = {0};
    uint32_t pc = 0;
    /* A verified program always reaches a RET inside LEN; anything else
     * fails closed instead of reading past it. */
    while (pc < len) {
        const struct lpr_seccomp_insn *insn = &prog[pc++];
        const uint32_t k = insn->k;
        switch (insn->code) {
        case LD | W | ABS: a = data_word(data, k); break;
        case LD | W | LEN: a = sizeof(*data); break;
        case LDX | W | LEN: x = sizeof(*data); break;
        case LD | IMM: a = k; break;
        case LDX | IMM: x = k; break;
        case LD | MEM: a = mem[k]; break;
        case LDX | MEM: x = mem[k]; break;
        case ST: mem[k] = a; break;
        case STX: mem[k] = x; break;
        case MISC | TAX: x = a; break;
        case MISC | TXA: a = x; break;
        case ALU | ADD | K: a += k; break;
        case ALU | ADD | X: a += x; break;
        case ALU | SUB | K: a -= k; break;
        case ALU | SUB | X: a -= x; break;
        case ALU | MUL | K: a *= k; break;
        case ALU | MUL | X: a *= x; break;
        case ALU | DIV | K: a /= k; break;
        case ALU | DIV | X:
            if (!x) return 0;
            a /= x;
            break;
        case ALU | AND | K: a &= k; break;
        case ALU | AND | X: a &= x; break;
        case ALU | OR | K: a |= k; break;
        case ALU | OR | X: a |= x; break;
        case ALU | XOR | K: a ^= k; break;
        case ALU | XOR | X: a ^= x; break;
        case ALU | LSH | K: a <<= k; break;
        case ALU | LSH | X: a <<= x & 31; break;
        case ALU | RSH | K: a >>= k; break;
        case ALU | RSH | X: a >>= x & 31; break;
        case ALU | NEG: a = 0u - a; break;
        case JMP | JA: pc += k; break;
        case JMP | JEQ | K: pc += a == k ? insn->jt : insn->jf; break;
        case JMP | JEQ | X: pc += a == x ? insn->jt : insn->jf; break;
        case JMP | JGT | K: pc += a > k ? insn->jt : insn->jf; break;
        case JMP | JGT | X: pc += a > x ? insn->jt : insn->jf; break;
        case JMP | JGE | K: pc += a >= k ? insn->jt : insn->jf; break;
        case JMP | JGE | X: pc += a >= x ? insn->jt : insn->jf; break;
        case JMP | JSET | K: pc += a & k ? insn->jt : insn->jf; break;
        case JMP | JSET | X: pc += a & x ? insn->jt : insn->jf; break;
        case RET | K: return k;
        case RET | RET_A: return a;
        default: return LPR_SECCOMP_RET_KILL_PROCESS;
        }
    }
    return LPR_SECCOMP_RET_KILL_PROCESS;
}

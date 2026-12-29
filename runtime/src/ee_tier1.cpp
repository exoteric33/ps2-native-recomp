#include "ee_tier1.hpp"

#include "ps2/memory.hpp"
#include "ps2/os.hpp"

#include <array>
#include <cstddef>
#include <cstdio>
#include <cstring>

#if defined(__x86_64__) && (defined(_WIN32) || defined(__linux__))
#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#else
#include <sys/mman.h>
#endif

namespace ps2::ee::tier1 {
namespace {

using enum recomp::Op;
using recomp::Insn;
using Word = std::uint32_t;
using Wide = std::uint64_t;
using Code = Wide (*)(Cpu &);
constexpr Word kPage = 4096, kSlot = 1024, kWays = 4, kSets = 8192, kMaxWords = 32;
constexpr Wide kSlow = Wide{1} << 32;
Stats counters;
bool available = true;
int override_enabled = -1;

// Four blocks share a page (a block has some 300 bytes on average, and a longer one is cut in two). Only the EE thread
// changes permissions and only while no block is on the stack. A call out of generated code is restricted to register arithmetic.
// Never freed: the emulation thread may still be in a block while the program ends.
struct Pages {
#ifdef _WIN32
    static constexpr Word kCode = kSlot * kWays * kSets, kTable = kWays * kSets * sizeof(RUNTIME_FUNCTION);
    std::uint8_t *base = static_cast<std::uint8_t *>(VirtualAlloc(nullptr, kCode + kTable + kPage, MEM_RESERVE, PAGE_NOACCESS));
    // Windows looks for the handler of a fault by walking the stack with unwind information, the crash report (host/crash.cpp) too. A frame it
    // knows nothing of ends the program without a word, so every slot is announced as one function with the frame of begin().
    Pages() {
        if (!base) return;
        auto *table = static_cast<RUNTIME_FUNCTION *>(static_cast<void *>(VirtualAlloc(base + kCode, kTable + kPage, MEM_COMMIT, PAGE_READWRITE)));
        if (!table) return;
        // version 1, the prologue is 9 bytes, 2 codes: at 9 "sub rsp, 32" (UWOP_ALLOC_SMALL, 32 / 8 - 1), at 5 "push rbx" (UWOP_PUSH_NONVOL, register 3)
        constexpr std::uint8_t info[] = {1, 9, 2, 0, 9, 3 << 4 | 2, 5, 3 << 4 | 0};
        std::memcpy(base + kCode + kTable, info, sizeof info);
        for (Word i = 0; i < kWays * kSets; ++i) {
            table[i].BeginAddress = i * kSlot;
            table[i].EndAddress = (i + 1) * kSlot;
            table[i].UnwindData = kCode + kTable;
        }
        RtlAddFunctionTable(table, kWays * kSets, reinterpret_cast<DWORD64>(base));
    }
#else
    std::uint8_t *base = static_cast<std::uint8_t *>(mmap(nullptr, kSlot * kWays * kSets, PROT_NONE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0));
#endif
    Code publish(Word index, const std::uint8_t *bytes, Word size) {
#ifdef _WIN32
        if (!base) return nullptr;
        auto *p = base + index * kSlot, *page = base + index * kSlot / kPage * kPage;
        DWORD old;
        if (!VirtualAlloc(page, kPage, MEM_COMMIT, PAGE_READWRITE) || !VirtualProtect(page, kPage, PAGE_READWRITE, &old)) return nullptr;
#else
        if (base == MAP_FAILED) return nullptr;
        auto *p = base + index * kSlot, *page = base + index * kSlot / kPage * kPage;
        if (mprotect(page, kPage, PROT_READ | PROT_WRITE)) return nullptr;
#endif
        std::memcpy(p, bytes, size);
#ifdef _WIN32
        if (!VirtualProtect(page, kPage, PAGE_EXECUTE_READ, &old) || !FlushInstructionCache(GetCurrentProcess(), p, size)) return nullptr;
#else
        if (mprotect(page, kPage, PROT_READ | PROT_EXEC)) return nullptr;
        __builtin___clear_cache(reinterpret_cast<char *>(p), reinterpret_cast<char *>(p + size));
#endif
        return reinterpret_cast<Code>(p);
    }
};

// RBX holds &Cpu across calls. RAX, RCX, RDX and XMM0 are scratch on both ABIs.
// Only constants from the translator choose instructions and call destinations.
// Guest immediates are data, and register indices are five-bit fields.
struct Emitter {
    std::uint8_t buf[kSlot];
    Word size = 0;

    template <typename... Bytes> void emit(Bytes... bytes) {
        ((buf[size++] = static_cast<std::uint8_t>(bytes)), ...);
    }
    void imm(Word x) { std::memcpy(buf + size, &x, 4); size += 4; }
    void wide(Wide x) { std::memcpy(buf + size, &x, 8); size += 8; }
    static Word reg(Word i) { return offsetof(Cpu, r) + 16 * i; }
    static Word fpr(Word i) { return offsetof(Cpu, f) + 4 * i; }
    static Word vf(Word i) { return offsetof(Cpu, vu0) + offsetof(Vu0Regs, vf) + 16 * i; }
    void begin() {
        emit(0xf3, 0x0f, 0x1e, 0xfa, 0x53);  // endbr64, push rbx (align RSP)
#ifdef _WIN32
        emit(0x48, 0x83, 0xec, 32, 0x48, 0x89, 0xcb);  // shadow space (the frame is described in Pages), mov rbx,rcx
#else
        emit(0x48, 0x89, 0xfb);  // mov rbx,rdi
#endif
    }
    void end() {
#ifdef _WIN32
        emit(0x48, 0x83, 0xc4, 32);
#endif
        emit(0x5b, 0xc3);
    }
    void helper(Helper fn, Word word) {
#ifdef _WIN32
        emit(0x48, 0x89, 0xd9, 0xba);  // rcx = rbx, edx = word
#else
        emit(0x48, 0x89, 0xdf, 0xbe);  // rdi = rbx, esi = word
#endif
        imm(word);
        emit(0x48, 0xb8); wide(reinterpret_cast<Wide>(fn));
        emit(0xff, 0xd0);  // call rax
    }
    void load(Word offset) { emit(0x48, 0x8b, 0x83); imm(offset); }
    void store(Word offset) { emit(0x48, 0x89, 0x83); imm(offset); }
    void src(Word r) {
        if (r) load(reg(r));
        else emit(0x31, 0xc0);
    }
    void dst(Word r, bool sign = false) {
        if (!r) return;
        if (sign) emit(0x48, 0x63, 0xc0);  // movsxd rax,eax
        store(reg(r));
    }
    void compare(Word r) {
        if (r) { emit(0x48, 0x3b, 0x83); imm(reg(r)); }
        else emit(0x48, 0x85, 0xc0);
    }
    void flag(Word cc) { emit(0x0f, 0x90 | cc, 0xc0, 0x0f, 0xb6, 0xc0); } // setcc al, movzx eax,al
    void packed(Word dest, Word left, Word op = 0, Word right = 0) {
        emit(0x66, 0x0f, 0x6f, 0x83); imm(left);
        if (op) { emit(0x66, 0x0f, op, 0x83); imm(right); }
        emit(0x66, 0x0f, 0x7f, 0x83); imm(dest);
    }

    // Return the number of completed words on an exceptional access. The caller runs
    // that one instruction via the normal memory helpers, then checks the code afresh.
    void guard(Word ok, Word n) {
        emit(0x70 | ok, 0);
        const Word start = size;
        emit(0x48, 0xb8); wide(kSlow | n);
        end();
        buf[start - 1] = static_cast<std::uint8_t>(size - start);
    }
    void memory(const Insn &i, Word n, Word width, bool write, bool sign = false) {
        const Word rt = i.rt();
        const bool fp = i.op == Lwc1 || i.op == Swc1, vu = i.op == Lqc2 || i.op == Sqc2;
        const Word offset = fp ? fpr(rt) : vu ? vf(rt) : reg(rt);
        src(i.rs());
        emit(0x05); imm(i.simm());  // add eax,imm32 (zero-extend address)
        if (width == 16) emit(0x83, 0xe0, 0xf0);
        emit(0x3d); imm(kRamSize - width);
        guard(6, n); // jbe
        if (write) {
            emit(0x48, 0xb9); wide(reinterpret_cast<Wide>(&g_store_ram_end));
            emit(0x3b, 0x01);  // cmp eax,[rcx] (store watch)
            guard(2, n);
            // Any overlap with a later instruction, even an unaligned store that
            // straddles the boundary, must invalidate before we execute that word.
            emit(0x8d, 0x90); imm(width - 1u - (i.pc + 4));  // lea edx,[rax + disp32]
            emit(0x81, 0xfa); imm(4 * kMaxWords + width - 1);
            guard(3, n); // jae
        }
        emit(0x48, 0xb9); wide(reinterpret_cast<Wide>(g_ram));
        if (width == 16) {
            if (write) {
                emit(0x66, 0x0f, 0x6f, 0x83); imm(offset);
                emit(0xf3, 0x0f, 0x7f, 0x04, 0x01); // movdqu [rcx+rax],xmm0
            } else if (rt) {
                emit(0xf3, 0x0f, 0x6f, 0x04, 0x01);
                emit(0x66, 0x0f, 0x7f, 0x83); imm(offset);
            }
        } else if (write) {
            if (!rt && !fp) emit(0x31, 0xd2);
            else {
                if (width == 8) emit(0x48);
                emit(0x8b, 0x93); imm(offset);
            }
            if (width == 8) emit(0x48);
            if (width == 2) emit(0x66);
            emit(width == 1 ? 0x88 : 0x89, 0x14, 0x01);  // [rcx+rax] = rdx
        } else if (fp || rt) {
            if (width == 1 || width == 2) emit(0x48, 0x0f, (sign ? 0xbe : 0xb6) + width - 1);
            else if (width == 8) emit(0x48, 0x8b);
            else if (sign) emit(0x48, 0x63);
            else emit(0x8b);
            emit(0x04, 0x01);
            if (!fp) emit(0x48);
            emit(0x89, 0x83); imm(offset);
        }
    }

    // At a branch return the decision or register target in EAX. The shared loop
    // handles links, slots (including nested branches), preemption and tail calls.
    bool branch(const Insn &i) {
        Word cc;
        switch (i.op) {
        case J: case Jal: emit(0xb8); imm(1); return true;
        case Jr: case Jalr: src(i.rs()); emit(0x89, 0xc0); return true;
        case Beq: case Beql: cc = 4; break;
        case Bne: case Bnel: cc = 5; break;
        case Blez: case Blezl: cc = 14; break;
        case Bgtz: case Bgtzl: cc = 15; break;
        case Bltz: case Bltzl: case Bltzal: case Bltzall: cc = 12; break;
        case Bgez: case Bgezl: case Bgezal: case Bgezall: cc = 13; break;
        case Bc1f: case Bc1fl: case Bc1t: case Bc1tl:
            emit(0xf7, 0x83); imm(offsetof(Cpu, fcr31)); imm(kFpuCondition);
            flag(i.op == Bc1t || i.op == Bc1tl ? 5 : 4);
            return true;
        default: return false;
        }
        src(i.rs());
        compare(cc == 4 || cc == 5 ? i.rt() : 0);
        flag(cc);
        return true;
    }

    bool plain(const Insn &i, Word n) {
        const Word rs = i.rs(), rt = i.rt(), rd = i.rd();
        const auto op = i.op;
        switch (op) {
        case Sync: case Cache: case Pref: case Vnop: case Vwaitq: break;
        case Add: case Addu: case Sub: case Subu: case Dadd: case Daddu: case Dsub: case Dsubu:
        case And: case Or: case Nor: case Xor: {
            if (!rd) break;
            const bool narrow = op == Add || op == Addu || op == Sub || op == Subu;
            const bool sub = op == Sub || op == Subu || op == Dsub || op == Dsubu;
            src(rs);
            if (rt) {
                if (!narrow) emit(0x48);
                emit(op == And ? 0x23 : op == Or || op == Nor ? 0x0b : op == Xor ? 0x33 : sub ? 0x2b : 0x03, 0x83);
                imm(reg(rt));
            } else if (op == And) emit(0x31, 0xc0);
            if (op == Nor) emit(0x48, 0xf7, 0xd0);
            dst(rd, narrow);
            break;
        }
        case Addi: case Addiu: case Daddi: case Daddiu: case Andi: case Ori: case Xori: {
            if (!rt) break;
            src(rs);
            const bool narrow = op == Addi || op == Addiu;
            if (!narrow) emit(0x48);
            emit(op == Andi ? 0x25 : op == Ori ? 0x0d : op == Xori ? 0x35 : 0x05);
            imm(op == Andi || op == Ori || op == Xori ? i.uimm() : Word(i.simm()));
            dst(rt, narrow);
            break;
        }
        case Lui:
            if (rt) { emit(0x48, 0xc7, 0x83); imm(reg(rt)); imm(i.uimm() << 16); }
            break;
        case Slt: case Sltu: case Slti: case Sltiu: {
            const bool immediate = op == Slti || op == Sltiu;
            src(rs);
            if (immediate) { emit(0x48, 0x3d); imm(i.simm()); }
            else compare(rt);
            flag(op == Slti || op == Slt ? 12 : 2);
            dst(immediate ? rt : rd);
            break;
        }
        case Movz: case Movn:
            if (!rt) {
                if (op == Movz) { src(rs); dst(rd); }
                break;
            }
            if (rd) {
                src(rs);
                emit(0x48, 0x83, 0xbb); imm(reg(rt)); emit(0);
                emit(0x48, 0x0f, op == Movz ? 0x45 : 0x44, 0x83); imm(reg(rd)); // cmovne/cmove
                dst(rd);
            }
            break;
        case Sll: case Srl: case Sra: case Sllv: case Srlv: case Srav:
        case Dsll: case Dsrl: case Dsra: case Dsllv: case Dsrlv: case Dsrav:
        case Dsll32: case Dsrl32: case Dsra32: {
            if (!rd) break;
            const bool narrow = op >= Sll && op <= Srav;
            const bool variable = (op >= Sllv && op <= Srav) || (op >= Dsllv && op <= Dsrav);
            const bool left = op == Sll || op == Sllv || op == Dsll || op == Dsllv || op == Dsll32;
            const bool logical = op == Srl || op == Srlv || op == Dsrl || op == Dsrlv || op == Dsrl32;
            src(rt);
            if (variable && !rs) { dst(rd, narrow); break; }
            if (variable) { emit(0x8b, 0x8b); imm(reg(rs)); }
            if (!narrow) emit(0x48);
            emit(variable ? 0xd3 : 0xc1, left ? 0xe0 : logical ? 0xe8 : 0xf8);
            if (!variable) emit(i.sa() + (op >= Dsll32 ? 32 : 0));
            dst(rd, narrow);
            break;
        }
        case Mfhi: case Mflo: case Mfhi1: case Mflo1:
            load((op == Mfhi || op == Mfhi1 ? offsetof(Cpu, hi) : offsetof(Cpu, lo)) + (op >= Mfhi1 ? 8 : 0));
            dst(rd);
            break;
        case Mthi: case Mtlo: case Mthi1: case Mtlo1:
            src(rs);
            store((op == Mthi || op == Mthi1 ? offsetof(Cpu, hi) : offsetof(Cpu, lo)) + (op >= Mfhi1 ? 8 : 0));
            break;
        case Lb: case Lbu: memory(i, n, 1, false, op == Lb); break;
        case Lh: case Lhu: memory(i, n, 2, false, op == Lh); break;
        case Lw: case Lwu: case Lwc1: memory(i, n, 4, false, op == Lw); break;
        case Ld: memory(i, n, 8, false); break;
        case Lq: case Lqc2: memory(i, n, 16, false); break;
        case Sb: memory(i, n, 1, true); break;
        case Sh: memory(i, n, 2, true); break;
        case Sw: case Swc1: memory(i, n, 4, true); break;
        case Sd: memory(i, n, 8, true); break;
        case Sq: case Sqc2: memory(i, n, 16, true); break;
        case Mfc1: emit(0x8b, 0x83); imm(fpr(i.fs())); dst(rt, true); break;
        case Mtc1: src(rt); emit(0x89, 0x83); imm(fpr(i.fs())); break;
        case MovS: case NegS: case AbsS:
            emit(0x8b, 0x83); imm(fpr(i.fs()));
            if (op == NegS) { emit(0x35); imm(0x80000000); }
            if (op == AbsS) { emit(0x25); imm(0x7fffffff); }
            emit(0x89, 0x83); imm(fpr(i.fd()));
            break;
        case Qmfc2: case Qmtc2:
            if (i.word & 1) return false; // VU0 interlock
            if (op == Qmfc2 && rt) packed(reg(rt), vf(i.fs()));
            if (op == Qmtc2 && i.fs()) packed(vf(i.fs()), reg(rt));
            break;
#define PACKED(opcode, sse) case opcode: if (rd) packed(reg(rd), reg(rs), sse, reg(rt)); break
        PACKED(Paddb, 0xfc); PACKED(Paddh, 0xfd); PACKED(Paddw, 0xfe);
        PACKED(Psubb, 0xf8); PACKED(Psubh, 0xf9); PACKED(Psubw, 0xfa);
        PACKED(Pceqb, 0x74); PACKED(Pceqh, 0x75); PACKED(Pceqw, 0x76);
        PACKED(Pcgtb, 0x64); PACKED(Pcgth, 0x65); PACKED(Pcgtw, 0x66);
        PACKED(Paddsb, 0xec); PACKED(Paddsh, 0xed); PACKED(Paddub, 0xdc); PACKED(Padduh, 0xdd);
        PACKED(Psubsb, 0xe8); PACKED(Psubsh, 0xe9); PACKED(Psubub, 0xd8); PACKED(Psubuh, 0xd9);
        PACKED(Pand, 0xdb); PACKED(Por, 0xeb); PACKED(Pxor, 0xef);
#undef PACKED
        default:
            if (Helper fn = register_helper(op)) helper(fn, i.word);
            else return false;
        }
        return true;
    }
};

struct Block {
    Code code = nullptr;
    Word pc = 0, count = 0;
    Wide generation = 0;
    Word words[kMaxWords];
    Result result;
};

struct BlockCache {
    Pages pages;
    Block blocks[kSets * kWays];
    Word next[kSets]{};

    Block *lookup(Word pc, const Wide *labels, Wide generation) {
        const Word set = ((pc >> 2) * 0x9e3779b1u) >> 19;
        Word slot = set * kWays;
        for (Word i = slot; i < slot + kWays; ++i) {
            Block &b = blocks[i];
            if (b.count && b.pc == pc) {
                if (b.generation == generation && !std::memcmp(b.words, g_ram + pc, 4 * b.count)) return b.code ? &b : nullptr;
                ++counters.invalidations;
                b.code = nullptr;
                return compile(i, pc, labels, generation);
            }
        }
        return compile(slot + next[set]++ % kWays, pc, labels, generation);
    }

    Block *compile(Word index, Word pc, const Wide *labels, Wide generation) {
        Emitter out;
        out.begin();
        Block &b = blocks[index];
        b.code = nullptr;
        b.pc = pc;
        b.generation = generation;
        b.count = 0;
        b.result = {};
        b.result.slow = false;
        // Never cross a 16 KiB unit or a charge point. Leave room for the longest
        // instruction (a guarded store) and the epilogue before starting each word.
        while (b.count < kMaxWords && out.size + 160 < kSlot) {
            const Word at = pc + b.count * 4;
            const Word bit = (at & 0x3fffu) >> 2;
            if (b.count && (!bit || ((labels[bit >> 6] >> (bit & 63)) & 1))) break;
            Word word;
            std::memcpy(&word, g_ram + at, 4);
            const Insn i = recomp::decode(word, at);
            if (recomp::flow(i.op) != recomp::Flow::None) {
                if (out.branch(i)) {
                    b.words[b.count++] = word;
                    b.result.branch = i;
                } else b.result.slow = true;
                break;
            }
            if (!out.plain(i, b.count)) {
                b.result.slow = true;
                break;
            }
            b.words[b.count++] = word;
            ++b.result.plain;
        }
        if (!b.count) {
            // Remember a slow first word too. Polling a COP0 register in a loop
            // must not continually decode it or evict another block in this set.
            std::memcpy(b.words, g_ram + pc, 4);
            b.count = 1;
            return nullptr;
        }
        if (b.result.branch.op == Invalid) out.emit(0x31, 0xc0);
        out.end();
        b.code = pages.publish(index, out.buf, out.size);
        if (!b.code) {
            available = false;
            std::fprintf(stderr, "[ee-tier1] executable memory unavailable, using interpreter\n");
            return nullptr;
        }
        ++counters.blocks;
        counters.bytes += out.size;
        return &b;
    }
};

}  // namespace

Stats stats() { return counters; }
void set_enabled(bool on) { override_enabled = on; }
bool enabled() {
    static const bool on = [] {
        const auto interp = os::env("PS2_EE_INTERP");
        return os::env("PS2_EE_TIER1") != "0" && (interp.empty() || interp == "0");
    }();
    return available && present() && (override_enabled == -1 ? on : override_enabled != 0);
}
bool present() {
    static const bool there = os::env("PS2_EE_TIER1") != "none";
    return there;
}

Result run(Cpu &c, Word pc, const Wide *labels, Wide generation) {
    if (pc >= kRamSize || (pc & 3) || !available) return {};
    static BlockCache &cache = *new BlockCache;
    const Block *b = cache.lookup(pc, labels, generation);
    if (!b) return {};
    const Wide value = b->code(c);
    ++counters.runs;
    if (value & kSlow) {
        counters.instructions += Word(value);
        return Result{Word(value), {}, 0, true};
    }
    counters.instructions += b->count;
    Result result = b->result;
    result.value = Word(value);
    return result;
}

}  // namespace ps2::ee::tier1
#else
namespace ps2::ee::tier1 {
Stats stats() { return {}; }
void set_enabled(bool) {}
bool enabled() { return false; }
bool present() { return false; }
Result run(Cpu &, std::uint32_t, const std::uint64_t *, std::uint64_t) { return {}; }
}
#endif

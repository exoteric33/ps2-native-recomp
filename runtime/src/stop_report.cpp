// The report of a jump to an address without code: the jump and where its address came from, the callers by their
// stack frames, and what the game asked of the system shortly before. Players send such logs and their discs are not here, so the log has
// to say enough by itself. It is pasted into public places: at most 32 words of the game are printed (12 of code, 4 instructions of the
// trail, 16 of memory), and a word that reads as text is shown as "text".
//
// Everything works on the words in memory, so it is the same for the program's own code, code it loaded later and interpreted code.
#include "stop_report.hpp"

#include "iop/sif.hpp"
#include "ps2/memory.hpp"
#include "ps2/snapshot.hpp"
#include "ps2/system.hpp"
#include "r5900.hpp"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <map>
#include <set>
#include <vector>

namespace ps2::stop_report {

namespace {

using recomp::Flow;
using recomp::Insn;
using recomp::Op;

constexpr std::uint32_t kSp = 29, kRa = 31;
constexpr std::uint32_t kPath = 96;          // instructions looked at before the jump
constexpr std::uint32_t kReach = 0x2000;     // bytes before and after it in which branches are looked for
constexpr std::uint32_t kFunction = 0x8000;  // the longest function, in bytes, a frame is looked for in
constexpr int kCallers = 12;

const char *const kNames[32] = {"zero", "at", "v0", "v1", "a0", "a1", "a2", "a3", "t0", "t1", "t2", "t3", "t4", "t5", "t6", "t7",
                                "s0", "s1", "s2", "s3", "s4", "s5", "s6", "s7", "t8", "t9", "k0", "k1", "gp", "sp", "fp", "ra"};

[[gnu::format(printf, 1, 2)]] std::string print(const char *format, ...) {
    char b[400];
    va_list args;
    va_start(args, format);
    std::vsnprintf(b, sizeof b, format, args);
    va_end(args);
    return b;
}

// A word of main memory (at its own address or a mirror) or of the scratchpad. False for everything else: a hardware register may do
// something when it is read.
bool peek(std::uint32_t a, std::uint32_t &out) {
    out = 0;
    if (a & 3u) return false;
    if (a >> 14 == kScratchpadBase >> 14) {
        out = load<std::uint32_t>(g_spr + (a & (kScratchpadSize - 1)));
        return true;
    }
    if (a >= 0x80000000u && a < 0xC0000000u) a &= 0x1FFFFFFFu;
    else if (a >> 28 == 2u || a >> 28 == 3u) a &= 0x0FFFFFFFu;
    if (a >= kRamSize) return false;
    out = load<std::uint32_t>(g_ram + a);
    return true;
}

bool code(std::uint32_t a, Insn &out) {
    std::uint32_t word = 0;
    if (a >= kRamSize || !peek(a, word)) return false;
    out = recomp::decode(word, a);
    return true;
}

// Does the word read as text? A game's text does not belong in a log; that there is text is worth knowing (an object that was written over).
std::string word_text(std::uint32_t v) {
    bool letters = true;
    for (int i = 0; i < 4; ++i) {
        const std::uint32_t ch = (v >> (8 * i)) & 0xFFu;
        letters = letters && ch >= 0x20u && ch < 0x7Fu;
    }
    return letters ? "text" : print("%08X", v);
}

bool is_call(const Insn &i) {
    const Flow f = recomp::flow(i.op);
    return f == Flow::Call || (f == Flow::CallRegister && i.rd() == kRa) || i.op == Op::Bltzal || i.op == Op::Bgezal || i.op == Op::Bltzall || i.op == Op::Bgezall;
}

// Ends the straight line: what stands behind its delay slot is reached from elsewhere only.
bool leaves(const Insn &i) {
    const Flow f = recomp::flow(i.op);
    return f == Flow::Jump || f == Flow::JumpRegister || i.op == Op::Eret || (recomp::always_branch(i) && !is_call(i));
}

bool is_return(const Insn &i) { return i.op == Op::Jr && i.rs() == kRa; }

// The general register an instruction writes, 0 for none.
std::uint32_t written(const Insn &i) {
    const std::uint32_t major = i.word >> 26;
    if (i.op == Op::Invalid || i.op == Op::Syscall || i.op == Op::Break || i.op == Op::Sync) return 0;
    if (major == 0u || major == 28u) return i.rd();
    if (is_call(i)) return kRa;
    if ((major >= 8u && major <= 15u) || (major >= 24u && major <= 27u) || major == 30u || (major >= 32u && major <= 39u) || major == 55u) return i.rt();
    if ((major == 16u || major == 17u) && (i.rs() == 0u || i.rs() == 2u)) return i.rt();
    if (major == 18u && (i.rs() == 1u || i.rs() == 2u)) return i.rt();
    return 0;
}

// Registers a called function may change (the compilers keep s0 to s7, gp, sp and fp).
bool call_changes(std::uint32_t r) { return (r >= 1u && r <= 15u) || r == 24u || r == 25u || r == kRa; }

bool changes(const Insn &i, std::uint32_t r) {
    if (r == 0u) return false;
    return written(i) == r || (is_call(i) && call_changes(r)) || (i.op == Op::Syscall && (r == 2u || r == 3u));
}

bool adds_constant(const Insn &i) { return i.op == Op::Addiu || i.op == Op::Addi || i.op == Op::Daddiu || i.op == Op::Daddi; }
bool adds(const Insn &i) { return i.op == Op::Addu || i.op == Op::Add || i.op == Op::Daddu || i.op == Op::Dadd; }
bool loads_word(const Insn &i) { return i.op == Op::Lw || i.op == Op::Lwu || i.op == Op::Ld || i.op == Op::Lq; }

// A copy of another register: that register, else 32.
std::uint32_t copied(const Insn &i) {
    if (adds(i) || i.op == Op::Or || i.op == Op::Por) {
        if (i.rt() == 0u) return i.rs();
        if (i.rs() == 0u) return i.rt();
    }
    if (adds_constant(i) && i.simm() == 0) return i.rs();
    return 32u;
}

std::string instruction(const Insn &i) {
    std::string n = recomp::name(i.op);
    for (char &ch : n) ch = ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch + 32) : ch;
    const std::uint32_t major = i.word >> 26;
    const std::string rs = kNames[i.rs()], rt = kNames[i.rt()], rd = kNames[i.rd()];
    if (i.op == Op::Jr) return n + " " + rs;
    if (i.op == Op::Jalr) return n + " " + rs;
    if (i.op == Op::Lui) return n + " " + rt + print(", 0x%X", i.uimm());
    if (major >= 8u && major <= 14u) return n + " " + rt + ", " + rs + print(", %d", i.simm());
    if (major == 25u || major == 24u) return n + " " + rt + ", " + rs + print(", %d", i.simm());
    if (major == 30u || major == 26u || major == 27u || (major >= 32u && major <= 39u) || major == 55u) return n + " " + rt + print(", %d(", i.simm()) + rs + ")";
    if (major == 0u && (i.word & 0x3Fu) >= 32u && (i.word & 0x3Fu) < 48u) return n + " " + rd + ", " + rs + ", " + rt;
    return n + " " + kNames[written(i)];
}

// ---- the way to the jump: the instructions that ran before it, as far back as there was only one way

struct Trail {
    const Cpu &c;
    std::vector<Insn> path;                                  // in the order they ran; the jump, then its delay slot, are the last two
    std::multimap<std::uint32_t, std::uint32_t> sources;     // branch target -> the branches that go there
    std::string end;                                         // why the path begins where it does
    bool end_is_start = false;                               // it begins with the function

    Trail(const Cpu &cpu, std::uint32_t jump) : c(cpu) {
        for (std::uint32_t a = jump > kReach ? jump - kReach : 0u; a < jump + kReach; a += 4u) {
            Insn i;
            if (!code(a, i)) break;
            const Flow f = recomp::flow(i.op);
            if (is_call(i)) continue;
            if (f == Flow::Jump) sources.emplace(i.jump_target(), a);
            else if (recomp::has_direct_target(f)) sources.emplace(i.branch_target(), a);
        }
        Insn i;
        code(jump + 4u, i);
        path.push_back(i);
        i = {};
        code(jump, i);
        path.push_back(i);
        std::uint32_t at = jump;
        bool frame = false;
        const auto start = [&] {   // the function begins behind the empty words that fill up the one before it
            std::uint32_t a = at;
            for (Insn i; a < jump && code(a, i) && i.word == 0u;) a += 4u;
            end_is_start = true;
            end = print("0x%08X, the start of the function", a);
        };
        end = print("more than %u instructions back", kPath);
        while (path.size() < kPath) {
            Insn before, slot;
            if (at < 8u || !code(at - 4u, slot) || !code(at - 8u, before)) {
                end = "the start of the memory";
                break;
            }
            if (leaves(before)) {
                const auto n = sources.count(at);
                if (n != 1u) {
                    if (n) end = print("0x%08X, which %zu branches reach", at, n);
                    else start();
                    break;
                }
                const std::uint32_t source = sources.find(at)->second;
                Insn branch;
                code(source, branch);
                code(source + 4u, slot);
                path.push_back(branch);
                path.push_back(slot);
                at = source;
                continue;
            }
            if (before.op == Op::Invalid && slot.op == Op::Invalid) {
                end = print("0x%08X, no code before it", at);
                break;
            }
            // the function before this one ended without a jump (a call that never comes back)
            if (frame && ((slot.word == 0u && before.word == 0u) || (slot.op == Op::Addiu && slot.rt() == kSp && slot.rs() == kSp))) {
                start();
                break;
            }
            if (recomp::has_delay_slot(before.op)) {
                path.push_back(before);
                path.push_back(slot);
                at -= 8u;
            } else {
                path.push_back(slot);
                at -= 4u;
            }
            frame = frame || (slot.op == Op::Addiu && slot.rt() == kSp && slot.rs() == kSp && slot.simm() < 0);
        }
        std::reverse(path.begin(), path.end());
        // `path` was filled backwards as (jump, its slot): the slot of the last jump was put in first and stands last, as it ran last for us.
        // The slots before run before their jump's effect (a call's changes), which is what (slot, jump) says.
    }

    std::size_t jump_at() const { return path.size() - 2u; }

    // Did path[k] change r? The jump itself called nothing: what it landed on is no function.
    bool changed(std::size_t k, std::uint32_t r) const { return k == jump_at() ? r != 0u && written(path[k]) == r : changes(path[k], r); }

    // The last instruction before path[at] that changes r, or -1.
    int set_by(std::uint32_t r, std::size_t at) const {
        for (std::size_t k = at; k-- > 0;)
            if (changed(k, r)) return static_cast<int>(k);
        return -1;
    }

    // Can another way lead in between path[from] and path[at]?
    bool other_way(std::size_t from, std::size_t at) const {
        for (std::size_t k = from + 1; k <= at; ++k) {
            const auto [lo, hi] = sources.equal_range(path[k].pc);
            for (auto s = lo; s != hi; ++s) {
                bool inside = false;
                for (std::size_t m = from; m <= at; ++m) inside = inside || path[m].pc == s->second;
                if (!inside) return true;
            }
        }
        return false;
    }

    // What r held right before path[at]. `lost`: the instruction that changed it since, when it is not known any more.
    bool value(std::uint32_t r, std::size_t at, std::uint32_t &out, std::uint32_t *lost = nullptr, int depth = 0) const {
        out = 0;
        if (r == 0u) return true;
        std::uint32_t added = 0;
        bool intact = true;
        for (std::size_t k = at; k < path.size(); ++k) {
            const Insn &i = path[k];
            if (changed(k, r)) {
                if (adds_constant(i) && i.rs() == r && i.rt() == r) {
                    added += static_cast<std::uint32_t>(i.simm());
                    continue;
                }
                if (lost) *lost = i.pc;
                intact = false;
                break;
            }
            // a copy made of it in the meantime, in a register that still has it
            if (depth < 6 && copied(i) == r && written(i) != r && written(i) != 0u) {
                bool kept = true;
                for (std::size_t m = k + 1; m < path.size(); ++m) kept = kept && !changed(m, written(i));
                if (kept) {
                    out = c.r[written(i)].w[0] - added;
                    return true;
                }
            }
        }
        if (intact) {
            out = c.r[r].w[0] - added;
            return true;
        }
        const int k = depth < 6 ? set_by(r, at) : -1;
        if (k < 0) return false;
        const Insn &i = path[static_cast<std::size_t>(k)];
        if (written(i) != r) return false;
        const std::size_t here = static_cast<std::size_t>(k);
        std::uint32_t a = 0, b = 0;
        if (i.op == Op::Lui) {
            out = i.uimm() << 16;
            return true;
        }
        if (adds_constant(i) || i.op == Op::Ori || i.op == Op::Andi || i.op == Op::Xori) {
            if (!value(i.rs(), here, a, nullptr, depth + 1)) return false;
            out = i.op == Op::Ori ? a | i.uimm() : i.op == Op::Andi ? a & i.uimm() : i.op == Op::Xori ? a ^ i.uimm() : a + static_cast<std::uint32_t>(i.simm());
            return true;
        }
        if (i.op == Op::Sll || i.op == Op::Dsll) {
            if (!value(i.rt(), here, a, nullptr, depth + 1)) return false;
            out = a << i.sa();
            return true;
        }
        if (loads_word(i) || i.op == Op::Lh || i.op == Op::Lhu || i.op == Op::Lb || i.op == Op::Lbu) {
            if (!value(i.rs(), here, a, nullptr, depth + 1)) return false;
            a += static_cast<std::uint32_t>(i.simm());
            if (!peek(a & ~3u, b)) return false;
            if (loads_word(i)) out = b;
            else {
                b >>= 8u * (a & 3u);
                out = i.op == Op::Lhu ? b & 0xFFFFu : i.op == Op::Lbu ? b & 0xFFu
                    : static_cast<std::uint32_t>(i.op == Op::Lh ? static_cast<std::int32_t>(static_cast<std::int16_t>(b)) : static_cast<std::int32_t>(static_cast<std::int8_t>(b)));
            }
            return !loads_word(i) || (a & 3u) == 0u;
        }
        if (!adds(i) && i.op != Op::Subu && i.op != Op::Or && i.op != Op::Por && i.op != Op::And && i.op != Op::Xor) return false;
        if (!value(i.rs(), here, a, nullptr, depth + 1) || !value(i.rt(), here, b, nullptr, depth + 1)) return false;
        out = adds(i) ? a + b : i.op == Op::Subu ? a - b : i.op == Op::And ? a & b : i.op == Op::Xor ? a ^ b : a | b;
        return true;
    }

    // Is the stack frame of the function still there at the jump? The frames of the path, added up.
    bool frame_open() const {
        std::int32_t net = 0;
        for (const Insn &i : path)
            if (adds_constant(i) && i.rt() == kSp && i.rs() == kSp) net += i.simm();
        return net < 0 || (net == 0 && !end_is_start);
    }
};

// Up to eight words around an address, the one at it in brackets.
std::string around(std::uint32_t a) {
    std::string out;
    for (std::uint32_t k = 0; k < 8u; ++k) {
        const std::uint32_t at = a - 12u + 4u * k;
        std::uint32_t v = 0;
        const std::string word = peek(at, v) ? word_text(v) : "--------";
        out += at == a ? " [" + word + "]" : " " + word;
    }
    return print("memory 0x%08X:", a - 12u) + out;
}

// Where the register's value came from, step by step. The register that came from the caller when it ends there and there is room for one
// more instruction, else 0.
std::uint32_t trace(const Trail &t, std::uint32_t reg, std::uint32_t target, std::vector<std::string> &out) {
    std::size_t at = t.jump_at();
    int dumps = 0;
    for (int step = 0; step < 4; ++step) {
        const std::string r = kNames[reg];
        const int k = t.set_by(reg, at);
        if (k < 0) {
            std::string line = r + " was not set between there and " + t.end;
            if (t.end_is_start && reg >= 4u && reg <= 11u) line += print(": it is argument %u, from the caller", reg - 3u);
            else if (t.end_is_start) line += ": it came from the caller";
            out.push_back(line);
            return t.end_is_start ? reg : 0u;
        }
        const std::size_t here = static_cast<std::size_t>(k);
        const Insn &i = t.path[here];
        const std::string way = t.other_way(here, at) ? "; a branch joins after it, so it may have come another way" : "";
        if (written(i) != reg) {
            if (i.op == Op::Syscall) out.push_back(print("%s is the result of the system call at 0x%08X", r.c_str(), i.pc) + way);
            else if (reg != 2u && reg != 3u) out.push_back(print("%s: the function called at 0x%08X may have changed it, its origin is not known", r.c_str(), i.pc));
            else if (i.op == Op::Jal) out.push_back(print("%s is the result of the function 0x%08X, called at 0x%08X", r.c_str(), i.jump_target(), i.pc) + way);
            else out.push_back(print("%s is the result of the call through %s at 0x%08X", r.c_str(), kNames[i.rs()], i.pc) + way);
            return 0;
        }
        const std::string set = print("%s was set at 0x%08X by ", r.c_str(), i.pc) + instruction(i);
        if (!loads_word(i)) {
            const std::uint32_t source = copied(i);
            if (source == 0u || i.op == Op::Lui) {
                out.push_back(set + ", a constant" + way);
                return 0;
            }
            std::uint32_t v = 0;
            const bool known = t.value(reg, here + 1u, v);
            if (source == 32u && !adds_constant(i)) {
                out.push_back(set + (known ? ", which gives " + word_text(v) : std::string(", the parts are not known any more")) + way);
                return 0;
            }
            out.push_back(set + way);
            reg = i.rs() && (source == 32u || source == i.rs()) ? i.rs() : i.rt();
            at = here;
            continue;
        }
        std::uint32_t base = 0, lost = 0, now = 0;
        if (!t.value(i.rs(), here, base, &lost)) {
            out.push_back(set + print(", from an address that is not known any more: %s was overwritten at 0x%08X", kNames[i.rs()], lost) + way);
        } else {
            const std::uint32_t from = base + static_cast<std::uint32_t>(i.simm());
            if (!peek(from, now)) {
                out.push_back(set + print(", from 0x%08X, which is no word of main memory", from) + way);
            } else {
                std::uint32_t had = target;
                const bool known = step == 0 || t.value(reg, here + 1u, had);
                out.push_back(set + print(", from 0x%08X, where now stands ", from) + word_text(now) +
                              (step == 0 ? now == target ? ", the address of the jump" : ", not the address of the jump: changed since, or it came another way"
                               : known && had != now ? ", not what was loaded: changed since, or it came another way" : "") + way);
                if (dumps++ < 2) out.push_back(around(from));
            }
        }
        reg = i.rs();
        at = here;
        if (reg == kSp || reg == 28u || reg == 0u) return 0;   // a place of the stack or of the program itself: nothing behind it
    }
    return 0;
}

// ---- the callers

struct Frame {
    std::uint32_t start = 0, size = 0, slot = 0;
    const char *problem = nullptr;
};

// The frame of the function that `at` lies in: its `addiu sp, sp, -size` and the place it saves ra to.
Frame frame_of(std::uint32_t at) {
    Frame f;
    std::uint32_t a = at;
    Insn i;
    for (;; a -= 4u) {
        if (a < 4u || at - a > kFunction || !code(a - 4u, i)) {
            f.problem = "no stack frame found before it";
            return f;
        }
        if (adds_constant(i) && i.rt() == kSp && i.rs() == kSp && i.simm() < 0) break;
    }
    f.start = a - 4u;
    f.size = static_cast<std::uint32_t>(-i.simm());
    // a function that returned in between, with nothing that jumps over its end: `at` is in a later one, without a frame
    std::uint32_t reach = 0;
    bool saved = false;
    for (std::uint32_t p = f.start; p < at && code(p, i); p += 4u) {
        const Flow flow = recomp::flow(i.op);
        if (!is_call(i) && recomp::has_direct_target(flow)) {
            const std::uint32_t to = flow == Flow::Jump ? i.jump_target() : i.branch_target();
            if (to > reach && to - f.start < kFunction) reach = to;
        }
        if (is_return(i) && reach < p + 8u && p + 8u <= at) {
            f.problem = "it has no stack frame of its own";
            return f;
        }
        if (!saved && (i.op == Op::Sd || i.op == Op::Sq || i.op == Op::Sw) && i.rt() == kRa && i.rs() == kSp && i.simm() >= 0) {
            f.slot = static_cast<std::uint32_t>(i.simm());
            saved = true;
        }
    }
    if (!saved) f.problem = "it does not save ra";
    return f;
}

// `first`: gets the address the first of them comes back to.
std::string callers(std::uint32_t at, std::uint32_t sp, std::uint32_t *first = nullptr) {
    std::string out;
    for (int n = 0; n < kCallers; ++n) {
        const Frame f = frame_of(at);
        out += print("%s0x%08X", n ? " < " : "", at);
        if (f.problem) return out + " (" + f.problem + ", the chain ends)";
        out += print(" in 0x%08X", f.start);
        std::uint32_t ra = 0;
        if (!peek(sp + f.slot, ra)) return out + print(" (sp 0x%08X is no stack, the chain ends)", sp);
        if (ra == kIdle) return out + " < the start of the thread";
        if (ra == kHandlerReturn) return out + " < the system (an interrupt handler or callback)";
        if (!return_address(ra)) return out + print(" < 0x%08X (no return address, the chain ends)", ra);
        if (first && !n) *first = ra;
        sp += f.size;
        at = ra;
    }
    return out + " < ...";
}

// ---- a jump that left ra alone: the jr in the functions ra can speak of

// The jr (not through ra) of the function at `entry` whose register holds the target now. Follows a tail call when there is none.
void find_jr(const Cpu &c, std::uint32_t entry, std::uint32_t target, std::set<std::uint32_t> &out, int depth = 0) {
    std::uint32_t reach = entry, tail = 0;
    const std::size_t before = out.size();
    for (std::uint32_t p = entry; p - entry < kFunction; p += 4u) {
        Insn i, slot;
        if (!code(p, i) || i.op == Op::Invalid) break;
        const Flow flow = recomp::flow(i.op);
        if (!is_call(i) && recomp::has_direct_target(flow)) {
            const std::uint32_t to = flow == Flow::Jump ? i.jump_target() : i.branch_target();
            if (to >= entry && to - entry < kFunction && flow != Flow::Jump) reach = std::max(reach, to);
            else if (flow == Flow::Jump) tail = to;
        }
        if (i.op == Op::Jr && i.rs() != kRa && c.r[i.rs()].w[0] == target && code(p + 4u, slot) && !changes(slot, i.rs())) out.insert(p);
        if (leaves(i) && reach < p + 8u) break;
    }
    if (out.size() == before && tail && depth < 3) find_jr(c, tail, target, out, depth + 1);
}

// Where the caller (its call comes back to `back`) had the register's value from: the instruction only, its registers are gone.
void from_caller(const Cpu &c, std::uint32_t reg, std::uint32_t back, std::vector<std::string> &out) {
    if (!reg || !back) return;
    const Trail t(c, back - 8u);
    const int k = t.set_by(reg, t.path.size());   // the delay slot of the call often sets an argument
    const char *const r = kNames[reg];
    if (k < 0) {
        out.push_back(print("in the caller %s was not set between 0x%08X and ", r, back - 8u) + t.end);
        return;
    }
    const Insn &i = t.path[static_cast<std::size_t>(k)];
    out.push_back((written(i) == reg ? print("in the caller %s was set at 0x%08X by ", r, i.pc) + instruction(i) : print("in the caller %s is what the call at 0x%08X left in it", r, i.pc)) +
                  (t.other_way(static_cast<std::size_t>(k), t.path.size() - 1u) ? "; a branch joins after it, so it may have come another way" : ""));
}

// The words that end with the jump's delay slot.
void listing(std::uint32_t jump, std::vector<std::string> &out) {
    for (int row = 0; row < 2; ++row) {
        const std::uint32_t at = jump - 40u + 24u * static_cast<std::uint32_t>(row);
        std::string line = print("code 0x%08X:", at);
        for (std::uint32_t k = 0; k < 6u; ++k) {
            std::uint32_t v = 0;
            const std::uint32_t a = at + 4u * k;
            const std::string word = a < kRamSize && peek(a, v) ? print("%08X", v) : std::string("--------");
            line += a == jump ? " [" + word + "]" : " " + word;
        }
        out.push_back(line);
    }
}

// ---- the memory of recent calls

struct Syscall {
    std::uint64_t ticket = 0, frame = 0, times = 0;
    std::uint32_t number = 0, pc = 0, a0 = 0, a1 = 0, result = 0;
    int thread = 0;
    bool done = false;
};
struct Answer {
    std::uint64_t frame = 0, times = 0;
    std::uint32_t server = 0, function = 0, word = 0;
    bool has_word = false;
};
struct Failure {
    std::uint64_t frame = 0, times = 0;
    const char *what = nullptr;
    std::string name;
    std::int32_t result = 0;
};
constexpr std::size_t kCalls = 8;
Syscall g_calls[kCalls];
std::uint64_t g_call_count = 0;
Answer g_answers[kCalls];
std::uint64_t g_answer_count = 0;
Failure g_failures[kCalls];
std::uint64_t g_failure_count = 0;

std::string ago(std::uint64_t frame) {
    const std::uint64_t now = frame_count(), n = now >= frame ? now - frame : 0;
    return n ? print("%llu ago", static_cast<unsigned long long>(n)) : "now";
}
std::string times(std::uint64_t n) { return n > 1 ? print(" x%llu", static_cast<unsigned long long>(n)) : std::string(); }

// Items on lines of at most about 300 characters, in the order they happened.
void list(const char *title, const std::vector<std::string> &items, std::vector<std::string> &out) {
    std::string line;
    for (const std::string &item : items) {
        if (!line.empty() && line.size() + item.size() > 280u) {
            out.push_back(line);
            line.clear();
        }
        line += line.empty() ? std::string(title) + ": " + item : "; " + item;
    }
    if (!line.empty()) out.push_back(line);
}

template <typename T, typename F>
std::vector<std::string> in_order(const T (&ring)[kCalls], std::uint64_t count, F &&item) {
    std::vector<std::string> out;
    for (std::uint64_t n = count > kCalls ? count - kCalls : 0; n < count; ++n) out.push_back(item(ring[n % kCalls]));
    return out;
}

void shortly_before(std::vector<std::string> &out) {
    const auto failures = in_order(g_failures, g_failure_count, [](const Failure &f) {
        return std::string(f.what) + (f.name.empty() ? "" : " " + f.name) + print(" -> %d", f.result) + times(f.times) + " (" + ago(f.frame) + ")";
    });
    if (failures.empty()) out.push_back("failed before (refreshes ago): no file, module or memory request");
    else list("failed before (refreshes ago)", failures, out);
    list("answers of IOP modules (refreshes ago)", in_order(g_answers, g_answer_count, [](const Answer &a) {
        return print("0x%08X fn %u", a.server, a.function) + (a.has_word ? " -> " + word_text(a.word) : std::string()) + times(a.times) + " (" + ago(a.frame) + ")";
    }), out);
    std::string open = sif::open_calls_text();
    for (int n = 0; n < 2 && !open.empty(); ++n) {
        const std::size_t end = open.find('\n');
        const std::size_t first = open.find_first_not_of(' ');
        if (first != std::string::npos && first < end) out.push_back(open.substr(first, end - first));
        open.erase(0, end == std::string::npos ? end : end + 1);
    }
    list("last system calls (refreshes ago)", in_order(g_calls, g_call_count, [](const Syscall &s) {
        return std::string(kernel::syscall_text(s.number)) + print("(%02X) ", s.number) + word_text(s.a0) + " " + word_text(s.a1) +
               (s.done ? " -> " + word_text(s.result) : std::string()) + print(" from 0x%08X thread %d", s.pc, s.thread) + times(s.times) + " (" + ago(s.frame) + ")";
    }), out);
}

}  // namespace

bool return_address(std::uint32_t v) {
    Insn i, here;
    return v >= 0x1008u && v < kRamSize && (v & 3u) == 0u && code(v - 8u, i) && code(v, here) && here.op != Op::Invalid && is_call(i) &&
           (i.op != Op::Jalr || (i.word & 0x001F07C0u) == 0u);
}

std::uint64_t syscall_begins(std::uint32_t number, std::uint32_t pc, std::uint32_t a0, std::uint32_t a1, int thread) {
    if (snapshot::speculating()) return 0;
    if (g_call_count) {
        Syscall &last = g_calls[(g_call_count - 1) % kCalls];
        if (last.number == number && last.pc == pc && last.thread == thread) {
            ++last.times;
            last.frame = frame_count();
            last.a0 = a0;
            last.a1 = a1;
            last.done = false;
            return last.ticket;
        }
    }
    Syscall &s = g_calls[g_call_count % kCalls];
    s = {++g_call_count, frame_count(), 1, number, pc, a0, a1, 0, thread, false};
    return s.ticket;
}

void syscall_done(std::uint64_t ticket, std::uint32_t result) {
    if (!ticket) return;
    Syscall &s = g_calls[(ticket - 1) % kCalls];
    if (s.ticket != ticket) return;
    s.result = result;
    s.done = true;
}

void answered(std::uint32_t server, std::uint32_t function, bool has_word, std::uint32_t word) {
    if (snapshot::speculating()) return;
    if (g_answer_count) {
        Answer &last = g_answers[(g_answer_count - 1) % kCalls];
        if (last.server == server && last.function == function && last.has_word == has_word && last.word == word) {
            ++last.times;
            last.frame = frame_count();
            return;
        }
    }
    g_answers[g_answer_count++ % kCalls] = {frame_count(), 1, server, function, word, has_word};
}

void failed(const char *what, const std::string &name, std::int32_t result) {
    if (snapshot::speculating()) return;
    std::string clean = name.substr(0, 80);
    for (char &ch : clean)
        if (ch < 0x20 || ch == 0x7F) ch = '?';
    if (g_failure_count) {
        Failure &last = g_failures[(g_failure_count - 1) % kCalls];
        if (last.what == what && last.name == clean && last.result == result) {
            ++last.times;
            last.frame = frame_count();
            return;
        }
    }
    g_failures[g_failure_count++ % kCalls] = {frame_count(), 1, what, clean, result};
}

std::string text(const Cpu &c, std::uint32_t target, std::uint32_t from) {
    std::vector<std::string> out;
    const std::uint32_t ra = c.r[kRa].w[0], sp = c.r[kSp].w[0];
    const bool ra_good = return_address(ra);
    Insn call;
    if (ra_good) code(ra - 8u, call);

    std::uint32_t jump = 0;
    bool through_ra = false;   // ra is from this jump
    if (from) {
        Insn i;
        code(from, i);
        jump = from;
        out.push_back(print("the jump: 0x%08X ", from) + instruction(i) + print("; it does not set ra, which is older (0x%08X)", ra));
    } else if (ra_good && call.op == Op::Jalr) {
        Insn slot;
        code(ra - 4u, slot);
        if (changes(slot, call.rs()) || c.r[call.rs()].w[0] == target) {
            jump = call.pc;
            through_ra = true;
            out.push_back(print("the jump: 0x%08X ", jump) + instruction(call) + "; ra is from this jump" +
                          (changes(slot, call.rs()) ? std::string(" as far as can be told (") + kNames[call.rs()] + " was overwritten in the delay slot)" : ""));
        }
    } else if (ra_good && call.op == Op::Jal && call.jump_target() == target) {
        jump = call.pc;
        through_ra = true;
        out.push_back(print("the jump: 0x%08X, a direct call (jal); ra is from this jump", jump));
    }
    if (!jump) {
        std::set<std::uint32_t> found;
        if (ra_good) {
            if (call.op == Op::Jal) find_jr(c, call.jump_target(), target, found);
            else if (call.op == Op::Jalr && return_address(ra)) find_jr(c, c.r[call.rs()].w[0], target, found);
            if (found.empty()) {
                const Frame f = frame_of(ra);
                find_jr(c, f.problem ? ra : f.start, target, found);
            }
        }
        if (!found.empty()) {
            Insn i;
            jump = *found.begin();
            code(jump, i);
            out.push_back(print("the jump: most likely 0x%08X ", jump) + instruction(i) +
                          (found.size() > 1 ? print(" (the first of %zu that fit)", found.size()) : std::string()) + "; it does not set ra, which is older: " +
                          print("the call at 0x%08X", ra - 8u));
        } else if (ra == target) {
            out.push_back("the jump: ra holds the same address, so most likely a return (jr ra) whose saved ra was overwritten on the stack");
        } else if (ra == kIdle || ra == kHandlerReturn) {
            out.push_back(ra == kIdle ? "the jump: ra is the system's, so a thread was started at this address, or its first function jumped there"
                                      : "the jump: ra is the system's, so an interrupt handler or callback has this address, or it jumped there");
        } else if (ra_good) {
            out.push_back(print("the jump: not found. ra is older: it is from the call at 0x%08X, and that did not go to this address", ra - 8u));
        } else {
            out.push_back("the jump: not found, and ra is no return address (no call stands before it)");
        }
    }
    std::uint32_t argument = 0;   // the register whose value came from the caller
    bool open = through_ra;   // the frame at sp is that of the function with the jump
    if (jump) {
        listing(jump, out);
        const Trail t(c, jump);
        Insn i;
        code(jump, i);
        if (i.op == Op::Jr || i.op == Op::Jalr) argument = trace(t, i.rs(), target, out);
        open = open || t.frame_open();
    } else if (ra_good) {
        listing(ra - 8u, out);
    }
    if (target >= 0x1000u) {
        std::uint32_t any = 0, v = 0;
        for (std::uint32_t k = 0; k < 16u; ++k)
            if (peek((target & ~3u) + 4u * k, v)) any |= v;
        out.push_back(target & 3u ? "the address of the jump is not a multiple of 4" : !peek(target, v) ? "the address of the jump is not main memory"
                      : any ? "the address of the jump: something stands there (not zero)" : "the address of the jump: 16 words of zero stand there");
    }
    if (jump && open) {
        std::uint32_t back = 0;
        std::string line = callers(jump, sp, &back);
        // whether the frame was still there is not certain for a jr: the chain that gets further is the right one
        if (!through_ra && ra_good)
            if (const std::string other = callers(ra, sp); other.size() > line.size()) line = other, back = ra;
        from_caller(c, argument, back, out);
        out.push_back("callers: " + line);
    } else if (ra_good) {
        from_caller(c, argument, ra, out);
        out.push_back("callers: " + callers(ra, sp));
    } else {
        std::string line;
        int n = 0;
        for (std::uint32_t k = 0; k < 256u && n < 6; ++k) {
            std::uint32_t v = 0;
            if ((sp & 3u) || !peek(sp + 4u * k, v)) break;
            if (return_address(v)) line += print(" 0x%08X", v), ++n;
        }
        out.push_back(line.empty() ? print("callers: not known, the stack at 0x%08X has no return address", sp)
                                   : "callers: not known; return addresses on the stack (some may be old):" + line);
    }
    shortly_before(out);
    std::string all;
    for (const std::string &line : out) all += "[ee] " + line.substr(0, 390) + "\n";
    return all;
}

}  // namespace ps2::stop_report

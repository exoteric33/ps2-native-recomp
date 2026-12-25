#include "analysis.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <map>

namespace recomp {

namespace {

constexpr std::size_t kTentativeLimit = 16384;

class Explorer {
public:
    Explorer(const Image &image, Program &program, const std::set<std::uint32_t> &served,
             const std::vector<std::pair<std::uint32_t, std::uint32_t>> &extra_exec, bool weak_speculative)
        : image_(image), p_(program), served_(served), extra_exec_(extra_exec), weak_speculative_(weak_speculative) {}

    bool is_executable(std::uint32_t address) const {
        if (image_.executable(address)) return true;
        for (const auto &[lo, hi] : extra_exec_)
            if (address >= lo && address < hi) return true;
        return false;
    }

    bool valid_target(std::uint32_t address) const {
        return (address & 3u) == 0 && address >= p_.base && address < p_.end && is_executable(address);
    }

    void strong(std::uint32_t address, bool function) {
        if (!valid_target(address)) return;
        if (function) p_.functions.insert(address);
        p_.entries.insert(address);
        queue_.push_back(address);
    }

    // Code entered at the delay slot of a `j` goes on with the word after the slot, which the walk of the jump never reaches: the jump
    // leaves before it. A widescreen patch does this: it puts a `j` to its added code into the game's code, and the added code jumps back
    // to that jump's own delay slot (a Mercenaries widescreen patch). Walk the word after the slot too. Only after `j`: the slot of a `jr ra` that an
    // entry names (a symbol) is followed by padding and the next function, and taking it would change the code of unpatched games for
    // nothing. After a branch, a call or a `jalr` the word after the slot is walked anyway. A slot that is itself a branch is left to the
    // code generator (complex_slot), as before.
    void after_slot(std::uint32_t slot) {
        if (!p_.is_code(slot) || slot < p_.base + 4 || !p_.is_code(slot - 4)) return;
        if (flow(decode(*image_.word(slot - 4), slot - 4).op) != Flow::Jump) return;
        if (flow(decode(*image_.word(slot), slot).op) != Flow::None) return;
        if (valid_target(slot + 4) && !p_.is_code(slot + 4)) queue_.push_back(slot + 4);
    }

    void drain() {
        while (!queue_.empty()) {
            const std::uint32_t start = queue_.front();
            queue_.pop_front();
            walk(start);
        }
    }

    // Does everything the code at `start` reaches decode as code? A loaded program of megabytes brings thousands of pointers into its data
    // here, and each walk can run through 16384 words that happen to decode (Ratchet & Clank 3: 9 s of waiting for a
    // miss of 368 instructions). So the words seen are kept in a flat array, not a tree, and the stretch that led straight to something that
    // is no code is remembered until code is added (new_round): whatever reaches it later cannot be code either, the answer is the same.
    bool tentative(std::uint32_t start) {
        if (seen_.empty()) seen_.assign(p_.code.size(), 0);
        if (dead_.empty()) dead_.assign(p_.code.size(), 0);
        if (weak_speculative_ && walked_.empty()) walked_.assign(p_.code.size(), 0);
        ++walk_;
        std::size_t seen = 0;
        const auto see = [&](std::uint32_t pc) {
            std::uint32_t &s = seen_[(pc - p_.base) >> 2];
            if (s != walk_) s = walk_, ++seen;
        };
        pending_.assign(1, start);
        for (std::size_t next = 0; next < pending_.size(); ++next) {
            std::uint32_t pc = pending_[next];
            straight_.clear();   // without the delay slots: entered by itself, a slot may end there
            const auto dead_end = [&] {
                for (const std::uint32_t at : straight_) dead_[(at - p_.base) >> 2] = 1;
                return false;
            };
            while (true) {
                if (!valid_target(pc)) return dead_end();
                const std::uint32_t idx = (pc - p_.base) >> 2;
                if ((weak_speculative_ ? walked_[idx] != 0 : p_.is_code(pc)) || seen_[idx] == walk_) break;
                if (dead_[idx]) return dead_end();
                if (seen > kTentativeLimit) return false;
                see(pc);
                straight_.push_back(pc);
                const Insn insn = decode(*image_.word(pc), pc);
                if (insn.op == Op::Invalid) return dead_end();
                const Flow f = flow(insn.op);
                if (f == Flow::Stop) break;
                if (f == Flow::None) { pc += 4; continue; }
                if (!valid_target(pc + 4) || decode(*image_.word(pc + 4), pc + 4).op == Op::Invalid) return dead_end();
                if (has_delay_slot(decode(*image_.word(pc + 4), pc + 4).op)) return dead_end();
                see(pc + 4);
                if (f == Flow::Branch || f == Flow::BranchLikely || (f == Flow::Jump && !p_.dynamic.count(pc))) {
                    // Fixed-address modules can tail-call a routine in the main
                    // executable. Like an external jal, that does not make the
                    // caller invalid; dispatch resolves the target at run time.
                    if (!valid_target(insn.branch_target_of())) {
                        if (f == Flow::Jump) break;
                        return dead_end();
                    }
                    pending_.push_back(insn.branch_target_of());
                }
                if (f == Flow::Jump || f == Flow::JumpRegister ||
                    (weak_speculative_ && (f == Flow::Branch || f == Flow::BranchLikely) && always_branch(insn)))
                    break;
                pc += 8;
            }
        }
        return true;
    }

    // Code was added: a stretch that led nowhere may now end in it.
    void new_round() { dead_.clear(); }

    // Under weak_speculative_, an instruction first seen only as the delay slot of an unconditional
    // branch/jump (or any delay slot that itself has a delay slot) still needs an independent walk
    // when targeted directly as an entry point.
    bool needs_walk(std::uint32_t pc) const {
        if (!weak_speculative_) return !p_.is_code(pc);
        if (!p_.is_code(pc)) return true;
        if (!walked_.empty() && walked_[(pc - p_.base) >> 2]) return false;
        const Insn cur = decode(*image_.word(pc), pc);
        if (cur.op == Op::Invalid) return false;
        if (flow(cur.op) != Flow::None) return true;
        if (pc < p_.base + 4 || !p_.is_code(pc - 4)) return false;
        const Insn prev = decode(*image_.word(pc - 4), pc - 4);
        const Flow pf = flow(prev.op);
        return pf == Flow::Jump || ((pf == Flow::Branch || pf == Flow::BranchLikely) && always_branch(prev));
    }

private:
    void walk(std::uint32_t pc) {
        if (weak_speculative_ && walked_.empty()) walked_.assign(p_.code.size(), 0);
        if (p_.is_code(pc)) {
            if (!weak_speculative_) {
                after_slot(pc);
                return;
            }
            if (!needs_walk(pc)) return;
        }
        while (valid_target(pc) && (weak_speculative_ ? !walked_[(pc - p_.base) >> 2] : !p_.is_code(pc))) {
            const Insn insn = decode(*image_.word(pc), pc);
            if (insn.op == Op::Invalid) return;
            mark(pc);
            if (weak_speculative_) walked_[(pc - p_.base) >> 2] = 1;
            const Flow f = flow(insn.op);
            if (f == Flow::Stop) return;
            if (insn.op == Op::Syscall) p_.entries.insert(pc + 4);
            if (f == Flow::None) { pc += 4; continue; }
            if (valid_target(pc + 4)) {
                const Insn slot = decode(*image_.word(pc + 4), pc + 4);
                if (slot.op != Op::Invalid) mark(pc + 4);
                // A branch in the slot can target itself. On the second visit it runs as a branch
                // in its own right, with the following word as its slot, even after an unconditional jump.
                if (weak_speculative_ && has_direct_target(flow(slot.op)) && slot.branch_target_of() == slot.pc)
                    local(slot.pc, slot.pc);
            }
            switch (f) {
            case Flow::Branch:
            case Flow::BranchLikely:
                local(insn.branch_target_of(), pc);
                if (weak_speculative_ && always_branch(insn)) return;
                break;
            case Flow::Jump:
                if (!p_.dynamic.count(pc)) {
                    if (served(insn.branch_target_of())) leave(insn.branch_target_of());
                    else local(insn.branch_target_of(), pc);
                }
                return;
            case Flow::Call:
                if (!p_.dynamic.count(pc)) {
                    if (served(insn.branch_target_of())) leave(insn.branch_target_of());
                    else strong(insn.branch_target_of(), true);
                }
                p_.entries.insert(pc + 8);
                break;
            case Flow::CallRegister:
                p_.entries.insert(pc + 8);
                break;
            case Flow::JumpRegister:
                return;
            default:
                break;
            }
            pc += 8;
        }
    }

    bool served(std::uint32_t target) const { return served_.count(target) != 0; }

    // A call or jump to code that something else serves: not walked from here. It is still an entry, in case another path of this image
    // walks that code anyway (a fall-through, a branch): the generated code calls an address of its own code through its entry.
    void leave(std::uint32_t target) {
        if (valid_target(target)) p_.entries.insert(target);
    }

    void local(std::uint32_t target, std::uint32_t from) {
        if (!valid_target(target)) return;
        if (target <= from) p_.entries.insert(target);
        queue_.push_back(target);
    }

    void mark(std::uint32_t pc) { p_.code[(pc - p_.base) >> 2] = 1; }

    const Image &image_;
    Program &p_;
    const std::set<std::uint32_t> &served_;
    const std::vector<std::pair<std::uint32_t, std::uint32_t>> &extra_exec_;
    bool weak_speculative_;
    std::deque<std::uint32_t> queue_;
    std::vector<std::uint32_t> seen_;      // per word: the last walk of tentative() that came through it
    std::vector<std::uint8_t> dead_;       // per word: goes straight on into something that is no code
    std::vector<std::uint8_t> walked_;     // per word (weak_speculative_): walked as a standalone instruction, not only a delay slot
    std::vector<std::uint32_t> pending_, straight_;
    std::uint32_t walk_ = 0;
};

std::vector<std::uint32_t> address_constants(const Image &image, const Program &p) {
    std::vector<std::uint32_t> found;
    for (std::uint32_t pc = p.base; pc < p.end; pc += 4) {
        if (!p.is_code(pc)) continue;
        const Insn lui = decode(*image.word(pc), pc);
        if (lui.op != Op::Lui) continue;
        const bool saved = (lui.rt() >= 16 && lui.rt() <= 23) || lui.rt() == 30;
        std::uint32_t stop = pc + (saved ? 1024 : 160);
        for (std::uint32_t next = pc + 4; next < stop && p.is_code(next); next += 4) {
            const Insn insn = decode(*image.word(next), next);
            if ((insn.op == Op::Addiu || insn.op == Op::Ori) && insn.rs() == lui.rt()) {
                const std::uint32_t high = lui.uimm() << 16;
                found.push_back(insn.op == Op::Addiu ? high + static_cast<std::uint32_t>(insn.simm()) : high | insn.uimm());
            }
            if (insn.rt() == lui.rt() && insn.op == Op::Lui) break;
            const Flow f = flow(insn.op);
            if (f == Flow::Jump || f == Flow::JumpRegister || f == Flow::Stop) stop = std::min(stop, std::max(pc + 40, next + 8));
        }
    }
    return found;
}

std::uint32_t constant_in(const Image &image, const Program &p, std::uint32_t from, std::uint32_t reg) {
    for (std::uint32_t pc = from - 4; from - pc <= 64 && p.is_code(pc); pc -= 4) {
        const Insn low = decode(*image.word(pc), pc);
        if ((low.op != Op::Addiu && low.op != Op::Ori) || low.rt() != reg || low.rs() != reg) continue;
        for (std::uint32_t at = pc - 4; pc - at <= 64 && p.is_code(at); at -= 4) {
            const Insn lui = decode(*image.word(at), at);
            if (lui.op != Op::Lui || lui.rt() != reg) continue;
            const std::uint32_t high = lui.uimm() << 16;
            return low.op == Op::Addiu ? high + static_cast<std::uint32_t>(low.simm()) : high | low.uimm();
        }
        return 0;
    }
    return 0;
}

std::uint32_t scale_of(const Image &image, const Program &p, std::uint32_t from, std::uint32_t reg) {
    for (std::uint32_t pc = from - 4; from - pc <= 64 && p.is_code(pc); pc -= 4) {
        const Insn insn = decode(*image.word(pc), pc);
        if (insn.op == Op::Sll && insn.rd() == reg) return std::clamp<std::uint32_t>(insn.sa(), 2, 6);
    }
    return 2;
}

std::vector<std::uint32_t> computed_branches(const Image &image, const Program &p) {
    std::vector<std::uint32_t> found;
    for (std::uint32_t pc = p.base; pc < p.end; pc += 4) {
        if (!p.is_code(pc)) continue;
        const Insn jr = decode(*image.word(pc), pc);
        if (jr.op != Op::Jr || jr.rs() == 31) continue;
        for (std::uint32_t at = pc - 4; pc - at <= 64 && p.is_code(at); at -= 4) {
            const Insn add = decode(*image.word(at), at);
            if ((add.op != Op::Addu && add.op != Op::Daddu) || add.rd() != jr.rs()) continue;
            const std::uint32_t regs[2] = {add.rs(), add.rt()};
            for (int i = 0; i < 2; ++i) {
                const std::uint32_t table = constant_in(image, p, at, regs[i]);
                if (!table || (table & 3u) || !image.word(table)) continue;
                const std::uint32_t stride = 1u << scale_of(image, p, at, regs[i ^ 1]);
                std::uint32_t last = table;
                while (last < table + 64 * stride && image.word(last)) {
                    const Flow f = flow(decode(*image.word(last), last).op);
                    if (f == Flow::JumpRegister || f == Flow::Stop) break;
                    last += 4;
                }
                for (std::uint32_t slot = table; slot <= last; slot += stride) found.push_back(slot);
            }
            break;
        }
    }
    return found;
}

std::vector<std::uint32_t> frame_starts(const Image &image, std::uint32_t begin, std::uint32_t end) {
    std::vector<std::uint32_t> found;
    for (std::uint32_t pc = begin + 8; pc < end; pc += 4) {
        const std::uint32_t w = image.word(pc).value_or(0);
        if ((w & 0xFFFF8000u) != 0x27BD8000u && (w & 0xFFFF8000u) != 0x67BD8000u) continue;
        std::uint32_t at = pc - 4;
        while (at > begin + 4 && pc - at < 20 && image.word(at).value_or(1) == 0) at -= 4;
        if (image.word(at).value_or(0) == 0x03E00008u || image.word(at - 4).value_or(0) == 0x03E00008u) found.push_back(pc);
    }
    return found;
}

// The word after `jr ra` and its delay slot (padding zeros skipped) starts the next function, also when that function is a short one
// without a stack frame that only a table of pointers names.
std::vector<std::uint32_t> return_starts(const Image &image, std::uint32_t begin, std::uint32_t end) {
    std::vector<std::uint32_t> found;
    for (std::uint32_t pc = begin; pc + 8 < end; pc += 4) {
        if (image.word(pc).value_or(0) != 0x03E00008u) continue;
        std::uint32_t at = pc + 8;
        while (at < end && at - pc < 40 && image.word(at).value_or(1) == 0) at += 4;
        if (at < end && image.word(at).value_or(0) != 0) found.push_back(at);
    }
    return found;
}

// The function pointers of the constructor and destructor tables, `.ctors` and the like. A table is a list of words (ee-gcc:
// {-1 or a count, f1 ... fn, 0}, run backwards); a pointer is a word that is no sentinel, 4-aligned, points into the file's own data and
// starts with an instruction that decodes. These are taken as entries without further proof: the section or the markers say what they are.
std::set<std::uint32_t> table_pointers(const Image &image) {
    std::set<std::uint32_t> found;
    for (const InitTable &table : image.init_tables()) {
        for (std::uint32_t offset = 0; offset + 4 <= table.size; offset += 4) {
            const auto word = image.word(table.address + offset);
            if (!word) break;
            const std::uint32_t target = *word;
            if (!target || target == 0xFFFFFFFFu || (target & 3u)) continue;
            bool in_file = false;
            for (const Segment &segment : image.segments())
                if (target >= segment.address && target - segment.address < segment.initialized_size) in_file = true;
            if (in_file && decode(*image.word(target), target).op != Op::Invalid) found.insert(target);
        }
    }
    return found;
}

// Is the word a function pointer of the table: 4-aligned, inside the executable code, and starts with an instruction that decodes?
bool code_pointer(const Image &image, const Explorer &explorer, std::uint32_t target, std::uint32_t range_begin = 0, std::uint32_t range_end = UINT32_MAX) {
    return target >= range_begin && target < range_end && explorer.valid_target(target) && decode(*image.word(target), target).op != Op::Invalid;
}

// The table that the word at `constant` belongs to, or nothing. Three ways the loop can name it, all with the same table shape: at the first
// word ({count, f1 ... fn} or {-1, f1 ... fn, 0}, the loop counts up or down from there), or at the last pointer or the end marker
// (ee-gcc's __do_global_ctors_aux starts at __CTOR_END__ - 1 and runs back to the -1).
std::vector<std::uint32_t> table_at(const Image &image, const Explorer &explorer, std::uint32_t constant, std::uint32_t range_begin, std::uint32_t range_end) {
    constexpr std::uint32_t kMaxEntries = 8192;
    if (constant & 3u) return {};
    std::vector<std::uint32_t> pointers;
    const auto word_at = [&](std::uint32_t address) { return image.word(address); };
    const std::uint32_t first = word_at(constant).value_or(0);
    if (first && first <= kMaxEntries) {                               // {count, f1 ... fn}
        for (std::uint32_t i = 1; i <= first; ++i) {
            const auto word = word_at(constant + 4 * i);
            if (!word || !code_pointer(image, explorer, *word, range_begin, range_end)) { pointers.clear(); break; }
            pointers.push_back(*word);
        }
        if (!pointers.empty()) return pointers;
    }
    if (first == 0xFFFFFFFFu) {                                        // {-1, f1 ... fn, 0}
        for (std::uint32_t i = 1; i <= kMaxEntries; ++i) {
            const auto word = word_at(constant + 4 * i);
            if (!word) return {};
            if (!*word) return pointers;
            if (!code_pointer(image, explorer, *word, range_begin, range_end)) return {};
            pointers.push_back(*word);
        }
        return {};
    }
    // Inside the table: from the end marker (a 0 word) or from a pointer, go back to the head.
    std::uint32_t at = constant;
    if (!first) at -= 4;
    std::uint32_t last = at;
    while (word_at(last + 4) && code_pointer(image, explorer, *word_at(last + 4), range_begin, range_end)) last += 4;   // pointers after it, when it is not the last
    std::uint32_t head = at;
    for (std::uint32_t n = 0; n <= kMaxEntries; ++n, head -= 4) {
        const auto word = word_at(head);
        if (!word) return {};
        if (!code_pointer(image, explorer, *word, range_begin, range_end)) break;
    }
    const std::uint32_t count = (last - head) / 4;                    // pointers between head (exclusive) and last (inclusive)
    const std::uint32_t header = word_at(head).value_or(0);
    if (count == 0 || count > kMaxEntries) return {};
    if (header != 0xFFFFFFFFu && header != count) return {};
    if (header == 0xFFFFFFFFu && word_at(last + 4).value_or(1) != 0) return {};   // the -1 form ends in the 0 of __CTOR_END__
    for (std::uint32_t i = 1; i <= count; ++i) pointers.push_back(*word_at(head + 4 * i));
    return pointers;
}

// The table that a loop of the start-up code runs (what the compiler's `__do_global_ctors` and `__do_global_dtors` do). Retail games are
// linked with the tables inside `.data` and without symbols, so neither the section headers nor the markers name them.
// The code is the proof: an address constant, then within a few instructions `lw rX,0(rY)` and `jalr rX`. The data must have the shape of a
// table: either {count, f1 ... fn} (RE4, Zone of the Enders 2, Crash Tag Team Racing) or {-1, f1 ... fn, 0} (ee-gcc's own crtstuff), and
// every word of it a code pointer. Anything else is left alone: a data table that does not fit is not a constructor list.
std::vector<std::pair<std::uint32_t, std::vector<std::uint32_t>>> loop_tables(const Image &image, const Program &p, const Explorer &explorer,
                                                                                         std::uint32_t range_begin, std::uint32_t range_end) {
    std::vector<std::pair<std::uint32_t, std::vector<std::uint32_t>>> found;
    std::set<std::uint32_t> done;
    for (std::uint32_t pc = p.base; pc < p.end; pc += 4) {
        if (!p.is_code(pc)) continue;
        const Insn lui = decode(*image.word(pc), pc);
        if (lui.op != Op::Lui) continue;
        std::uint32_t constant = 0;
        bool have = false, loaded = false;
        std::uint32_t loaded_reg = 0;
        std::int32_t offset = 0;
        for (std::uint32_t next = pc + 4; next < pc + 4 + 4 * 20 && p.is_code(next); next += 4) {
            const Insn insn = decode(*image.word(next), next);
            if (!have && (insn.op == Op::Addiu || insn.op == Op::Ori) && insn.rs() == lui.rt()) {
                const std::uint32_t high = lui.uimm() << 16;
                constant = insn.op == Op::Addiu ? high + static_cast<std::uint32_t>(insn.simm()) : high | insn.uimm();
                have = true;
            } else if (have && insn.op == Op::Lw && (insn.simm() & 3) == 0 && std::abs(insn.simm()) <= 8) {
                loaded = true, loaded_reg = insn.rt(), offset = insn.simm();
            } else if (have && loaded && insn.op == Op::Jalr && insn.rs() == loaded_reg) {
                if (!done.insert(constant).second) break;
                // The constant, or what the load reads (a loop that starts at __CTOR_END__ and loads at -4).
                std::vector<std::uint32_t> pointers = table_at(image, explorer, constant, range_begin, range_end);
                if (pointers.empty() && offset) pointers = table_at(image, explorer, constant + offset, range_begin, range_end);
                if (!pointers.empty()) found.emplace_back(constant, std::move(pointers));
                break;
            }
            const Flow f = flow(insn.op);
            if (f == Flow::Jump || f == Flow::JumpRegister || f == Flow::Stop) break;
            if (insn.op == Op::Lui && insn.rt() == lui.rt() && !have) break;
        }
    }
    return found;
}

// The register of the main processor that an instruction may write. A store or a move to a coprocessor counts its source as written: the two
// readers below only lose a value by that, they never keep a wrong one. A branch writes none of the registers they follow.
std::uint32_t written_register(const Insn &insn) {
    const std::uint32_t major = insn.word >> 26;
    if (has_direct_target(flow(insn.op))) return 0;
    return major == 0u || major == 0x1Cu ? insn.rd() : insn.rt();
}

// `move rd,rs`, in the forms compilers write it: the source register, or 32 when the instruction is something else.
std::uint32_t move_source(const Insn &insn) {
    if (insn.op != Op::Daddu && insn.op != Op::Addu && insn.op != Op::Or) return 32;
    if (insn.rt() == 0) return insn.rs();
    return insn.rs() == 0 ? insn.rt() : 32;
}

bool saved_register(std::uint32_t reg) { return (reg >= 16 && reg <= 23) || reg == 30; }

// Is the function at `entry` the loop `for (p = first; p < last; ++p) (*p)();`, with first and last its two arguments? CodeWarrior's start-up
// code runs the constructors with it. Read in a straight line from the first instruction: the two arguments are moved to saved registers P
// and E, then `lw X,0(P)`, `jalr X`, `addiu P,P,4`, `sltu C,P,E` (or none), and `bne C,zero` (or `bne P,E`) back to the load. Every part has to
// be there, and nothing else may jump, call or write P, E or X in between.
bool runs_argument_range(const Program &p, const Image &image, std::uint32_t entry) {
    std::uint32_t origin[32] = {}, set_at[32] = {};   // which argument (4 or 5) a register holds, and since where
    origin[4] = 4, origin[5] = 5;
    std::uint32_t load = 0, pointer = 0, target = 0, compare = 0, compared = 0, call = 0;   // compared: E of the comparison in C
    bool stepped = false;
    const auto after_call = [&] {   // a called function keeps the saved registers only
        for (std::uint32_t r = 0; r < 32; ++r)
            if (!saved_register(r)) origin[r] = 0;
        if (!saved_register(compare)) compare = 0;
    };
    std::uint32_t slot_of_call = 0;
    for (std::uint32_t pc = entry; pc < entry + 4 * 48 && p.is_code(pc); pc += 4) {
        const Insn insn = decode(*image.word(pc), pc);
        const Flow f = flow(insn.op);
        if (f != Flow::None) {
            if (slot_of_call == pc) return false;
            if (f == Flow::CallRegister) {
                if (!load || call || !target || insn.rs() != target || insn.rd() != 31) return false;
                call = pc, slot_of_call = pc + 4;
            } else if (f == Flow::Call) {
                if (load) return false;
                slot_of_call = pc + 4;
            } else if (f == Flow::Branch) {
                const std::uint32_t to = insn.branch_target_of();
                if (!load) {
                    if (to <= pc) return false;   // some other loop comes first
                    continue;
                }
                if (insn.op != Op::Bne || !call || !stepped || to > load || to < entry) return false;
                const std::uint32_t a = insn.rs(), b = insn.rt();
                std::uint32_t end = 0;
                if (compare && ((a == compare && b == 0) || (b == compare && a == 0))) end = compared;
                else if (a == pointer && origin[b] == 5 && saved_register(b)) end = b;
                else if (b == pointer && origin[a] == 5 && saved_register(a)) end = a;
                // Back to the load, not to the moves in front of it, and the delay slot leaves both registers alone.
                if (!end || set_at[pointer] >= to || set_at[end] >= to || !p.is_code(pc + 4)) return false;
                const std::uint32_t slot = written_register(decode(*image.word(pc + 4), pc + 4));
                return slot != pointer && slot != end;
            } else {
                return false;
            }
            continue;
        }
        const std::uint32_t reg = written_register(insn);
        if (!load && insn.op == Op::Lw && insn.simm() == 0 && origin[insn.rs()] == 4 && saved_register(insn.rs()) && insn.rt() != insn.rs() && insn.rt()) {
            load = pc, pointer = insn.rs(), target = insn.rt();
            origin[target] = 0;
        } else if (load && insn.op == Op::Addiu && insn.rt() == pointer && insn.rs() == pointer && insn.simm() == 4 && !stepped) {
            stepped = true;
        } else if (load && insn.op == Op::Sltu && stepped && insn.rs() == pointer && origin[insn.rt()] == 5 && saved_register(insn.rt()) &&
                   insn.rd() && insn.rd() != pointer && insn.rd() != insn.rt()) {
            compare = insn.rd(), compared = insn.rt(), origin[compare] = 0;
        } else if (reg) {
            if (load && reg == pointer) return false;
            if (reg == target) target = 0;
            if (reg == compare) compare = 0;
            const std::uint32_t from = move_source(insn);
            origin[reg] = from < 32 ? origin[from] : 0;
            set_at[reg] = pc;
        }
        if (slot_of_call == pc) after_call(), slot_of_call = 0;
    }
    return false;
}

// The arguments a0 and a1 of the call or jump at `site`, when the code right in front of it (back to the last branch) and its delay slot
// set both to constants.
bool constant_arguments(const Image &image, const Program &p, std::uint32_t site, std::uint32_t &a0, std::uint32_t &a1) {
    std::uint32_t begin = site;
    for (int n = 0; n < 32 && p.is_code(begin - 4); ++n) {
        if (p.is_code(begin - 8) && has_delay_slot(decode(*image.word(begin - 8), begin - 8).op)) break;   // the word in front is a delay slot
        begin -= 4;
    }
    bool known[32] = {true};
    std::uint32_t value[32] = {};
    for (std::uint32_t pc = begin; pc <= site + 4; pc += 4) {
        if (pc == site) continue;
        if (!p.is_code(pc)) return false;
        const Insn insn = decode(*image.word(pc), pc);
        const std::uint32_t reg = written_register(insn), from = move_source(insn);
        if (!reg) continue;
        bool have = false;
        std::uint32_t result = 0;
        if (insn.op == Op::Lui) have = true, result = insn.uimm() << 16;
        else if (insn.op == Op::Addiu) have = known[insn.rs()], result = value[insn.rs()] + static_cast<std::uint32_t>(insn.simm());
        else if (insn.op == Op::Ori) have = known[insn.rs()], result = value[insn.rs()] | insn.uimm();
        else if (from < 32) have = known[from], result = value[from];
        known[reg] = have, value[reg] = result;
    }
    a0 = value[4], a1 = value[5];
    return known[4] && known[5];
}

// The tables of games built with CodeWarrior (issue #290; GTA: Vice City is one): plain function pointers with no count, no -1 and no 0
// around them. Only the code says where the list begins and ends: a stub loads both addresses and jumps to the loop above. So three things
// have to agree: the function called is that loop, the caller passes two constants, and every word between them is the address of a function
// (a 0 is none: this loop does not test for it and would call address 0). What is taken is what the program itself is going to call.
// The functions may lie behind all the code walked so far: CodeWarrior puts them after the rest, and without a .text section nothing says
// how far the code goes. Such a pointer has to pass the check of a guess (Explorer::tentative) as well: all it leads to decodes as code.
void argument_tables(const Image &image, const Program &p, Explorer &explorer, std::uint32_t range_begin, std::uint32_t range_end,
                     std::vector<std::pair<std::uint32_t, std::vector<std::uint32_t>>> &found) {
    constexpr std::uint32_t kMaxEntries = 8192;
    std::map<std::uint32_t, bool> loops;
    std::set<std::pair<std::uint32_t, std::uint32_t>> done;
    for (std::uint32_t pc = p.base; pc < p.end; pc += 4) {
        if (!p.is_code(pc) || p.dynamic.count(pc)) continue;
        const Insn insn = decode(*image.word(pc), pc);
        const Flow f = flow(insn.op);
        if ((f != Flow::Call && f != Flow::Jump) || !p.is_code(insn.branch_target_of())) continue;
        const std::uint32_t entry = insn.branch_target_of();
        auto loop = loops.find(entry);
        if (loop == loops.end()) loop = loops.emplace(entry, runs_argument_range(p, image, entry)).first;
        std::uint32_t begin = 0, end = 0;
        if (!loop->second || !constant_arguments(image, p, pc, begin, end)) continue;
        if (((begin | end) & 3u) || begin >= end || end - begin > 4 * kMaxEntries || !done.emplace(begin, end).second) continue;
        std::vector<std::uint32_t> pointers;
        for (std::uint32_t at = begin; at < end; at += 4) {
            const std::uint32_t target = p.is_code(at) ? 0u : image.word(at).value_or(0);
            if (!code_pointer(image, explorer, target) || !*image.word(target)) break;
            if ((target < range_begin || target >= range_end) && !explorer.tentative(target)) break;
            pointers.push_back(target);
        }
        if (pointers.size() == (end - begin) / 4) found.emplace_back(begin, std::move(pointers));
    }
}

}

Program analyse(const Image &image, const std::vector<std::uint32_t> &extra_entries, const std::set<std::uint32_t> &dynamic, const Search &search) {
    Program p;
    p.dynamic = dynamic;
    p.base = UINT32_MAX;
    // Only the program's own file: a block of memory that the runtime translates while the game runs (Image::raw) is left as it was.
    const bool tables_off = std::getenv("PS2_NO_INIT_TABLES") != nullptr || !image.from_file();
    const std::set<std::uint32_t> table = table_pointers(image);
    // The tables name functions that nothing in the code calls by name, and (Indiana Jones, #142) can lie in a data segment: they count as
    // explicit entries for the rule below.
    std::vector<std::uint32_t> table_seeds;
    if (search.init_tables && !tables_off) table_seeds.assign(table.begin(), table.end());
    std::vector<std::uint32_t> all_entries = extra_entries;
    all_entries.insert(all_entries.end(), table_seeds.begin(), table_seeds.end());
    // Some PS2 executables (e.g. Indiana Jones and the Staff of Kings, #142) place executable code
    // such as C++ static constructors inside a RW PT_LOAD segment without PF_X. Because the EE has
    // no NX bit, allow an initialized non-PF_X segment to be explored when an explicit entry points into it.
    std::vector<std::pair<std::uint32_t, std::uint32_t>> extra_exec;
    for (const auto &segment : image.segments()) {
        if (segment.executable) {
            p.base = std::min(p.base, segment.address & ~3u);
            p.end = std::max<std::uint32_t>(p.end, segment.address + static_cast<std::uint32_t>(segment.bytes.size()));
            continue;
        }
        if (!segment.initialized_size) continue;
        const std::uint32_t lo = segment.address, hi = segment.address + segment.initialized_size;
        bool reached = (image.entry() >= lo && image.entry() < hi);
        if (!reached)
            for (const std::uint32_t addr : all_entries)
                if (addr >= lo && addr < hi) { reached = true; break; }
        if (reached) {
            extra_exec.emplace_back(lo, hi);
            p.base = std::min(p.base, lo & ~3u);
            p.end = std::max<std::uint32_t>(p.end, hi);
        }
    }
    p.end &= ~3u;
    p.code.assign((p.end - p.base) >> 2, 0);

    Explorer explorer(image, p, search.served, extra_exec, search.weak_speculative);
    explorer.strong(image.entry(), true);
    for (const auto &[address, name] : image.symbols()) explorer.strong(address, true);
    for (std::uint32_t address : extra_entries) explorer.strong(address, true);
    explorer.drain();
    for (const std::uint32_t pointer : table_seeds) {
        if (!explorer.valid_target(pointer)) continue;
        p.table_entries.insert(pointer);
        if (!p.entries.count(pointer)) ++p.table_new;
    }
    for (const std::uint32_t pointer : p.table_entries) explorer.strong(pointer, true);
    explorer.drain();
    // The span of the code found so far, the .text section and the data segments taken as code: the candidates of the search below stay
    // inside it, and so do the tables found from the code (a pointer of a table far outside is not one of a function).
    const auto text_range = [&](std::uint32_t &text_begin, std::uint32_t &text_end) {
        text_begin = p.end, text_end = p.base;
        for (std::uint32_t pc = p.base; pc < p.end; pc += 4) {
            if (p.is_code(pc)) {
                text_begin = std::min(text_begin, pc);
                text_end = pc + 4;
            }
        }
        if (image.text().second > image.text().first) {
            text_begin = std::min(text_begin, image.text().first);
            text_end = std::max(text_end, image.text().second);
        }
        for (const auto &[lo, hi] : extra_exec) {
            text_begin = std::min(text_begin, lo);
            text_end = std::max(text_end, hi);
        }
    };
    // Retail games have neither sections nor symbols for the tables: find them from the loop that runs them (the code walked so far).
    std::vector<std::string> loops;
    std::set<std::uint32_t> detected = table;   // with the seeding off: what would have been taken
    if (image.from_file()) {
        std::vector<std::uint32_t> pointers;
        std::uint32_t range_begin = 0, range_end = 0;
        text_range(range_begin, range_end);
        auto tables = loop_tables(image, p, explorer, range_begin, range_end);
        argument_tables(image, p, explorer, range_begin, range_end, tables);
        for (const auto &[at, list] : tables) {
            char name[48];
            std::snprintf(name, sizeof name, "code table 0x%X", at);
            loops.push_back(name);
            for (const std::uint32_t pointer : list) {
                detected.insert(pointer);
                if (!search.init_tables || tables_off || !p.table_entries.insert(pointer).second) continue;
                if (!p.entries.count(pointer)) ++p.table_new;
                pointers.push_back(pointer);
            }
        }
        for (const std::uint32_t pointer : pointers) explorer.strong(pointer, true);
        explorer.drain();
    }
    if (search.weak_speculative) {
        for (const auto entry : p.entries)
            if (p.is_code(entry)) p.proven_entries.insert(entry);
        if (!p.proven_entries.empty()) p.proven_code = p.code;
    }

    std::uint32_t text_begin = 0, text_end = 0;
    text_range(text_begin, text_end);

    for (int round = 0; round < 8; ++round) {
        std::vector<std::uint32_t> candidates = address_constants(image, p);
        const std::vector<std::uint32_t> branches = computed_branches(image, p);
        candidates.insert(candidates.end(), branches.begin(), branches.end());
        if (search.whole_image) {
            const std::vector<std::uint32_t> frames = frame_starts(image, text_begin, text_end);
            candidates.insert(candidates.end(), frames.begin(), frames.end());
            for (const auto &segment : image.segments())
                for (std::size_t offset = 0; offset + 4 <= segment.bytes.size(); offset += 4)
                    candidates.push_back(*image.word(segment.address + static_cast<std::uint32_t>(offset)));
        }
        for (const std::uint32_t pointed : search.candidates)
            if (image.word(pointed).value_or(0)) candidates.push_back(pointed);   // a pointer at zeros is no function
        if (search.after_return) {
            const std::vector<std::uint32_t> leaves = return_starts(image, text_begin, text_end);
            candidates.insert(candidates.end(), leaves.begin(), leaves.end());
        }
        std::sort(candidates.begin(), candidates.end());
        candidates.erase(std::unique(candidates.begin(), candidates.end()), candidates.end());

        std::size_t added = 0;
        explorer.new_round();
        for (std::uint32_t target : candidates) {
            if (target < text_begin || target >= text_end || !explorer.valid_target(target)) continue;
            if (p.entries.count(target) || p.rejected.count(target)) continue;
            const bool walk_needed = explorer.needs_walk(target);
            if (!walk_needed || explorer.tentative(target)) {
                p.entries.insert(target);
                p.weak.insert(target);
                if (walk_needed) explorer.strong(target, false);   // a guess at a non-unconditional delay slot is a data word, not a way in (after_slot)
                ++added;
            } else {
                p.rejected.insert(target);
            }
        }
        explorer.drain();
        if (!added) break;
    }
    if (!p.proven_code.empty()) {
        p.weak.clear();  // live_checks classifies the final entries, including those added by code generation
    } else {
        for (const std::uint32_t function : p.functions) p.weak.erase(function);
    }
    if (image.from_file()) {
        std::string sources;
        for (const InitTable &t : image.init_tables()) sources += (sources.empty() ? "" : ", ") + t.source;
        for (const std::string &loop : loops) sources += (sources.empty() ? "" : ", ") + loop;
        if (tables_off) {
            std::size_t found = 0;
            for (const std::uint32_t pointer : detected) found += p.entries.count(pointer);
            std::fprintf(stderr, "[ctors] seeding off: %zu table entries (%s), %zu of them found anyway\n", detected.size(), sources.c_str(), found);
        } else if (!sources.empty()) {
            std::fprintf(stderr, "[ctors] %zu table entries seeded from %s, %zu of them not reached by the entry point, symbols and entries file\n",
                         p.table_entries.size(), sources.c_str(), p.table_new);
        } else {
            std::fprintf(stderr, "[ctors] no constructor table found (no .ctors/.dtors/.init_array section, no __CTOR_LIST__ symbol, no loop in the code)\n");
        }
    }
    return p;
}

}

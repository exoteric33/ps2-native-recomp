#include "analysis.hpp"

#include <algorithm>
#include <deque>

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

}

Program analyse(const Image &image, const std::vector<std::uint32_t> &extra_entries, const std::set<std::uint32_t> &dynamic, const Search &search) {
    Program p;
    p.dynamic = dynamic;
    p.base = UINT32_MAX;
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
            for (const std::uint32_t addr : extra_entries)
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
    if (search.weak_speculative) {
        for (const auto entry : p.entries)
            if (p.is_code(entry)) p.proven_entries.insert(entry);
        if (!p.proven_entries.empty()) p.proven_code = p.code;
    }

    std::uint32_t text_begin = p.end, text_end = p.base;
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
    return p;
}

}

#include "eerecomp_gen.hpp"

#include "ps2/os.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <chrono>
#include <cstring>
#include <fstream>
#include <stdexcept>

namespace recomp {

Entries read_entries(const std::string &path) {
    Entries entries;
    std::ifstream file(ps2::os::path(path));
    std::string token;
    while (file >> token) {
        if (token[0] == '#') { std::getline(file, token); continue; }
        const auto colon = token.find(':');
        if (colon == std::string::npos)
            entries.main.push_back(static_cast<std::uint32_t>(std::stoul(token, nullptr, 16)));
        else
            entries.modules[token.substr(0, colon)].push_back(static_cast<std::uint32_t>(std::stoul(token.substr(colon + 1), nullptr, 16)));
    }
    return entries;
}

std::set<std::uint32_t> dynamic_sites(const Links &links) {
    std::set<std::uint32_t> sites;
    for (const auto &[at, link] : links)
        if (link.kind == Fix::Jump && link.external) sites.insert(at);
    return sites;
}

std::vector<std::uint32_t> window_entries(const Image &image, const Program &program, std::uint32_t base, std::uint32_t size) {
    std::vector<std::uint32_t> seeds;
    for (std::uint32_t pc = program.base; pc < program.end; pc += 4) {
        if (!program.is_code(pc)) continue;
        const Insn i = decode(*image.word(pc), pc);
        const Flow f = flow(i.op);
        if (f != Flow::Jump && f != Flow::Call) continue;
        const std::uint32_t t = i.jump_target();
        if (t - base < size) seeds.push_back(t);
    }
    return seeds;
}

std::vector<std::pair<std::uint32_t, std::uint32_t>> checks_for_window(const Snr2Module &o, const Program &program) {
    std::vector<std::pair<std::uint32_t, std::uint32_t>> checks;
    for (std::uint32_t at = 0; at + 4 <= o.size; at += 4) {
        if (!program.is_code(o.base + at)) continue;
        std::uint32_t word = 0;
        std::memcpy(&word, o.bytes.data() + at, 4);
        checks.emplace_back(at, word);
    }
    return checks;
}

#ifdef PS2_LIVE_FAULTS
int g_check_fault = 0;   // tests/ee_live_loop.cpp, as g_live_fault of runtime/src/ee_live.cpp
#endif

namespace {

#ifdef PS2_LIVE_FAULTS
bool check_fault(int n) { return g_check_fault == n; }
#else
constexpr bool check_fault(int) { return false; }
#endif

constexpr std::uint32_t kHeadWords = 16;

// A live head is a contiguous run, plus any other words slot_flow inlines. A branch
// in a delay slot is part of that transfer, not an independent branch or return.
struct Head {
    std::uint32_t end;
    std::vector<std::uint32_t> extra;
};

Head live_head(const Image &image, const Program &p, const Slots &slots, std::uint32_t entry, bool hard) {
    Head h{entry, {}};
    bool delay = false, last_slot = false;
    for (std::uint32_t k = 0; k < kHeadWords && p.is_code(h.end); ++k) {
        const std::uint32_t pc = h.end;
        // A proven entry executes its own delay slot even if the walk first saw that entry as a slot.
        if (hard && !p.proven_code.empty() && !p.is_proven_code(pc) && !(k == 1 && delay)) break;
        h.end += 4;
        if (last_slot) break;
        if (delay) {
            delay = false;
            continue;
        }
        const auto word = *image.word(pc);
        const Insn insn = decode(word, pc);
        const auto op = insn.op;
        // Stop immediately on ERET/Stop (no delay slot) so trailing data is not pulled in.
        if (!hard && flow(op) == Flow::Stop) break;
        // Soft groups stop after unconditional transfers so unreachable trailing data/code is not pulled in.
        last_slot = word == 0x03E00008u ||
                    (!hard && (flow(op) == Flow::Jump || flow(op) == Flow::JumpRegister || always_branch(insn)));
        delay = has_delay_slot(op);
        if (delay && !slots.empty()) {
            if (const auto it = slots.find(pc); it != slots.end())
                for (const auto target : it->second.fetched)
                    if (!hard || p.proven_code.empty() || p.is_proven_code(target)) h.extra.push_back(target);
        }
    }
    return h;
}

template <class Visit>
void visit_head(std::uint32_t entry, const Head &h, Visit visit) {
    for (std::uint32_t pc = entry; pc < h.end; pc += 4) visit(pc);
    for (const auto pc : h.extra)
        if (pc < entry || pc >= h.end) visit(pc);
}

// Direct successors of one emitted instruction. Calls enter through the unit switch.
// A return, syscall, or complex transfer may change the epoch before resuming; EI, MTC0 Status,
// and MMIO stores revalidate the active module and reachable unguarded soft words in place.
template <class Edge>
void successors(const Insn &i, const Slots &slots, Edge edge) {
    const Flow f = flow(i.op);
    if (f == Flow::None) {
        edge(i.pc + 4, i.op == Op::Syscall);
    } else if (f != Flow::Stop) {
        if (const auto it = slots.find(i.pc); it != slots.end()) {
            for (const auto target : it->second.reached) edge(target, true);
            return;
        }
        if (f == Flow::Branch || f == Flow::BranchLikely || f == Flow::Jump) edge(i.branch_target_of(), false);
        if (f != Flow::Jump && f != Flow::JumpRegister && !always_branch(i))
            edge(i.pc + 8, f == Flow::Call || f == Flow::CallRegister);
    }
}

// Store each expected word once, even when several entries check it.
// A range refers to its values by index so the table needs no pointer relocations.
struct SoftTable {
    std::vector<std::uint32_t> groups{0};

    void add(std::uint32_t entry, std::uint32_t offset, std::size_t start) {
        if (groups.size() == start) {
            groups.insert(groups.end(), {entry, 0});
        } else {
            auto *last = groups.data() + groups.size() - 3;
            if (last[0] + 4 * last[1] == offset) {
                ++last[1];
                return;
            }
        }
        ++groups[start + 1];
        groups.insert(groups.end(), {offset, 1, 0});
    }

    std::vector<std::uint32_t> finish(const Image &image, const Program &p, const std::vector<bool> &soft) {
        if (groups.size() == 1) return {};
        groups[0] = static_cast<std::uint32_t>(groups.size());
        std::vector<std::uint32_t> values(soft.size());
        for (std::uint32_t i = 0; i < soft.size(); ++i)
            if (soft[i]) {
                values[i] = static_cast<std::uint32_t>(groups.size());
                groups.push_back(*image.word(p.base + 4 * i));
            }
        for (std::uint32_t at = 1; at < groups[0]; at += 2 + 3 * groups[at + 1])
            for (std::uint32_t i = 0; i < groups[at + 1]; ++i) {
                auto *range = groups.data() + at + 2 + 3 * i;
                range[2] = values[range[0] / 4] - at;
            }
        return std::move(groups);
    }
};

// `loose`: the image holds data beside its code that the game keeps writing, and some of it was taken for code. No word may decide for the whole
// library then, and no block may depend on a word it does not run itself: every block is a group of its own, exactly the words from its first to
// its last, so what is code is served as long as it is unchanged, whatever happens around it (runtime/src/ee_live.cpp).
void live_checks(Translation &t, const Slots &slots, bool sparse, bool loose, std::uint32_t unit_bits) {
    Program &p = *t.program;
    const Image &image = *t.image;
    const auto index = [&](std::uint32_t pc) { return (pc - p.base) / 4; };
    if (!sparse) {
        auto words = p.code;
        for (const auto &[pc, edges] : slots)
            for (const auto word : edges.fetched) words[index(word)] = 1;
        for (auto pc = p.base; pc < p.end; pc += 4)
            if (words[index(pc)]) t.checks.emplace_back(pc - p.base, *image.word(pc));
        return;
    }

    const bool seeded = !p.proven_code.empty();
    std::vector<bool> hard(p.code.size()), soft(p.code.size());
    // Freeze the module checks before promoting any local boundaries. A speculative
    // entry into proven code can still have an unproven suffix or an inline fetch.
    for (const auto entry : p.entries) {
        if (!p.is_code(entry)) continue;
        if (loose) {
            p.weak.insert(entry);
        } else if (seeded && !p.is_proven_code(entry)) {
            p.weak.insert(entry);
        } else if (seeded && !p.proven_entries.count(entry)) {
            visit_head(entry, live_head(image, p, slots, entry, false), [&](auto pc) {
                if (!p.is_proven_code(pc)) p.weak.insert(entry);
            });
        }
        if (!p.weak.count(entry))
            visit_head(entry, live_head(image, p, slots, entry, true), [&](auto pc) { hard[index(pc)] = true; });
    }

    // At a join take the shortest verified prefix of ALL incoming paths. Back edges
    // start empty (preempt can run a frame), so one forward pass suffices. UINT32_MAX
    // means no local predecessor, distinct from an edge carrying no proof at base 0.
    // Mark every basic-block head (where codegen and interp have pending_ == 0) so
    // each block's unchecked soft words are guarded at its head rather than mid-block.
    constexpr auto unseen = UINT32_MAX;
    std::vector<std::uint32_t> incoming(p.code.size(), unseen);
    std::vector<std::uint8_t> is_head(p.code.size(), 0);
    for (const auto entry : p.entries)
        if (p.is_code(entry)) is_head[index(entry)] = 1;
    for (auto pc = p.base; pc < p.end; pc += 4) {
        if (hard[index(pc)]) t.checks.emplace_back(pc - p.base, *image.word(pc));
        if (!p.is_code(pc)) continue;
        const auto insn = decode(*image.word(pc), pc);
        const Flow f = flow(insn.op);
        if ((insn.op == Op::Syscall || f == Flow::Stop || insn.op == Op::Eret) && p.is_code(pc + 4))
            is_head[index(pc + 4)] = 1;
        successors(insn, slots, [&](auto target, bool) {
            if (!p.is_code(target)) return;
            if (target <= pc) incoming[index(target)] = 0;
            if (f != Flow::None) is_head[index(target)] = 1;
            if (seeded && p.is_proven_code(pc) && !p.is_proven_code(target)) p.weak.insert(target);
        });
    }
    // Every translated word outside checks.hard (guessed bodies and proven
    // bodies past their 16-word head) gets an epoch-cached soft check before
    // execution, so a second overlay that differs only past word 16 cannot run
    // stale code even when checks.hard still agrees.
    const auto needs_check = [&](std::uint32_t pc) { return !hard[index(pc)]; };

    // Walk one straight-line basic block starting at a block head `pc`, stopping
    // before any other block head, after Syscall/Stop/Eret, or after the first
    // control-flow transfer and its delay slot (collecting complex-slot fetches).
    struct Block {
        std::uint32_t end = 0;
        std::vector<std::uint32_t> extra;
    };
    const auto straight_block = [&](std::uint32_t pc) {
        Block blk{pc, {}};
        auto cur = pc;
        for (;;) {
            const Insn insn = decode(*image.word(cur), cur);
            const Flow f = flow(insn.op);
            if (has_delay_slot(insn.op)) {
                if (const auto it = slots.find(cur); it != slots.end())
                    for (const auto fw : it->second.fetched)
                        if (fw >= p.base && fw < p.end) blk.extra.push_back(fw);
                blk.end = cur + (p.is_code(cur + 4u) ? 8u : 4u);
                break;
            }
            cur += 4u;
            blk.end = cur;
            if (insn.op == Op::Syscall || f == Flow::Stop || insn.op == Op::Eret) break;
            if (!p.is_code(cur) || is_head[index(cur)]) break;
        }
        return blk;
    };

    SoftTable table;
    std::vector<std::uint32_t> group_words;
    for (auto pc = p.base; pc < p.end; pc += 4) {
        if (!p.is_code(pc)) continue;
        const auto i = decode(*image.word(pc), pc);
        const auto at = index(pc);
        const auto before = incoming[at];
        const bool entry = p.entries.count(pc);
        if (before == unseen && !entry && !p.weak.count(pc)) continue;
        auto end = entry ? 0u : before;
        if (is_head[at]) {
            const Block blk = straight_block(pc);
            bool need_blk = p.weak.count(pc) != 0;
            for (std::uint32_t w = pc; !need_blk && w < blk.end; w += 4u)
                if (p.is_code(w) && needs_check(w) && end <= w) need_blk = true;
            for (const auto fw : blk.extra)
                if (!hard[index(fw)]) need_blk = true;
            if (need_blk) {
                Head h = !loose && (p.weak.count(pc) || needs_check(pc))
                    ? live_head(image, p, slots, pc, false)
                    : Head{blk.end, {}};
                h.end = std::max(h.end, blk.end);
                h.extra.insert(h.extra.end(), blk.extra.begin(), blk.extra.end());
                group_words.clear();
                visit_head(pc, h, [&](auto word) {
                    if (hard[index(word)]) return;
                    group_words.push_back(word);
                });
                std::sort(group_words.begin(), group_words.end());
                if (loose && check_fault(1) && group_words.size() > 1) group_words.pop_back();             // the last word is not checked
                if (loose && check_fault(2) && !entry && before != unseen) { end = h.end; continue; }      // a block inside a function has no check
                group_words.erase(std::unique(group_words.begin(), group_words.end()), group_words.end());
                const auto start = table.groups.size();
                for (const auto word : group_words) {
                    soft[index(word)] = true;
                    table.add(pc - p.base, word - p.base, start);
                }
                if (table.groups.size() != start) {
                    const bool local = before != unseen && (before < h.end || !h.extra.empty());
                    if (local) {
                        p.local_checks.insert(pc);
                        if (!entry) p.inline_guards.insert(pc);
                    } else {
                        p.entries.insert(pc);
                    }
                    end = h.end;
                }
            }
        }
        successors(i, slots, [&](auto target, bool reset) {
            if (target <= pc || !p.is_code(target)) return;
            auto &proof = incoming[index(target)];
            proof = std::min(proof, reset ? 0u : end);
        });
    }
    t.soft = table.finish(image, p, soft);
    if (!t.soft.empty()) p.soft_code.assign(soft.begin(), soft.end());
    else p.soft_code.clear();

    // Record every code word that can reach a hard-checked word (directly, via
    // an inline delay slot or complex slot_flow fetch, via internal calls, or
    // transitively through an indirect jr into any local entry of its unit)
    // without leaving through dispatch(). Call sites whose return address
    // reaches hard code verify *g_live_soft_epoch on return so a callee that
    // ran FlushCache cannot resume into stale hard code.
    p.hard_reachable.assign(p.code.size(), 0);
    if (!t.checks.empty()) {
        const std::uint32_t unit_size = 1u << unit_bits;
        const std::uint32_t origin = p.base & ~(unit_size - 1u);
        const std::uint32_t unit_count = ((p.end - origin) + unit_size - 1u) >> unit_bits;
        std::vector<std::uint8_t> is_entry(p.code.size(), 0);
        for (const auto entry : p.entries)
            if (p.is_code(entry)) is_entry[index(entry)] = 1;

        std::vector<std::vector<std::uint32_t>> preds(p.code.size()), unit_jrs(unit_count);
        std::vector<std::uint8_t> unit_reaches_hard(unit_count, 0);
        std::vector<std::uint32_t> work;
        const auto seed = [&](std::uint32_t idx) {
            if (!p.hard_reachable[idx]) {
                p.hard_reachable[idx] = 1;
                work.push_back(idx);
            }
        };
        for (auto pc = p.base; pc < p.end; pc += 4) {
            if (!p.is_code(pc)) continue;
            const auto from = index(pc);
            const Insn insn = decode(*image.word(pc), pc);
            const Flow f = flow(insn.op);
            const auto slot_it = slots.find(pc);
            if ((f == Flow::JumpRegister && insn.rs() != 31) || (slot_it != slots.end() && slot_it->second.indirect_jump))
                unit_jrs[(pc - origin) >> unit_bits].push_back(from);
            bool runs_hard = hard[from] || (has_delay_slot(insn.op) && p.is_code(pc + 4) && hard[from + 1]);
            if (!runs_hard && slot_it != slots.end()) {
                for (const auto word : slot_it->second.fetched)
                    if (hard[index(word)]) {
                        runs_hard = true;
                        break;
                    }
            }
            if (runs_hard) seed(from);
            successors(insn, slots, [&](auto target, bool) {
                if (p.is_code(target)) preds[index(target)].push_back(from);
            });
            if (f == Flow::Call) {
                const auto callee = insn.branch_target_of();
                if (p.is_code(callee)) preds[index(callee)].push_back(from);
            }
        }
        for (std::size_t q = 0; q < work.size(); ++q) {
            const std::uint32_t cur = work[q];
            if (is_entry[cur]) {
                const std::uint32_t u = ((p.base + 4u * cur) - origin) >> unit_bits;
                if (!unit_reaches_hard[u]) {
                    unit_reaches_hard[u] = 1;
                    for (const std::uint32_t jr_idx : unit_jrs[u]) seed(jr_idx);
                }
            }
            for (const std::uint32_t prev : preds[cur]) seed(prev);
        }
    }
}

}  // namespace

HeadChecks entry_head_checks(const Snr2Module &o, const Program &program) {
    const auto word_at = [&](std::uint32_t at) {
        std::uint32_t word = 0;
        std::memcpy(&word, o.bytes.data() + at, 4);
        return word;
    };
    // The words that belong to the first words of an entry (up to its return and the delay slot of that, at most 16).
    const auto head = [&](std::uint32_t entry) {
        std::vector<std::uint32_t> offsets;
        bool after_return = false;
        for (std::uint32_t k = 0; k < 16; ++k) {
            const std::uint32_t at = entry - o.base + 4 * k;
            if (at + 4 > o.size || !program.is_code(o.base + at)) break;
            offsets.push_back(at);
            if (after_return) break;                  // the delay slot of the return
            after_return = word_at(at) == 0x03E00008u;       // jr ra
        }
        return offsets;
    };
    const auto inside = [&](std::uint32_t entry) { return program.is_code(entry) && entry >= o.base && entry - o.base < o.size; };
    std::set<std::uint32_t> offsets;
    for (const std::uint32_t entry : program.entries)
        if (inside(entry) && !program.weak.count(entry))
            for (const std::uint32_t at : head(entry)) offsets.insert(at);
    HeadChecks checks;
    checks.hard.reserve(offsets.size());
    for (const std::uint32_t at : offsets) checks.hard.emplace_back(at, word_at(at));
    for (const std::uint32_t entry : program.weak) {
        if (!inside(entry)) continue;
        std::vector<std::uint32_t> mine;
        for (const std::uint32_t at : head(entry))
            if (!offsets.count(at)) mine.push_back(at);   // words a hard entry checks anyway are proven there
        if (mine.empty()) continue;
        checks.soft.push_back(entry - o.base);
        checks.soft.push_back(static_cast<std::uint32_t>(mine.size()));
        for (const std::uint32_t at : mine) {
            checks.soft.push_back(at);
            checks.soft.push_back(word_at(at));
        }
    }
    return checks;
}

// ---------------------------------------------------------------------------------------------------------------- capturing

std::vector<std::uint32_t> code_windows(const std::vector<std::uint8_t> &elf) {
    std::vector<std::uint32_t> out;
    if (elf.size() < 52) return out;
    const auto u32 = [&](std::size_t at) {
        std::uint32_t v = 0;
        if (at + 4 <= elf.size()) std::memcpy(&v, elf.data() + at, 4);
        return v;
    };
    const auto u16 = [&](std::size_t at) {
        std::uint16_t v = 0;
        if (at + 2 <= elf.size()) std::memcpy(&v, elf.data() + at, 2);
        return v;
    };
    const std::uint32_t phoff = u32(28);
    const std::uint16_t phentsize = u16(42), phnum = u16(44);
    std::vector<std::uint32_t> file_overlays;
    for (std::uint32_t i = 0; i < phnum; ++i) {
        const std::size_t at = static_cast<std::size_t>(phoff) + static_cast<std::size_t>(i) * phentsize;
        if (at + 32 > elf.size()) break;
        if (!is_code_window_phdr(elf, phoff, phentsize, phnum, i)) continue;
        const std::uint32_t vaddr = u32(at + 8), memsz = u32(at + 20);
        const std::uint64_t seg_end = std::uint64_t{vaddr} + memsz;
        std::uint32_t base = vaddr & ~(kWindowUnit - 1);
        const std::uint32_t limit = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(0x02000000ull, (seg_end + kWindowUnit - 1) & ~std::uint64_t{kWindowUnit - 1}));
        // File-backed alternatives share one slot. Empty headers may name multiple slots.
        if (!no_file_code(elf, u32(at + 4), u32(at + 16))) {
            file_overlays.push_back(base);
            continue;
        }
        while (base < limit && std::find(out.begin(), out.end(), base) != out.end()) base += kWindowUnit;
        if (base < limit) out.push_back(base);
    }
    // Keep an empty marker at the same address from allocating a second slot due to header order.
    for (const std::uint32_t base : file_overlays)
        if (std::find(out.begin(), out.end(), base) == out.end()) out.push_back(base);
    return out;
}

std::vector<std::pair<std::uint32_t, std::uint32_t>> file_segments(const std::vector<std::uint8_t> &elf) {
    std::vector<std::pair<std::uint32_t, std::uint32_t>> out;
    if (elf.size() < 52) return out;
    const auto u32 = [&](std::size_t at) {
        std::uint32_t v = 0;
        if (at + 4 <= elf.size()) std::memcpy(&v, elf.data() + at, 4);
        return v;
    };
    const auto u16 = [&](std::size_t at) {
        std::uint16_t v = 0;
        if (at + 2 <= elf.size()) std::memcpy(&v, elf.data() + at, 2);
        return v;
    };
    const std::uint32_t phoff = u32(28);
    const std::uint16_t phentsize = u16(42), phnum = u16(44);
    for (std::uint32_t i = 0; i < phnum; ++i) {
        const std::size_t at = static_cast<std::size_t>(phoff) + static_cast<std::size_t>(i) * phentsize;
        if (at + 32 > elf.size()) break;
        const std::uint32_t filesz = u32(at + 16);
        const bool window = is_code_window_phdr(elf, phoff, phentsize, phnum, i);   // code windows are swapped in RAM at runtime
        if (u32(at) == 1 && filesz && !window && u32(at + 8) < 0x02000000u) out.emplace_back(u32(at + 8), u32(at + 20));
    }
    return out;
}

std::vector<std::pair<std::uint32_t, std::uint32_t>> code_segments(const std::vector<std::uint8_t> &elf) {
    std::vector<std::pair<std::uint32_t, std::uint32_t>> out;
    if (elf.size() < 52) return out;
    const auto u32 = [&](std::size_t at) {
        std::uint32_t v = 0;
        if (at + 4 <= elf.size()) std::memcpy(&v, elf.data() + at, 4);
        return v;
    };
    const auto u16 = [&](std::size_t at) {
        std::uint16_t v = 0;
        if (at + 2 <= elf.size()) std::memcpy(&v, elf.data() + at, 2);
        return v;
    };
    const std::uint32_t phoff = u32(28);
    const std::uint16_t phentsize = u16(42), phnum = u16(44);
    for (std::uint32_t i = 0; i < phnum; ++i) {
        const std::size_t at = static_cast<std::size_t>(phoff) + static_cast<std::size_t>(i) * phentsize;
        if (at + 32 > elf.size()) break;
        const std::uint32_t type = u32(at), vaddr = u32(at + 8), memsz = u32(at + 20), flags = u32(at + 24);
        if (type == 1 && (flags & 1) && !is_code_window_phdr(elf, phoff, phentsize, phnum, i) && vaddr < 0x02000000u) out.emplace_back(vaddr, memsz);
    }
    return out;
}

std::uint32_t window_cap(const std::vector<std::uint8_t> &elf, std::uint32_t base) {
    std::uint32_t cap = kWindowCap;
    if (elf.size() < 52) return cap;
    const auto u32 = [&](std::size_t at) {
        std::uint32_t v = 0;
        if (at + 4 <= elf.size()) std::memcpy(&v, elf.data() + at, 4);
        return v;
    };
    const auto u16 = [&](std::size_t at) {
        std::uint16_t v = 0;
        if (at + 2 <= elf.size()) std::memcpy(&v, elf.data() + at, 2);
        return v;
    };
    const std::uint32_t phoff = u32(28);
    const std::uint16_t phentsize = u16(42), phnum = u16(44);
    for (std::uint32_t i = 0; i < phnum; ++i) {
        const std::size_t at = static_cast<std::size_t>(phoff) + static_cast<std::size_t>(i) * phentsize;
        if (at + 32 > elf.size()) break;
        if (!is_code_window_phdr(elf, phoff, phentsize, phnum, i)) continue;
        const std::uint32_t vaddr = u32(at + 8), memsz = u32(at + 20);
        const std::uint32_t first = vaddr & ~(kWindowUnit - 1);
        const std::uint32_t limit = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(0x02000000ull, (std::uint64_t{vaddr} + memsz + kWindowUnit - 1) & ~std::uint64_t{kWindowUnit - 1}));
        if (base >= first && base < limit) cap = std::max(cap, limit - base);
    }
    return cap;
}

std::uint32_t window_extent(const std::uint8_t *ram, std::uint32_t ram_size, std::uint32_t base, std::uint32_t cap) {
    // The ELF only says the window begins here; what the game unpacks decides how far it reaches, so the image covers the units it
    // wrote, stopping at the first entirely empty one.
    std::uint32_t size = 0;
    while (size < cap && base <= ram_size && size + kWindowUnit <= ram_size - base) {
        const std::uint8_t *unit = ram + base + size;
        bool empty = true;
        for (std::uint32_t i = 0; i < kWindowUnit; i += 8) {
            std::uint64_t word;
            std::memcpy(&word, unit + i, 8);
            if (word) { empty = false; break; }
        }
        if (empty) break;
        size += kWindowUnit;
    }
    return size ? size : kWindowUnit;
}

std::string window_name(std::uint32_t base, const std::uint8_t *image, std::size_t size) {
    static const std::array<std::uint32_t, 256> table = [] {
        std::array<std::uint32_t, 256> t{};
        for (std::uint32_t n = 0; n < 256; ++n) {
            std::uint32_t c = n;
            for (int k = 0; k < 8; ++k) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            t[n] = c;
        }
        return t;
    }();
    std::uint32_t crc = 0xFFFFFFFFu;
    for (std::size_t i = 0; i < size; ++i) crc = table[(crc ^ image[i]) & 0xFFu] ^ (crc >> 8);
    crc ^= 0xFFFFFFFFu;
    char text[32];
    std::snprintf(text, sizeof text, "%08X_%08X", base, crc);
    return text;
}

// ---------------------------------------------------------------------------------------------------------------- live

StaticProgram::StaticProgram(const std::string &elf_path, const std::vector<std::uint32_t> &entries)
    : StaticProgram(Image::load(elf_path), entries) {}

StaticProgram::StaticProgram(Image image, const std::vector<std::uint32_t> &entries) : image_(std::move(image)) {
    const Links imports = snr2_imports(image_);
    program_ = analyse(image_, entries, dynamic_sites(imports));
}

std::vector<std::uint32_t> StaticProgram::calls_into(std::uint32_t base, std::uint32_t size) const {
    return window_entries(image_, program_, base, size);
}

std::pair<std::uint32_t, std::uint32_t> StaticProgram::code_range() const {
    std::uint32_t first = program_.end, last = program_.base;
    for (std::uint32_t pc = program_.base; pc < program_.end; pc += 4)
        if (program_.is_code(pc)) {
            first = std::min(first, pc);
            last = pc + 4;
        }
    if (image_.text().second > image_.text().first) {
        first = std::min(first, image_.text().first);
        last = std::max(last, image_.text().second);
    }
    return first < last ? std::pair<std::uint32_t, std::uint32_t>{first, last} : std::pair<std::uint32_t, std::uint32_t>{0, 0};
}

LiveResult generate_live(const LiveRequest &request, const std::filesystem::path &out_dir) {
    LiveResult result;
    try {
        const std::uint32_t size = static_cast<std::uint32_t>(request.image.size());
        if (size < 0x400u || (size & 3u)) {
            result.error = "the window image is too small or not a whole number of words";
            return result;
        }
        // The same steps as eerecomp takes for an image of overlays/: analyse it from its entry points, check every word of it that is
        // code, translate it as a module that sits at a fixed base.
        // The text range is the whole window: with {0, size}, which is right for a module that sits at address 0, the search for function
        // starts stopped at the last place the entries reached, and a window's other functions were each found by a pause of their own.
        const bool code_only = request.text_end > request.text_begin;
        const Image image = Image::raw(request.base, request.image, code_only ? std::pair{request.text_begin, request.text_end} : std::pair{request.base, request.base + size});
        // The first translation of an image looks through all of it (and takes every place after a return as a function start, so that the
        // short functions that only pointer tables name are there too: each missed one used to cost a pause of its own). A later one for an
        // image that is already in place translates just what the missed entry reaches, which is a fraction of the compile time.
        Search search;
        search.whole_image = !request.focused;
        search.after_return = !request.focused;
        search.weak_speculative = request.sparse_checks || request.loose_checks;
        search.candidates = request.candidates;
        search.served.insert(request.served.begin(), request.served.end());
        const auto began = std::chrono::steady_clock::now();
        Program program = analyse(image, request.entries, {}, search);
        result.analyse_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
        if (request.entries.empty()) {
            // No entry point given: a window translated before the game has called into it (runtime/src/ee_live.cpp, background
            // translation). What the search for function starts found is what there is.
            for (const std::uint32_t entry : program.entries)
                if (program.is_code(entry)) result.accepted.insert(entry);
        }
        for (const std::uint32_t entry : request.entries) {
            if (program.entries.count(entry) && program.is_code(entry)) result.accepted.insert(entry);
            else result.rejected.insert(entry);
        }
        if (result.accepted.empty()) {
            result.error = "none of the entry points is code in the captured image";
            return result;
        }
        CodegenOptions options;
        options.output = ps2::os::utf8(out_dir);
        options.live_stamp = request.stamp;
        options.quiet = true;
        std::vector<Translation> translations{{&image, &program, nullptr, request.prefix, false, request.name, size, {}, true, request.base}};
        const auto slots = prepare_entries(translations.front(), options);
        options.entries_prepared = true;
        live_checks(translations.front(), slots, request.sparse_checks || request.loose_checks, request.loose_checks, options.unit_bits);
        for (std::uint32_t pc = program.base; pc < program.end; pc += 4) result.code += program.is_code(pc);
        const auto coding = std::chrono::steady_clock::now();
        generate(translations, options);
        result.codegen_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - coding).count();
        for (const auto &entry : std::filesystem::directory_iterator(out_dir))
            if (entry.path().extension() == ".cpp" && entry.path().filename() != "table.cpp") ++result.units;
        result.ok = true;
    } catch (const std::exception &error) {
        result.error = error.what();
    }
    return result;
}

}  // namespace recomp

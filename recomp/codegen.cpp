#include "codegen.hpp"

#include "ps2/os.hpp"

#include <algorithm>
#include <bit>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace recomp {

namespace {

namespace fs = std::filesystem;
using enum Op;

std::string hex(std::uint32_t v) { return std::format("0x{:08X}u", v); }
std::string label(std::uint32_t v) { return std::format("L_{:08X}", v); }
std::string w(std::uint32_t r) { return r ? std::format("c.r[{}].w[0]", r) : "0u"; }
std::string d(std::uint32_t r) { return r ? std::format("c.r[{}].d[0]", r) : "0ull"; }
std::string sd(std::uint32_t r) { return r ? std::format("c.r[{}].sd[0]", r) : "0ll"; }
std::string reg(std::uint32_t r) { return std::format("c.r[{}]", r); }
std::string f(std::uint32_t r) { return std::format("c.f[{}]", r); }
std::string vf(std::uint32_t r) { return std::format("c.vu0.vf[{}]", r); }
std::string vi(std::uint32_t r) { return std::format("c.vu0.vi[{}]", r); }

std::string offset(std::int32_t imm) {
    if (imm < 0) return std::format(" - {}u", -static_cast<std::int64_t>(imm));
    if (imm > 0) return std::format(" + {}u", imm);
    return "";
}

class Layout {
public:
    Layout(const Program &p, std::uint32_t bits) : bits_(bits) {
        origin_ = p.base & ~(size() - 1);
        count_ = ((p.end - origin_) + size() - 1) >> bits;
    }

    std::uint32_t size() const { return 1u << bits_; }
    std::uint32_t origin() const { return origin_; }
    std::uint32_t count() const { return count_; }
    std::uint32_t unit_of(std::uint32_t a) const { return (a - origin_) >> bits_; }
    std::uint32_t base_of(std::uint32_t u) const { return origin_ + (u << bits_); }

private:
    std::uint32_t bits_;
    std::uint32_t origin_{};
    std::uint32_t count_{};
};

void write_if_changed(const fs::path &path, const std::string &text) {
    std::ifstream in(path, std::ios::binary);
    if (in) {
        std::string old((std::istreambuf_iterator<char>(in)), {});
        if (old == text) return;
    }
    std::ofstream(path, std::ios::binary) << text;
}

struct UnitRow {
    std::uint32_t base;
    std::uint32_t size;
    std::string function;
    std::string table;
};

constexpr unsigned kMaxNesting = 8;

class Generator {
public:
    Generator(const Translation &t, const CodegenOptions &options)
        : image_(*t.image), p_(*t.program), links_(t.links), prefix_(t.prefix), relocatable_(t.relocatable),
          fixed_base_(t.fixed_base), check_count_(static_cast<std::uint32_t>(t.checks.size())), options_(options),
          layout_(*t.program, options.unit_bits) {
        if (options.live_stamp && !t.relocatable && !t.soft.empty())
            for (std::size_t at = 1; at < t.soft[0]; at += 2 + 3 * t.soft[at + 1])
                soft_offsets_.emplace(t.fixed_base + t.soft[at], at);
    }

    std::vector<UnitRow> run() {
        if (!options_.entries_prepared) add_required_entries();
        assign_ids();
        std::vector<UnitRow> rows;
        for (std::uint32_t u = 0; u < layout_.count(); ++u)
            if (has_code_[u]) {
                write_unit(u);
                rows.push_back({layout_.base_of(u), layout_.size(), unit_name(u), table_name(u)});
            }
        if (unserved_ && !options_.quiet)
            std::fprintf(stderr, "eerecomp: note: %zu branch targets of %s had no label in their unit and leave through the dispatcher\n", unserved_,
                         prefix_.empty() ? "the program" : prefix_.c_str());
        return rows;
    }

    const std::set<std::uint32_t> &toggles_used() const { return toggles_used_; }
    const std::map<std::uint32_t, const char *> &toggles_refused() const { return toggles_refused_; }

private:
    std::string unit_name(std::uint32_t u) const { return std::format("{}unit_{:04X}", prefix_, u); }
    std::string table_name(std::uint32_t u) const { return std::format("{}entries_{:04X}", prefix_, u); }
    std::string pc(std::uint32_t a) const { return relocatable_ ? std::format("(B + {})", hex(a)) : hex(a); }
    std::string rebase() const { return relocatable_ ? "c.base = B; " : ""; }

    const Link *link_at(std::uint32_t a) const {
        if (!links_) return nullptr;
        const auto it = links_->find(a);
        return it == links_->end() ? nullptr : &it->second;
    }

    bool dynamic_jump(std::uint32_t a) const {
        const Link *l = link_at(a);
        return l && l->kind == Fix::Jump && (l->external || !relocatable_);
    }

    std::optional<std::string> field(const Insn &i) const {
        const Link *l = link_at(i.pc);
        if (!l || (l->kind != Fix::High && l->kind != Fix::Low)) return std::nullopt;
        if (l->external || !relocatable_) return std::format("static_cast<std::uint32_t>(ld16({}))", pc(i.pc));
        if (l->kind == Fix::High) return std::format("((B + {}) >> 16)", hex(l->value + 0x8000u));
        return std::format("(B + {})", hex(i.uimm()));
    }

    std::string imm(const Insn &i) const {
        if (const auto e = field(i)) return " + static_cast<std::uint32_t>(static_cast<std::int16_t>(" + *e + "))";
        return offset(i.simm());
    }

    std::string address(const Insn &i) const { return "(" + w(i.rs()) + imm(i) + ")"; }

    std::string uimm(const Insn &i) const {
        if (const auto e = field(i)) return "(static_cast<std::uint64_t>(" + *e + ") & 0xFFFFull)";
        return std::format("{}ull", i.uimm());
    }

    Insn at(std::uint32_t a) const { return decode(*image_.word(a), a); }

    // The instruction at a that is executed there even if analysis never walked it: a branch in a delay slot sends
    // the fetch to the target of the branch before it, which can be the first instruction of unwalked code.
    Insn fetch(std::uint32_t a) const {
        if (p_.is_code(a)) return at(a);
        if ((a & 3u) == 0 && a >= p_.base && a < p_.end)
            if (const auto word = image_.word(a)) return decode(*word, a);
        return Insn{a, 0, Invalid};
    }

public:
    void add_required_entries(Slots *complex_slots = nullptr) {
        for (std::uint32_t a = p_.base; a < p_.end; a += 4) {
            if (!p_.is_code(a)) continue;
            const Insn i = at(a);
            const Flow fl = flow(i.op);
            if (has_direct_target(fl) && !dynamic_jump(a)) {
                const std::uint32_t t = i.branch_target_of();
                // A call first marked as a delay slot may also be emitted independently.
                if (p_.is_code(t) && (fl == Flow::Call || layout_.unit_of(t) != layout_.unit_of(a))) p_.entries.insert(t);
            }
            const std::uint32_t next = a + 4;
            if (layout_.unit_of(next) != layout_.unit_of(a) && p_.is_code(next)) p_.entries.insert(next);
            if (has_delay_slot(i.op) && layout_.unit_of(a + 8) != layout_.unit_of(a) && p_.is_code(a + 8))
                p_.entries.insert(a + 8);
            if (has_delay_slot(i.op) && p_.is_code(a + 4) && complex_slot(at(a + 4))) {
                reach_of(i);
                if (complex_slots) (*complex_slots)[a] = {fetched_, reached_, indirect_jump_};
                for (const std::uint32_t t : reached_)
                    if (p_.is_code(t) && (layout_.unit_of(t) != layout_.unit_of(a) || (live_window() && t <= a)))
                        p_.entries.insert(t);
                for (const std::uint32_t t : called_)
                    if (p_.is_code(t)) p_.entries.insert(t);
                for (const std::uint32_t t : resumes_)
                    if (p_.is_code(t)) p_.entries.insert(t);
            }
            if (live_window()) {
                if (has_delay_slot(i.op) && !p_.is_code(a + 4) && slot_outside(a + 4)) {
                    if (has_direct_target(fl) && !dynamic_jump(a)) {
                        const std::uint32_t t = i.branch_target_of();
                        if (p_.is_code(t)) p_.entries.insert(t);
                    }
                    if (fl != Flow::Jump && fl != Flow::JumpRegister && p_.is_code(a + 8)) p_.entries.insert(a + 8);
                }
            }
        }
    }

private:
    void assign_ids() {
        ids_.assign(layout_.count(), {});
        has_code_.assign(layout_.count(), false);
        for (std::uint32_t a = p_.base; a < p_.end; a += 4)
            if (p_.is_code(a)) has_code_[layout_.unit_of(a)] = true;
        for (std::uint32_t a : p_.entries) {
            if (!p_.is_code(a)) continue;
            auto &unit = ids_[layout_.unit_of(a)];
            const auto id = static_cast<std::uint16_t>(unit.size() + 1);
            unit.emplace(a, id);
        }
    }

    std::uint16_t id_of(std::uint32_t a) const {
        const auto &unit = ids_[layout_.unit_of(a)];
        const auto it = unit.find(a);
        if (it == unit.end()) throw std::runtime_error(std::format("no entry for {:08X}", a));
        return it->second;
    }

    bool in_unit(std::uint32_t a) const { return a >= base_ && a < base_ + layout_.size(); }

    // Calls, cross-unit transfers, resumes and local indirect jumps all use the same
    // entry number. Share their check and the cold path of local guards at the switch.
    void entry_switch(std::uint32_t u) {
        const auto &ids = ids_[u];
        inline_slots_.clear();
        const std::uint32_t end = base_ + layout_.size();
        for (auto it = p_.inline_guards.lower_bound(base_); it != p_.inline_guards.end() && *it < end; ++it)
            inline_slots_.emplace(*it, static_cast<std::uint32_t>(ids.size() + 1u + inline_slots_.size()));
        const auto first = soft_offsets_.lower_bound(base_);
        if (first != soft_offsets_.end() && in_unit(first->first)) {
            out_ << "    static constexpr std::uint32_t groups[] = {UINT32_MAX";
            for (const auto &[a, id] : ids) {
                const auto it = soft_offsets_.find(a);
                out_ << ", " << (it == soft_offsets_.end() ? "UINT32_MAX" : std::to_string(it->second));
            }
            out_ << "};\n    static std::uint64_t checked[" << ids.size() + 1u + inline_slots_.size() << "] = {};\n"
                 << "    const auto *const epoch = g_live_soft_epoch;\ndispatch_entry:\n"
                 << "    if (entry <= " << ids.size() << "u && checked[entry] != *epoch) [[unlikely]] {\n"
                 << "        if (groups[entry] != UINT32_MAX) {\n"
                 << "            const auto *group = " << prefix_ << "soft + groups[entry];\n"
                 << "            if (!soft_ok(" << hex(fixed_base_) << ", group)) {\n"
                 << "                c.pc = " << hex(fixed_base_) << " + group[0];\n"
                 << "                [[clang::musttail]] return dispatch(c, 0u, depth);\n"
                 << "            }\n        }\n"
                 << "        checked[entry] = *epoch;\n    }\n";
        } else {
            out_ << "dispatch_entry:\n";
        }
        out_ << "    switch (entry) {\n";
        for (const auto &[a, id] : ids)
            out_ << "    case " << id << "u: goto " << (p_.local_checks.count(a) ? "checked_" : "") << label(a) << ";\n";
        out_ << "    default: bad_entry(c, " << pc(base_) << "); return;\n    }\n";
    }

    void emit_inline_guard(std::uint32_t a, std::uint32_t pending_charge) {
        const std::uint32_t slot = inline_slots_.at(a);
        const std::size_t off = soft_offsets_.at(a);
        line(std::format("if (checked[{0}u] != *epoch) [[unlikely]] {{ const auto *group = {1}soft + {2}u; "
                         "if (!soft_ok({3}, group)) {{ c.pc = {4}; [[clang::musttail]] return dispatch(c, {5}u, depth); }} "
                         "checked[{0}u] = *epoch; }}",
                         slot, prefix_, off, hex(fixed_base_), pc(a), pending_charge ? (pending_charge << 2) | 1u : 0u));
    }

    void prepare_unit_soft_spans(std::uint32_t end) {
        const std::uint32_t n = layout_.size() / 4u;
        unit_soft_vals_.clear();
        soft_val_idx_.assign(n, UINT32_MAX);
        extra_soft_idx_.clear();
        tail_spans_.clear();
        used_soft_vals_ = false;
        used_soft_all_ = false;
        straight_end_.resize(n);
        for (std::uint32_t k = 0; k < n; ++k) straight_end_[k] = base_ + 4u * k;
        if (p_.soft_code.empty()) return;
        for (std::uint32_t k = 0; k < n; ++k) {
            const std::uint32_t a = base_ + 4u * k;
            if (p_.is_soft(a)) {
                soft_val_idx_[k] = static_cast<std::uint32_t>(unit_soft_vals_.size());
                unit_soft_vals_.push_back(*image_.word(a));
            }
        }
        // Words outside the unit that its code can run: fetches of complex slots and the delay slot of a transfer in its last word.
        for (const auto &[pc_slot, edges] : unit_slots_)
            for (const std::uint32_t fw : edges.fetched)
                if (!in_unit(fw) && p_.is_soft(fw)) extra_soft_index(fw);
        if (p_.is_code(end) && p_.is_soft(end)) extra_soft_index(end);
        for (std::uint32_t k = n; k-- > 0;) {
            const std::uint32_t w = base_ + 4u * k;
            if (!p_.is_code(w) || p_.local_checks.count(w) || flow(at(w).op) != Flow::None) continue;
            const std::uint32_t next_w = w + 4u;
            if (next_w < end && p_.is_code(next_w) && !p_.local_checks.count(next_w) && p_.is_soft(next_w) == p_.is_soft(w))
                straight_end_[k] = straight_end_[k + 1];
            else
                straight_end_[k] = next_w;
        }
    }

    void write_unit(std::uint32_t u) {
        used_hard_ok_ = false;
        base_ = layout_.base_of(u);
        labels_.clear();
        unit_slots_.clear();
        for (const auto &[a, id] : ids_[u]) labels_.insert(a);
        const std::uint32_t end = base_ + layout_.size();
        for (std::uint32_t a = base_; a < end; a += 4) {
            if (!p_.is_code(a)) continue;
            const Insn i = at(a);
            const Flow fl = flow(i.op);
            if ((fl == Flow::Branch || fl == Flow::BranchLikely || fl == Flow::Jump) && !dynamic_jump(a)) {
                const std::uint32_t t = i.branch_target_of();
                if (in_unit(t) && p_.is_code(t)) labels_.insert(t);
            }
            if (has_delay_slot(i.op) && p_.is_code(a + 4) && complex_slot(at(a + 4))) {
                reach_of(i);
                unit_slots_[a] = {fetched_, reached_, indirect_jump_};
                for (const std::uint32_t t : reached_)
                    if (in_unit(t) && p_.is_code(t)) labels_.insert(t);
            }
            if (has_delay_slot(i.op) && labels_.count(a + 4) && in_unit(a + 8)) labels_.insert(a + 8);
        }
        label_after_slots();
        prepare_unit_soft_spans(end);

        std::ostringstream head;
        head << "#include \"units.hpp\"\n\nnamespace gen {\n\nusing namespace ps2;\n\n";
        head << "const std::uint16_t " << table_name(u) << "[" << (layout_.size() / 4) << "] = {";
        std::vector<std::uint16_t> dense(layout_.size() / 4, 0);
        for (const auto &[a, id] : ids_[u]) dense[(a - base_) >> 2] = id;
        for (std::size_t k = 0; k < dense.size(); ++k) head << (k % 32 ? " " : "\n    ") << dense[k] << ",";
        head << "\n};\n\n";
        // Apple Clang 17 at -O1 can split a musttail call out of a live unit into a helper with a different signature.
        // noinline keeps the cold path in the unit, which already has its own source file.
        if (live_window()) head << "#ifdef __APPLE__\n__attribute__((noinline))\n#endif\n";
        head << "void " << unit_name(u) << "(Cpu &c, std::uint32_t entry, std::uint32_t depth) {\n";
        if (relocatable_) head << "    [[maybe_unused]] const std::uint32_t B = c.base;\n";

        out_.str({});
        entry_switch(u);
        block_start_ = UINT32_MAX;
        pending_ = 0;
        bool falls = false, skip = false;
        for (std::uint32_t a = base_; a < end; a += 4) {
            if (!p_.is_code(a)) {
                if (falls) exit_to(a);
                falls = skip = false;
                continue;
            }
            const bool labelled = labels_.count(a) != 0;
            if (skip && !labelled) {
                skip = false;
                continue;
            }
            skip = false;
            if (labelled) {
                flush();
                out_ << label(a) << ":\n";
                block_start_ = a;
                if (p_.inline_guards.count(a)) {
                    emit_inline_guard(a, 0u);
                } else if (p_.local_checks.count(a)) {
                    // Tail-enter the same unit on a cold check, without adding a loop through
                    // the switch to every local edge in the compiler's control-flow graph.
                    line(std::format("if (checked[{0}u] != *epoch) [[unlikely]] {{ [[clang::musttail]] return {1}(c, {0}u, depth); }}", id_of(a), unit_name(u)));
                    out_ << "checked_" << label(a) << ":\n";
                }
            } else if (p_.inline_guards.count(a)) {
                // Pure straight-line transition (e.g. hard word 16 -> soft word 17): pending_ stays as it is and is
                // charged here only if soft_ok fails.
                block_start_ = UINT32_MAX;
                emit_inline_guard(a, pending_);
            }
            if (options_.probes.count(a)) line(std::format("probe(c, {});", pc(a)));
            const Insn i = at(a);
            const Flow fl = flow(i.op);
            if (fl != Flow::None) refuse(i, false);
            if (fl == Flow::None) {
                if (switched(a)) {
                    plain(i, false);
                } else {
                    flags_dead_ = vu0_flags_unseen(i);
                    simple(i);
                    flags_dead_ = false;
                }
                if (i.op == Syscall || may_interrupt(i) || may_mmio_interrupt(i)) block_start_ = UINT32_MAX;
                ++pending_;
                falls = true;
            } else if (i.op == Eret) {
                flush();
                line("{ const std::uint32_t t = eret(c); c.pc = t; [[clang::musttail]] return dispatch(c, 0u, depth); }");
                falls = false;
            } else if (fl == Flow::Stop) {
                flush();
                line(std::format("stop(c, {}, \"{}\"); return;", pc(a), name(i.op)));
                falls = false;
            } else {
                const Insn ds = p_.is_code(a + 4) ? at(a + 4) : Insn{a + 4, 0, Invalid};
                if (complex_slot(ds) || may_interrupt(ds) || may_mmio_interrupt(ds) || (ds.op == Invalid && slot_outside(a + 4)))
                    block_start_ = UINT32_MAX;
                control(i, ds);
                block_start_ = UINT32_MAX;
                falls = !complex_slot(ds) && !(ds.op == Invalid && slot_outside(a + 4)) && fl != Flow::Jump && fl != Flow::JumpRegister;
                skip = true;
                if (falls && (labels_.count(a + 4) || !in_unit(a + 4))) {
                    if (in_unit(a + 8) && p_.is_code(a + 8) && have_label(a + 8)) line("goto " + label(a + 8) + ";");
                    else if (in_unit(a + 8) && p_.is_code(a + 8)) leave_by_dispatch(a + 8);
                    else exit_to(a + 8);
                    falls = false;
                }
            }
        }
        if (falls) exit_to(end);
        out_ << "}\n\n}\n";
        // A store that changes the epoch needs the same module and view checks as every other store in this unit.
        if (used_hard_ok_)
            head << "    const auto hard_ok = [](std::uint32_t at) __attribute__((noinline, cold)) { return "
                 << hard_checks() << " || view_in_place(at, &" << unit_name(u) << "); };\n";
        if (used_soft_vals_) {
            head << "    static constexpr std::uint32_t soft_vals[] = {";
            for (std::size_t k = 0; k < unit_soft_vals_.size(); ++k)
                head << (k % 8 ? " " : "\n        ") << hex(unit_soft_vals_[k]) << ",";
            head << "\n    };\n";
        }
        if (used_soft_all_) head << "    const auto soft_all_ok = []() -> bool { return " << soft_all_expr() << "; };\n";
        head << out_.str();
        write_if_changed(ps2::os::path(options_.output) / std::format("{}.cpp", unit_name(u)), head.str());
    }

    // A labelled delay slot is something the code can be entered at, so the branch in front of it skips it with a goto to the
    // instruction after it (see write_unit). That instruction needs its label even when the slot only got its label later in the
    // scan, from a branch further down that goes back to the slot: the first pass over the unit has passed the branch by then.
    // A label that is new here can be the label of another delay slot, so the pass runs until nothing is added.
    void label_after_slots() {
        const std::uint32_t end = base_ + layout_.size();
        for (bool added = true; added;) {
            added = false;
            for (std::uint32_t a = base_; a < end; a += 4) {
                if (!p_.is_code(a) || !p_.is_code(a + 4) || !labels_.count(a + 4) || labels_.count(a + 8) || !in_unit(a + 8) || !p_.is_code(a + 8)) continue;
                const Insn i = at(a);
                const Flow fl = flow(i.op);
                if (!has_delay_slot(i.op) || fl == Flow::Jump || fl == Flow::JumpRegister || complex_slot(at(a + 4))) continue;
                labels_.insert(a + 8);
                added = true;
            }
        }
    }

    // The switch for the instruction at a. A relocatable module's own addresses start at 0 and are not places in memory.
    const Toggle *switched(std::uint32_t a) const {
        if (relocatable_) return nullptr;
        const auto it = options_.toggles.find(a);
        return it == options_.toggles.end() ? nullptr : &it->second;
    }

    // Why the instruction i cannot be written in both its versions here; nullptr when it can (or is not switched).
    const char *refusal(const Insn &i, bool in_slot) const {
        const Toggle *t = switched(i.pc);
        if (!t) return nullptr;
        const Insn alt = decode(t->word, i.pc);
        if (has_delay_slot(i.op) || has_delay_slot(alt.op)) return "one of its versions is a branch, jump or call";
        if (flow(i.op) != Flow::None || flow(alt.op) != Flow::None) return "one of its versions is no plain instruction";
        // The code around a system call in a delay slot has another shape (slot_flow), so it cannot be one of two versions there.
        if (in_slot && (i.op == Syscall || alt.op == Syscall)) return "one of its versions is a system call in a delay slot";
        // The operand is read from memory, where the game's linker put it, and would be the same for both versions.
        if (link_at(i.pc)) return "the game links it while it runs";
        return nullptr;
    }

    // Remembers a switched instruction that keeps only the version in the ELF; generate() names it. True when it is one.
    bool refuse(const Insn &i, bool in_slot) {
        const char *reason = refusal(i, in_slot);
        if (reason && !collecting_) toggles_refused_.emplace(i.pc, reason);
        return reason != nullptr;
    }

    // A plain instruction in its place or in a delay slot. A switched one gets both versions, chosen by the game variable when
    // it runs. In a delay slot the text goes where the one instruction would: after the branch condition, the jump target and
    // the return address are taken, and inside the taken path of a likely branch; the budget was charged before the branch, so
    // nothing is flushed there.
    void plain(const Insn &i, bool in_slot) {
        const Toggle *t = switched(i.pc);
        if (!t || refuse(i, in_slot)) {
            simple(i, in_slot);
            return;
        }
        if (!collecting_) toggles_used_.insert(i.pc);
        if (!in_slot) flush();
        line(std::format("if (ld16({}) == {}u) {{", hex(t->cond_addr), t->value));
        simple(decode(t->word, i.pc), in_slot);
        line("} else {");
        simple(i, in_slot);
        line("}");
    }

    void line(const std::string &text) {
        if (collecting_) return;
        if (capture_) *capture_ += text + " ";
        else out_ << "    " << text << "\n";
    }

    void flush() {
        if (pending_) line(std::format("c.budget -= {};", pending_));
        pending_ = 0;
    }

    void exit_to(std::uint32_t a) {
        flush();
        if (p_.is_code(a)) {
            line(std::format("{}[[clang::musttail]] return {}(c, {}u, depth);", rebase(), unit_name(layout_.unit_of(a)), id_of(a)));
        } else {
            line(std::format("c.pc = {}; [[clang::musttail]] return dispatch(c, 0u, depth);", pc(a)));
        }
    }

    // The last line of defence against a goto to a label that the unit does not have, which the C++ compiler rejects and so
    // stops the build of the whole game (issue #55): code of this unit that no scan of write_unit labelled leaves through the
    // dispatcher, like any address the translation does not serve. Which one does shows in the note generate() prints.
    bool have_label(std::uint32_t a) const { return labels_.count(a) != 0; }

    std::string unserved(std::uint32_t t) {
        ++unserved_;
        return std::format("c.pc = {}; [[clang::musttail]] return dispatch(c, 0u, depth);", pc(t));
    }

    void leave_by_dispatch(std::uint32_t t) {
        flush();
        line(unserved(t));
    }

    std::string jump(std::uint32_t t, std::uint32_t from) {
        std::string check;
        if (t <= from) {
            if (check_hard_ret(t))
                check = std::format("if (c.budget < 0) [[unlikely]] {{ const std::uint64_t e = *g_live_soft_epoch; "
                                    "if (preempt_at(c, {0})) {{ c.pc = {0} | kUnwind; return; }} "
                                    "if (*g_live_soft_epoch != e) [[unlikely]] {{ c.pc = {0}; [[clang::musttail]] return dispatch(c, 0u, depth); }} }} ",
                                    pc(t));
            else
                check = std::format("if (c.budget < 0 && preempt_at(c, {0})) {{ c.pc = {0} | kUnwind; return; }} ", pc(t));
        }
        if (in_unit(t) && p_.is_code(t)) {
            // A single straight-line block can repeat without checking its head again.
            // Taking preempt() may run a frame, so that path still goes through the guard.
            if (t == block_start_ && p_.local_checks.count(t) && !p_.inline_guards.count(t))
                check = "if (c.budget >= 0) goto checked_" + label(t) + "; " + check;
            if (have_label(t)) return check + "goto " + label(t) + ";";
            return check + unserved(t);
        }
        if (p_.is_code(t))
            return check + std::format("{}[[clang::musttail]] return {}(c, {}u, depth);", rebase(), unit_name(layout_.unit_of(t)), id_of(t));
        // Outside the image, or a place in it that was not translated: the dispatcher. It never looks at the budget, so live code asks here as
        // for any other jump back. What is in the image depends on what was in memory when it was translated, and a loop over two pieces of
        // code would never let the scheduler in. The build's code keeps its timing: no scheduling point.
        return (live_window() ? check : "") + std::format("c.pc = {}; [[clang::musttail]] return dispatch(c, 0u, depth);", pc(t));
    }

    bool live_window() const { return options_.live_stamp && !relocatable_; }

    // Live code shows hardware the exact time, as the interpreter does, so that nobody can tell where a block began: that depends on words of
    // memory that change. An instruction that calls something which looks at the clock or starts something has the
    // plain ones before it charged first. A load or a store hands their number to its slow path instead (late()), so that memory costs nothing.
    static bool sees_time(const Insn &i) {
        switch (i.op) {
        case Mfc0: case Mtc0: case Ei: case Di: case Ctc2: case Vcallms: case Vcallmsr: return true;
        case Cfc2: return i.fs() >= 16;
        case Qmfc2: case Qmtc2: return (i.word & 1u) != 0;
        default: return false;
        }
    }

    // The last arguments of a load or a store in live code (memory.hpp): the plain instructions of this block that are not charged yet.
    std::string late() const { return live_window() && pending_ ? std::format(", c, {}u", pending_) : ""; }

    static bool may_interrupt(const Insn &i) { return i.op == Ei || (i.op == Mtc0 && i.rd() == 12); }

    // Stores that can reach hw::write32(D_STAT), which synchronously calls kernel::take_pending().
    static bool may_mmio_interrupt(const Insn &i) {
        switch (i.op) {
        case Sb: case Sh: case Sw: case Sd: case Swc1:
        case Swl: case Swr: case Sdl: case Sdr:
            return true;
        default:
            return false;
        }
    }

    using Span = std::pair<std::uint32_t, std::uint32_t>;

    static void merge_spans(std::vector<Span> &spans) {
        if (spans.size() <= 1) return;
        std::sort(spans.begin(), spans.end());
        std::size_t out = 0;
        for (const Span &s : spans) {
            if (out && spans[out - 1].second >= s.first)
                spans[out - 1].second = std::max(spans[out - 1].second, s.second);
            else
                spans[out++] = s;
        }
        spans.resize(out);
    }

    // The index in soft_vals[] of a soft word outside the unit, added on first use (the table is written after the unit's code).
    std::uint32_t extra_soft_index(std::uint32_t a) {
        const auto [it, added] = extra_soft_idx_.emplace(a, static_cast<std::uint32_t>(unit_soft_vals_.size()));
        if (added) unit_soft_vals_.push_back(*image_.word(a));
        return it->second;
    }

    // One span_ok() per run of soft words: a run inside the unit is one call, a word outside it one call each.
    std::string span_checks(const std::vector<Span> &spans) {
        std::string cond;
        const std::uint32_t uend = base_ + layout_.size();
        const auto add = [&](std::uint32_t a, std::uint32_t idx, std::uint32_t count) {
            if (!cond.empty()) cond += " || ";
            cond += std::format("!span_ok({}, {}, soft_vals + {}u, {}u)", hex(fixed_base_), hex(a - fixed_base_), idx, count);
        };
        for (const auto &[lo, hi] : spans)
            for (std::uint32_t a = lo; a < hi;) {
                if (in_unit(a)) {
                    const std::uint32_t run_end = std::min(hi, uend);
                    add(a, soft_val_idx_[(a - base_) >> 2], (run_end - a) >> 2);
                    a = run_end;
                } else {
                    add(a, extra_soft_index(a), 1u);
                    a += 4u;
                }
            }
        return cond;
    }

    // Every soft word the unit's code can run, as one expression (soft_all_ok in the unit; the fallback of a walk that is too long).
    std::string soft_all_expr() {
        std::vector<Span> spans;
        const std::uint32_t n = layout_.size() / 4u;
        for (std::uint32_t k = 0; k < n;) {
            const std::uint32_t a = base_ + 4u * k;
            if (!p_.is_soft(a)) {
                ++k;
                continue;
            }
            std::uint32_t e = k;
            while (e < n && p_.is_soft(base_ + 4u * e)) ++e;
            spans.emplace_back(a, base_ + 4u * e);
            k = e;
        }
        for (const auto &[a, idx] : extra_soft_idx_) spans.emplace_back(a, a + 4u);
        std::string cond = span_checks(spans);
        return cond.empty() ? "true" : "!(" + cond + ")";
    }

    // A walk that visits more terminators than this checks every soft word of the unit instead (soft_all_ok), so the work and
    // the code written per guard stay bounded whatever the shape of the code.
    static constexpr std::size_t kSpanWalkLimit = 256;

    // Contiguous soft-checked spans [lo, hi) reachable from `start` without passing a local_checks guard,
    // a cross-unit entry_switch, or dispatch(). Straight-line Flow::None runs skip in O(1) via straight_end_[],
    // terminators are memoized in tail_spans_[], and a walk longer than kSpanWalkLimit returns false.
    bool unguarded_soft_spans(std::uint32_t start, std::vector<Span> &out) {
        out.clear();
        if (p_.soft_code.empty() || !in_unit(start) || !p_.is_code(start) || p_.local_checks.count(start)) return true;
        const std::uint32_t idx = (start - base_) >> 2;
        const std::uint32_t se = straight_end_[idx];
        if (se > start) {
            if (!unguarded_soft_spans(se, out)) return false;
            if (p_.is_soft(start)) {
                out.emplace_back(start, se);
                merge_spans(out);
            }
            return true;
        }
        if (const auto cached = tail_spans_.find(start); cached != tail_spans_.end()) {
            if (!cached->second) return false;
            out = *cached->second;
            return true;
        }
        std::vector<Span> spans;
        std::set<std::uint32_t> visited;
        std::vector<std::uint32_t> work{start};
        visited.insert(start);
        const auto push = [&](std::uint32_t target) {
            if (!in_unit(target) || !p_.is_code(target) || p_.local_checks.count(target)) return;
            if (visited.insert(target).second) work.push_back(target);
        };
        for (std::size_t q = 0; q < work.size(); ++q) {
            if (q >= kSpanWalkLimit) {
                tail_spans_.emplace(start, std::nullopt);
                return false;
            }
            const std::uint32_t w = work[q];
            const std::uint32_t w_se = straight_end_[(w - base_) >> 2];
            if (w_se > w) {
                if (p_.is_soft(w)) spans.emplace_back(w, w_se);
                push(w_se);
                continue;
            }
            if (p_.is_soft(w)) spans.emplace_back(w, w + 4u);
            const Insn insn = at(w);
            const Flow fl = flow(insn.op);
            if (fl == Flow::Stop || insn.op == Eret) continue;
            if (fl == Flow::None) {
                push(w + 4u);
                continue;
            }
            if (p_.is_code(w + 4u) && p_.is_soft(w + 4u)) spans.emplace_back(w + 4u, w + 8u);
            if (const auto it = unit_slots_.find(w); it != unit_slots_.end()) {
                for (const std::uint32_t fw : it->second.fetched)
                    if (p_.is_soft(fw)) spans.emplace_back(fw, fw + 4u);
                for (const std::uint32_t r : it->second.reached) push(r);
                continue;
            }
            if ((fl == Flow::Branch || fl == Flow::BranchLikely || fl == Flow::Jump) && !dynamic_jump(w))
                push(insn.branch_target_of());
            if (fl != Flow::Jump && fl != Flow::JumpRegister && !always_branch(insn)) push(w + 8u);
        }
        merge_spans(spans);
        tail_spans_.emplace(start, spans);
        out = std::move(spans);
        return true;
    }

    std::string hard_checks() const {
        return std::format("checks_ok({}, {}checks, {}u)", hex(fixed_base_), prefix_, check_count_);
    }

    // Cold revalidation body for an epoch-changed MMIO store or EI/MTC0 Status. Revalidates the module's hard
    // checks (falling back to view_in_place() when running inside a reused partial view) plus any unguarded soft
    // spans reachable from `target` via the shared per-unit soft_vals[] table.
    // `own_flow`: execution goes on along at_pc's own successors, so a reused view that runs at_pc itself vouches for them; not so for an
    // instruction run as a complex delay slot, which goes on to a transfer the view need not serve.
    std::string intact_guard(std::uint32_t at_pc, std::optional<std::uint32_t> target, const std::string &on_fail, bool own_flow = true) {
        if (check_count_ == 0 && p_.soft_code.empty()) return on_fail;
        std::vector<Span> spans;
        const bool bounded = !target || unguarded_soft_spans(*target, spans);
        std::string cond;
        if (check_count_ > 0) {
            if (own_flow) {
                used_hard_ok_ = true;
                cond = "!hard_ok(" + pc(at_pc) + ")";
            } else {
                cond = "!" + hard_checks();
            }
        }
        std::string soft;
        if (!bounded) {
            used_soft_all_ = true;
            soft = "!soft_all_ok()";
        } else {
            soft = span_checks(spans);
        }
        if (!soft.empty()) {
            used_soft_vals_ = true;
            if (!cond.empty()) cond += " || ";
            cond += soft;
        }
        if (cond.empty()) return "";
        return std::format("if ({}) {{ {} }}", cond, on_fail);
    }

    std::string store_epoch_expr(const Insn &i) {
        const std::uint32_t rt = i.rt();
        switch (i.op) {
        case Sb: return std::format("st8_epoch({}, static_cast<std::uint8_t>({}), c, {}u)", address(i), w(rt), pending_);
        case Sh: return std::format("st16_epoch({}, static_cast<std::uint16_t>({}), c, {}u)", address(i), w(rt), pending_);
        case Sw: return std::format("st32_epoch({}, {}, c, {}u)", address(i), w(rt), pending_);
        case Sd: return std::format("st64_epoch({}, {}, c, {}u)", address(i), d(rt), pending_);
        case Swc1: return std::format("st32_epoch({}, {}, c, {}u)", address(i), f(i.ft()), pending_);
        case Swl: return std::format("swl_epoch({}, {}, c, {}u)", reg(rt), address(i), pending_);
        case Swr: return std::format("swr_epoch({}, {}, c, {}u)", reg(rt), address(i), pending_);
        case Sdl: return std::format("sdl_epoch({}, {}, c, {}u)", reg(rt), address(i), pending_);
        case Sdr: return std::format("sdr_epoch({}, {}, c, {}u)", reg(rt), address(i), pending_);
        default: throw std::runtime_error(std::string("not an mmio store: ") + name(i.op));
        }
    }

    bool check_hard_ret(std::uint32_t ret) const {
        return live_window() && p_.is_code(ret) && (p_.hard_reachable.empty() ? !p_.local_checks.count(ret) : p_.reaches_hard(ret));
    }

    // `pending`: plain instructions of this block not charged yet. They are left to the interpreter, which goes on at dst and charges them
    // where it would have charged them itself (dispatch with pending << 2 | 1, interp.hpp interpret_from).
    std::string epoch_exit(const std::string &dst, const std::string &back_cond, std::uint32_t pending = 0u) const {
        if (pending) return std::format("c.pc = {}; [[clang::musttail]] return dispatch(c, {}u, depth);", dst, (pending << 2) | 1u);
        std::string pre;
        if (!back_cond.empty()) {
            const std::string cond = back_cond == "true" ? "c.budget < 0" : std::format("c.budget < 0 && {}", back_cond);
            pre += std::format("if ({0} && preempt_at(c, {1})) {{ c.pc = ({1}) | kUnwind; return; }} ", cond, dst);
        }
        return std::format("{}c.pc = {}; [[clang::musttail]] return dispatch(c, 0u, depth);", pre, dst);
    }

    std::string live_jr_check(const std::string &var, std::uint32_t from) const {
        return std::format("if (c.budget < 0 && {0} <= {1}) [[unlikely]] {{ const std::uint64_t e = *g_live_soft_epoch; "
                           "if (preempt_at(c, {0})) {{ c.pc = {0} | kUnwind; return; }} "
                           "if (*g_live_soft_epoch != e) [[unlikely]] {{ c.pc = {0}; [[clang::musttail]] return dispatch(c, 0u, depth); }} }} ",
                           var, pc(from));
    }

    std::string call_to(std::uint32_t t, std::uint32_t ret, bool ret_may_back = false) {
        std::string invoke;
        if (p_.is_code(t))
            invoke = relocatable_ ? std::format("if (depth < kMaxDepth) {{ c.base = B; {}(c, {}u, depth + 1u); }} else {{ c.pc = {}; return; }}",
                                                unit_name(layout_.unit_of(t)), id_of(t), pc(t))
                                  : std::format("if (depth < kMaxDepth) {}(c, {}u, depth + 1u); else {{ c.pc = {}; return; }}",
                                                unit_name(layout_.unit_of(t)), id_of(t), pc(t));
        else
            invoke = std::format("call(c, {}, depth + 1u);", pc(t));
        if (check_hard_ret(ret))
            return std::format("{{ const std::uint64_t e = *g_live_soft_epoch; {} if (c.pc != {}) [[unlikely]] return; "
                               "if (*g_live_soft_epoch != e) [[unlikely]] {{ {} }} }}",
                               invoke, pc(ret), epoch_exit(pc(ret), ret_may_back ? "true" : ""));
        return invoke + std::format(" if (c.pc != {}) [[unlikely]] return;", pc(ret));
    }

    std::string condition(const Insn &i) {
        switch (i.op) {
        case Beq: case Beql: return d(i.rs()) + " == " + d(i.rt());
        case Bne: case Bnel: return d(i.rs()) + " != " + d(i.rt());
        case Blez: case Blezl: return sd(i.rs()) + " <= 0";
        case Bgtz: case Bgtzl: return sd(i.rs()) + " > 0";
        case Bltz: case Bltzl: case Bltzal: case Bltzall: return sd(i.rs()) + " < 0";
        case Bgez: case Bgezl: case Bgezal: case Bgezall: return sd(i.rs()) + " >= 0";
        case Bc0f: case Bc0fl: return "!cpcond0(c)";
        case Bc0t: case Bc0tl: return "cpcond0(c)";
        case Bc1f: case Bc1fl: return "!(c.fcr31 & kFpuCondition)";
        case Bc1t: case Bc1tl: return "(c.fcr31 & kFpuCondition) != 0";
        case Bc2f: case Bc2fl: return "!vu0_busy(c)";
        case Bc2t: case Bc2tl: return "vu0_busy(c)";
        default: throw std::runtime_error(std::string("no condition for ") + name(i.op));
        }
    }

    std::string delay(const Insn &ds) {
        if (ds.op == Invalid) return std::format("stop(c, {}, \"unsupported delay slot\"); return;", pc(ds.pc));
        std::string text;
        capture_ = &text;
        plain(ds, true);
        capture_ = nullptr;
        return text;
    }

    // A branch or a syscall in a delay slot. The slot is not one instruction that can be pasted before the transfer
    // any more: what follows depends on the branch outcome, so slot_flow() writes the code of every path.
    static bool complex_slot(const Insn &ds) { return has_delay_slot(ds.op) || ds.op == Syscall; }

    // A delay slot past the bytes this translation has: the jump is the last word of a code window the game put in memory and its slot is
    // the first word after it (Tourist Trophy at 0x00500000). The instruction is read from memory when it runs.
    bool slot_outside(std::uint32_t a) const {
        return (a & 3u) == 0 && !p_.is_code(a) && !(a >= p_.base && a < p_.end && image_.word(a));
    }

    // Where the flow of control goes once the instruction in hand has run.
    struct Next {
        enum Kind { Jump, Call, Return, Indirect, IndirectCall };
        Kind kind;
        std::uint32_t pc;   // Jump, Call: the target. Indirect: the address of the jr.
        std::uint32_t ret;  // Call, IndirectCall: where the callee returns to
        std::string var;    // Return, Indirect, IndirectCall: the variable that holds the target
        bool known() const { return kind == Jump || kind == Call; }
    };

    std::string where(const Next &n) const { return n.known() ? pc(n.pc) : n.var; }

    // Collects the addresses slot_flow() reaches from a branch with a complex slot: labels and entries to provide.
    void reach_of(const Insn &branch) {
        collecting_ = true;
        fetched_.clear();
        reached_.clear();
        called_.clear();
        resumes_.clear();
        indirect_jump_ = false;
        slot_flow(branch.pc, Next{Next::Jump, branch.pc + 4, 0, {}}, 0);
        collecting_ = false;
    }

    void transfer(const Next &n, std::uint32_t from) {
        if (collecting_) {
            if (n.known()) reached_.insert(n.pc);
            if (n.kind == Next::Call) called_.insert(n.pc);
            if (n.kind == Next::Call || n.kind == Next::IndirectCall) {
                reached_.insert(n.ret);
                if (live_window()) resumes_.insert(n.ret);
            }
            if (n.kind == Next::Indirect) indirect_jump_ = true;
            return;
        }
        if (live_window() && n.kind == Next::Indirect) line(live_jr_check(n.var, n.pc));
        switch (n.kind) {
        case Next::Jump:
            line(jump(n.pc, from));
            break;
        case Next::Call:
            line(call_to(n.pc, n.ret, n.ret <= from));
            line(jump(n.ret, from));
            break;
        case Next::Return:
            line(std::format("c.pc = {}; return;", n.var));
            break;
        case Next::Indirect:
            line(std::format("c.pc = {0}; if ({0} - {1} < {2}u) {{ entry = {3}[({0} - {1}) >> 2]; if (entry) goto dispatch_entry; }} [[clang::musttail]] return dispatch(c, 0u, depth);",
                             n.var, pc(base_), layout_.size(), table_name(layout_.unit_of(base_))));
            break;
        case Next::IndirectCall:
            if (check_hard_ret(n.ret))
                line(std::format("{{ const std::uint64_t e = *g_live_soft_epoch; c.pc = {0}; call(c, {0}, depth + 1u); if (c.pc != {1}) [[unlikely]] return; "
                                 "if (*g_live_soft_epoch != e) [[unlikely]] {{ {2} }} }}",
                                 n.var, pc(n.ret), epoch_exit(pc(n.ret), n.ret <= from ? "true" : "")));
            else
                line(std::format("c.pc = {0}; call(c, {0}, depth + 1u); if (c.pc != {1}) [[unlikely]] return;", n.var, pc(n.ret)));
            line(jump(n.ret, from));
            break;
        }
    }

    // Runs the instruction at p as the delay slot of the pending transfer `next`, then makes the transfer. A branch
    // there does what ps2autotests recorded on a console: the first branch has already sent the fetch to its target,
    // so the instruction at that target becomes the delay slot of the second branch, which then goes to its own
    // target ("beq: delay branch"). A branch-likely that is not taken drops that instruction instead. BC1T and BC1F
    // are the exception in the recording ("bc1t: delay branch"): the result is that of the last branch of the chain,
    // as if each one replaced the earlier target and took the instruction after it in memory as its delay slot.
    // A syscall in a delay slot resumes at the destination of the branch.
    void slot_flow(std::uint32_t p, const Next &next, unsigned depth) {
        const std::string unsupported = std::format("stop(c, {}, \"unsupported delay slot\"); return;", pc(p));
        const Insn x = fetch(p);
        if (x.op == Invalid && depth > 0 && slot_outside(p)) {
            runtime_slot(pc(p), next, p);
            return;
        }
        if (collecting_ && p >= p_.base && p < p_.end) fetched_.insert(p);
        if (x.op == Invalid || has_delay_slot(x.op) || x.op == Syscall) refuse(x, true);
        if (x.op == Invalid || depth > kMaxNesting || dynamic_jump(p)) {
            line(unsupported);
            return;
        }
        if (!has_delay_slot(x.op)) {
            const std::string back = next.known() ? (next.pc <= p ? "true" : "") : std::format("({} <= {})", where(next), pc(next.pc));
            if (x.op != Syscall) {
                if (!collecting_ && live_window() && (may_interrupt(x) || may_mmio_interrupt(x)) && next.kind != Next::Return) {
                    const std::string exit = (next.kind == Next::Call || next.kind == Next::IndirectCall)
                        ? std::format("call(c, {}, depth + 1u); if (c.pc != {}) [[unlikely]] return; {}",
                                      where(next), pc(next.ret), epoch_exit(pc(next.ret), next.ret <= p ? "true" : ""))
                        : epoch_exit(where(next), back);
                    const std::optional<std::uint32_t> target = (next.kind == Next::Call || next.kind == Next::IndirectCall)
                        ? std::optional<std::uint32_t>{next.ret}
                        : (next.kind == Next::Jump ? std::optional<std::uint32_t>{next.pc} : std::nullopt);
                    const std::string guard = intact_guard(p, target, exit, false);
                    if (guard.empty()) {
                        simple(x, true);
                    } else if (may_mmio_interrupt(x)) {
                        line(std::format("if ({}) [[unlikely]] {{ {} }}", store_epoch_expr(x), guard));
                    } else {
                        line("{ const std::uint64_t e = *g_live_soft_epoch;");
                        simple(x, true);
                        line(std::format("if (*g_live_soft_epoch != e) [[unlikely]] {{ {} }} }}", guard));
                    }
                } else {
                    plain(x, true);
                }
            } else if (collecting_) {
                if (next.known()) resumes_.insert(next.pc);
            } else if (live_window()) {
                if (next.kind == Next::Return) {
                    line(std::format("c.pc = {0}; syscall(c, {1}); if (c.pc != {0}) return;", where(next), pc(p)));
                } else if (next.kind == Next::Call || next.kind == Next::IndirectCall) {
                    line(std::format("{{ const std::uint64_t e = *g_live_soft_epoch; c.pc = {0}; syscall(c, {1}); if (c.pc != {0}) return; "
                                     "if (*g_live_soft_epoch != e) [[unlikely]] {{ call(c, {0}, depth + 1u); if (c.pc != {2}) [[unlikely]] return; "
                                     "{3} }} }}",
                                     where(next), pc(p), pc(next.ret), epoch_exit(pc(next.ret), next.ret <= p ? "true" : "")));
                } else {
                    line(std::format("{{ const std::uint64_t e = *g_live_soft_epoch; c.pc = {0}; syscall(c, {1}); if (c.pc != {0}) return; "
                                     "if (*g_live_soft_epoch != e) [[unlikely]] {{ {2} }} }}",
                                     where(next), pc(p), epoch_exit(where(next), back)));
                }
            } else {
                line(std::format("c.pc = {0}; syscall(c, {1}); if (c.pc != {0}) return;", where(next), pc(p)));
            }
            transfer(next, p);
            return;
        }

        const std::uint32_t ret = p + 8, target = x.branch_target_of();
        const std::string go = std::format("go{}", depth), dst = std::format("dst{}", depth);
        const std::string link = std::format("c.r[31].sd[0] = static_cast<std::int32_t>({});", pc(ret));
        const bool likely = flow(x.op) == Flow::BranchLikely || x.op == Bltzall || x.op == Bgezall;
        std::string cond, head;
        Next to{Next::Jump, target, 0, {}};
        switch (x.op) {
        case J:
            break;
        case Jal:
            head = link;
            to = Next{Next::Call, target, ret, {}};
            break;
        case Jr:
            head = std::format("const std::uint32_t {} = {};", dst, w(x.rs()));
            to = Next{x.rs() == 31 ? Next::Return : Next::Indirect, p, 0, dst};
            break;
        case Jalr:
            head = std::format("const std::uint32_t {} = {};", dst, w(x.rs()));
            if (x.rd()) head += std::format(" c.r[{}].sd[0] = static_cast<std::int32_t>({});", x.rd(), pc(ret));
            to = Next{Next::IndirectCall, 0, ret, dst};
            break;
        case Bltzal: case Bgezal: case Bltzall: case Bgezall:
            cond = condition(x);
            head = link;
            to = Next{Next::Call, target, ret, {}};
            break;
        default:
            cond = condition(x);
            break;
        }

        line("{");
        if (!cond.empty()) line(std::format("const bool {} = {};", go, cond));
        if (!head.empty()) line(head);
        if (!cond.empty()) line(std::format("if ({}) {{", go));
        if (x.op == Bc1f || x.op == Bc1t) slot_flow(p + 4, to, depth + 1);
        else if (next.known()) slot_flow(next.pc, to, depth + 1);
        else runtime_slot(next.var, to, p);
        if (!cond.empty()) {
            line("} else {");
            if (!likely) {
                transfer(next, p);
            } else {
                Next skipped = next;
                if (next.known()) skipped.pc += 4;
                else skipped.var = std::format("({} + 4u)", next.var);
                transfer(skipped, p);
            }
            line("}");
        }
        line("}");
    }

    // The delay slot of `to` lies where a register points: the pending transfer was a jr or jalr whose slot held a branch (WRC 4: blez,
    // blez in its slot, both to a jr ra; that jr ra then has the caller's instruction after the call as its slot).
    // The instruction is not known here, so the dispatcher runs it (dispatch.cpp: an entry with bit 1 set) and the transfer follows; a
    // c.pc other than the destination afterwards means the game was stopped or a syscall there went elsewhere.
    void runtime_slot(const std::string &at, const Next &to, std::uint32_t p) {
        if (collecting_) {
            if (live_window() && to.known()) resumes_.insert(to.pc);
            transfer(to, p);
            return;
        }
        const std::string dst = where(to);
        if (live_window() && to.kind != Next::Return) {
            const std::string back = to.known() ? (to.pc <= p ? "true" : "") : std::format("({} <= {})", dst, pc(to.pc));
            line("{ const std::uint64_t e = *g_live_soft_epoch;");
            line(std::format("c.pc = {}; dispatch(c, {} | 2u, depth); if (c.pc != {}) [[unlikely]] return;", at, dst, dst));
            if (to.kind == Next::Call || to.kind == Next::IndirectCall)
                line(std::format("if (*g_live_soft_epoch != e) [[unlikely]] {{ call(c, {}, depth + 1u); if (c.pc != {}) [[unlikely]] return; {} }} }}",
                                 dst, pc(to.ret), epoch_exit(pc(to.ret), to.ret <= p ? "true" : "")));
            else
                line(std::format("if (*g_live_soft_epoch != e) [[unlikely]] {{ {} }} }}", epoch_exit(dst, back)));
        } else {
            line(std::format("c.pc = {}; dispatch(c, {} | 2u, depth); if (c.pc != {}) [[unlikely]] return;", at, dst, dst));
        }
        transfer(to, p);
    }

    // A delay loop: the branch at i goes back to t over nothing but one `addiu rX, rX, -1` and nops, its delay slot is a nop,
    // and it loops while rX is not zero. Returns X, or 0 when the branch is anything else. Such a loop only counts down and
    // uses up cycles; games wait in them (God of War: 2000 turns between two looks at a counter that an interrupt raises).
    std::uint32_t countdown_register(const Insn &i, const Insn &ds) {
        // An unread slot (slot_outside) has word 0 too, but what runs there is not known to be a nop.
        if (countdown_off_ || i.op != Bne || ds.word != 0u || ds.op == Invalid || have_label(i.pc)) return 0;
        const std::uint32_t x = i.rt() == 0 ? i.rs() : i.rs() == 0 ? i.rt() : 0u;
        const std::uint32_t t = i.branch_target(), a = i.pc;
        if (x == 0 || t >= a || !in_unit(t) || !have_label(t)) return 0;
        if (options_.probes.count(a) || options_.toggles.count(a) || options_.probes.count(a + 4) || options_.toggles.count(a + 4)) return 0;
        int counts = 0;
        for (std::uint32_t p = t; p < a; p += 4) {
            if (!p_.is_code(p) || (p != t && labels_.count(p)) || options_.probes.count(p) || options_.toggles.count(p)) return 0;
            const Insn s = at(p);
            if (s.word == 0u) continue;
            if ((s.op != Addiu && s.op != Addi) || s.rs() != x || s.rt() != x || s.simm() != -1) return 0;
            ++counts;
        }
        return counts == 1 ? x : 0u;
    }

    void control(const Insn &i, const Insn &ds) {
        const std::uint32_t a = i.pc, ret = a + 8;
        const std::uint32_t cost = pending_ + 2;
        line(std::format("c.budget -= {};", cost));
        // Turns of a delay loop (countdown_register) that end before the budget runs out are done at once: the loop takes
        // rX down by one and the budget by `cost` every turn and asks preempt() only once the budget is below zero, so
        // running s turns here, as long as rX does not reach zero and the budget stays at zero or above, leaves rX and the
        // budget as the turns would, and the loop goes on from there as before (the last turn, or the one that preempts).
        if (const std::uint32_t x = countdown_register(i, ds))
            line(std::format("{{ const std::uint32_t n = c.r[{0}].w[0]; if (n > 1u && c.budget >= {1}) {{ const std::uint32_t q = static_cast<std::uint32_t>(c.budget) / {1}u, "
                             "s = n - 1u < q ? n - 1u : q; set32(c.r[{0}], n - s); c.budget -= static_cast<std::int32_t>(s * {1}u); }} }}",
                             x, cost));
        pending_ = 0;
        if (complex_slot(ds) || (ds.op == Invalid && slot_outside(ds.pc))) {
            slot_flow(a, Next{Next::Jump, a + 4, 0, {}}, 0);
            return;
        }
        std::string slot = delay(ds);
        const bool slot_irq = live_window() && may_interrupt(ds);
        const bool slot_store = live_window() && may_mmio_interrupt(ds);
        const bool slot_epoch = slot_irq || slot_store;
        const auto run_slot_guard = [&](const std::string &on_change) {
            if (on_change.empty()) return slot;
            if (slot_store) return std::format("if ({}) [[unlikely]] {{ {} }}", store_epoch_expr(ds), on_change);
            return std::format("const std::uint64_t e = *g_live_soft_epoch; {} if (*g_live_soft_epoch != e) [[unlikely]] {{ {} }}", slot, on_change);
        };
        const std::string link = std::format("c.r[31].sd[0] = static_cast<std::int32_t>({});", pc(ret));
        const std::uint32_t t = i.branch_target_of();
        if (dynamic_jump(a)) {
            const std::string target = std::format("const std::uint32_t t = (({} + 4u) & 0xF0000000u) | ((ld32({}) & 0x03FFFFFFu) << 2);", pc(a), pc(a));
            if (i.op == Jal) {
                const std::string ret_guard = (slot_epoch || check_hard_ret(ret))
                    ? intact_guard(a, ret, "[[clang::musttail]] return dispatch(c, 0u, depth);") : "";
                if (!ret_guard.empty())
                    line(std::format("{{ {} {} const std::uint64_t e = *g_live_soft_epoch; {} call(c, t, depth + 1u); if (c.pc != {}) [[unlikely]] return; "
                                     "if (*g_live_soft_epoch != e) [[unlikely]] {{ {} }} }}",
                                     target, link, slot, pc(ret), ret_guard));
                else
                    line(std::format("{{ {} {} {} call(c, t, depth + 1u); if (c.pc != {}) [[unlikely]] return; }}", target, link, slot, pc(ret)));
            } else {
                line(std::format("{{ {} {} c.pc = t; [[clang::musttail]] return dispatch(c, 0u, depth); }}", target, slot));
            }
            return;
        }
        switch (i.op) {
        case Jal:
            if (slot_epoch)
                line(std::format("{{ {} {} {} }}", link,
                                 run_slot_guard(intact_guard(a, ret, std::format("call(c, {}, depth + 1u); if (c.pc != {}) [[unlikely]] return; [[clang::musttail]] return dispatch(c, 0u, depth);", pc(t), pc(ret)))),
                                 call_to(t, ret)));
            else
                line(std::format("{{ {} {} {} }}", link, slot, call_to(t, ret)));
            return;
        case Bltzal: case Bgezal:
            if (slot_epoch)
                line(std::format("{{ const bool t = {}; {} {} if (t) {{ {} }} }}", condition(i), link,
                                 run_slot_guard(intact_guard(a, ret, std::format("if (t) {{ call(c, {}, depth + 1u); if (c.pc != {}) [[unlikely]] return; }} else c.pc = {}; [[clang::musttail]] return dispatch(c, 0u, depth);", pc(t), pc(ret), pc(ret)))),
                                 call_to(t, ret)));
            else
                line(std::format("{{ const bool t = {}; {} {} if (t) {{ {} }} }}", condition(i), link, slot, call_to(t, ret)));
            return;
        case Bltzall: case Bgezall:
            if (slot_epoch)
                line(std::format("{{ const bool t = {}; {} if (t) {{ {} {} }} }}", condition(i), link,
                                 run_slot_guard(intact_guard(a, ret, std::format("call(c, {}, depth + 1u); if (c.pc != {}) [[unlikely]] return; [[clang::musttail]] return dispatch(c, 0u, depth);", pc(t), pc(ret)))),
                                 call_to(t, ret)));
            else
                line(std::format("{{ const bool t = {}; {} if (t) {{ {} {} }} }}", condition(i), link, slot, call_to(t, ret)));
            return;
        default:
            break;
        }
        switch (flow(i.op)) {
        case Flow::Branch:
            if (slot_epoch) {
                const std::string gt = intact_guard(a, t, epoch_exit(pc(t), t <= a ? "true" : ""));
                const std::string gf = intact_guard(a, ret, epoch_exit(pc(ret), ""));
                std::string on_change;
                if (!gt.empty() && !gf.empty()) on_change = std::format("if (t) {{ {} }} else {{ {} }}", gt, gf);
                else if (!gt.empty()) on_change = std::format("if (t) {{ {} }}", gt);
                else if (!gf.empty()) on_change = std::format("if (!t) {{ {} }}", gf);
                line(std::format("{{ const bool t = {}; {} if (t) {{ {} }} }}", condition(i), run_slot_guard(on_change), jump(t, a)));
            } else {
                line(std::format("{{ const bool t = {}; {} if (t) {{ {} }} }}", condition(i), slot, jump(t, a)));
            }
            break;
        case Flow::BranchLikely:
            if (slot_epoch)
                line(std::format("if ({}) {{ {} {} }}", condition(i), run_slot_guard(intact_guard(a, t, epoch_exit(pc(t), t <= a ? "true" : ""))), jump(t, a)));
            else
                line(std::format("if ({}) {{ {} {} }}", condition(i), slot, jump(t, a)));
            break;
        case Flow::Jump:
            if (slot_epoch)
                line(std::format("{{ {} {} }}", run_slot_guard(intact_guard(a, t, epoch_exit(pc(t), t <= a ? "true" : ""))), jump(t, a)));
            else
                line(std::format("{{ {} {} }}", slot, jump(t, a)));
            break;
        case Flow::JumpRegister:
            if (i.rs() == 31) {
                line(std::format("{{ const std::uint32_t t = {}; {} c.pc = t; return; }}", w(31), slot));
            } else {
                if (live_window()) {
                    if (slot_epoch) slot = run_slot_guard(intact_guard(a, std::nullopt, epoch_exit("t", std::format("t <= {}", pc(a)))));
                    slot += live_jr_check("t", a);
                }
                line(std::format("{{ const std::uint32_t t = {}; {} c.pc = t; if (t - {} < {}u) {{ entry = {}[(t - {}) >> 2]; if (entry) goto dispatch_entry; }} [[clang::musttail]] return dispatch(c, 0u, depth); }}",
                                 w(i.rs()), slot, pc(base_), layout_.size(), table_name(layout_.unit_of(base_)), pc(base_)));
            }
            break;
        case Flow::CallRegister: {
            const std::string set = i.rd() ? std::format("c.r[{}].sd[0] = static_cast<std::int32_t>({});", i.rd(), pc(ret)) : "";
            const std::string ret_guard = (slot_epoch || check_hard_ret(ret))
                ? intact_guard(a, ret, "[[clang::musttail]] return dispatch(c, 0u, depth);") : "";
            if (!ret_guard.empty())
                line(std::format("{{ const std::uint32_t t = {}; {} const std::uint64_t e = *g_live_soft_epoch; {} c.pc = t; call(c, t, depth + 1u); "
                                 "if (c.pc != {}) [[unlikely]] return; if (*g_live_soft_epoch != e) [[unlikely]] {{ {} }} }}",
                                 w(i.rs()), set, slot, pc(ret), ret_guard));
            else
                line(std::format("{{ const std::uint32_t t = {}; {} {} c.pc = t; call(c, t, depth + 1u); if (c.pc != {}) [[unlikely]] return; }}",
                                 w(i.rs()), set, slot, pc(ret)));
            break;
        }
        default:
            throw std::runtime_error("unexpected control flow");
        }
    }

    void set_d(std::uint32_t r, const std::string &value) {
        if (r) line(std::format("c.r[{}].d[0] = {};", r, value));
    }

    void set_w(std::uint32_t r, const std::string &value) {
        if (r) line(std::format("set32(c.r[{}], {});", r, value));
    }

    void mmi3(const char *op, const Insn &i) {
        if (i.rd()) line(std::format("mmi::{}({}, {}, {});", op, reg(i.rd()), reg(i.rs()), reg(i.rt())));
    }

    void mmi2(const char *op, const Insn &i) {
        if (i.rd()) line(std::format("mmi::{}({}, {});", op, reg(i.rd()), reg(i.rt())));
    }

    std::string dest_reg(const Insn &i) { return i.rd() ? reg(i.rd()) : "scratch"; }

    // True when nothing can see the MAC register and the low status bits that this instruction of the first vector unit
    // sets: on the straight line after it, inside this unit, another instruction sets them again before anything that
    // could read them (recomp::vu0_flags_dead). The line ends at everything the code can be entered at or leaves through,
    // at a probe and at a switched instruction. Only write_unit asks, for an instruction it writes in its place: a delay
    // slot keeps its flags, the branch it belongs to comes between it and whatever follows.
    bool vu0_flags_unseen(const Insn &i) {
        if (vu0_old_ || vu0_flag_effect(i) != Vu0Flags::Sets) return false;
        return vu0_flags_dead(i.pc, [&](std::uint32_t a, Insn &next) {
            // An inline guard can leave through the dispatcher before the instruction that sets the flags again.
            if (!in_unit(a) || !p_.is_code(a) || labels_.count(a) || p_.inline_guards.count(a) || options_.probes.count(a) || options_.toggles.count(a))
                return false;
            next = at(a);
            return flow(next.op) == Flow::None;
        });
    }

    // "Known flushed" (recomp::vu0_known_flushed, vu.hpp fl<K>): the lanes `lanes` (dest bits, x = 8) of vf[reg] (reg 32:
    // ACC), as the instruction at `pc` reads them, are results of the unit's own arithmetic. The straight line ends, here,
    // at anything the code can be entered at (a label, a probe, a switched instruction), at the start of the unit, and at
    // a branch, jump or call or the delay slot of one. PS2_VU0_KNOWN=0 in the environment writes every call without it.
    bool vu0_known_flushed(std::uint32_t pc, unsigned reg, unsigned lanes) const {
        if (vu0_old_ || known_off_) return false;
        return recomp::vu0_known_flushed(pc, reg, lanes, [&](std::uint32_t a, Insn &prev) {
            if (labels_.count(a) || options_.probes.count(a) || options_.toggles.count(a)) return false;
            if (a < base_ + 8u || !in_unit(a - 4u) || !p_.is_code(a - 4u) || !p_.is_code(a - 8u)) return false;
            prev = at(a - 4u);
            if (flow(prev.op) != Flow::None || flow(at(a - 8u).op) != Flow::None) return false;  // a jump, or the delay slot of one
            return !options_.probes.count(a - 4u) && !options_.toggles.count(a - 4u);
        });
    }
    // The K arguments for a call: "<F, KS, KT, KA>" when any is known, else "" (the call stays as it was).
    std::string known_args(const char *name, const Insn &i, bool flagged, unsigned fs, unsigned fs_lanes, int ft, unsigned ft_lanes, unsigned acc_lanes) const {
        const bool ks = vu0_known_flushed(i.pc, fs, fs_lanes), kt = ft >= 0 && vu0_known_flushed(i.pc, static_cast<unsigned>(ft), ft_lanes),
                   ka = acc_lanes && vu0_known_flushed(i.pc, 32u, acc_lanes);
        if (!ks && !kt && !ka) return "";
        (void)name;
        return std::format("<{}, {}, {}, {}>", flagged ? (flags_dead_ ? 0 : 1) : 1, ks, kt, ka);
    }

    // The name of a helper of the first vector unit (runtime/include/ps2/vu.hpp). The four-lane forms end in 4; the ones
    // that set flags take whether the flags are wanted as a template argument. PS2_VU0_HELPERS=old in the environment
    // writes the calls of the one-lane helpers as before (to compare the two, or to rule the new ones out).
    std::string vu_name(const char *op, bool sets_flags = true) const {
        if (vu0_old_) return op;
        const std::string_view o = op;
        const std::string name = o == "mr32" ? "mr32_4" : std::string(o) + "4";
        return sets_flags ? name + (flags_dead_ ? "<0>" : "<1>") : name;
    }
    static bool vu_sets_flags(const char *op) {
        const std::string_view o = op;
        return !o.starts_with("max") && !o.starts_with("mini");
    }

    // The name with its K arguments (known_args) for a flag-setting four-lane helper; reads_acc: madd/msub forms.
    std::string vu_name_k(const char *op, const Insn &i, int ft, unsigned ft_lanes) const {
        if (vu0_old_ || !vu_sets_flags(op)) return vu_name(op, vu_sets_flags(op));
        const std::string_view o = op;
        const bool reads_acc = o.starts_with("madd") || o.starts_with("msub");
        const std::string k = known_args(op, i, true, i.fs(), i.dest(), ft, ft_lanes, reads_acc ? i.dest() : 0u);
        if (k.empty()) return vu_name(op, true);
        return std::string(o) + "4" + k;
    }
    static unsigned bc_lane(const Insn &i) { return 8u >> i.bc(); }
    bool bc_of_vf(const std::string &t, const Insn &i) { return t == bcv(i); }

    void vec(const char *op, const Insn &i) {
        line(std::format("vu::{}(c.vu0, {}u, {}u, {}u, {}u);", vu_name_k(op, i, static_cast<int>(i.ft()), i.dest()), i.dest(), i.fd(), i.fs(), i.ft()));
    }

    void vecbc(const char *op, const Insn &i, const std::string &t) {
        const bool lane = bc_of_vf(t, i);
        line(std::format("vu::{}(c.vu0, {}u, {}u, {}u, {});", vu_name_k(op, i, lane ? static_cast<int>(i.ft()) : -1, lane ? bc_lane(i) : 0u), i.dest(), i.fd(), i.fs(), t));
    }

    void vacc(const char *op, const Insn &i) {
        line(std::format("vu::{}(c.vu0, {}u, {}u, {}u);", vu_name_k(op, i, static_cast<int>(i.ft()), i.dest()), i.dest(), i.fs(), i.ft()));
    }

    void vaccbc(const char *op, const Insn &i, const std::string &t) {
        const bool lane = bc_of_vf(t, i);
        line(std::format("vu::{}(c.vu0, {}u, {}u, {});", vu_name_k(op, i, lane ? static_cast<int>(i.ft()) : -1, lane ? bc_lane(i) : 0u), i.dest(), i.fs(), t));
    }

    std::string bcv(const Insn &i) { return std::format("{}.w[{}]", vf(i.ft()), i.bc()); }

    void simple(const Insn &i, bool in_slot = false) {
        const std::uint32_t rs = i.rs(), rt = i.rt(), rd = i.rd(), sa = i.sa();
        const std::uint32_t fsf = (i.word >> 21) & 3u, ftf = (i.word >> 23) & 3u;
        if (live_window() && sees_time(i)) flush();
        switch (i.op) {
        case Sll: if (i.word) set_w(rd, std::format("{} << {}", w(rt), sa)); break;
        case Srl: set_w(rd, std::format("{} >> {}", w(rt), sa)); break;
        case Sra: set_w(rd, std::format("static_cast<std::uint32_t>(static_cast<std::int32_t>({}) >> {})", w(rt), sa)); break;
        case Sllv: set_w(rd, std::format("{} << ({} & 31u)", w(rt), w(rs))); break;
        case Srlv: set_w(rd, std::format("{} >> ({} & 31u)", w(rt), w(rs))); break;
        case Srav: set_w(rd, std::format("static_cast<std::uint32_t>(static_cast<std::int32_t>({}) >> ({} & 31u))", w(rt), w(rs))); break;
        case Movz: if (rd) line(std::format("if ({} == 0) c.r[{}].d[0] = {};", d(rt), rd, d(rs))); break;
        case Movn: if (rd) line(std::format("if ({} != 0) c.r[{}].d[0] = {};", d(rt), rd, d(rs))); break;
        case Syscall:
            flush();
            if (live_window())
                line(std::format("{{ const std::uint64_t e = *g_live_soft_epoch; c.pc = {0}; syscall(c, {1}); if (c.pc != {0}) return; "
                                 "if (*g_live_soft_epoch != e) [[unlikely]] {{ --c.budget; [[clang::musttail]] return dispatch(c, 0u, depth); }} }}",
                                 pc(i.pc + 4), pc(i.pc)));
            else
                line(std::format("c.pc = {}; syscall(c, {}); if (c.pc != {}) return;", pc(i.pc + 4), pc(i.pc), pc(i.pc + 4)));
            break;
        case Break:
            if (in_slot) {
                line(std::format("breakpoint(c, {});", pc(i.pc)));
                break;
            }
            // breakpoint() leaves c.pc at the break when memory holds another instruction there by now. The interpreter goes on from it and
            // charges this block's instructions so far; one more, given back here, because it looks for translated code again at the next
            // branch only when it takes over a block that has begun (interp.hpp, interpret_from).
            line(std::format("c.pc = {0}; breakpoint(c, {1}); if (c.pc != {0}) [[unlikely]] {{ ++c.budget; [[clang::musttail]] return dispatch(c, {2}u, depth); }}",
                             pc(i.pc + 4), pc(i.pc), ((pending_ + 1u) << 2) | 1u));
            break;
        case Sync: case Cache: case Pref: break;
        case Mfhi: set_d(rd, "c.hi.d[0]"); break;
        case Mflo: set_d(rd, "c.lo.d[0]"); break;
        case Mfhi1: set_d(rd, "c.hi.d[1]"); break;
        case Mflo1: set_d(rd, "c.lo.d[1]"); break;
        case Mthi: line("c.hi.d[0] = " + d(rs) + ";"); break;
        case Mtlo: line("c.lo.d[0] = " + d(rs) + ";"); break;
        case Mthi1: line("c.hi.d[1] = " + d(rs) + ";"); break;
        case Mtlo1: line("c.lo.d[1] = " + d(rs) + ";"); break;
        case Dsllv: set_d(rd, std::format("{} << ({} & 63u)", d(rt), w(rs))); break;
        case Dsrlv: set_d(rd, std::format("{} >> ({} & 63u)", d(rt), w(rs))); break;
        case Dsrav: set_d(rd, std::format("static_cast<std::uint64_t>({} >> ({} & 63u))", sd(rt), w(rs))); break;
        case Mult: case Multu: case Mult1: case Multu1: case Madd: case Maddu: case Madd1: case Maddu1: {
            const bool one = i.op == Mult1 || i.op == Multu1 || i.op == Madd1 || i.op == Maddu1;
            const char *fn = (i.op == Mult || i.op == Mult1) ? "mult" : (i.op == Multu || i.op == Multu1) ? "multu"
                           : (i.op == Madd || i.op == Madd1) ? "madd" : "maddu";
            line(std::format("mmi::{}(c, {}, {}, {});", fn, one ? 1 : 0, w(rs), w(rt)));
            set_d(rd, std::format("c.lo.d[{}]", one ? 1 : 0));
            break;
        }
        case Div: line(std::format("mmi::div(c, 0, {}, {});", w(rs), w(rt))); break;
        case Divu: line(std::format("mmi::divu(c, 0, {}, {});", w(rs), w(rt))); break;
        case Div1: line(std::format("mmi::div(c, 1, {}, {});", w(rs), w(rt))); break;
        case Divu1: line(std::format("mmi::divu(c, 1, {}, {});", w(rs), w(rt))); break;
        case Add: case Addu: set_w(rd, w(rs) + " + " + w(rt)); break;
        case Sub: case Subu: set_w(rd, w(rs) + " - " + w(rt)); break;
        case And: set_d(rd, d(rs) + " & " + d(rt)); break;
        case Or: set_d(rd, d(rs) + " | " + d(rt)); break;
        case Xor: set_d(rd, d(rs) + " ^ " + d(rt)); break;
        case Nor: set_d(rd, "~(" + d(rs) + " | " + d(rt) + ")"); break;
        case Mfsa: set_d(rd, "c.sa"); break;
        case Mtsa: line(std::format("c.sa = {} & 15u;", w(rs))); break;
        case Mtsab: line(std::format("c.sa = ({} ^ {}u) & 15u;", w(rs), i.uimm())); break;
        case Mtsah: line(std::format("c.sa = (({} ^ {}u) & 7u) * 2u;", w(rs), i.uimm())); break;
        case Slt: set_d(rd, std::format("{} < {} ? 1ull : 0ull", sd(rs), sd(rt))); break;
        case Sltu: set_d(rd, std::format("{} < {} ? 1ull : 0ull", d(rs), d(rt))); break;
        case Dadd: case Daddu: set_d(rd, d(rs) + " + " + d(rt)); break;
        case Dsub: case Dsubu: set_d(rd, d(rs) + " - " + d(rt)); break;
        case Tge: line(std::format("if ({} >= {}) trap(c, {});", sd(rs), sd(rt), pc(i.pc))); break;
        case Tgeu: line(std::format("if ({} >= {}) trap(c, {});", d(rs), d(rt), pc(i.pc))); break;
        case Tlt: line(std::format("if ({} < {}) trap(c, {});", sd(rs), sd(rt), pc(i.pc))); break;
        case Tltu: line(std::format("if ({} < {}) trap(c, {});", d(rs), d(rt), pc(i.pc))); break;
        case Teq: line(std::format("if ({} == {}) trap(c, {});", d(rs), d(rt), pc(i.pc))); break;
        case Tne: line(std::format("if ({} != {}) trap(c, {});", d(rs), d(rt), pc(i.pc))); break;
        case Tgei: line(std::format("if ({} >= {}ll) trap(c, {});", sd(rs), i.simm(), pc(i.pc))); break;
        case Tgeiu: line(std::format("if ({} >= static_cast<std::uint64_t>({}ll)) trap(c, {});", d(rs), i.simm(), pc(i.pc))); break;
        case Tlti: line(std::format("if ({} < {}ll) trap(c, {});", sd(rs), i.simm(), pc(i.pc))); break;
        case Tltiu: line(std::format("if ({} < static_cast<std::uint64_t>({}ll)) trap(c, {});", d(rs), i.simm(), pc(i.pc))); break;
        case Teqi: line(std::format("if ({} == {}ll) trap(c, {});", sd(rs), i.simm(), pc(i.pc))); break;
        case Tnei: line(std::format("if ({} != {}ll) trap(c, {});", sd(rs), i.simm(), pc(i.pc))); break;
        case Dsll: set_d(rd, std::format("{} << {}", d(rt), sa)); break;
        case Dsrl: set_d(rd, std::format("{} >> {}", d(rt), sa)); break;
        case Dsra: set_d(rd, std::format("static_cast<std::uint64_t>({} >> {})", sd(rt), sa)); break;
        case Dsll32: set_d(rd, std::format("{} << {}", d(rt), sa + 32)); break;
        case Dsrl32: set_d(rd, std::format("{} >> {}", d(rt), sa + 32)); break;
        case Dsra32: set_d(rd, std::format("static_cast<std::uint64_t>({} >> {})", sd(rt), sa + 32)); break;
        case Addi: case Addiu: set_w(rt, w(rs) + imm(i)); break;
        case Slti: set_d(rt, std::format("{} < {}ll ? 1ull : 0ull", sd(rs), i.simm())); break;
        case Sltiu: set_d(rt, std::format("{} < static_cast<std::uint64_t>({}ll) ? 1ull : 0ull", d(rs), i.simm())); break;
        case Andi: set_d(rt, std::format("{} & {}", d(rs), uimm(i))); break;
        case Ori: set_d(rt, std::format("{} | {}", d(rs), uimm(i))); break;
        case Xori: set_d(rt, std::format("{} ^ {}", d(rs), uimm(i))); break;
        case Lui:
            if (!rt) break;
            if (const auto e = field(i)) line(std::format("c.r[{}].sd[0] = static_cast<std::int32_t>({} << 16);", rt, *e));
            else line(std::format("c.r[{}].sd[0] = static_cast<std::int32_t>({});", rt, hex(i.uimm() << 16)));
            break;
        case Daddi: case Daddiu:
            if (const auto e = field(i)) set_d(rt, std::format("{} + static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<std::int16_t>({})))", d(rs), *e));
            else set_d(rt, std::format("{} + static_cast<std::uint64_t>({}ll)", d(rs), i.simm()));
            break;
        case Ldl: if (rt) line(std::format("ldl({}, {}{});", reg(rt), address(i), late())); break;
        case Ldr: if (rt) line(std::format("ldr({}, {}{});", reg(rt), address(i), late())); break;
        case Lwl: if (rt) line(std::format("lwl({}, {}{});", reg(rt), address(i), late())); break;
        case Lwr: if (rt) line(std::format("lwr({}, {}{});", reg(rt), address(i), late())); break;
        case Sdl: case Sdr: case Swl: case Swr:
        case Sb: case Sh: case Sw: case Sd: case Swc1: {
            const std::string guard = (!in_slot && live_window())
                ? intact_guard(i.pc, i.pc + 4, epoch_exit(pc(i.pc + 4), "", pending_ + 1u)) : "";
            if (!guard.empty()) {
                line(std::format("if ({}) [[unlikely]] {{ {} }}", store_epoch_expr(i), guard));
            } else if (live_window() && pending_) {
                line("(void)" + store_epoch_expr(i) + ";");
            } else {
                switch (i.op) {
                case Sdl: line(std::format("sdl({}, {});", reg(rt), address(i))); break;
                case Sdr: line(std::format("sdr({}, {});", reg(rt), address(i))); break;
                case Swl: line(std::format("swl({}, {});", reg(rt), address(i))); break;
                case Swr: line(std::format("swr({}, {});", reg(rt), address(i))); break;
                case Sb: line(std::format("st8({}, static_cast<std::uint8_t>({}));", address(i), w(rt))); break;
                case Sh: line(std::format("st16({}, static_cast<std::uint16_t>({}));", address(i), w(rt))); break;
                case Sw: line(std::format("st32({}, {});", address(i), w(rt))); break;
                case Sd: line(std::format("st64({}, {});", address(i), d(rt))); break;
                case Swc1: line(std::format("st32({}, {});", address(i), f(i.ft()))); break;
                default: break;
                }
            }
            break;
        }
        case Lq:
            if (rt) line(std::format("ld128({} & ~15u, {}{});", address(i), reg(rt), late()));
            else line(std::format("{{ Reg128 scratch; ld128({} & ~15u, scratch{}); }}", address(i), late()));
            break;
        case Sq: line(std::format("st128({} & ~15u, {}{});", address(i), reg(rt), late())); break;
        case Lb: if (rt) line(std::format("c.r[{}].sd[0] = static_cast<std::int8_t>(ld8({}{}));", rt, address(i), late())); else line(std::format("(void)ld8({}{});", address(i), late())); break;
        case Lbu: if (rt) line(std::format("c.r[{}].d[0] = ld8({}{});", rt, address(i), late())); else line(std::format("(void)ld8({}{});", address(i), late())); break;
        case Lh: if (rt) line(std::format("c.r[{}].sd[0] = static_cast<std::int16_t>(ld16({}{}));", rt, address(i), late())); else line(std::format("(void)ld16({}{});", address(i), late())); break;
        case Lhu: if (rt) line(std::format("c.r[{}].d[0] = ld16({}{});", rt, address(i), late())); else line(std::format("(void)ld16({}{});", address(i), late())); break;
        case Lw: if (rt) line(std::format("set32(c.r[{}], ld32({}{}));", rt, address(i), late())); else line(std::format("(void)ld32({}{});", address(i), late())); break;
        case Lwu: if (rt) line(std::format("c.r[{}].d[0] = ld32({}{});", rt, address(i), late())); else line(std::format("(void)ld32({}{});", address(i), late())); break;
        case Ld: if (rt) line(std::format("c.r[{}].d[0] = ld64({}{});", rt, address(i), late())); else line(std::format("(void)ld64({}{});", address(i), late())); break;
        case Lwc1: line(std::format("{} = ld32({}{});", f(i.ft()), address(i), late())); break;
        case Lqc2:
            if (i.ft()) line(std::format("ld128({} & ~15u, {}{});", address(i), vf(i.ft()), late()));
            else line(std::format("{{ Reg128 scratch; ld128({} & ~15u, scratch{}); }}", address(i), late()));
            break;
        case Sqc2: line(std::format("st128({} & ~15u, {}{});", address(i), vf(i.ft()), late())); break;

        case Plzcw: if (rd) line(std::format("mmi::plzcw({}, {});", reg(rd), reg(rs))); break;
        case Pmfhl: if (rd) line(std::format("mmi::pmfhl(c, {}, {}u);", reg(rd), sa)); break;
        case Pmthl: line(std::format("mmi::pmthl(c, {});", reg(rs))); break;
        case Psllh: if (rd) line(std::format("mmi::psllh({}, {}, {}u);", reg(rd), reg(rt), sa)); break;
        case Psrlh: if (rd) line(std::format("mmi::psrlh({}, {}, {}u);", reg(rd), reg(rt), sa)); break;
        case Psrah: if (rd) line(std::format("mmi::psrah({}, {}, {}u);", reg(rd), reg(rt), sa)); break;
        case Psllw: if (rd) line(std::format("mmi::psllw({}, {}, {}u);", reg(rd), reg(rt), sa)); break;
        case Psrlw: if (rd) line(std::format("mmi::psrlw({}, {}, {}u);", reg(rd), reg(rt), sa)); break;
        case Psraw: if (rd) line(std::format("mmi::psraw({}, {}, {}u);", reg(rd), reg(rt), sa)); break;
        case Paddw: mmi3("paddw", i); break;
        case Psubw: mmi3("psubw", i); break;
        case Pcgtw: mmi3("pcgtw", i); break;
        case Pmaxw: mmi3("pmaxw", i); break;
        case Paddh: mmi3("paddh", i); break;
        case Psubh: mmi3("psubh", i); break;
        case Pcgth: mmi3("pcgth", i); break;
        case Pmaxh: mmi3("pmaxh", i); break;
        case Paddb: mmi3("paddb", i); break;
        case Psubb: mmi3("psubb", i); break;
        case Pcgtb: mmi3("pcgtb", i); break;
        case Paddsw: mmi3("paddsw", i); break;
        case Psubsw: mmi3("psubsw", i); break;
        case Pextlw: mmi3("pextlw", i); break;
        case Ppacw: mmi3("ppacw", i); break;
        case Paddsh: mmi3("paddsh", i); break;
        case Psubsh: mmi3("psubsh", i); break;
        case Pextlh: mmi3("pextlh", i); break;
        case Ppach: mmi3("ppach", i); break;
        case Paddsb: mmi3("paddsb", i); break;
        case Psubsb: mmi3("psubsb", i); break;
        case Pextlb: mmi3("pextlb", i); break;
        case Ppacb: mmi3("ppacb", i); break;
        case Pext5: mmi2("pext5", i); break;
        case Ppac5: mmi2("ppac5", i); break;
        case Pabsw: mmi2("pabsw", i); break;
        case Pceqw: mmi3("pceqw", i); break;
        case Pminw: mmi3("pminw", i); break;
        case Padsbh: mmi3("padsbh", i); break;
        case Pabsh: mmi2("pabsh", i); break;
        case Pceqh: mmi3("pceqh", i); break;
        case Pminh: mmi3("pminh", i); break;
        case Pceqb: mmi3("pceqb", i); break;
        case Padduw: mmi3("padduw", i); break;
        case Psubuw: mmi3("psubuw", i); break;
        case Pextuw: mmi3("pextuw", i); break;
        case Padduh: mmi3("padduh", i); break;
        case Psubuh: mmi3("psubuh", i); break;
        case Pextuh: mmi3("pextuh", i); break;
        case Paddub: mmi3("paddub", i); break;
        case Psubub: mmi3("psubub", i); break;
        case Pextub: mmi3("pextub", i); break;
        case Qfsrv: if (rd) line(std::format("mmi::qfsrv({}, {}, {}, c.sa);", reg(rd), reg(rs), reg(rt))); break;
        case Psllvw: mmi3("psllvw", i); break;
        case Psrlvw: mmi3("psrlvw", i); break;
        case Psravw: mmi3("psravw", i); break;
        case Pmaddw: case Pmsubw:
            line(std::format("{{ Reg128 scratch; mmi::pmaddw(c, {}, {}, {}, {}); }}", dest_reg(i), reg(rs), reg(rt), i.op == Pmsubw ? "true" : "false"));
            break;
        case Pmadduw: line(std::format("{{ Reg128 scratch; mmi::pmadduw(c, {}, {}, {}); }}", dest_reg(i), reg(rs), reg(rt))); break;
        case Pmultw: line(std::format("{{ Reg128 scratch; mmi::pmultw(c, {}, {}, {}); }}", dest_reg(i), reg(rs), reg(rt))); break;
        case Pmultuw: line(std::format("{{ Reg128 scratch; mmi::pmultuw(c, {}, {}, {}); }}", dest_reg(i), reg(rs), reg(rt))); break;
        case Pmulth: case Pmaddh: case Pmsubh:
            line(std::format("{{ Reg128 scratch; mmi::pmulth(c, {}, {}, {}, {}); }}", dest_reg(i), reg(rs), reg(rt), i.op == Pmulth ? 0 : i.op == Pmaddh ? 1 : 2));
            break;
        case Phmadh: case Phmsbh:
            line(std::format("{{ Reg128 scratch; mmi::phmadh(c, {}, {}, {}, {}); }}", dest_reg(i), reg(rs), reg(rt), i.op == Phmsbh ? "true" : "false"));
            break;
        case Pdivw: line(std::format("mmi::pdivw(c, {}, {});", reg(rs), reg(rt))); break;
        case Pdivuw: line(std::format("mmi::pdivuw(c, {}, {});", reg(rs), reg(rt))); break;
        case Pdivbw: line(std::format("mmi::pdivbw(c, {}, {});", reg(rs), reg(rt))); break;
        case Pmfhi: if (rd) line(std::format("{} = c.hi;", reg(rd))); break;
        case Pmflo: if (rd) line(std::format("{} = c.lo;", reg(rd))); break;
        case Pmthi: line(std::format("c.hi = {};", reg(rs))); break;
        case Pmtlo: line(std::format("c.lo = {};", reg(rs))); break;
        case Pinth: mmi3("pinth", i); break;
        case Pinteh: mmi3("pinteh", i); break;
        case Pcpyld: mmi3("pcpyld", i); break;
        case Pcpyud: mmi3("pcpyud", i); break;
        case Pand: mmi3("pand", i); break;
        case Pxor: mmi3("pxor", i); break;
        case Por: mmi3("por", i); break;
        case Pnor: mmi3("pnor", i); break;
        case Pexeh: mmi2("pexeh", i); break;
        case Prevh: mmi2("prevh", i); break;
        case Pexew: mmi2("pexew", i); break;
        case Prot3w: mmi2("prot3w", i); break;
        case Pexch: mmi2("pexch", i); break;
        case Pcpyh: mmi2("pcpyh", i); break;
        case Pexcw: mmi2("pexcw", i); break;

        case Mfc0:
            if (rd == 25) flush();
            set_w(rt, rd == 25 ? std::format("mfperf(c, {}u)", i.word & 63u) : std::format("mfc0(c, {}u, {}u)", rd, i.word & 7u));
            break;
        case Mtc0:
            if (rd == 25) flush();
            if (!in_slot && live_window() && rd == 12) {
                const std::string guard = intact_guard(i.pc, i.pc + 4, epoch_exit(pc(i.pc + 4), "", pending_ + 1u));
                if (!guard.empty()) {
                    line(std::format("{{ const std::uint64_t e = *g_live_soft_epoch; mtc0(c, 12u, {}); "
                                     "if (*g_live_soft_epoch != e) [[unlikely]] {{ {} }} }}",
                                     w(rt), guard));
                } else {
                    line(std::format("mtc0(c, 12u, {});", w(rt)));
                }
            } else {
                line(rd == 25 ? std::format("mtperf(c, {}u, {});", i.word & 63u, w(rt)) : std::format("mtc0(c, {}u, {});", rd, w(rt)));
            }
            break;
        case Ei:
            if (!in_slot && live_window()) {
                const std::string guard = intact_guard(i.pc, i.pc + 4, epoch_exit(pc(i.pc + 4), "", pending_ + 1u));
                if (!guard.empty()) {
                    line(std::format("{{ const std::uint64_t e = *g_live_soft_epoch; set_interrupts(c, true); "
                                     "if (*g_live_soft_epoch != e) [[unlikely]] {{ {} }} }}",
                                     guard));
                } else {
                    line("set_interrupts(c, true);");
                }
            } else {
                line("set_interrupts(c, true);");
            }
            break;
        case Di: line("set_interrupts(c, false);"); break;
        case Tlbr: case Tlbwi: case Tlbwr: case Tlbp:
            line(std::format("stop(c, {}, \"{}\");", pc(i.pc), name(i.op)));
            break;

        case Mfc1: set_w(rt, f(i.fs())); break;
        case Mtc1: line(std::format("{} = {};", f(i.fs()), w(rt))); break;
        case Cfc1: set_w(rt, std::format("cfc1(c, {}u)", i.fs())); break;
        case Ctc1: line(std::format("ctc1(c, {}u, {});", i.fs(), w(rt))); break;
        case AddS: line(std::format("{} = fp::ee::add(c.fcr31, {}, {});", f(i.fd()), f(i.fs()), f(i.ft()))); break;
        case SubS: line(std::format("{} = fp::ee::sub(c.fcr31, {}, {});", f(i.fd()), f(i.fs()), f(i.ft()))); break;
        case MulS: line(std::format("{} = fp::ee::mul(c.fcr31, {}, {});", f(i.fd()), f(i.fs()), f(i.ft()))); break;
        case DivS: line(std::format("{} = fp::ee::div(c.fcr31, {}, {});", f(i.fd()), f(i.fs()), f(i.ft()))); break;
        case SqrtS: line(std::format("{} = fp::ee::sqrt(c.fcr31, {});", f(i.fd()), f(i.ft()))); break;
        case AbsS: line(std::format("{} = {} & fp::kAbs;", f(i.fd()), f(i.fs()))); break;
        case MovS: line(std::format("{} = {};", f(i.fd()), f(i.fs()))); break;
        case NegS: line(std::format("{} = {} ^ fp::kSign;", f(i.fd()), f(i.fs()))); break;
        case RsqrtS: line(std::format("{} = fp::ee::rsqrt(c.fcr31, {}, {});", f(i.fd()), f(i.fs()), f(i.ft()))); break;
        case AddaS: line(std::format("c.facc = fp::ee::add(c.fcr31, {}, {});", f(i.fs()), f(i.ft()))); break;
        case SubaS: line(std::format("c.facc = fp::ee::sub(c.fcr31, {}, {});", f(i.fs()), f(i.ft()))); break;
        case MulaS: line(std::format("c.facc = fp::ee::mul(c.fcr31, {}, {});", f(i.fs()), f(i.ft()))); break;
        case MaddS: line(std::format("{} = fp::ee::madd(c.fcr31, c.facc, {}, {});", f(i.fd()), f(i.fs()), f(i.ft()))); break;
        case MsubS: line(std::format("{} = fp::ee::msub(c.fcr31, c.facc, {}, {});", f(i.fd()), f(i.fs()), f(i.ft()))); break;
        case MaddaS: line(std::format("c.facc = fp::ee::madd(c.fcr31, c.facc, {}, {});", f(i.fs()), f(i.ft()))); break;
        case MsubaS: line(std::format("c.facc = fp::ee::msub(c.fcr31, c.facc, {}, {});", f(i.fs()), f(i.ft()))); break;
        case CvtWS: line(std::format("{} = fp::cvt_w_s({});", f(i.fd()), f(i.fs()))); break;
        case CvtSW: line(std::format("{} = fp::cvt_s_w({});", f(i.fd()), f(i.fs()))); break;
        case MaxS: line(std::format("{} = fp::max({}, {});", f(i.fd()), f(i.fs()), f(i.ft()))); break;
        case MinS: line(std::format("{} = fp::min({}, {});", f(i.fd()), f(i.fs()), f(i.ft()))); break;
        case CF: line("fpu_compare(c, false);"); break;
        case CEq: line(std::format("fpu_compare(c, fp::key({}) == fp::key({}));", f(i.fs()), f(i.ft()))); break;
        case CLt: line(std::format("fpu_compare(c, fp::key({}) < fp::key({}));", f(i.fs()), f(i.ft()))); break;
        case CLe: line(std::format("fpu_compare(c, fp::key({}) <= fp::key({}));", f(i.fs()), f(i.ft()))); break;

        case Qmfc2:
            if (i.word & 1u) line("vu0_wait(c);");
            if (rt) line(std::format("{} = {};", reg(rt), vf(i.fs())));
            break;
        case Qmtc2:
            if (i.word & 1u) line("vu0_wait(c);");
            if (i.fs()) line(std::format("qmtc2({}, {});", vf(i.fs()), reg(rt)));
            break;
        case Cfc2:
            if (i.fs() < 16) set_w(rt, vi(i.fs()));
            else set_w(rt, std::format("cfc2(c, {}u)", i.fs()));
            break;
        case Ctc2: line(std::format("ctc2(c, {}u, {});", i.fs(), w(rt))); break;
        case Vaddbc: vecbc("addbc", i, bcv(i)); break;
        case Vsubbc: vecbc("subbc", i, bcv(i)); break;
        case Vmaddbc: vecbc("maddbc", i, bcv(i)); break;
        case Vmsubbc: vecbc("msubbc", i, bcv(i)); break;
        case Vmaxbc: vecbc("maxbc", i, bcv(i)); break;
        case Vminibc: vecbc("minibc", i, bcv(i)); break;
        case Vmulbc: vecbc("mulbc", i, bcv(i)); break;
        case Vmulq: vecbc("mulbc", i, "c.vu0.q"); break;
        case Vmaxi: vecbc("maxbc", i, "c.vu0.i"); break;
        case Vmuli: vecbc("mulbc", i, "c.vu0.i"); break;
        case Vminii: vecbc("minibc", i, "c.vu0.i"); break;
        case Vaddq: vecbc("addbc", i, "c.vu0.q"); break;
        case Vmaddq: vecbc("maddbc", i, "c.vu0.q"); break;
        case Vaddi: vecbc("addbc", i, "c.vu0.i"); break;
        case Vmaddi: vecbc("maddbc", i, "c.vu0.i"); break;
        case Vsubq: vecbc("subbc", i, "c.vu0.q"); break;
        case Vmsubq: vecbc("msubbc", i, "c.vu0.q"); break;
        case Vsubi: vecbc("subbc", i, "c.vu0.i"); break;
        case Vmsubi: vecbc("msubbc", i, "c.vu0.i"); break;
        case Vadd: vec("add", i); break;
        case Vmadd: vec("madd", i); break;
        case Vmul: vec("mul", i); break;
        case Vmax: vec("max", i); break;
        case Vsub: vec("sub", i); break;
        case Vmsub: vec("msub", i); break;
        case Vmini: vec("mini", i); break;
        case Vopmsub: {
            const std::string k = vu0_old_ ? "" : known_args("opmsub", i, true, i.fs(), 14u, static_cast<int>(i.ft()), 14u, 14u);
            line(std::format("vu::{}(c.vu0, {}u, {}u, {}u);", k.empty() ? vu_name("opmsub") : "opmsub4" + k, i.fd(), i.fs(), i.ft()));
            break;
        }
        case Viadd: line(std::format("vu::set_vi(c.vu0, {}u, {} + {});", i.id(), vi(i.is()), vi(i.it()))); break;
        case Visub: line(std::format("vu::set_vi(c.vu0, {}u, {} - {});", i.id(), vi(i.is()), vi(i.it()))); break;
        case Viaddi: line(std::format("vu::set_vi(c.vu0, {}u, {} + {});", i.it(), vi(i.is()), i.imm5())); break;
        case Viand: line(std::format("vu::set_vi(c.vu0, {}u, {} & {});", i.id(), vi(i.is()), vi(i.it()))); break;
        case Vior: line(std::format("vu::set_vi(c.vu0, {}u, {} | {});", i.id(), vi(i.is()), vi(i.it()))); break;
        case Vcallms: line(std::format("vcallms(c, {}u);", i.imm15() * 8u)); break;
        case Vcallmsr: line("vcallms(c, c.vu0.cmsar0 * 8u);"); break;
        case Vaddabc: vaccbc("addabc", i, bcv(i)); break;
        case Vsubabc: vaccbc("subabc", i, bcv(i)); break;
        case Vmaddabc: vaccbc("maddabc", i, bcv(i)); break;
        case Vmsubabc: vaccbc("msubabc", i, bcv(i)); break;
        case Vmulabc: vaccbc("mulabc", i, bcv(i)); break;
        case Vmulaq: vaccbc("mulabc", i, "c.vu0.q"); break;
        case Vmulai: vaccbc("mulabc", i, "c.vu0.i"); break;
        case Vaddaq: vaccbc("addabc", i, "c.vu0.q"); break;
        case Vmaddaq: vaccbc("maddabc", i, "c.vu0.q"); break;
        case Vaddai: vaccbc("addabc", i, "c.vu0.i"); break;
        case Vmaddai: vaccbc("maddabc", i, "c.vu0.i"); break;
        case Vsubaq: vaccbc("subabc", i, "c.vu0.q"); break;
        case Vmsubaq: vaccbc("msubabc", i, "c.vu0.q"); break;
        case Vsubai: vaccbc("subabc", i, "c.vu0.i"); break;
        case Vmsubai: vaccbc("msubabc", i, "c.vu0.i"); break;
        case Vadda: vacc("adda", i); break;
        case Vmadda: vacc("madda", i); break;
        case Vmula: vacc("mula", i); break;
        case Vsuba: vacc("suba", i); break;
        case Vmsuba: vacc("msuba", i); break;
        case Vopmula: {
            std::string k = vu0_old_ ? "" : known_args("opmula", i, true, i.fs(), 14u, static_cast<int>(i.ft()), 14u, 0u);
            if (!k.empty()) k = k.substr(0, k.rfind(',')) + ">";  // opmula4 has no accumulator argument: <F, KS, KT>
            line(std::format("vu::{}(c.vu0, {}u, {}u);", k.empty() ? vu_name("opmula") : "opmula4" + k, i.fs(), i.ft()));
            break;
        }
        case Vitof0: case Vitof4: case Vitof12: case Vitof15: {
            const int frac = i.op == Vitof0 ? 0 : i.op == Vitof4 ? 4 : i.op == Vitof12 ? 12 : 15;
            line(std::format("vu::itof(c.vu0, {}u, {}u, {}u, {});", i.dest(), i.ft(), i.fs(), frac));
            break;
        }
        case Vftoi0: case Vftoi4: case Vftoi12: case Vftoi15: {
            const int frac = i.op == Vftoi0 ? 0 : i.op == Vftoi4 ? 4 : i.op == Vftoi12 ? 12 : 15;
            line(std::format("vu::{}(c.vu0, {}u, {}u, {}u, {});", vu0_old_ ? "ftoi" : "ftoi4", i.dest(), i.ft(), i.fs(), frac));
            break;
        }
        case Vabs: line(std::format("vu::{}(c.vu0, {}u, {}u, {}u);", vu_name("abs", false), i.dest(), i.ft(), i.fs())); break;
        case Vmove: line(std::format("vu::{}(c.vu0, {}u, {}u, {}u);", vu_name("move", false), i.dest(), i.ft(), i.fs())); break;
        case Vmr32: line(std::format("vu::{}(c.vu0, {}u, {}u, {}u);", vu_name("mr32", false), i.dest(), i.ft(), i.fs())); break;
        case Vclip: line(std::format("vu::clip(c.vu0, {}u, {}u);", i.fs(), i.ft())); break;
        case Vnop: case Vwaitq: break;
        case Vlqi: line(std::format("lqc2_vu(c, {}u, {}u, {}); vu::set_vi(c.vu0, {}u, {} + 1u);", i.dest(), i.ft(), vi(i.is()), i.is(), vi(i.is()))); break;
        case Vsqi: line(std::format("sqc2_vu(c, {}u, {}u, {}); vu::set_vi(c.vu0, {}u, {} + 1u);", i.dest(), i.fs(), vi(i.it()), i.it(), vi(i.it()))); break;
        case Vlqd: line(std::format("vu::set_vi(c.vu0, {}u, {} - 1u); lqc2_vu(c, {}u, {}u, {});", i.is(), vi(i.is()), i.dest(), i.ft(), vi(i.is()))); break;
        case Vsqd: line(std::format("vu::set_vi(c.vu0, {}u, {} - 1u); sqc2_vu(c, {}u, {}u, {});", i.it(), vi(i.it()), i.dest(), i.fs(), vi(i.it()))); break;
        case Vdiv: line(std::format("vu::div(c.vu0, {}.w[{}], {}.w[{}]);", vf(i.fs()), fsf, vf(i.ft()), ftf)); break;
        case Vsqrt: line(std::format("vu::sqrt(c.vu0, {}.w[{}]);", vf(i.ft()), ftf)); break;
        case Vrsqrt: line(std::format("vu::rsqrt(c.vu0, {}.w[{}], {}.w[{}]);", vf(i.fs()), fsf, vf(i.ft()), ftf)); break;
        case Vmtir: line(std::format("vu::set_vi(c.vu0, {}u, {}.w[{}]);", i.it(), vf(i.fs()), fsf)); break;
        case Vmfir: line(std::format("vu::mfir(c.vu0, {}u, {}u, {}u);", i.dest(), i.ft(), i.is())); break;
        case Vilwr:
            line(std::format("{{ std::uint16_t v; __builtin_memcpy(&v, vu0_data() + vu0_addr({}) + 4u * {}u, 2); vu::set_vi(c.vu0, {}u, v); }}",
                             vi(i.is()), std::countl_zero(i.dest() << 28), i.it()));
            break;
        case Viswr:
            line(std::format("for (int k = 0; k < 4; ++k) if (vu::lane({}u, k)) {{ const std::uint32_t v = {}; __builtin_memcpy(vu0_data() + vu0_addr({}) + 4u * k, &v, 4); }}",
                             i.dest(), vi(i.it()), vi(i.is())));
            break;
        case Vrnext:
            line(std::format("c.vu0.r = vu::rand_next(c.vu0.r); vu::apply(c.vu0, {}u, {}u, [&](int) {{ return c.vu0.r | fp::kOne; }});", i.dest(), i.ft()));
            break;
        case Vrget: line(std::format("vu::apply(c.vu0, {}u, {}u, [&](int) {{ return c.vu0.r | fp::kOne; }});", i.dest(), i.ft())); break;
        case Vrinit: line(std::format("c.vu0.r = {}.w[{}] & 0x7FFFFFu;", vf(i.fs()), fsf)); break;
        case Vrxor: line(std::format("c.vu0.r = (c.vu0.r ^ {}.w[{}]) & 0x7FFFFFu;", vf(i.fs()), fsf)); break;

        default:
            line(std::format("stop(c, {}, \"{}\"); return;", pc(i.pc), name(i.op)));
            break;
        }
    }

    const Image &image_;
    Program &p_;
    const Links *links_;
    std::string prefix_;
    bool relocatable_;
    std::uint32_t fixed_base_{};
    std::uint32_t check_count_{};
    const CodegenOptions &options_;
    Layout layout_;
    std::map<std::uint32_t, std::size_t> soft_offsets_;
    std::uint32_t block_start_{};
    std::vector<std::map<std::uint32_t, std::uint16_t>> ids_;
    std::vector<bool> has_code_;
    std::uint32_t base_{};
    std::set<std::uint32_t> labels_;
    std::map<std::uint32_t, std::uint32_t> inline_slots_;
    Slots unit_slots_;
    std::vector<std::uint32_t> unit_soft_vals_, soft_val_idx_, straight_end_;
    std::map<std::uint32_t, std::uint32_t> extra_soft_idx_;
    std::map<std::uint32_t, std::optional<std::vector<Span>>> tail_spans_;
    bool used_soft_vals_{}, used_soft_all_{}, used_hard_ok_{};
    bool flags_dead_{};  // the instruction simple() is writing sets vector-unit flags that nothing can see (vu0_flags_unseen)
    const bool vu0_old_ = [] { const char *e = std::getenv("PS2_VU0_HELPERS"); return e && std::string_view(e) == "old"; }();
    const bool known_off_ = [] { const char *e = std::getenv("PS2_VU0_KNOWN"); return e && std::string_view(e) == "0"; }();
    const bool countdown_off_ = [] { const char *e = std::getenv("PS2_EE_COUNTDOWN"); return e && std::string_view(e) == "0"; }();
    std::size_t unserved_{};  // branch targets without a label that left through the dispatcher (see unserved())
    std::set<std::uint32_t> toggles_used_;  // switched instructions written in both versions
    std::map<std::uint32_t, const char *> toggles_refused_;  // and those that keep one version somewhere: why
    std::string *capture_{};
    bool collecting_{};
    bool indirect_jump_{};
    std::set<std::uint32_t> fetched_, reached_, called_, resumes_;
    std::uint32_t pending_{};
    std::ostringstream out_;
};

}

Slots prepare_entries(const Translation &t, const CodegenOptions &options) {
    Slots slots;
    Generator(t, options).add_required_entries(&slots);
    return slots;
}

void generate(const std::vector<Translation> &translations, const CodegenOptions &options) {
    fs::create_directories(ps2::os::path(options.output));
    std::ostringstream header, table, modules, soft_cases;
    // A live library (options.live_stamp, runtime/src/ee_live.cpp) is compiled against the live variant of the runtime headers: the
    // runner's functions are reached through a table (ps2/ee_live_abi.hpp), defined once in table.cpp.
    const bool live = options.live_stamp != 0;
    header << "#pragma once\n\n" << (live ? "#define PS2_LIVE_EE 1\n" : "") << "#include \"ps2/generated.hpp\"\n\nnamespace gen {\n";
    if (live) table << "#define PS2_LIVE_EE 1\n#define PS2_LIVE_EE_DEFINE 1\n#include \"ps2/ee_live_abi.hpp\"\n";
    table << "#include \"units.hpp\"\n\nnamespace gen {\n\n";
    std::size_t written = 0, main_units = 0, module_count = 0;
    std::vector<std::string> unit_names;
    std::set<std::uint32_t> toggles_used;
    std::map<std::uint32_t, const char *> toggles_refused;
    for (const Translation &t : translations) {
        Generator generator(t, options);
        const std::vector<UnitRow> rows = generator.run();
        toggles_used.insert(generator.toggles_used().begin(), generator.toggles_used().end());
        toggles_refused.insert(generator.toggles_refused().begin(), generator.toggles_refused().end());
        written += rows.size();
        for (const UnitRow &r : rows) {
            unit_names.push_back(r.function);
            header << "void " << r.function << "(ps2::Cpu &c, std::uint32_t entry, std::uint32_t depth);\n";
            header << "extern const std::uint16_t " << r.table << "[];\n";
        }
        table << "const ps2::UnitInfo " << (t.relocatable || t.fixed_module ? t.prefix + "units" : "kUnits") << "[] = {\n";
        for (const UnitRow &r : rows)
            table << std::format("    {{{}, {}u, &{}, {}}},\n", hex(t.fixed_module ? r.base - t.fixed_base : r.base), r.size, r.function, r.table);
        table << "};\n\n";
        if (!t.relocatable && !t.fixed_module) {
            main_units = rows.size();
            continue;
        }
        if (live && !t.checks.empty())
            header << "extern const std::uint32_t " << t.prefix << "checks[];\n";
        table << "const std::uint32_t " << t.prefix << "checks[] = {";
        for (const auto &[at, value] : t.checks) table << std::format("{}, {}, ", hex(at), hex(value));
        table << "};\n\n";
        modules << std::format("    {{\"{}\", {}, {}, {}checks, {}u, {}units, {}u}},\n", t.name, hex(t.fixed_base), hex(t.size), t.prefix, t.checks.size(), t.prefix, rows.size());
        if (live && !t.soft.empty()) {
            header << "extern const std::uint32_t " << t.prefix << "soft[];\n";
            table << "const std::uint32_t " << t.prefix << "soft[] = {";
            for (const std::uint32_t word : t.soft) table << hex(word) << ", ";
            table << "};\n\n";
            soft_cases << std::format("    case {}u: *count = {}u; return gen::{}soft;\n", module_count, t.soft.size(), t.prefix);
        }
        ++module_count;
    }
    header << "}\n";
    if (module_count) table << "const ps2::ModuleInfo kModules[] = {\n" << modules.str() << "};\n\n";
    if (live) {
        table << "}\n\n";
        table << "#if defined(_WIN32)\n#define PS2_LIVE_EXPORT extern \"C\" __declspec(dllexport)\n#else\n"
                 "#define PS2_LIVE_EXPORT extern \"C\" __attribute__((visibility(\"default\")))\n#endif\n\n";
        table << std::format("PS2_LIVE_EXPORT std::uint64_t ps2_ee_live_stamp() {{ return 0x{:016X}ull; }}\n\n", options.live_stamp);
        table << "PS2_LIVE_EXPORT const ps2::ModuleInfo *ps2_ee_live_init(const ps2::EeLiveHost *host, std::uint32_t *count) {\n"
                 "    *count = 0;\n"
                 "    if (host->layout != (static_cast<std::uint64_t>(sizeof(ps2::Cpu)) | (static_cast<std::uint64_t>(sizeof(ps2::EeLiveHost)) << 32))) return nullptr;\n"
                 "    if (!host->soft_epoch) return nullptr;\n"
                 "    ps2::g_ee_host = host;\n"
                 "    ps2::g_live_ram = host->ram;\n"
                 "    ps2::g_live_spr = host->spr;\n"
                 "    ps2::g_live_soft_epoch = host->soft_epoch;\n"
                 "    ps2::g_watch_on = host->watch_on;\n"
                 "    ps2::g_watch_base = host->watch_base;\n"
                 "    ps2::g_watch_end = host->watch_end;\n"
                 "    ps2::g_live_store_end = host->watch_on ? 0u : ps2::kRamSize;\n";
        table << "    *count = " << module_count << "u;\n    return gen::kModules;\n}\n\n";
        table << "PS2_LIVE_EXPORT const std::uint32_t *ps2_ee_live_soft(std::uint32_t module, std::uint32_t *count) {\n    *count = 0;\n    switch (module) {\n"
              << soft_cases.str() << "    default: break;\n    }\n    return nullptr;\n}\n";
    } else {
        table << "}\n\nvoid register_generated_code() { ps2::register_units(gen::kUnits, " << main_units << "u);";
        if (module_count) table << " ps2::register_modules(gen::kModules, " << module_count << "u);";
        table << " }\n";
    }
    write_if_changed(ps2::os::path(options.output) / "units.hpp", header.str());
    write_if_changed(ps2::os::path(options.output) / "table.cpp", table.str());
    // Units of an earlier translation that this one no longer has (a module
    // regrouped under a new name, a smaller image) would still be built.
    std::set<std::string> kept;
    for (const std::string &name : unit_names) kept.insert(name + ".cpp");
    static const std::regex unit_file("(m_.*_)?unit_[0-9A-F]{4}\\.cpp");
    for (const auto &entry : fs::directory_iterator(ps2::os::path(options.output))) {
        const std::string file = entry.path().filename().string();
        if (std::regex_match(file, unit_file) && !kept.contains(file)) fs::remove(entry.path());
    }
    // A switched instruction that did not get both its versions is named: the patch it belongs to works only in part.
    for (const auto &[a, toggle] : options.toggles)
        if (!toggles_used.count(a)) toggles_refused.emplace(a, "it is not in the translated code (data, or code that was not found)");
    std::string summary;
    if (!options.toggles.empty())
        summary = std::format(", {} of {} switched instructions in both versions", options.toggles.size() - toggles_refused.size(), options.toggles.size());
    if (!options.quiet) {
        for (const auto &[a, reason] : toggles_refused)
            std::fprintf(stderr, "eerecomp: switched instruction at 0x%08X not used: %s\n", a, reason);
        std::printf("%zu units written to %s%s\n", written, options.output.c_str(), summary.c_str());
    }
}

}

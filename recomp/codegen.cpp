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
    std::vector<std::string> callees;  // direct calls: the functions of this unit that other units call by name
};

constexpr unsigned kMaxNesting = 8;

class Generator {
public:
    Generator(const Translation &t, const CodegenOptions &options)
        : image_(*t.image), p_(*t.program), links_(t.links), prefix_(t.prefix), relocatable_(t.relocatable), options_(options),
          layout_(*t.program, options.unit_bits) {}

    std::vector<UnitRow> run() {
        add_required_entries();
        assign_ids();
        if (direct_) find_callees();
        std::vector<UnitRow> rows;
        for (std::uint32_t u = 0; u < layout_.count(); ++u)
            if (has_code_[u]) {
                write_unit(u);
                UnitRow row{layout_.base_of(u), layout_.size(), unit_name(u), table_name(u), {}};
                for (const std::uint32_t a : callees_)
                    if (layout_.unit_of(a) == u) row.callees.push_back(fn_name(a));
                rows.push_back(std::move(row));
            }
        if (unserved_ && !options_.quiet)
            std::fprintf(stderr, "eerecomp: note: %zu branch targets of %s had no label in their unit and leave through the dispatcher\n", unserved_,
                         prefix_.empty() ? "the program" : prefix_.c_str());
        return rows;
    }

private:
    std::string unit_name(std::uint32_t u) const { return std::format("{}unit_{:04X}", prefix_, u); }
    std::string fn_name(std::uint32_t a) const { return std::format("{}f_{:08X}", prefix_, a); }

    // Direct calls (default; PS2_RECOMP_NO_DIRECT=1 writes the old layout): a unit is cut into C++ functions, one starting at every
    // address a jal (or bltzal/bgezal) goes to, so such a call is a plain `bl` to its function instead of a call of the unit with an
    // entry number that one shared jump table turns into a goto. A goto that would cross into another function becomes a tail call to
    // a function starting at its target (find_starts). Other entries (return addresses, jump targets of other units, the runner's
    // dispatch) still go through the unit function, which passes them on to the function holding them; that function's own
    // `switch (entry)` sits behind a test that a direct call (entry 0) does not take.
    void find_callees() {
        for (std::uint32_t a = p_.base; a < p_.end; a += 4) {
            if (!p_.is_code(a) || dynamic_jump(a)) continue;
            const Insn i = at(a);
            if (i.op != Jal && i.op != Bltzal && i.op != Bgezal && i.op != Bltzall && i.op != Bgezall) continue;
            const std::uint32_t t = i.branch_target_of();
            if (p_.is_code(t) && ids_[layout_.unit_of(t)].count(t)) callees_.insert(t);
        }
    }

    std::uint32_t start_of(std::uint32_t a) const { return *(std::upper_bound(starts_.begin(), starts_.end(), a) - 1); }
    bool is_start(std::uint32_t a) const { return std::binary_search(starts_.begin(), starts_.end(), a); }

    // A goto from the instruction being written (cur_) to the label t of this unit, or the tail call that replaces it.
    std::string go_to(std::uint32_t t) {
        if (!direct_) return "goto " + label(t) + ";";
        if (dry_) edges_.emplace_back(cur_, t);
        if (dry_ || start_of(t) == start_of(cur_)) return "goto " + label(t) + ";";
        if (!is_start(t)) throw std::runtime_error(std::format("direct calls: {:08X} is not the start of a function", t));
        return std::format("{}[[clang::musttail]] return {}(c, 0u, depth);", rebase(), fn_name(t));
    }

    std::string to_entry_dispatch() const {
        return direct_ ? std::format("{}[[clang::musttail]] return {}(c, entry, depth);", rebase(), unit_name(layout_.unit_of(base_))) : "goto dispatch_entry;";
    }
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

    void add_required_entries() {
        for (std::uint32_t a = p_.base; a < p_.end; a += 4) {
            if (!p_.is_code(a)) continue;
            const Insn i = at(a);
            const Flow fl = flow(i.op);
            if ((fl == Flow::Branch || fl == Flow::BranchLikely || fl == Flow::Jump || i.op == Jal) && !dynamic_jump(a)) {
                const std::uint32_t t = i.branch_target_of();
                if (p_.is_code(t) && layout_.unit_of(t) != layout_.unit_of(a)) p_.entries.insert(t);
            }
            const std::uint32_t next = a + 4;
            if (layout_.unit_of(next) != layout_.unit_of(a) && p_.is_code(next)) p_.entries.insert(next);
            if (has_delay_slot(i.op) && layout_.unit_of(a + 8) != layout_.unit_of(a) && p_.is_code(a + 8))
                p_.entries.insert(a + 8);
            if (has_delay_slot(i.op) && p_.is_code(a + 4) && complex_slot(at(a + 4))) {
                reach_of(i);
                for (const std::uint32_t t : reached_)
                    if (p_.is_code(t) && layout_.unit_of(t) != layout_.unit_of(a)) p_.entries.insert(t);
                for (const std::uint32_t t : called_)
                    if (p_.is_code(t)) p_.entries.insert(t);
                for (const std::uint32_t t : resumes_)
                    if (p_.is_code(t)) p_.entries.insert(t);
            }
        }
    }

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

    void write_unit(std::uint32_t u) {
        base_ = layout_.base_of(u);
        labels_.clear();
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
                for (const std::uint32_t t : reached_)
                    if (in_unit(t) && p_.is_code(t)) labels_.insert(t);
            }
            if (has_delay_slot(i.op) && labels_.count(a + 4) && in_unit(a + 8)) labels_.insert(a + 8);
        }
        label_after_slots();

        out_.str({});
        out_ << "#include \"units.hpp\"\n\nnamespace gen {\n\nusing namespace ps2;\n\n";
        out_ << "const std::uint16_t " << table_name(u) << "[" << (layout_.size() / 4) << "] = {";
        std::vector<std::uint16_t> dense(layout_.size() / 4, 0);
        for (const auto &[a, id] : ids_[u]) dense[(a - base_) >> 2] = id;
        for (std::size_t k = 0; k < dense.size(); ++k) out_ << (k % 32 ? " " : "\n    ") << dense[k] << ",";
        out_ << "\n};\n\n";
        if (!direct_) {
            out_ << "void " << unit_name(u) << "(Cpu &c, std::uint32_t entry, std::uint32_t depth) {\n";
            if (relocatable_) out_ << "    [[maybe_unused]] const std::uint32_t B = c.base;\n";
            out_ << "dispatch_entry:\n    switch (entry) {\n";
            for (const auto &[a, id] : ids_[u]) out_ << "    case " << id << "u: goto " << label(a) << ";\n";
            out_ << "    default: bad_entry(c, " << pc(base_) << "); return;\n    }\n";
            write_body(end);
            out_ << "}\n\n}\n";
        } else {
            find_starts(end);
            for (const std::uint32_t s : starts_)
                if (!callees_.count(s)) out_ << "static void " << fn_name(s) << "(Cpu &c, std::uint32_t entry, std::uint32_t depth);\n";
            out_ << "\nvoid " << unit_name(u) << "(Cpu &c, std::uint32_t entry, std::uint32_t depth) {\n";
            out_ << "    switch (entry) {\n";
            for (const auto &[a, id] : ids_[u])
                out_ << "    case " << id << "u: [[clang::musttail]] return " << fn_name(start_of(a)) << "(c, " << (is_start(a) ? 0u : id) << "u, depth);\n";
            out_ << "    default: bad_entry(c, " << pc(base_) << "); return;\n    }\n}\n";
            write_body(end);
            out_ << "}\n\n}\n";
        }
        write_if_changed(ps2::os::path(options_.output) / std::format("{}.cpp", unit_name(u)), out_.str());
    }

    // The function starts of this unit (direct calls): the first instruction, every callee, and then, until nothing changes, every
    // label that a goto from another function would reach (a dry run of write_body collects the gotos).
    void find_starts(std::uint32_t end) {
        starts_.clear();
        for (std::uint32_t a = base_; a < end; a += 4)
            if (p_.is_code(a) && (starts_.empty() || callees_.count(a))) starts_.push_back(a);
        for (const std::uint32_t s : starts_) labels_.insert(s);
        edges_.clear();
        std::ostringstream real;
        real.swap(out_);
        dry_ = true;
        write_body(end);
        dry_ = false;
        real.swap(out_);
        for (bool added = true; added;) {
            added = false;
            for (const auto &[from, to] : edges_)
                if (start_of(from) != start_of(to) && !is_start(to)) {
                    starts_.insert(std::upper_bound(starts_.begin(), starts_.end(), to), to);
                    added = true;
                }
        }
    }

    void open_function(std::uint32_t s, std::uint32_t end) {
        out_ << "\n" << (callees_.count(s) ? "" : "static ") << "void " << fn_name(s) << "(Cpu &c, [[maybe_unused]] std::uint32_t entry, std::uint32_t depth) {\n";
        if (relocatable_) out_ << "    [[maybe_unused]] const std::uint32_t B = c.base;\n";
        const auto next = std::upper_bound(starts_.begin(), starts_.end(), s);
        const std::uint32_t stop = next == starts_.end() ? end : *next;
        std::string cases;
        for (const auto &[a, id] : ids_[layout_.unit_of(base_)])
            if (a > s && a < stop) cases += std::format("    case {}u: goto {};\n", id, label(a));
        if (!cases.empty()) out_ << "    if (entry) [[unlikely]] switch (entry) {\n" << cases << "    default: bad_entry(c, " << pc(s) << "); return;\n    }\n";
    }

    void write_body(std::uint32_t end) {
        pending_ = 0;
        bool falls = false, skip = false, open = false;
        for (std::uint32_t a = base_; a < end; a += 4) {
            cur_ = a;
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
            if (direct_ && !dry_ && is_start(a)) {
                flush();
                if (open) {
                    if (falls) line(std::format("{}[[clang::musttail]] return {}(c, 0u, depth);", rebase(), fn_name(a)));
                    out_ << "}\n";
                }
                open_function(a, end);
                open = true;
            }
            if (labelled) {
                flush();
                out_ << label(a) << ":\n";
            }
            if (options_.probes.count(a)) line(std::format("probe(c, {});", pc(a)));
            const Insn i = at(a);
            const Flow fl = flow(i.op);
            if (fl == Flow::None) {
                if (const auto t = options_.toggles.find(a); t != options_.toggles.end()) {
                    toggled(i, t->second);
                } else {
                    flags_dead_ = vu0_flags_unseen(i);
                    simple(i);
                    flags_dead_ = false;
                }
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
                control(i, ds);
                falls = !complex_slot(ds) && fl != Flow::Jump && fl != Flow::JumpRegister;
                skip = true;
                if (falls && (labels_.count(a + 4) || !in_unit(a + 4))) {
                    if (in_unit(a + 8) && p_.is_code(a + 8) && have_label(a + 8)) line(go_to(a + 8));
                    else if (in_unit(a + 8) && p_.is_code(a + 8)) leave_by_dispatch(a + 8);
                    else exit_to(a + 8);
                    falls = false;
                }
            }
        }
        if (falls) exit_to(end);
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

    // Both versions of a switched instruction, chosen by the game variable when it runs. Only plain instructions can be
    // switched (no branch, no delay slot).
    void toggled(const Insn &i, const Toggle &t) {
        const Insn alt = decode(t.word, i.pc);
        if (flow(alt.op) != Flow::None || alt.op == Invalid) throw std::runtime_error(std::format("toggle at {:08X}: the other version is not a plain instruction", i.pc));
        line(std::format("if (ld16({}) == {}u) {{", hex(t.cond_addr), t.value));
        simple(alt);
        line("} else {");
        simple(i);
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
        if (p_.is_code(a) && direct_ && callees_.count(a)) {
            line(std::format("{}[[clang::musttail]] return {}(c, 0u, depth);", rebase(), fn_name(a)));
        } else if (p_.is_code(a)) {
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
        if (!dry_) ++unserved_;
        return std::format("c.pc = {}; [[clang::musttail]] return dispatch(c, 0u, depth);", pc(t));
    }

    void leave_by_dispatch(std::uint32_t t) {
        flush();
        line(unserved(t));
    }

    // A leaf function that only moves one word of memory by an affine step, x -> a*x + b (mod 2^32): one lw, then sll, addu, subu,
    // addiu and lui on that value and constants, one sw of the result to the same address, jr ra. Tekken Tag's frame wait calls one
    // every turn (a random number, seed = seed*5 + 1). Every register it writes is computed again on each call. Returns the step,
    // the base register and offset of the word, and the registers it writes.
    struct AffineLeaf { std::uint32_t base, offset, a, b, writes; };
    std::optional<AffineLeaf> affine_leaf(std::uint32_t f) const {
        struct V { bool known; std::uint32_t a, b; };  // a register's value: a*x + b, x the word as loaded
        V v[32]{};
        v[0] = {true, 0, 0};
        std::uint32_t base = 0, offset = 0, writes = 0, end = 0;
        bool loaded = false;
        std::optional<V> step;
        auto set = [&](std::uint32_t r, V x) { if (r) v[r] = x, writes |= 1u << r; };
        for (std::uint32_t p = f; p < f + 16u * 4u; p += 4u) {
            if (!image_.word(p)) return std::nullopt;
            const Insn x = at(p);
            switch (x.op) {
            case Lw:
                if (loaded || x.rs() == 0 || (writes >> x.rs() & 1u)) return std::nullopt;
                loaded = true, base = x.rs(), offset = static_cast<std::uint32_t>(x.simm());
                set(x.rt(), {true, 1, 0});
                break;
            case Sw:
                if (!loaded || step || !v[x.rt()].known || x.rs() != base || static_cast<std::uint32_t>(x.simm()) != offset) return std::nullopt;
                step = v[x.rt()];
                break;
            case Addiu:
                if (!v[x.rs()].known) return std::nullopt;
                set(x.rt(), {true, v[x.rs()].a, v[x.rs()].b + static_cast<std::uint32_t>(x.simm())});
                break;
            case Lui: set(x.rt(), {true, 0, x.uimm() << 16}); break;
            case Sll:
                if (!v[x.rt()].known) return std::nullopt;
                set(x.rd(), {true, v[x.rt()].a << x.sa(), v[x.rt()].b << x.sa()});
                break;
            case Addu: case Subu: {
                const V s = v[x.rs()], t = v[x.rt()];
                if (!s.known || !t.known) return std::nullopt;
                set(x.rd(), x.op == Addu ? V{true, s.a + t.a, s.b + t.b} : V{true, s.a - t.a, s.b - t.b});
                break;
            }
            case Daddu: case Or:  // a move (rd = rs + 0, rs | 0): every known value here is a sign-extended 32-bit result
                if (x.rt() != 0 || !v[x.rs()].known) return std::nullopt;
                set(x.rd(), v[x.rs()]);
                break;
            case Jr:
                if (x.rs() != 31 || end) return std::nullopt;
                end = p + 4u;
                break;
            default:
                return std::nullopt;
            }
            if (end && p == end) {
                if (!step || (writes >> base & 1u) || (writes >> 31 & 1u)) return std::nullopt;
                return AffineLeaf{base, offset, step->a, step->b, writes};
            }
        }
        return std::nullopt;
    }

    // A short backward branch whose loop (target to delay slot) only loads and computes: no store, call, system call or coprocessor,
    // and every register it reads is either one it never writes or one this turn wrote before (so no counter). Such a loop does the
    // same every turn until memory changes; the taken branch then calls spin_ram (runtime/src/system.cpp), which skips whole turns up
    // to the next event when the address is main memory. Returns that call, or nothing. The address is the loop's first load.
    // One exception to "no call": a call of a leaf that moves one word by an affine step (affine_leaf above). The loop then calls
    // spin_ram_affine, which also moves that word by as many steps as it skipped turns.
    std::string pure_spin(const Insn &br, std::uint32_t t) {
        const std::uint32_t a = br.pc;
        if (t > a || a - t > 6u * 4u || !in_unit(t)) return {};
        std::uint32_t written = 0, now = 0;  // registers the loop writes; written so far this turn
        std::string addr;
        std::uint32_t base = 0, leaf_at = 0;
        std::optional<AffineLeaf> leaf;
        bool ok = true;
        auto read = [&](std::uint32_t r) { if (r && (written >> r & 1u) && !(now >> r & 1u)) ok = false; };
        auto write = [&](std::uint32_t r) { if (r) now |= 1u << r; };
        auto scan = [&](const Insn &x) {
            switch (x.op) {
            case Lb: case Lbu: case Lh: case Lhu: case Lw: case Lwu: case Ld:
                read(x.rs());
                if (addr.empty()) addr = std::format("{} + {}u", w(x.rs()), static_cast<std::uint32_t>(x.simm())), base = x.rs();
                write(x.rt());
                break;
            case Addiu: case Daddiu: case Slti: case Sltiu: case Andi: case Ori: case Xori:
                read(x.rs());
                write(x.rt());
                break;
            case Lui: write(x.rt()); break;
            case Jal: {  // a call of a leaf that moves one word by an affine step (affine_leaf): skipped turns move it as many steps
                const auto l = affine_leaf(x.jump_target());
                if (!l || (leaf && leaf_at != x.pc)) { ok = false; break; }
                leaf = l, leaf_at = x.pc;
                read(l->base);
                write(31);
                for (std::uint32_t r = 1; r < 32; ++r)
                    if (l->writes >> r & 1u) write(r);
                break;
            }
            case Addu: case Subu: case Daddu: case And: case Or: case Xor: case Nor: case Slt: case Sltu:
                read(x.rs());
                read(x.rt());
                write(x.rd());
                break;
            case Sll: case Srl: case Sra:
                read(x.rt());
                write(x.rd());
                break;
            default:
                if (x.pc == a) {  // the branch itself: reads its operands
                    read(x.rs());
                    if (x.op == Beq || x.op == Bne || x.op == Beql || x.op == Bnel) read(x.rt());
                } else {
                    ok = false;
                }
            }
        };
        switch (br.op) {
        case Beq: case Bne: case Blez: case Bgtz: case Bltz: case Bgez: case Beql: case Bnel: case Blezl: case Bgtzl: case Bltzl: case Bgezl: break;
        default: return {};
        }
        // first pass: which registers the loop writes; second pass: every read of one of them comes after its write in the turn
        for (int pass = 0; pass < 2 && ok; ++pass) {
            now = 0;
            for (std::uint32_t p = t; p <= a + 4u && ok; p += 4u) scan(at(p));
            if (pass == 0) written = now;
        }
        // the address is taken at the branch: its base register must hold the same value there as at the load
        if (!ok || addr.empty() || (written >> base & 1u)) return {};
        if (leaf) {
            if (written >> leaf->base & 1u) return {};
            return std::format("spin_ram_affine(c, {}, {}, {} + {}u, {}u, {}u); ", pc(a), addr, w(leaf->base), leaf->offset, leaf->a, leaf->b);
        }
        return std::format("spin_ram(c, {}, {}); ", pc(a), addr);
    }

    std::string jump(std::uint32_t t, std::uint32_t from) {
        std::string check = t <= from ? std::format("if (c.budget < 0 && preempt(c)) {{ c.pc = {} | kUnwind; return; }} ", pc(t)) : "";
        if (in_unit(t) && p_.is_code(t)) {
            if (have_label(t)) return check + go_to(t);
            return check + unserved(t);
        }
        if (p_.is_code(t) && direct_ && callees_.count(t))
            return check + std::format("{}[[clang::musttail]] return {}(c, 0u, depth);", rebase(), fn_name(t));
        if (p_.is_code(t))
            return check + std::format("{}[[clang::musttail]] return {}(c, {}u, depth);", rebase(), unit_name(layout_.unit_of(t)), id_of(t));
        return std::format("c.pc = {}; [[clang::musttail]] return dispatch(c, 0u, depth);", pc(t));
    }

    std::string call_to(std::uint32_t t, std::uint32_t ret) {
        std::string invoke;
        if (p_.is_code(t) && direct_ && callees_.count(t))
            invoke = std::format("if (depth < kMaxDepth) {{ {}{}(c, 0u, depth + 1u); }} else {{ c.pc = {}; return; }}", rebase(), fn_name(t), pc(t));
        else if (p_.is_code(t))
            invoke = relocatable_ ? std::format("if (depth < kMaxDepth) {{ c.base = B; {}(c, {}u, depth + 1u); }} else {{ c.pc = {}; return; }}",
                                                unit_name(layout_.unit_of(t)), id_of(t), pc(t))
                                  : std::format("if (depth < kMaxDepth) {}(c, {}u, depth + 1u); else {{ c.pc = {}; return; }}",
                                                unit_name(layout_.unit_of(t)), id_of(t), pc(t));
        else
            invoke = std::format("call(c, {}, depth + 1u);", pc(t));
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
        simple(ds);
        capture_ = nullptr;
        return text;
    }

    // A branch or a syscall in a delay slot. The slot is not one instruction that can be pasted before the transfer
    // any more: what follows depends on the branch outcome, so slot_flow() writes the code of every path.
    static bool complex_slot(const Insn &ds) { return has_delay_slot(ds.op) || ds.op == Syscall; }

    // Where the flow of control goes once the instruction in hand has run.
    struct Next {
        enum Kind { Jump, Call, Return, Indirect, IndirectCall };
        Kind kind;
        std::uint32_t pc;   // Jump, Call: the target
        std::uint32_t ret;  // Call, IndirectCall: where the callee returns to
        std::string var;    // Return, Indirect, IndirectCall: the variable that holds the target
        bool known() const { return kind == Jump || kind == Call; }
    };

    std::string where(const Next &n) const { return n.known() ? pc(n.pc) : n.var; }

    // Collects the addresses slot_flow() reaches from a branch with a complex slot: labels and entries to provide.
    void reach_of(const Insn &branch) {
        collecting_ = true;
        reached_.clear();
        called_.clear();
        resumes_.clear();
        slot_flow(branch.pc, Next{Next::Jump, branch.pc + 4, 0, {}}, 0);
        collecting_ = false;
    }

    void transfer(const Next &n, std::uint32_t from) {
        if (collecting_) {
            if (n.known()) reached_.insert(n.pc);
            if (n.kind == Next::Call) called_.insert(n.pc);
            if (n.kind == Next::Call || n.kind == Next::IndirectCall) reached_.insert(n.ret);
            return;
        }
        switch (n.kind) {
        case Next::Jump:
            line(jump(n.pc, from));
            break;
        case Next::Call:
            line(call_to(n.pc, n.ret));
            line(jump(n.ret, from));
            break;
        case Next::Return:
            line(std::format("c.pc = {}; return;", n.var));
            break;
        case Next::Indirect:
            line(std::format("c.pc = {0}; if ({0} - {1} < {2}u) {{ entry = {3}[({0} - {1}) >> 2]; if (entry) {{ {4} }} }} [[clang::musttail]] return dispatch(c, 0u, depth);",
                             n.var, pc(base_), layout_.size(), table_name(layout_.unit_of(base_)), to_entry_dispatch()));
            break;
        case Next::IndirectCall:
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
        if (x.op == Invalid || depth > kMaxNesting || dynamic_jump(p)) {
            line(unsupported);
            return;
        }
        if (!has_delay_slot(x.op)) {
            if (x.op != Syscall) {
                if (!collecting_) simple(x);
            } else if (collecting_) {
                if (next.known()) resumes_.insert(next.pc);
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
            to = Next{x.rs() == 31 ? Next::Return : Next::Indirect, 0, 0, dst};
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
        else line(unsupported);
        if (!cond.empty()) {
            line("} else {");
            if (!likely) {
                transfer(next, p);
            } else if (next.known()) {
                Next skipped = next;
                skipped.pc += 4;
                transfer(skipped, p);
            } else {
                line(unsupported);
            }
            line("}");
        }
        line("}");
    }

    // A delay loop: the branch at i goes back to t over nothing but one `addiu rX, rX, -1` and nops, its delay slot is a nop,
    // and it loops while rX is not zero. Returns X, or 0 when the branch is anything else. Such a loop only counts down and
    // uses up cycles; games wait in them (God of War: 2000 turns between two looks at a counter that an interrupt raises).
    std::uint32_t countdown_register(const Insn &i, const Insn &ds) {
        if (countdown_off_ || i.op != Bne || ds.word != 0u) return 0;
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
        if (complex_slot(ds)) {
            slot_flow(a, Next{Next::Jump, a + 4, 0, {}}, 0);
            return;
        }
        const std::string slot = delay(ds);
        const std::string link = std::format("c.r[31].sd[0] = static_cast<std::int32_t>({});", pc(ret));
        const std::uint32_t t = i.branch_target_of();
        if (dynamic_jump(a)) {
            const std::string target = std::format("const std::uint32_t t = (({} + 4u) & 0xF0000000u) | ((ld32({}) & 0x03FFFFFFu) << 2);", pc(a), pc(a));
            if (i.op == Jal)
                line(std::format("{{ {} {} {} call(c, t, depth + 1u); if (c.pc != {}) [[unlikely]] return; }}", target, link, slot, pc(ret)));
            else
                line(std::format("{{ {} {} c.pc = t; [[clang::musttail]] return dispatch(c, 0u, depth); }}", target, slot));
            return;
        }
        switch (i.op) {
        case Jal:
            line(std::format("{{ {} {} {} }}", link, slot, call_to(t, ret)));
            return;
        case Bltzal: case Bgezal:
            line(std::format("{{ const bool t = {}; {} {} if (t) {{ {} }} }}", condition(i), link, slot, call_to(t, ret)));
            return;
        case Bltzall: case Bgezall:
            line(std::format("{{ const bool t = {}; {} if (t) {{ {} {} }} }}", condition(i), link, slot, call_to(t, ret)));
            return;
        default:
            break;
        }
        switch (flow(i.op)) {
        case Flow::Branch:
            line(std::format("{{ const bool t = {}; {} if (t) {{ {}{} }} }}", condition(i), slot, pure_spin(i, t), jump(t, a)));
            break;
        case Flow::BranchLikely:
            line(std::format("if ({}) {{ {} {}{} }}", condition(i), slot, pure_spin(i, t), jump(t, a)));
            break;
        case Flow::Jump:
            line(std::format("{{ {} {} }}", slot, jump(t, a)));
            break;
        case Flow::JumpRegister:
            if (i.rs() == 31) {
                line(std::format("{{ const std::uint32_t t = {}; {} c.pc = t; return; }}", w(31), slot));
            } else {
                line(std::format("{{ const std::uint32_t t = {}; {} c.pc = t; if (t - {} < {}u) {{ entry = {}[(t - {}) >> 2]; if (entry) {{ {} }} }} [[clang::musttail]] return dispatch(c, 0u, depth); }}",
                                 w(i.rs()), slot, pc(base_), layout_.size(), table_name(layout_.unit_of(base_)), pc(base_), to_entry_dispatch()));
            }
            break;
        case Flow::CallRegister: {
            const std::string set = i.rd() ? std::format("c.r[{}].sd[0] = static_cast<std::int32_t>({});", i.rd(), pc(ret)) : "";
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
            if (!in_unit(a) || !p_.is_code(a) || labels_.count(a) || options_.probes.count(a) || options_.toggles.count(a)) return false;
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

    void simple(const Insn &i) {
        const std::uint32_t rs = i.rs(), rt = i.rt(), rd = i.rd(), sa = i.sa();
        const std::uint32_t fsf = (i.word >> 21) & 3u, ftf = (i.word >> 23) & 3u;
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
            line(std::format("c.pc = {}; syscall(c, {}); if (c.pc != {}) return;", pc(i.pc + 4), pc(i.pc), pc(i.pc + 4)));
            break;
        case Break: line(std::format("breakpoint(c, {});", pc(i.pc))); break;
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
        case Ldl: if (rt) line(std::format("ldl({}, {});", reg(rt), address(i))); break;
        case Ldr: if (rt) line(std::format("ldr({}, {});", reg(rt), address(i))); break;
        case Lwl: if (rt) line(std::format("lwl({}, {});", reg(rt), address(i))); break;
        case Lwr: if (rt) line(std::format("lwr({}, {});", reg(rt), address(i))); break;
        case Sdl: line(std::format("sdl({}, {});", reg(rt), address(i))); break;
        case Sdr: line(std::format("sdr({}, {});", reg(rt), address(i))); break;
        case Swl: line(std::format("swl({}, {});", reg(rt), address(i))); break;
        case Swr: line(std::format("swr({}, {});", reg(rt), address(i))); break;
        case Lq:
            if (rt) line(std::format("ld128({} & ~15u, {});", address(i), reg(rt)));
            else line(std::format("{{ Reg128 scratch; ld128({} & ~15u, scratch); }}", address(i)));
            break;
        case Sq: line(std::format("st128({} & ~15u, {});", address(i), reg(rt))); break;
        case Lb: if (rt) line(std::format("c.r[{}].sd[0] = static_cast<std::int8_t>(ld8({}));", rt, address(i))); else line(std::format("(void)ld8({});", address(i))); break;
        case Lbu: if (rt) line(std::format("c.r[{}].d[0] = ld8({});", rt, address(i))); else line(std::format("(void)ld8({});", address(i))); break;
        case Lh: if (rt) line(std::format("c.r[{}].sd[0] = static_cast<std::int16_t>(ld16({}));", rt, address(i))); else line(std::format("(void)ld16({});", address(i))); break;
        case Lhu: if (rt) line(std::format("c.r[{}].d[0] = ld16({});", rt, address(i))); else line(std::format("(void)ld16({});", address(i))); break;
        case Lw: if (rt) line(std::format("set32(c.r[{}], ld32({}));", rt, address(i))); else line(std::format("(void)ld32({});", address(i))); break;
        case Lwu: if (rt) line(std::format("c.r[{}].d[0] = ld32({});", rt, address(i))); else line(std::format("(void)ld32({});", address(i))); break;
        case Ld: if (rt) line(std::format("c.r[{}].d[0] = ld64({});", rt, address(i))); else line(std::format("(void)ld64({});", address(i))); break;
        case Sb: line(std::format("st8({}, static_cast<std::uint8_t>({}));", address(i), w(rt))); break;
        case Sh: line(std::format("st16({}, static_cast<std::uint16_t>({}));", address(i), w(rt))); break;
        case Sw: line(std::format("st32({}, {});", address(i), w(rt))); break;
        case Sd: line(std::format("st64({}, {});", address(i), d(rt))); break;
        case Lwc1: line(std::format("{} = ld32({});", f(i.ft()), address(i))); break;
        case Swc1: line(std::format("st32({}, {});", address(i), f(i.ft()))); break;
        case Lqc2:
            if (i.ft()) line(std::format("ld128({} & ~15u, {});", address(i), vf(i.ft())));
            else line(std::format("{{ Reg128 scratch; ld128({} & ~15u, scratch); }}", address(i)));
            break;
        case Sqc2: line(std::format("st128({} & ~15u, {});", address(i), vf(i.ft()))); break;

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
            line(rd == 25 ? std::format("mtperf(c, {}u, {});", i.word & 63u, w(rt)) : std::format("mtc0(c, {}u, {});", rd, w(rt)));
            break;
        case Ei: line("set_interrupts(c, true);"); break;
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
            if (i.fs()) line(std::format("{} = {};", vf(i.fs()), reg(rt)));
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
    const CodegenOptions &options_;
    Layout layout_;
    std::vector<std::map<std::uint32_t, std::uint16_t>> ids_;
    std::vector<bool> has_code_;
    std::uint32_t base_{};
    std::set<std::uint32_t> labels_;
    bool flags_dead_{};  // the instruction simple() is writing sets vector-unit flags that nothing can see (vu0_flags_unseen)
    const bool vu0_old_ = [] { const char *e = std::getenv("PS2_VU0_HELPERS"); return e && std::string_view(e) == "old"; }();
    const bool known_off_ = [] { const char *e = std::getenv("PS2_VU0_KNOWN"); return e && std::string_view(e) == "0"; }();
    const bool countdown_off_ = [] { const char *e = std::getenv("PS2_EE_COUNTDOWN"); return e && std::string_view(e) == "0"; }();
    std::size_t unserved_{};  // branch targets without a label that left through the dispatcher (see unserved())
    const bool direct_ = [] { const char *e = std::getenv("PS2_RECOMP_NO_DIRECT"); return !e || std::string_view(e) != "1"; }();
    std::set<std::uint32_t> callees_;                            // direct calls: the targets of static calls (find_callees)
    std::vector<std::uint32_t> starts_;                          // direct calls: the function starts of the unit being written, sorted
    std::vector<std::pair<std::uint32_t, std::uint32_t>> edges_;  // direct calls: the gotos of the dry run, {from, to}
    std::uint32_t cur_{};                                        // the instruction write_body is at
    bool dry_{};
    std::string *capture_{};
    bool collecting_{};
    std::set<std::uint32_t> reached_, called_, resumes_;
    std::uint32_t pending_{};
    std::ostringstream out_;
};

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
    for (const Translation &t : translations) {
        const std::vector<UnitRow> rows = Generator(t, options).run();
        written += rows.size();
        for (const UnitRow &r : rows) {
            unit_names.push_back(r.function);
            header << "void " << r.function << "(ps2::Cpu &c, std::uint32_t entry, std::uint32_t depth);\n";
            header << "extern const std::uint16_t " << r.table << "[];\n";
            for (const std::string &f : r.callees) header << "void " << f << "(ps2::Cpu &c, std::uint32_t entry, std::uint32_t depth);\n";
        }
        table << "const ps2::UnitInfo " << (t.relocatable || t.fixed_module ? t.prefix + "units" : "kUnits") << "[] = {\n";
        for (const UnitRow &r : rows)
            table << std::format("    {{{}, {}u, &{}, {}}},\n", hex(t.fixed_module ? r.base - t.fixed_base : r.base), r.size, r.function, r.table);
        table << "};\n\n";
        if (!t.relocatable && !t.fixed_module) {
            main_units = rows.size();
            continue;
        }
        table << "const std::uint32_t " << t.prefix << "checks[] = {";
        for (const auto &[at, value] : t.checks) table << std::format("{}, {}, ", hex(at), hex(value));
        table << "};\n\n";
        modules << std::format("    {{\"{}\", {}, {}, {}checks, {}u, {}units, {}u}},\n", t.name, hex(t.fixed_base), hex(t.size), t.prefix, t.checks.size(), t.prefix, rows.size());
        if (live && !t.soft.empty()) {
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
                 "    ps2::g_ee_host = host;\n"
                 "    ps2::g_live_ram = host->ram;\n"
                 "    ps2::g_live_spr = host->spr;\n"
                 "    ps2::g_watch_on = host->watch_on;\n"
                 "    ps2::g_watch_base = host->watch_base;\n"
                 "    ps2::g_watch_end = host->watch_end;\n";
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
    if (!options.quiet) std::printf("%zu units written to %s\n", written, options.output.c_str());
}

}

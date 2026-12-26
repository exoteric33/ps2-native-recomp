#include "interp.hpp"
#include "hw.hpp"
#include "ee_tier1.hpp"

#include "ps2/ee_live.hpp"
#include "ps2/generated.hpp"
#include "ps2/snapshot.hpp"
#include "ps2/os.hpp"
#include "ps2/system.hpp"
#include "dispatch_cache.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <set>
#include <unordered_map>
#include <string>
#include <vector>

namespace ps2 {

// The soft checks of one module, by entry offset (ee_live.hpp, SoftChecks).
struct SoftIndex {
    std::unordered_map<std::uint32_t, const std::uint32_t *> groups;   // entry offset -> group in the library
};

bool CoveringModule::soft_entry(std::uint32_t offset) const { return soft && soft->groups.count(offset) != 0; }

namespace {

std::vector<UnitInfo> g_units;
std::vector<const UnitInfo *> g_index;
std::uint32_t g_origin = 0;
std::uint32_t g_unit_size = 1;
std::set<std::uint32_t> g_misses;
std::set<std::string> g_module_misses;

constexpr std::uint32_t kModuleMagic = 0x32524E53u;
// The "xff2" objects of Shadow of the Colossus: same search, the size sits at 0x14
constexpr std::uint32_t kXffMagic = 0x32666678u;

struct Instance {
    std::uint32_t base;
    const ModuleInfo *module;
    int rank;
    const SoftIndex *soft = nullptr;
    std::uint64_t verified_epoch = 0;
};

// Every module there is: the ones the build was translated with and the ones translated while the game ran (ee_live.cpp, added by
// add_modules). A deque, so that an Instance can point at a module while more are added.
std::deque<ModuleInfo> g_modules;
// How good each module's code is, in step with g_modules: of two modules of the same content that both have an entry, the higher rank
// runs (ee_live.cpp translates a window quickly first, with little optimisation, and again with more in the background).
std::deque<int> g_ranks;
// The soft checks of each module, in step with g_modules (empty for a module that has none).
std::deque<SoftIndex> g_soft;
// What each module is, in step with g_modules: a module of the build or of a live library (kModule), or a view of one that ee_live.cpp made
// when the memory holds the same code under another image name (kViewCovers, kViewPartial; ee_live.hpp, add_view_module).
enum ModuleKind : std::uint8_t { kModule, kViewCovers, kViewPartial };
std::deque<std::uint8_t> g_kinds;
// Sorted module-relative offsets of standalone executed instructions reached by each view (empty for kModule).
std::deque<std::vector<std::uint32_t>> g_view_served;
// Index of the check word that most recently failed loaded_at() for each fixed-base module in g_modules.
// Checking that word first turns repeated misses against a 4 MiB near-matching overlay (e.g. Ratchet: Deadlocked
// planet overlays where 800k+ leading words match before a late mismatch) from O(check_count) into O(1) without
// ever skipping a live RAM check.
std::deque<std::uint32_t> g_fail_hint;
int g_max_rank = 0;
std::uint32_t g_epoch = 0;   // modules_epoch(): counts the modules added while the game runs
std::uint64_t g_soft_epoch = 1;   // bumped on invalidations/module updates/frame ticks for live soft-check caching
std::uint32_t g_module_span = 0;
bool g_relocatable = false;   // some module has no fixed base, so a header may sit anywhere before the pc asked for
std::vector<Instance> g_instances;

bool loaded_at(const ModuleInfo &m, std::uint32_t base, std::uint32_t *fail_hint = nullptr) {
    if (m.fixed_base) {
        if (base != m.fixed_base) return false;
    } else if (ld32(base + (ld32(base) == kXffMagic ? 0x14u : 0x2Cu)) != m.size) {
        return false;
    }
    if (fail_hint && *fail_hint < m.check_count) {
        const std::uint32_t h = *fail_hint;
        if (ld32(base + m.checks[2 * h]) != m.checks[2 * h + 1]) return false;
    }
    for (std::uint32_t k = 0; k < m.check_count; ++k)
        if (ld32(base + m.checks[2 * k]) != m.checks[2 * k + 1]) {
            if (fail_hint) *fail_hint = k;
            return false;
        }
    return true;
}

// The word a call checks turns with each call, so every translated code word
// is proven again within check_count calls: one word per call keeps calls
// cheap while even a one word change of the image is caught in time.
std::uint32_t g_spot_cursor = 0;

const Instance *in_place(Instance &i) {
    static const bool full = std::getenv("PS2_WINDOW_FULL") != nullptr;
    if (full || !i.module->fixed_base || i.verified_epoch != g_soft_epoch) {
        if (!loaded_at(*i.module, i.base)) return nullptr;
        i.verified_epoch = g_soft_epoch;
        return &i;
    }
    if (!i.module->check_count) return &i;
    const std::uint32_t c = g_spot_cursor++ % i.module->check_count;
    return ld32(i.base + i.module->checks[2 * c]) == i.module->checks[2 * c + 1] ? &i : nullptr;
}

// The boot program's units serve its addresses without looking at memory. Some boot programs are only a packed loader: they unpack the real
// game over themselves and jump into it, and the units then hold what the file had at those addresses, not what runs there (issue
// #127, WRC 4: the runner had noted entry points of the unpacked code as the program's own, the next build translated the packed bytes at
// them, and the game ran that and returned into nowhere). So some words of the functions each unit translates are kept as the file has
// them, and a unit most of whose words have changed is switched off, and on again when they are back. A game that patches a function or
// two of its own keeps its units. Looked at when the game says that code changed (FlushCache of the instruction cache), when
// a module comes into place (add_instance) and before code is translated live (ee_live.cpp).
struct UnitWords {
    const UnitInfo *unit;
    std::uint32_t first, count;   // its words in g_unit_words
};
std::vector<UnitWords> g_unit_groups;
std::vector<std::pair<std::uint32_t, std::uint32_t>> g_unit_words;   // address and the word the file has there
constexpr std::uint32_t kUnitSamples = 8, kSampleWords = 4;          // functions looked at per unit, and words of each

// Adds an instance, keeping g_instances in order of rank (higher first, the earlier one first among equals): the first one in place that
// has an entry is the one that runs.
Instance *add_instance(std::uint32_t base, const ModuleInfo *m, int rank, const SoftIndex *soft = nullptr) {
    auto at = g_instances.begin();
    while (at != g_instances.end() && at->rank >= rank) ++at;
    check_program_units();
    return &*g_instances.insert(at, Instance{base, m, rank, soft && !soft->groups.empty() ? soft : nullptr, g_soft_epoch});
}

const UnitInfo *module_unit(const ModuleInfo &m, std::uint32_t offset) {
    for (std::uint32_t k = 0; k < m.count; ++k)
        if (offset - m.units[k].base < m.units[k].size) return &m.units[k];
    return nullptr;
}

// The translated code of a module at pc: its unit and the entry number there, zero when the module does not have that entry.
std::uint16_t module_entry(const Instance &i, std::uint32_t pc, const UnitInfo *&unit) {
    unit = module_unit(*i.module, pc - i.base);
    const std::uint16_t entry = unit ? unit->entries[(pc - i.base - unit->base) >> 2] : 0;
    if (entry && i.soft) {
        // Reject the same group as the native guard before entering the unit.
        if (const auto at = i.soft->groups.find(pc - i.base); at != i.soft->groups.end()) {
            if (!soft_ok(i.base, at->second)) return 0;
        }
    }
    return entry;
}

struct Resolved {
    const Instance *instance = nullptr;
    const UnitInfo *unit = nullptr;
    std::uint16_t entry = 0;
};

// The module that serves a window or relocatable module at pc. With `needs_entry` the first module in place that has code for pc
// itself (returning its validated unit and entry so callers do not check soft_ok() twice): a window can hold several modules of
// the same content, the ones the build was translated with and the ones added while the game ran, each knowing different entry points.
Resolved resolve_instance(std::uint32_t pc, bool needs_entry = false) {
    const UnitInfo *unit = nullptr;
    bool serving = false;  // a module in place covers pc, but has no code for it
    for (std::size_t k = 0; k < g_instances.size(); ++k) {
        Instance &i = g_instances[k];
        if (pc - i.base >= i.module->size) continue;
        if (!in_place(i)) {
            g_instances.erase(g_instances.begin() + static_cast<std::ptrdiff_t>(k));
            --k;
            ++g_soft_epoch;
            continue;
        }
        if (!needs_entry) return {&i, nullptr, 0};
        if (const std::uint16_t entry = module_entry(i, pc, unit)) return {&i, unit, entry};
        serving = true;
    }
    if (g_modules.empty() || pc >= kRamSize) return {};
    // A code window rewritten by the game holds fixed base modules, each an
    // image of one content. The ones whose check words are in place serve it,
    // the best ones first.
    for (int rank = g_max_rank; rank >= 0; --rank) {
        for (std::size_t k = 0; k < g_modules.size(); ++k) {
            const ModuleInfo &m = g_modules[k];
            if (g_ranks[k] != rank) continue;
            if (m.fixed_base && pc - m.fixed_base < m.size) {
                // A module that already is an instance was found in place by the first loop of this call (its spot check), so the full check
                // below could only agree with it or send us on to the next module; skipping it first saves one pass over every check word
                // (tens of thousands) for each call into code the module has no entry for, which the interpreter makes all the time.
                if (std::any_of(g_instances.begin(), g_instances.end(), [&](const Instance &i) { return i.module == &m; })) continue;
                if (!loaded_at(m, m.fixed_base, &g_fail_hint[k])) continue;
                const Instance *added = add_instance(m.fixed_base, &m, rank, &g_soft[k]);
                if (!needs_entry) return {added, nullptr, 0};
                if (const std::uint16_t entry = module_entry(*added, pc, unit)) return {added, unit, entry};
                serving = true;
            }
        }
    }
    if (serving) return {};
    // Only a module without a fixed base is found by its header. With fixed base modules alone (loaded_at refuses one at any other base,
    // and the loop above has been through them) the search backwards over up to g_module_span bytes (megabytes) can find nothing, and
    // it ran for every pc that no module covers.
    if (!g_relocatable) return {};
    for (std::uint32_t at = pc & ~15u; pc - at < g_module_span; at -= 16) {
        if (const std::uint32_t magic = ld32(at); magic == kModuleMagic || magic == kXffMagic) {
            for (const ModuleInfo &m : g_modules)
                if (pc - at < m.size && loaded_at(m, at)) {
                    // The same answer as the loops above give a module that is an instance already: it stays registered either way, and
                    // with needs_entry it serves pc only when it has that entry (a pc inside a function it translated is not an entry).
                    const Instance *added = add_instance(at, &m, 0);
                    if (!needs_entry) return {added, nullptr, 0};
                    const std::uint16_t entry = module_entry(*added, pc, unit);
                    return entry ? Resolved{added, unit, entry} : Resolved{};
                }
            // A stray "xff2" word (a string, data) is not a header: look further back
            if (magic == kModuleMagic) return {};
        }
        if (at < 16) break;
    }
    return {};
}

const Instance *instance_for(std::uint32_t pc, bool needs_entry = false) {
    return resolve_instance(pc, needs_entry).instance;
}

const UnitInfo *unit_for(std::uint32_t pc) {
    const std::uint32_t slot = (pc - g_origin) / g_unit_size;
    if (pc < g_origin || slot >= g_index.size()) return nullptr;
    return g_index[slot];
}

void record_miss(std::uint32_t pc) {
    if (const Instance *m = instance_for(pc)) {
        char token[96];
        std::snprintf(token, sizeof token, "%s:%x", m->module->name, pc - m->base);
        if (!g_module_misses.insert(token).second || g_options.misses_path.empty()) return;
        std::ofstream(os::path(g_options.misses_path), std::ios::app | std::ios::binary) << token << "\n";
        return;
    }
    if (!g_misses.insert(pc).second || g_options.misses_path.empty()) return;
    std::ofstream out(os::path(g_options.misses_path), std::ios::app | std::ios::binary);
    out << std::hex << pc << "\n";
}

}

void register_units(const UnitInfo *units, std::uint32_t count) {
    g_units.assign(units, units + count);
    if (g_units.empty()) return;
    std::sort(g_units.begin(), g_units.end(), [](const UnitInfo &a, const UnitInfo &b) { return a.base < b.base; });
    g_origin = g_units.front().base;
    g_unit_size = g_units.front().size;
    g_index.assign((g_units.back().base - g_origin) / g_unit_size + 1, nullptr);
    for (const UnitInfo &u : g_units) g_index[(u.base - g_origin) / g_unit_size] = &u;
    g_unit_groups.clear();
    g_unit_words.clear();
}

void note_program_words() {
    g_unit_groups.clear();
    g_unit_words.clear();
    for (const UnitInfo &u : g_units) {
        std::vector<std::uint32_t> entries;
        for (std::uint32_t at = 0; at + 4 * kSampleWords <= u.size; at += 4)
            if (u.entries[at >> 2] && u.base + at + 4 * kSampleWords <= kRamSize) entries.push_back(u.base + at);
        if (entries.empty()) continue;
        const std::uint32_t first = static_cast<std::uint32_t>(g_unit_words.size());
        const std::size_t samples = std::min<std::size_t>(entries.size(), kUnitSamples);
        for (std::size_t k = 0; k < samples; ++k)
            for (std::uint32_t w = 0; w < kSampleWords; ++w) {
                const std::uint32_t at = entries[k * entries.size() / samples] + 4 * w;
                g_unit_words.emplace_back(at, ld32(at));
            }
        g_unit_groups.push_back({&u, first, static_cast<std::uint32_t>(g_unit_words.size()) - first});
    }
}

void check_program_units() {
    if (g_index.empty()) return;   // another program runs (set_program_units), or there are no units
    std::uint32_t off = 0, on = 0, low = 0xFFFFFFFFu, high = 0;
    for (const UnitWords &u : g_unit_groups) {
        std::uint32_t changed = 0;
        for (std::uint32_t k = u.first; k < u.first + u.count; ++k) changed += ld32(g_unit_words[k].first) != g_unit_words[k].second;
        const UnitInfo *&slot = g_index[(u.unit->base - g_origin) / g_unit_size];
        const bool gone = changed * 2 > u.count;
        if (gone == (slot == nullptr)) continue;
        slot = gone ? nullptr : u.unit;
        ++(gone ? off : on);
        low = std::min(low, u.unit->base);
        high = std::max(high, u.unit->base + u.unit->size);
    }
    if (!off && !on) return;
    static int said = 0;
    if (said < 20 && ++said)
        std::fprintf(stderr, "[ee] other code lies over the program's own at 0x%08X..0x%08X: %u of its %zu units switched off, %u on again%s\n", low, high, off, g_unit_groups.size(), on,
                     said == 20 ? " (not said again)" : "");
}

// The units serve the boot program's code without looking at memory. A program the game starts with LoadExecPS2 or ExecPS2 usually sits
// at the same addresses, and the boot program's code would run in its place: kernel.cpp switches them off then, and on again when the
// boot program itself runs again. Off, no pc has a unit, and modules, live translation or the interpreter serve it.
void set_program_units(bool on) {
    static std::vector<const UnitInfo *> parked;
    if (!on && !g_index.empty()) parked.swap(g_index), g_index.clear();
    else if (on && g_index.empty() && !parked.empty()) {
        g_index.swap(parked);
        check_program_units();
    }
}

bool program_units_on() { return !g_index.empty() || g_units.empty(); }

void register_modules(const ModuleInfo *modules, std::uint32_t count) {
    g_modules.assign(modules, modules + count);
    g_ranks.assign(count, 0);
    g_soft.assign(count, SoftIndex{});
    g_kinds.assign(count, kModule);
    g_view_served.assign(count, {});
    g_fail_hint.assign(count, 0u);
    g_max_rank = 0;
    ++g_epoch;
    ++g_soft_epoch;
    g_instances.clear();
    g_module_span = 0;
    g_relocatable = false;
    for (std::uint32_t k = 0; k < count; ++k) {
        g_module_span = std::max(g_module_span, modules[k].size);
        g_relocatable = g_relocatable || !modules[k].fixed_base;
    }
}

void add_modules(const ModuleInfo *modules, std::uint32_t count) { (void)add_modules_ranked(modules, count, 0); }

void invalidate_window_instances() {
    g_instances.clear();
    check_program_units();
    ++g_soft_epoch;
}

// A speculative FlushCache can evict overlays or hide boot units. Restore
// the matching epoch too, since the calling unit may still be on the stack.
void checkpoint_dispatch(bool saving) {
    static decltype(g_instances) instances;
    static decltype(g_index) index;
    static std::uint64_t epoch;
    static std::uint32_t cursor;
    // Generated units remember successful soft checks in local statics.
    // Never let a predicted check validate a different real overlay later.
    static std::uint64_t predicted = 1ull << 63;
    if (saving) {
        instances = g_instances;
        index = g_index;
        epoch = g_soft_epoch;
        cursor = g_spot_cursor;
        g_soft_epoch = predicted;
    } else {
        g_instances.swap(instances);
        g_index.swap(index);
        predicted = g_soft_epoch + 1;
        g_soft_epoch = epoch;
        g_spot_cursor = cursor;
    }
}

const std::uint64_t *soft_epoch_ptr() { return &g_soft_epoch; }

void bump_soft_epoch() { ++g_soft_epoch; }

namespace {

bool parse_soft_index(const ModuleInfo &m, const SoftChecks &sc, SoftIndex &out) {
    if (!sc.words) return sc.count == 0;
    if (!sc.count) return true;
    const std::uint32_t *words = sc.words;
    const std::uint32_t total = sc.count;
    const std::uint32_t groups_end = words[0];
    if (groups_end < 1u || groups_end > total) return false;
    std::uint32_t at = 1u;
    while (at < groups_end) {
        if (groups_end - at < 2u) return false;
        const std::uint32_t entry = words[at];
        const std::uint32_t ranges = words[at + 1];
        if (!ranges || (entry & 3u) != 0u || entry >= m.size) return false;
        if (ranges > (groups_end - at - 2u) / 3u) return false;
        std::uint32_t prev_end = 0u;
        for (std::uint32_t i = 0; i < ranges; ++i) {
            const std::uint32_t *r = words + at + 2u + 3u * i;
            const std::uint32_t off = r[0], len = r[1], rel = r[2];
            if (!len || (off & 3u) != 0u || off > m.size || len > (m.size - off) / 4u) return false;
            if (i && off < prev_end) return false;
            prev_end = off + 4u * len;
            if (rel > total - at || len > total - at - rel) return false;
            if (at + rel < groups_end) return false;
        }
        if (!out.groups.emplace(entry, words + at).second) return false;
        at += 2u + 3u * ranges;
    }
    return at == groups_end;
}

}  // namespace

bool add_modules_ranked(const ModuleInfo *modules, std::uint32_t count, int rank, const SoftChecks *soft) {
    std::vector<SoftIndex> parsed(count);
    if (soft) {
        for (std::uint32_t k = 0; k < count; ++k) {
            if (!parse_soft_index(modules[k], soft[k], parsed[k])) {
                std::fprintf(stderr, "[ee] ignoring module %s: invalid soft check table\n",
                             modules[k].name ? modules[k].name : "(unnamed)");
                return false;
            }
        }
    }
    for (std::uint32_t k = 0; k < count; ++k) {
        g_modules.push_back(modules[k]);
        g_ranks.push_back(rank);
        g_kinds.push_back(kModule);
        g_view_served.emplace_back();
        g_fail_hint.push_back(0u);
        g_soft.push_back(std::move(parsed[k]));
        g_module_span = std::max(g_module_span, modules[k].size);
        g_relocatable = g_relocatable || !modules[k].fixed_base;
    }
    ++g_epoch;
    ++g_soft_epoch;
    // A module of a better rank than the ones in use must be looked at first: the instances made so far are made again when they are
    // needed (they are only a cache of which modules are in place; a function that is running goes on in the code it started in).
    if (rank > g_max_rank) g_max_rank = rank;
    if (rank > 0) g_instances.clear();
    return true;
}

void add_view_module(const ModuleInfo &view, int rank, bool covers, std::vector<std::uint32_t> served_offs) {
    g_modules.push_back(view);
    g_ranks.push_back(rank);
    g_kinds.push_back(covers ? kViewCovers : kViewPartial);
    g_view_served.push_back(std::move(served_offs));
    g_fail_hint.push_back(0u);
    g_soft.emplace_back();
    g_module_span = std::max(g_module_span, view.size);
    g_relocatable = g_relocatable || !view.fixed_base;
    ++g_epoch;
    ++g_soft_epoch;
    if (rank > g_max_rank) g_max_rank = rank;
    if (rank > 0) g_instances.clear();
}

std::vector<CoveringModule> modules_covering(std::uint32_t pc) {
    std::vector<CoveringModule> out;
    for (std::size_t k = 0; k < g_modules.size(); ++k)
        if (g_kinds[k] == kModule && g_modules[k].fixed_base && pc - g_modules[k].fixed_base < g_modules[k].size) out.push_back({&g_modules[k], g_ranks[k], &g_soft[k]});
    return out;
}

bool window_reused(std::uint32_t base, std::uint32_t size) {
    for (std::size_t k = 0; k < g_modules.size(); ++k) {
        const ModuleInfo &m = g_modules[k];
        if (g_kinds[k] == kViewCovers && base >= m.fixed_base && base - m.fixed_base <= m.size && size <= m.size - (base - m.fixed_base) && loaded_at(m, m.fixed_base, &g_fail_hint[k])) return true;
    }
    return false;
}

bool module_in_place(const ModuleInfo &m) { return m.fixed_base && loaded_at(m, m.fixed_base); }

bool window_module_in_place(std::uint32_t pc) { return instance_for(pc) != nullptr; }

bool view_in_place(std::uint32_t pc, UnitFn unit) {
    for (std::size_t k = 0; k < g_modules.size(); ++k) {
        if (g_kinds[k] == kModule) continue;
        const ModuleInfo &m = g_modules[k];
        if (!m.fixed_base || pc - m.fixed_base >= m.size) continue;
        const UnitInfo *u = module_unit(m, pc - m.fixed_base);
        if (!u || u->function != unit) continue;
        const std::uint32_t off = pc - m.fixed_base;
        const auto &served = g_view_served[k];
        if (std::binary_search(served.begin(), served.end(), off) && loaded_at(m, m.fixed_base, &g_fail_hint[k])) return true;
    }
    return false;
}

int serving_rank(std::uint32_t pc) {
    if (const Instance *i = instance_for(pc, true)) return i->rank;
    return -1;
}

bool window_covered(std::uint32_t base, std::uint32_t size) {
    // A module that holds the range, whatever base it begins at (windows are steps of 16 KiB in one area, and a window inside a
    // translated one holds the same code).
    // A view that serves only part of its module (ee_live.cpp, add_view_module) does not count: the window still wants a translation of its own.
    for (std::size_t k = 0; k < g_modules.size(); ++k) {
        const ModuleInfo &m = g_modules[k];
        if (g_kinds[k] != kViewPartial && m.fixed_base && base >= m.fixed_base && base - m.fixed_base <= m.size && size <= m.size - (base - m.fixed_base) && loaded_at(m, m.fixed_base, &g_fail_hint[k])) return true;
    }
    return false;
}

std::string module_report(std::uint32_t pc) {
    std::size_t covering = 0, changed = 0;
    std::string example;
    for (std::size_t i = 0; i < g_modules.size(); ++i) {
        const ModuleInfo &m = g_modules[i];
        if (g_kinds[i] != kModule || !m.fixed_base || pc - m.fixed_base >= m.size) continue;   // views are said by ee_live.cpp itself
        ++covering;
        std::uint32_t bad = 0, first = 0;
        for (std::uint32_t k = 0; k < m.check_count; ++k)
            if (ld32(m.fixed_base + m.checks[2 * k]) != m.checks[2 * k + 1] && !bad++) first = m.checks[2 * k];
        if (!bad) continue;
        if (!changed++) {
            char text[160];
            std::snprintf(text, sizeof text, "; first of them: %s, %u of %u checks differ, the first at 0x%08X", m.name, bad, m.check_count, m.fixed_base + first);
            example = text;
        }
    }
    char text[96];
    std::snprintf(text, sizeof text, "%zu modules cover it, %zu of them are not in place", covering, changed);
    return text + example;
}

bool has_code(std::uint32_t pc) {
    const UnitInfo *u = unit_for(pc);
    if (u && u->entries[(pc - u->base) >> 2] != 0) return true;
    return instance_for(pc, true) != nullptr;
}

// Batch equivalent of has_code() for addresses inside [base, base + size).
// Evaluates each covering fixed-base module's check words at most once instead of
// once per address (and avoids per-address backward XFF scans), turning 20-45 s
// quadratic stalls in ee_live::pointers_into() / served_calls() into <5 ms.
void filter_served_addrs(std::vector<std::uint32_t> &addrs, std::uint32_t base, std::uint32_t size, bool keep_served) {
    if (addrs.empty()) return;
    const std::uint32_t end = base + size;
    // Some module has no fixed base: such a module is only found by the header before it (see instance_for()).
    const bool relocatable = std::any_of(g_modules.begin(), g_modules.end(), [](const ModuleInfo &m) { return !m.fixed_base; });
    // Validate existing instances overlapping [base, end) once.
    for (std::size_t k = 0; k < g_instances.size(); ++k) {
        Instance &i = g_instances[k];
        if (i.base >= end || i.base + i.module->size <= base) continue;
        if (!in_place(i)) {
            g_instances.erase(g_instances.begin() + static_cast<std::ptrdiff_t>(k));
            --k;
            ++g_soft_epoch;
        }
    }
    // Check each fixed-base module overlapping [base, end) at most once.
    for (int rank = g_max_rank; rank >= 0; --rank) {
        for (std::size_t k = 0; k < g_modules.size(); ++k) {
            const ModuleInfo &m = g_modules[k];
            if (g_ranks[k] != rank || !m.fixed_base) continue;
            if (m.fixed_base >= end || m.fixed_base + m.size <= base) continue;
            if (std::any_of(g_instances.begin(), g_instances.end(), [&](const Instance &i) { return i.module == &m; })) continue;
            if (loaded_at(m, m.fixed_base, &g_fail_hint[k])) add_instance(m.fixed_base, &m, rank, &g_soft[k]);
        }
    }
    // Collect active instances overlapping [base, end).
    std::vector<const Instance *> active;
    for (const Instance &i : g_instances)
        if (i.base < end && i.base + i.module->size > base) active.push_back(&i);

    std::vector<std::uint8_t> served(addrs.size(), 0);
    for (std::size_t n = 0; n < addrs.size(); ++n) {
        const std::uint32_t pc = addrs[n];
        const UnitInfo *u = unit_for(pc);
        if (u && u->entries[(pc - u->base) >> 2] != 0) {
            served[n] = 1;
            continue;
        }
        for (const Instance *inst : active) {
            if (pc - inst->base >= inst->module->size) continue;
            const UnitInfo *mu = nullptr;
            if (module_entry(*inst, pc, mu)) {
                served[n] = 1;
                break;
            }
        }
    }
    // A module without a fixed base (relocatable SNR2 / xff2) is only found by its header: ask has_code() for the addresses left, so the
    // answer stays the per-address one. Games with code windows alone skip this (relocatable is false). It runs after the loop above
    // because instance_for() adds and drops instances, which would leave the pointers in `active` dangling.
    if (relocatable)
        for (std::size_t n = 0; n < addrs.size(); ++n)
            if (!served[n]) served[n] = has_code(addrs[n]);
    std::size_t kept = 0;
    for (std::size_t n = 0; n < addrs.size(); ++n)
        if (static_cast<bool>(served[n]) == keep_served) addrs[kept++] = addrs[n];
    addrs.resize(kept);
}

// ---------------------------------------------------------------------------------------------------------------- the interpreter (interp.cpp)

namespace {

// PS2_INTERP_RANGE=lo,hi (hex) or "all". A plain struct the dispatcher tests directly, filled by read_dispatch_switches() at the start
// of main(): a constructor would read the environment when the program loads, before main() puts switches.txt in.
struct InterpRange {
    bool on = false;
    std::uint32_t lo = 0, hi = 0;
};
InterpRange g_forced;
bool g_force_tier1 = false;

}

void read_dispatch_switches() {
#ifndef __EMSCRIPTEN__
    InterpRange r;
    if (const char *s = std::getenv("PS2_INTERP_RANGE"); s && *s) {
        if (std::string(s) == "all") r = {true, 0, 0xFFFFFFFFu};
        else if (std::sscanf(s, "%x,%x", &r.lo, &r.hi) == 2) r.on = true;
    }
    if (r.on && !(g_forced.on && g_forced.lo == r.lo && g_forced.hi == r.hi))
        std::fprintf(stderr, "[interp] code entered in 0x%08X..0x%08X runs in the interpreter\n", r.lo, r.hi);
    g_forced = r;
    g_force_tier1 = ee::tier1::supported && os::env("PS2_EE_TIER1") == "all" && !r.on;
#endif
}

bool interp_forced_any() { return g_forced.on; }
bool interp_forced(std::uint32_t pc) { return g_forced.on && pc - g_forced.lo < g_forced.hi - g_forced.lo; }

bool async_for_misses() {
#ifdef __EMSCRIPTEN__
    return false;
#else
    static const bool on = [] {
        const char *s = std::getenv("PS2_EE_INTERP");
        return s && *s && std::string(s) != "0";
    }();
    // A headless port.sh exploration still needs its missing-code stop. Once live
    // translation has started, even absence of a compiler must not prevent tier 1.
    return on || (ee::tier1::supported && ee::live::started());
#endif
}

std::uint32_t modules_epoch() { return g_epoch; }

bool code_translated(std::uint32_t pc) { return !g_force_tier1 && !interp_forced(pc) && has_code(pc); }

bool same_image(std::uint32_t from, std::uint32_t target) {
    const std::uint32_t end = g_origin + static_cast<std::uint32_t>(g_index.size()) * g_unit_size;
    const bool a = from - g_origin < end - g_origin, b = target - g_origin < end - g_origin;
    if (a || b) return a && b;
    return (from > target ? from - target : target - from) < 0x400000u;
}

void call_quiet(Cpu &c, std::uint32_t target, std::uint32_t depth) {
    if (depth >= kMaxDepth) {
        c.pc = target;
        return;
    }
    if (!g_force_tier1 && !interp_forced(target) && !(target & kUnwind)) {
        const UnitInfo *u = unit_for(target);
        if (const std::uint16_t id = u ? u->entries[(target - u->base) >> 2] : 0) [[clang::musttail]] return u->function(c, id, depth);
        if (const Resolved r = resolve_instance(target, true); r.instance) {
            c.base = r.instance->base;
            hw::g_store_probe.changed = hw::g_store_probe.live = true;  // as in dispatch()
            [[clang::musttail]] return r.unit->function(c, r.entry, depth);
        }
        // Keep c.pc unchanged on a quiet call, including when a worker starts translating the target.
        if (async_for_misses()) {
#ifndef __EMSCRIPTEN__
            if (!snapshot::speculating() && ee::live::translate_missing_async(target)) [[clang::musttail]] return call_quiet(c, target, depth);
#endif
            [[clang::musttail]] return interpret_from(c, target, depth);
        }
        c.pc = target;
        [[clang::musttail]] return dispatch(c, 0u, depth);
    }
    [[clang::musttail]] return interpret_from(c, target, depth);
}

void interp_note_miss(std::uint32_t pc) {
#ifndef __EMSCRIPTEN__
    if (!snapshot::speculating() && !g_force_tier1 && async_for_misses()) ee::live::translate_missing_async(pc);
#else
    (void)pc;
#endif
}

void delay_slot_at(Cpu &c, std::uint32_t to);   // interp.cpp

void missing_code(Cpu &c, std::uint32_t pc) {
    record_miss(pc);
    char reason[64];
    std::snprintf(reason, sizeof reason, "missing code at 0x%08X (ra 0x%08X)", pc, c.r[31].w[0]);
    std::fprintf(stderr, "[ee] no translated code at 0x%08X (ra 0x%08X)\n", pc, c.r[31].w[0]);
    for (int i = 1; i < 32; i += 4)
        std::fprintf(stderr, "[ee]   r%-2d %08X %08X %08X %08X\n", i, c.r[i].w[0], c.r[i + 1].w[0], c.r[i + 2].w[0], i + 3 < 32 ? c.r[i + 3].w[0] : 0u);
    halt(reason);
    c.pc = pc | kUnwind;
}

void dispatch(Cpu &c, std::uint32_t entry, std::uint32_t depth) {
    // Translated code passes `to | 2` to have the instruction at c.pc run as a delay slot whose address it
    // only has at run time (a jr in a chain of branches in delay slots, codegen.cpp runtime_slot): no new function for the code to call,
    // so the headers it is built against and the builds of every game stay as they are.
    if (entry & 2u) [[unlikely]] return delay_slot_at(c, entry & ~3u);
    // `pending << 2 | 1`: translated code whose words changed under a synchronous handler goes on at c.pc in the interpreter, with the
    // plain instructions it ran in that block still to be charged (interp.hpp, interpret_from).
    if (entry & 1u) [[unlikely]] [[clang::musttail]] return interpret_from(c, entry, depth);
    const std::uint32_t pc = c.pc;
    if (pc & kUnwind) return;
    if (pc == kHandlerReturn || pc == kIdle) return;
    if (g_force_tier1 || (g_forced.on && interp_forced(pc))) [[clang::musttail]] return interpret(c, 0u, depth);
    const UnitInfo *u = unit_for(pc);
    const std::uint16_t id = u ? u->entries[(pc - u->base) >> 2] : 0;
    if (!id) {
        for (bool translated = false;; translated = true) {
            if (const Resolved r = resolve_instance(pc, true); r.instance) {
                c.base = r.instance->base;
                hw::g_store_probe.changed = hw::g_store_probe.live = true;  // its stores may not be seen (memory.hpp)
                // A tail call, as for the program's own units below: translated code comes here for every jump its unit does not serve, and
                // a plain call would keep this frame (224 bytes) until the game's function returns. A loop that jumps between a code window and
                // other code then grows the stack by that much a round and overflowed even the emulation thread's 64 MB (issue #114,
                // Medal of Honor: Vanguard's loader window; tests/dispatch_stack.cpp).
                [[clang::musttail]] return r.unit->function(c, r.entry, depth);
            }
#ifndef __EMSCRIPTEN__
            if (snapshot::speculating()) [[clang::musttail]] return interpret(c, 0u, depth);
            // Run tier 1 (or the interpreter) while tier 2 builds on a worker thread.
            // The call looks at what finished; when it brought code for pc, look again.
            if (async_for_misses()) {
                if (!translated && ee::live::translate_missing_async(pc)) continue;
                [[clang::musttail]] return interpret(c, 0u, depth);
            }
#endif
            // Only platforms without a first tier retain synchronous compilation.
            if constexpr (ee::tier1::supported) break;
            if (translated || !ee::live::translate_missing(pc)) break;
        }
        missing_code(c, pc);
        return;
    }
    // A tail call in every build (an optimised one made it one by itself, a debug build would not)
    [[clang::musttail]] return u->function(c, id, depth);
}

void call(Cpu &c, std::uint32_t target, std::uint32_t depth) {
    c.pc = target;
    if (depth >= kMaxDepth) return;
    [[clang::musttail]] return dispatch(c, 0, depth);
}

void bad_entry(Cpu &c, std::uint32_t unit_base) {
    std::fprintf(stderr, "[ee] bad entry into unit 0x%08X for pc 0x%08X\n", unit_base, c.pc);
    halt("bad entry");
    c.pc |= kUnwind;
}

void stop(Cpu &c, std::uint32_t pc, const char *what) {
    std::fprintf(stderr, "[ee] stopped at 0x%08X: %s\n", pc, what);
    halt(what);
    c.pc = pc | kUnwind;
}

void probe(Cpu &c, std::uint32_t pc) {
    std::fprintf(stderr, "[probe] 0x%08X a0 %08X a1 %08X a2 %08X a3 %08X ra %08X v0 %08X\n", pc, c.r[4].w[0], c.r[5].w[0], c.r[6].w[0],
                 c.r[7].w[0], c.r[31].w[0], c.r[2].w[0]);
}

void breakpoint(Cpu &c, std::uint32_t pc) {
    // Sony ERX import stubs lie in the program's text as `break 1; addiu $0, $0, <index>` and the loader turns them into `j <target>;
    // addiu $v1, $0, <index>` in memory (issue #314, Mana Khemia 2), where this unit does not look. When the word in memory is no break
    // any more, c.pc goes to it, and the translated code, which passed c.pc = pc + 4, goes on there in the interpreter (codegen.cpp). A
    // break in a delay slot (the compilers' check for a division by zero) does not pass that and stays as it was.
    if (c.pc == pc + 4u && (pc & 3u) == 0 && pc < kRamSize) {
        const std::uint32_t insn = ld32(pc);
        if ((insn >> 26) != 0u || (insn & 0x3Fu) != 0x0Du) {
            c.pc = pc;
            return;
        }
    }
    std::fprintf(stderr, "[ee] break at 0x%08X (ra 0x%08X)\n", pc, c.r[31].w[0]);
}

void trap(Cpu &c, std::uint32_t pc) {
    std::fprintf(stderr, "[ee] trap at 0x%08X (ra 0x%08X)\n", pc, c.r[31].w[0]);
}

}

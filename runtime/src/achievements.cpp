#include "ps2/achievements.hpp"
#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/os.hpp"
#include "ps2/state.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace ps2::achievements::json {

struct Value {
    enum class Type { Null, Bool, Int, Double, String, Array, Object };
    Type type = Type::Null;
    bool b = false;
    std::int64_t i = 0;
    double d = 0.0;
    std::string s;
    std::vector<Value> arr;
    std::map<std::string, Value> obj;

    bool is_int() const { return type == Type::Int; }
    bool is_string() const { return type == Type::String; }
    bool is_object() const { return type == Type::Object; }
    const Value *find(const std::string &key) const {
        if (type != Type::Object) return nullptr;
        auto it = obj.find(key);
        return it == obj.end() ? nullptr : &it->second;
    }
};

bool parse(std::string_view input, std::string_view filename, Value &out, std::string &err);
std::string stringify(const Value &v);

}  // namespace ps2::achievements::json

namespace ps2::achievements {

namespace {

inline constexpr std::uint32_t kMaxPayloadBytes = 8u << 20;  // 8 MiB
inline constexpr std::uint32_t kMaxSaveDataCount = 4096u;
inline constexpr std::uint32_t kMaxSaveKeyLen = 256u;
inline constexpr std::uint32_t kStateSchemaVersion = 1u;
inline constexpr std::size_t kMaxToastQueue = 128u;

// Strict lock order: g_write_mutex (outer) -> g_state_mutex (inner).
std::mutex g_write_mutex;
std::mutex g_state_mutex;

std::atomic<SaveMode> g_save_mode{SaveMode::Merge};
const Module *g_module = nullptr;

// Guarded by g_state_mutex:
std::uint64_t g_unlocked_mask_lo = 0;
std::uint64_t g_unlocked_mask_hi = 0;
std::uint64_t g_profile_mask_lo = 0;
std::uint64_t g_profile_mask_hi = 0;
std::map<std::string, std::string> g_unlocked_at;
std::map<std::string, std::int64_t> g_save_data;
std::deque<ToastEvent> g_toast_queue;
bool g_dirty = false;

// One-shot diagnostic tracking (hook thread only):
std::uint32_t g_current_hook_pc = 0;
bool g_in_hook = false;
std::set<std::uint32_t> g_warned_anchor_miss;
std::set<std::uint32_t> g_warned_anchor_mismatch;
std::set<std::uint64_t> g_warned_bad_region;
bool g_warned_empty_payload = false;

bool debug_enabled() {
    static const bool enabled = [] {
        const char *env = std::getenv("PS2_ACHIEVEMENTS_DEBUG");
        return env && env[0] == '1';
    }();
    return enabled;
}

std::string iso_utc_now() {
    const std::time_t now = std::time(nullptr);
    std::tm utc{};
#ifdef _WIN32
    gmtime_s(&utc, &now);
#else
    gmtime_r(&now, &utc);
#endif
    char buf[32]{};
    std::strftime(buf, sizeof buf, "%Y-%m-%dT%H:%M:%SZ", &utc);
    return buf;
}

std::string format_hex64(std::uint64_t v) {
    char buf[24]{};
    std::snprintf(buf, sizeof buf, "0x%016llx", static_cast<unsigned long long>(v));
    return buf;
}

bool parse_hex64(const std::string &s, std::uint64_t &out) {
    if (s.empty()) return false;
    char *endp = nullptr;
    const unsigned long long v = std::strtoull(s.c_str(), &endp, 0);
    if (!endp || *endp != '\0') return false;
    out = static_cast<std::uint64_t>(v);
    return true;
}

const TrophyDef *find_def(std::uint32_t id) {
    if (!g_module || !g_module->defs) return nullptr;
    for (std::size_t i = 0; i < g_module->def_count; ++i) {
        if (g_module->defs[i].id == id) return &g_module->defs[i];
    }
    return nullptr;
}

bool get_bit(std::uint64_t lo, std::uint64_t hi, std::uint32_t id) {
    if (id < 64u) return (lo & (1ull << id)) != 0;
    if (id < 128u) return (hi & (1ull << (id - 64u))) != 0;
    return false;
}

void set_bit(std::uint64_t &lo, std::uint64_t &hi, std::uint32_t id) {
    if (id < 64u) lo |= (1ull << id);
    else if (id < 128u) hi |= (1ull << (id - 64u));
}

const std::uint8_t *peek_ptr(std::uint32_t addr, std::size_t len) {
    if (addr == 0) return nullptr;
    // Scratchpad: 0x70000000..0x70003FFF
    if ((addr & 0xFFFFC000u) == 0x70000000u) {
        const std::size_t off = addr & 0x3FFFu;
        if (off + len <= kScratchpadSize) return ps2::g_spr + off;
        return nullptr;
    }
    // Main RAM & EE mirrors: top nibble 0x0, 0x2, 0x3, 0x8, 0xA
    const std::uint32_t hi = addr >> 28;
    if (hi == 0x0u || hi == 0x2u || hi == 0x3u || hi == 0x8u || hi == 0xAu) {
        const std::size_t off = addr & 0x0FFFFFFFu;
        if (off + len <= kRamSize) return ps2::g_ram + off;
        return nullptr;
    }
    if (g_in_hook) {
        const std::uint64_t key = (static_cast<std::uint64_t>(g_current_hook_pc) << 32) | hi;
        if (g_warned_bad_region.insert(key).second) {
            std::fprintf(stderr, "[achv] warn: hook pc=0x%08x read non-RAM/SPR address 0x%08x (returning 0)\n",
                         g_current_hook_pc, addr);
        }
    }
    return nullptr;
}

class BoundedReader : public state::Stream {
public:
    BoundedReader(const std::uint8_t *data, std::size_t size) : Stream(false), data_(data), size_(size) {}
    void bytes(void *dst, std::size_t n) override {
        if (n > size_ - pos_) throw std::runtime_error("achv inner read past payload_bytes");
        if (n > 0) std::memcpy(dst, data_ + pos_, n);
        pos_ += n;
    }
    std::size_t remaining() const override { return size_ - pos_; }
    std::size_t consumed() const { return pos_; }

private:
    const std::uint8_t *data_;
    std::size_t size_;
    std::size_t pos_ = 0;
};

}  // namespace

// --- Runtime methods ---

bool Runtime::unlock(std::uint32_t id) {
    if (id >= 128u) return false;
    std::lock_guard<std::mutex> lock(g_state_mutex);
    if (get_bit(g_unlocked_mask_lo, g_unlocked_mask_hi, id)) return false;
    set_bit(g_unlocked_mask_lo, g_unlocked_mask_hi, id);
    const std::string id_str = std::to_string(id);
    if (g_unlocked_at.find(id_str) == g_unlocked_at.end()) {
        g_unlocked_at[id_str] = iso_utc_now();
    }
    g_dirty = true;
    if (g_toast_queue.size() < kMaxToastQueue) {
        ToastEvent ev;
        ev.id = id;
        ev.grade = TrophyGrade::Unknown;
        ev.hidden = false;
        if (const TrophyDef *def = find_def(id)) {
            ev.title = def->title ? def->title : "";
            ev.desc = def->desc ? def->desc : "";
        }
        g_toast_queue.push_back(std::move(ev));
    }
    if (debug_enabled()) {
        std::fprintf(stderr, "[achv] unlocked trophy id=%u\n", id);
    }
    return true;
}

bool Runtime::is_unlocked(std::uint32_t id) const {
    if (id >= 128u) return false;
    std::lock_guard<std::mutex> lock(g_state_mutex);
    return get_bit(g_unlocked_mask_lo, g_unlocked_mask_hi, id);
}

bool Runtime::has_save_key(const std::string &key) const {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    return g_save_data.find(key) != g_save_data.end();
}

std::int64_t Runtime::get_save_int(const std::string &key, std::int64_t def) const {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    auto it = g_save_data.find(key);
    return it == g_save_data.end() ? def : it->second;
}

void Runtime::set_save_int(const std::string &key, std::int64_t value) {
    if (key.size() > kMaxSaveKeyLen) return;
    std::lock_guard<std::mutex> lock(g_state_mutex);
    if (g_save_data.find(key) == g_save_data.end() && g_save_data.size() >= kMaxSaveDataCount) return;
    g_save_data[key] = value;
}

void Runtime::mark_save_dirty() {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    g_dirty = true;
}

void Runtime::debug_log(const std::string &msg) const {
    if (debug_enabled()) {
        std::fprintf(stderr, "[achv] %s\n", msg.c_str());
    }
}

// --- Public API ---

void register_module(const Module &mod) {
    g_module = &mod;
}

bool has_module() {
    return g_module != nullptr;
}

void set_save_mode(SaveMode mode) {
    g_save_mode.store(mode, std::memory_order_relaxed);
}

void reset_transient() {
    if (g_module && g_module->reset_transient) {
        g_module->reset_transient();
    }
}

void on_vblank() {
    if (g_module && g_module->on_vblank) {
        Runtime rt;
        g_module->on_vblank(rt);
    }
}

void load_profile() {
    const std::string path = ps2::quick_folder("achievements.json");
    if (path.empty()) return;

    std::ifstream in(ps2::os::path(path), std::ios::binary);
    if (!in) return;

    std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    json::Value root;
    std::string err;
    if (!json::parse(content, path, root, err)) {
        std::fprintf(stderr, "[achv] warn: failed to parse profile: %s (using empty profile)\n", err.c_str());
        return;
    }
    if (!root.is_object()) {
        std::fprintf(stderr, "[achv] warn: %s: root must be an object (using empty profile)\n", path.c_str());
        return;
    }
    const json::Value *schema = root.find("schema");
    if (!schema || !schema->is_int() || schema->i != 1) {
        std::fprintf(stderr, "[achv] warn: %s: missing or unsupported schema version (using empty profile)\n", path.c_str());
        return;
    }

    std::uint64_t lo = 0, hi = 0;
    if (const json::Value *v = root.find("unlocked_mask_lo")) {
        if (v->is_string()) parse_hex64(v->s, lo);
    }
    if (const json::Value *v = root.find("unlocked_mask_hi")) {
        if (v->is_string()) parse_hex64(v->s, hi);
    }

    std::map<std::string, std::string> at;
    if (const json::Value *v = root.find("unlocked_at"); v && v->is_object()) {
        for (const auto &[k, val] : v->obj) {
            if (val.is_string()) at[k] = val.s;
        }
    }

    std::map<std::string, std::int64_t> sd;
    if (const json::Value *v = root.find("save_data"); v && v->is_object()) {
        for (const auto &[k, val] : v->obj) {
            if (val.is_int() && k.size() <= kMaxSaveKeyLen && sd.size() < kMaxSaveDataCount) {
                sd[k] = val.i;
            }
        }
    }

    std::lock_guard<std::mutex> lock(g_state_mutex);
    g_profile_mask_lo = lo;
    g_profile_mask_hi = hi;
    g_unlocked_mask_lo = lo;
    g_unlocked_mask_hi = hi;
    g_unlocked_at = std::move(at);
    g_save_data = std::move(sd);
    g_dirty = false;
}

void flush_profile(bool force) {
    const std::string path = ps2::quick_folder("achievements.json");
    if (path.empty()) return;

    // Outer lock: g_write_mutex
    std::unique_lock<std::mutex> write_lock(g_write_mutex, std::defer_lock);
    if (force) {
        write_lock.lock();
    } else if (!write_lock.try_lock()) {
        return;  // another flush is in progress; leave dirty set
    }

    // Inner lock: g_state_mutex (snapshot then release before disk I/O)
    json::Value root;
    root.type = json::Value::Type::Object;
    {
        std::lock_guard<std::mutex> state_lock(g_state_mutex);
        if (!force && !g_dirty) return;
        if (!g_dirty && g_profile_mask_lo == g_unlocked_mask_lo && g_profile_mask_hi == g_unlocked_mask_hi) return;

        // Monotone union: never erase earned trophies from disk.
        g_profile_mask_lo |= g_unlocked_mask_lo;
        g_profile_mask_hi |= g_unlocked_mask_hi;

        json::Value schema_v;
        schema_v.type = json::Value::Type::Int;
        schema_v.i = 1;
        root.obj.emplace("schema", std::move(schema_v));

        json::Value lo_v;
        lo_v.type = json::Value::Type::String;
        lo_v.s = format_hex64(g_profile_mask_lo);
        root.obj.emplace("unlocked_mask_lo", std::move(lo_v));

        json::Value hi_v;
        hi_v.type = json::Value::Type::String;
        hi_v.s = format_hex64(g_profile_mask_hi);
        root.obj.emplace("unlocked_mask_hi", std::move(hi_v));

        json::Value at_v;
        at_v.type = json::Value::Type::Object;
        for (const auto &[k, ts] : g_unlocked_at) {
            json::Value s;
            s.type = json::Value::Type::String;
            s.s = ts;
            at_v.obj.emplace(k, std::move(s));
        }
        root.obj.emplace("unlocked_at", std::move(at_v));

        json::Value sd_v;
        sd_v.type = json::Value::Type::Object;
        for (const auto &[k, val] : g_save_data) {
            json::Value iv;
            iv.type = json::Value::Type::Int;
            iv.i = val;
            sd_v.obj.emplace(k, std::move(iv));
        }
        root.obj.emplace("save_data", std::move(sd_v));

        g_dirty = false;
    }

    const std::string text = json::stringify(root);
    std::string why;
    if (!ps2::os::replace_file(path, text.data(), text.size(), &why)) {
        std::fprintf(stderr, "[achv] warn: failed to write %s: %s\n", path.c_str(), why.c_str());
        std::lock_guard<std::mutex> state_lock(g_state_mutex);
        g_dirty = true;
    }
}

void serialize_state(state::Stream &s) {
    if (s.saving()) {
        if (!g_module) {
            std::uint32_t payload_bytes = 0;
            s.pod(payload_bytes);
            return;
        }
        state::Writer payload;
        std::uint32_t schema = kStateSchemaVersion;
        payload.pod(schema);

        char game_id[32]{};
        if (g_module->game_id) {
            std::strncpy(game_id, g_module->game_id, sizeof(game_id) - 1);
        }
        payload.bytes(game_id, sizeof game_id);

        std::uint64_t lo = 0, hi = 0;
        std::vector<std::pair<std::string, std::int64_t>> sd_items;
        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            lo = g_unlocked_mask_lo;
            hi = g_unlocked_mask_hi;
            sd_items.reserve(g_save_data.size());
            for (const auto &[k, v] : g_save_data) {
                if (sd_items.size() >= kMaxSaveDataCount) break;
                if (k.size() > kMaxSaveKeyLen) continue;
                sd_items.emplace_back(k, v);
            }
        }
        payload.pod(lo);
        payload.pod(hi);

        std::uint32_t sd_count = static_cast<std::uint32_t>(sd_items.size());
        payload.pod(sd_count);
        for (const auto &[k, v] : sd_items) {
            std::string key = k;
            payload.str(key);
            std::int64_t val = v;
            payload.pod(val);
        }

        state::Writer transient;
        if (g_module->serialize_transient) {
            g_module->serialize_transient(transient);
        }
        std::uint32_t tr_bytes = static_cast<std::uint32_t>(transient.out.size());
        payload.pod(tr_bytes);
        if (!transient.out.empty()) {
            payload.bytes(transient.out.data(), transient.out.size());
        }

        std::uint32_t payload_bytes = static_cast<std::uint32_t>(payload.out.size());
        if (payload_bytes > kMaxPayloadBytes) {
            payload_bytes = 0;
            s.pod(payload_bytes);
            return;
        }
        s.pod(payload_bytes);
        s.bytes(payload.out.data(), payload.out.size());
        return;
    }

    // Loading path
    auto fault = [&s](const char *reason) {
        reset_transient();
        std::fprintf(stderr, "[achv] warn: corrupt/incompatible achv state (%s); skipping section\n", reason);
        s.seek_end_tag();
    };

    if (s.remaining() < 4 + 8) {
        fault("truncated payload_bytes");
        return;
    }
    std::uint32_t payload_bytes = 0;
    s.pod(payload_bytes);

    if (payload_bytes == 0) {
        reset_transient();
        if (!g_warned_empty_payload) {
            g_warned_empty_payload = true;
            std::fprintf(stderr, "[achv] info: state saved without trophy module; keeping loaded profile\n");
        }
        if (s.remaining() != 8) {
            fault("trailing bytes after empty achv payload");
        }
        return;
    }

    if (payload_bytes > kMaxPayloadBytes) {
        fault("payload_bytes exceeds 8 MiB cap");
        return;
    }
    if (s.remaining() < 8 || payload_bytes > s.remaining() - 8) {
        fault("payload_bytes exceeds remaining state size");
        return;
    }

    std::vector<std::uint8_t> raw(payload_bytes);
    s.bytes(raw.data(), payload_bytes);

    if (s.remaining() != 8) {
        fault("unexpected bytes between achv payload and end tag");
        return;
    }

    if (!g_module) {
        reset_transient();
        return;
    }

    try {
        BoundedReader br(raw.data(), raw.size());
        std::uint32_t schema = 0;
        br.pod(schema);
        if (schema != kStateSchemaVersion) {
            fault("unknown schema_version");
            return;
        }

        char game_id[32]{};
        br.bytes(game_id, sizeof game_id);
        char expected_id[32]{};
        if (g_module->game_id) {
            std::strncpy(expected_id, g_module->game_id, sizeof(expected_id) - 1);
        }
        if (std::memcmp(game_id, expected_id, sizeof game_id) != 0) {
            fault("game_id mismatch");
            return;
        }

        std::uint64_t lo = 0, hi = 0;
        br.pod(lo);
        br.pod(hi);

        std::uint32_t sd_count = 0;
        br.pod(sd_count);
        if (sd_count > kMaxSaveDataCount) {
            fault("save_data_count exceeds maximum");
            return;
        }
        std::map<std::string, std::int64_t> sd;
        for (std::uint32_t i = 0; i < sd_count; ++i) {
            std::uint32_t klen = 0;
            br.pod(klen);
            if (klen > kMaxSaveKeyLen || klen > br.remaining()) {
                fault("save_data key length invalid");
                return;
            }
            std::string key(klen, '\0');
            if (klen > 0) br.bytes(key.data(), klen);
            std::int64_t val = 0;
            br.pod(val);
            sd[std::move(key)] = val;
        }

        std::uint32_t tr_bytes = 0;
        br.pod(tr_bytes);
        if (tr_bytes > br.remaining()) {
            fault("transient_bytes exceeds remaining payload");
            return;
        }
        std::vector<std::uint8_t> tr_buf(tr_bytes);
        if (tr_bytes > 0) {
            br.bytes(tr_buf.data(), tr_bytes);
        }
        if (br.consumed() != raw.size()) {
            fault("consumed bytes != payload_bytes");
            return;
        }

        if (g_module->serialize_transient && tr_bytes > 0) {
            BoundedReader tr_reader(tr_buf.data(), tr_buf.size());
            g_module->serialize_transient(tr_reader);
        } else {
            reset_transient();
        }

        const SaveMode mode = g_save_mode.load(std::memory_order_relaxed);
        std::lock_guard<std::mutex> lock(g_state_mutex);
        if (mode == SaveMode::StrictSave) {
            g_unlocked_mask_lo = lo;
            g_unlocked_mask_hi = hi;
        } else {
            g_unlocked_mask_lo = lo | g_profile_mask_lo;
            g_unlocked_mask_hi = hi | g_profile_mask_hi;
        }
        if ((g_unlocked_mask_lo & ~g_profile_mask_lo) != 0 || (g_unlocked_mask_hi & ~g_profile_mask_hi) != 0) {
            g_dirty = true;
        }
        g_save_data = std::move(sd);
    } catch (const std::exception &e) {
        fault(e.what());
    }
}

bool pop_toast(ToastEvent &out) {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    if (g_toast_queue.empty()) return false;
    out = std::move(g_toast_queue.front());
    g_toast_queue.pop_front();
    return true;
}

std::vector<TrophyStatus> list_trophies() {
    std::vector<TrophyStatus> out;
    if (!g_module || !g_module->defs) return out;
    std::lock_guard<std::mutex> lock(g_state_mutex);
    out.reserve(g_module->def_count);
    for (std::size_t i = 0; i < g_module->def_count; ++i) {
        const TrophyDef &d = g_module->defs[i];
        TrophyStatus st;
        st.id = d.id;
        st.title = d.title ? d.title : "";
        st.desc = d.desc ? d.desc : "";
        st.unlocked = get_bit(g_unlocked_mask_lo, g_unlocked_mask_hi, d.id);
        out.push_back(std::move(st));
    }
    return out;
}

void enqueue_test_trophy(std::uint32_t id) {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    if (g_toast_queue.size() >= kMaxToastQueue) return;
    ToastEvent ev;
    ev.id = id;
    ev.grade = TrophyGrade::Unknown;
    ev.hidden = false;
    if (const TrophyDef *def = find_def(id)) {
        ev.title = def->title ? def->title : "";
        ev.desc = def->desc ? def->desc : "";
    }
    g_toast_queue.push_back(std::move(ev));
}

// --- Side-effect-free memory readers ---

std::uint8_t peek8(std::uint32_t addr) {
    const std::uint8_t *p = peek_ptr(addr, 1);
    return p ? *p : 0;
}

std::uint16_t peek16(std::uint32_t addr) {
    const std::uint8_t *p = peek_ptr(addr, 2);
    if (!p) return 0;
    std::uint16_t v = 0;
    std::memcpy(&v, p, sizeof v);
    return v;
}

std::uint32_t peek32(std::uint32_t addr) {
    const std::uint8_t *p = peek_ptr(addr, 4);
    if (!p) return 0;
    std::uint32_t v = 0;
    std::memcpy(&v, p, sizeof v);
    return v;
}

std::uint64_t peek64(std::uint32_t addr) {
    const std::uint8_t *p = peek_ptr(addr, 8);
    if (!p) return 0;
    std::uint64_t v = 0;
    std::memcpy(&v, p, sizeof v);
    return v;
}

std::string peek_str(std::uint32_t addr, std::size_t max_len) {
    std::string out;
    if (addr == 0) return out;
    out.reserve(std::min<std::size_t>(max_len, 64));
    for (std::size_t i = 0; i < max_len; ++i) {
        const std::uint8_t *p = peek_ptr(addr + static_cast<std::uint32_t>(i), 1);
        if (!p || *p == '\0') break;
        out.push_back(static_cast<char>(*p));
    }
    return out;
}

}  // namespace ps2::achievements

namespace ps2 {

void trophy_hook(Cpu &c, std::uint32_t pc) {
    using namespace achievements;
    if (!g_module || !g_module->dispatch) return;

    // Binary search g_module->anchors for pc
    const Module::Anchor *found = nullptr;
    if (g_module->anchors && g_module->anchor_count > 0) {
        std::size_t lo = 0, hi = g_module->anchor_count;
        while (lo < hi) {
            const std::size_t mid = lo + (hi - lo) / 2;
            const std::uint32_t mpc = g_module->anchors[mid].pc;
            if (mpc == pc) {
                found = &g_module->anchors[mid];
                break;
            }
            if (mpc < pc) lo = mid + 1;
            else hi = mid;
        }
    }

    if (!found) {
        if (g_warned_anchor_miss.insert(pc).second) {
            std::fprintf(stderr, "[achv] warn: trophy_hook pc=0x%08x not in anchor table\n", pc);
        }
        return;
    }

    const std::uint32_t actual = peek32(pc);
    if (actual != found->word) {
        if (g_warned_anchor_mismatch.insert(pc).second) {
            std::fprintf(stderr, "[achv] warn: anchor mismatch at pc=0x%08x (expected 0x%08x, got 0x%08x); hook disabled\n",
                         pc, found->word, actual);
        } else if (debug_enabled()) {
            std::fprintf(stderr, "[achv] debug: anchor mismatch at pc=0x%08x (expected 0x%08x, got 0x%08x)\n",
                         pc, found->word, actual);
        }
        return;
    }

    const bool prev_in = g_in_hook;
    const std::uint32_t prev_pc = g_current_hook_pc;
    g_in_hook = true;
    g_current_hook_pc = pc;

    Runtime rt;
    g_module->dispatch(c, pc, rt);

    g_in_hook = prev_in;
    g_current_hook_pc = prev_pc;
}

}  // namespace ps2

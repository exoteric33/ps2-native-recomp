#include "trophy_toast.hpp"

#include "overlay_font.hpp"
#include "quickmenu.hpp"
#include "ps2/achievements.hpp"
#include "ps2/disc_bundle.hpp"
#include "ps2/os.hpp"
#include "ps2/png_decode.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace trophy_toast {
namespace {

constexpr std::uint32_t kMaxIconWords = 256u * 256u;
constexpr std::size_t kMaxIconCache = 64u;
constexpr std::size_t kMaxJsonBytes = 1024u * 1024u;
constexpr int kMaxJsonDepth = 32;

std::uint32_t rgba(int r, int g, int b, int a) {
    return static_cast<std::uint32_t>(std::clamp(r, 0, 255)) |
           (static_cast<std::uint32_t>(std::clamp(g, 0, 255)) << 8) |
           (static_cast<std::uint32_t>(std::clamp(b, 0, 255)) << 16) |
           (static_cast<std::uint32_t>(std::clamp(a, 0, 255)) << 24);
}

std::string to_lower(std::string s) {
    for (char &c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool is_safe_rel_path(const std::string &path) {
    if (path.empty() || path.size() > 512) return false;
    if (path[0] == '/' || path[0] == '\\') return false;
    if (path.size() >= 2 && std::isalpha(static_cast<unsigned char>(path[0])) && path[1] == ':') return false;
    std::size_t i = 0;
    while (i < path.size()) {
        std::size_t j = path.find_first_of("/\\", i);
        if (j == std::string::npos) j = path.size();
        const std::string_view seg(path.data() + i, j - i);
        if (seg == "..") return false;
        i = j + 1;
    }
    return true;
}

std::string normalize_rel_path(const std::string &path) {
    std::string out = path;
    for (char &c : out)
        if (c == '\\') c = '/';
    return out;
}

bool parse_hex_color(const std::string &text, std::uint32_t &out) {
    if (text.empty() || text[0] != '#') return false;
    const std::string hex = text.substr(1);
    if (hex.size() != 6 && hex.size() != 8) return false;
    auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    auto byte_at = [&](std::size_t idx) -> int {
        const int hi = nibble(hex[idx]), lo = nibble(hex[idx + 1]);
        return (hi < 0 || lo < 0) ? -1 : (hi << 4) | lo;
    };
    const int r = byte_at(0), g = byte_at(2), b = byte_at(4);
    const int a = (hex.size() == 8) ? byte_at(6) : 255;
    if (r < 0 || g < 0 || b < 0 || a < 0) return false;
    out = rgba(r, g, b, a);
    return true;
}

// --- Minimal JSON parser (1 MiB cap, depth 32, duplicate key rejection) ---
struct JsonValue {
    enum class Type { Null, Bool, Int, String, Array, Object } type = Type::Null;
    bool b = false;
    std::int64_t i = 0;
    std::string s;
    std::vector<JsonValue> arr;
    std::map<std::string, JsonValue> obj;
};

struct JsonParser {
    std::string_view src;
    std::size_t pos = 0;
    int line = 1;
    std::string err;

    bool fail(const std::string &msg) {
        if (err.empty()) err = "line " + std::to_string(line) + ": " + msg;
        return false;
    }

    void skip_ws() {
        while (pos < src.size()) {
            const char c = src[pos];
            if (c == ' ' || c == '\t' || c == '\r') ++pos;
            else if (c == '\n') { ++pos; ++line; }
            else break;
        }
    }

    bool parse_string(std::string &out) {
        skip_ws();
        if (pos >= src.size() || src[pos] != '"') return fail("expected string");
        ++pos;
        out.clear();
        while (pos < src.size()) {
            const char c = src[pos++];
            if (c == '"') return true;
            if (c == '\\') {
                if (pos >= src.size()) return fail("unterminated escape");
                const char e = src[pos++];
                if (e == '"' || e == '\\' || e == '/') out += e;
                else if (e == 'b') out += '\b';
                else if (e == 'f') out += '\f';
                else if (e == 'n') out += '\n';
                else if (e == 'r') out += '\r';
                else if (e == 't') out += '\t';
                else if (e == 'u' && pos + 4 <= src.size()) {
                    pos += 4;
                    out += '?';
                } else return fail("invalid escape");
            } else {
                if (c == '\n') ++line;
                out += c;
            }
        }
        return fail("unterminated string");
    }

    bool parse_value(JsonValue &out, int depth) {
        if (depth > kMaxJsonDepth) return fail("nesting depth exceeds 32");
        skip_ws();
        if (pos >= src.size()) return fail("unexpected EOF");
        const char c = src[pos];
        if (c == '{') {
            ++pos;
            out.type = JsonValue::Type::Object;
            skip_ws();
            if (pos < src.size() && src[pos] == '}') { ++pos; return true; }
            for (;;) {
                std::string key;
                if (!parse_string(key)) return false;
                if (out.obj.count(key)) return fail("duplicate key '" + key + "'");
                skip_ws();
                if (pos >= src.size() || src[pos] != ':') return fail("expected ':'");
                ++pos;
                JsonValue val;
                if (!parse_value(val, depth + 1)) return false;
                out.obj.emplace(std::move(key), std::move(val));
                skip_ws();
                if (pos >= src.size()) return fail("unterminated object");
                if (src[pos] == '}') { ++pos; return true; }
                if (src[pos] != ',') return fail("expected ',' or '}'");
                ++pos;
            }
        }
        if (c == '[') {
            ++pos;
            out.type = JsonValue::Type::Array;
            skip_ws();
            if (pos < src.size() && src[pos] == ']') { ++pos; return true; }
            for (;;) {
                JsonValue val;
                if (!parse_value(val, depth + 1)) return false;
                out.arr.push_back(std::move(val));
                skip_ws();
                if (pos >= src.size()) return fail("unterminated array");
                if (src[pos] == ']') { ++pos; return true; }
                if (src[pos] != ',') return fail("expected ',' or ']'");
                ++pos;
            }
        }
        if (c == '"') {
            out.type = JsonValue::Type::String;
            return parse_string(out.s);
        }
        if (src.substr(pos, 4) == "true") { pos += 4; out.type = JsonValue::Type::Bool; out.b = true; return true; }
        if (src.substr(pos, 5) == "false") { pos += 5; out.type = JsonValue::Type::Bool; out.b = false; return true; }
        if (src.substr(pos, 4) == "null") { pos += 4; out.type = JsonValue::Type::Null; return true; }
        if (c == '-' || (c >= '0' && c <= '9')) {
            const std::size_t start = pos;
            if (src[pos] == '-') ++pos;
            while (pos < src.size() && std::isdigit(static_cast<unsigned char>(src[pos]))) ++pos;
            if (pos < src.size() && (src[pos] == '.' || src[pos] == 'e' || src[pos] == 'E'))
                return fail("non-integer number");
            const std::string num(src.substr(start, pos - start));
            char *endp = nullptr;
            const long long v = std::strtoll(num.c_str(), &endp, 10);
            if (!endp || *endp != '\0') return fail("invalid integer");
            out.type = JsonValue::Type::Int;
            out.i = static_cast<std::int64_t>(v);
            return true;
        }
        return fail("unexpected token");
    }
};

bool parse_json(const std::string &text, JsonValue &out, std::string &err) {
    if (text.size() > kMaxJsonBytes) {
        err = "line 1: size exceeds 1 MiB";
        return false;
    }
    JsonParser p{text};
    if (!p.parse_value(out, 0)) {
        err = p.err;
        return false;
    }
    p.skip_ws();
    if (p.pos != p.src.size()) {
        err = "line " + std::to_string(p.line) + ": trailing characters";
        return false;
    }
    return true;
}

bool read_file_bytes(const std::string &path, std::vector<std::uint8_t> &out) {
    std::ifstream f(ps2::os::path(path), std::ios::binary | std::ios::ate);
    if (!f) return false;
    const auto sz = f.tellg();
    if (sz < 0 || static_cast<std::size_t>(sz) > 64u * 1024u * 1024u) return false;
    out.resize(static_cast<std::size_t>(sz));
    f.seekg(0);
    return f.read(reinterpret_cast<char *>(out.data()), sz).good();
}

bool read_asset_bytes(const std::string &rel_or_name, const std::string &quick_name, std::vector<std::uint8_t> &out) {
    if (!quick_name.empty()) {
        const std::string qpath = ps2::quick_folder(quick_name.c_str());
        if (!qpath.empty() && read_file_bytes(qpath, out)) return true;
    }
    if (!is_safe_rel_path(rel_or_name)) return false;
    const std::string norm = normalize_rel_path(rel_or_name);
    const std::string qdir = ps2::quick_folder(".");
    if (!qdir.empty()) {
        const std::string disk = (std::filesystem::path(ps2::os::path(qdir)) / ps2::os::path(norm)).string();
        if (read_file_bytes(disk, out)) return true;
    }
    if (ps2::disc::read_bundle_asset(norm, out)) return true;
    if (norm.rfind("trophy-assets/", 0) != 0) {
        if (ps2::disc::read_bundle_asset("trophy-assets/" + norm, out)) return true;
    }
    return false;
}

// --- Configuration structures ---
struct GradeTheme {
    bool has_bg = false, has_border = false, has_accent = false, has_title = false, has_desc = false;
    std::uint32_t bg = 0, border = 0, accent = 0, title = 0, desc = 0;
    std::uint32_t symbol_color = rgba(212, 175, 55, 255);
    std::string symbol_path;
    std::string label;
};

struct Layout {
    std::string position = "top-right";
    int margin_x = 24, margin_y = 24;
    int offset_x = 0, offset_y = 0;
    int width = 430, height = 88;
    int padding = 12;
    int border_width = 1;
    int accent_width = 5;
    int scale = 1;
    int duration_ms = 9000;
    int fade_ms = 450;
    bool sound = true;

    std::uint32_t color_bg = rgba(0x16, 0x1B, 0x24, 0xC2);
    std::uint32_t color_border = rgba(0x9A, 0xA8, 0xBC, 0xEE);
    std::uint32_t color_accent = rgba(0x9A, 0xA8, 0xBC, 0xFF);
    std::uint32_t color_title = rgba(0xFF, 0xFF, 0xFF, 0xFF);
    std::uint32_t color_desc = rgba(0xC8, 0xD0, 0xDC, 0xFF);

    bool icon_enabled = true;
    int icon_size = 52;
    std::string icon_default_path = "trophy-assets/default.png";
    std::string icon_per_id_pattern = "trophy-assets/icons/{id}.png";

    bool grade_sym_enabled = true;
    std::string grade_sym_style = "builtin";  // builtin | png | auto | none
    std::string grade_sym_pos = "right";      // right | icon-corner | title-prefix
    int grade_sym_size = 28;
    bool grade_sym_label = true;

    GradeTheme grades[5];  // indexed by TrophyGrade
};

struct TrophyMeta {
    bool has_grade = false;
    ps2::achievements::TrophyGrade grade = ps2::achievements::TrophyGrade::Unknown;
    bool hidden = false;
    bool has_title = false;
    std::string title;
    bool has_desc = false;
    std::string desc;
    std::string icon_path;
};

struct CachedImage {
    std::uint32_t w = 0, h = 0;
    std::vector<std::uint32_t> rgba;
    bool valid = false;
};

// --- Module state ---
Layout g_layout;
std::map<std::uint32_t, TrophyMeta> g_meta;
std::unordered_map<std::string, CachedImage> g_icon_cache;
std::set<std::string> g_warned_paths;

std::deque<ps2::achievements::ToastEvent> g_pending;
bool g_showing = false;
ps2::achievements::ToastEvent g_current;
std::uint32_t g_elapsed_ms = 0;
std::uint32_t g_last_tick_ms = 0;
bool g_last_tick_init = false;
float g_last_alpha = -1.0f;
bool g_needs_redraw = false;
bool g_sound_trigger = false;

bool g_test_pending = false;
bool g_test_all = false;
bool g_test_grades = false;
std::uint32_t g_test_id = 0;
std::uint32_t g_init_ms = 0;

void init_default_grades(Layout &l) {
    using G = ps2::achievements::TrophyGrade;
    auto &u = l.grades[static_cast<std::size_t>(G::Unknown)];
    u.has_bg = u.has_border = u.has_accent = true;
    u.bg = rgba(0x16, 0x1B, 0x24, 0xC2);
    u.border = rgba(0x9A, 0xA8, 0xBC, 0xEE);
    u.accent = rgba(0x9A, 0xA8, 0xBC, 0xFF);
    u.symbol_color = rgba(0x9A, 0xA8, 0xBC, 0xFF);

    auto &b = l.grades[static_cast<std::size_t>(G::Bronze)];
    b.has_bg = b.has_border = b.has_accent = b.has_title = true;
    b.bg = rgba(0x24, 0x16, 0x0E, 0xC2);
    b.border = rgba(0xD9, 0x86, 0x43, 0xEE);
    b.accent = rgba(0xE0, 0x8B, 0x44, 0xFF);
    b.title = rgba(0xFF, 0xF0, 0xE0, 0xFF);
    b.symbol_color = rgba(0xE0, 0x8B, 0x44, 0xFF);
    b.symbol_path = "trophy-assets/grades/bronze.png";
    b.label = "BRONZE";

    auto &s = l.grades[static_cast<std::size_t>(G::Silver)];
    s.has_bg = s.has_border = s.has_accent = s.has_title = true;
    s.bg = rgba(0x17, 0x1F, 0x2A, 0xC2);
    s.border = rgba(0xCF, 0xD9, 0xE8, 0xEE);
    s.accent = rgba(0xD8, 0xE2, 0xF0, 0xFF);
    s.title = rgba(0xF2, 0xF7, 0xFF, 0xFF);
    s.symbol_color = rgba(0xD8, 0xE2, 0xF0, 0xFF);
    s.symbol_path = "trophy-assets/grades/silver.png";
    s.label = "SILVER";

    auto &g = l.grades[static_cast<std::size_t>(G::Gold)];
    g.has_bg = g.has_border = g.has_accent = g.has_title = true;
    g.bg = rgba(0x26, 0x1E, 0x0D, 0xC2);
    g.border = rgba(0xFF, 0xD5, 0x4F, 0xEE);
    g.accent = rgba(0xFF, 0xDA, 0x55, 0xFF);
    g.title = rgba(0xFF, 0xFB, 0xE0, 0xFF);
    g.symbol_color = rgba(0xFF, 0xD5, 0x4F, 0xFF);
    g.symbol_path = "trophy-assets/grades/gold.png";
    g.label = "GOLD";

    auto &p = l.grades[static_cast<std::size_t>(G::Platinum)];
    p.has_bg = p.has_border = p.has_accent = p.has_title = true;
    p.bg = rgba(0x0F, 0x1F, 0x2E, 0xC2);
    p.border = rgba(0x8A, 0xE8, 0xFF, 0xEE);
    p.accent = rgba(0x99, 0xEE, 0xFF, 0xFF);
    p.title = rgba(0xEC, 0xFA, 0xFF, 0xFF);
    p.symbol_color = rgba(0x8A, 0xE8, 0xFF, 0xFF);
    p.symbol_path = "trophy-assets/grades/platinum.png";
    p.label = "PLATINUM";
}

ps2::achievements::TrophyGrade parse_grade(const std::string &str) {
    using G = ps2::achievements::TrophyGrade;
    const std::string v = to_lower(str);
    if (v == "bronze" || v == "b") return G::Bronze;
    if (v == "silver" || v == "s") return G::Silver;
    if (v == "gold" || v == "g") return G::Gold;
    if (v == "platinum" || v == "p") return G::Platinum;
    return G::Unknown;
}

const char *grade_badge(ps2::achievements::TrophyGrade g) {
    using G = ps2::achievements::TrophyGrade;
    switch (g) {
    case G::Bronze: return "[B]";
    case G::Silver: return "[S]";
    case G::Gold: return "[G]";
    case G::Platinum: return "[P]";
    default: return "";
    }
}

void warn_bad_path_once(const std::string &path) {
    if (g_warned_paths.insert(path).second) {
        std::fprintf(stderr, "[trophy] rejected unsafe asset path: %s\n", path.c_str());
    }
}

bool load_layout_json() {
    std::vector<std::uint8_t> bytes;
    if (!read_asset_bytes("trophy-assets/layout.json", "achievements_ui.json", bytes)) return false;
    const std::string text(reinterpret_cast<const char *>(bytes.data()), bytes.size());
    JsonValue root;
    std::string err;
    if (!parse_json(text, root, err) || root.type != JsonValue::Type::Object) {
        std::fprintf(stderr, "[trophy] layout json parse failed: %s\n", err.empty() ? "root must be object" : err.c_str());
        return false;
    }

    Layout l;
    init_default_grades(l);

    const auto check_int = [&](const JsonValue &obj, const char *key, int min_v, int max_v, int &dst) -> bool {
        const auto it = obj.obj.find(key);
        if (it == obj.obj.end()) return true;
        if (it->second.type != JsonValue::Type::Int || it->second.i < min_v || it->second.i > max_v) {
            std::fprintf(stderr, "[trophy] layout rejected field '%s' (allowed [%d, %d])\n", key, min_v, max_v);
            return false;
        }
        dst = static_cast<int>(it->second.i);
        return true;
    };

    if (!check_int(root, "width", 64, 4096, l.width)) return false;
    if (!check_int(root, "height", 64, 4096, l.height)) return false;
    if (!check_int(root, "padding", 0, 64, l.padding)) return false;
    if (!check_int(root, "border_width", 0, 16, l.border_width)) return false;
    if (!check_int(root, "accent_width", 0, 16, l.accent_width)) return false;
    if (!check_int(root, "scale", 1, 2, l.scale)) return false;
    if (!check_int(root, "duration_ms", 250, 60000, l.duration_ms)) return false;
    if (!check_int(root, "fade_ms", 0, 5000, l.fade_ms)) return false;
    if (!check_int(root, "margin_x", -4096, 4096, l.margin_x)) return false;
    if (!check_int(root, "margin_y", -4096, 4096, l.margin_y)) return false;
    if (!check_int(root, "offset_x", -4096, 4096, l.offset_x)) return false;
    if (!check_int(root, "offset_y", -4096, 4096, l.offset_y)) return false;

    if (auto it = root.obj.find("position"); it != root.obj.end() && it->second.type == JsonValue::Type::String)
        l.position = to_lower(it->second.s);
    if (auto it = root.obj.find("sound"); it != root.obj.end() && it->second.type == JsonValue::Type::Bool)
        l.sound = it->second.b;

    if (auto it = root.obj.find("colors"); it != root.obj.end() && it->second.type == JsonValue::Type::Object) {
        const auto &c = it->second.obj;
        auto read_c = [&](const char *k, std::uint32_t &dst) {
            if (auto f = c.find(k); f != c.end() && f->second.type == JsonValue::Type::String)
                parse_hex_color(f->second.s, dst);
        };
        read_c("background", l.color_bg);
        read_c("border", l.color_border);
        read_c("accent", l.color_accent);
        read_c("title", l.color_title);
        read_c("description", l.color_desc);
    }

    if (auto it = root.obj.find("icon"); it != root.obj.end() && it->second.type == JsonValue::Type::Object) {
        const auto &ic = it->second;
        if (auto f = ic.obj.find("enabled"); f != ic.obj.end() && f->second.type == JsonValue::Type::Bool)
            l.icon_enabled = f->second.b;
        if (!check_int(ic, "size", 8, 256, l.icon_size)) return false;
        if (auto f = ic.obj.find("default_path"); f != ic.obj.end() && f->second.type == JsonValue::Type::String) {
            if (is_safe_rel_path(f->second.s)) l.icon_default_path = normalize_rel_path(f->second.s);
            else warn_bad_path_once(f->second.s);
        }
        if (auto f = ic.obj.find("per_id_pattern"); f != ic.obj.end() && f->second.type == JsonValue::Type::String) {
            if (is_safe_rel_path(f->second.s)) l.icon_per_id_pattern = normalize_rel_path(f->second.s);
            else warn_bad_path_once(f->second.s);
        }
    }

    if (auto it = root.obj.find("grade_symbol"); it != root.obj.end() && it->second.type == JsonValue::Type::Object) {
        const auto &gs = it->second;
        if (auto f = gs.obj.find("enabled"); f != gs.obj.end() && f->second.type == JsonValue::Type::Bool)
            l.grade_sym_enabled = f->second.b;
        if (auto f = gs.obj.find("style"); f != gs.obj.end() && f->second.type == JsonValue::Type::String)
            l.grade_sym_style = to_lower(f->second.s);
        if (auto f = gs.obj.find("position"); f != gs.obj.end() && f->second.type == JsonValue::Type::String)
            l.grade_sym_pos = to_lower(f->second.s);
        if (!check_int(gs, "size", 8, 256, l.grade_sym_size)) return false;
        if (auto f = gs.obj.find("show_label"); f != gs.obj.end() && f->second.type == JsonValue::Type::Bool)
            l.grade_sym_label = f->second.b;
    }

    if (auto it = root.obj.find("grades"); it != root.obj.end() && it->second.type == JsonValue::Type::Object) {
        for (const auto &[gname, gval] : it->second.obj) {
            if (gval.type != JsonValue::Type::Object) continue;
            const auto gr = parse_grade(gname);
            if (gr == ps2::achievements::TrophyGrade::Unknown) continue;
            auto &t = l.grades[static_cast<std::size_t>(gr)];
            const auto read_opt_c = [&](const char *k, bool &has, std::uint32_t &dst) {
                if (auto f = gval.obj.find(k); f != gval.obj.end() && f->second.type == JsonValue::Type::String) {
                    if (parse_hex_color(f->second.s, dst)) has = true;
                }
            };
            read_opt_c("background", t.has_bg, t.bg);
            read_opt_c("border", t.has_border, t.border);
            read_opt_c("accent", t.has_accent, t.accent);
            read_opt_c("title", t.has_title, t.title);
            read_opt_c("description", t.has_desc, t.desc);
            if (auto f = gval.obj.find("symbol_color"); f != gval.obj.end() && f->second.type == JsonValue::Type::String)
                parse_hex_color(f->second.s, t.symbol_color);
            if (auto f = gval.obj.find("symbol_path"); f != gval.obj.end() && f->second.type == JsonValue::Type::String) {
                if (is_safe_rel_path(f->second.s)) t.symbol_path = normalize_rel_path(f->second.s);
                else warn_bad_path_once(f->second.s);
            }
            if (auto f = gval.obj.find("label"); f != gval.obj.end() && f->second.type == JsonValue::Type::String)
                t.label = f->second.s;
        }
    }

    g_layout = std::move(l);
    return true;
}

void load_meta_json() {
    g_meta.clear();
    std::vector<std::uint8_t> bytes;
    if (!read_asset_bytes("trophy-assets/trophy_meta.json", "trophy_meta.json", bytes)) return;
    const std::string text(reinterpret_cast<const char *>(bytes.data()), bytes.size());
    JsonValue root;
    std::string err;
    if (!parse_json(text, root, err) || root.type != JsonValue::Type::Object) {
        std::fprintf(stderr, "[trophy] trophy_meta.json parse failed: %s\n", err.empty() ? "root must be object" : err.c_str());
        return;
    }
    const auto tr = root.obj.find("trophies");
    if (tr == root.obj.end() || tr->second.type != JsonValue::Type::Object) return;
    for (const auto &[id_str, val] : tr->second.obj) {
        if (val.type != JsonValue::Type::Object) continue;
        char *endp = nullptr;
        const unsigned long id = std::strtoul(id_str.c_str(), &endp, 10);
        if (!endp || *endp != '\0' || id > 127u) continue;
        TrophyMeta m;
        if (auto f = val.obj.find("grade"); f != val.obj.end() && f->second.type == JsonValue::Type::String) {
            m.grade = parse_grade(f->second.s);
            m.has_grade = true;
        }
        if (auto f = val.obj.find("hidden"); f != val.obj.end() && f->second.type == JsonValue::Type::Bool)
            m.hidden = f->second.b;
        if (auto f = val.obj.find("title"); f != val.obj.end() && f->second.type == JsonValue::Type::String) {
            m.title = f->second.s;
            m.has_title = true;
        }
        if (auto f = val.obj.find("desc"); f != val.obj.end() && f->second.type == JsonValue::Type::String) {
            m.desc = f->second.s;
            m.has_desc = true;
        }
        if (auto f = val.obj.find("icon"); f != val.obj.end() && f->second.type == JsonValue::Type::String) {
            if (is_safe_rel_path(f->second.s)) m.icon_path = normalize_rel_path(f->second.s);
            else warn_bad_path_once(f->second.s);
        }
        g_meta[static_cast<std::uint32_t>(id)] = std::move(m);
    }
}

const CachedImage *load_png_cached(const std::string &rel_path) {
    if (rel_path.empty()) return nullptr;
    if (!is_safe_rel_path(rel_path)) {
        warn_bad_path_once(rel_path);
        return nullptr;
    }
    const std::string norm = normalize_rel_path(rel_path);
    if (auto it = g_icon_cache.find(norm); it != g_icon_cache.end())
        return it->second.valid ? &it->second : nullptr;

    if (g_icon_cache.size() >= kMaxIconCache) {
        g_icon_cache.erase(g_icon_cache.begin());
    }

    CachedImage img;
    std::vector<std::uint8_t> bytes;
    if (read_asset_bytes(norm, "", bytes)) {
        std::string err;
        if (ps2::decode_png_rgba_bytes(bytes, kMaxIconWords, ps2::PngAlphaMode::Straight255, img.w, img.h, img.rgba, &err)) {
            img.valid = true;
        } else {
            std::fprintf(stderr, "[trophy] PNG decode failed (%s): %s\n", norm.c_str(), err.c_str());
        }
    }
    auto [it, _] = g_icon_cache.emplace(norm, std::move(img));
    return it->second.valid ? &it->second : nullptr;
}

std::string expand_icon_pattern(std::uint32_t id) {
    std::string out = g_layout.icon_per_id_pattern;
    const std::string token = "{id}";
    const std::size_t pos = out.find(token);
    if (pos != std::string::npos) out.replace(pos, token.size(), std::to_string(id));
    return out;
}

void blend_pixel(std::uint32_t &dst, std::uint32_t src) {
    const std::uint32_t sa = (src >> 24) & 0xFFu;
    if (sa == 0) return;
    if (sa == 255) { dst = src; return; }
    const std::uint32_t da = (dst >> 24) & 0xFFu;
    const std::uint32_t inv_sa = 255u - sa;
    const std::uint32_t out_a = sa + (da * inv_sa + 127u) / 255u;
    if (out_a == 0) { dst = 0; return; }
    auto ch = [&](int shift) -> std::uint32_t {
        const std::uint32_t sc = (src >> shift) & 0xFFu;
        const std::uint32_t dc = (dst >> shift) & 0xFFu;
        return std::min(255u, (sc * sa + dc * da * inv_sa / 255u + out_a / 2u) / out_a);
    };
    dst = ch(0) | (ch(8) << 8) | (ch(16) << 16) | (out_a << 24);
}

void blit_scaled(quickmenu::Picture &dst, const CachedImage &src, int dx, int dy, int dw, int dh) {
    if (!src.valid || src.w == 0 || src.h == 0 || dw <= 0 || dh <= 0) return;
    for (int y = 0; y < dh; ++y) {
        const int py = dy + y;
        if (py < 0 || py >= dst.height) continue;
        const std::uint32_t sy = static_cast<std::uint32_t>(std::min<int>(static_cast<int>(src.h) - 1, (y * static_cast<int>(src.h)) / dh));
        for (int x = 0; x < dw; ++x) {
            const int px = dx + x;
            if (px < 0 || px >= dst.width) continue;
            const std::uint32_t sx = static_cast<std::uint32_t>(std::min<int>(static_cast<int>(src.w) - 1, (x * static_cast<int>(src.w)) / dw));
            blend_pixel(dst.rgba[static_cast<std::size_t>(py) * dst.width + px], src.rgba[static_cast<std::size_t>(sy) * src.w + sx]);
        }
    }
}

std::uint32_t shade_color(std::uint32_t c, float factor, int alpha = -1) {
    const int r = static_cast<int>(std::clamp(static_cast<float>(c & 0xFFu) * factor, 0.0f, 255.0f));
    const int g = static_cast<int>(std::clamp(static_cast<float>((c >> 8) & 0xFFu) * factor, 0.0f, 255.0f));
    const int b = static_cast<int>(std::clamp(static_cast<float>((c >> 16) & 0xFFu) * factor, 0.0f, 255.0f));
    const int a = (alpha >= 0) ? alpha : static_cast<int>((c >> 24) & 0xFFu);
    return rgba(r, g, b, a);
}

void draw_builtin_cup(quickmenu::Canvas &c, int x, int y, int size, std::uint32_t color, ps2::achievements::TrophyGrade grade) {
    if (size < 8) return;
    using G = ps2::achievements::TrophyGrade;
    const int cx = x + size / 2;
    const int cup_w = std::max(6, size * 56 / 100);
    const int cup_h = std::max(6, size * 46 / 100);
    const int cup_x = cx - cup_w / 2;
    const int cup_y = y + std::max(2, size * 18 / 100);
    const std::uint32_t hi = rgba(255, 255, 255, 195);
    const std::uint32_t sh = shade_color(color, 0.62f, 255);
    const std::uint32_t mid = shade_color(color, 0.85f, 255);

    // Tier silhouette accents behind bowl
    if (grade == G::Silver) {
        // Double-ringed cup with handles
        const int hw = std::max(2, size / 8);
        const int hh = std::max(3, cup_h * 58 / 100);
        const int hy = cup_y + std::max(1, cup_h / 5);
        c.fill(cup_x - hw, hy, hw, 2, color);
        c.fill(cup_x - hw, hy + hh - 2, hw, 2, sh);
        c.fill(cup_x - hw, hy, 1, hh, color);
        c.fill(cup_x + cup_w, hy, hw, 2, color);
        c.fill(cup_x + cup_w, hy + hh - 2, hw, 2, sh);
        c.fill(cup_x + cup_w + hw - 1, hy, 1, hh, sh);
    } else if (grade == G::Gold) {
        // Winged cup
        const int w1 = std::max(3, size / 5);
        c.fill(cup_x - w1, cup_y, w1, 2, hi);
        c.fill(cup_x - w1 + 1, cup_y + 2, std::max(2, w1 - 1), 2, color);
        c.fill(cup_x - w1 + 2, cup_y + 4, std::max(1, w1 - 2), 2, sh);
        c.fill(cup_x + cup_w, cup_y, w1, 2, hi);
        c.fill(cup_x + cup_w, cup_y + 2, std::max(2, w1 - 1), 2, color);
        c.fill(cup_x + cup_w, cup_y + 4, std::max(1, w1 - 2), 2, sh);
    } else if (grade == G::Platinum) {
        // Soft diamond glow halo behind crown + handles
        const int gx = cx - 1, gy = std::max(y, cup_y - 4);
        c.fill(gx, gy, 2, 2, rgba(220, 250, 255, 180));
        const int hw = std::max(2, size / 8);
        c.fill(cup_x - hw, cup_y + 1, hw, std::max(3, cup_h / 2), color);
        c.fill(cup_x + cup_w, cup_y + 1, hw, std::max(3, cup_h / 2), color);
        // Crown
        const int cw = std::max(6, cup_w * 72 / 100);
        const int cx0 = cx - cw / 2;
        const int cy0 = std::max(y, cup_y - 4);
        c.fill(cx0, cy0 + 2, cw, 2, color);
        c.fill(cx0, cy0, 2, 2, hi);
        c.fill(cx - 1, cy0 - 1 >= y ? cy0 - 1 : cy0, 2, 3, hi);
        c.fill(cx0 + cw - 2, cy0, 2, 2, hi);
    }

    // Cup bowl with metallic shading
    c.fill(cup_x, cup_y, cup_w, cup_h, color);
    c.fill(cup_x, cup_y, cup_w, 1, hi);                                       // bright rim
    c.fill(cup_x + 1, cup_y + 1, std::max(1, cup_w / 4), std::max(1, cup_h - 2), hi);  // specular
    c.fill(cup_x + cup_w - std::max(1, cup_w / 4), cup_y + 1, std::max(1, cup_w / 4), std::max(1, cup_h - 1), sh);  // shadow
    c.fill(cup_x + 1, cup_y + cup_h - 1, std::max(1, cup_w - 2), 1, sh);      // bottom edge

    if (grade == G::Silver) {
        c.fill(cup_x, cup_y + cup_h / 3, cup_w, 1, hi);
        c.fill(cup_x, cup_y + cup_h * 2 / 3, cup_w, 1, hi);
    } else if (grade == G::Gold) {
        // Star center emblem
        const int sy = cup_y + cup_h / 2 - 1;
        c.fill(cx - 1, sy, 3, 2, hi);
        c.fill(cx, sy - 1, 1, 4, hi);
    } else if (grade == G::Platinum) {
        // Diamond center emblem
        const int dy = cup_y + cup_h / 2 - 1;
        c.fill(cx - 1, dy, 3, 2, rgba(255, 255, 255, 230));
        c.fill(cx, dy - 1, 1, 4, rgba(160, 240, 255, 220));
    }

    // Stem + stepped base
    const int stem_w = std::max(2, size / 7);
    const int stem_h = std::max(2, size / 6);
    c.fill(cx - stem_w / 2, cup_y + cup_h, stem_w, stem_h, mid);
    const int base_w = std::max(6, size * 56 / 100);
    const int base_h = std::max(2, size / 9);
    const int base_y = cup_y + cup_h + stem_h;
    c.fill(cx - base_w / 2, base_y, base_w, base_h, color);
    c.fill(cx - base_w / 2, base_y, base_w, 1, hi);
    c.fill(cx - base_w / 2, base_y + base_h - 1, base_w, 1, sh);
}

std::string sanitize_ascii(const std::string &s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        if (c >= 32 && c <= 126) out += static_cast<char>(c);
        else if (c == '\t' || c == '\n' || c == '\r') out += ' ';
        else out += '?';
    }
    return out;
}

std::string truncate_px(const std::string &s, int max_px, int scale) {
    const int char_w = 6 * scale;
    if (char_w <= 0 || max_px < char_w) return "";
    const std::size_t max_chars = static_cast<std::size_t>(max_px / char_w);
    if (s.size() <= max_chars) return s;
    if (max_chars <= 3) return s.substr(0, max_chars);
    return s.substr(0, max_chars - 3) + "...";
}

void apply_meta(ps2::achievements::ToastEvent &ev) {
    const auto it = g_meta.find(ev.id);
    if (it == g_meta.end()) return;
    const TrophyMeta &m = it->second;
    if (m.has_grade) ev.grade = m.grade;
    ev.hidden = m.hidden;
    if (m.has_title) ev.title = m.title;
    if (m.has_desc) ev.desc = m.desc;
    if (!m.icon_path.empty()) ev.icon_path = m.icon_path;
}

float cubic_ease_in_out(float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    return t < 0.5f ? 4.0f * t * t * t : 1.0f - std::pow(-2.0f * t + 2.0f, 3.0f) * 0.5f;
}

float current_alpha() {
    if (!g_showing) return 0.0f;
    const int dur = g_layout.duration_ms;
    const int fade = std::min(g_layout.fade_ms, dur / 2);
    if (fade <= 0) return 1.0f;
    const int t = static_cast<int>(g_elapsed_ms);
    if (t < fade) return cubic_ease_in_out(static_cast<float>(t) / static_cast<float>(fade));
    if (t > dur - fade) return cubic_ease_in_out(static_cast<float>(dur - t) / static_cast<float>(fade));
    return 1.0f;
}

float rounded_rect_sdf(float px, float py, float rx, float ry, float rw, float rh, float radius) {
    const float hx = rw * 0.5f - radius;
    const float hy = rh * 0.5f - radius;
    const float cx = rx + rw * 0.5f;
    const float cy = ry + rh * 0.5f;
    const float dx = std::fabs(px - cx) - hx;
    const float dy = std::fabs(py - cy) - hy;
    const float ox = std::max(dx, 0.0f);
    const float oy = std::max(dy, 0.0f);
    return std::sqrt(ox * ox + oy * oy) + std::min(std::max(dx, dy), 0.0f) - radius;
}

}  // namespace

void init() {
    g_layout = Layout{};
    init_default_grades(g_layout);
    g_meta.clear();
    g_icon_cache.clear();
    g_warned_paths.clear();
    g_pending.clear();
    g_showing = false;
    g_elapsed_ms = 0;
    g_last_tick_init = false;
    g_last_alpha = -1.0f;
    g_needs_redraw = false;
    g_sound_trigger = false;

    load_layout_json();
    load_meta_json();

    // Pre-decode default icon and configured grade icons
    if (g_layout.icon_enabled && !g_layout.icon_default_path.empty())
        load_png_cached(g_layout.icon_default_path);
    for (int i = 1; i <= 4; ++i) {
        if (!g_layout.grades[i].symbol_path.empty())
            load_png_cached(g_layout.grades[i].symbol_path);
    }

    // Check PS2_TEST_TROPHY=<id>|all|grades
    g_test_pending = false;
    g_test_all = false;
    g_test_grades = false;
    g_test_id = 0;
    const std::string env = ps2::os::env("PS2_TEST_TROPHY");
    if (!env.empty()) {
        const std::string low = to_lower(env);
        if (low == "all") {
            g_test_pending = true;
            g_test_all = true;
        } else if (low == "grades") {
            g_test_pending = true;
            g_test_grades = true;
        } else {
            char *endp = nullptr;
            const unsigned long id = std::strtoul(env.c_str(), &endp, 10);
            if (endp && *endp == '\0' && id <= 127u) {
                g_test_pending = true;
                g_test_id = static_cast<std::uint32_t>(id);
            }
        }
    }
    g_init_ms = 0;
}

void tick(std::uint32_t now_ms, bool blocked) {
    if (!g_last_tick_init) {
        g_last_tick_init = true;
        g_last_tick_ms = now_ms;
        g_init_ms = now_ms;
    }
    const std::uint32_t dt = now_ms - g_last_tick_ms;
    g_last_tick_ms = now_ms;

    if (g_test_pending && (now_ms - g_init_ms >= 1000u)) {
        g_test_pending = false;
        if (g_test_grades) {
            using G = ps2::achievements::TrophyGrade;
            const struct {
                std::uint32_t id;
                G grade;
                const char *title;
                const char *desc;
            } samples[4] = {
                {0u, G::Bronze, "Bronze Tier Preview", "Classic bronze cup emblem"},
                {1u, G::Silver, "Silver Tier Preview", "Double-ringed silver cup"},
                {2u, G::Gold, "Gold Tier Preview", "Winged gold cup with star"},
                {3u, G::Platinum, "Platinum Tier Preview", "Crowned platinum cup"},
            };
            for (const auto &s : samples) {
                ps2::achievements::ToastEvent ev;
                ev.id = s.id;
                ev.grade = s.grade;
                ev.title = s.title;
                ev.desc = s.desc;
                g_pending.push_back(std::move(ev));
            }
        } else if (g_test_all) {
            const auto all = ps2::achievements::list_trophies();
            for (const auto &t : all) ps2::achievements::enqueue_test_trophy(t.id);
        } else {
            ps2::achievements::enqueue_test_trophy(g_test_id);
        }
    }

    ps2::achievements::ToastEvent ev;
    while (ps2::achievements::pop_toast(ev)) {
        apply_meta(ev);
        g_pending.push_back(std::move(ev));
    }

    if (blocked) return;

    if (!g_showing) {
        if (!g_pending.empty()) {
            g_current = std::move(g_pending.front());
            g_pending.pop_front();
            g_showing = true;
            g_elapsed_ms = 0;
            g_last_alpha = -1.0f;
            g_needs_redraw = true;
            if (g_layout.sound) g_sound_trigger = true;
        }
        return;
    }

    g_elapsed_ms += dt;
    if (g_elapsed_ms >= static_cast<std::uint32_t>(g_layout.duration_ms)) {
        g_showing = false;
        g_elapsed_ms = 0;
        g_last_alpha = -1.0f;
        g_needs_redraw = true;
        if (!g_pending.empty()) {
            g_current = std::move(g_pending.front());
            g_pending.pop_front();
            g_showing = true;
            if (g_layout.sound) g_sound_trigger = true;
        }
        return;
    }

    const float a = current_alpha();
    if (std::fabs(a - g_last_alpha) > 0.01f) {
        g_last_alpha = a;
        g_needs_redraw = true;
    }
}

bool is_active() { return g_showing; }

bool needs_redraw() { return g_needs_redraw; }

bool consume_sound_trigger() {
    const bool v = g_sound_trigger;
    g_sound_trigger = false;
    return v;
}

std::vector<MenuRow> build_menu_rows(int &unlocked, int &total) {
    const auto list = ps2::achievements::list_trophies();
    unlocked = 0;
    total = static_cast<int>(list.size());
    std::vector<MenuRow> rows;
    rows.reserve(list.size());
    for (const auto &t : list) {
        if (t.unlocked) ++unlocked;
        MenuRow r;
        r.id = t.id;
        r.unlocked = t.unlocked;
        const auto it = g_meta.find(t.id);
        if (it != g_meta.end()) {
            const TrophyMeta &m = it->second;
            r.badge = grade_badge(m.grade);
            r.hidden = m.hidden;
            if (m.hidden && !t.unlocked) {
                r.title = "Hidden Trophy";
                r.desc = "";
            } else {
                r.title = m.has_title ? m.title : t.title;
                r.desc = m.has_desc ? m.desc : t.desc;
            }
        } else {
            r.title = t.title;
            r.desc = t.desc;
        }
        rows.push_back(std::move(r));
    }
    return rows;
}

bool load_icon_rgba(std::uint32_t id, bool grayscale, std::uint32_t size, std::vector<std::uint32_t> &out_rgba) {
    out_rgba.clear();
    if (size == 0 || size > 256u) return false;
    const CachedImage *icon = nullptr;
    if (const auto it = g_meta.find(id); it != g_meta.end() && !it->second.icon_path.empty()) {
        icon = load_png_cached(it->second.icon_path);
    }
    if (!icon) icon = load_png_cached(expand_icon_pattern(id));
    if (!icon) icon = load_png_cached(g_layout.icon_default_path);
    if (!icon || !icon->valid || icon->w == 0 || icon->h == 0) return false;

    out_rgba.resize(static_cast<std::size_t>(size) * size, 0u);
    for (std::uint32_t y = 0; y < size; ++y) {
        const std::uint32_t sy = std::min<std::uint32_t>(icon->h - 1u, (y * icon->h) / size);
        for (std::uint32_t x = 0; x < size; ++x) {
            const std::uint32_t sx = std::min<std::uint32_t>(icon->w - 1u, (x * icon->w) / size);
            std::uint32_t px = icon->rgba[static_cast<std::size_t>(sy) * icon->w + sx];
            if (grayscale) {
                const std::uint32_t r = px & 0xFFu;
                const std::uint32_t g = (px >> 8) & 0xFFu;
                const std::uint32_t b = (px >> 16) & 0xFFu;
                const std::uint32_t a = (px >> 24) & 0xFFu;
                const std::uint32_t luma = (77u * r + 150u * g + 29u * b) >> 8;
                px = luma | (luma << 8) | (luma << 16) | (a << 24);
            }
            out_rgba[static_cast<std::size_t>(y) * size + x] = px;
        }
    }
    return true;
}

void render_toast_card(int win_w, int win_h, const ps2::achievements::ToastEvent &toast, float alpha, int menu_theme, quickmenu::Picture &out) {
    if (win_w <= 0 || win_h <= 0) {
        out = quickmenu::Picture{};
        return;
    }

    const Layout &l = g_layout;
    const auto &pal = quickmenu::theme_palette(menu_theme);
    constexpr int kShadow = 4;
    constexpr float kRadius = 10.0f;
    const int card_w = std::min(l.width, win_w);
    const int card_h = std::min(l.height, win_h);
    const int w = std::min(card_w + kShadow * 2, win_w);
    const int h = std::min(card_h + kShadow * 2, win_h);
    const int ox = (w - card_w) / 2;
    const int oy = (h - card_h) / 2;
    const int pad = l.padding;
    const int bw = l.border_width;
    const int aw = l.accent_width;
    const int sc = l.scale;

    const int slide_y = static_cast<int>(std::lround((1.0f - alpha) * 8.0f));

    // Position
    int x = l.margin_x;
    int y = l.margin_y;
    if (l.position == "top-left") { x = l.margin_x; y = l.margin_y; }
    else if (l.position == "top-center") { x = (win_w - card_w) / 2; y = l.margin_y; }
    else if (l.position == "top-right") { x = win_w - card_w - l.margin_x; y = l.margin_y; }
    else if (l.position == "bottom-left") { x = l.margin_x; y = win_h - card_h - l.margin_y; }
    else if (l.position == "bottom-center") { x = (win_w - card_w) / 2; y = win_h - card_h - l.margin_y; }
    else if (l.position == "bottom-right") { x = win_w - card_w - l.margin_x; y = win_h - card_h - l.margin_y; }
    else if (l.position == "custom") { x = l.offset_x; y = l.offset_y; }
    x = std::clamp(x - ox, 0, std::max(0, win_w - w));
    y = std::clamp(y - oy + slide_y, 0, std::max(0, win_h - h));

    const auto &theme = l.grades[static_cast<std::size_t>(toast.grade)];
    const std::uint32_t col_border = theme.has_border ? theme.border : pal.border;
    const std::uint32_t col_accent = theme.has_accent ? theme.accent : l.color_accent;
    const std::uint32_t col_title  = theme.has_title  ? theme.title  : pal.title;
    const std::uint32_t col_desc   = theme.has_desc   ? theme.desc   : pal.dim;

    auto lerp_col = [](std::uint32_t a, std::uint32_t b, float t) -> std::uint32_t {
        const auto ch = [t](std::uint32_t x, std::uint32_t y) {
            return static_cast<int>(std::lround(static_cast<float>(x) + (static_cast<float>(y) - static_cast<float>(x)) * t));
        };
        return rgba(ch(a & 0xFFu, b & 0xFFu),
                    ch((a >> 8) & 0xFFu, (b >> 8) & 0xFFu),
                    ch((a >> 16) & 0xFFu, (b >> 16) & 0xFFu),
                    ch((a >> 24) & 0xFFu, (b >> 24) & 0xFFu));
    };

    out.width = w;
    out.height = h;
    out.x = x;
    out.y = y;
    out.rgba.assign(static_cast<std::size_t>(w) * h, 0u);

    // PlayStation Glass card: soft drop shadow, vertical ThemePalette gradient, rounded SDF border, grade accent bar, top sheen
    for (int py = 0; py < h; ++py) {
        const float v = std::clamp(static_cast<float>(py - oy) / static_cast<float>(std::max(1, card_h - 1)), 0.0f, 1.0f);
        std::uint32_t row_bg = 0;
        if (theme.has_bg) {
            const int br = static_cast<int>(theme.bg & 0xFFu);
            const int bg = static_cast<int>((theme.bg >> 8) & 0xFFu);
            const int bb = static_cast<int>((theme.bg >> 16) & 0xFFu);
            const int grad_a = static_cast<int>(std::lround(0xBD + (0xCC - 0xBD) * v));
            const float grad_shade = 1.08f - 0.16f * v;
            row_bg = shade_color(rgba(br, bg, bb, grad_a), grad_shade, grad_a);
        } else {
            row_bg = lerp_col(pal.panel_top, pal.panel_bot, v);
        }
        for (int px = 0; px < w; ++px) {
            const float d = rounded_rect_sdf(static_cast<float>(px) + 0.5f, static_cast<float>(py) + 0.5f,
                                             static_cast<float>(ox), static_cast<float>(oy),
                                             static_cast<float>(card_w), static_cast<float>(card_h), kRadius);
            std::uint32_t &dst = out.rgba[static_cast<std::size_t>(py) * w + px];
            // Soft outer drop shadow
            if (d > 0.0f) {
                if (d < static_cast<float>(kShadow)) {
                    const float sf = 1.0f - d / static_cast<float>(kShadow);
                    const int sa = static_cast<int>(std::lround(sf * sf * 92.0f));
                    if (sa > 0) dst = rgba(0, 0, 0, sa);
                }
                continue;
            }
            const float cov = std::clamp(0.5f - d, 0.0f, 1.0f);
            std::uint32_t pixel = row_bg;
            // Inner border ring
            if (bw > 0 && d > -static_cast<float>(bw)) {
                pixel = col_border;
            } else {
                // Left grade accent bar inside rounded mask
                if (aw > 0 && px >= ox + bw && px < ox + bw + aw) {
                    pixel = col_accent;
                }
                // 1 px subtle top inner glass sheen from ThemePalette
                if (py == oy + bw && px >= ox + bw + aw) {
                    blend_pixel(pixel, pal.sheen);
                }
            }
            const int pa = static_cast<int>(std::lround(static_cast<float>((pixel >> 24) & 0xFFu) * cov));
            dst = (pixel & 0x00FFFFFFu) | (static_cast<std::uint32_t>(pa) << 24);
        }
    }

    quickmenu::Canvas c{out};

    int text_left = ox + bw + aw + pad;
    int text_right = ox + card_w - bw - pad;

    // Achievement icon inside a themed rounded card frame
    if (l.icon_enabled) {
        const int isz = std::min({l.icon_size, std::max(8, card_h - 2 * pad), std::max(8, card_w / 3)});
        const int ix = text_left;
        const int iy = oy + (card_h - isz) / 2;
        const CachedImage *icon = nullptr;
        if (!toast.icon_path.empty()) icon = load_png_cached(toast.icon_path);
        if (!icon) icon = load_png_cached(expand_icon_pattern(toast.id));
        if (!icon) icon = load_png_cached(l.icon_default_path);
        if (icon) {
            blit_scaled(out, *icon, ix, iy, isz, isz);
        } else {
            // Rounded icon frame using ThemePalette card_bg & card_border
            for (int py = iy; py < iy + isz; ++py) {
                for (int px = ix; px < ix + isz; ++px) {
                    const float d = rounded_rect_sdf(static_cast<float>(px) + 0.5f, static_cast<float>(py) + 0.5f,
                                                     static_cast<float>(ix), static_cast<float>(iy),
                                                     static_cast<float>(isz), static_cast<float>(isz), 6.0f);
                    if (d <= 0.0f) {
                        const std::uint32_t fc = (d > -1.0f) ? pal.card_border : pal.card_bg;
                        out.rgba[static_cast<std::size_t>(py) * w + px] = fc;
                    }
                }
            }
            quickmenu::draw_trophy_cup(out, ix + 5, iy + 5, std::max(8, isz - 10), theme.symbol_color);
        }
        text_left += isz + pad;
    }

    // Grade symbol on right column
    const bool draw_sym = l.grade_sym_enabled && l.grade_sym_style != "none";
    if (draw_sym && l.grade_sym_pos == "right") {
        const int ssz = std::min({l.grade_sym_size, std::max(8, card_h - 2 * pad - (l.grade_sym_label ? 12 : 0))});
        const int lbl_px = 10;
        const int lw = (l.grade_sym_label && !theme.label.empty()) ? quickmenu::measure_ui_text(lbl_px, false, theme.label) : 0;
        const int col_w = std::max(ssz, lw);
        const int sx = text_right - col_w + (col_w - ssz) / 2;
        const int sy = oy + (card_h - ssz - (lw > 0 ? 12 : 0)) / 2;
        const CachedImage *sym_png = nullptr;
        if (l.grade_sym_style == "png" || l.grade_sym_style == "auto") {
            sym_png = load_png_cached(theme.symbol_path);
        }
        if (sym_png) blit_scaled(out, *sym_png, sx, sy, ssz, ssz);
        else quickmenu::draw_trophy_cup(out, sx, sy, ssz, theme.symbol_color);
        if (lw > 0) {
            const int lx = text_right - col_w + (col_w - lw) / 2;
            quickmenu::draw_ui_text(out, lx, sy + ssz + 2, lbl_px, false, theme.label, theme.symbol_color);
        }
        text_right -= col_w + pad;
    }

    // Header ("TROPHY UNLOCKED"), title, and description using Quick Menu anti-aliased Segoe UI font
    const int avail_w = std::max(0, text_right - text_left);
    const int hdr_px = 10;
    const int title_px = (sc >= 2) ? 16 : 14;
    const int desc_px = (sc >= 2) ? 13 : 12;
    const std::string title = sanitize_ascii(toast.title);
    const std::string desc = sanitize_ascii(toast.desc);
    const int gap = 2;
    const int total_text_h = hdr_px + gap + title_px + (desc.empty() ? 0 : gap + desc_px);
    const int ty = oy + std::max(bw + 2, (card_h - total_text_h) / 2);
    quickmenu::draw_ui_text(out, text_left, ty, hdr_px, true, "TROPHY UNLOCKED", col_accent, avail_w);
    quickmenu::draw_ui_text(out, text_left, ty + hdr_px + gap, title_px, true, title, col_title, avail_w);
    if (!desc.empty()) {
        quickmenu::draw_ui_text(out, text_left, ty + hdr_px + gap + title_px + gap, desc_px, false, desc, col_desc, avail_w);
    }

    // Apply cubic ease-in-out fade envelope
    if (alpha < 0.999f) {
        const std::uint32_t mul = static_cast<std::uint32_t>(std::clamp(alpha * 255.0f, 0.0f, 255.0f));
        for (std::uint32_t &px : out.rgba) {
            const std::uint32_t a = ((px >> 24) * mul + 127u) / 255u;
            px = (px & 0x00FFFFFFu) | (a << 24);
        }
    }
}

void draw(int win_w, int win_h, quickmenu::Picture &out, int menu_theme) {
    g_needs_redraw = false;
    if (!g_showing || win_w <= 0 || win_h <= 0) {
        out = quickmenu::Picture{};
        return;
    }
    render_toast_card(win_w, win_h, g_current, current_alpha(), menu_theme, out);
}

void draw_preview(int win_w, int win_h, const std::string &title, const std::string &desc, const std::string &grade, int menu_theme, quickmenu::Picture &out) {
    ps2::achievements::ToastEvent t;
    t.title = title;
    t.desc = desc;
    const std::string g = to_lower(grade);
    using G = ps2::achievements::TrophyGrade;
    if (g == "silver") t.grade = G::Silver;
    else if (g == "gold") t.grade = G::Gold;
    else if (g == "platinum") t.grade = G::Platinum;
    else t.grade = G::Bronze;
    render_toast_card(win_w, win_h, t, 1.0f, menu_theme, out);
}

}  // namespace trophy_toast

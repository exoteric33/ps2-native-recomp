// No game data: the names texture dumps and replacements go by (PS2_TEX_DUMP, PS2_TEX_OVERRIDES, classic renderer).
// A game may send a 96x96 8-bit texture as a 48x48 PSMCT32 picture and draw it as 128x128, with other textures in the padding. Its name has to stay
// the same whatever lies next to it, and folders made with the old names (all bytes of the 128x128) have to go on working.
// Also the loading of replacements in the background (PS2_TEX_ASYNC).
// ninja ps2texnamestest; ps2texnamestest [scale]. Needs a graphics adapter (without one it says so and returns 0).
#include "gs/gs.hpp"
#include "gs/gpu/gpu.hpp"
#include "gs/gpu/xxh3.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <thread>
#include <vector>

using namespace ps2::gs;
using namespace std::string_literals;
namespace fs = std::filesystem;

namespace {

int failed = 0;
fs::path folder;

void check(bool ok, const std::string &what) {
    std::printf("  %s  %s\n", ok ? "ok  " : "FAIL", what.c_str());
    failed += !ok;
}

void set_env(const char *name, const std::string &value) {
#ifdef _WIN32
    _putenv_s(name, value.c_str());
#else
    setenv(name, value.c_str(), 1);
#endif
}

// ---- The names worked out outside the runtime, as somebody with only the game's files would
std::uint64_t content_key(const std::uint8_t *p, std::size_t n) {
    std::uint64_t h = static_cast<std::uint64_t>(n) * 0x9E3779B97F4A7C15ull, v = 0;
    const auto mix = [&h](std::uint64_t x) {
        h ^= x + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
        h *= 0xBF58476D1CE4E5B9ull;
    };
    const std::size_t step = std::max<std::size_t>(8, (n / 64) & ~static_cast<std::size_t>(7));
    for (std::size_t i = 0; i + 8 <= n; i += step) {
        std::memcpy(&v, p + i, 8);
        mix(v);
    }
    std::memcpy(&v, p + n - 8, 8);
    mix(v);
    return h;
}

std::uint64_t mix64(std::uint64_t a, std::uint64_t b) {
    std::uint64_t z = a ^ (b + 0x9E3779B97F4A7C15ull + (a << 6) + (a >> 2));
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

using Palette = std::array<std::uint32_t, 256>;
using Bytes = std::vector<std::uint8_t>;

std::uint64_t with_palette(std::uint64_t base, const Palette &p) {
    std::uint64_t h = 0xcbf29ce484222325ull;
    for (const std::uint32_t c : p) h = (h ^ c) * 0x100000001b3ull;
    return mix64(base, h);
}

// ---- The made-up game
struct Sent {  // a picture sent to graphics memory
    std::uint32_t psm, w, h, dbw;
};
constexpr Sent kFace{PSMCT32, 48, 48, 1};  // 96x96 at 8 bits
struct Tex {                               // how it is drawn
    std::uint32_t psm = PSMT8, tw = 7, th = 7, tbw = 2;
    float u0 = 0, v0 = 0, u1 = 96, v1 = 96;
    bool perspective = false;
};
constexpr std::uint32_t kPalBp = 0x3F00;
State gs{};
Palette palette{};

Bytes picture(std::uint32_t seed, std::size_t n) {
    Bytes out(n);
    std::uint32_t x = seed * 2654435761u + 1u;
    for (auto &b : out) {
        x ^= x << 13, x ^= x >> 17, x ^= x << 5;
        b = static_cast<std::uint8_t>(x >> 11);
    }
    return out;
}

std::uint32_t bits_of(std::uint32_t psm) { return psm == PSMCT32 ? 32 : psm == PSMCT16 ? 16 : psm == PSMT8 ? 8 : 4; }

// `pieces`: how many parts of the data arrive one after the other. The software copy in memory() follows, for the old names.
void send(std::uint32_t bp, const Sent &s, const Bytes &data, std::uint32_t x = 0, std::uint32_t y = 0, int pieces = 1) {
    gs.bitbltbuf = (std::uint64_t{bp} << 32) | (std::uint64_t{s.dbw} << 48) | (std::uint64_t{s.psm} << 56);
    gs.trxpos = (std::uint64_t{x} << 32) | (std::uint64_t{y} << 48);
    gs.trxreg = s.w | (std::uint64_t{s.h} << 32);
    gpu::image_begin(gs);
    const std::size_t part = (data.size() / static_cast<std::size_t>(pieces) + 15) & ~std::size_t{15};
    for (std::size_t at = 0; at < data.size(); at += part) gpu::image_data(data.data() + at, std::min(part, data.size() - at));
    const std::uint32_t bits = bits_of(s.psm);
    for (std::uint32_t j = 0; j < s.h; ++j)
        for (std::uint32_t i = 0; i < s.w; ++i) {
            const std::size_t bit = (std::size_t{j} * s.w + i) * bits;
            std::uint32_t v = 0;
            std::memcpy(&v, data.data() + bit / 8, bits < 8 ? 1 : bits / 8);
            if (bits == 4) v = (v >> (bit & 7u)) & 15u;
            write_pixel(s.psm, bp, s.dbw, x + i, y + j, v);
        }
}

std::uint64_t tex0(std::uint32_t bp, const Tex &t) {
    return bp | (std::uint64_t{t.tbw} << 14) | (std::uint64_t{t.psm} << 20) | (std::uint64_t{t.tw} << 26) | (std::uint64_t{t.th} << 30) | (1ull << 34) |
           (1ull << 35) | (std::uint64_t{kPalBp} << 37) | (1ull << 61);
}

void use_palette(std::uint32_t seed) {
    const Bytes raw = picture(seed, 1024);
    std::memcpy(palette.data(), raw.data(), 1024);
    Bytes sent(1024);
    for (std::uint32_t k = 0; k < 256; ++k) {  // the order palettes lie in memory in (CSM1)
        const std::uint32_t at = (k & ~0x18u) | ((k & 8u) << 1) | ((k & 16u) >> 1);
        std::memcpy(sent.data() + at * 4, &palette[k], 4);
    }
    send(kPalBp, {PSMCT32, 16, 16, 1}, sent);
    gpu::load_clut(tex0(0, {}), 0);
}

void draw(std::uint32_t bp, const Tex &t, bool into_texture = false) {
    State s = gs;
    s.prim = (t.perspective ? 3u : 0x106u) | 0x10u;
    s.prmodecont = 1;
    s.colclamp = 1;
    Context &c = s.ctx[0];
    c = Context{};
    c.frame = (into_texture ? bp / 32 : 0) | (4ull << 16) | (std::uint64_t{PSMCT32} << 24);
    c.zbuf = 0x1F0ull | (1ull << 32);
    c.scissor = (255ull << 16) | (255ull << 48);
    c.test = (1ull << 16) | (1ull << 17);
    c.tex0 = tex0(bp, t);
    if (into_texture) s.prim &= ~0x10ull;
    Vertex v[3] = {};
    for (Vertex &p : v) p.r = p.g = p.b = p.a = 0x80, p.q = 1.0f;
    ++g_setup_generation;
    if (t.perspective) {
        const float at[3][5] = {{0, 0, t.u0, t.v0, 1.0f}, {128, 0, t.u1, t.v0, 0.25f}, {0, 128, t.u0, t.v1, 0.5f}};
        for (int i = 0; i < 3; ++i) {
            v[i].x = static_cast<std::uint32_t>(at[i][0] * 16), v[i].y = static_cast<std::uint32_t>(at[i][1] * 16);
            v[i].q = at[i][4];
            v[i].s = at[i][2] / static_cast<float>(1u << t.tw) * at[i][4];
            v[i].t = at[i][3] / static_cast<float>(1u << t.th) * at[i][4];
        }
        gpu::draw(s, v, 3);
    } else {
        v[1].x = v[1].y = 128 * 16;
        v[0].u = static_cast<std::uint16_t>(t.u0 * 16), v[0].v = static_cast<std::uint16_t>(t.v0 * 16);
        v[1].u = static_cast<std::uint16_t>(t.u1 * 16), v[1].v = static_cast<std::uint16_t>(t.v1 * 16);
        gpu::draw(s, v, 2);
    }
    gpu::flush();
}

// The old name's bytes: the whole power-of-two region.
std::uint64_t region_key(std::uint32_t bp, const Tex &t) {
    const std::uint32_t w = 1u << t.tw, h = 1u << t.th;
    Bytes out(std::size_t{w} * h * bits_of(t.psm) / 8);
    for (std::uint32_t y = 0; y < h; ++y)
        for (std::uint32_t x = 0; x < w; ++x) {
            const std::uint32_t p = read_pixel(t.psm, bp, t.tbw, x, y);
            const std::size_t i = std::size_t{y} * w + x;
            if (t.psm == PSMT8) out[i] = static_cast<std::uint8_t>(p);
            else out[i / 2] |= static_cast<std::uint8_t>(p << (i & 1u ? 4 : 0));
        }
    return content_key(out.data(), out.size());
}

std::uint64_t own_key(const Bytes &data, const Tex &t, const Sent &s) {
    return mix64(gpu::xxh3::hash(data.data(), data.size()), t.psm | (t.tw << 8) | (t.th << 16) | (std::uint64_t{s.w} << 24) | (std::uint64_t{s.psm} << 40));
}

std::set<std::uint64_t> files() {
    std::set<std::uint64_t> out;
    for (const auto &e : fs::directory_iterator(folder))
        if (e.path().extension() == ".png") out.insert(std::strtoull(e.path().stem().string().c_str(), nullptr, 16));
    return out;
}

// The game paints a flat box (every byte 0x80) into the memory at a page's start, over whatever lies there.
void paint(std::uint32_t bp, std::uint32_t psm, std::uint32_t fbw, std::uint32_t x0, std::uint32_t y0, std::uint32_t x1, std::uint32_t y1) {
    State s = gs;
    s.prim = 0x106u;
    s.prmodecont = 1;
    s.colclamp = 1;
    Context &c = s.ctx[0];
    c = Context{};
    c.frame = (bp / 32) | (std::uint64_t{fbw} << 16) | (std::uint64_t{psm} << 24);
    c.zbuf = 0x1F0ull | (1ull << 32);
    c.scissor = (1023ull << 16) | (1023ull << 48);
    c.test = (1ull << 16) | (1ull << 17);
    Vertex v[2] = {};
    for (Vertex &p : v) p.r = p.g = p.b = p.a = 0x80, p.q = 1.0f;
    v[0].x = x0 * 16, v[0].y = y0 * 16, v[1].x = x1 * 16, v[1].y = y1 * 16;
    ++g_setup_generation;
    gpu::draw(s, v, 2);
    gpu::flush();
}

std::string hex(std::uint64_t k) {
    char s[20];
    std::snprintf(s, sizeof s, "%016llx", static_cast<unsigned long long>(k));
    return s;
}

// Draws and gives the names of the pictures the dump added.
std::vector<std::uint64_t> fresh(std::uint32_t bp, const Tex &t) {
    const auto before = files();
    draw(bp, t);
    std::vector<std::uint64_t> out;
    for (const std::uint64_t k : files())
        if (!before.count(k)) out.push_back(k);
    return out;
}

void same(std::uint32_t bp, const Tex &t, const char *what) {
    const auto n = fresh(bp, t);
    check(n.empty(), std::string(what) + (n.empty() ? ": the same name" : ": another name, " + hex(n[0])));
}

void named(std::uint32_t bp, const Tex &t, std::uint64_t want, const char *what) {
    const auto n = fresh(bp, t);
    check(n.size() == 1 && n[0] == want, std::string(what) + ": " + (n.empty() ? "no new name" : hex(n[0])) + ", expected " + hex(want));
}

// What else lies in the 128x128: seven small textures with addresses of their own, right of the 96x96 and below it.
void neighbours(std::uint32_t bp, std::uint32_t seed) {
    for (const std::uint32_t block : {20u, 28u, 52u, 40u, 44u, 56u, 60u}) send(bp + block, {PSMCT32, 16, 16, 1}, picture(seed * 64 + block, 1024));
}

void empty_memory() {
    std::memset(memory(), 0, kMemorySize);
    gpu::write_state(std::vector<std::uint32_t>(kMemorySize / 4), 1, std::vector<std::uint32_t>(512));
}

void save_and_load() {
    std::vector<std::uint32_t> vram, clut;
    std::uint32_t scale = 1;
    gpu::read_state(vram, scale, clut);
    gpu::write_state(vram, scale, clut);
}

void dump_checks() {
    constexpr std::uint32_t A = 0x1000, B = 0x1840, C = 0x2008;
    const Tex t;
    const Bytes face = picture(1, 48 * 48 * 4), other = picture(2, 48 * 48 * 4);
    std::printf("a 96x96 8-bit texture sent as 48x48 PSMCT32, drawn as 128x128\n");
    use_palette(100);
    neighbours(A, 10);
    send(A, kFace, face);
    named(A, t, with_palette(own_key(face, t, kFace), palette), "first draw, name worked out from the sent bytes");
    neighbours(A, 20);
    same(A, t, "other neighbours");
    neighbours(B, 30);
    send(B, kFace, face);
    same(B, t, "another place");
    send(C, kFace, face);
    same(C, t, "another place, not at the start of a page");
    Tex seen = t;
    seen.perspective = true;
    neighbours(A, 21);
    same(A, seen, "drawn as a triangle in perspective");
    seen.u0 += 256, seen.u1 += 256;
    neighbours(A, 22);
    same(A, seen, "coordinates two textures further on (repeat)");
    neighbours(A, 23);
    send(A, kFace, face, 0, 0, 3);
    same(A, t, "the data came in three parts");
    empty_memory();
    use_palette(100);
    neighbours(A, 24);
    for (std::uint32_t y = 0; y < 48; y += 16) send(A, {PSMCT32, 48, 16, 1}, Bytes(face.begin() + y * 192, face.begin() + (y + 16) * 192), 0, y);
    same(A, t, "sent as three strips");
    save_and_load();
    same(A, t, "after loading a save state");
    send(A, kFace, face);
    neighbours(A, 25);
    save_and_load();
    same(A, t, "after loading a save state, other neighbours");

    std::printf("different textures\n");
    send(A, kFace, other);
    named(A, t, with_palette(own_key(other, t, kFace), palette), "other bytes at the same place");
    use_palette(101);
    named(A, t, with_palette(own_key(other, t, kFace), palette), "another palette");
    use_palette(100);
    same(A, t, "the first palette again");
    Bytes patched = other;
    const Bytes patch = picture(3, 8 * 8 * 4);
    for (std::uint32_t y = 0; y < 8; ++y) std::memcpy(patched.data() + ((16 + y) * 48 + 16) * 4, patch.data() + y * 32, 32);
    send(A, {PSMCT32, 8, 8, 1}, patch, 16, 16);
    named(A, t, with_palette(own_key(patched, t, kFace), palette), "a part of it sent over");
    send(A, kFace, other);
    same(A, t, "whole again");

    std::printf("cases that keep the old name (all bytes of the region)\n");
    Tex whole = t;
    whole.u1 = whole.v1 = 128;
    named(A, whole, with_palette(region_key(A, whole), palette), "the draw reads the neighbours too");
    neighbours(A, 40);
    named(A, whole, with_palette(region_key(A, whole), palette), "the same with other neighbours is another picture");
    Tex small = t;
    small.u1 = small.v1 = 32;
    send(A, {PSMCT32, 16, 16, 1}, picture(4, 1024));
    named(A, small, with_palette(region_key(A, small), palette), "a small piece of a sheet");
    const Bytes full = picture(5, 64 * 64 * 4);
    send(B, {PSMCT32, 64, 64, 1}, full);
    named(B, whole, with_palette(region_key(B, whole), palette), "a texture that fills its size");
    send(B, {PSMT8, 128, 128, 2}, picture(6, 128 * 128));
    named(B, whole, with_palette(content_key(picture(6, 128 * 128).data(), 128 * 128), palette), "a texture sent in its own format and size");

    std::printf("other formats\n");
    const Sent direct{PSMT8, 96, 80, 2};
    const Bytes plain = picture(7, 96 * 80);
    Tex low = t;
    low.v1 = 80;
    send(C, direct, plain);
    named(C, low, with_palette(own_key(plain, low, direct), palette), "96x80 sent as 8-bit");
    neighbours(B, 50);
    send(B, direct, plain);
    same(B, low, "another place");
    Tex four{PSMT4, 7, 7, 2, 0, 0, 96, 96, false};
    const Sent four_sent{PSMT4, 96, 96, 2};
    const Bytes nibbles = picture(8, 96 * 96 / 2);
    send(C, four_sent, nibbles);
    check(fresh(C, four).size() == 1, "96x96 at 4 bits: a name");
    send(B, {PSMCT32, 64, 32, 1}, picture(60, 8192));
    send(B, four_sent, nibbles);
    same(B, four, "another place");

    const auto before = files().size();
    send(A, kFace, picture(9, 48 * 48 * 4));
    draw(A, t, true);
    draw(A, t);
    check(files().size() == before, "a picture the game drew at the texture's address is not dumped");
}

// ---- Replacements. The folder's index names a file; a file with another size than the index says counts as edited.
std::uint32_t shown() {
    std::vector<std::uint32_t> vram, clut;
    std::uint32_t scale = 1;
    gpu::read_state(vram, scale, clut);
    return vram[address32(0, 4, 40, 40) / 4 * scale * scale] & 0xFFFFFFu;
}

// A square of one colour as a PNG file of its own size (stored, not compressed): replacements for textures of other sizes than the dumped one.
void write_png(const fs::path &to, std::uint32_t side, const std::string &rgb) {
    const auto crc = [](const std::string &d) {
        std::uint32_t c = 0xFFFFFFFFu;
        for (unsigned char b : d) { c ^= b; for (int k = 0; k < 8; ++k) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u))); }
        return ~c;
    };
    const auto be32 = [](std::uint32_t v) { return std::string{static_cast<char>(v >> 24), static_cast<char>(v >> 16), static_cast<char>(v >> 8), static_cast<char>(v)}; };
    const auto chunk = [&](const char *type, const std::string &data) { const std::string body = std::string(type, 4) + data; return be32(static_cast<std::uint32_t>(data.size())) + body + be32(crc(body)); };
    std::string raw;
    for (std::uint32_t y = 0; y < side; ++y) { raw += '\0'; for (std::uint32_t x = 0; x < side; ++x) raw += rgb; }
    std::string z = "\x78\x01"s;
    std::uint32_t a = 1, b = 0;
    for (unsigned char c : raw) a = (a + c) % 65521u, b = (b + a) % 65521u;
    for (std::size_t at = 0; at < raw.size(); at += 65535) {
        const std::size_t n = std::min<std::size_t>(65535, raw.size() - at);
        z += static_cast<char>(at + n == raw.size() ? 1 : 0);
        z += static_cast<char>(n & 0xFF); z += static_cast<char>(n >> 8); z += static_cast<char>(~n & 0xFF); z += static_cast<char>((~n >> 8) & 0xFF);
        z.append(raw, at, n);
    }
    z += be32((b << 16) | a);
    std::ofstream(to, std::ios::binary) << "\x89PNG\r\n\x1a\n"s << chunk("IHDR", be32(side) + be32(side) + "\x08\x02\x00\x00\x00"s) << chunk("IDAT", z) << chunk("IEND", "");
}

void add_edited(std::uint64_t key, const fs::path &from) {
    std::error_code ec;
    fs::copy_file(from, folder / (hex(key) + ".png"), fs::copy_options::overwrite_existing, ec);
    std::ofstream(folder / "textures_index.tsv", std::ios::app | std::ios::binary) << hex(key) << "\t128\t128\t1\t1\t" << hex(key) << ".png\n";
}

}

int main(int argc, char **argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const std::string mode = argc > 2 ? argv[2] : "";
    const std::string scale = argc > 1 ? argv[1] : "1";
    folder = mode.empty() ? fs::path("tex-names-test") : fs::path(argv[3]);
    set_env("PS2_GS", "gpu");
    set_env("PS2_SCALE", scale);
    set_env("PS2_TEX_PACK", "");
    set_env("PS2_TEX_OVERRIDE_DIR", "");
    set_env("PS2_TEX_OVERRIDE_ALL", "");
    set_env("PS2_TEX_DUMP", mode == "use" ? "" : folder.string());
    set_env("PS2_TEX_OVERRIDES", mode == "use" ? folder.string() : "");
    if (mode.empty()) {
        std::error_code ec;
        for (const fs::path &p : {folder, fs::path("tex-names-old"), fs::path("tex-names-new")}) fs::remove_all(p, ec);
        fs::create_directories(folder, ec);
    }

    const Tex t;
    const Bytes face = picture(1, 48 * 48 * 4);
    constexpr std::uint32_t A = 0x1000;
    if (mode == "siren") {  // names from the disc: listed as 8-bit rectangles, the uploads never seen as such
        folder = "siren-dir";
        fs::create_directories(folder);
        const fs::path red = argv[4];
        const std::string how = argv[5];
        set_env("PS2_TEX_DUMP", "");
        const std::uint32_t C = 0x2008;
        const auto halves = [&](std::uint32_t bp) {
            Bytes l, r;
            for (int y = 0; y < 48; ++y) l.insert(l.end(), face.begin() + y * 192, face.begin() + y * 192 + 96), r.insert(r.end(), face.begin() + y * 192 + 96, face.begin() + (y + 1) * 192);
            send(bp, {PSMCT32, 24, 48, 1}, l);
            send(bp, {PSMCT32, 24, 48, 1}, r, 24, 0);
        };
        // the names, before the runtime starts: from the software copy of memory
        if (how == "names") set_env("PS2_TEX_OVERRIDES", ""), init(); else set_env("PS2_TEX_OVERRIDES", folder.string());
        if (how == "names") for (std::uint32_t y = 0; y < 48; ++y) for (std::uint32_t x = 0; x < 48; ++x) { std::uint32_t v; std::memcpy(&v, face.data() + (y * 48 + x) * 4, 4); write_pixel(PSMCT32, C, 1, x, y, v); }
        Bytes linear(96 * 96);
        if (how == "names") for (std::uint32_t y = 0; y < 96; ++y) for (std::uint32_t x = 0; x < 96; ++x) linear[y * 96 + x] = static_cast<std::uint8_t>(read_pixel(PSMT8, C, 2, x, y));
        const Bytes raw = picture(100, 1024);
        std::memcpy(palette.data(), raw.data(), 1024);
        const Bytes full = picture(5, 32 * 32 * 4);
        if (how == "names") for (std::uint32_t y = 0; y < 32; ++y) for (std::uint32_t x = 0; x < 32; ++x) { std::uint32_t v; std::memcpy(&v, full.data() + (y * 32 + x) * 4, 4); write_pixel(PSMCT32, 0x2808, 1, x, y, v); }
        Tex sq; sq.tw = sq.th = 6; sq.u1 = sq.v1 = 64;
        Tex cloth; cloth.tw = cloth.th = 9, cloth.tbw = 8, cloth.u1 = 320, cloth.v1 = 512;
        const Bytes suit = picture(6, 160 * 256 * 4);
        constexpr std::uint32_t D = 0x3008;
        if (how == "names") {
        std::remove("siren-dir/textures_index.tsv");
        std::ofstream(folder / "textures_index.tsv", std::ios::binary) << "# sent-as\t19\t7\t7\t2\t96\t96\t19\t2\n";
        const std::uint64_t name = with_palette(own_key(linear, t, {PSMT8, 96, 96, 2}), palette);
        add_edited(name, red);
        { Bytes sq_bytes(64 * 64); for (std::uint32_t y = 0; y < 64; ++y) for (std::uint32_t x = 0; x < 64; ++x) sq_bytes[y * 64 + x] = static_cast<std::uint8_t>(read_pixel(PSMT8, 0x2808, 2, x, y));
          const std::uint64_t k = with_palette(content_key(sq_bytes.data(), sq_bytes.size()), palette); fs::copy_file(fs::path(argv[4]).parent_path() / "red64.png", folder / (hex(k) + ".png"), fs::copy_options::overwrite_existing);
          std::ofstream(folder / "textures_index.tsv", std::ios::app | std::ios::binary) << hex(k) << "\t64\t64\t1\t1\t" << hex(k) << ".png\n"; }
        { Bytes b(320 * 512);
          for (std::uint32_t y = 0; y < 256; ++y) for (std::uint32_t x = 0; x < 160; ++x) { std::uint32_t v; std::memcpy(&v, suit.data() + (y * 160 + x) * 4, 4); write_pixel(PSMCT32, D, 4, x, y, v); }
          for (std::uint32_t y = 0; y < 512; ++y) for (std::uint32_t x = 0; x < 320; ++x) b[y * 320 + x] = static_cast<std::uint8_t>(read_pixel(PSMT8, D, 8, x, y));
          const std::uint64_t k = with_palette(own_key(b, cloth, {PSMT8, 320, 512, 8}), palette);
          fs::copy_file(fs::path(argv[4]).parent_path() / "red512.png", folder / (hex(k) + ".png"), fs::copy_options::overwrite_existing);
          std::ofstream(folder / "textures_index.tsv", std::ios::app | std::ios::binary) << "# sent-as\t19\t9\t9\t8\t320\t512\t19\t8\n" << hex(k) << "\t512\t512\t1\t1\t" << hex(k) << ".png\n"; }
        return 0;
        }
        init();
        const auto expect = [&](std::uint32_t bp, const Tex &x, bool want, const char *what) { draw(bp, x); check((shown() == 0x0000FFu) == want, what); };
        use_palette(100);
        neighbours(C, 10);
        halves(C);
        expect(C, t, true, "never seen as one upload");
        Tex past = t; past.u1 = past.v1 = 100;
        neighbours(C, 11);
        expect(C, past, true, "reads a little past its edge");
        draw(0x2000, t, true);  // the game draws there, then sends the texture again
        use_palette(100);
        neighbours(C, 12);
        halves(C);
        expect(C, t, true, "sent again after the game drew in that memory");
        draw(0x2020, t, true);  // only the next page (padding and lower part)
        halves(C);
        expect(C, t, true, "a page of it drawn, sent again");
        for (std::uint32_t y = 0; y < 256; y += 128) for (std::uint32_t x = 0; x < 160; x += 80) {
            Bytes q;
            for (std::uint32_t j = 0; j < 128; ++j) q.insert(q.end(), suit.begin() + ((y + j) * 160 + x) * 4, suit.begin() + ((y + j) * 160 + x + 80) * 4);
            send(D, {PSMCT32, 80, 128, 4}, q, x, y);
        }
        expect(D, cloth, true, "a 320x512 texture that covers few pixels");
        draw(0x2800, t, true);
        send(0x2808, {PSMCT32, 32, 32, 1}, full);
        expect(0x2808, sq, true, "a 64x64 texture sent after the game drew in that memory");
        send(C, {PSMCT32, 48, 48, 1}, picture(44, 48 * 48 * 4));
        expect(C, t, false, "other bytes are not replaced");

        // The game draws over a texture the folder knows and reads the memory again without sending the texture again: what it drew is shown.
        // The runtime's own copy of graphics memory still holds the texture then, so its bytes alone say nothing.
        const auto drawn = [&](std::uint32_t bp, const Tex &x, const char *what) {
            draw(bp, x);
            const std::uint32_t got = shown(), want = palette[0x80] & 0xFFFFFFu;
            check(got == want, std::string(what) + (got == want ? "" : got == 0x0000FFu ? ": the replacement" : ": " + hex(got)));
        };
        const auto fresh_face = [&](const char *what) { halves(C); expect(C, t, true, what); };
        fresh_face("sent again");
        paint(C & ~31u, PSMCT32, 4, 0, 0, 256, 64);
        drawn(C, t, "drawn over whole");
        drawn(C, t, "and read once more");
        halves(C);
        expect(C, t, true, "sent again after that");
        paint(C & ~31u, PSMCT16, 4, 0, 0, 256, 128);
        expect(C, t, false, "drawn over in another format");
        fresh_face("sent again after that");
        paint(C & ~31u, PSMCT32, 1, 24, 8, 32, 16);  // one block of the 36 it lies in
        expect(C, t, false, "drawn over in one small place");
        send(C, {PSMCT32, 24, 48, 1}, Bytes(24 * 48 * 4, 0x11));
        expect(C, t, false, "and other bytes sent to one half of it");
        fresh_face("sent again after that");
        paint(0x3400, PSMCT32, 1, 0, 0, 64, 64);
        gs.bitbltbuf = 0x3400ull | (1ull << 16) | (std::uint64_t{C} << 32) | (1ull << 48);
        gs.trxpos = 0;
        gs.trxreg = 48ull | (48ull << 32);
        gpu::local_copy(gs);
        drawn(C, t, "a picture copied over it inside graphics memory");
        fresh_face("sent again after that");
        send(0x2808, {PSMCT32, 32, 32, 1}, full);
        expect(0x2808, sq, true, "a 64x64 texture sent again");
        paint(0x2800, PSMCT32, 1, 0, 0, 64, 64);
        drawn(0x2808, sq, "the 64x64 texture drawn over");
        // Another picture in the padding: a group whose shapes lie outside the sent rectangle is not the texture.
        Tex beside = t;
        beside.u0 = 100, beside.u1 = 124;
        expect(C, beside, false, "only the picture right of it is read");
        beside = t;
        beside.v0 = 100, beside.v1 = 124;
        expect(C, beside, false, "only the picture below it is read");
        return failed;
    }
    if (mode == "plain") {  // no folder: everything in graphics memory after a few draws, as one number
        set_env("PS2_TEX_DUMP", "");
        set_env("PS2_TEX_ASYNC", argv[4]);
        init();
        use_palette(100);
        neighbours(A, 10);
        std::vector<std::uint32_t> all, vram, clut;
        for (std::uint32_t i = 0; i < 4; ++i) {
            send(A, kFace, picture(1 + i, 48 * 48 * 4));
            Tex x = t;
            x.perspective = i & 1u;
            draw(A, x);
            std::uint32_t s = 1;
            gpu::read_state(vram, s, clut);
            all.insert(all.end(), vram.begin(), vram.end());
        }
        std::ofstream(folder / (std::string("plain") + argv[4]), std::ios::binary) << hex(gpu::xxh3::hash(reinterpret_cast<const std::uint8_t *>(all.data()), all.size() * 4));
        return 0;
    }
    if (mode == "async") {  // PS2_TEX_ASYNC=1: the folder has a red picture for `face` and a green one for `other`
        set_env("PS2_TEX_DUMP", "");
        set_env("PS2_TEX_OVERRIDES", folder.string());
        set_env("PS2_TEX_ASYNC", "1");
        init();
        constexpr std::uint32_t red = 0x0000FFu, green = 0x00FF00u;
        const Bytes other = picture(2, 48 * 48 * 4), unknown = picture(44, 48 * 48 * 4);
        const auto draws = [&] { draw(A, t); return shown(); };
        // Draws for a while: until `want` shows (true), or until something else than the texture's own colour does (false).
        const auto until = [&](std::uint32_t want, std::uint32_t own, int ms) {
            for (int at = 0; at < ms; at += 10) {
                const std::uint32_t got = draws();
                if (got == want) return true;
                if (got != own) return false;
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            return false;
        };
        use_palette(100);
        neighbours(A, 10);
        send(A, kFace, unknown);
        const std::uint32_t own_unknown = draws();
        send(A, kFace, face);
        const std::uint32_t own_face = draws();  // asks for the red picture
        check(own_face != red && own_face != green && own_face != own_unknown, "the first draw does not wait: the game's own texture");
        send(A, kFace, unknown);  // the texture changes while its picture is on the way
        bool clean = true;
        for (int i = 0; i < 50; ++i) {
            clean &= draws() == own_unknown;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        check(clean, "a picture that is ready late does not land on other bytes sent there meanwhile");
        send(A, kFace, other);  // the red picture is ready and nobody has fetched it yet
        const std::uint32_t own_other = draws();  // asks for the green picture
        check(own_other != red && own_other != green, "nor on another texture that asks for a picture of its own");
        check(until(green, own_other, 10000), "which gets its own");
        send(A, kFace, face);
        check(until(red, own_face, 10000), "the first texture sent again gets the first picture");
        send(A, kFace, other);
        check(draws() == green, "a picture that was loaded before shows at once");
        return failed;
    }
    if (mode == "use") {  // a second session with a folder: the same texture first out of a loaded state, then sent again beside other neighbours
        init();
        const bool old_folder = std::string(argv[4]) == "old";
        use_palette(100);
        neighbours(A, 10);
        send(A, kFace, face);
        if (std::string(argv[4]) == "state") {
            empty_memory();  // the uploads are forgotten; the bytes come back with the state
            use_palette(100);
            neighbours(A, 77);
            send(A, {PSMCT32, 24, 48, 1}, [&] { Bytes b; for (int y = 0; y < 48; ++y) b.insert(b.end(), face.begin() + y * 192, face.begin() + y * 192 + 96); return b; }());
            send(A, {PSMCT32, 24, 48, 1}, [&] { Bytes b; for (int y = 0; y < 48; ++y) b.insert(b.end(), face.begin() + y * 192 + 96, face.begin() + (y + 1) * 192); return b; }(), 24, 0);
            save_and_load();
        }
        draw(A, t);
        check(shown() == 0x0000FFu, "the replacement shows");
        if (!old_folder) {
            neighbours(A, 78);
            send(A, kFace, face);
            draw(A, t);
            check(shown() == 0x0000FFu, "and beside other neighbours");
        }
        return failed;
    }

    init();
    if (gpu::mode() != gpu::Mode::primary) {
        std::printf("texture names test: no graphics adapter, nothing checked\n");
        return 0;
    }
    std::printf("texture names test, scale %s\n", scale.c_str());
    // A red picture to replace with, taken from the dump itself: every palette entry red.
    palette.fill(0x800000FFu);
    Bytes red(1024);
    std::memcpy(red.data(), palette.data(), 1024);
    send(kPalBp, {PSMCT32, 16, 16, 1}, red);
    gpu::load_clut(tex0(0, {}), 0);
    send(A, {PSMCT32, 64, 64, 1}, picture(90, 64 * 64 * 4));
    Tex whole;
    whole.u1 = whole.v1 = 128;
    const auto made = fresh(A, whole);
    check(made.size() == 1, "a red picture was dumped");
    if (made.size() != 1) return 1;
    const fs::path red_png = folder / (hex(made[0]) + ".png");
    empty_memory();
    dump_checks();

    std::printf("folders with replacements, each in a new process\n");
    empty_memory();
    use_palette(100);
    neighbours(A, 10);
    send(A, kFace, face);
    const std::uint64_t old_name = with_palette(region_key(A, t), palette), new_name = with_palette(own_key(face, t, kFace), palette);
    const fs::path dump = folder;
    const auto run = [&](const char *dir, const char *how) {
        std::fflush(stdout);
        const std::string cmd = "\"" + std::string(argv[0]) + "\" " + scale + " use " + dir + " " + how;
#ifdef _WIN32
        return std::system(("\"" + cmd + "\"").c_str());
#else
        return std::system(cmd.c_str());
#endif
    };
    std::string sent_as;
    {
        std::ifstream f(dump / "textures_index.tsv");
        for (std::string line; std::getline(f, line);)
            if (line.rfind("# sent-as\t19\t7\t7\t2\t48\t48\t", 0) == 0) sent_as = line;
    }
    check(!sent_as.empty(), "the dump's index says how the texture was sent");
    folder = "tex-names-old";
    fs::create_directories(folder);
    add_edited(old_name, red_png);
    std::printf(" a folder made before, with the old name\n");
    failed += run("tex-names-old", "old") != 0;
    folder = "tex-names-new";
    fs::create_directories(folder);
    std::ofstream(folder / "textures_index.tsv", std::ios::binary) << sent_as << "\n";
    add_edited(new_name, red_png);
    std::printf(" a folder with the new name\n");
    failed += run("tex-names-new", "new") != 0;
    std::printf(" the same, the texture out of a save state (its upload never seen)\n");
    failed += run("tex-names-new", "state") != 0;

    // Issue #288 (Forbidden Siren): textures named from the disc, their uploads never seen as one rectangle. The first process works out the
    // names and writes the folder, the second draws the cases.
    std::printf(" names from the disc only (# sent-as lines), the uploads never seen as such\n");
    {
        std::error_code ec;
        fs::remove_all("siren-dir", ec);
        fs::create_directories("tex-names-red", ec);
        fs::copy_file(red_png, "tex-names-red/red.png", fs::copy_options::overwrite_existing, ec);
        write_png("tex-names-red/red64.png", 64, "\xFF\x00\x00"s);
        write_png("tex-names-red/red512.png", 512, "\xFF\x00\x00"s);
        const auto siren = [&](const char *how) {
            std::fflush(stdout);
            const std::string cmd = "\"" + std::string(argv[0]) + "\" " + scale + " siren siren-dir tex-names-red/red.png " + how;
#ifdef _WIN32
            return std::system(("\"" + cmd + "\"").c_str());
#else
            return std::system(cmd.c_str());
#endif
        };
        failed += siren("names") != 0;
        failed += siren("use") != 0;
    }

    std::printf(" replacements loaded in the background (PS2_TEX_ASYNC=1)\n");
    {
        folder = "tex-names-async";
        std::error_code ec;
        fs::remove_all(folder, ec);
        fs::create_directories(folder, ec);
        std::ofstream(folder / "textures_index.tsv", std::ios::binary) << sent_as << "\n";
        write_png("tex-names-red/green.png", 128, "\x00\xFF\x00"s);
        add_edited(new_name, red_png);
        add_edited(with_palette(own_key(picture(2, 48 * 48 * 4), t, kFace), palette), "tex-names-red/green.png");
        const auto child = [&](const std::string &args) {
            std::fflush(stdout);
            const std::string cmd = "\"" + std::string(argv[0]) + "\" " + scale + " " + args;
#ifdef _WIN32
            return std::system(("\"" + cmd + "\"").c_str());
#else
            return std::system(cmd.c_str());
#endif
        };
        failed += child("async tex-names-async") != 0;
        failed += child("plain tex-names-async 0") != 0;
        failed += child("plain tex-names-async 1") != 0;
        std::string off, on;
        std::ifstream(folder / "plain0") >> off;
        std::ifstream(folder / "plain1") >> on;
        check(!off.empty() && off == on, "without a folder the switch changes nothing in graphics memory");
    }

    for (const char *dir : {"tex-names-test", "tex-names-old", "tex-names-new", "tex-names-red", "tex-names-async", "siren-dir"}) {
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
    std::printf("texture names test: %d failed\n", failed);
    return failed ? 1 : 0;
}

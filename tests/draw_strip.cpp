// Triangle strips set up in one go (write_packed_run in gs.cpp, gpu::draw_strip) against the same vertices written one qword at a time
// (write_packed, which calls gpu::draw for each triangle): the shape records, the setups, the batches with everything they remember for
// the next shape (box, depth pages, texture ranges), the commands, the tile lists and the GS state must be the same, bit for bit.
// Random strips of 1 to 400 vertices over several packets, next to lists and fans, with vertices that do not draw, culled and empty
// triangles, random scissors, registers that change between packets, textures over and beside the frame and depth buffers, a depth
// buffer in the frame buffer's pages, triangles that read the very pixel they draw, scales 1 to 3. gpu.cpp is compiled into this test, so it needs no graphics chip and no game:
// ninja ps2drawstriptest && ./ps2drawstriptest
#include "gs/gpu/gpu.cpp"

#include "gs/gs.hpp"

namespace {
using namespace ps2;
using namespace ps2::gs;
namespace gp = ps2::gs::gpu;

std::uint64_t g_seed = 1;
std::uint32_t rnd() {
    g_seed ^= g_seed << 13;
    g_seed ^= g_seed >> 7;
    g_seed ^= g_seed << 17;
    return static_cast<std::uint32_t>(g_seed >> 16);
}
std::uint32_t rnd(std::uint32_t n) { return rnd() % n; }
template <class T, std::size_t N> T pick(const T (&from)[N]) { return from[rnd(N)]; }

// One step of a case: a register write, or a PACKED run of (ST, RGBAQ, XYZF2 or XYZ2) vertices.
struct Step {
    std::uint32_t reg = 0;
    std::uint64_t value = 0;
    std::vector<Reg128> run;
    bool xyzf = false;
};

std::uint64_t f64(float a, float b) {
    std::uint32_t x, y;
    std::memcpy(&x, &a, 4);
    std::memcpy(&y, &b, 4);
    return x | (static_cast<std::uint64_t>(y) << 32);
}

constexpr std::uint32_t kOffset = 1728 << 4;

Step vertices(std::uint32_t prim, std::uint32_t count, std::uint32_t tw, std::uint32_t th, bool own_pixel) {
    Step s;
    s.xyzf = rnd(2) == 0;
    const int kind = own_pixel && rnd(2) ? 4 : static_cast<int>(rnd(4));   // 0: 2D quads, texels centred on pixels; 1: small triangles; 2: big ones; 3: mostly outside the scissor; 4: each texel its own pixel
    const std::uint32_t adc_in = pick({1u << 30, 3u, 12u});
    const float depth = static_cast<float>(rnd(1u << 24));
    int x = static_cast<int>(rnd(600)), y = static_cast<int>(rnd(400));
    for (std::uint32_t i = 0; i < count; ++i) {
        int px, py;   // 12.4
        std::uint32_t z;
        float u, v, q = 1.0f;
        if (kind == 4) {
            px = (x + static_cast<int>(i / 2) * 16) * 16;
            py = (y + static_cast<int>(i & 1u) * 24) * 16;
            z = static_cast<std::uint32_t>(depth);
            u = (static_cast<float>(px) / 16.0f + 0.5f) / static_cast<float>(1u << tw);
            v = (static_cast<float>(py) / 16.0f + 0.5f) / static_cast<float>(1u << th);
        } else if (kind == 0) {
            px = (x + static_cast<int>(i / 2) * 16) * 16;
            py = (y + static_cast<int>(i & 1u) * 24) * 16;
            z = static_cast<std::uint32_t>(depth);
            u = (static_cast<float>(px) / 16.0f - static_cast<float>(x) + 0.5f) / static_cast<float>(1u << tw);
            v = (static_cast<float>(py) / 16.0f - static_cast<float>(y) + 0.5f) / static_cast<float>(1u << th);
        } else {
            const int span = kind == 1 ? 12 : kind == 2 ? 300 : 900;
            px = (x + static_cast<int>(rnd(static_cast<std::uint32_t>(span)))) * 16 + static_cast<int>(rnd(16));
            py = (y + static_cast<int>(rnd(static_cast<std::uint32_t>(span)))) * 16 + static_cast<int>(rnd(16));
            if (kind == 1) x = std::clamp(x + static_cast<int>(rnd(13)) - 5, 0, 640), y = std::clamp(y + static_cast<int>(rnd(13)) - 6, 0, 448);
            z = rnd(1u << 24);
            q = 0.5f + static_cast<float>(rnd(100)) / 50.0f;
            u = static_cast<float>(rnd(300)) / 100.0f * q;
            v = static_cast<float>(rnd(300)) / 100.0f * q;
            if (rnd(40) == 0 && i) {   // no area: the corner before once more
                px = static_cast<int>(s.run[s.run.size() - 1].w[0]) - static_cast<int>(kOffset);
                py = static_cast<int>(s.run[s.run.size() - 1].w[1]) - static_cast<int>(kOffset);
            }
        }
        Reg128 st{}, rgbaq{}, xyz{};
        st.d[0] = f64(u, v);
        std::memcpy(&st.w[2], &q, 4);
        for (int c = 0; c < 4; ++c) rgbaq.w[c] = rnd();   // the upper bits are to be ignored
        xyz.w[0] = (static_cast<std::uint32_t>(px) + kOffset) & 0xFFFFu;
        xyz.w[1] = (static_cast<std::uint32_t>(py) + kOffset) & 0xFFFFu;
        xyz.w[2] = s.xyzf ? z << 4 : z;
        xyz.w[3] = (rnd(256) << 4) | (rnd(adc_in) == 0 || (prim == 4 && i < 2 && rnd(2)) ? 0x8000u : 0u);
        s.run.push_back(st);
        s.run.push_back(rgbaq);
        s.run.push_back(xyz);
    }
    return s;
}

std::vector<Step> make_case() {
    std::vector<Step> steps;
    const auto reg = [&](std::uint32_t r, std::uint64_t v) { steps.push_back({r, v, {}, false}); };
    const std::uint32_t fbp = pick({0u, 0u, 70u}), zbp = pick({140u, 140u, 0u, 70u, 35u});   // in pages; 0 and 70 can lie in the frame buffer
    const std::uint32_t fpsm = pick({0u, 0u, 1u, 2u}), zpsm = pick({0u, 1u, 2u});
    std::uint32_t tw = 6, th = 6;
    bool own_pixel = false;   // the texture is the frame buffer itself, nearest texel
    reg(0x18, kOffset | (static_cast<std::uint64_t>(kOffset) << 32));
    reg(0x1A, 1);
    const auto setup = [&](std::uint32_t what) {
        if (what & 1) reg(0x4C, fbp | (10u << 16) | (fpsm << 24) | (static_cast<std::uint64_t>(pick({0u, 0u, 0xFF000000u, 0xFFFFFFFFu})) << 32));
        if (what & 2) reg(0x4E, zbp | (static_cast<std::uint64_t>(zpsm) << 24) | (static_cast<std::uint64_t>(rnd(2)) << 32));
        if (what & 4) {   // TEST: alpha test (with what happens to a pixel that fails it), depth test
            const std::uint32_t ate = rnd(3) == 0, atst = rnd(8), afail = rnd(4), ztst = pick({1u, 2u, 2u, 3u, 0u});
            reg(0x47, ate | (atst << 1) | (64u << 4) | (afail << 12) | (1u << 16) | (ztst << 17));
        }
        own_pixel = (what & 8) ? rnd(4) == 0 : own_pixel;
        if ((what & 8) && own_pixel) {
            tw = 10;
            th = 9;
            reg(0x06, fbp * 32u | (10ull << 14) | (static_cast<std::uint64_t>(fpsm) << 20) | (10ull << 26) | (9ull << 30) | (1ull << 34));
            reg(0x14, 0);
            reg(0x08, pick({0u, 5u}));
        } else if (what & 8) {
            const std::uint32_t tbp = pick({0u, 70u, 140u, 141u, 300u, 300u, 300u, 400u}) * 32u, psm = pick({0u, 0u, 1u, 2u, 0x1Bu});
            tw = 5 + rnd(4);
            th = 5 + rnd(4);
            reg(0x06, tbp | (static_cast<std::uint64_t>(std::max(1u, (1u << tw) / 64u)) << 14) | (static_cast<std::uint64_t>(psm) << 20) | (static_cast<std::uint64_t>(tw) << 26) |
                          (static_cast<std::uint64_t>(th) << 30) | (1ull << 34));
            const std::uint32_t mag = rnd(2), min = pick({mag, mag, mag, 1u - mag, 2u, 5u}), mxl = min >= 2 ? 1 + rnd(3) : 0;
            reg(0x14, (mxl << 2) | (mag << 5) | (min << 6) | (static_cast<std::uint64_t>(rnd(64)) << 32));
            reg(0x34, (310ull * 32) | (1ull << 14) | (320ull * 32 << 20) | (1ull << 34) | (330ull * 32 << 40) | (1ull << 54));
            reg(0x08, pick({0u, 5u}));
        }
        if (what & 16) {
            const std::uint32_t x0 = pick({0u, 0u, rnd(300)}), y0 = pick({0u, 0u, rnd(200)});
            reg(0x40, x0 | (pick({639u, 639u, x0 + rnd(200)}) << 16) | (static_cast<std::uint64_t>(y0) << 32) | (static_cast<std::uint64_t>(pick({447u, 447u, y0 + rnd(200)})) << 48));
        }
    };
    setup(31);
    const std::uint32_t packets = 2 + rnd(14);
    std::uint32_t prim = 4;
    for (std::uint32_t p = 0; p < packets; ++p) {
        if (p) setup(pick({0u, 0u, 0u, 2u, 4u, 6u, 8u, 1u, 16u, 31u}));
        if (p == 0 || rnd(3)) {   // otherwise the strip goes on in the next packet
            prim = pick({4u, 4u, 4u, 4u, 4u, 3u, 5u});
            reg(0x00, prim | (rnd(2) << 3) | (pick({0u, 1u, 1u, 1u}) << 4) | (rnd(2) << 5) | (rnd(2) << 6));
        }
        if (rnd(8) == 0) reg(0x0A, static_cast<std::uint64_t>(rnd(256)) << 56);
        steps.push_back(vertices(prim, pick({1u + rnd(4), 3u + rnd(20), 62u + rnd(8), 126u + rnd(8), 1u + rnd(400)}), tw, th, own_pixel));
    }
    return steps;
}

// Everything the two ways have to agree on, as named lists of words.
struct Part {
    const char *name;
    std::vector<std::uint64_t> words;
};
std::vector<Part> everything(bool lists) {
    std::vector<Part> out;
    const auto part = [&](const char *name) -> std::vector<std::uint64_t> & { return out.emplace_back(Part{name, {}}).words; };
    const auto &b = gp::g_batch;
    auto &records = part("shape records");
    for (std::size_t i = 0; i < gp::g_shapes.words.used; ++i) records.push_back(gp::g_shapes.words[i]);
    part("batch limits") = {gp::g_shapes.begin, b.shape_count, b.key, b.any_mip, b.zte, b.zwrite, b.fb_writes_upper, b.texflushes, b.has_self_tex, b.has_self_read};
    part("batch box") = {static_cast<std::uint64_t>(b.minx), static_cast<std::uint64_t>(b.miny), static_cast<std::uint64_t>(b.maxx), static_cast<std::uint64_t>(b.maxy)};
    part("batch depth pages").assign(b.zpages.bits, b.zpages.bits + 8);
    part("setups").assign(b.setups.begin(), b.setups.end());
    part("mipmap words").assign(b.mips.begin(), b.mips.end());
    auto &reads = part("texture ranges");
    for (const auto &r : gp::g_batch_reads) reads.insert(reads.end(), {r.lo, r.hi});
    auto &commands = part("commands");
    for (const auto &c : gp::g_commands) {
        commands.insert(commands.end(), {static_cast<std::uint64_t>(c.pipeline), c.param, c.mip});
        if (lists) commands.insert(commands.end(), {c.x, c.y});
    }
    if (lists) {   // (with the tile helper their place in the arena depends on when it finishes)
        auto &params = part("parameter records");
        for (const auto &r : gp::g_param_records) params.insert(params.end(), r.begin(), r.end());
        std::uint64_t first = 0;   // a shared frame and depth buffer gets a serial that counts over the whole run: from 1 here
        for (const auto &c : gp::g_commands) {
            if (c.pipeline != gp::kRaster && c.pipeline != gp::kZMerge) continue;
            std::uint64_t &serial = params[c.param * gp::g_param_records[0].size() + (c.pipeline == gp::kRaster ? 11 : 2)];
            if (serial && !first) first = serial;
            if (serial) serial -= first - 1;
        }
        part("arena").assign(gp::g_arena.data(), gp::g_arena.data() + gp::g_arena.size());
    }
    part("pages drawn").assign(gp::g_rendered, gp::g_rendered + 512);
    part("counters") = {ps2::gs::primitives_drawn(), gp::g_mip_shapes, gp::g_filter_shapes, gp::g_mip_setups, gp::g_filter_setups};
    const State &s = g_state;
    auto &state = part("GS state");
    state = {s.prim, s.rgbaq, s.st, s.uv, s.fog, gp::f2u(s.q), static_cast<std::uint64_t>(s.count)};
    for (const Vertex &v : s.queue) state.insert(state.end(), {v.x, v.y, v.z, v.r, v.g, v.b, v.a, v.f, v.u, v.v, gp::f2u(v.q), gp::f2u(v.s), gp::f2u(v.t)});
    std::uint8_t raw[sizeof s.queue];   // a save state holds the queue with its padding
    std::memcpy(raw, &s.queue, sizeof raw);
    part("vertex queue bytes").assign(raw, raw + sizeof raw);
    return out;
}

int g_failures = 0;
std::uint64_t g_shapes_seen = 0, g_batches_seen = 0;

std::vector<Part> play(const std::vector<Step> &steps, bool batched, bool lists) {
    gp::reset_batch();
    gp::finish_tiles(true);
    gp::g_shapes.words.used = gp::g_shapes.begin = 0;
    gp::g_commands.clear();
    gp::g_param_records.clear();
    gp::g_shape_params.clear();
    gp::g_arena.clear();
    std::fill(std::begin(gp::g_rendered), std::end(gp::g_rendered), false);
    gp::g_mip_shapes = gp::g_filter_shapes = gp::g_mip_setups = gp::g_filter_setups = 0;
    gp::g_decoded_used = 0;
    std::memset(static_cast<void *>(&g_state), 0, sizeof g_state);
    const std::uint64_t before = ps2::gs::primitives_drawn();
    for (const Step &s : steps) {
        if (s.run.empty()) {
            write(s.reg, s.value);
        } else if (batched) {
            write_packed_run(reinterpret_cast<const std::uint8_t *>(s.run.data()), static_cast<std::uint32_t>(s.run.size()), s.xyzf ? 0x412u : 0x512u, 3, 0);
        } else {
            for (std::size_t i = 0; i < s.run.size(); ++i) write_packed(i % 3 == 0 ? 2u : i % 3 == 1 ? 1u : s.xyzf ? 4u : 5u, s.run[i]);
        }
    }
    std::vector<Part> open = everything(lists);   // the batch that is still open, with what it remembers
    gp::emit_all();
    gp::finish_tiles(true);
    for (Part &p : everything(lists)) open.push_back(std::move(p));
    for (Part &p : open)
        if (!std::strcmp(p.name, "counters")) p.words[0] -= before;
    for (const auto &c : gp::g_commands) g_batches_seen += c.pipeline == gp::kRaster;
    g_shapes_seen += gp::g_shapes.words.used / gp::kPrimWords;
    return open;
}

void check(std::uint64_t seed, const std::vector<Step> &steps, bool lists) {
    const std::vector<Part> one = play(steps, false, lists), run = play(steps, true, lists);
    for (std::size_t i = 0; i < one.size(); ++i) {
        if (one[i].words == run[i].words) continue;
        if (g_failures++ < 12) {
            std::size_t at = 0;
            while (at < one[i].words.size() && at < run[i].words.size() && one[i].words[at] == run[i].words[at]) ++at;
            std::printf("DIFF scale %u case %llu: %s (%s), word %zu of %zu / %zu\n", gp::g_scale, static_cast<unsigned long long>(seed), one[i].name,
                        i < one.size() / 2 ? "batch open" : "at the end", at, one[i].words.size(), run[i].words.size());
        }
        return;
    }
}
}  // namespace

int main(int argc, char **argv) {
    const std::uint64_t cases = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 4000;
    gp::g_current_mode = gp::Mode::primary;
    gp::g_self_tex_shader = true;   // as with the built-in shader
    gp::g_dec_on = false;   // the decode cache remembers textures from one way of drawing to the next
    ps2::gs::swizzle_tables(gp::g_swizzle);
    const bool lists = !gp::tiles::threaded();
    for (std::uint32_t scale = 1; scale <= 3; ++scale) {
        gp::g_scale = scale;
        gp::g_copy_words = (1u << 20) * scale * scale;
        gp::g_field_words = (1u << 19) * scale * scale;
        gp::tiles::configure(static_cast<int>(scale), gp::g_tile, false);
        const int before = g_failures;
        g_shapes_seen = g_batches_seen = 0;
        for (std::uint64_t n = 1; n <= cases; ++n) {
            g_seed = n * 0x9E3779B97F4A7C15ull + scale;
            check(n, make_case(), lists && !gp::tiles::threaded());
        }
        std::printf("scale %u: %llu cases, %llu shapes in %llu batches each way, %d different\n", scale, static_cast<unsigned long long>(cases),
                    static_cast<unsigned long long>(g_shapes_seen / 2), static_cast<unsigned long long>(g_batches_seen / 2), g_failures - before);
    }
    // a batch that fills up in the middle of a strip (65,536 shapes), and lists started while it is drawn (kStreamStep)
    for (std::uint64_t n = 1; n <= 2; ++n) {
        g_seed = n * 0xD1342543DE82EF95ull;
        std::vector<Step> steps = make_case();
        std::erase_if(steps, [](const Step &s) { return !s.run.empty() || s.reg == 0; });
        steps.push_back({0x40, 639u << 16 | (447ull << 48), {}, false});
        steps.push_back({0x47, 1u << 16 | (1u << 17), {}, false});
        steps.push_back({0x00, 4u | 8u, {}, false});
        for (int i = 0; i < 700; ++i) steps.push_back(vertices(4, 100 + rnd(250), 6, 6, false));
        check(1000000 + n, steps, lists);
    }
    std::printf("%s: %d different\n", g_failures ? "FAILED" : "passed", g_failures);
    return g_failures ? 1 : 0;
}

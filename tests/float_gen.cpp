// Writes the inputs and tables for the generated-code part of tests/float_fuzz.py: a small program for the main processor with every
// instruction of tests/float_ops.hpp in a function of its own (float.elf, for eerecomp), and the same vector instructions as compiled
// microprograms (vu.inc). Nothing here comes from a game. Run by tests/float_fuzz.py: float_gen <folder>.
#define main vurecomp_main
#include "recomp/vurecomp_gen.cpp"
#undef main
#include "float_ops.hpp"

#include <cstdio>

namespace {

using fuzz::u32;
constexpr u32 kBase = 0x00100000u, kReturn = 0x03E00008u, kLowerNop = 0x8000033Cu, kUpperNop = 0x000002FFu, kEnd = 0x40000000u;

void word_at(std::vector<std::uint8_t> &to, std::size_t at, u32 v) { std::memcpy(to.data() + at, &v, 4); }

// The instruction, then the flags are read (so the program has to leave them) and it ends. `extra` puts float arithmetic without a
// flag in front of it, enough for the generator to clean results up late, with the processor's own handling of denormals.
std::string microprogram(const fuzz::VuOp &op, int unit, int extra, std::uint64_t key, std::string &name) {
    Program p{key, 0, std::vector<std::uint8_t>(unit ? 16384 : 4096)};
    p.unit = unit;
    u32 pc = 0;
    const auto put = [&](u32 lo, u32 hi) {
        word_at(p.code, pc, lo);
        word_at(p.code, pc + 4, hi);
        pc += 8;
    };
    for (int i = 0; i < extra; ++i) put(kLowerNop, 1u << 21 | (20u + static_cast<u32>(i)) << 6 | 0x28u);  // ADD.w vf20.., vf00, vf00
    if (op.fdiv()) {
        put(0x80000000u | op.word, kUpperNop);
        put(0x800003BFu, kUpperNop);  // WAITQ
    } else {
        put(kLowerNop, op.word);
    }
    for (int i = 0; i < 4; ++i) put(kLowerNop, kUpperNop);
    put(0x1Cu << 25 | 4u << 16, kUpperNop);                  // FCGET vi4
    put(0x1Au << 25 | 3u << 16 | 5u << 11, kUpperNop);       // FMAND vi3, vi5
    put(0x16u << 25 | 2u << 16 | 0xFu, kUpperNop | kEnd);    // FSAND vi2, 15
    put(kLowerNop, kUpperNop);
    return generate(p, name);
}

}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    const fs::path out = argv[1];
    std::vector<u32> code;
    const auto vu = fuzz::vu_ops();
    const auto &ee = fuzz::ee_ops();
    const std::size_t count = ee.size() + vu.size();
    const u32 functions = kBase + static_cast<u32>(4 * (2 * count + 2));
    for (std::size_t i = 0; i < count; ++i) code.insert(code.end(), {0x0C000000u | (functions + static_cast<u32>(12 * i)) >> 2, 0u});
    code.insert(code.end(), {kReturn, 0u});
    for (const auto &op : ee) code.insert(code.end(), {op.word, kReturn, 0u});
    for (const auto &op : vu) code.insert(code.end(), {0x4A000000u | op.word, kReturn, 0u});

    const u32 size = static_cast<u32>(4 * code.size());
    std::vector<std::uint8_t> elf(0x100 + size);
    const std::uint8_t magic[7] = {0x7F, 'E', 'L', 'F', 1, 1, 1};
    std::memcpy(elf.data(), magic, 7);
    const std::uint16_t kind[2] = {2, 8}, sizes[6] = {52, 32, 1, 40, 0, 0};
    std::memcpy(elf.data() + 16, kind, 4);
    const u32 head[5] = {1, kBase, 52, 0, 0};
    std::memcpy(elf.data() + 20, head, 20);
    std::memcpy(elf.data() + 40, sizes, 12);
    const u32 segment[8] = {1, 0x100, kBase, 0, size, size, 5, 4};
    std::memcpy(elf.data() + 52, segment, 32);
    std::memcpy(elf.data() + 0x100, code.data(), size);
    std::ofstream(out / "float.elf", std::ios::binary).write(reinterpret_cast<const char *>(elf.data()), static_cast<std::streamsize>(elf.size()));

    std::ofstream text(out / "vu.inc");
    text << std::format("inline constexpr std::uint32_t kFunctions = 0x{:08X}u;\n", functions);
    std::string tables;
    std::uint64_t key = 1;
    const struct { const char *table; int unit, extra; } kinds[] = {{"kVu0", 0, 0}, {"kVu1", 1, 0}, {"kVu1Long", 1, 10}};
    for (const auto &k : kinds) {
        tables += std::format("const ps2::vu::ProgramFn {}[] = {{", k.table);
        bool body = false;
        for (const auto &op : vu) {
            std::string name;
            if (op.dest == 15 || op.dest == 14 || op.fdiv()) {  // one mask is enough here: the masks are the header's business
                const std::string program = microprogram(op, k.unit, k.extra, key++, name);
                body = body || program.find("_b(") != std::string::npos;
                text << program;
            }
            tables += name.empty() ? std::string("nullptr, ") : "&" + name + ", ";
        }
        tables += "};\n";
        if (k.extra && !body) {
            std::fprintf(stderr, "float_gen: the long programs are not long enough for the late clean-up any more\n");
            return 1;
        }
    }
    text << tables;
    return 0;
}

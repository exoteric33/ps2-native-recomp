// No game data: what BDEC hands out (runtime/src/ipu/ipu.cpp). ISO/IEC 13818-2 (MPEG-2 video, 7.6.3.8 and 7.6.8) saturates a
// reconstructed intra block to 0..255 (an intra block has no prediction to add, so the transform's output is the pixel itself); only a
// non-intra block is a signed difference, which keeps its sign. IDEC already saturated its intra output; BDEC handed out the raw
// transform output (-256..255), whose ringing around a sharp edge goes a few counts below 0 (a game that packs BDEC's output straight
// to bytes shows -28 as 228).
//
// A macroblock made by hand (4 luma blocks and 2 chroma blocks, no picture needed):
//   intra, DC 0 and one AC coefficient: the output rings above and below 0 -> every value must be in 0..255 and the negative half be 0
//   intra, DC 255 and the same AC coefficient: values stop at 255 (the transform's own output already stops at -256..255, so only the
//     low end could leave 0..255; this case guards the high end)
//   intra, DC 128 and no AC: flat 128, unchanged
//   non-intra, block 0 with one DC coefficient of -1: the difference is negative and must stay negative; blocks 1..5 are zero
// Prints one line per case; exits 1 when a case is wrong.
#include "ipu/ipu.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

namespace ipu = ps2::ipu;

constexpr std::uint32_t kCmd = 0x10002000u, kCtrl = 0x10002010u;

std::vector<std::uint8_t> pack(const std::string &bits) {
    std::vector<std::uint8_t> bytes((bits.size() + 7) / 8 + 64, 0);
    for (std::size_t i = 0; i < bits.size(); ++i)
        if (bits[i] == '1') bytes[i / 8] |= static_cast<std::uint8_t>(0x80u >> (i % 8));
    bytes.resize((bytes.size() + 15) / 16 * 16);
    return bytes;
}

// One macroblock of 384 values (16 x 16 luma in 8 x 8 blocks' places, then Cb, Cr: the order the program writes them)
std::vector<std::int16_t> run(std::uint32_t cmd, const std::string &bits) {
    ipu::reset();
    ipu::write32(kCtrl, 0x40000000u);  // IPU_CTRL RST (bit 30)
    const std::vector<std::uint8_t> in = pack(bits);
    for (std::size_t i = 0; i < in.size(); i += 16) ipu::write_fifo(in.data() + i);
    ipu::write32(kCmd, cmd);
    std::vector<std::int16_t> out(384, 0x7777);
    std::uint8_t q[16];
    for (int i = 0; i < 48; ++i) {
        ipu::read_fifo(q);
        std::memcpy(reinterpret_cast<std::uint8_t *>(out.data()) + i * 16, q, 16);
    }
    return out;
}

// The DC predictions are per channel (Y, Cb, Cr): the first Y block moves its prediction by `luma_first`, the other three Y blocks
// by 0 ("100"), and Cb and Cr by their own first difference; each string is a size code followed by the difference's bits.
std::string intra_macroblock(const std::string &luma_first, const std::string &chroma_first, bool with_ac) {
    const auto block = [&](const std::string &dc) { return dc + (with_ac ? "110" : "") + "10"; };  // AC: run 0 level +1; end of block
    std::string s = block(luma_first);
    for (int b = 1; b < 4; ++b) s += block("100");  // luma DC difference 0
    s += block(chroma_first);
    s += block(chroma_first);
    return s;
}

int failed = 0;
void say(bool ok, const char *name, const std::vector<std::int16_t> &v) {
    const auto [lo, hi] = std::minmax_element(v.begin(), v.end());
    failed += !ok;
    std::printf("%s %-52s values %d .. %d\n", ok ? "ok  " : "FAIL", name, *lo, *hi);
}

}  // namespace

int main() {
    // BDEC (2), intra (bit 27), reset the DC predictions (bit 26), frame structure, QSC 24, no bits skipped
    const std::uint32_t intra_cmd = 0x20000000u | (1u << 27) | (1u << 26) | (24u << 16);
    // The DC predictions start at 128: a difference of -128 (size 8, bits 01111111) makes 0, one of +127 (size 7, bits 1111111) makes 255
    {
        const auto v = run(intra_cmd, intra_macroblock("1111110" "01111111", "11111110" "01111111", true));
        const auto [lo, hi] = std::minmax_element(v.begin(), v.end());
        say(*lo == 0 && *hi <= 255 && *hi > 0, "intra, DC 0 + one AC: ringing below 0 is saturated", v);
    }
    {
        // DC 255: the difference +127 is size 7: luma "111110" + 1111111, chroma "1111110" + 1111111
        const auto v = run(intra_cmd, intra_macroblock("111110" "1111111", "1111110" "1111111", true));
        const auto [lo, hi] = std::minmax_element(v.begin(), v.end());
        say(*hi == 255 && *lo >= 0, "intra, DC 255 + one AC: stays at 255", v);
    }
    {
        const auto v = run(intra_cmd, intra_macroblock("100", "00", false));  // DC difference 0 everywhere (luma size 0 "100", chroma "00")
        const auto [lo, hi] = std::minmax_element(v.begin(), v.end());
        say(*lo == 128 && *hi == 128, "intra, DC 128, no AC: flat 128", v);
    }
    {
        // non-intra: no DC predictions, the coded block pattern "111" = blocks 0..3; each coded block: first coefficient -1 ("11"), end "10"
        const std::uint32_t cmd = 0x20000000u | (8u << 16);
        std::string s = "111";
        for (int b = 0; b < 4; ++b) s += "1110";
        const auto v = run(cmd, s);
        const auto [lo, hi] = std::minmax_element(v.begin(), v.end());
        say(*lo < 0 && *hi <= 0, "non-intra, DC -1: the difference keeps its sign", v);
    }
    std::printf("ipu bdec intra: %d failed\n", failed);
    return failed ? 1 : 0;
}

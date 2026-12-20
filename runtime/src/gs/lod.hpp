#pragma once

#include <bit>
#include <cstdint>

namespace ps2::gs {

// The GS uses the exponent and the first seven mantissa bits of |Q|. Each word packs the four TEX1.L steps in sixteenths,
// L = 0 in the low byte. Measured from the blue channel of the lod-grid and lod-grid-2 captures on a PS2:
// https://github.com/ooPo/project-emotion/tree/b302c455454f970f456db4f93b184f3dc922196e/tests/hardware/results
// The 128 values are the 512 steps of that project's docs/hardware/tables/gs-level-of-detail-steps.csv, packed four to a word.
// That project is BSD-3-Clause licensed and carries this notice, which stays with the table:
//
//   Copyright (c) 2026, Naomi Peori
//   All rights reserved.
//   Redistribution and use in source and binary forms, with or without modification, are permitted provided that the following
//   conditions are met: 1. Redistributions of source code must retain the above copyright notice, this list of conditions and the
//   following disclaimer. 2. Redistributions in binary form must reproduce the above copyright notice, this list of conditions and
//   the following disclaimer in the documentation and/or other materials provided with the distribution. 3. Neither the name of the
//   copyright holder nor the names of its contributors may be used to endorse or promote products derived from this software without
//   specific prior written permission.
//   THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT
//   NOT LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL
//   THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
//   (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
//   INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE
//   OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
inline constexpr std::uint32_t kLodSteps[128] = {
    0x00000000u, 0x01010000u, 0x03020100u, 0x04020100u, 0x06030201u, 0x07040201u, 0x08040201u, 0x0A050201u,
    0x0B060301u, 0x0D070302u, 0x0E070402u, 0x0F080402u, 0x11090402u, 0x12090402u, 0x130A0502u, 0x140A0502u,
    0x160B0603u, 0x170C0603u, 0x180C0603u, 0x1A0D0603u, 0x1B0E0703u, 0x1C0E0703u, 0x1D0F0703u, 0x1F100804u,
    0x20100804u, 0x21110804u, 0x22110904u, 0x23120904u, 0x25130905u, 0x26130905u, 0x27140A05u, 0x28140A05u,
    0x29150A05u, 0x2A150A05u, 0x2C160B05u, 0x2D170B05u, 0x2E170C06u, 0x2F180C06u, 0x30180C06u, 0x31190C06u,
    0x32190D06u, 0x331A0D06u, 0x341A0D06u, 0x351B0D06u, 0x371C0E07u, 0x381C0E07u, 0x391D0E07u, 0x3A1D0E07u,
    0x3B1E0F07u, 0x3C1E0F07u, 0x3D1F0F07u, 0x3E1F0F07u, 0x3F201008u, 0x40201008u, 0x41211008u, 0x42211008u,
    0x43221108u, 0x44221108u, 0x45231108u, 0x46231108u, 0x47241209u, 0x48241209u, 0x49251209u, 0x4A251209u,
    0x4B261309u, 0x4C261309u, 0x4D271309u, 0x4E271309u, 0x4F28140Au, 0x5028140Au, 0x5129140Au, 0x5129140Au,
    0x5229150Au, 0x532A150Au, 0x542A150Au, 0x552B150Au, 0x562B160Bu, 0x572C160Bu, 0x582C160Bu, 0x592D160Bu,
    0x5A2D170Bu, 0x5B2E170Bu, 0x5B2E170Bu, 0x5C2E170Bu, 0x5D2F170Cu, 0x5E2F170Cu, 0x5F30180Cu, 0x6030180Cu,
    0x6131180Cu, 0x6131180Cu, 0x6231190Cu, 0x6332190Cu, 0x6432190Du, 0x6533190Du, 0x66331A0Du, 0x67341A0Du,
    0x67341A0Du, 0x68341A0Du, 0x69351A0Du, 0x6A351A0Du, 0x6B361B0Du, 0x6B361B0Du, 0x6C361B0Du, 0x6D371B0Du,
    0x6E371C0Eu, 0x6F381C0Eu, 0x6F381C0Eu, 0x70381C0Eu, 0x71391C0Eu, 0x72391C0Eu, 0x733A1D0Eu, 0x733A1D0Eu,
    0x743A1D0Fu, 0x753B1D0Fu, 0x763B1E0Fu, 0x763B1D0Eu, 0x773C1E0Fu, 0x783C1E0Fu, 0x793D1E0Fu, 0x793D1E0Fu,
    0x7A3D1F0Fu, 0x7B3E1F0Fu, 0x7C3E1F0Fu, 0x7C3E1F0Fu, 0x7D3F1F10u, 0x7E3F1F10u, 0x7F402010u, 0x7F402010u,
};

inline std::uint32_t lod_bin(float q) {
    return (std::bit_cast<std::uint32_t>(q) >> 16) & 0x7FFFu;
}

// K and the result are in sixteenths. A continuous log2 can select a finer mip level before the game uploads it.
inline int lod16(std::uint32_t bin, unsigned l, int k16) {
    const int exponent = static_cast<int>(bin >> 7) - 127;
    const int step = static_cast<int>((kLodSteps[bin & 127u] >> (8 * l)) & 255u);
    return k16 - (16 << l) * exponent - step;
}

}  // namespace ps2::gs

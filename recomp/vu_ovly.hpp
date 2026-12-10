#pragma once

// Static VU1 microprogram extraction from a boot ELF's .DVP.ovlytab / .DVP.ovlystrtab
// linker tables (#183). Each 12-byte row names a VU overlay section, its EE load
// address (LMA) and its VU1 destination address (VMA). The bytes are read from the
// loaded PT_LOAD segment at LMA (not from the named section, which can be all zeros)
// and accepted only when the 32-bit word immediately before LMA is a matching VIF
// MPG command (opcode 0x4A, size == section size, IMM * 8 == VMA).
//
// Microprograms larger than 2 KiB (one MPG's 256 * 8 byte maximum) are emitted by
// the Sony DVP assembler as consecutive MPG rows separated only by VIF NOP words;
// those chunks are merged into one 16 KiB VU1 code image before entry points are
// collected.

#include "vurecomp_gen.hpp"

#include "ps2/os.hpp"
#include "ps2/vu_ops.hpp"

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace ps2::vu_ovly {

namespace detail {

template <typename T>
inline bool read_at(std::span<const std::uint8_t> data, std::uint64_t offset, T &out) {
    if (offset > data.size() || sizeof(T) > data.size() - offset) return false;
    std::memcpy(&out, data.data() + offset, sizeof(T));
    return true;
}

struct LoadSegment {
    std::uint32_t vaddr = 0;
    std::uint32_t offset = 0;
    std::uint32_t filesz = 0;
};

inline bool read_vaddr(std::span<const std::uint8_t> data, const std::vector<LoadSegment> &segs,
                       std::uint32_t addr, std::uint32_t size, std::uint8_t *dst) {
    const std::uint64_t end = std::uint64_t{addr} + size;
    for (const LoadSegment &s : segs) {
        const std::uint64_t seg_end = std::uint64_t{s.vaddr} + s.filesz;
        if (addr >= s.vaddr && end <= seg_end) {
            const std::uint64_t off = std::uint64_t{s.offset} + (addr - s.vaddr);
            if (off > data.size() || size > data.size() - off) return false;
            std::memcpy(dst, data.data() + off, size);
            return true;
        }
    }
    return false;
}

inline bool read_vaddr_u32(std::span<const std::uint8_t> data, const std::vector<LoadSegment> &segs,
                           std::uint32_t addr, std::uint32_t &out) {
    std::uint8_t buf[4];
    if (!read_vaddr(data, segs, addr, 4, buf)) return false;
    std::memcpy(&out, buf, 4);
    return true;
}

inline std::string read_cstr(std::span<const std::uint8_t> data, std::uint64_t base, std::uint64_t limit, std::uint64_t off) {
    if (off >= limit || base > data.size() || limit > data.size() - base) return {};
    const std::uint8_t *start = data.data() + base + off;
    const std::size_t max_len = static_cast<std::size_t>(limit - off);
    const void *nul = std::memchr(start, 0, max_len);
    const std::size_t len = nul ? static_cast<std::size_t>(static_cast<const std::uint8_t *>(nul) - start) : max_len;
    return std::string(reinterpret_cast<const char *>(start), len);
}

struct Chunk {
    std::uint32_t ee_addr = 0;
    std::uint32_t vu_addr = 0;
    std::vector<std::uint8_t> bytes;
};

}  // namespace detail

struct ExtractResult {
    bool ok = true;
    std::string error;
    std::size_t rows_matched = 0;
    std::size_t groups = 0;
    std::vector<ps2::vurecomp::Input> inputs;
};

// Extracts VU1 microprogram candidates from an ELF32 buffer. Returns ok=true with
// empty inputs when the ELF has no .DVP.ovlytab / .DVP.ovlystrtab sections.
// Each returned Input receives an increasing order starting at first_order (>= 1),
// keeping boot-ELF candidates in deterministic early files ahead of later recordings.
inline ExtractResult extract_from_bytes(std::span<const std::uint8_t> data, std::uint64_t first_order = 1) {
    ExtractResult out;
    if (data.size() < 52 || std::memcmp(data.data(), "\x7f" "ELF\x01\x01", 6) != 0) {
        out.ok = false;
        out.error = "not a little-endian ELF32 file";
        return out;
    }
    std::uint32_t phoff = 0, shoff = 0;
    std::uint16_t phentsize = 0, phnum = 0, shentsize = 0, shnum = 0, shstrndx = 0;
    detail::read_at(data, 28, phoff);
    detail::read_at(data, 32, shoff);
    detail::read_at(data, 42, phentsize);
    detail::read_at(data, 44, phnum);
    detail::read_at(data, 46, shentsize);
    detail::read_at(data, 48, shnum);
    detail::read_at(data, 50, shstrndx);

    if (!shoff || !shnum || shentsize < 40 || shstrndx >= shnum) return out;
    if (std::uint64_t{shoff} + std::uint64_t{shnum} * shentsize > data.size()) return out;

    std::vector<detail::LoadSegment> segs;
    if (phoff && phnum && phentsize >= 32) {
        for (std::uint32_t i = 0; i < phnum; ++i) {
            const std::uint64_t ph = std::uint64_t{phoff} + std::uint64_t{i} * phentsize;
            std::uint32_t p_type = 0, p_off = 0, p_vaddr = 0, p_filesz = 0;
            if (!detail::read_at(data, ph, p_type) || p_type != 1u) continue;
            if (!detail::read_at(data, ph + 4, p_off) || !detail::read_at(data, ph + 8, p_vaddr) || !detail::read_at(data, ph + 16, p_filesz))
                continue;
            if (!p_filesz || std::uint64_t{p_off} + p_filesz > data.size()) continue;
            segs.push_back(detail::LoadSegment{p_vaddr, p_off, p_filesz});
        }
    }
    if (segs.empty()) return out;

    const std::uint64_t shstr_hdr = std::uint64_t{shoff} + std::uint64_t{shstrndx} * shentsize;
    std::uint32_t shstr_off = 0, shstr_size = 0;
    if (!detail::read_at(data, shstr_hdr + 16, shstr_off) || !detail::read_at(data, shstr_hdr + 20, shstr_size)) return out;
    if (std::uint64_t{shstr_off} + shstr_size > data.size()) return out;

    struct SectionInfo {
        std::uint32_t addr = 0;
        std::uint32_t offset = 0;
        std::uint32_t size = 0;
    };
    std::unordered_map<std::string, SectionInfo> sections;
    sections.reserve(shnum);
    for (std::uint32_t i = 0; i < shnum; ++i) {
        const std::uint64_t sh = std::uint64_t{shoff} + std::uint64_t{i} * shentsize;
        std::uint32_t sh_name = 0, sh_addr = 0, sh_offset = 0, sh_size = 0;
        if (!detail::read_at(data, sh, sh_name) || !detail::read_at(data, sh + 12, sh_addr) ||
            !detail::read_at(data, sh + 16, sh_offset) || !detail::read_at(data, sh + 20, sh_size))
            continue;
        std::string name = detail::read_cstr(data, shstr_off, shstr_size, sh_name);
        if (!name.empty()) sections.emplace(std::move(name), SectionInfo{sh_addr, sh_offset, sh_size});
    }

    const auto it_tab = sections.find(".DVP.ovlytab");
    const auto it_str = sections.find(".DVP.ovlystrtab");
    if (it_tab == sections.end() || it_str == sections.end()) return out;

    const SectionInfo tab = it_tab->second;
    const SectionInfo str = it_str->second;
    if (std::uint64_t{tab.offset} + tab.size > data.size() || std::uint64_t{str.offset} + str.size > data.size()) return out;

    std::vector<std::vector<detail::Chunk>> groups;
    for (std::uint64_t row = 0; row + 12u <= tab.size; row += 12u) {
        std::uint32_t name_field = 0, ee_addr = 0, vu_addr = 0;
        detail::read_at(data, tab.offset + row, name_field);
        detail::read_at(data, tab.offset + row + 4u, ee_addr);
        detail::read_at(data, tab.offset + row + 8u, vu_addr);

        // Older Sony DVP linkers give .DVP.ovlystrtab a non-zero sh_addr and store
        // (sh_addr + offset) in the row; newer ones store a 0-based offset with sh_addr == 0.
        std::uint32_t name_off = 0;
        if (str.addr != 0u && name_field >= str.addr && name_field - str.addr < str.size)
            name_off = name_field - str.addr;
        else if (name_field < str.size)
            name_off = name_field;
        else
            continue;

        const std::string sec_name = detail::read_cstr(data, str.offset, str.size, name_off);
        const auto it_sec = sections.find(sec_name);
        if (it_sec == sections.end()) continue;

        const std::uint32_t sec_size = it_sec->second.size;
        if (sec_size == 0u || (sec_size & 7u) != 0u || (vu_addr & 7u) != 0u || vu_addr >= 16384u || sec_size > 16384u - vu_addr || ee_addr < 4u)
            continue;

        std::uint32_t mpg = 0;
        if (!detail::read_vaddr_u32(data, segs, ee_addr - 4u, mpg)) continue;
        const std::uint32_t cmd = (mpg >> 24) & 0x7Fu;
        const std::uint32_t num = (mpg >> 16) & 0xFFu;
        const std::uint32_t imm = mpg & 0xFFFFu;
        const std::uint32_t mpg_bytes = (num ? num : 256u) * 8u;
        if (cmd != 0x4Au || mpg_bytes != sec_size || imm * 8u != vu_addr) continue;

        detail::Chunk chunk{ee_addr, vu_addr, std::vector<std::uint8_t>(sec_size)};
        if (!detail::read_vaddr(data, segs, ee_addr, sec_size, chunk.bytes.data())) continue;
        ++out.rows_matched;

        bool merged = false;
        if (!groups.empty()) {
            const detail::Chunk &prev = groups.back().back();
            const std::uint64_t prev_ee_end = std::uint64_t{prev.ee_addr} + prev.bytes.size();
            const std::uint64_t prev_vu_end = std::uint64_t{prev.vu_addr} + prev.bytes.size();
            if (vu_addr == prev_vu_end && ee_addr >= prev_ee_end + 4u && ee_addr - prev_ee_end <= 16u && ((ee_addr - prev_ee_end) & 3u) == 0u) {
                bool only_nops = true;
                for (std::uint32_t p = static_cast<std::uint32_t>(prev_ee_end); p < ee_addr - 4u; p += 4u) {
                    std::uint32_t w = 0;
                    if (!detail::read_vaddr_u32(data, segs, p, w) || w != 0u) {
                        only_nops = false;
                        break;
                    }
                }
                if (only_nops) {
                    groups.back().push_back(std::move(chunk));
                    merged = true;
                }
            }
        }
        if (!merged) {
            std::vector<detail::Chunk> g;
            g.push_back(std::move(chunk));
            groups.push_back(std::move(g));
        }
    }

    out.groups = groups.size();
    std::uint64_t order = first_order ? first_order : 1ull;
    for (const auto &grp : groups) {
        std::vector<std::uint8_t> image(16384u, 0u);
        for (const detail::Chunk &c : grp) std::memcpy(image.data() + c.vu_addr, c.bytes.data(), c.bytes.size());

        const std::uint32_t v0 = grp.front().vu_addr;
        const std::uint32_t v1 = grp.back().vu_addr + static_cast<std::uint32_t>(grp.back().bytes.size());

        // Justified entry points inside [v0, v1):
        //   1. The start of the overlay image (v0).
        //   2. The instruction after an [E]-bit pair and its delay slot (end of a microprogram / MSCNT boundary).
        //   3. The instruction after an unconditional B or JR and its delay slot (jump tables and routine starts
        //      that cannot be reached by fall-through).
        // vurecomp_gen::generate_files then adds BAL/JALR return sites and IADDIU-vi00 targets from each root.
        std::set<std::uint32_t> entries;
        entries.insert(v0);
        for (std::uint32_t pc = v0; pc < v1; pc += 8u) {
            std::uint32_t lo = 0, hi = 0;
            std::memcpy(&lo, image.data() + pc, 4);
            std::memcpy(&hi, image.data() + pc + 4u, 4);
            if (pc + 16u >= v1) continue;
            if (hi & 0x40000000u) {
                entries.insert(pc + 16u);
            } else if (!(hi & 0x80000000u)) {
                const std::uint32_t op = lo >> 25;
                if (op == 0x20u || op == 0x24u) entries.insert(pc + 16u);
            }
        }

        for (std::uint32_t entry : entries) {
            std::uint32_t lo = 0, hi = 0;
            std::memcpy(&lo, image.data() + entry, 4);
            std::memcpy(&hi, image.data() + entry + 4u, 4);
            if (lo == 0u && hi == 0u) continue;
            if (ps2::vu::branch_in_delay_slot(image.data(), 16383u, entry)) continue;
            out.inputs.push_back(ps2::vurecomp::Input{0u, entry, image, 1, order++});
        }
    }
    return out;
}

inline ExtractResult extract_from_file(const std::filesystem::path &path, std::uint64_t first_order = 1) {
    std::ifstream f(path, std::ios::binary);
    if (!f) {
        ExtractResult out;
        out.ok = false;
        out.error = "cannot open ELF: " + ps2::os::utf8(path);
        return out;
    }
    const std::vector<std::uint8_t> data{std::istreambuf_iterator<char>(f), {}};
    return extract_from_bytes(data, first_order);
}

}  // namespace ps2::vu_ovly

#include "elf.hpp"

#include "ps2/os.hpp"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <iterator>
#include <stdexcept>

namespace recomp {

namespace {

template <typename T>
T read(std::span<const std::uint8_t> data, std::size_t offset) {
    if (offset + sizeof(T) > data.size()) throw std::runtime_error("truncated ELF file");
    T value;
    std::memcpy(&value, data.data() + offset, sizeof(T));
    return value;
}

}

Image Image::load(const std::string &path) {
    std::ifstream file(ps2::os::path(path), std::ios::binary);
    if (!file) throw std::runtime_error("cannot open " + path);
    const std::vector<std::uint8_t> data{std::istreambuf_iterator<char>(file), {}};
    return load(data);
}

bool no_file_code(std::span<const std::uint8_t> elf, std::uint32_t offset, std::uint32_t filesz) {
    if (!filesz) return true;
    if (std::uint64_t{offset} + filesz > elf.size()) return false;
    return std::all_of(elf.begin() + offset, elf.begin() + offset + filesz, [](std::uint8_t b) { return b == 0; });
}

bool is_code_window_phdr(std::span<const std::uint8_t> elf, std::uint32_t phoff, std::uint16_t phentsize, std::uint16_t phnum, std::uint32_t index) {
    const std::size_t at = static_cast<std::size_t>(phoff) + static_cast<std::size_t>(index) * phentsize;
    if (at + 32 > elf.size()) return false;
    const auto type = read<std::uint32_t>(elf, at);
    const auto offset = read<std::uint32_t>(elf, at + 4), vaddr = read<std::uint32_t>(elf, at + 8);
    const auto filesz = read<std::uint32_t>(elf, at + 16), memsz = read<std::uint32_t>(elf, at + 20);
    const auto flags = read<std::uint32_t>(elf, at + 24);
    if (type != 1u || !(flags & 1u) || !memsz || vaddr >= 0x02000000u) return false;
    if (no_file_code(elf, offset, filesz)) return true;
    // Distinct file-backed executable images linked at the same address are swapped in RAM
    // (e.g. Final Fantasy XII). An empty window can surround ordinary executable code (Tekken 5).
    for (std::uint32_t j = 0; j < phnum; ++j) {
        if (j == index) continue;
        const std::size_t other = static_cast<std::size_t>(phoff) + static_cast<std::size_t>(j) * phentsize;
        if (other + 32 > elf.size()) break;
        const auto otype = read<std::uint32_t>(elf, other);
        const auto ooffset = read<std::uint32_t>(elf, other + 4), ovaddr = read<std::uint32_t>(elf, other + 8);
        const auto ofilesz = read<std::uint32_t>(elf, other + 16);
        const auto omemsz = read<std::uint32_t>(elf, other + 20);
        const auto oflags = read<std::uint32_t>(elf, other + 24);
        if (otype == 1u && (oflags & 1u) && omemsz && ovaddr == vaddr && ooffset != offset &&
            !no_file_code(elf, ooffset, ofilesz)) return true;
    }
    return false;
}

Image Image::load(std::span<const std::uint8_t> data) {
    if (data.size() < 52 || std::memcmp(data.data(), "\x7f" "ELF\x01\x01", 6) != 0)
        throw std::runtime_error("not a little endian ELF32 file");

    Image image;
    image.entry_ = read<std::uint32_t>(data, 24);
    const auto phoff = read<std::uint32_t>(data, 28);
    const auto shoff = read<std::uint32_t>(data, 32);
    const auto phentsize = read<std::uint16_t>(data, 42), phnum = read<std::uint16_t>(data, 44);
    const auto shentsize = read<std::uint16_t>(data, 46), shnum = read<std::uint16_t>(data, 48);

    for (std::uint32_t i = 0; i < phnum; ++i) {
        const std::size_t ph = phoff + i * phentsize;
        if (read<std::uint32_t>(data, ph) != 1) continue;
        const auto offset = read<std::uint32_t>(data, ph + 4), vaddr = read<std::uint32_t>(data, ph + 8);
        const auto filesz = read<std::uint32_t>(data, ph + 16), memsz = read<std::uint32_t>(data, ph + 20);
        const auto flags = read<std::uint32_t>(data, ph + 24);
        if (offset + filesz > data.size()) throw std::runtime_error("segment outside the file");
        // An executable segment with no file code or linked at the same address as another file-backed image
        // is a code window: the game rewrites it at runtime, so it holds no fixed code to translate here
        // and any call into it goes through dynamic dispatch to whichever overlay is currently in RAM.
        if (is_code_window_phdr(data, phoff, phentsize, phnum, i)) continue;
        if (!filesz && !memsz) continue;
        // Segments outside the 32 MiB of main memory (the scratchpad at
        // 0x70000000, or an empty marker at 0x03000000..0x04000000) hold no
        // main-memory code or data for the static translator.
        if (vaddr >= 0x02000000u) continue;
        if (!filesz) {
            bool merged = false;
            for (auto &existing : image.segments_) {
                if (!existing.executable && existing.initialized_size == 0 && existing.address == vaddr) {
                    if (memsz > existing.bytes.size()) existing.bytes.resize(memsz);
                    merged = true;
                    break;
                }
            }
            if (merged) continue;
        }
        Segment segment{vaddr, std::vector<std::uint8_t>(memsz), (flags & 1u) != 0, filesz};
        std::memcpy(segment.bytes.data(), data.data() + offset, filesz);
        image.segments_.push_back(std::move(segment));
    }

    const auto shstrndx = read<std::uint16_t>(data, 50);
    for (std::uint32_t i = 0; shoff && i < shnum; ++i) {
        const std::size_t sh = shoff + i * shentsize;
        if (read<std::uint32_t>(data, sh + 4) == 1 && shstrndx < shnum) {
            const std::size_t name = read<std::uint32_t>(data, shoff + shstrndx * shentsize + 16) + read<std::uint32_t>(data, sh);
            if (name + 6 <= data.size() && std::memcmp(data.data() + name, ".text", 6) == 0) {
                const auto address = read<std::uint32_t>(data, sh + 12), size = read<std::uint32_t>(data, sh + 20);
                image.text_ = {address, address + size};
            }
        }
        if (read<std::uint32_t>(data, sh + 4) != 2) continue;
        const auto symoff = read<std::uint32_t>(data, sh + 16), symsize = read<std::uint32_t>(data, sh + 20);
        const auto link = read<std::uint32_t>(data, sh + 24);
        const auto stroff = read<std::uint32_t>(data, shoff + link * shentsize + 16);
        for (std::size_t s = symoff; s + 16 <= symoff + symsize; s += 16) {
            const auto name = read<std::uint32_t>(data, s), value = read<std::uint32_t>(data, s + 4);
            if ((data[s + 12] & 15u) != 2u || !value) continue;
            image.symbols_[value] = reinterpret_cast<const char *>(data.data() + stroff + name);
        }
    }
    return image;
}

Image Image::raw(std::uint32_t address, std::vector<std::uint8_t> bytes, std::pair<std::uint32_t, std::uint32_t> text) {
    Image image;
    const auto initialized_size = static_cast<std::uint32_t>(bytes.size());
    image.segments_.push_back(Segment{address, std::move(bytes), true, initialized_size});
    image.text_ = text;
    return image;
}

std::optional<std::uint32_t> Image::word(std::uint32_t address) const {
    for (const auto &segment : segments_) {
        if (address >= segment.address && address - segment.address + 4 <= segment.bytes.size()) {
            std::uint32_t value;
            std::memcpy(&value, segment.bytes.data() + (address - segment.address), 4);
            return value;
        }
    }
    return std::nullopt;
}

bool Image::executable(std::uint32_t address) const {
    // Zero-filled memory is data until the game loads code there. Translating its
    // initial zeroes would mask a fixed-address overlay loaded into that space.
    for (const auto &segment : segments_)
        if (segment.executable && address >= segment.address && address - segment.address < segment.initialized_size)
            return true;
    return false;
}

}

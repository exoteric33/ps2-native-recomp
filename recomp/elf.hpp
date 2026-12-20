#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <span>
#include <utility>
#include <vector>

namespace recomp {

// No code from the file: an executable segment with no file contents, or with file contents that are all zero bytes, is a code
// window the game fills while it runs. Suikoden V links its overlays to a segment of 0x92A80 zero bytes at 0x00A51600, and the
// program calls into it directly: translating the zeros gave those calls a run of no-ops in place of the overlay that is there.
bool no_file_code(std::span<const std::uint8_t> elf, std::uint32_t offset, std::uint32_t filesz);

// True when PT_LOAD program header `index` is a runtime-swapped code window: an executable segment in main RAM with memsz > 0
// that either has no file code (no_file_code) or shares its virtual address with a distinct file-backed executable PT_LOAD segment.
bool is_code_window_phdr(std::span<const std::uint8_t> elf, std::uint32_t phoff, std::uint16_t phentsize, std::uint16_t phnum, std::uint32_t index);

struct Segment {
    std::uint32_t address{};
    std::vector<std::uint8_t> bytes;
    bool executable{};
    std::uint32_t initialized_size{};
};

// A table of function pointers the start-up code runs: the static constructors and destructors of the C++ program.
struct InitTable {
    std::uint32_t address{};
    std::uint32_t size{};      // bytes
    std::string source;        // where it was found: "section .ctors", "symbols __CTOR_LIST__"
};

class Image {
public:
    static Image load(const std::string &path);
    static Image load(std::span<const std::uint8_t> data);
    static Image raw(std::uint32_t address, std::vector<std::uint8_t> bytes, std::pair<std::uint32_t, std::uint32_t> text);

    std::uint32_t entry() const { return entry_; }
    const std::vector<Segment> &segments() const { return segments_; }
    const std::map<std::uint32_t, std::string> &symbols() const { return symbols_; }
    std::pair<std::uint32_t, std::uint32_t> text() const { return text_; }
    // The tables of constructors and destructors (.ctors, .dtors, .init_array, .fini_array, .preinit_array): from the section headers
    // when there are some, else from the marker symbols (__CTOR_LIST__ ... __CTOR_END__). Empty for a stripped file and for a raw image.
    const std::vector<InitTable> &init_tables() const { return init_tables_; }
    // True for an image read from an ELF file (Image::load), false for a block of memory (Image::raw).
    bool from_file() const { return from_file_; }

    std::optional<std::uint32_t> word(std::uint32_t address) const;
    bool executable(std::uint32_t address) const;
    void add_symbol(std::uint32_t address, std::string name) { symbols_[address] = std::move(name); }

private:
    std::uint32_t entry_{};
    std::vector<Segment> segments_;
    std::map<std::uint32_t, std::string> symbols_;
    std::pair<std::uint32_t, std::uint32_t> text_{};
    std::vector<InitTable> init_tables_;
    bool from_file_ = false;
};

}

// No game data: in a netplay session player 2 plays with the host's memory card. Two things must hold whatever is on that card:
//   - nothing of the session reaches player 2's own files: not by the timer, not at the end, not after a crash, not as a copy for a report, and a
//     "<card>.tmp" an earlier run left is not touched either. Same files, same bytes, same dates.
//   - the image comes from somebody else's PC. Random and damaged ones, read and written by random card commands, never lead outside the buffers
//     (built with -fsanitize=address this test finds one byte too many).
//   ps2borrowedcardtest [rounds]
#include "iop/mcfs.hpp"
#include "iop/sio2.hpp"
#include "ps2/os.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <random>
#include <string>
#include <utility>
#include <vector>

namespace {
namespace fs = std::filesystem;
namespace sio2 = ps2::iop::sio2;
using Bytes = std::vector<std::uint8_t>;
constexpr std::uint32_t kPage = 528, kPages = 16384;
constexpr std::size_t kCard = std::size_t{kPage} * kPages;

int failed = 0;
void check(bool ok, const std::string &what) {
    if (!ok) { ++failed; std::fprintf(stderr, "FAIL: %s\n", what.c_str()); }
}

// One command to the card, as the game's card driver sends it: the answer's bytes
Bytes command(const Bytes &in, std::uint32_t answer) {
    sio2::write(0x1F808268u, 0xC);
    sio2::write(0x1F808200u, 2u | static_cast<std::uint32_t>(in.size()) << 8 | answer << 18);
    for (const std::uint8_t b : in) sio2::write(0x1F808260u, b);
    Bytes out(answer);
    for (auto &b : out) b = static_cast<std::uint8_t>(sio2::read(0x1F808264u));
    return out;
}
void at_page(std::uint8_t what, std::uint32_t page) {  // 0x21 erase, 0x22 write, 0x23 read
    Bytes in{0x81, what, static_cast<std::uint8_t>(page), static_cast<std::uint8_t>(page >> 8), static_cast<std::uint8_t>(page >> 16), static_cast<std::uint8_t>(page >> 24)};
    in.push_back(in[2] ^ in[3] ^ in[4] ^ in[5]);
    in.resize(9);
    command(in, 9);
}
Bytes read_some(std::uint8_t size) {
    Bytes in{0x81, 0x43, size};
    in.resize(size + 6u);
    const Bytes out = command(in, size + 6u);
    return {out.begin() + 4, out.begin() + 4 + size};
}
void write_some(const Bytes &data) {
    Bytes in{0x81, 0x42, static_cast<std::uint8_t>(data.size())};
    in.insert(in.end(), data.begin(), data.end());
    in.resize(data.size() + 6);
    command(in, static_cast<std::uint32_t>(in.size()));
}

struct File { Bytes bytes; fs::file_time_type date; bool operator==(const File &) const = default; };
std::map<std::string, File> files(const fs::path &dir) {
    std::map<std::string, File> out;
    for (const auto &entry : fs::recursive_directory_iterator(dir)) {
        File f{{}, entry.last_write_time()};
        if (entry.is_regular_file()) {
            std::ifstream in(entry.path(), std::ios::binary);
            f.bytes.assign(std::istreambuf_iterator<char>(in), {});
        }
        out[ps2::os::utf8(fs::relative(entry.path(), dir))] = std::move(f);
    }
    return out;
}

// A formatted card's first page; everything after it as the generator says
Bytes formatted() {
    Bytes card(kCard, 0xFF);
    std::uint8_t *p = card.data();
    std::memset(p, 0, 512);
    std::memcpy(p, "Sony PS2 Memory Card Format 1.2.0.0", 35);
    const auto u16 = [&](int at, unsigned v) { p[at] = static_cast<std::uint8_t>(v); p[at + 1] = static_cast<std::uint8_t>(v >> 8); };
    const auto u32 = [&](int at, std::uint32_t v) { u16(at, v & 0xFFFF); u16(at + 2, v >> 16); };
    u16(40, 512); u16(42, 2); u16(44, 16); u16(46, 0xFF00);
    u32(48, 8192); u32(52, 41); u32(56, 8135); u32(60, 0);
    u32(80, 8);
    sio2::page_ecc(p, p + 512);
    return card;
}

void own_file_stays() {
    const fs::path dir = fs::temp_directory_path() / ("ps2-borrowed-card-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(dir);
    Bytes own = formatted();
    Bytes newer = own;
    std::fill_n(newer.begin() + 3000 * kPage, 512, 0x11);
    sio2::page_ecc(newer.data() + 3000 * kPage, newer.data() + 3000 * kPage + 512);
    const fs::path card = dir / "own.ps2", left = dir / "own.ps2.tmp";
    for (const auto &[file, bytes] : {std::pair{card, &own}, std::pair{left, &newer}}) {
        std::ofstream out(file, std::ios::binary);
        out.write(reinterpret_cast<const char *>(bytes->data()), static_cast<std::streamsize>(bytes->size()));
    }
    fs::last_write_time(card, fs::file_time_type::clock::now() - std::chrono::hours(48));
    const auto before = files(dir);

    ps2::g_options.memcard_path = ps2::os::utf8(card);
    ps2::g_options.netplay_enabled = true;
    ps2::g_options.netplay_player = 2;
    sio2::reset();
    Bytes image;
    check(!sio2::card_image(image, true), "there is a card before the host's has come");
    check(files(dir) == before, "the start touched the player's files");
    check(!sio2::use_host_card(Bytes(kCard - 1), true) && !sio2::use_host_card(Bytes(kCard + 1), true) && !sio2::use_host_card({}, true), "an image of the wrong size was taken");
    check(sio2::use_host_card({}, false) && !sio2::card_image(image, true), "a host without a card gave this player one");

    Bytes host(kCard);
    std::mt19937 random(1);
    for (auto &b : host) b = static_cast<std::uint8_t>(random());
    check(sio2::use_host_card(host, true), "the host's card was not taken");
    at_page(0x23, 777);
    check(read_some(128) == Bytes(host.begin() + 777 * kPage, host.begin() + 777 * kPage + 128), "the game does not read the host's card");
    const Bytes saved(128, 0x42);
    at_page(0x22, 778);
    write_some(saved);
    at_page(0x23, 778);
    check(read_some(128) == saved, "the game does not read back what it saved");
    bool dirty = false;
    check(sio2::card_image(image, true, &dirty) && dirty && image != host, "the save is not on the card in memory");

    for (int frame = 0; frame < 2000; ++frame) sio2::flush_cards();
    check(files(dir) == before, "the timer wrote to the player's files");
    ps2::flush_memory_card(false);
    ps2::flush_memory_card(true);
    check(files(dir) == before, "the end of the run wrote to the player's files");
    const char *where = nullptr;
    check(ps2::save_memory_card_after_crash(&where) == 0 && !where, "a crash keeps a copy of the host's card");
    check(!ps2::memory_card_image(image, true), "a report or a save state would get a copy of the host's card");
    sio2::reset();  // the game resets the second processor several times
    check(sio2::card_image(image, true) && image != own, "a reset took the player's own card");
    check(files(dir) == before, "something wrote to the player's files");
    std::error_code error;
    fs::remove_all(dir, error);
}

void any_image(int rounds) {
    std::mt19937 random(20261231);
    const auto below = [&](std::uint32_t n) { return static_cast<std::uint32_t>(random() % n); };
    const Bytes good = formatted();
    for (int round = 0; round < rounds; ++round) {
        Bytes image = good;
        if (round % 4 == 0) for (auto &b : image) b = static_cast<std::uint8_t>(random());        // noise
        else if (round % 4 == 1) for (std::size_t i = 512; i < image.size(); ++i) image[i] = static_cast<std::uint8_t>(random());  // a true first page, then noise
        else for (int n = 0; n < 200; ++n) image[round % 4 == 2 ? below(1024) : below(kCard)] = static_cast<std::uint8_t>(random());  // a few wrong bytes, near the start or anywhere
        sio2::card_problem(image.data(), image.size());
        for (const std::size_t size : {image.size(), std::size_t{below(kCard)}, std::size_t{below(600)}}) {
            const Bytes part(image.begin(), image.begin() + static_cast<std::ptrdiff_t>(size));  // its own buffer, so that one byte too many is found
            sio2::card_problem(part.data(), part.size());
            const ps2::iop::mcfs::Card card(part.data(), part.size());
            std::vector<ps2::iop::mcfs::Entry> list;
            std::string why;
            card.list("/", list, why);
            if (list.size() > 8) list.resize(8);
            for (const auto &e : list) {
                std::vector<ps2::iop::mcfs::Entry> inner;
                card.list("/" + e.name, inner, why);
            }
        }
        check(sio2::use_host_card(image, true), "an image of the right size was refused");
        for (int n = 0; n < 3000; ++n) {
            Bytes in{0x81, std::array<std::uint8_t, 12>{0x21, 0x22, 0x23, 0x26, 0x27, 0x28, 0x42, 0x43, 0x43, 0x82, 0x81, 0x11}[below(12)]};
            const std::uint32_t length = below(4) ? below(20) : below(300);
            for (std::uint32_t i = 0; i < length; ++i) in.push_back(static_cast<std::uint8_t>(random()));
            command(in, below(300));
            if (n % 100 == 0) {  // on over the end of the card
                at_page(below(2) ? 0x22 : 0x23, kPages - 1 - below(2));
                for (int k = 0; k < 12; ++k) { read_some(255); write_some(Bytes(250, 0x5A)); }
                command({0x81, 0x82, 0, 0}, 4);
            }
        }
        for (int n = 0; n < 60; ++n) sio2::flush_cards();
    }
}
}  // namespace

int main(int argc, char **argv) {
    own_file_stays();
    any_image(argc > 1 ? std::atoi(argv[1]) : 12);
    std::printf("borrowed card: %d failed\n", failed);
    std::fflush(stdout);
    std::_Exit(failed != 0);
}

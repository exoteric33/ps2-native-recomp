// Exercise the guest-facing devices and their host outputs across one prediction.
#include "iop/kernel.hpp"
#include "iop/sio2.hpp"
#include "iop/spu2.hpp"
#include "ps2/os.hpp"
#include "ps2/snapshot.hpp"
#include "ps2/system.hpp"

#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <initializer_list>
#include <string>
#include <vector>

namespace {
namespace iop = ps2::iop;
namespace sio2 = ps2::iop::sio2;
namespace spu2 = ps2::iop::spu2;
namespace fs = std::filesystem;

void check(bool ok, const char *why) {
    if (!ok) {
        std::fprintf(stderr, "IOP snapshot failed: %s\n", why);
        std::abort();
    }
}

std::array<std::uint8_t, 9> packet(std::uint32_t port, std::initializer_list<std::uint8_t> bytes) {
    sio2::write(0x1F808268, 0xC);  // restart at SEND3[0]
    sio2::write(0x1F808200, port | (static_cast<std::uint32_t>(bytes.size()) << 8) | (9u << 18));
    for (auto byte : bytes) sio2::write(0x1F808260, byte);
    std::array<std::uint8_t, 9> reply;
    for (auto &byte : reply) byte = static_cast<std::uint8_t>(sio2::read(0x1F808264));
    return reply;
}

std::uint8_t read_card() {
    packet(2, {0x81, 0x23, 3, 0, 0, 0});  // select page 3
    const auto reply = packet(2, {0x81, 0x43, 1});
    check(reply[2] == 0x2B, "card did not respond");
    return reply[4];
}
}

void test_snapshot_iop() {
    check(ps2::g_options.memcard_path.empty(), "test requires a machine without a host card");
    const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto root = fs::temp_directory_path() / ("ps2-snapshot-" + std::to_string(unique));
    check(fs::create_directory(root), "could not create private test directory");
    // Load the blank card before creating its parent so no lifetime lock is
    // needed. Make it writable afterward to detect a leaked flush.
    const auto card = root / "slot" / "card.ps2";
    ps2::g_options.memcard_path = ps2::os::utf8(card);
    sio2::reset();
    ps2::g_options.memcard_path.clear();
    check(fs::create_directory(card.parent_path()), "could not create card directory");
    check(read_card() == 0xFF, "blank card");
    sio2::set_connected(0, true);
    packet(0, {1, 0x4D, 0, 1, 0});  // large motor first
    packet(0, {1, 0x42, 0, 0x34, 1});
    check(sio2::rumble(0) == 0x3401, "initial rumble");

    constexpr auto addr = iop::kRamSize - 1;
    const auto byte = iop::g_ram[addr];
    auto *sound = spu2::ram();
    const auto word = sound[0xFFFFF];
    std::size_t audio = 0;
    spu2::set_sink([&](const std::int16_t *, std::size_t count) { audio += count; });
    spu2::write(0x1F90019A, 0x8000, 2);  // enable core 0 with no transfer mode: STATX is not ready
    check(spu2::read(0x1F900344, 2) == 0, "SPU2 STATX before the save");
    const auto now = iop::cycles();
    iop::kernel::schedule(now + 1, [] { iop::g_ram[addr] ^= 0xFF; });
    constexpr auto cycles = 65 * (294912000 / 48000);

    check(ps2::snapshot::save(), "save with scheduled callback");
    sound[0xFFFFF] ^= 0xFFFF;
    spu2::write(0x1F90019A, 0x8020, 2);  // a transfer mode: ready at once
    check(spu2::read(0x1F900344, 2) == 0x80, "SPU2 ready bit did not come on");
    iop::run(cycles);
    check(iop::g_ram[addr] != byte && audio == 0, "prediction must run jobs silently");
    packet(0, {1, 0x42, 0, 0xAB, 0});
    packet(0, {1, 0x4D, 0, 0, 1});
    check(sio2::rumble(0) == 0x3401, "speculative rumble escaped");
    packet(2, {0x81, 0x22, 3, 0, 0, 0});
    packet(2, {0x81, 0x42, 1, 0x52});
    check(read_card() == 0x52, "predicted read after write");
    std::vector<std::uint8_t> exported;
    check(sio2::card_image(exported, true) && exported.at(3 * 528) == 0xFF, "host saw a speculative save");
    sio2::flush_cards_now(false);
    iop::soft_reset();  // the callback queue and RPC servers are replaced
    ps2::snapshot::restore();

    check(iop::cycles() == now && iop::g_ram[addr] == byte && sound[0xFFFFF] == word, "clock, RAM or sound memory");
    check(spu2::read(0x1F900344, 2) == 0, "SPU2 STATX lost");
    check(sio2::rumble(0) == 0x3401, "restore changed rumble");
    packet(0, {1, 0x42, 0, 0x17, 0});
    check(sio2::rumble(0) == 0x1700, "motor mapping lost");
    check(read_card() == 0xFF, "card data survived rollback");
    sio2::flush_cards_now(false);
    check(!fs::exists(card), "predicted save reached disk");
    iop::run(cycles);
    check(iop::g_ram[addr] != byte && audio > 0, "committed jobs or audio missing");
    spu2::set_sink({});
    iop::g_ram[addr] = byte;
    sio2::reset();
    fs::remove(card.parent_path());
    fs::remove(root);
}

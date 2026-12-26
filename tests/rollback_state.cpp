#include "iop/sio2.hpp"
#include "ps2/state.hpp"
#include "ps2/system.hpp"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

int main() {
    namespace sio2 = ps2::iop::sio2;
    const auto root = std::filesystem::temp_directory_path() /
                      ("ps2-netplay-rollback-" +
                       std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(root);
    const auto path = root / "card.ps2";
    const auto cleanup = [&] {
        std::error_code error;
        std::filesystem::remove_all(root, error);
    };
    ps2::g_options.memcard_path = path.string();
    sio2::reset();

    std::vector<std::uint8_t> original;
    bool was_dirty = true;
    if (!sio2::card_image(original, true, &was_dirty) || was_dirty || original.empty()) {
        std::fprintf(stderr, "could not read the initial memory-card image\n");
        cleanup();
        return 1;
    }
    auto invalid = original;
    invalid.pop_back();
    if (sio2::restore_card_image(invalid, true)) {
        std::fprintf(stderr, "accepted a memory-card image with an invalid size\n");
        cleanup();
        return 1;
    }

    std::vector<std::uint8_t> original_state;
    if (!ps2::capture_state(original_state)) {
        std::fprintf(stderr, "could not capture the initial machine state\n");
        cleanup();
        return 1;
    }
    auto speculative = original;
    speculative[0] ^= 0x5A;
    if (!sio2::restore_card_image(speculative, true)) {
        std::fprintf(stderr, "could not restore a speculative memory-card image\n");
        cleanup();
        return 1;
    }
    std::vector<std::uint8_t> speculative_state;
    if (!ps2::capture_state(speculative_state) || original_state == speculative_state ||
        !sio2::restore_card_image(original, false) ||
        !sio2::restore_card_image(speculative, true)) {
        std::fprintf(stderr, "initial-state capture did not include memory-card contents\n");
        cleanup();
        return 1;
    }
    std::vector<std::uint8_t> restored;
    bool dirty = false;
    if (!sio2::card_image(restored, true, &dirty) || restored != speculative || !dirty ||
        !sio2::restore_card_image(original, false) || !sio2::card_image(restored, true, &dirty) ||
        restored != original || dirty) {
        std::fprintf(stderr, "memory-card rollback did not restore image and dirty status\n");
        cleanup();
        return 1;
    }

    sio2::set_pressure(0, 8, 0x37);
    ps2::state::Writer before;
    before.set_version(14);
    sio2::state(before);
    sio2::set_pressure(0, 8, 0xA4);
    ps2::state::Reader reader(before.out.data(), before.out.size());
    reader.set_version(14);
    sio2::state(reader);
    ps2::state::Writer after;
    after.set_version(14);
    sio2::state(after);
    cleanup();
    if (before.out != after.out) {
        std::fprintf(stderr, "controller pressure state did not survive save and restore\n");
        return 1;
    }

    std::puts("PASS: rollback restores memory-card contents, dirty state and controller pressure state");
    return 0;
}

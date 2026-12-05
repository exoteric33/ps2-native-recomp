// No game data: verifies PS2PACK1 sidecar (.ps2pack) discovery beside an executable without an embedded footer,
// as used on Windows when a bundled game would exceed the 4 GiB PE executable size limit.
#include "ps2/disc.hpp"
#include "ps2/disc_bundle.hpp"
#include "ps2/os.hpp"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

namespace {
int failed = 0;
void check(bool ok, const char *message) {
    if (!ok) {
        ++failed;
        std::fprintf(stderr, "FAIL: %s\n", message);
    }
}

void write_bytes(const std::filesystem::path &path, const void *data, std::size_t size) {
    std::FILE *fp = ps2::os::open(ps2::os::utf8(path), "wb");
    check(fp != nullptr, "open test file for writing");
    if (!fp) return;
    check(std::fwrite(data, 1, size, fp) == size, "write test file bytes");
    std::fclose(fp);
}

void write_sidecar_pack(const std::filesystem::path &pack_path) {
    std::vector<std::uint8_t> buf;
    const auto append_bytes = [&](const void *data, std::size_t n) -> std::uint64_t {
        const std::uint64_t off = buf.size();
        const auto *p = static_cast<const std::uint8_t *>(data);
        buf.insert(buf.end(), p, p + n);
        return off;
    };

    const std::string boot_name = "cdrom0:\\TEST.ELF;1";
    const std::uint64_t boot_name_off = append_bytes(boot_name.data(), boot_name.size());

    std::vector<std::uint8_t> sector(ps2::disc::kSector, 0x5Au);
    const std::uint64_t sector_off = append_bytes(sector.data(), sector.size());

    const std::uint64_t toc_off = buf.size();
    const auto add_toc = [&](std::uint8_t kind, std::uint64_t disk_off, std::uint64_t b_off, std::uint64_t len, const std::string &vpath) {
        ps2::disc::Ps2BundleTocEntryHeader hdr{};
        hdr.kind = kind;
        hdr.path_len = static_cast<std::uint16_t>(vpath.size());
        hdr.disk_offset = disk_off;
        hdr.bundle_offset = b_off;
        hdr.byte_length = len;
        append_bytes(&hdr, sizeof(hdr));
        append_bytes(vpath.data(), vpath.size());
    };
    add_toc(0, 0, boot_name_off, boot_name.size(), "boot_name.txt");
    add_toc(1, 0, sector_off, sector.size(), "TEST.BIN");
    const std::uint64_t toc_size = buf.size() - toc_off;

    ps2::disc::Ps2BundleFooter footer{};
    std::memcpy(footer.magic, "PS2PACK1", 8);
    footer.bundle_start = 0;
    footer.toc_offset = toc_off;
    footer.toc_size = toc_size;
    footer.total_sectors = 1;
    footer.layer1_start = 0;
    footer.entry_count = 2;
    std::memcpy(footer.game_id, "TEST-00001", 10);
    append_bytes(&footer, sizeof(footer));

    write_bytes(pack_path, buf.data(), buf.size());
}
}  // namespace

int main() {
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "ps2_bundle_sidecar_test";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);

    const std::filesystem::path exe_path = dir / "LargeGame.exe";
    const std::filesystem::path pack_path = dir / "LargeGame.ps2pack";

    const char stub[] = "MZ\x90\x00dummy-runner-without-ps2pack-footer";
    write_bytes(exe_path, stub, sizeof(stub));
    write_sidecar_pack(pack_path);

    ps2::disc::SelfBundleInfo info{};
    check(ps2::disc::detect_self_bundle(&info, ps2::os::utf8(exe_path)), "detect_self_bundle finds .ps2pack sidecar next to .exe");
    check(info.game_id == "TEST-00001", "game_id read from sidecar footer");
    check(info.boot_elf_arg == "cdrom0:\\TEST.ELF;1", "boot_name.txt read from sidecar");
    check(info.total_sectors == 1, "total_sectors read from sidecar");

    std::vector<std::uint8_t> asset;
    check(ps2::disc::read_bundle_asset("boot_name.txt", asset), "read_bundle_asset reads from sidecar");
    check(std::string(asset.begin(), asset.end()) == "cdrom0:\\TEST.ELF;1", "boot_name.txt contents match");

    check(ps2::disc::open_bundle(ps2::os::utf8(exe_path)), "open_bundle mounts virtual disc from sidecar");
    std::vector<std::uint8_t> sector(ps2::disc::kSector, 0);
    check(ps2::disc::read(0, 1, sector.data()), "disc::read reads sector 0 from sidecar");
    bool all_5a = true;
    for (std::uint8_t b : sector) {
        if (b != 0x5Au) { all_5a = false; break; }
    }
    check(all_5a, "sector 0 bytes match sidecar payload");

    std::printf("bundle sidecar: %d failed\n", failed);
    return failed ? 1 : 0;
}

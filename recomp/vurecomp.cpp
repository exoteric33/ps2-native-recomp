#include "vu_ovly.hpp"
#include "vurecomp_gen.hpp"

#include "ps2/os.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shellapi.h>
#endif

namespace fs = std::filesystem;

int main(int argc, char **argv) {
#ifdef _WIN32
    // argv is in the ANSI code page and loses every character outside it: take the UTF-16 command line and use it as UTF-8
    std::vector<std::string> utf8_args;
    std::vector<char *> utf8_argv;
    int wide_argc = 0;
    if (wchar_t **wide = CommandLineToArgvW(GetCommandLineW(), &wide_argc)) {
        for (int i = 0; i < wide_argc; ++i) utf8_args.push_back(ps2::os::utf8(wide[i]));
        LocalFree(wide);
        for (std::string &a : utf8_args) utf8_argv.push_back(a.data());
        utf8_argv.push_back(nullptr);
        argc = wide_argc;
        argv = utf8_argv.data();
    }
#endif
    const auto usage = []() {
        std::fprintf(stderr, "usage: vurecomp <recorded VU1 dir | -> <out dir> [--vu0-dir <recorded VU0 dir>] [--elf <boot ELF>]\n");
        return 1;
    };
    if (argc < 3) return usage();
    const std::string vu1_arg = argv[1];
    const fs::path out_dir = ps2::os::path(argv[2]);
    std::string vu0_arg, elf_arg;
    for (int i = 3; i < argc; ++i) {
        const std::string flag = argv[i];
        if (flag == "--vu0-dir" && i + 1 < argc && vu0_arg.empty()) {
            vu0_arg = argv[++i];
        } else if (flag == "--elf" && i + 1 < argc && elf_arg.empty()) {
            elf_arg = argv[++i];
        } else {
            return usage();
        }
    }
    if (vu1_arg == "-" && vu0_arg.empty() && elf_arg.empty()) return usage();
    std::vector<ps2::vurecomp::Input> inputs;
    // VU1: the key does not hold the address of the code, so a folder of recordings holds one program many times over (Killzone: a piece of
    // code at hundreds of addresses, each its own file; 282,078 files of 16 KiB in one report). One copy of each program is kept while the
    // folder is read, the earliest recorded, so that the memory is not the size of the folder.
    std::unordered_map<std::uint64_t, std::size_t> copy_of;
    const auto add_vu1 = [&](ps2::vurecomp::Input &&in) {
        if (const std::uint64_t k = ps2::vurecomp::input_key(in)) {
            const auto [at, fresh] = copy_of.emplace(k, inputs.size());
            if (fresh) inputs.push_back(std::move(in));
            else if (ps2::vurecomp::better_input(in, inputs[at->second])) inputs[at->second] = std::move(in);
            return;
        }
        inputs.push_back(std::move(in));
    };
    std::size_t from_elf = 0;
    if (!elf_arg.empty()) {
        ps2::vu_ovly::ExtractResult extracted = ps2::vu_ovly::extract_from_file(ps2::os::path(elf_arg), 1);
        if (!extracted.ok) {
            std::fprintf(stderr, "VU1 boot ELF error: %s\n", extracted.error.c_str());
            return 1;
        }
        for (ps2::vurecomp::Input &in : extracted.inputs) add_vu1(std::move(in));
        from_elf = inputs.size();
    }
    const auto load = [&](const fs::path &dir, int unit) {
        std::error_code error;
        if (!fs::is_directory(dir, error)) {
            std::fprintf(stderr, "VU%d recording directory is unavailable: %s\n", unit, ps2::os::utf8(dir).c_str());
            return false;
        }
        for (const auto &e : fs::directory_iterator(dir)) {
            if (e.path().extension() != ".bin" || !e.is_regular_file()) continue;
            unsigned long long key = 0;
            unsigned entry = 0;
            int consumed = 0;
            const std::string stem = ps2::os::utf8(e.path().stem());
            const unsigned bytes = unit == 0 ? 4096u : 16384u;
            if (std::sscanf(stem.c_str(), "%llx_%x%n", &key, &entry, &consumed) != 2 || static_cast<std::size_t>(consumed) != stem.size() || entry >= bytes || (entry & 7u)) {
                std::fprintf(stderr, "VU%d invalid recording name: %s\n", unit, ps2::os::utf8(e.path()).c_str());
                continue;
            }
            ps2::vurecomp::Input in{key, entry, std::vector<std::uint8_t>(bytes), unit};
            // the recording order (Input::order). The file clock's count is signed and its epoch differs between libraries (libstdc++'s is in
            // 2174, so every real time is negative there): moving the sign bit keeps the order for any count; 0 stays "unknown".
            std::error_code time_error;
            const auto written = fs::last_write_time(e.path(), time_error);
            if (!time_error) in.order = std::max<std::uint64_t>(static_cast<std::uint64_t>(written.time_since_epoch().count()) ^ (1ull << 63), 1);
            std::ifstream f(e.path(), std::ios::binary);
            if (!f.read(reinterpret_cast<char *>(in.code.data()), bytes) || f.peek() != std::ifstream::traits_type::eof()) {
                std::fprintf(stderr, "VU%d recording must contain %u bytes: %s\n", unit, bytes, ps2::os::utf8(e.path()).c_str());
                continue;
            }
            if (unit == 1) {
                add_vu1(std::move(in));
                continue;
            }
            inputs.push_back(std::move(in));
        }
        return true;
    };
    if (vu1_arg != "-" && !load(ps2::os::path(vu1_arg), 1)) return 1;
    if (!vu0_arg.empty() && !load(ps2::os::path(vu0_arg), 0)) return 1;
    if (inputs.empty()) {
        std::error_code ec;
        if (fs::is_directory(out_dir, ec)) {
            for (const auto &e : fs::directory_iterator(out_dir, ec)) {
                const std::string name = ps2::os::utf8(e.path().filename());
                if (name.rfind("vu1_", 0) == 0 && e.path().extension() == ".cpp") fs::remove(e.path(), ec);
            }
        }
        std::printf("0 VU programs, 0 of them jump targets\n");
        return 0;
    }
    const ps2::vurecomp::Result result = ps2::vurecomp::generate_files(std::move(inputs), out_dir, 0);
    if (from_elf)
        std::printf("%zu VU programs, %zu of them jump targets, %zu from boot ELF%s\n", result.programs, result.jump_targets, from_elf,
                    result.skipped ? ", the rest left to the interpreter" : "");
    else
        std::printf("%zu VU programs, %zu of them jump targets%s\n", result.programs, result.jump_targets, result.skipped ? ", the rest left to the interpreter" : "");
    return 0;
}

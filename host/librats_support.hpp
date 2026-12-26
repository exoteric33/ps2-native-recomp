#pragma once

#include <cstdlib>
#include <filesystem>
#include <string>

namespace ps2::host {

// Both the lobby browser and a relaunched game use this directory. librats keeps
// the Noise identity here so the PeerId shown in the lobby remains stable when
// the selected room is joined in the relaunched process.
inline std::string librats_data_directory() {
    if (const char *override_dir = std::getenv("PS2_NETPLAY_DATA_DIR")) {
        if (*override_dir) return override_dir;
    }

    std::filesystem::path base;
#ifdef _WIN32
    if (const char *local = std::getenv("LOCALAPPDATA")) base = local;
    else if (const char *profile = std::getenv("USERPROFILE")) base = std::filesystem::path(profile) / "AppData" / "Local";
    else base = std::filesystem::temp_directory_path();
    base /= "ps2-native-recomp";
#elif defined(__APPLE__)
    if (const char *home = std::getenv("HOME")) base = std::filesystem::path(home) / "Library" / "Application Support";
    else base = std::filesystem::temp_directory_path();
    base /= "ps2-native-recomp";
#else
    if (const char *xdg = std::getenv("XDG_DATA_HOME")) base = xdg;
    else if (const char *home = std::getenv("HOME")) base = std::filesystem::path(home) / ".local" / "share";
    else base = std::filesystem::temp_directory_path();
    base /= "ps2-native-recomp";
#endif
    base /= "librats";
    std::error_code ec;
    std::filesystem::create_directories(base, ec);
    return base.string();
}

} // namespace ps2::host

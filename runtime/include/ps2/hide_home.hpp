#pragma once

// The player's home folder in logs and reports. Testers attach the runner's log, the F9 report and the app's
// logs to public issues and mails, and a path in them names the player: C:\Users\<name>\Desktop\..., /home/<name>/...,
// /Users/<name>/... What the runner writes to its log file, the log's copy in memory and the F9 report shows the home folder as
// "~" instead (~\Desktop\...). Only the text changes: the paths the program uses stay real.
//
// The rules (the same in app\app.ps1, Hide-Home):
//   - a home folder of fewer than 3 characters, a bare drive (C:\) or the root (/) is never replaced;
//   - Windows rules: letters are compared without case (ASCII) and \ and / count as the same; elsewhere the bytes must be equal;
//   - the home folder must stand on its own: the character before it must not be part of a path (a letter, digit, _ - . ~ $, a
//     slash or a byte of a non-ASCII letter), so /mnt/old/home/al is not /home/al, and the character after it must end the
//     name (a slash, the end, a blank, a quote, ...), so C:\Users\alice is not C:\Users\al. A "." after it ends the name only
//     when what follows the dot is not part of a name (the full stop of a sentence; C:\Users\al.bob is another folder).
// No allocation and no system call: the crash handler uses it on its last lines too.

#include <cstddef>
#include <string>
#include <string_view>

namespace ps2::os {

struct HomeNames {
    static constexpr int kMax = 4;  // the folder, its 8.3 short form, its Git Bash form (/c/Users/...)
    char prefix[kMax][520] = {};    // as matched: on Windows lower case with \ for /; no closing separator
    std::size_t length[kMax] = {};
    int count = 0;
    bool windows = false;
};

namespace hide_detail {

inline bool separator(char c, bool windows) { return c == '/' || (windows && c == '\\'); }

inline char fold(char c, bool windows) {
    if (!windows) return c;
    if (c == '/') return '\\';
    return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
}

// part of a file or folder name, or of a path: what may not stand right before or right after a home folder
inline bool name_char(char c) {
    const unsigned char u = static_cast<unsigned char>(c);
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.' || c == '~' ||
           c == '$' || u >= 0x80;
}

}  // namespace hide_detail

// Adds `home` (UTF-8) to the folders replaced; false when it is too short to replace safely, already there, or there is no room.
inline bool add_home(HomeNames &h, std::string_view home, bool windows) {
    using namespace hide_detail;
    h.windows = windows;
    while (!home.empty() && separator(home.back(), windows)) home.remove_suffix(1);
    if (home.size() < 3 || home.size() >= sizeof h.prefix[0]) return false;
    if (windows && home.size() == 2 && home[1] == ':') return false;
    bool has_separator = false;
    for (char c : home) has_separator = has_separator || separator(c, windows);
    if (!has_separator || h.count >= HomeNames::kMax) return false;
    char folded[sizeof h.prefix[0]];
    for (std::size_t i = 0; i < home.size(); ++i) folded[i] = fold(home[i], windows);
    for (int i = 0; i < h.count; ++i)
        if (h.length[i] == home.size() && std::char_traits<char>::compare(h.prefix[i], folded, home.size()) == 0) return false;
    std::char_traits<char>::copy(h.prefix[h.count], folded, home.size());
    h.length[h.count++] = home.size();
    return true;
}

// The result of hide_home: text[0, out) is the text with the home folders replaced; text[used, size) was not looked at yet,
// because more text is needed to decide (only when `final` is false: a stream that goes on, see LogTee in host/main.cpp).
struct Hidden {
    std::size_t out = 0, used = 0;
};

// Replaces every home folder in text[0, size) by "~", in place (the result is never longer). `prev` is the character before the
// text (0 at the start of a stream) and is updated to the last character used. When `final` is false the text may go on in a later
// call: a place where a home folder may start but the text ends too early to tell stops the work there (Hidden::used).
inline Hidden hide_home(char *text, std::size_t size, const HomeNames &h, bool final, char &prev) {
    using namespace hide_detail;
    Hidden r;
    if (h.count == 0) {
        if (size) prev = text[size - 1];
        r.out = r.used = size;
        return r;
    }
    const bool win = h.windows;
    std::size_t w = 0, i = 0;
    while (i < size) {
        const char c = text[i];
        bool replaced = false;
        if (!name_char(prev) && !separator(prev, true)) {
            for (int k = 0; k < h.count && !replaced; ++k) {
                const char *p = h.prefix[k];
                const std::size_t n = h.length[k];
                if (fold(c, win) != p[0]) continue;
                std::size_t m = 1;
                while (m < n && i + m < size && fold(text[i + m], win) == p[m]) ++m;
                if (m < n) {
                    if (i + m == size && !final) {  // the text ends inside what may be a home folder
                        r.out = w;
                        r.used = i;
                        return r;
                    }
                    continue;
                }
                // the whole folder matched: does the name end here?
                const std::size_t e = i + n;
                bool ends;
                if (e == size) {
                    if (!final) { r.out = w; r.used = i; return r; }
                    ends = true;
                } else if (text[e] == '.') {
                    if (e + 1 == size) {
                        if (!final) { r.out = w; r.used = i; return r; }
                        ends = true;
                    } else {
                        ends = !name_char(text[e + 1]) && !separator(text[e + 1], true);
                    }
                } else {
                    ends = separator(text[e], win) || (!name_char(text[e]) && text[e] != '\\');  // elsewhere \ is part of a name
                }
                if (!ends) continue;
                text[w++] = '~';
                prev = text[e - 1];
                i = e;
                replaced = true;
            }
        }
        if (replaced) continue;
        text[w++] = c;
        prev = c;
        ++i;
    }
    r.out = w;
    r.used = size;
    return r;
}

// The same for a whole text that does not go on.
inline std::string hide_home(std::string text, const HomeNames &h) {
    char prev = 0;
    const Hidden r = hide_home(text.data(), text.size(), h, true, prev);
    text.resize(r.out);
    return text;
}

// This process's home folders, from USERPROFILE on Windows (plus its 8.3 short form and its Git Bash form /c/Users/<name>) and from
// HOME elsewhere; none when PS2_LOG_FULL_PATHS=1 (the paths stay as they are, for local debugging). Read once, on the first call:
// the runner calls it early in main, so the crash handler finds it ready. Defined in runtime/src/os.cpp.
const HomeNames &home_names();

// hide_home with this process's home folders.
inline std::string hide_home(std::string text) { return hide_home(std::move(text), home_names()); }

}  // namespace ps2::os

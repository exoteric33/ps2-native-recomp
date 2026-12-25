#pragma once
#include <string>
#include <string_view>

namespace ps2::host {

// _wexecv concatenates its arguments. Escape embedded quotes and double
// backslashes immediately before a quote, including the closing delimiter.
inline std::wstring quote_windows_arg(std::wstring_view arg) {
    std::wstring out(1, L'"');
    std::size_t slashes = 0;
    for (wchar_t c : arg) {
        if (c == L'\\') {
            ++slashes;
            continue;
        }
        out.append(c == L'"' ? 2 * slashes + 1 : slashes, L'\\');
        slashes = 0;
        out += c;
    }
    out.append(2 * slashes, L'\\');
    out += L'"';
    return out;
}

} // namespace ps2::host

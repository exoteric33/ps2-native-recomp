#pragma once
// The picture pace of a game (issue #44): some games step their world once per picture and, on a real PS2,
// need more than one TV refresh for a picture. Our console counts only the main processor's instructions, so such a game is always
// done in time, shows a picture every refresh and runs too fast. For those games a setting holds the game one refresh whenever it
// shows a new picture sooner than every second (or third) refresh. Off for every other game.
//
// The setting: 'pace = 30' in the game's keys.ini (or PS2_PACE=30), which wins over the small built-in list below in both
// directions ('pace = 60' or 'pace = off' turns a listed game's pace off). 30 means one picture every 2 refreshes, 20 every 3,
// 15 every 4 (at 50 Hz the same number of refreshes). An optional word after the number names how a new picture is seen:
// 'flip' (the default: the game changes DISPFB1 or DISPFB2, the buffer the TV shows) or 'copy' (for a game that copies each picture
// into one shown buffer and never changes DISPFB: the game starts drawing into the shown buffer, into_shown below).
//
// At most one picture per refresh ('60 copy' or '60 flip': the number with the word): for a game with a screen that never
// waits for the TV and draws as many pictures as it can, all but one of them for nothing (Crash Tag Team Racing's "Driving Games" menu,
// #310: 2.9 per refresh, each costing the PC a whole picture). The game is held only when a second picture comes in a refresh that
// already has one, so a screen that waits by itself never notices. It takes one sign for one picture, so it is not for a game that gives
// several signs per picture (that game would be slowed down): switched on per game, by a line or by the list.
//
// The hold's rule (Hold) is tested without a game (tests/pace.cpp).
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>

namespace ps2::pace {

// A film is playing: the video decoder was given work in the last kFilmRefreshes refreshes. Written by the kernel at every vertical blank, read by
// PCSX2's texture cache on the drawing thread, which runs behind: only for choices that do not change the picture.
inline std::atomic_bool film_active{false};

// Games that get the pace without a keys.ini line, by the serial of their disc (the boot program's name, SLUS_205.92 ->
// SLUS-20592). Each one comes from a player's report that compares with a real PS2.
// How the hold sees a new picture (the word after the number in a setting).
enum class Sign { flip, copy };

struct Listed {
    const char *serial;
    int every;          // refreshes per picture; 1: at most one picture per refresh ('60 copy' / '60 flip')
    Sign sign;          // flip: the game swaps DISPFB; copy: it copies each picture into one shown buffer (into_shown)
    const char *why;
};
// Not here any more: Ghost Recon 2 (USA, SLUS-21105, #141). It was too fast because we ignored its writes to the processor's cycle
// counter; it waits for two refreshes per picture by itself.
inline constexpr Listed kListed[] = {
    {"SLUS-20592", 2, Sign::flip, "HSX Hypersonic Xtreme (USA): about 30 pictures a second on a PS2, its speed tied to them (#44)"},
    {"SLUS-21191", 1, Sign::copy, "Crash Tag Team Racing (USA): its Driving Games menu does not wait for the TV and draws about three pictures "
                                  "per refresh (#310)"},
};

// The serial from a boot program's path or name (".../SLUS_205.92;1" -> "SLUS-20592"), or "" when the name is not one.
inline std::string serial_of(const std::string &path) {
    std::string name = path.substr(path.find_last_of("/\\:") + 1);
    name = name.substr(0, name.find(';'));
    if (name.size() != 11 || name[4] != '_' || name[8] != '.') return {};
    for (int i : {0, 1, 2, 3}) {
        char &c = name[static_cast<std::size_t>(i)];
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
        if (c < 'A' || c > 'Z') return {};
    }
    for (int i : {5, 6, 7, 9, 10})
        if (name[static_cast<std::size_t>(i)] < '0' || name[static_cast<std::size_t>(i)] > '9') return {};
    return name.substr(0, 4) + "-" + name.substr(5, 3) + name.substr(9, 2);
}

inline const Listed *listed(const std::string &serial) {
    for (const Listed &l : kListed)
        if (serial == l.serial) return &l;
    return nullptr;
}

struct Setting {
    int every = 0;  // refreshes per picture (1 = off, unless `cap`), 0 when the text is not a setting
    Sign sign = Sign::flip;
    bool cap = false;  // with every = 1: at most one picture per refresh
    bool on() const { return every > 1 || cap; }
    bool operator==(const Setting &) const = default;
};

inline Setting setting_of(const Listed &l) { return {l.every, l.sign, l.every == 1}; }

// Reads a setting's value: "30", "30 flip", "30 copy", "20", "15", "60 copy", "60 flip" (at most one per refresh), "60", "off" (both off).
inline Setting parse_setting(std::string text) {
    Setting out;
    bool named = false;
    std::string word;
    for (char c : text) word += c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
    while (!word.empty() && (word.back() == ' ' || word.back() == '\t' || word.back() == '\r')) word.pop_back();
    while (!word.empty() && (word.front() == ' ' || word.front() == '\t')) word.erase(word.begin());
    if (const std::size_t space = word.find_first_of(" \t"); space != std::string::npos) {
        std::string method = word.substr(space);
        while (!method.empty() && (method.front() == ' ' || method.front() == '\t')) method.erase(method.begin());
        if (method == "copy") out.sign = Sign::copy;
        else if (method != "flip") return {};
        named = true;
        word.resize(space);
    }
    if (word == "off" || word == "no" || word == "none" || word == "0") out.every = 1;
    else if (word == "60" || word == "50") out.every = 1, out.cap = named;
    else if (word == "30" || word == "25") out.every = 2;
    else if (word == "20") out.every = 3;
    else if (word == "15") out.every = 4;
    else return {};
    return out;
}

// The refreshes per picture of a setting (1 = off or at most one), or 0 when the text is not a setting.
inline int parse(std::string text) { return parse_setting(std::move(text)).every; }

// The line of a recording that says how the game was held, so that a replay holds it the same way: "pace 2", "pace 2 copy", and "pace 1
// copy once" for at most one picture per refresh. read_line is false when the line is not one.
inline std::string line_of(const Setting &s) {
    return "pace " + std::to_string(s.every) + (s.sign == Sign::copy ? " copy" : "") + (s.cap ? " once" : "");
}
inline bool read_line(const char *line, Setting &out) {
    unsigned every = 0;
    char a[16] = "", b[16] = "";
    if (std::sscanf(line, "pace %u %15s %15s", &every, a, b) < 1 || every < 1 || every > 8) return false;
    out.every = static_cast<int>(every);
    out.sign = std::strcmp(a, "copy") == 0 ? Sign::copy : Sign::flip;
    out.cap = every == 1 && (std::strcmp(a, "once") == 0 || std::strcmp(b, "once") == 0);
    return true;
}

// The second sign of a new picture, for games that copy each picture into one shown buffer (God of War II, Ghost Recon 2): a write of
// FRAME_1 or FRAME_2 (GS registers 0x4C/0x4D, only ever sent by A+D in a GIF packet) whose frame buffer base is the base of a buffer
// the TV shows. FRAME's FBP (bits 0-8) and DISPFB's FBP (bits 0-8) are both in units of 2048 words (GS manual, FRAME_1 and DISPFB1),
// so the two compare as they are. A shown buffer is one whose read circuit PMODE enables (EN1 bit 0, EN2 bit 1). The game sets it to
// copy a finished picture there. A game that draws into a second buffer and swaps may also set it just before a swap, which is why
// the count prefers the swaps when there are any (kernel.cpp pace_report) and the hold uses this sign only when asked ('copy').
inline bool into_shown(std::uint64_t frame, std::uint64_t pmode, std::uint64_t dispfb1, std::uint64_t dispfb2) {
    const std::uint64_t fbp = frame & 0x1FFu;
    return ((pmode & 1u) && (dispfb1 & 0x1FFu) == fbp) || ((pmode & 2u) && (dispfb2 & 0x1FFu) == fbp);
}

// The swap sign with '60 flip': a game that shows through both read circuits changes DISPFB1 and DISPFB2 for one picture, so only the
// changes of one of them count, the first one PMODE enables (0: DISPFB1, 1: DISPFB2). The other holds need no such rule: a second change
// in the same refresh is the same picture there.
inline int lead_circuit(std::uint64_t pmode) { return (pmode & 1u) || !(pmode & 2u) ? 0 : 1; }

// Films (#44): a film is played through the video decoder (the IPU) and its speed is the number of pictures the game decodes
// and shows per refresh, so a hold would play it at half speed. A race never uses the decoder. So the game is not held while the
// decoder has been given work in the last kFilmRefreshes refreshes (more than the gap between two pictures of a 25 or 30 a second
// film, short enough that the pace is back a moment after the film ends).
inline constexpr std::uint64_t kFilmRefreshes = 4;

// Loading ('at most one' only): a loading screen draws a picture between two pieces of its work, so a hold would make the loading longer
// (Crash Tag Team Racing: 1.7 s more before the first film). The game is loading when it reads the disc in two refreshes at most this far
// apart, and until this long after the last read. Music that comes from the disc reads more rarely (the same game's menu: 6 refreshes
// apart at the least) and does not count.
inline constexpr std::uint64_t kLoadRefreshes = 4;

// The rule of the hold, fed with the refresh count (vertical blanks since power-on) at every new picture.
struct Hold {
    int every = 1;              // refreshes per picture the game is held to; 1 = off (or at most one, with `cap`)
    bool cap = false;           // at most one picture per refresh (once below)
    bool have_last = false;
    std::uint64_t last = 0;     // the refresh the last picture counts for: when it was shown, or when a hold ended
    std::uint64_t disc_at = 0;     // `cap`: the refresh of the last disc read, 0 when there was none
    std::uint64_t film_until = 0;  // no hold before this refresh: the decoder was busy at or after film_until - kFilmRefreshes

    // The video decoder was given work in refresh `frame` (noted once a refresh, from the kernel's vertical blank).
    void decoder(std::uint64_t frame) {
        film_until = frame + kFilmRefreshes;
        if (cap) rest(film_until);
    }

    // The game read the disc in the refresh before `frame` (noted like the decoder's work).
    void disc(std::uint64_t frame) {
        if (!cap) return;
        if ((!have_last && frame < last) || (disc_at && frame - disc_at <= kLoadRefreshes)) rest(frame + kLoadRefreshes);
        disc_at = frame;
    }

    // `cap`: no hold before refresh `until`. Kept in the two fields a save state has: no last picture, and a refresh still to come.
    void rest(std::uint64_t until) {
        if (have_last || last < until) last = until;
        have_last = false;
    }

    // `last` as a save state keeps it, with the last disc read in its upper half (0 there in every state made before or without `cap`), so
    // that a loaded state goes on exactly as the run that made it.
    std::uint64_t saved() const { return last | (cap ? disc_at << 32 : 0); }
    void load(std::uint64_t v) { last = v & 0xFFFFFFFFu, disc_at = v >> 32; }

    // A new picture at refresh `frame`. Returns the refresh until which the game is held (it runs again at that vertical
    // blank), or 0 when it is not held. A second change in the same refresh (DISPFB1 and DISPFB2, or a write while a hold still
    // runs) belongs to the same picture.
    std::uint64_t picture(std::uint64_t frame) {
        if (cap) return once(frame);
        if (have_last && frame <= last) return 0;
        if (every > 1 && have_last && frame >= film_until && frame < last + static_cast<std::uint64_t>(every)) {
            last += static_cast<std::uint64_t>(every);
            return last;
        }
        have_last = true;
        last = frame;
        return 0;
    }

    // The copy sign (into_shown) in refresh `frame`: the game is copying a finished picture into the shown buffer, which the TV shows
    // from the next vertical blank on, where a swapping game would have changed DISPFB. So it counts for frame + 1. Fed with `frame`
    // itself, a game held until vertical blank V copies its next picture in refresh V, which the rule above would take for the picture
    // the hold already counted at V: never held again, and still a picture every refresh (tests/pace_copy.cpp).
    std::uint64_t copied(std::uint64_t frame) { return cap ? once(frame) : picture(frame + 1); }

    // At most one picture per refresh: the first picture of a refresh passes; the second is held to the next vertical blank and counts for
    // the refresh that starts there, so that refresh has its picture already and the game's next one is held again: one per refresh. Signs
    // that come before that vertical blank (the hold is served up to a time slice after the sign) belong to the held picture; signs while a
    // film plays or the game loads (rest) are not looked at.
    std::uint64_t once(std::uint64_t frame) {
        if (frame < last) return 0;
        const bool second = have_last && frame == last;
        have_last = true;
        last = second ? frame + 1 : frame;
        return second ? last : 0;
    }
};

// Which thread a hold is for. The thread that showed the picture: the
// current one when it is running; in an interrupt handler, the thread that runs after it (-1). The copy sign can also come while no
// thread runs: the game waits in the idle loop (current 0) while a transfer it started is still drawing, e.g. one that goes on from a
// timed event, or VU1's drawing handed on when the processor idles. A hold for "thread 0" is never served (no thread has that id), so
// the game was never held: Ghost Recon 2 (#141) was held 115 times in 8020 refreshes and still showed half its pictures one
// refresh apart. Then the hold is for the thread that ran the most lately (Busy below), the game's own main thread; -1 when none ran.
inline int hold_thread(bool in_handler, int current, bool current_runs, int busiest) {
    if (in_handler) return -1;
    if (current > 0 && current_runs) return current;
    return busiest > 0 ? busiest : -1;
}

// How much each thread ran lately: one mark per safe point (kernel service(), at most one time slice apart) of the running thread,
// halved at every vertical blank, so the thread that does the game's work stands out over a few refreshes. Kept only while a game
// is held by the copy sign; not saved in states (empty after a load, so the first hold then goes to the thread that runs next).
struct Busy {
    std::uint32_t marks[256] = {};
    void ran(int thread) { ++marks[static_cast<unsigned>(thread) & 255u]; }
    void refresh() {
        for (std::uint32_t &m : marks) m >>= 1;
    }
    int busiest() const {
        int best = 0;
        for (int i = 1; i < 256; ++i)
            if (marks[i] > marks[best]) best = i;
        return marks[best] ? best : 0;
    }
};

// Counters for the end-of-run line of every game (cheap: touched only when the shown buffer changes and once a refresh).
struct Count {
    std::uint64_t refreshes = 0;   // vertical blanks of this run
    std::uint64_t pictures = 0;    // refreshes in which the shown buffer changed
    std::uint64_t again = 0;       // more signs in a refresh that had one already: pictures nobody saw, when one sign is one picture
    std::uint64_t holds = 0;
    std::uint64_t gaps[4] = {};    // refreshes between two pictures: 1, 2, 3, 4 or more
    bool have_seen = false;
    std::uint64_t seen = 0;        // the refresh of the last picture counted

    void picture(std::uint64_t frame) {
        if (have_seen && frame == seen) {
            ++again;
            return;
        }
        if (have_seen && frame > seen) ++gaps[frame - seen >= 4 ? 3 : frame - seen - 1];
        have_seen = true;
        seen = frame;
        ++pictures;
    }
};

}  // namespace ps2::pace

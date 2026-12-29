// host/lobby_list.cpp alone: the requests through curl and what the answers mean. tests/lobby_client.py runs it against a small server of its own.
//   ps2lobbylisttest                      the parts that need no server
//   ps2lobbylisttest get|post <path> <seconds> [body]    one request: status, how long it took, what it means
//   ps2lobbylisttest cancel <path>        a request that is given up: how long that takes, and the program ends right after it
//   ps2lobbylisttest off <path> <body>    a request nobody waits for
#include "lobby_list.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

using namespace ps2::host;
using Clock = std::chrono::steady_clock;

static int checks = 0, bad = 0;
static void check(bool ok, const char *what) {
    ++checks;
    if (ok) return;
    ++bad;
    std::printf("FAIL %s\n", what);
}

static int alone() {
    check(list_serial("SLUS_201.23") == "SLUS-20123" && list_serial("SLUS-20123") == "SLUS-20123", "a disc number in both forms");
    for (const char *no : {"", "custom-game", "slus-20123", "SLUS-2012", "SLUS-201234", "SLU5-20123", "SLUS-2012A", "SLUS 20123"}) check(list_serial(no).empty(), no);
    check(list_build("[run] built from version git 63decf2d00 on 2026-12-29") == "63decf2d00", "the version of a clone");
    check(list_build("[run] built from version 63decf2d00 on 2026-12-29") == "63decf2d00", "the version of an updated zip");
    check(list_build("63decf2d00aabbccddeeff00112233445566778899") == kUnknownBuild && list_build("63decf2d00aabbccddeeff001122334455667788") == "63decf2d00", "a whole commit");
    for (const char *no : {"", "unknown", "[run] built from version unknown (built without scripts/port.sh) on an unknown day",
                           "[run] built from version git (commit unknown) on 2026-12-29", "unknown (a copy from the zip that was never updated)", "63DECF2D00"})
        check(list_build(no) == kUnknownBuild, no);
    check(list_pal("SCES_532.86", false) && list_pal("SLED-54321", false) && !list_pal("SCUS_974.81", true) && !list_pal("SLPM-65123", true) && !list_pal("SLKA-25001", true) && list_pal("custom-game", true) && !list_pal("custom-game", false), "PAL or NTSC from the disc number");
    const std::string a = list_token(), b = list_token();
    check(a.size() == 32 && a != b && a.find_first_not_of("0123456789abcdef") == std::string::npos, "tokens");

    const std::string peer(64, 'a');
    std::vector<ListedGame> rooms;
    std::vector<Meeting> joiners;
    Meeting host;
    int again = 0;
    const std::string room = R"({"id":"23456789ABCD","peer":")" + peer + R"(","serial":"SLPM-65123","name":"\u30b7\u30e3 \"x\" \ud83d\ude00/é","pal":false,"delay":0,"build":"63decf2d00","age":75,"later":[1,{"x":null}]})";
    check(read_rooms("{\"rooms\":[" + room + "],\"again\":10}", rooms, again) && rooms.size() == 1 && again == 10 && rooms[0].name == "シャ \"x\" 😀/é" && !rooms[0].pal && rooms[0].delay == 0 && rooms[0].age == 75, "a room, in Japanese");
    const auto without = [&](const char *from, const char *to) {
        std::string changed = room;
        changed.replace(changed.find(from), std::string(from).size(), to);
        return read_rooms("{\"rooms\":[" + changed + "," + room + "],\"again\":0}", rooms, again) && rooms.size() == 1 && again == 2;
    };
    check(without("23456789ABCD", "23456789ABC0") && without("SLPM-65123", "SLPM_651.23") && without("aaaa", "AAAA") && without("\"pal\":false", "\"pal\":0"), "a room with a wrong field is left out, the next one stays");
    for (const char *no : {"", "[]", "{", "{}", "{\"rooms\":{}}", "{\"rooms\":[}", "{\"rooms\":[]} x", "{\"rooms\":[],}", "<html>", "{\"rooms\":[\"\\ud800\"]}", "[[[[[[[[[[[[1]]]]]]]]]]]]"}) check(!read_rooms(no, rooms, again), no);
    check(read_rooms("{\"rooms\":[],\"again\":3600}", rooms, again) && rooms.empty() && again == 3600, "an empty list");
    const auto address = [&](const std::string &text) { return read_host("{\"peer\":\"" + peer + "\",\"address\":\"" + text + "\"}", host); };
    check(address("203.0.113.5:50211") && host.address == "203.0.113.5:50211", "an address");
    for (const char *no : {"203.0.113.5", "203.0.113.5:0", "203.0.113.5:65536", "203.0.113:1", "203.0.113.256:1", "example.com:1", "0.0.0.1:1", "[::1]:1", "203.0.113.05:1", " 203.0.113.5:1", "203.0.113.5:1 ", "1.2.3.4.5:1"}) check(!address(no), no);
    check(read_joiners("{\"id\":\"x\",\"joiners\":[{\"peer\":\"" + peer + "\",\"address\":\"1.2.3.4:5\"},{\"peer\":\"b\",\"address\":\"1.2.3.4:5\"},7],\"again\":0}", joiners) && joiners.size() == 1, "joiners");
    check(read_refusal("{\"error\":\"No.\",\"again\":40}", again) == "No." && again == 40 && read_refusal("{\"error\":\"No.\"}", again) == "No." && again == -1 && read_refusal("<h1>1027</h1>", again).empty(), "refusals");

    ListPace pace;
    std::string waits;
    for (int i = 0; i < 6; ++i) waits += std::to_string(pace.after({i & 1 ? 502 : 0, "<html>"})) + " ";
    waits += std::to_string(pace.after({429, "{\"error\":\"x\",\"again\":33}"})) + " " + std::to_string(pace.after({0, ""})) + " " + std::to_string(pace.after({200, "{\"joiners\":[],\"again\":0}"})) + " " + std::to_string(pace.after({200, "{\"rooms"}));
    check(waits == "5 10 20 40 60 60 33 5 0 5", waits.c_str());
    check(host_body("t", "p", "s", true, false, "b", 7) == R"({"token":"t","peer":"p","serial":"s","pal":true,"delay":0,"build":"b","port":7})" && join_body("i", "p", 65535) == R"({"id":"i","peer":"p","port":65535})", "the bodies");

    const auto server = [](const char *value) {
#ifdef _WIN32
        _putenv_s("PS2_LOBBY_SERVER", value);
#else
        setenv("PS2_LOBBY_SERVER", value, 1);
#endif
        return list_server();
    };
    for (const char *no : {"0", "http://192.168.1.2:80", "http://127.0.0.1.example.com", "http://127.0.0.1:80/x", "https://a b", "https://x:0", "https://x/y", "https://", "file:///etc/passwd", "https://x\" -o y", "-o", "http://127.0.0.1:"}) check(server(no).empty(), no);
    check(server("http://127.0.0.1:8787") == "http://127.0.0.1:8787" && server("https://example.com") == "https://example.com" && server("https://example.com:444") == "https://example.com:444", "servers");
    std::printf("%s: %d of %d checks\n", bad ? "FAIL" : "PASS", checks - bad, checks);
    return bad ? 1 : 0;
}

int main(int argc, char **argv) {
    if (argc < 3) return alone();
    const std::string what = argv[1], path = argv[2];
    const auto from = Clock::now();
    const auto ms = [&] { return static_cast<long>(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - from).count()); };
    if (what == "off") {
        ListRequest::send_off(path, argc > 3 ? argv[3] : "{}");
        std::printf("ms %ld\n", ms());
        return 0;
    }
    ListRequest request;
    request.start(path, what == "post" ? argc > 4 ? argv[4] : "{}" : "", what == "cancel" ? 60 : argc > 3 ? std::atoi(argv[3]) : 10);
    if (what == "cancel") {
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
        const long before = ms();
        request.cancel();
        std::printf("ms %ld\n", ms() - before);
        return 0;
    }
    std::optional<ListRequest::Answer> answer;
    while (!(answer = request.take())) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    std::vector<ListedGame> rooms;
    std::vector<Meeting> joiners;
    Meeting host;
    int again = -1;
    std::printf("ms %ld\nstatus %d\nwait %d\n", ms(), answer->status, ListPace().after(*answer));
    if (read_rooms(answer->body, rooms, again))
        for (const auto &room : rooms) std::printf("room %s %s %s %d %d %s %ld %s\n", room.id.c_str(), room.peer.c_str(), room.serial.c_str(), room.pal, room.delay, room.build.c_str(), room.age, room.name.c_str());
    if (read_joiners(answer->body, joiners))
        for (const auto &joiner : joiners) std::printf("joiner %s %s\n", joiner.peer.c_str(), joiner.address.c_str());
    if (read_host(answer->body, host)) std::printf("host %s %s\n", host.peer.c_str(), host.address.c_str());
    if (const std::string refusal = read_refusal(answer->body, again); !refusal.empty()) std::printf("refusal %d %s\n", again, refusal.c_str());
    return 0;
}

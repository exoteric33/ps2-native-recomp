#include "lobby_list.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <random>
#include <thread>
#include <utility>

#ifdef _WIN32
#include "netplay_args.hpp"
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char **environ;
#endif

namespace ps2::host {
namespace {
constexpr char kServer[] = "https://ps2-lobby.vituspfeiffer0.workers.dev";
constexpr std::size_t kLongestAnswer = 256 * 1024;  // 100 rooms are about 40 KB

bool digits(const std::string &text, std::size_t count, const char *allowed) {
    return text.size() == count && text.find_first_not_of(allowed) == std::string::npos;
}
bool hex(const std::string &text, std::size_t count) { return digits(text, count, "0123456789abcdef"); }

bool whole_number(const std::string &text, long most, long &value) {
    if (text.empty() || text.size() > 9 || text.find_first_not_of("0123456789") != std::string::npos || (text.size() > 1 && text[0] == '0')) return false;
    value = std::strtol(text.c_str(), nullptr, 10);
    return value <= most;
}

bool is_address(const std::string &text) {  // four numbers and a port, nothing that would have to be looked up
    std::size_t from = 0;
    long value = 0;
    for (int part = 0; part < 4; ++part) {
        const std::size_t to = text.find(part < 3 ? '.' : ':', from);
        if (to == std::string::npos || !whole_number(text.substr(from, to - from), 255, value)) return false;
        if (part == 0 && value == 0) return false;
        from = to + 1;
    }
    return whole_number(text.substr(from), 65535, value) && value > 0;
}

// --- JSON, as much of it as the answers need

struct Json {
    enum class Kind { null, boolean, number, text, list, object } kind = Kind::null;
    bool yes = false;
    double number = 0;
    std::string text;
    std::vector<Json> items;
    std::vector<std::string> names;  // of an object's items

    const Json *find(const char *name, Kind wanted) const {
        for (std::size_t i = 0; i < names.size(); ++i)
            if (names[i] == name) return items[i].kind == wanted ? &items[i] : nullptr;
        return nullptr;
    }
    std::string word(const char *name) const {
        const Json *found = find(name, Kind::text);
        return found ? found->text : std::string();
    }
    long count(const char *name, long otherwise) const {
        const Json *found = find(name, Kind::number);
        return found && found->number >= 0 && found->number <= 1e9 ? static_cast<long>(found->number) : otherwise;
    }
};

class JsonReader {
public:
    explicit JsonReader(const std::string &text) : at_(text.data()), end_(text.data() + text.size()) {}
    bool read(Json &out) {
        if (!value(out, 0)) return false;
        space();
        return at_ == end_;
    }

private:
    const char *at_, *end_;

    void space() { while (at_ < end_ && (*at_ == ' ' || *at_ == '\t' || *at_ == '\n' || *at_ == '\r')) ++at_; }
    bool take(char c) {
        space();
        if (at_ == end_ || *at_ != c) return false;
        ++at_;
        return true;
    }
    bool word(const char *text) {
        const std::size_t size = std::strlen(text);
        if (static_cast<std::size_t>(end_ - at_) < size || std::memcmp(at_, text, size) != 0) return false;
        at_ += size;
        return true;
    }
    bool four(unsigned &code) {
        if (end_ - at_ < 4) return false;
        code = 0;
        for (int i = 0; i < 4; ++i, ++at_) {
            const char c = *at_;
            const int digit = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
            if (digit < 0) return false;
            code = code << 4 | static_cast<unsigned>(digit);
        }
        return true;
    }
    static void put(std::string &out, unsigned code) {
        if (code < 0x80) out += static_cast<char>(code);
        else if (code < 0x800) out += static_cast<char>(0xC0 | code >> 6), out += static_cast<char>(0x80 | (code & 63));
        else if (code < 0x10000) out += static_cast<char>(0xE0 | code >> 12), out += static_cast<char>(0x80 | (code >> 6 & 63)), out += static_cast<char>(0x80 | (code & 63));
        else out += static_cast<char>(0xF0 | code >> 18), out += static_cast<char>(0x80 | (code >> 12 & 63)), out += static_cast<char>(0x80 | (code >> 6 & 63)), out += static_cast<char>(0x80 | (code & 63));
    }
    bool string(std::string &out) {
        if (!take('"')) return false;
        while (at_ < end_) {
            const char c = *at_++;
            if (c == '"') return true;
            if (static_cast<unsigned char>(c) < 32) return false;
            if (c != '\\') { out += c; continue; }
            if (at_ == end_) return false;
            const char escaped = *at_++;
            static constexpr char from[] = "\"\\/bfnrt", to[] = "\"\\/\b\f\n\r\t";
            if (const char *place = escaped ? std::strchr(from, escaped) : nullptr) { out += to[place - from]; continue; }
            unsigned code = 0, low = 0;
            if (escaped != 'u' || !four(code)) return false;
            if (code >= 0xD800 && code < 0xDC00) {
                if (!word("\\u") || !four(low) || low < 0xDC00 || low > 0xDFFF) return false;
                code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
            } else if (code >= 0xDC00 && code < 0xE000) {
                return false;
            }
            put(out, code);
        }
        return false;
    }
    bool value(Json &out, int depth) {
        space();
        if (at_ == end_ || depth > 8) return false;
        if (*at_ == '"') { out.kind = Json::Kind::text; return string(out.text); }
        if (*at_ == 't' || *at_ == 'f') { out.kind = Json::Kind::boolean; out.yes = *at_ == 't'; return word(out.yes ? "true" : "false"); }
        if (*at_ == 'n') return word("null");
        if (*at_ == '[' || *at_ == '{') {
            const bool object = *at_++ == '{';
            const char close = object ? '}' : ']';
            out.kind = object ? Json::Kind::object : Json::Kind::list;
            if (take(close)) return true;
            do {
                if (object) {
                    out.names.emplace_back();
                    if (!string(out.names.back()) || !take(':')) return false;
                }
                out.items.emplace_back();
                if (!value(out.items.back(), depth + 1)) return false;
            } while (take(','));
            return take(close);
        }
        const char *from = at_;
        while (at_ < end_ && *at_ && std::strchr("+-.0123456789eE", *at_)) ++at_;
        const std::string number(from, at_);
        char *stop = nullptr;
        out.kind = Json::Kind::number;
        out.number = std::strtod(number.c_str(), &stop);
        return !number.empty() && stop == number.c_str() + number.size();
    }
};

bool read_object(const std::string &body, Json &out) { return JsonReader(body).read(out) && out.kind == Json::Kind::object; }

bool read_meeting(const Json &from, Meeting &out) {
    out = {from.word("peer"), from.word("address")};
    return hex(out.peer, 64) && is_address(out.address);
}

// --- curl

std::vector<std::string> arguments(const std::string &server, const std::string &path, bool post, int seconds) {
    const bool secure = server.rfind("https:", 0) == 0;
    // Only options that curl 7.55 has (Windows 10 of 2018). -q first: a player's own .curlrc does not count.
    std::vector<std::string> args{"curl", "-q", "-4", "-s", "--proto", secure ? "=https" : "=http", "--connect-timeout", "10", "--max-time", std::to_string(seconds),
                                  "-H", "X-PS2-App: ps2-native-recomp-lobby-1", "-w", "\\n%{http_code}"};
    if (!secure) args.insert(args.end(), {"--noproxy", "127.0.0.1"});
    if (post) args.insert(args.end(), {"-H", "Content-Type: application/json", "--data-binary", "@-"});
    args.push_back(server + path);
    return args;
}

ListRequest::Answer read_output(const std::string &output) {  // the body, then the status on a line of its own (-w)
    const std::size_t line = output.rfind('\n');
    long status = 0;
    if (line == std::string::npos || !whole_number(output.substr(line + 1), 999, status) || status < 100) return {};
    return {static_cast<int>(status), output.substr(0, line)};
}
}  // namespace

struct ListRequest::State {
    std::mutex mutex;
    bool cancelled = false, done = false;
    Answer answer;
#ifdef _WIN32
    HANDLE process = nullptr;
#else
    pid_t process = -1;
#endif
};

namespace {
#ifdef _WIN32
struct Handle {
    HANDLE value = nullptr;
    Handle() = default;
    explicit Handle(HANDLE v) : value(v == INVALID_HANDLE_VALUE ? nullptr : v) {}
    Handle(const Handle &) = delete;
    Handle &operator=(const Handle &) = delete;
    ~Handle() { close(); }
    void close() { if (value) CloseHandle(value); value = nullptr; }
};

std::wstring curl_program() {
    if (const wchar_t *other = _wgetenv(L"PS2_LOBBY_CURL"); other && *other) return other;  // for tests
    wchar_t folder[MAX_PATH];
    const UINT size = GetSystemDirectoryW(folder, MAX_PATH);
    return size && size < MAX_PATH ? std::wstring(folder, size) + L"\\curl.exe" : std::wstring();
}

// Starts curl without a window. `output`: where its answer can be read, null when nobody wants it. The job ends it together with this program.
bool start_curl(const std::vector<std::string> &args, const std::string &body, Handle &process, Handle *output, Handle *job, bool &missing) {
    const std::wstring program = curl_program();
    missing = program.empty() || GetFileAttributesW(program.c_str()) == INVALID_FILE_ATTRIBUTES;
    if (missing) return false;
    std::wstring line;
    for (const std::string &arg : args) {
        if (!line.empty()) line += L' ';
        line += quote_windows_arg(std::wstring(arg.begin(), arg.end()));  // all of them are plain ASCII (list_server)
    }
    SECURITY_ATTRIBUTES inherited{sizeof inherited, nullptr, TRUE};
    Handle in_read, in_write, out_read, out_write;
    if (!CreatePipe(&in_read.value, &in_write.value, &inherited, 4096) || !SetHandleInformation(in_write.value, HANDLE_FLAG_INHERIT, 0)) return false;
    if (output) {
        if (!CreatePipe(&out_read.value, &out_write.value, &inherited, 65536) || !SetHandleInformation(out_read.value, HANDLE_FLAG_INHERIT, 0)) return false;
    } else {
        out_write.value = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherited, OPEN_EXISTING, 0, nullptr);
        if (out_write.value == INVALID_HANDLE_VALUE) { out_write.value = nullptr; return false; }
    }
    DWORD written = 0;  // the body fits into the pipe (1 KB at most), so this does not wait for curl
    if (!body.empty() && !WriteFile(in_write.value, body.data(), static_cast<DWORD>(body.size()), &written, nullptr)) return false;
    in_write.close();

    // Only these two handles go to curl: the game starts other programs too (the live compiler), and holds files open.
    HANDLE handles[] = {in_read.value, out_write.value};
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    std::vector<unsigned char> memory(size);
    STARTUPINFOEXW info{};
    info.StartupInfo.cb = sizeof info;
    info.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    info.StartupInfo.hStdInput = in_read.value;
    info.StartupInfo.hStdOutput = info.StartupInfo.hStdError = out_write.value;
    info.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(memory.data());
    if (!InitializeProcThreadAttributeList(info.lpAttributeList, 1, 0, &size)) return false;
    PROCESS_INFORMATION started{};
    const bool ok = UpdateProcThreadAttribute(info.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles, sizeof handles, nullptr, nullptr) &&
                    CreateProcessW(program.c_str(), line.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr,
                                   &info.StartupInfo, &started);
    DeleteProcThreadAttributeList(info.lpAttributeList);
    if (!ok) return false;
    if (job) {
        job->value = CreateJobObjectW(nullptr, nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (job->value && SetInformationJobObject(job->value, JobObjectExtendedLimitInformation, &limits, sizeof limits)) AssignProcessToJobObject(job->value, started.hProcess);
    }
    ResumeThread(started.hThread);
    CloseHandle(started.hThread);
    process.value = started.hProcess;
    if (output) std::swap(output->value, out_read.value);
    return true;
}

ListRequest::Answer run_curl(ListRequest::State &state, const std::vector<std::string> &args, const std::string &body) {
    Handle process, output, job;
    bool missing = false;
    if (!start_curl(args, body, process, &output, &job, missing)) return {missing ? ListRequest::kNoCurl : 0, {}};
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        if (state.cancelled) TerminateProcess(process.value, 1);
        else state.process = process.value;
    }
    std::string text;
    char part[4096];
    for (bool ended = false; text.size() < kLongestAnswer;) {
        // Looked at, not waited for: a program that the game starts at the same moment could hold the other end of the pipe open.
        DWORD there = 0, got = 0;
        if (!PeekNamedPipe(output.value, nullptr, 0, nullptr, &there, nullptr)) break;
        if (there) {
            if (!ReadFile(output.value, part, std::min<DWORD>(there, sizeof part), &got, nullptr)) break;
            text.append(part, got);
        } else if (ended) {
            break;
        } else {
            ended = WaitForSingleObject(process.value, 10) == WAIT_OBJECT_0;
        }
    }
    std::lock_guard<std::mutex> lock(state.mutex);
    state.process = nullptr;
    return read_output(text);
}
#else
bool start_curl(const std::vector<std::string> &args, const std::string &body, pid_t &process, int *output, bool &missing) {
    const auto quiet_pipe = [](int (&ends)[2]) {
        if (pipe(ends) != 0) return false;
        for (const int end : ends) fcntl(end, F_SETFD, FD_CLOEXEC);
        return true;
    };
    int in[2], out[2] = {-1, -1};
    if (!quiet_pipe(in)) return false;
    if (output && !quiet_pipe(out)) { close(in[0]); close(in[1]); return false; }
    // Before curl starts, while this side holds the reading end too: so it can neither wait (the body is 1 KB at most) nor end in a SIGPIPE.
    const bool written = body.empty() || write(in[1], body.data(), body.size()) == static_cast<ssize_t>(body.size());
    close(in[1]);
    std::vector<char *> argv, environment;
    for (const std::string &arg : args) argv.push_back(const_cast<char *>(arg.c_str()));
    argv.push_back(nullptr);
    // Steam sets these for the game, and the system's curl does not start with Steam's libraries
    for (char **entry = environ; *entry; ++entry)
        if (std::strncmp(*entry, "LD_LIBRARY_PATH=", 16) != 0 && std::strncmp(*entry, "LD_PRELOAD=", 11) != 0) environment.push_back(*entry);
    environment.push_back(nullptr);
    posix_spawn_file_actions_t files;
    posix_spawnattr_t attributes;
    posix_spawn_file_actions_init(&files);
    posix_spawnattr_init(&attributes);
    posix_spawn_file_actions_adddup2(&files, in[0], 0);
    if (output) posix_spawn_file_actions_adddup2(&files, out[1], 1);
    else posix_spawn_file_actions_addopen(&files, 1, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&files, 2, "/dev/null", O_WRONLY, 0);
    const char *other = std::getenv("PS2_LOBBY_CURL");  // for tests
    const int failed = written ? posix_spawnp(&process, other && *other ? other : "curl", &files, &attributes, argv.data(), environment.data()) : EIO;
    posix_spawnattr_destroy(&attributes);
    posix_spawn_file_actions_destroy(&files);
    close(in[0]);
    if (output) close(out[1]);
    missing = failed == ENOENT;
    if (failed) {
        process = -1;
        if (output) close(out[0]);
        return false;
    }
    if (output) *output = out[0];
    return true;
}

ListRequest::Answer run_curl(ListRequest::State &state, const std::vector<std::string> &args, const std::string &body) {
    int output = -1;
    pid_t process = -1;
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        bool missing = false;
        if (state.cancelled) return {};
        if (!start_curl(args, body, process, &output, missing)) return {missing ? ListRequest::kNoCurl : 0, {}};
        state.process = process;
    }
    std::string text;
    char part[4096];
    while (text.size() < kLongestAnswer) {
        const ssize_t got = read(output, part, sizeof part);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) break;
        text.append(part, static_cast<std::size_t>(got));
    }
    close(output);
    siginfo_t ended;  // its number stays taken until waitpid, so cancel() cannot hit another process
    while (waitid(P_PID, static_cast<id_t>(process), &ended, WEXITED | WNOWAIT) != 0 && errno == EINTR) {}
    std::lock_guard<std::mutex> lock(state.mutex);
    state.process = -1;
    waitpid(process, nullptr, WNOHANG);
    return read_output(text);
}
#endif
}  // namespace

std::string list_server() {
    const char *other = std::getenv("PS2_LOBBY_SERVER");
    const std::string server = other && *other ? other : kServer;
    if (server == "0") return {};
    const std::string safe = "https://", local = "http://127.0.0.1";
    std::string port;
    if (server.rfind(safe, 0) == 0) {
        const std::string rest = server.substr(safe.size());
        const std::size_t colon = rest.find(':');
        const std::string name = rest.substr(0, colon);
        if (name.empty() || name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-") != std::string::npos) return {};
        if (colon == std::string::npos) return server;
        port = rest.substr(colon + 1);
    } else if (server.rfind(local, 0) == 0) {
        if (server.size() == local.size()) return server;
        if (server[local.size()] != ':') return {};
        port = server.substr(local.size() + 1);
    } else {
        return {};
    }
    long value = 0;
    return whole_number(port, 65535, value) && value > 0 ? server : std::string();
}

void ListRequest::start(const std::string &path, const std::string &body, int seconds) {
    cancel();
    const auto state = std::make_shared<State>();
    state_ = state;
    const std::string server = list_server();
    if (server.empty()) {
        state->done = true;
        return;
    }
    // The thread knows only its own state: it may go on for a moment after everybody who asked is gone.
    std::thread([state, body, args = arguments(server, path, !body.empty(), seconds)] {
        Answer answer = run_curl(*state, args, body);
        std::lock_guard<std::mutex> lock(state->mutex);
        state->answer = std::move(answer);
        state->done = true;
    }).detach();
}

std::optional<ListRequest::Answer> ListRequest::take() {
    if (!state_) return std::nullopt;
    Answer answer;
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (!state_->done) return std::nullopt;
        answer = std::move(state_->answer);
    }
    state_.reset();
    return answer;
}

void ListRequest::cancel() {
    if (!state_) return;
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->cancelled = true;
#ifdef _WIN32
        if (state_->process) TerminateProcess(state_->process, 1);
#else
        if (state_->process > 0) kill(state_->process, SIGKILL);
#endif
    }
    state_.reset();
}

void ListRequest::send_off(const std::string &path, const std::string &body) {
    const std::string server = list_server();
    if (server.empty()) return;
    bool missing = false;
#ifdef _WIN32
    Handle process;
    start_curl(arguments(server, path, !body.empty(), 5), body, process, nullptr, nullptr, missing);
#else
    pid_t process = -1;
    if (start_curl(arguments(server, path, !body.empty(), 5), body, process, nullptr, missing))
        std::thread([process] { waitpid(process, nullptr, 0); }).detach();
#endif
}

bool is_room_id(const std::string &text) { return digits(text, 12, "23456789ABCDEFGHJKLMNPQRSTUVWXYZ"); }

bool read_rooms(const std::string &body, std::vector<ListedGame> &rooms, int &again) {
    Json answer;
    if (!read_object(body, answer)) return false;
    const Json *list = answer.find("rooms", Json::Kind::list);
    if (!list) return false;
    rooms.clear();
    for (const Json &item : list->items) {
        ListedGame room{item.word("id"), item.word("peer"), item.word("serial"), item.word("name"), item.word("build"), true, 1, 0};
        const Json *pal = item.find("pal", Json::Kind::boolean);
        if (item.kind != Json::Kind::object || !is_room_id(room.id) || !hex(room.peer, 64) || list_serial(room.serial) != room.serial || room.serial.empty() || !pal) continue;
        if (!hex(room.build, 10)) room.build = kUnknownBuild;
        if (room.name.empty() || room.name.size() > 400) room.name = room.serial;
        room.pal = pal->yes;
        room.delay = item.count("delay", 1) != 0;
        room.age = item.count("age", 0);
        if (rooms.size() < 300) rooms.push_back(std::move(room));
    }
    again = static_cast<int>(std::clamp<long>(answer.count("again", 10), 2, 86400));
    return true;
}

bool read_joiners(const std::string &body, std::vector<Meeting> &joiners) {
    Json answer;
    if (!read_object(body, answer)) return false;
    const Json *list = answer.find("joiners", Json::Kind::list);
    if (!list) return false;
    joiners.clear();
    for (const Json &item : list->items)
        if (Meeting one; item.kind == Json::Kind::object && joiners.size() < 16 && read_meeting(item, one)) joiners.push_back(one);
    return true;
}

bool read_host(const std::string &body, Meeting &host) {
    Json answer;
    return read_object(body, answer) && read_meeting(answer, host);
}

std::string read_refusal(const std::string &body, int &again) {
    Json answer;
    again = -1;
    if (!read_object(body, answer)) return {};
    if (const long seconds = answer.count("again", -1); seconds >= 0) again = static_cast<int>(std::clamp<long>(seconds, 1, 86400));
    return answer.word("error").substr(0, 300);
}

int ListPace::after(const ListRequest::Answer &answer) {
    int again = -1;
    const std::string refusal = answer.status > 0 ? read_refusal(answer.body, again) : std::string();
    Json good;
    if (answer.status == 200 && read_object(answer.body, good)) {
        failures_ = 0;
        return static_cast<int>(std::clamp<long>(good.count("again", 10), 0, 86400));
    }
    if (!refusal.empty() && again > 0) {
        failures_ = 0;
        return again;
    }
    return std::min(60, 5 << std::min(failures_++, 4));
}

bool list_pal(const std::string &game_id, bool otherwise) {
    const std::string serial = list_serial(game_id);
    return serial.empty() ? otherwise : serial[2] == 'E';
}

std::string list_serial(const std::string &game_id) {
    std::string out;
    for (const char c : game_id)
        if (c != '.') out += c == '_' ? '-' : c;
    if (out.size() != 10 || out[4] != '-') return {};
    for (std::size_t i = 0; i < out.size(); ++i)
        if (i != 4 && !(i < 4 ? out[i] >= 'A' && out[i] <= 'Z' : out[i] >= '0' && out[i] <= '9')) return {};
    return out;
}

std::string list_build(const std::string &version) {
    const auto letter = [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; };
    for (std::size_t from = 0; from < version.size();) {  // the first whole word of 10 to 40 hexadecimal digits
        std::size_t to = from;
        while (to < version.size() && letter(version[to])) ++to;
        const std::string word = version.substr(from, to - from);
        if (word.size() >= 10 && hex(word, word.size()) && word.size() <= 40) return word.substr(0, 10);
        from = to + 1;
    }
    return kUnknownBuild;
}

std::string list_token() {
    std::random_device random;
    std::string out;
    for (int i = 0; i < 32; ++i) out += "0123456789abcdef"[random() & 15];
    return out;
}

std::string host_body(const std::string &token, const std::string &peer, const std::string &serial, bool pal, bool delay, const std::string &build, std::uint16_t port) {
    return "{\"token\":\"" + token + "\",\"peer\":\"" + peer + "\",\"serial\":\"" + serial + "\",\"pal\":" + (pal ? "true" : "false") + ",\"delay\":" + (delay ? "1" : "0") +
           ",\"build\":\"" + build + "\",\"port\":" + std::to_string(port) + "}";
}
std::string join_body(const std::string &id, const std::string &peer, std::uint16_t port) {
    return "{\"id\":\"" + id + "\",\"peer\":\"" + peer + "\",\"port\":" + std::to_string(port) + "}";
}
std::string leave_body(const std::string &token) { return "{\"token\":\"" + token + "\"}"; }

}  // namespace ps2::host

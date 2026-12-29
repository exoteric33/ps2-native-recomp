#include "ps2/iop_live.hpp"

#include "iop.hpp"

#ifdef __EMSCRIPTEN__

namespace ps2::iop::live {
std::atomic<bool> g_ready{false};
void start(const std::string &) {}
bool active() { return false; }
std::uint32_t hot_threshold() { return 100; }
void note_hot(std::uint32_t, std::uint64_t, const std::uint32_t *, std::uint16_t) {}
std::vector<CompiledBlock> take() { return {}; }
std::vector<CompiledBlock> compile_now(const std::vector<BlockInput> &, const std::string &) { return {}; }
std::uint64_t block_hash(std::uint32_t p, const std::uint32_t *words, std::uint16_t n) {
    std::uint64_t h = 0xCBF29CE484222325ull;
    h = (h ^ p) * 0x100000001B3ull;
    h = (h ^ n) * 0x100000001B3ull;
    for (std::uint16_t i = 0; i < n; ++i) h = (h ^ words[i]) * 0x100000001B3ull;
    return h;
}
}  // namespace ps2::iop::live

#else

#include "../live_build.hpp"
#include "ps2/os.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace fs = std::filesystem;
namespace lb = ::ps2::live;

namespace ps2::iop::live {

std::atomic<bool> g_ready{false};

namespace {

using Clock = lb::Clock;

constexpr const char *kGeneratorVersion = "iop-live-v1";
constexpr std::size_t kFew = 8;  // blocks

struct ExportEntry {
    std::uint32_t p;
    std::uint64_t hash;
    NativeFn fn;
};

struct State {
    std::mutex mutex;
    std::condition_variable wake;
    std::vector<BlockInput> pending;
    std::vector<CompiledBlock> done;
    std::unordered_set<std::uint64_t> seen;  // deduplicates queued/compiled (p, hash)
    fs::path cache;
    fs::path compiler;
    std::uint64_t stamp = 0;
    std::vector<std::string> flags;
    // The compiler runs beside the game, so it is started seldom and for many blocks at once: a block has to be worth it (`hot` runs
    // in 4 seconds, about 8 a frame), and the worker waits until `chunk` blocks are there or the oldest one has waited `delay_ms`. Their libraries are in the cache at the next start.
    std::uint32_t hot = 2000;
    int delay_ms = 20000;
    std::size_t chunk = 128;
    bool stopping = false;
    bool end_asked = false;             // stop_at_run_end was called (the thread that ends the run)
    std::atomic<bool> working{false};   // the worker makes a library (set under mutex)
    std::atomic<bool> cancel{false};
    bool worker = false;
    bool active = false;
    bool keep_work = false;
    bool stats = false;
    int failures = 0;
    int libraries = 0;                  // these three are the worker's, for print_stats
    double compiler_seconds = 0, compiler_cpu = 0;
    Clock::time_point began = Clock::now();
};

State *g = nullptr;  // never freed: background worker may still be running at process exit

void say(const char *format, auto... args) {
    const double secs = g ? lb::seconds_since(g->began) : 0.0;
    std::fprintf(stderr, "[iop-live +%.1fs] ", secs);
    if constexpr (sizeof...(args) == 0) std::fputs(format, stderr);
    else std::fprintf(stderr, format, args...);
    std::fprintf(stderr, "\n");
}

std::uint64_t make_stamp(const std::vector<std::string> &flags) {
    std::uint64_t h = 0xCBF29CE484222325ull;
    h = lb::fnv(h, kGeneratorVersion, std::strlen(kGeneratorVersion));
    for (const std::string &f : flags) h = lb::fnv(h, f.data(), f.size() + 1);
    const std::size_t ctx_size = sizeof(NativeCtx);
    h = lb::fnv(h, &ctx_size, sizeof ctx_size);
    return h;
}

std::vector<std::string> compile_flags() {
    std::string opt = "-O2";
    if (const std::string v = ps2::os::env("PS2_IOP_LIVE_OPT"); !v.empty()) opt = v;
    return lb::compile_flags(opt);
}

bool is_cache_library(const fs::path &p, std::string &prefix) {
    const std::string name = ps2::os::utf8(p.filename());
    const std::size_t dash = name.find('-');
    if (dash != 8 || !name.ends_with(lb::kLibraryExtension)) return false;
    for (std::size_t i = 0; i < 8; ++i)
        if (!std::isxdigit(static_cast<unsigned char>(name[i]))) return false;
    prefix = name.substr(0, 8);
    return true;
}

// ---------------------------------------------------------------------------------------------------------------- codegen

inline std::int32_t simm(std::uint32_t w) { return static_cast<std::int16_t>(w & 0xFFFFu); }

void emit_u32(std::string &out, std::uint32_t v) {
    char buf[16];
    std::snprintf(buf, sizeof buf, "0x%Xu", v);
    out += buf;
}

void emit_bail(std::string &out, std::uint32_t idx, std::uint32_t n) {
    char buf[192];
    if (idx + 1u == n) {
        std::snprintf(buf, sizeof buf,
                      "{ ctx->budget = budget + %uu; ctx->next = base + %uu; ctx->after = bnext; return 1; }",
                      n - idx, idx * 4u);
    } else {
        std::snprintf(buf, sizeof buf,
                      "{ ctx->budget = budget + %uu; ctx->next = base + %uu; ctx->after = base + %uu; return 1; }",
                      n - idx, idx * 4u, (idx + 1u) * 4u);
    }
    out += buf;
}

// Emit C++ for one R3000 instruction inside a block. Matches runtime/src/iop/cpu.cpp block semantics exactly.
void emit_insn(std::string &out, std::uint32_t w, std::uint32_t idx, std::uint32_t n, std::uint32_t bp) {
    const std::uint32_t op = w >> 26;
    const std::uint32_t rs = (w >> 21) & 31u;
    const std::uint32_t rt = (w >> 16) & 31u;
    const std::uint32_t rd = (w >> 11) & 31u;
    const std::uint32_t sa = (w >> 6) & 31u;
    const std::uint32_t imm = w & 0xFFFFu;
    const std::uint32_t simm_u = static_cast<std::uint32_t>(simm(w));
    const std::uint32_t bbytes = n * 4u;
    char buf[384];

    if (op == 0x00) {
        const std::uint32_t fn = w & 63u;
        switch (fn) {
        case 0x00:  // sll
            if (rd) { std::snprintf(buf, sizeof buf, "  r[%u] = r[%u] << %uu;\n", rd, rt, sa); out += buf; }
            return;
        case 0x02:  // srl
            if (rd) { std::snprintf(buf, sizeof buf, "  r[%u] = r[%u] >> %uu;\n", rd, rt, sa); out += buf; }
            return;
        case 0x03:  // sra
            if (rd) { std::snprintf(buf, sizeof buf, "  r[%u] = static_cast<std::uint32_t>(static_cast<std::int32_t>(r[%u]) >> %uu);\n", rd, rt, sa); out += buf; }
            return;
        case 0x04:  // sllv
            if (rd) { std::snprintf(buf, sizeof buf, "  r[%u] = r[%u] << (r[%u] & 31u);\n", rd, rt, rs); out += buf; }
            return;
        case 0x06:  // srlv
            if (rd) { std::snprintf(buf, sizeof buf, "  r[%u] = r[%u] >> (r[%u] & 31u);\n", rd, rt, rs); out += buf; }
            return;
        case 0x07:  // srav
            if (rd) { std::snprintf(buf, sizeof buf, "  r[%u] = static_cast<std::uint32_t>(static_cast<std::int32_t>(r[%u]) >> (r[%u] & 31u));\n", rd, rt, rs); out += buf; }
            return;
        case 0x08:  // jr
            std::snprintf(buf, sizeof buf, "  bnext = r[%u];\n", rs);
            out += buf;
            return;
        case 0x09:  // jalr
            if (rd) {
                std::snprintf(buf, sizeof buf, "  { const std::uint32_t t_ = r[%u]; r[%u] = base + %uu; bnext = t_; }\n", rs, rd, idx * 4u + 8u);
            } else {
                std::snprintf(buf, sizeof buf, "  bnext = r[%u];\n", rs);
            }
            out += buf;
            return;
        case 0x0F:  // sync -> nop
            return;
        case 0x10:  // mfhi
            if (rd) { std::snprintf(buf, sizeof buf, "  r[%u] = *hi;\n", rd); out += buf; }
            return;
        case 0x11:  // mthi
            std::snprintf(buf, sizeof buf, "  *hi = r[%u];\n", rs);
            out += buf;
            return;
        case 0x12:  // mflo
            if (rd) { std::snprintf(buf, sizeof buf, "  r[%u] = *lo;\n", rd); out += buf; }
            return;
        case 0x13:  // mtlo
            std::snprintf(buf, sizeof buf, "  *lo = r[%u];\n", rs);
            out += buf;
            return;
        case 0x18:  // mult
            std::snprintf(buf, sizeof buf,
                          "  { const std::int64_t m_ = static_cast<std::int64_t>(static_cast<std::int32_t>(r[%u])) * static_cast<std::int32_t>(r[%u]);"
                          " *lo = static_cast<std::uint32_t>(m_); *hi = static_cast<std::uint32_t>(static_cast<std::uint64_t>(m_) >> 32); }\n",
                          rs, rt);
            out += buf;
            return;
        case 0x19:  // multu
            std::snprintf(buf, sizeof buf,
                          "  { const std::uint64_t m_ = static_cast<std::uint64_t>(r[%u]) * r[%u];"
                          " *lo = static_cast<std::uint32_t>(m_); *hi = static_cast<std::uint32_t>(m_ >> 32); }\n",
                          rs, rt);
            out += buf;
            return;
        case 0x1A:  // div
            std::snprintf(buf, sizeof buf,
                          "  { const auto n_ = static_cast<std::int32_t>(r[%u]), q_ = static_cast<std::int32_t>(r[%u]);"
                          " if (q_ == 0) { *lo = n_ < 0 ? 1u : 0xFFFFFFFFu; *hi = static_cast<std::uint32_t>(n_); }"
                          " else if (n_ == INT32_MIN && q_ == -1) { *lo = static_cast<std::uint32_t>(INT32_MIN); *hi = 0; }"
                          " else { *lo = static_cast<std::uint32_t>(n_ / q_); *hi = static_cast<std::uint32_t>(n_ %% q_); } }\n",
                          rs, rt);
            out += buf;
            return;
        case 0x1B:  // divu
            std::snprintf(buf, sizeof buf,
                          "  { const std::uint32_t n_ = r[%u], q_ = r[%u];"
                          " if (q_ == 0) { *lo = 0xFFFFFFFFu; *hi = n_; }"
                          " else { *lo = n_ / q_; *hi = n_ %% q_; } }\n",
                          rs, rt);
            out += buf;
            return;
        case 0x20: case 0x21:  // add / addu
            if (rd) { std::snprintf(buf, sizeof buf, "  r[%u] = r[%u] + r[%u];\n", rd, rs, rt); out += buf; }
            return;
        case 0x22: case 0x23:  // sub / subu
            if (rd) { std::snprintf(buf, sizeof buf, "  r[%u] = r[%u] - r[%u];\n", rd, rs, rt); out += buf; }
            return;
        case 0x24:  // and
            if (rd) { std::snprintf(buf, sizeof buf, "  r[%u] = r[%u] & r[%u];\n", rd, rs, rt); out += buf; }
            return;
        case 0x25:  // or
            if (rd) { std::snprintf(buf, sizeof buf, "  r[%u] = r[%u] | r[%u];\n", rd, rs, rt); out += buf; }
            return;
        case 0x26:  // xor
            if (rd) { std::snprintf(buf, sizeof buf, "  r[%u] = r[%u] ^ r[%u];\n", rd, rs, rt); out += buf; }
            return;
        case 0x27:  // nor
            if (rd) { std::snprintf(buf, sizeof buf, "  r[%u] = ~(r[%u] | r[%u]);\n", rd, rs, rt); out += buf; }
            return;
        case 0x2A:  // slt
            if (rd) { std::snprintf(buf, sizeof buf, "  r[%u] = static_cast<std::int32_t>(r[%u]) < static_cast<std::int32_t>(r[%u]);\n", rd, rs, rt); out += buf; }
            return;
        case 0x2B:  // sltu
            if (rd) { std::snprintf(buf, sizeof buf, "  r[%u] = r[%u] < r[%u];\n", rd, rs, rt); out += buf; }
            return;
        default:
            return;
        }
    }

    switch (op) {
    case 0x01: {  // regimm (bltz/bgez/bltzal/bgezal)
        const std::uint32_t off = idx * 4u + 4u + (simm_u << 2);
        std::snprintf(buf, sizeof buf, "  { const bool t_ = static_cast<std::int32_t>(r[%u]) %s 0;", rs, (rt & 1u) ? ">=" : "<");
        out += buf;
        if ((rt & 0x1Eu) == 0x10u) {
            std::snprintf(buf, sizeof buf, " r[31] = base + %uu;", idx * 4u + 8u);
            out += buf;
        }
        std::snprintf(buf, sizeof buf, " if (t_) bnext = base + 0x%Xu; }\n", off);
        out += buf;
        return;
    }
    case 0x02:  // j
        std::snprintf(buf, sizeof buf, "  bnext = (base & 0xF0000000u) | 0x%Xu;\n", (w & 0x03FFFFFFu) << 2);
        out += buf;
        return;
    case 0x03:  // jal
        std::snprintf(buf, sizeof buf, "  r[31] = base + %uu; bnext = (base & 0xF0000000u) | 0x%Xu;\n", idx * 4u + 8u, (w & 0x03FFFFFFu) << 2);
        out += buf;
        return;
    case 0x04:  // beq
        std::snprintf(buf, sizeof buf, "  if (r[%u] == r[%u]) bnext = base + 0x%Xu;\n", rs, rt, idx * 4u + 4u + (simm_u << 2));
        out += buf;
        return;
    case 0x05:  // bne
        std::snprintf(buf, sizeof buf, "  if (r[%u] != r[%u]) bnext = base + 0x%Xu;\n", rs, rt, idx * 4u + 4u + (simm_u << 2));
        out += buf;
        return;
    case 0x06:  // blez
        std::snprintf(buf, sizeof buf, "  if (static_cast<std::int32_t>(r[%u]) <= 0) bnext = base + 0x%Xu;\n", rs, idx * 4u + 4u + (simm_u << 2));
        out += buf;
        return;
    case 0x07:  // bgtz
        std::snprintf(buf, sizeof buf, "  if (static_cast<std::int32_t>(r[%u]) > 0) bnext = base + 0x%Xu;\n", rs, idx * 4u + 4u + (simm_u << 2));
        out += buf;
        return;
    case 0x08: case 0x09:  // addi / addiu
        if (rt) { std::snprintf(buf, sizeof buf, "  r[%u] = r[%u] + 0x%Xu;\n", rt, rs, simm_u); out += buf; }
        return;
    case 0x0A:  // slti
        if (rt) { std::snprintf(buf, sizeof buf, "  r[%u] = static_cast<std::int32_t>(r[%u]) < static_cast<std::int32_t>(0x%Xu);\n", rt, rs, simm_u); out += buf; }
        return;
    case 0x0B:  // sltiu
        if (rt) { std::snprintf(buf, sizeof buf, "  r[%u] = r[%u] < 0x%Xu;\n", rt, rs, simm_u); out += buf; }
        return;
    case 0x0C:  // andi
        if (rt) { std::snprintf(buf, sizeof buf, "  r[%u] = r[%u] & 0x%Xu;\n", rt, rs, imm); out += buf; }
        return;
    case 0x0D:  // ori
        if (rt) { std::snprintf(buf, sizeof buf, "  r[%u] = r[%u] | 0x%Xu;\n", rt, rs, imm); out += buf; }
        return;
    case 0x0E:  // xori
        if (rt) { std::snprintf(buf, sizeof buf, "  r[%u] = r[%u] ^ 0x%Xu;\n", rt, rs, imm); out += buf; }
        return;
    case 0x0F:  // lui
        if (rt) { std::snprintf(buf, sizeof buf, "  r[%u] = 0x%Xu;\n", rt, w << 16); out += buf; }
        return;
    case 0x20:  // lb
    case 0x21:  // lh
    case 0x23:  // lw
    case 0x24:  // lbu
    case 0x25:  // lhu
    {
        const char *ty = (op == 0x20 || op == 0x24) ? "std::uint8_t" : (op == 0x21 || op == 0x25) ? "std::uint16_t" : "std::uint32_t";
        std::snprintf(buf, sizeof buf, "  { const std::uint32_t p_ = (r[%u] + 0x%Xu) & 0x1FFFFFFFu; if (p_ >= 0x00800000u) [[unlikely]] ", rs, simm_u);
        out += buf;
        emit_bail(out, idx, n);
        if (rt) {
            std::snprintf(buf, sizeof buf, " %s v_; std::memcpy(&v_, ram + (p_ & 0x1FFFFFu), sizeof(%s)); ", ty, ty);
            out += buf;
            if (op == 0x20) std::snprintf(buf, sizeof buf, "r[%u] = static_cast<std::uint32_t>(static_cast<std::int8_t>(v_)); }\n", rt);
            else if (op == 0x21) std::snprintf(buf, sizeof buf, "r[%u] = static_cast<std::uint32_t>(static_cast<std::int16_t>(v_)); }\n", rt);
            else std::snprintf(buf, sizeof buf, "r[%u] = v_; }\n", rt);
            out += buf;
        } else {
            out += " }\n";
        }
        return;
    }
    case 0x22:  // lwl
        std::snprintf(buf, sizeof buf,
                      "  { const std::uint32_t a_ = r[%u] + 0x%Xu, sh_ = (3u - (a_ & 3u)) * 8u, p_ = (a_ & ~3u) & 0x1FFFFFFFu;"
                      " if (p_ >= 0x00800000u) [[unlikely]] ",
                      rs, simm_u);
        out += buf;
        emit_bail(out, idx, n);
        if (rt) {
            std::snprintf(buf, sizeof buf,
                          " std::uint32_t m_; std::memcpy(&m_, ram + (p_ & 0x1FFFFFu), 4);"
                          " r[%u] = (m_ << sh_) | (sh_ ? (r[%u] & ((1u << sh_) - 1u)) : 0u); }\n",
                          rt, rt);
            out += buf;
        } else {
            out += " }\n";
        }
        return;
    case 0x26:  // lwr
        std::snprintf(buf, sizeof buf,
                      "  { const std::uint32_t a_ = r[%u] + 0x%Xu, sh_ = (a_ & 3u) * 8u, p_ = (a_ & ~3u) & 0x1FFFFFFFu;"
                      " if (p_ >= 0x00800000u) [[unlikely]] ",
                      rs, simm_u);
        out += buf;
        emit_bail(out, idx, n);
        if (rt) {
            std::snprintf(buf, sizeof buf,
                          " std::uint32_t m_; std::memcpy(&m_, ram + (p_ & 0x1FFFFFu), 4);"
                          " r[%u] = (m_ >> sh_) | (sh_ ? (r[%u] & ~(0xFFFFFFFFu >> sh_)) : 0u); }\n",
                          rt, rt);
            out += buf;
        } else {
            out += " }\n";
        }
        return;
    case 0x28:  // sb
    case 0x29:  // sh
    case 0x2B:  // sw
    {
        const unsigned sz = op == 0x28 ? 1u : op == 0x29 ? 2u : 4u;
        const char *ty = op == 0x28 ? "std::uint8_t" : op == 0x29 ? "std::uint16_t" : "std::uint32_t";
        std::snprintf(buf, sizeof buf,
                      "  { const std::uint32_t p_ = (r[%u] + 0x%Xu) & 0x1FFFFFFFu;"
                      " if (p_ >= 0x00800000u || watching || ((p_ & 0x1FFFFFu) - 0x%Xu + %uu) < %uu) [[unlikely]] ",
                      rs, simm_u, bp, sz - 1u, bbytes + sz - 1u);
        out += buf;
        emit_bail(out, idx, n);
        std::snprintf(buf, sizeof buf,
                      " const %s v_ = static_cast<%s>(r[%u]); std::memcpy(ram + (p_ & 0x1FFFFFu), &v_, %uu);"
                      " if (code_line_hit(code_lines, p_ & 0x1FFFFFu)%s) [[unlikely]] cur_epoch = ++(*epoch); }\n",
                      ty, ty, rt, sz,
                      sz > 1 ? (sz == 2 ? " || code_line_hit(code_lines, (p_ + 1u) & 0x1FFFFFu)" : " || code_line_hit(code_lines, (p_ + 3u) & 0x1FFFFFu)") : "");
        out += buf;
        return;
    }
    case 0x2A:  // swl
        std::snprintf(buf, sizeof buf,
                      "  { const std::uint32_t a_ = r[%u] + 0x%Xu, sh_ = (3u - (a_ & 3u)) * 8u, p_ = (a_ & ~3u) & 0x1FFFFFFFu;"
                      " if (p_ >= 0x00800000u || watching || ((p_ & 0x1FFFFFu) - 0x%Xu + 3u) < %uu) [[unlikely]] ",
                      rs, simm_u, bp, bbytes + 3u);
        out += buf;
        emit_bail(out, idx, n);
        std::snprintf(buf, sizeof buf,
                      " std::uint32_t m_; std::memcpy(&m_, ram + (p_ & 0x1FFFFFu), 4);"
                      " m_ = (r[%u] >> sh_) | (sh_ ? (m_ & ~(0xFFFFFFFFu >> sh_)) : 0u);"
                      " std::memcpy(ram + (p_ & 0x1FFFFFu), &m_, 4);"
                      " if (code_line_hit(code_lines, p_ & 0x1FFFFFu)) [[unlikely]] cur_epoch = ++(*epoch); }\n",
                      rt);
        out += buf;
        return;
    case 0x2E:  // swr
        std::snprintf(buf, sizeof buf,
                      "  { const std::uint32_t a_ = r[%u] + 0x%Xu, sh_ = (a_ & 3u) * 8u, p_ = (a_ & ~3u) & 0x1FFFFFFFu;"
                      " if (p_ >= 0x00800000u || watching || ((p_ & 0x1FFFFFu) - 0x%Xu + 3u) < %uu) [[unlikely]] ",
                      rs, simm_u, bp, bbytes + 3u);
        out += buf;
        emit_bail(out, idx, n);
        std::snprintf(buf, sizeof buf,
                      " std::uint32_t m_; std::memcpy(&m_, ram + (p_ & 0x1FFFFFu), 4);"
                      " m_ = (r[%u] << sh_) | (sh_ ? (m_ & ((1u << sh_) - 1u)) : 0u);"
                      " std::memcpy(ram + (p_ & 0x1FFFFFu), &m_, 4);"
                      " if (code_line_hit(code_lines, p_ & 0x1FFFFFu)) [[unlikely]] cur_epoch = ++(*epoch); }\n",
                      rt);
        out += buf;
        return;
    case 0x2F:  // cache -> nop
        return;
    default:
        return;
    }
}

bool is_branch_or_jump(std::uint32_t w) {
    const std::uint32_t op = w >> 26;
    if (op == 0x00) {
        const std::uint32_t fn = w & 63u;
        return fn == 0x08 || fn == 0x09;  // jr, jalr
    }
    return op >= 0x01 && op <= 0x07;  // regimm, j, jal, beq, bne, blez, bgtz
}

std::string generate_cluster_cpp(const std::vector<BlockInput> &batch, std::uint64_t stamp) {
    // Map physical offset -> block index for direct internal chaining within this cluster.
    // If two blocks share the same p (e.g., code modified between submissions), skip chaining to that p.
    std::unordered_map<std::uint32_t, int> p_to_idx;
    p_to_idx.reserve(batch.size() * 2);
    for (std::size_t i = 0; i < batch.size(); ++i) {
        auto [it, inserted] = p_to_idx.emplace(batch[i].p, static_cast<int>(i));
        if (!inserted) it->second = -1;
    }

    std::string out;
    out.reserve(batch.size() * 1024 + 4096);
    out += "#include <climits>\n#include <cstdint>\n#include <cstring>\n\n";
    out += "struct NativeCtx {\n"
           "    std::uint32_t *r;\n"
           "    std::uint32_t *hi;\n"
           "    std::uint32_t *lo;\n"
           "    std::uint8_t *ram;\n"
           "    std::uint64_t *code_lines;\n"
           "    std::uint64_t *epoch;\n"
           "    const std::uint32_t *watch_hi;\n"
           "    std::int64_t budget;\n"
           "    std::uint32_t next;\n"
           "    std::uint32_t after;\n"
           "};\n"
           "using NativeFn = int (*)(NativeCtx *);\n"
           "struct ExportEntry {\n"
           "    std::uint32_t p;\n"
           "    std::uint64_t hash;\n"
           "    NativeFn fn;\n"
           "};\n\n"
           "static inline bool code_line_hit(const std::uint64_t *lines, std::uint32_t q) {\n"
           "    return ((lines[q >> 12] >> ((q >> 6) & 63u)) & 1u) != 0;\n"
           "}\n"
           "static inline void mark_code_lines(std::uint64_t *lines, std::uint32_t bp, std::uint32_t n) {\n"
           "    const std::uint32_t end = bp + n * 4u;\n"
           "    for (std::uint32_t q = bp; q < end; q += 4u)\n"
           "        lines[q >> 12] |= std::uint64_t{1} << ((q >> 6) & 63u);\n"
           "}\n"
           "static inline bool check_words(const std::uint8_t *have, const std::uint32_t *want, std::uint32_t n) {\n"
           "    std::uint32_t diff = 0;\n"
           "    for (std::uint32_t i = 0; i < n; ++i) {\n"
           "        std::uint32_t x;\n"
           "        std::memcpy(&x, have + i * 4u, 4);\n"
           "        diff |= x ^ want[i];\n"
           "    }\n"
           "    return diff == 0;\n"
           "}\n\n";

    char buf[1024];
    for (std::size_t i = 0; i < batch.size(); ++i) {
        std::snprintf(buf, sizeof buf, "static const std::uint32_t kWords_%zu[%zu] = {", i, batch[i].words.size());
        out += buf;
        for (std::size_t j = 0; j < batch[i].words.size(); ++j) {
            if (j) out += ',';
            emit_u32(out, batch[i].words[j]);
        }
        out += "};\n";
    }
    std::snprintf(buf, sizeof buf, "static std::uint64_t g_valid_epoch[%zu] = {};\n\n", batch.size());
    out += buf;

    out += "static int run_cluster(NativeCtx *__restrict ctx, std::uint32_t start_id) {\n"
           "    std::uint32_t *__restrict r = ctx->r;\n"
           "    std::uint32_t *__restrict hi = ctx->hi;\n"
           "    std::uint32_t *__restrict lo = ctx->lo;\n"
           "    std::uint8_t *__restrict ram = ctx->ram;\n"
           "    std::uint64_t *__restrict code_lines = ctx->code_lines;\n"
           "    std::uint64_t *__restrict epoch = ctx->epoch;\n"
           "    const bool watching = (*ctx->watch_hi != 0);\n"
           "    std::int64_t budget = ctx->budget;\n"
           "    std::uint32_t base = ctx->next;\n"
           "    std::uint64_t cur_epoch = *epoch;\n"
           "    std::uint32_t bnext = 0;\n"
           "    switch (start_id) {\n";
    for (std::size_t i = 0; i < batch.size(); ++i) {
        std::snprintf(buf, sizeof buf, "    case %zuu: goto E_%zu;\n", i, i);
        out += buf;
    }
    out += "    default: return 0;\n    }\n";

    for (std::size_t i = 0; i < batch.size(); ++i) {
        const auto &b = batch[i];
        const auto n = static_cast<std::uint32_t>(b.words.size());
        // V_i: internal transition target — validates budget and RAM words if epoch moved.
        std::snprintf(buf, sizeof buf,
                      "V_%zu:\n"
                      "  if (budget < %u) { ctx->budget = budget; ctx->next = base; ctx->after = base + 4u; return 0; }\n"
                      "  if (g_valid_epoch[%zu] != cur_epoch) [[unlikely]] {\n"
                      "    if (!check_words(ram + 0x%Xu, kWords_%zu, %uu)) { ctx->budget = budget; ctx->next = base; ctx->after = base + 4u; return 0; }\n"
                      "    mark_code_lines(code_lines, 0x%Xu, %uu);\n"
                      "    g_valid_epoch[%zu] = cur_epoch;\n"
                      "  }\n"
                      "  goto L_%zu;\n"
                      "E_%zu:\n"
                      "  g_valid_epoch[%zu] = cur_epoch;\n"
                      "L_%zu:\n"
                      "  budget -= %u;\n"
                      "  bnext = base + %uu;\n",
                      i, n, i, b.p, i, n, b.p, n, i, i, i, i, i, n, n * 4u);
        out += buf;

        for (std::uint32_t idx = 0; idx < n; ++idx) emit_insn(out, b.words[idx], idx, n, b.p);

        // Chain directly to successor blocks inside the same cluster when statically known.
        const auto lookup_target = [&](std::uint32_t tp) -> int {
            const auto it = p_to_idx.find(tp);
            return it == p_to_idx.end() ? -1 : it->second;
        };

        if (n >= 2 && is_branch_or_jump(b.words[n - 2])) {
            const std::uint32_t bw = b.words[n - 2];
            const std::uint32_t bop = bw >> 26;
            if (bop == 0x02 || bop == 0x03) {  // j, jal
                const std::uint32_t tp = ((bw & 0x03FFFFFFu) << 2) & (kRamSize - 1u);
                const int jt = lookup_target(tp);
                if (jt >= 0) {
                    std::snprintf(buf, sizeof buf, "  if ((bnext & 0x1FFFFFFFu) < 0x00800000u) [[likely]] { base = bnext; goto V_%d; }\n", jt);
                    out += buf;
                }
            } else if (bop == 0x01 || (bop >= 0x04 && bop <= 0x07)) {  // conditional branch
                const std::uint32_t taken_off = (n - 2u) * 4u + 4u + (static_cast<std::uint32_t>(simm(bw)) << 2);
                const std::uint32_t tp = (b.p + taken_off) & (kRamSize - 1u);
                const std::uint32_t fp = (b.p + n * 4u) & (kRamSize - 1u);
                const int jt = lookup_target(tp);
                const int jf = lookup_target(fp);
                if (jt >= 0) {
                    std::snprintf(buf, sizeof buf,
                                  "  if (bnext == base + 0x%Xu && (bnext & 0x1FFFFFFFu) < 0x00800000u) { base = bnext; goto V_%d; }\n",
                                  taken_off, jt);
                    out += buf;
                }
                if (jf >= 0 && (jt < 0 || fp != tp)) {
                    std::snprintf(buf, sizeof buf,
                                  "  if (bnext == base + %uu && (bnext & 0x1FFFFFFFu) < 0x00800000u) { base = bnext; goto V_%d; }\n",
                                  n * 4u, jf);
                    out += buf;
                }
            }
        } else {
            // Straight-line block: falls through to base + n * 4
            const std::uint32_t fp = (b.p + n * 4u) & (kRamSize - 1u);
            const int jf = lookup_target(fp);
            if (jf >= 0) {
                std::snprintf(buf, sizeof buf, "  if ((bnext & 0x1FFFFFFFu) < 0x00800000u) [[likely]] { base = bnext; goto V_%d; }\n", jf);
                out += buf;
            }
        }
        out += "  ctx->budget = budget; ctx->next = bnext; ctx->after = bnext + 4u; return 0;\n";
    }
    out += "}\n\n";

    for (std::size_t i = 0; i < batch.size(); ++i) {
        std::snprintf(buf, sizeof buf, "static int fn_%zu(NativeCtx *ctx) { return run_cluster(ctx, %zuu); }\n", i, i);
        out += buf;
    }
    out += "\nstatic const ExportEntry kTable[] = {\n";
    for (std::size_t i = 0; i < batch.size(); ++i) {
        std::snprintf(buf, sizeof buf, "    {0x%Xu, 0x%llXull, &fn_%zu},\n",
                      batch[i].p, static_cast<unsigned long long>(batch[i].hash), i);
        out += buf;
    }
    out += "};\n\n";

#ifdef _WIN32
    const char *exp = "extern \"C\" __declspec(dllexport)";
#else
    const char *exp = "extern \"C\" __attribute__((visibility(\"default\")))";
#endif
    std::snprintf(buf, sizeof buf,
                  "%s std::uint64_t ps2_iop_live_stamp() { return 0x%llXull; }\n"
                  "%s const ExportEntry *ps2_iop_live_init(std::uint32_t *count) { *count = %zuu; return kTable; }\n",
                  exp, static_cast<unsigned long long>(stamp), exp, batch.size());
    out += buf;
    return out;
}

// ---------------------------------------------------------------------------------------------------------------- loading & building

bool load_library(const fs::path &path, std::uint64_t expected_stamp, std::vector<CompiledBlock> &out_list) {
    void *library = lb::open_library(path);
    if (!library) return false;
    using StampFn = std::uint64_t (*)();
    using InitFn = const ExportEntry *(*)(std::uint32_t *);
    const auto stamp = reinterpret_cast<StampFn>(lb::find_symbol(library, "ps2_iop_live_stamp"));
    const auto init = reinterpret_cast<InitFn>(lb::find_symbol(library, "ps2_iop_live_init"));
    if (!stamp || !init || stamp() != expected_stamp) return false;
    std::uint32_t n = 0;
    const ExportEntry *table = init(&n);
    for (std::uint32_t i = 0; i < n; ++i) {
        if (!table[i].fn) continue;
        out_list.push_back(CompiledBlock{table[i].p, table[i].hash, table[i].fn});
    }
    return true;
}

bool build_batch(const std::vector<BlockInput> &batch, const fs::path &cache_dir, const fs::path &compiler,
                 const std::vector<std::string> &flags, std::uint64_t stamp, bool below_normal, bool keep_work,
                 const std::atomic<bool> *cancel, std::vector<CompiledBlock> &loaded_out, lb::Timing &timing) {
    std::uint64_t bh = 0xCBF29CE484222325ull;
    for (const BlockInput &b : batch) bh = lb::fnv(bh, &b.hash, sizeof b.hash);
    const std::string id = lb::hex(stamp >> 32, 8) + "-" + lb::hex(bh, 16);
    const fs::path final_lib = cache_dir / (id + lb::kLibraryExtension);

    std::error_code error;
    fs::create_directories(cache_dir, error);
    if (lb::is_file(final_lib)) {
        return load_library(final_lib, stamp, loaded_out);
    }

    const fs::path work = cache_dir / lb::work_name(id);
    fs::create_directories(work, error);
    const fs::path src = work / "cluster.cpp";
    auto t0 = Clock::now();
    const std::string code = generate_cluster_cpp(batch, stamp);
    {
        std::ofstream f(src, std::ios::binary | std::ios::trunc);
        f.write(code.data(), static_cast<std::streamsize>(code.size()));
        if (!f) {
            if (!keep_work) fs::remove_all(work, error);
            return false;
        }
    }
    timing.generate = lb::seconds_since(t0);

    const fs::path tmp_lib = work / ("out" + std::string(lb::kLibraryExtension));
    lb::Job job;
    job.sources = {src};
    job.include_dir = work;
    job.work = work;
    job.library = tmp_lib;
    job.compiler = compiler;
    job.flags = flags;
    job.jobs = 1;
    job.below_normal = below_normal;
    job.starve = false;  // the game never waits for these: they stay below normal however long that takes
    job.cancel = cancel;
    job.say = [cancel](const std::string &msg) {
        if (cancel && cancel->load(std::memory_order_acquire)) return;
        say("%s", msg.c_str());
    };
    if (!lb::compile_and_link(job, timing)) {
        if (!keep_work) fs::remove_all(work, error);
        return false;
    }
    fs::rename(tmp_lib, final_lib, error);
    if (error) {
        fs::copy_file(tmp_lib, final_lib, fs::copy_options::overwrite_existing, error);
    }
    if (!keep_work) fs::remove_all(work, error);
    return load_library(final_lib, stamp, loaded_out);
}

void worker_loop() {
    for (;;) {
        std::vector<BlockInput> batch;
        {
            std::unique_lock lock(g->mutex);
            g->wake.wait(lock, [] { return g->stopping || !g->pending.empty(); });
            if (g->stopping) return;
            // The blocks of a sound driver's loop cross the threshold close together and belong into one library, where they jump
            // straight to each other.
            if (g->delay_ms > 0) {
                g->wake.wait_for(lock, std::chrono::milliseconds(g->delay_ms), [] { return g->stopping || g->pending.size() >= g->chunk; });
                if (g->stopping) return;
                // A few latecomers are not worth a start of the compiler yet: they wait ten times as long for more.
                if (g->pending.size() < kFew)
                    g->wake.wait_for(lock, std::chrono::milliseconds(g->delay_ms) * 9, [] { return g->stopping || g->pending.size() >= kFew; });
                if (g->stopping) return;
            }
            const std::size_t n = std::min(g->pending.size(), g->chunk);
            batch.assign(std::make_move_iterator(g->pending.begin()), std::make_move_iterator(g->pending.begin() + static_cast<std::ptrdiff_t>(n)));
            g->pending.erase(g->pending.begin(), g->pending.begin() + static_cast<std::ptrdiff_t>(n));
            g->working = true;
        }

        std::vector<CompiledBlock> built;
        lb::Timing timing;
        if (build_batch(batch, g->cache, g->compiler, g->flags, g->stamp, true, g->keep_work, &g->cancel, built, timing)) {
            {
                std::lock_guard lock(g->mutex);
                for (const CompiledBlock &cb : built) {
                    g->seen.insert(cb.hash);
                    g->done.push_back(cb);
                }
                if (!built.empty()) g_ready.store(true, std::memory_order_release);
            }
            ++g->libraries;
            g->compiler_seconds += timing.generate + timing.compile + timing.link;
            g->compiler_cpu += timing.cpu;
            say("compiled %zu hot IOP blocks in %.2fs (gen %.2fs, cc %.2fs, ld %.2fs, processor time %.2fs)",
                built.size(), timing.generate + timing.compile + timing.link, timing.generate, timing.compile, timing.link, timing.cpu);
        } else {
            if (++g->failures >= 3) {
                say("stopping IOP live compilation after %d failures", g->failures);
                std::lock_guard lock(g->mutex);
                g->worker = false;
                g->working = false;
                return;
            }
        }
        g->working = false;
    }
}

void stop_worker() {
    if (!g) return;
    g->cancel.store(true, std::memory_order_release);
    lb::stop_all();
    std::lock_guard lock(g->mutex);
    g->stopping = true;
    g->wake.notify_all();
}

// PS2_IOP_LIVE_STATS=1: said once, when the run ends
void print_stats() {
    say("%llu instructions ran as native code; %d libraries made in %.1f s (%.1f s of processor time), %zu blocks known",
        static_cast<unsigned long long>(g_native_run), g->libraries, g->compiler_seconds, g->compiler_cpu, g->seen.size());
}

// os::at_run_end: true once the worker makes no library any more. One that only waits for blocks uses nothing that goes with the process.
bool stop_at_run_end() {
    if (!g->end_asked) {
        stop_worker();
        if (g->stats) print_stats();
    }
    g->end_asked = true;
    return !g->working.load();
}

}  // namespace

std::uint64_t block_hash(std::uint32_t p, const std::uint32_t *words, std::uint16_t n) {
    std::uint64_t h = 0xCBF29CE484222325ull;
    h = lb::fnv(h, &p, sizeof p);
    h = lb::fnv(h, &n, sizeof n);
    h = lb::fnv(h, words, static_cast<std::size_t>(n) * 4u);
    return h;
}

void start(const std::string &cache) {
    if (g || cache.empty()) return;
    g = new State;
    g->cache = ps2::os::path(cache);
    g->flags = compile_flags();
    g->keep_work = !ps2::os::env("PS2_IOP_LIVE_KEEP").empty();
    if (const std::string v = ps2::os::env("PS2_IOP_LIVE_HOT"); !v.empty())
        g->hot = std::clamp<std::uint32_t>(static_cast<std::uint32_t>(std::strtoul(v.c_str(), nullptr, 10)), 1u, 1000000u);
    if (const std::string v = ps2::os::env("PS2_IOP_LIVE_DELAY_MS"); !v.empty())
        g->delay_ms = std::clamp<int>(std::atoi(v.c_str()), 0, 600000);
    if (const std::string v = ps2::os::env("PS2_IOP_LIVE_CHUNK"); !v.empty())
        g->chunk = std::clamp<std::size_t>(std::strtoul(v.c_str(), nullptr, 10), 1, 2048);
    lb::use_environment();
    g->stamp = make_stamp(g->flags);

    g->stats = !ps2::os::env("PS2_IOP_LIVE_STATS").empty();

    // Load cached cluster libraries from earlier runs and clean up stale versions / unfinished work dirs.
    std::size_t loaded = 0, files = 0;
    std::error_code error;
    if (fs::is_directory(g->cache, error)) {
        const std::string mine = lb::hex(g->stamp >> 32, 8);
        std::vector<fs::path> libraries;
        for (const auto &e : fs::directory_iterator(g->cache, error)) {
            std::string prefix;
            if (e.is_regular_file() && is_cache_library(e.path(), prefix)) {
                if (prefix == mine) libraries.push_back(e.path());
                else fs::remove(e.path(), error);
            } else if (e.is_directory() && lb::left_over(e.path())) {
                fs::remove_all(e.path(), error);
            }
        }
        std::sort(libraries.begin(), libraries.end());
        lb::open_ahead(libraries);
        for (const fs::path &p : libraries) {
            std::vector<CompiledBlock> entries;
            if (load_library(p, g->stamp, entries)) {
                std::lock_guard lock(g->mutex);
                for (const CompiledBlock &cb : entries) {
                    g->seen.insert(cb.hash);
                    g->done.push_back(cb);
                }
                loaded += entries.size();
                ++files;
            } else {
                fs::remove(p, error);
            }
        }
        if (loaded) g_ready.store(true, std::memory_order_release);
    }
    if (files) say("loaded %zu compiled IOP blocks from %zu files in %s", loaded, files, cache.c_str());

    g->compiler = lb::find_compiler();
    if (g->compiler.empty()) {
        g->active = loaded > 0;
        if (!g->active) say("no C++ compiler found: hot IOP blocks stay in the interpreter");
        return;
    }
    g->worker = true;
    g->active = true;
    say("compiling hot IOP blocks with %s, into %s", ps2::os::utf8(g->compiler).c_str(), cache.c_str());
    ps2::os::at_exit(stop_worker);
    ps2::os::at_run_end(stop_at_run_end);
    std::thread([] { worker_loop(); }).detach();
}

bool active() { return g && g->active; }

std::uint32_t hot_threshold() { return g ? g->hot : 100u; }

void note_hot(std::uint32_t p, std::uint64_t hash, const std::uint32_t *words, std::uint16_t n) {
    if (!g || !g->worker || n == 0) return;
    std::lock_guard lock(g->mutex);
    if (!g->worker || g->stopping) return;
    if (!g->seen.insert(hash).second) return;
    BlockInput in;
    in.p = p;
    in.hash = hash;
    in.words.assign(words, words + n);
    g->pending.push_back(std::move(in));
    g->wake.notify_one();
}

std::vector<CompiledBlock> take() {
    if (!g) return {};
    std::lock_guard lock(g->mutex);
    g_ready.store(false, std::memory_order_release);
    std::vector<CompiledBlock> out;
    out.swap(g->done);
    return out;
}

std::vector<CompiledBlock> compile_now(const std::vector<BlockInput> &blocks, const std::string &work_dir) {
    if (blocks.empty() || work_dir.empty()) return {};
    const fs::path compiler = lb::find_compiler();
    if (compiler.empty()) return {};
    const std::vector<std::string> flags = compile_flags();
    const std::uint64_t stamp = make_stamp(flags);
    std::vector<CompiledBlock> out;
    lb::Timing timing;
    if (!build_batch(blocks, ps2::os::path(work_dir), compiler, flags, stamp, false, false, nullptr, out, timing)) return {};
    if (!g) g = new State;
    {
        std::lock_guard lock(g->mutex);
        for (const CompiledBlock &cb : out) {
            g->seen.insert(cb.hash);
            g->done.push_back(cb);
        }
        if (!out.empty()) g_ready.store(true, std::memory_order_release);
    }
    return out;
}

}  // namespace ps2::iop::live

#endif

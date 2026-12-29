// A piece of loaded code has to go exactly the same way whether it is interpreted, runs in tier 1 or was translated during play, and however
// two translations of it came about. Plain instructions are added up and charged in blocks, and where a block begins
// depends on words of memory that change, so hardware must never see how much is charged. This runs the same made-up code in the interpreter,
// in tier 1 and as a library the live translator made, and compares every value it reads: the cycle counter (COP0 Count), a timer with every
// kind of load, what a timer does that every kind of store started, the vector unit's status. A made-up piece of hardware also wants attention
// every few cycles, and the places where the code lets it in (the scheduling points) have to be the same ones.
//
// All of it stands in memory twice, and other words that look like addresses point into the two copies, so the live translator makes two
// different translations of the same code. These are compared with each other too.
//
// First named shapes, one for each kind of place that could be taken for the start of a block or for a scheduling point by only one of them,
// then random functions with all of them mixed. Every difference is a failure.
// No game. Needs a C++ compiler on the PATH: ninja ps2eetiercyclestest, then run it without arguments, or with [--quick] [functions] [seed].
// --quick has the live translator compile without optimisation, as it does first during play.
#include "dispatch_cache.hpp"
#include "ee_tier1.hpp"
#include "hw.hpp"
#include "interp.hpp"
#include "ps2/ee_live.hpp"
#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/os.hpp"
#include "ps2/system.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <random>
#include <string>
#include <tuple>
#include <vector>

namespace fs = std::filesystem;

namespace {

using Word = std::uint32_t;

constexpr Word kProgram = 0x00100000, kProgramSize = 0x4000, kPointers = kProgram + 0x800;   // the program's own file, and words of memory outside the image
constexpr Word kBases[2] = {0x00200000, 0x00300000}, kSize = 0x28000;   // the loaded code: ten 16 KiB units, twice, with empty memory between
constexpr Word kBelow = 0x00180000;                                    // another piece of loaded code, away from both
constexpr Word kTrace = 0x00400000;                                    // where the code writes what it read
constexpr Word kCount = 0x10000000, kMode = 0x10000010, kComp = 0x10000020;   // timer 0

// ---- instructions
constexpr Word kNop = 0, kJrRa = 0x03E00008, kInvalid = 0x4C000000;
constexpr int kZero = 0, kV0 = 2, kV1 = 3, kA0 = 4, kA1 = 5, kT0 = 8, kT1 = 9, kT7 = 15, kS0 = 16, kS1 = 17, kT8 = 24, kSp = 29, kRa = 31;
constexpr Word itype(Word op, int rs, int rt, Word imm) { return op << 26 | static_cast<Word>(rs) << 21 | static_cast<Word>(rt) << 16 | (imm & 0xFFFFu); }
constexpr Word addiu(int rt, int rs, int imm) { return itype(9, rs, rt, static_cast<Word>(imm)); }
constexpr Word andi(int rt, int rs, Word imm) { return itype(12, rs, rt, imm); }
constexpr Word srl(int rd, int rt, Word sa) { return static_cast<Word>(rt) << 16 | static_cast<Word>(rd) << 11 | sa << 6 | 2u; }
constexpr Word sll(int rd, int rt, Word sa) { return static_cast<Word>(rt) << 16 | static_cast<Word>(rd) << 11 | sa << 6; }
constexpr Word mfc0_count(int rt) { return 0x40000000u | static_cast<Word>(rt) << 16 | 9u << 11; }
constexpr Word jtype(Word op, Word target) { return op << 26 | ((target >> 2) & 0x3FFFFFFu); }
constexpr Word kBeq = 4, kBne = 5, kBeql = 20, kBnel = 21, kLw = 35, kSw = 43;
constexpr Word kEi = 0x42000038, kDi = 0x42000039, kSyscall = 0x0000000C, kVcallms = 0x4A000038;   // vcallms 0
constexpr Word cop2(Word rs, int rt, int rd, Word interlock = 0) { return 0x48000000u | rs << 21 | static_cast<Word>(rt) << 16 | static_cast<Word>(rd) << 11 | interlock; }
constexpr Word qmfc2(int rt, int fs, Word interlock = 0) { return cop2(1, rt, fs, interlock); }
constexpr Word cfc2(int rt, int fs) { return cop2(2, rt, fs); }
constexpr Word qmtc2(int rt, int fs, Word interlock = 0) { return cop2(5, rt, fs, interlock); }
constexpr Word ctc2(int rt, int fs) { return cop2(6, rt, fs); }

struct Case {
    std::string name;
    Word entry;
    Word a0, a1;
    int every = 0;   // cycles between two events; 0: none
};

// One of the two copies
struct Asm {
    Word base, at;
    unsigned copy;
    std::vector<Word> image = std::vector<Word>(kSize / 4);
    std::vector<Word> guesses;                 // words that stand somewhere in memory while the code is translated
    std::vector<std::pair<Word, int>> holes;   // code that is not there yet while the rest is translated
    explicit Asm(unsigned n) : base(kBases[n]), at(kBases[n]), copy(n) {}
    Word &operator[](Word a) { return image[(a - base) / 4]; }
    void guess(Word address) { guesses.push_back(address); }
    void guess() {   // only for the first copy something points here
        if (!copy) guess(at);
    }
    void put(Word w) {
        (*this)[at] = w;
        at += 4;
    }
    void fill(int n) {
        while (n-- > 0) put(addiu(kT8, kT8, 1));
    }
    void keep() {   // t1 goes to the trace
        put(itype(kSw, kS0, kT1, 0));
        put(addiu(kS0, kS0, 4));
    }
    void read() {   // the time
        put(mfc0_count(kT1));
        keep();
    }
    void io() { put(itype(15, 0, kT7, kCount >> 16)); }   // lui t7
    void timer(Word op, Word offset) { put(itype(op, kT7, kT1, offset)); }
    void branch(Word op, int rs, int rt, Word target) { put(itype(op, rs, rt, (target - at - 4) >> 2)); }
    void fix(Word where, Word target) { (*this)[where] |= ((target - where - 4) >> 2) & 0xFFFFu; }
    void ret() {
        put(kJrRa);
        put(kNop);
    }
    void back_through_register(int count, Word target) {   // jr to the target while count is not zero
        put(itype(kBeq, count, kZero, 5));
        put(kNop);
        put(itype(15, 0, kV0, target >> 16));
        put(itype(13, kV0, kV0, target));   // ori
        put(static_cast<Word>(kV0) << 21 | 8u);
        put(kNop);
    }
    void table_jump(Word table) {   // jr to table[a1]
        put(sll(kV0, kA1, 2));
        put(itype(15, 0, kV1, (table + 0x8000u) >> 16));
        put(addiu(kV1, kV1, static_cast<std::int16_t>(table & 0xFFFFu)));
        put(0x00000021u | static_cast<Word>(kV0) << 21 | static_cast<Word>(kV1) << 16 | static_cast<Word>(kV0) << 11);   // addu v0, v0, v1
        put(itype(35, kV0, kV0, 0));   // lw v0, 0(v0)
        put(0x00000008u | static_cast<Word>(kV0) << 21);   // jr v0
        put(kNop);
    }
};

void poke(Word at, Word v) { std::memcpy(ps2::g_ram + at, &v, 4); }
Word peek(Word at) {
    Word v;
    std::memcpy(&v, ps2::g_ram + at, 4);
    return v;
}

struct Outcome {
    std::vector<Word> values;                      // what the code read, in order
    std::vector<std::pair<Word, Word>> events;     // when an event was let in, and where the code goes on after it (0: the main loop)
    std::uint64_t timer = 0;                       // when timer 0 is due after it
    std::int32_t cost = 0;                         // of the whole function
    bool clean = false;
    bool operator==(const Outcome &) const = default;
};

// The made-up hardware: an event every few cycles, which is let in at the next scheduling point.
constexpr int kEvent = ps2::hw::kEventCount;
std::vector<std::pair<Word, Word>> g_seen;
std::uint64_t g_start = 0, g_due = 0;
int g_every = 0;
Word g_base = 0;   // of the copy that runs: addresses in it are kept without
Word plain(Word pc) { return pc - g_base < kSize ? pc - g_base : pc; }
void event() {
    if (g_seen.size() < 64) g_seen.emplace_back(static_cast<Word>(ps2::now() - g_start), plain(ps2::g_cpu.resume_pc));
    g_due += static_cast<std::uint64_t>(g_every);
    while (g_due <= ps2::now()) g_due += static_cast<std::uint64_t>(g_every);
    ps2::schedule(kEvent, g_due, event);
}

Outcome run(const Case &k, Word base, bool interpreted) {
    ps2::Cpu &c = ps2::g_cpu;
    g_base = base;
    for (auto &r : c.r) r = {};
    c.pc = k.entry;
    ps2::set32(c.r[kA0], k.a0);
    ps2::set32(c.r[kA1], k.a1);
    ps2::set32(c.r[kS0], kTrace);
    ps2::set32(c.r[kSp], 0x00500000);
    ps2::set32(c.r[kRa], ps2::kHandlerReturn);
    ps2::set_budget(c, 1);
    g_start = ps2::now();
    c.cop0[9] = 0u - static_cast<Word>(g_start);   // Count is 0 now
    c.cop0[12] = 0;
    ps2::st32(kMode, 0xC80);   // timer 0 counts every second cycle from now on; its flags are cleared
    ps2::st32(kComp, k.every ? 30 : 0);
    ps2::st32(kCount, 0);
    g_seen.clear();
    g_every = k.every;
    if (k.every) ps2::schedule(kEvent, g_due = g_start + static_cast<std::uint64_t>(k.every), event);
    ps2::set_budget(c, k.every ? k.every : 100000);
    // As the main loop does it (system.cpp, step)
    for (int turns = 0; c.pc != ps2::kHandlerReturn && turns < 10000 && !ps2::halted(); ++turns) {
        c.pc &= ~ps2::kUnwind;
        if (c.budget <= 0) ps2::preempt(c);
        if (interpreted) ps2::interpret_from(c, c.pc, 0);
        else ps2::dispatch(c, 0, 0);
    }
    Outcome o;
    o.timer = ps2::scheduled_at(ps2::hw::kEventTimer0) - g_start;
    ps2::schedule(kEvent, UINT64_MAX, [] {});
    ps2::schedule(ps2::hw::kEventTimer0, UINT64_MAX, [] {});
    o.clean = c.pc == ps2::kHandlerReturn;
    o.cost = static_cast<std::int32_t>(ps2::now() - g_start);
    o.events = g_seen;
    for (Word at = kTrace; at < c.r[kS0].w[0] && o.values.size() < 256; at += 4) o.values.push_back(peek(at));
    return o;
}

std::string text(const Outcome &o) {
    std::string s;
    for (const Word t : o.values) s += (s.empty() ? "" : " ") + std::to_string(t);
    for (const auto &[t, pc] : o.events) {
        char line[40];
        std::snprintf(line, sizeof line, " [event %u -> %X]", t, pc);
        s += line;
    }
    return s + " (all " + std::to_string(o.cost) + ", timer due " + std::to_string(o.timer) + ")" + (o.clean ? "" : " NOT RETURNED");
}

// ---- the shapes: the functions to run
std::vector<Case> shapes(Asm &a) {
    std::vector<Case> k;
    const Word kBase = a.base;
    const auto begin = [&](Word at) { a.at = at; return at; };

    {   // both know it: the target of a branch inside the unit
        const Word f = begin(kBase + 0x100);
        const Word b = a.at;
        a.branch(kBne, kA0, kZero, b);
        a.put(kNop);
        a.fill(3);
        const Word t = a.at;
        a[b] = itype(kBne, kA0, kZero, 0);
        a.fix(b, t);
        a.read();
        a.ret();
        k.push_back({"a branch target, reached from above", f, 0, 0});
        k.push_back({"a branch target, reached by the branch", f, 1, 0});
    }
    {   // the cases of a switch that run into each other: no branch goes to them, only the table
        const Word table = kBase + 0x80;
        const Word f = begin(kBase + 0x200);
        a.put(itype(11, kA1, kV0, 3));   // sltiu v0, a1, 3
        const Word b = a.at;
        a.put(itype(kBeq, kV0, kZero, 0));
        a.put(kNop);
        a.table_jump(table);
        for (int n = 0; n < 3; ++n) {
            a[table + 4 * n] = a.at;
            a.fill(2);
            a.read();
        }
        a.fix(b, a.at);
        a.ret();
        for (Word n = 0; n < 4; ++n) k.push_back({"a switch, entered at case " + std::to_string(n), f, 0, n});
    }
    {   // a word somewhere in memory that is an address in the middle of straight code (a number that looks like one is enough)
        const Word f = begin(kBase + 0x300);
        a.fill(5);
        a.guess();
        a.read();
        a.fill(2);
        a.read();
        a.ret();
        k.push_back({"a pointer in memory into straight code", f, 0, 0});
    }
    {   // the same with the word inside the image
        const Word f = begin(kBase + 0x400);
        a.fill(5);
        a[kBase + 0xA0] = a.at;
        a.read();
        a.ret();
        k.push_back({"a pointer in the image into straight code", f, 0, 0});
    }
    {   // a function that runs into the next one, which is called from more than 32 KiB away
        const Word f = begin(kBase + 0x500);
        a.fill(4);
        const Word g = a.at;
        a.read();
        a.ret();
        begin(kBase + 0x14100);
        a.put(addiu(29, 29, -16));
        a.put(itype(43, 29, 31, 0));
        a.put(jtype(3, g));
        a.put(kNop);
        a.put(itype(35, 29, 31, 0));
        a.put(kJrRa);
        a.put(addiu(29, 29, 16));
        k.push_back({"code that runs into a function called from far away", f, 0, 0});
    }
    {   // a target in another unit, near enough for the interpreter's look around
        const Word f = begin(kBase + 0x4100);
        a.fill(4);
        const Word g = a.at;
        a.read();
        a.ret();
        begin(kBase + 0x600);
        a.fill(1);
        a.put(jtype(2, g));
        a.put(kNop);
        k.push_back({"code that runs into the target of a jump in the next unit", f, 0, 0});
        k.push_back({"the jump from the next unit", kBase + 0x600, 0, 0});
    }
    {   // data that looks like a branch into straight code; the word before it keeps it from being taken for a function
        const Word f = begin(kBase + 0x700);
        a.fill(3);
        const Word t = a.at;
        a.read();
        a.ret();
        a.put(kInvalid);
        a.branch(kBeq, kA0, kA1, t);
        a.put(kInvalid);
        k.push_back({"data that looks like a branch into straight code", f, 0, 0});
    }
    {   // a delay slot that is a jump target too: the instruction after it starts a block in the translation
        const Word f = begin(kBase + 0x800);
        const Word b = a.at;
        a.put(itype(kBne, kA0, kZero, 0));
        a.put(kNop);
        const Word p = a.at;
        a.put(itype(kBne, kA1, kZero, 0));
        a.fix(b, a.at);
        a.fill(1);   // the slot
        a.read();
        a.fix(p, a.at);
        a.fill(2);
        a.read();
        a.ret();
        k.push_back({"a delay slot that is a target, entered there", f, 1, 0});
        k.push_back({"a delay slot that is a target, from above", f, 0, 0});
        k.push_back({"a delay slot that is a target, branch taken", f, 0, 1});
    }
    {   // straight code over the edge of a unit
        const Word f = begin(kBase + 0x7FF0);
        a.fill(4);
        a.read();
        a.ret();
        k.push_back({"straight code over the edge of a unit", f, 0, 0});
    }
    {   // a branch in the last word of a unit, its slot in the next one
        const Word f = begin(kBase + 0xBFF4);
        a.fill(2);
        a.put(itype(kBne, kA0, kZero, 4));
        a.fill(1);
        a.read();
        a.fill(1);
        a.read();
        a.ret();
        k.push_back({"a branch at the edge of a unit, not taken", f, 0, 0});
        k.push_back({"a branch at the edge of a unit, taken", f, 1, 0});
    }
    {   // a loop that goes back through a register
        const Word f = begin(kBase + 0x900);
        const Word l = a.at;
        a.fill(3);
        a.put(addiu(kA1, kA1, -1));
        a.back_through_register(kA1, l);
        a.read();
        a.ret();
        k.push_back({"a loop that goes back through a register", f, 0, 6, 25});
    }
    {   // a jump back out of the loaded code, into another piece of it further down in memory
        const Word f = begin(kBase + 0xA00);
        a.fill(5);
        a.put(jtype(2, kBelow));
        a.put(kNop);
        k.push_back({"a jump back to another piece of loaded code", f, 0, 0, 3});
    }
    {   // the same as a branch inside the loaded code: both let events in there
        const Word f = begin(kBase + 0xB00);
        const Word l = a.at;
        a.fill(3);
        a.put(addiu(kA1, kA1, -1));
        a.branch(kBne, kA1, kZero, l);
        a.put(kNop);
        a.read();
        a.ret();
        k.push_back({"a loop with a branch", f, 0, 6, 11});
    }
    {   // a system call after which the translation looks at its words again (FlushCache), then a read in the same block
        const Word f = begin(kBase + 0xC00);
        a.put(addiu(kV1, kZero, 0x64));
        a.put(addiu(kA0, kZero, 2));
        a.put(kSyscall);
        a.fill(2);
        a.read();
        a.ret();
        k.push_back({"a read after FlushCache in the same block", f, 0, 0});
    }
    // From here on every function has a place that something in memory points at in one copy only
    begin(kBase + 0x1000);
    const auto wide = [&](Word op, Word offset) {   // a load, and what it got into t1
        const int f = 1, vf = 1;
        a.put(addiu(kT1, kZero, 0));
        if (op == 49 || op == 54) a.put(itype(op, kT7, f, offset));
        else a.timer(op, offset);
        if (op == 49) a.put(0x44000000u | kT1 << 16 | static_cast<Word>(f) << 11);   // mfc1 t1, f1
        if (op == 54) a.put(qmfc2(kT1, vf));
        a.keep();
    };
    for (const auto &[name, op, offset] : std::vector<std::tuple<const char *, Word, Word>>{
             {"lb", 32, 0}, {"lb, second byte", 32, 1}, {"lh", 33, 0}, {"lwl", 34, 3}, {"lwl, one byte", 34, 0}, {"lw", 35, 0}, {"lbu", 36, 0}, {"lhu", 37, 0},
             {"lwr", 38, 0}, {"lwr, three bytes", 38, 1}, {"lwu", 39, 0}, {"ldl", 26, 7}, {"ldr", 27, 0}, {"ld", 55, 0}, {"lq", 30, 0}, {"lwc1", 49, 0}, {"lqc2", 54, 0}}) {
        const Word f = a.at;
        a.io();
        a.fill(6);
        a.guess();
        a.fill(1);
        wide(op, offset);
        a.fill(3);
        wide(op, offset);
        a.ret();
        k.push_back({std::string("a timer read with ") + name, f, 0, 0});
    }
    for (const auto &[name, op, offset] : std::vector<std::tuple<const char *, Word, Word>>{
             {"sb", 40, 0}, {"sh", 41, 0}, {"swl", 42, 3}, {"sw", 43, 0}, {"sdl", 44, 7}, {"sdr", 45, 0}, {"swr", 46, 0}, {"sd", 63, 0}, {"sq", 31, 0}, {"swc1", 57, 0}, {"sqc2", 62, 0}}) {
        const Word f = a.at;   // the timer starts anew at this store: from then on it says when it was, and so does the time it is due at
        a.io();
        a.put(addiu(kT1, kZero, 0));
        a.put(0x44800000u | kT1 << 16 | 1u << 11);   // mtc1 t1, f1
        a.put(qmtc2(kT1, 1));
        a.fill(4);
        a.guess();
        a.fill(1);
        if (op == 57 || op == 62) a.put(itype(op, kT7, 1, offset));
        else a.timer(op, offset);
        a.fill(5);
        a.read();
        a.timer(kLw, 0);
        a.keep();
        a.ret();
        k.push_back({std::string("a timer started with ") + name, f, 0, 0});
    }
    {   // a store in a delay slot, and one behind a place that is known to both
        const Word f = begin(a.at);
        a.io();
        a.fill(4);
        a.guess();
        a.fill(1);
        a.put(itype(kBne, kA0, kZero, 2));
        a.put(itype(kSw, kT7, kZero, 0));
        a.fill(1);
        a.timer(kLw, 0);
        a.keep();
        a.ret();
        k.push_back({"a timer started in a delay slot, not taken", f, 0, 0});
        k.push_back({"a timer started in a delay slot, taken", f, 1, 0});
    }
    {   // the timer that a store started sets its flag at an exact cycle; a loop waits for it
        const Word f = begin(a.at);
        a.io();
        a.fill(5);
        a.guess();
        a.fill(2);
        a.put(itype(kSw, kT7, kZero, 0));
        const Word l = a.at;
        a.fill(2);
        a.timer(kLw, kMode & 0xFFFFu);
        a.keep();
        a.put(addiu(kA1, kA1, -1));
        a.branch(kBne, kA1, kZero, l);
        a.fill(1);
        a.read();
        a.ret();
        for (const int every : {7, 13, 29}) k.push_back({"a loop that waits for a timer, an event every " + std::to_string(every), f, 0, 16, every});
    }
    {   // interrupts on and off, the vector unit started and looked at, between looks at the clock
        const Word f = begin(a.at);
        a.io();
        a.fill(3);
        a.guess();
        a.fill(2);
        for (const Word w : {kEi, kDi, kVcallms, ctc2(kZero, 1), ctc2(kZero, 16), qmtc2(kZero, 1, 1), 0x40800000u | kZero << 16 | 12u << 11}) {
            a.put(w);
            a.fill(1);
            a.read();
            a.timer(kLw, 0);
            a.keep();
        }
        for (const Word w : {cfc2(kT1, 29), cfc2(kT1, 1), cfc2(kT1, 16), qmfc2(kT1, 1, 1)}) {
            a.fill(1);
            a.put(w);
            a.keep();
            a.read();
        }
        a.put(0x40800000u | kZero << 16 | 9u << 11);   // mtc0 zero, Count
        a.fill(4);
        a.read();
        a.ret();
        k.push_back({"interrupts and the vector unit between looks at the clock", f, 0, 0});
    }
    {   // a jump back to a place in the image where there was no code when it was translated
        const Word hole = begin(a.at);
        a.fill(3);
        a.read();
        a.put(addiu(kA1, kA1, -1));
        const Word out = a.at;
        a.put(itype(kBeq, kA1, kZero, 0));
        a.put(kNop);
        const Word on = a.at;
        a.put(kNop);
        a.put(kNop);
        a.fix(out, a.at);
        a.ret();
        a.holes.emplace_back(hole, static_cast<int>((a.at - hole) / 4));
        a.put(kInvalid);
        const Word f = a.at;
        a.fill(4);
        a.put(jtype(2, hole));
        a.put(kNop);
        a[on] = jtype(2, f);
        for (const int every : {0, 3, 17}) k.push_back({"a jump back to untranslated code, an event every " + std::to_string(every), f, 0, 7, every});
    }
    {   // calls inside each other: where they get too deep the code comes back to the main loop, which lets events in
        const Word f = begin(a.at);
        a.put(addiu(kSp, kSp, -16));
        a.put(itype(kSw, kSp, kRa, 0));
        const Word leaf = a.at;
        a.put(itype(kBeq, kA1, kZero, 0));
        a.put(addiu(kA1, kA1, -1));
        a.put(jtype(3, f));
        a.fill(1);
        a.fix(leaf, a.at);
        a.fill(1);
        a.put(itype(kLw, kSp, kRa, 0));
        a.put(kJrRa);
        a.put(addiu(kSp, kSp, 16));
        const Word g = a.at;
        a.put(addiu(kSp, kSp, -16));
        a.put(itype(kSw, kSp, kRa, 0));
        a.put(jtype(3, f));
        a.fill(1);
        a.read();
        a.put(itype(kLw, kSp, kRa, 0));
        a.put(kJrRa);
        a.put(addiu(kSp, kSp, 16));
        for (const int deep : {1, 2, 3, 5, 8, 12, 13, 14, 15, 16, 17, 18, 40, 100, 187, 188, 189, 190, 191, 192, 193, 194, 195, 400})
            for (const int every : {9, 25})
                k.push_back({"calls, " + std::to_string(deep) + " deep, an event every " + std::to_string(every), g, 0, static_cast<Word>(deep - 1), every});
    }
    if (a.at > kBase + 0x4000) std::abort();
    return k;
}

// ---- random functions: forward branches of every kind, switches, pointers from inside and outside the image, data that looks like code
std::vector<Case> random_functions(int count, unsigned seed, Asm &a) {
    std::mt19937 rng(seed), other(seed * 2 + a.copy);   // the second one says what memory outside points at: not the same for both copies
    const auto pick = [&](int n) { return static_cast<int>(rng() % static_cast<unsigned>(n)); };
    std::vector<Case> k;
    // Something the time matters for: mostly a look at the clock
    const auto look = [&] {
        constexpr Word loads[] = {32, 33, 35, 36, 37, 39, 55, 30}, stores[] = {41, 43, 63, 31};
        switch (pick(12)) {
        case 0: case 1: a.timer(loads[pick(8)], 0); break;
        case 2: a.timer(kLw, kMode & 0xFFFFu); break;
        case 3: a.timer(stores[pick(4)], 0); return;
        case 4: a.put(itype(kSw, kT7, kZero, 0)); return;
        case 5: a.put(cfc2(kT1, pick(2) ? 29 : 1)); break;
        case 6: a.put(pick(2) ? kEi : kVcallms); return;
        default: a.put(mfc0_count(kT1)); break;
        }
        a.keep();
    };
    Word data = a.base + 0x10000;   // the tables
    a.at = a.base + 0x18000;
    for (int n = 0; n < count && a.at < a.base + 0x26C00; ++n) {
        const Word f = a.at;
        a.io();
        a.put(addiu(kS1, kZero, 1 + pick(3)));
        const Word top = a.at;
        const int blocks = 4 + pick(8);
        std::vector<Word> starts, middles;
        std::vector<std::pair<Word, int>> fixes;   // a branch, the block it goes to (or later)
        std::vector<std::pair<Word, int>> tables;  // a table of four words, the block after the jump
        for (int b = 0; b < blocks; ++b) {
            starts.push_back(a.at);
            a.fill(pick(4));
            middles.push_back(a.at);
            if (pick(3)) look();
            a.fill(pick(3));
            const int kind = pick(10);
            if (kind < 5) {
                a.put(srl(kT0, kA0, static_cast<Word>(pick(32))));
                a.put(andi(kT0, kT0, 1));
                constexpr Word ops[] = {kBeq, kBne, kBeql, kBnel};
                fixes.emplace_back(a.at, b + 1);
                a.put(itype(ops[pick(4)], kT0, kZero, 0));
                a.fill(1);
            } else if (kind == 5 && b + 2 < blocks) {
                tables.emplace_back(data, b + 1);
                a.table_jump(data);
                data += 16;
            }
        }
        starts.push_back(a.at);
        middles.push_back(a.at);
        a.read();
        a.put(addiu(kS1, kS1, -1));   // the whole body again, with a branch or through a register
        if (pick(2)) {
            a.branch(kBne, kS1, kZero, top);
            a.put(kNop);
        } else {
            a.back_through_register(kS1, top);
        }
        a.ret();
        const auto somewhere = [&](int from) {
            const int b = from + pick(blocks + 1 - from);
            return pick(3) ? starts[b] : middles[b];
        };
        for (const auto &[at, from] : fixes) a.fix(at, somewhere(from));
        for (const auto &[at, from] : tables)
            for (Word i = 0; i < 4; ++i) a[at + 4 * i] = somewhere(from);
        if (other() % 2) a.guess(middles[other() % static_cast<unsigned>(blocks)]);
        if (!pick(4)) {
            a.put(kInvalid);
            a.branch(kBeq, kA0, kA1, middles[pick(blocks)]);
            a.put(kInvalid);
        }
        for (int i = 0; i < 6; ++i) k.push_back({"random function " + std::to_string(n) + ", way " + std::to_string(i), f, static_cast<Word>(rng()), static_cast<Word>(pick(4)), pick(2) ? 5 + pick(40) : 0});
    }
    return k;
}

int fail(const char *reason) {
    std::fprintf(stderr, "ee tier cycles: FAIL %s\n", reason);
    return 1;
}

}  // namespace

int main(int argc, char **argv) {
    const bool quick = argc > 1 && std::string(argv[1]) == "--quick";
    if (quick) --argc, ++argv;
    const int functions = argc > 1 ? std::atoi(argv[1]) : 60;
    const unsigned seed = argc > 2 ? static_cast<unsigned>(std::atoi(argv[2])) : 51u;
    const auto stamp = static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count());
    const fs::path cache = fs::temp_directory_path() / ("ps2-ee-tier-cycles-" + std::to_string(stamp));
    std::error_code ec;
    ps2::os::set_env("PS2_EE_LIVE_QUICK", "off");   // one build for each translation
    ps2::os::set_env("PS2_EE_INTERP", "1");         // a call from interpreted code to code nothing was translated of goes on interpreted, as during play
    if (quick) ps2::os::set_env("PS2_EE_LIVE_OPT", "-O0");

    // The program's own file: nothing but a return
    std::vector<std::uint8_t> elf(0x1000 + kProgramSize);
    {
        const auto w16 = [&](std::size_t o, unsigned v) { elf[o] = static_cast<std::uint8_t>(v), elf[o + 1] = static_cast<std::uint8_t>(v >> 8); };
        const auto w32 = [&](std::size_t o, Word v) { std::memcpy(elf.data() + o, &v, 4); };
        std::memcpy(elf.data(), "\177ELF\1\1\1", 7);
        w16(16, 2), w16(18, 8), w32(20, 1), w32(24, kProgram), w32(28, 52), w16(40, 52), w16(42, 32), w16(44, 1), w16(46, 40);
        w32(52, 1), w32(56, 0x1000), w32(60, kProgram), w32(64, kProgram), w32(68, kProgramSize), w32(72, kProgramSize), w32(76, 5), w32(80, 0x1000);
        w32(0x1000, kJrRa);
        poke(kProgram, kJrRa);
    }

    Asm copies[2] = {Asm(0), Asm(1)};
    std::vector<Case> cases[2];
    Word pointer = kPointers;
    for (int n = 0; n < 2; ++n) {
        Asm &a = copies[n];
        cases[n] = shapes(a);
        for (Case &k : random_functions(functions, seed, a)) cases[n].push_back(std::move(k));
        std::vector<Word> words = a.guesses;
        for (const Case &k : cases[n])   // the first miss finds all the functions, by these pointers to them
            if (words.empty() || words.back() != k.entry) words.push_back(k.entry);
        for (const Word w : words) poke(pointer, w), pointer += 4;
        if (pointer > kProgram + kProgramSize) return fail("too many functions");
        std::memcpy(ps2::g_ram + a.base, a.image.data(), kSize);
    }
    const std::size_t ways = cases[0].size();
    if (cases[1].size() != ways) return fail("the two copies are not the same code");
    for (Word n = 0; const Word w : {addiu(kT8, kT8, 1), mfc0_count(kT1), itype(kSw, kS0, kT1, 0), addiu(kS0, kS0, 4), kJrRa, kNop}) poke(kBelow + 4 * n++, w);
    // VU0's program: it ends at once
    for (Word n = 0; const Word w : {0x8000033Cu, 0x400002FFu, 0x8000033Cu, 0x000002FFu}) ps2::st32(0x11000000 + 4 * n++, w);
    ps2::invalidate_window_instances();

    // Interpreted first: nothing is translated yet, and a jump through a register would go to translated code
    std::vector<Outcome> slow[2], tier[2];
    for (int n = 0; n < 2; ++n) {
        ps2::ee::tier1::set_enabled(false);
        for (const Case &k : cases[n]) {
            slow[n].push_back(run(k, kBases[n], true));
            if (!slow[n].back().clean) return fail(("the interpreter did not return: " + k.name).c_str());
        }
        ps2::ee::tier1::set_enabled(true);
        for (const Case &k : cases[n]) tier[n].push_back(run(k, kBases[n], true));
    }

    ps2::ee::live::start(elf, ps2::os::utf8(cache), "");
    if (!ps2::ee::live::active()) {
        std::printf("ee tier cycles: SKIP, no C++ compiler found\n");
        fs::remove_all(cache, ec);
        return 77;
    }
    const auto holes = [&](bool open) {
        for (Asm &a : copies)
            for (const auto &[at, words] : a.holes)
                for (Word w = at; w < at + 4 * static_cast<Word>(words); w += 4) poke(w, open ? kInvalid : a[w]);
        ps2::invalidate_window_instances();
    };
    holes(true);
    if (!ps2::ee::live::translate_missing(kBelow)) return fail("no translation of the piece below");
    for (const auto &some : cases)
        for (const Case &k : some)
            if (!ps2::has_code(k.entry) && !ps2::ee::live::translate_missing(k.entry)) return fail(("no translation: " + k.name).c_str());
    holes(false);
    for (const Asm &a : copies)
        for (const auto &[at, words] : a.holes)
            if (ps2::has_code(at)) return fail("the code that was not there is translated");

    int bad = 0, bad_tier = 0, bad_fast = 0, bad_two = 0, bad_copy = 0, seen = 0, reads = 0;
    std::vector<Outcome> fast[2];
    for (int n = 0; n < 2; ++n)
        for (const Case &k : cases[n]) {
            if (!ps2::has_code(k.entry)) return fail(("the translation is gone: " + k.name).c_str());
            fast[n].push_back(run(k, kBases[n], false));
        }
    for (std::size_t i = 0; i < ways; ++i) {
        for (int n = 0; n < 2; ++n) {
            const Case &k = cases[n][i];
            ++seen;
            reads += static_cast<int>(fast[n][i].values.size());
            const bool tier_ok = tier[n][i] == slow[n][i], fast_ok = fast[n][i] == slow[n][i];
            bad_tier += !tier_ok;
            bad_fast += !fast_ok;
            if (tier_ok && fast_ok) continue;
            if (++bad <= 24)
                std::fprintf(stderr, "ee tier cycles: %s (0x%08X, a0 %08X, a1 %u)\n  interpreted %s\n  tier 1      %s\n  translated  %s\n", k.name.c_str(), k.entry, k.a0, k.a1,
                             text(slow[n][i]).c_str(), text(tier[n][i]).c_str(), text(fast[n][i]).c_str());
        }
        bad_copy += slow[0][i] != slow[1][i];
        bad_two += fast[0][i] != fast[1][i];
    }
    if (bad || bad_two || bad_copy) {
        std::fprintf(stderr, "ee tier cycles: FAIL %d ways, not as interpreted: %d in tier 1, %d translated; of %d not the same in both copies: %d interpreted, %d translated (%d values read)\n",
                     seen, bad_tier, bad_fast, static_cast<int>(ways), bad_copy, bad_two, reads);
    } else {
        std::printf("ee tier cycles: PASS %d ways through made-up code are the same interpreted, in tier 1 and in two translations, %d values read\n", seen, reads);
    }
    // A run into code that was not there has started a translation in the background. It has to end before the exit handlers and destructors run.
    const int status = ps2::os::end_of_run(bad || bad_two || bad_copy);
    fs::remove_all(cache, ec);
    return status;
}

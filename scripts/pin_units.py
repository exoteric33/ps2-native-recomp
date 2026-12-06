#!/usr/bin/env python3
"""Rewrites generated EE units so the hottest guest registers live in host registers (PS2_PIN, ps2/pin.hpp).

usage: pin_units.py <generated dir> [-n 9] [--regs 2,29,...] [--check]

Only the low 64 bits of a pinned register are kept in the global P<n>; the high half stays in c.r[n].d[1].
Every use of a pinned register is rewritten to P<n>, except a statement that hands the whole register to a helper
(ldl, mmi::..., c.vu0 transfers): that one is wrapped in PIN_OUT/PIN_IN so the helper sees memory.
The runtime functions that look at the CPU context are renamed pin::<name>, which syncs around the real one.
The rewrite keeps every line, so the profile (-fprofile-use) of the units stays valid.
"""
import re, sys, glob, os, collections

CALLS = ["preempt", "syscall", "breakpoint", "trap", "stop", "probe", "bad_entry", "mfc0", "mtc0", "set_interrupts", "eret",
         "cpcond0", "cfc1", "ctc1", "cfc2", "ctc2", "vcallms"]
CALL_RE = re.compile(r"(?<![\w:])(%s)\(c\b" % "|".join(CALLS))
COMPOUND = re.compile(r"goto|return|preempt\(|call\(|dispatch\(|\bif\b|_unit_[0-9A-F]+\(|\bunit_[0-9A-F]+\(")


def match_close(s, i, open_ch="(", close_ch=")"):
    """index of the bracket that closes the one at s[i]"""
    depth = 0
    for k in range(i, len(s)):
        if s[k] in "([{":
            depth += 1
        elif s[k] in ")]}":
            depth -= 1
            if depth == 0:
                return k
    raise ValueError("unbalanced: " + s)


def rhs_end(s, i):
    """index of the ';' that ends the expression starting at s[i]"""
    depth = 0
    for k in range(i, len(s)):
        ch = s[k]
        if ch in "([{":
            depth += 1
        elif ch in ")]}":
            depth -= 1
            if depth < 0:
                raise ValueError("rhs runs past its block: " + s)
        elif ch == ";" and depth == 0:
            return k
    raise ValueError("no ';': " + s)


def rewrite_members(s, n, skip_whole=False):
    """member forms of c.r[n] -> P<n>"""
    lhs = re.compile(r"c\.r\[%d\]\.s?d\[0\] = " % n)
    while True:
        m = lhs.search(s)
        if not m:
            break
        e = rhs_end(s, m.end())
        s = s[:m.start()] + "P%d = static_cast<std::uint64_t>(%s)" % (n, s[m.end():e]) + s[e:]
    pat = re.compile(r"set32\(c\.r\[%d\], " % n)
    while True:
        m = pat.search(s)
        if not m:
            break
        op = s.index("(", m.start())
        close = match_close(s, op)
        v = s[m.end():close]
        s = s[:m.start()] + "(P%d = static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<std::int32_t>(%s))))" % (n, v) + s[close + 1:]
    s = s.replace("c.r[%d].w[0]" % n, "static_cast<std::uint32_t>(P%d)" % n)
    s = s.replace("c.r[%d].sd[0]" % n, "static_cast<std::int64_t>(P%d)" % n)
    s = s.replace("c.r[%d].d[0]" % n, "P%d" % n)
    return s



DST0 = re.compile(r"(?<![\w:])((?:mmi::\w+|ldl|ldr|lwl|lwr))\(")
DST1 = re.compile(r"(?<![\w:])(ld128)\(")
SRCS = re.compile(r"(?<![\w:])(sdl|sdr|swl|swr|st128|mmi::\w+)\(")


def split_args(a):
    out, depth, cur = [], 0, ""
    for ch in a:
        if ch in "([{":
            depth += 1
        elif ch in ")]}":
            depth -= 1
        if ch == "," and depth == 0:
            out.append(cur.strip())
            cur = ""
        else:
            cur += ch
    out.append(cur.strip())
    return out


def transform_wholes(s, regs):
    """calls that take a whole register: use a temporary for the one they write, a copy for the ones they read"""
    wr = {n: re.compile(r"c\.r\[%d\]$" % n) for n in regs}

    def whole(a):
        for n in regs:
            if re.fullmatch(r"c\.r\[%d\]" % n, a):
                return n
        return None

    pos = 0
    while True:
        best = None
        for rx, dst in ((DST0, 0), (DST1, 1), (SRCS, None)):
            m = rx.search(s, pos)
            if m and (best is None or m.start() < best[0].start()):
                best = (m, dst, rx)
        if not best:
            break
        m, dst, rx = best
        op = m.end() - 1
        close = match_close(s, op)
        args = split_args(s[op + 1:close])
        if rx is SRCS and m.group(1).startswith("mmi::") and any(whole(args[0]) is not None for _ in [0]):
            dst = 0   # an mmi:: function writes its first argument
        if all(whole(a) is None for a in args):
            pos = close + 1
            continue
        end = close + 1
        stmt = s[end:end + 1] == ";"
        pre = ""
        post = ""
        new = []
        for k, a in enumerate(args):
            n = whole(a)
            if n is None:
                new.append(a)
            elif k == dst:
                pre = "Reg128 pt_ = pin::rv(P%d, c.r[%d]); " % (n, n)
                post = " P%d = pt_.d[0]; c.r[%d].d[1] = pt_.d[1];" % (n, n)
                new.append("pt_")
            else:
                new.append("pin::rv(P%d, c.r[%d])" % (n, n))
        call = "%s(%s)" % (s[m.start():op], ", ".join(new))
        if post and not stmt:
            raise ValueError("write in an expression: " + s)
        if post:
            repl = "{ %s%s;%s }" % (pre, call, post)
            s = s[:m.start()] + repl + s[end + 1:]
        else:
            s = s[:m.start()] + call + s[end:]
        pos = m.start() + len(repl if post else call)
    # c.r[n] = EXPR;  and  c.vu0.vf[k] = c.r[n];
    for n in regs:
        s = re.sub(r"c\.vu0\.vf\[(\d+)\] = c\.r\[%d\];" % n, lambda m: "c.vu0.vf[%s] = pin::rv(P%d, c.r[%d]);" % (m.group(1), n, n), s)
        mm = re.search(r"(?<![\w.\]])c\.r\[%d\] = " % n, s)
        while mm:
            e = rhs_end(s, mm.end())
            s = s[:mm.start()] + "{ Reg128 pt_ = %s; P%d = pt_.d[0]; c.r[%d].d[1] = pt_.d[1]; }" % (s[mm.end():e], n, n) + s[e + 1:]
            mm = re.search(r"(?<![\w.\]])c\.r\[%d\] = " % n, s)
    return s


def whole_refs(s, regs):
    s = re.sub(r"pin::rv\(P\d+, c\.r\[\d+\]\)", "", s)
    s = re.sub(r"c\.r\[(\d+)\]\.d\[1\]", "", s)
    out = set()
    for n in regs:
        for m in re.finditer(r"c\.r\[%d\](?!\.)" % n, s):
            out.add(n)
    return out


def rewrite_line(line, regs, stats, where):
    if "c.r[" not in line and not CALL_RE.search(line):
        return line
    body = line.rstrip("\n")
    indent = re.match(r"\s*", body).group(0)
    s = body[len(indent):]
    if s.startswith("//") or s.startswith("#"):
        return line
    s = CALL_RE.sub(lambda m: "pin::%s(c" % m.group(1), s)
    s = transform_wholes(s, regs)
    probe = s
    for n in regs:
        probe = rewrite_members(probe, n)
    left = whole_refs(probe, regs)
    if left:
        if COMPOUND.search(s):
            # only reads may be in a line that branches: st128 (second argument) and c.vu0.vf[..] = c.r[n]
            for n in left:
                def rv(m):
                    return "pin::rv(P%d, c.r[%d])" % (n, n)
                new = re.sub(r"(st128\([^;]*?, )c\.r\[%d\]\)" % n, lambda m: m.group(1) + "pin::rv(P%d, c.r[%d]))" % (n, n), s)
                new = re.sub(r"(c\.vu0\.vf\[\d+\] = )c\.r\[%d\];" % n, lambda m: m.group(1) + "pin::rv(P%d, c.r[%d]);" % (n, n), new)
                new = re.sub(r"((?:swl|swr|sdl|sdr)\()c\.r\[%d\](, )" % n, lambda m: m.group(1) + "pin::rv(P%d, c.r[%d])" % (n, n) + m.group(2), new)
                new = re.sub(r"ld128\(([^;]*?), c\.r\[%d\]\);" % n, lambda m: "{ Reg128 pt_ = pin::rv(P%d, c.r[%d]); ld128(%s, pt_); P%d = pt_.d[0]; c.r[%d].d[1] = pt_.d[1]; }" % (n, n, m.group(1), n, n), new)
                new = re.sub(r"(ldl|ldr|lwl|lwr)\(c\.r\[%d\], ([^;]*?)\);" % n, lambda m: "{ Reg128 pt_ = pin::rv(P%d, c.r[%d]); %s(pt_, %s); P%d = pt_.d[0]; c.r[%d].d[1] = pt_.d[1]; }" % (n, n, m.group(1), m.group(2), n, n), new)
                s = new
            for n in regs:
                s = rewrite_members(s, n)
            if whole_refs(re.sub(r"pin::rv\(P\d+, c\.r\[\d+\]\)", "", s), regs):
                raise ValueError("%s: unhandled whole-register use in a line that branches:\n%s" % (where, s))
            stats["rv"] += 1
        else:
            if re.match(r"(const |bool |auto |std::)", s):
                raise ValueError("%s: cannot wrap: %s" % (where, s))
            for n in regs:
                if n not in left:
                    s = rewrite_members(s, n)
            outs = " ".join("PIN_OUT(%d);" % n for n in sorted(left))
            ins = " ".join("PIN_IN(%d);" % n for n in sorted(left))
            s = "{ %s %s %s }" % (outs, s, ins)
            stats["wrap"] += 1
            return indent + s + "\n"
    for n in regs:
        s = rewrite_members(s, n)
    stats["lines"] += 1
    return indent + s + "\n"


def main():
    args = sys.argv[1:]
    d = args[0]
    n = 9
    regs = None
    if "-n" in args:
        n = int(args[args.index("-n") + 1])
    if "--regs" in args:
        regs = [int(x) for x in args[args.index("--regs") + 1].split(",")]
    files = sorted(glob.glob(os.path.join(d, "m_*_unit_*.cpp")) + glob.glob(os.path.join(d, "unit_*.cpp")))
    if regs is None:
        c = collections.Counter()
        for f in files:
            for ln in open(f):
                for m in re.finditer(r"c\.r\[(\d+)\]", ln):
                    c[int(m.group(1))] += 1
        c.pop(0, None)
        regs = [r for r, _ in c.most_common(n)]
    print("pinned:", regs)
    stats = collections.Counter()
    for f in files:
        src = open(f, newline="").read().replace("\r\n", "\n")
        if "PS2_PIN_DONE" in src:
            continue
        out = []
        for i, ln in enumerate(src.split("\n")):
            out.append(rewrite_line(ln + "\n", regs, stats, "%s:%d" % (os.path.basename(f), i + 1))[:-1])
        text = "\n".join(out)
        if "--check" not in args:
            text = text.replace('#include "units.hpp"', '#include "units.hpp"\n#include "ps2/pin.hpp"\n// PS2_PIN_DONE', 1)
            open(f, "w", newline="\n").write(text)
    print(dict(stats))
    if "--check" in args:
        return
    open(os.path.join(d, "pin_regs.txt"), "w").write(",".join(map(str, regs)) + "\n")
    m = ['#pragma once', '// written by scripts/pin_units.py: which guest register is which slot of ps2/pin.hpp', '#include "ps2/pin.hpp"', '#ifdef PS2_PIN']
    for k, r in enumerate(regs):
        m.append("#define P%d ps2::pin::s%d" % (r, k))
    m += ['#define PIN_OUT(n) (c.r[n].d[0] = P##n)', '#define PIN_IN(n) (P##n = c.r[n].d[0])', '#else']
    for r in regs:
        m.append("#define P%d c.r[%d].d[0]" % (r, r))
    m += ['#define PIN_OUT(n) ((void)0)', '#define PIN_IN(n) ((void)0)', '#endif', '']
    open(os.path.join(d, "pin_map.hpp"), "w", newline="\n").write("\n".join(m))
    pc = ['// written by scripts/pin_units.py', '#include "pin_map.hpp"', '#ifdef PS2_PIN', 'namespace ps2 {', 'namespace {', 'inline void out(Cpu &c) {']
    pc += ["    c.r[%d].d[0] = pin::s%d;" % (r, k) for k, r in enumerate(regs)]
    pc += ['}', 'inline void in(Cpu &c) {']
    pc += ["    pin::s%d = c.r[%d].d[0];" % (k, r) for k, r in enumerate(regs)]
    pc += ['}', '}  // namespace', '']
    def wrap(ret, name, params, call):
        body = "%s r = ps2::%s(%s);" % (ret, name, call) if ret != "void" else "ps2::%s(%s);" % (name, call)
        tail = "    return r;\n" if ret != "void" else ""
        return "%s pin::%s(%s) {\n    out(c);\n    %s\n    in(c);\n%s}\n" % (ret, name, params, body, tail)
    sigs = [("bool", "preempt", "Cpu &c", "c"), ("void", "syscall", "Cpu &c, std::uint32_t pc", "c, pc"), ("void", "breakpoint", "Cpu &c, std::uint32_t pc", "c, pc"),
            ("void", "trap", "Cpu &c, std::uint32_t pc", "c, pc"), ("void", "stop", "Cpu &c, std::uint32_t pc, const char *what", "c, pc, what"),
            ("void", "probe", "Cpu &c, std::uint32_t pc", "c, pc"), ("void", "bad_entry", "Cpu &c, std::uint32_t unit_base", "c, unit_base"),
            ("std::uint32_t", "mfc0", "Cpu &c, std::uint32_t reg, std::uint32_t sel", "c, reg, sel"), ("void", "mtc0", "Cpu &c, std::uint32_t reg, std::uint32_t value", "c, reg, value"),
            ("void", "set_interrupts", "Cpu &c, bool enabled", "c, enabled"), ("std::uint32_t", "eret", "Cpu &c", "c"), ("bool", "cpcond0", "Cpu &c", "c"),
            ("std::uint32_t", "cfc1", "Cpu &c, std::uint32_t reg", "c, reg"), ("void", "ctc1", "Cpu &c, std::uint32_t reg, std::uint32_t value", "c, reg, value"),
            ("std::uint32_t", "cfc2", "Cpu &c, std::uint32_t reg", "c, reg"), ("void", "ctc2", "Cpu &c, std::uint32_t reg, std::uint32_t value", "c, reg, value"),
            ("void", "vcallms", "Cpu &c, std::uint32_t address", "c, address")]
    for sg in sigs:
        pc.append(wrap(*sg))
    pc += ['// the runtime enters translated code only here (kernel.cpp, system.cpp)', 'void enter(Cpu &c) {', '    // the caller is ordinary code and expects x20..x28 back (this file reserves them, so nothing here saves them)']
    pc += ["    const std::uint64_t k%d = pin::s%d;" % (k, k) for k in range(len(regs))]
    pc += ['    in(c);', '    ps2::dispatch(c, 0, 0);', '    out(c);']
    pc += ["    pin::s%d = k%d;" % (k, k) for k in range(len(regs))]
    # an assignment to a global register variable that nothing reads afterwards may be dropped: read them all here
    pc += ['    asm volatile("" : : ' + ", ".join('"r"(pin::s%d)' % k for k in range(len(regs))) + ' : "memory");']
    pc += ['}',
           '}  // namespace ps2', '#endif', '']
    open(os.path.join(d, "pin.cpp"), "w", newline="\n").write("\n".join(pc))


main()

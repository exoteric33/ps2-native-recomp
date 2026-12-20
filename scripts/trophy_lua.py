#!/usr/bin/env python3
"""Dynamic PS2-on-PS4 *_trophies.lua translator and trophy00.trp unpacker.

Stdlib only, plus importing read_program() from scripts/pnach.py.
"""

import argparse
import json
import os
import re
import struct
import sys
import xml.etree.ElementTree as ET

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
if SCRIPT_DIR not in sys.path:
    sys.path.insert(0, SCRIPT_DIR)

import pnach  # noqa: E402

PNG_MAGIC = b"\x89PNG\r\n\x1a\n"
TRP_MAGIC = 0xDCA24D00
EE_RAM_SIZE = 0x02000000
SPR_BASE = 0x70000000
SPR_SIZE = 0x4000
VALID_GRADES = {"bronze", "silver", "gold", "platinum", "unknown", "b", "s", "g", "p"}
GRADE_MAP = {"b": "bronze", "s": "silver", "g": "gold", "p": "platinum"}
MINOR_WORDS = {"a", "an", "the", "and", "or", "of", "in", "on", "at", "to", "with"}

EE_GPR_ALIAS = {
    "zero": 0, "r0": 0,
    "at": 1,
    "v0": 2, "v1": 3,
    "a0": 4, "a1": 5, "a2": 6, "a3": 7,
    "t0": 8, "t1": 9, "t2": 10, "t3": 11,
    "t4": 12, "t5": 13, "t6": 14, "t7": 15,
    "s0": 16, "s1": 17, "s2": 18, "s3": 19,
    "s4": 20, "s5": 21, "s6": 22, "s7": 23,
    "t8": 24, "t9": 25,
    "k0": 26, "k1": 27,
    "gp": 28, "sp": 29, "fp": 30, "s8": 30, "ra": 31,
}

KEYWORDS = {
    "local", "function", "end", "if", "elseif", "else", "then",
    "and", "or", "not", "nil", "true", "false", "return",
}


class TrophyError(Exception):
    def __init__(self, msg, line=None):
        self.line = line
        self.raw_msg = msg
        super().__init__(f"line {line}: {msg}" if line is not None else msg)


def derive_title(const_name):
    name = const_name
    if name.startswith("TROPHY_"):
        name = name[len("TROPHY_"):]
    parts = [p.lower() for p in name.split("_") if p]
    out = []
    for i, w in enumerate(parts):
        if i == 0 or w not in MINOR_WORDS:
            out.append(w.capitalize())
        else:
            out.append(w)
    return " ".join(out) if out else const_name


def c_escape(s):
    return (
        s.replace("\\", "\\\\")
        .replace('"', '\\"')
        .replace("\n", "\\n")
        .replace("\r", "\\r")
        .replace("\t", "\\t")
    )


def is_ram_or_spr_addr(addr):
    if addr == 0:
        return False
    if (addr & 0xFFFFC000) == SPR_BASE:
        return (addr & 0x3FFF) < SPR_SIZE
    hi = (addr >> 28) & 0xF
    if hi in (0x0, 0x2, 0x3, 0x8, 0xA):
        return (addr & 0x0FFFFFFF) < EE_RAM_SIZE
    return False


def elf_read_word(elf_bytes, addr):
    if len(elf_bytes) < 52 or elf_bytes[:4] != b"\x7fELF":
        return None
    phys = addr & 0x1FFFFFFF
    phoff = struct.unpack_from("<I", elf_bytes, 28)[0]
    phentsize, phnum = struct.unpack_from("<HH", elf_bytes, 42)
    for i in range(phnum):
        at = phoff + i * phentsize
        if at + 32 > len(elf_bytes):
            break
        kind, offset, vaddr, _, filesz, _memsz = struct.unpack_from("<6I", elf_bytes, at)
        if kind != 1:
            continue
        base = vaddr & 0x1FFFFFFF
        if base <= phys and (phys + 4) <= base + filesz:
            file_off = offset + (phys - base)
            if file_off + 4 <= len(elf_bytes):
                return struct.unpack_from("<I", elf_bytes, file_off)[0]
    return None


def parse_patches_txt(path):
    if not os.path.isfile(path):
        raise TrophyError(f"patches file not found: {path}")
    entries = []
    with open(path, "r", encoding="utf-8-sig", errors="replace") as f:
        for lineno, raw in enumerate(f, 1):
            line = raw.split("#", 1)[0].strip()
            if not line:
                continue
            parts = line.split()
            if len(parts) != 4:
                raise TrophyError(f"malformed patches.txt line {path}:{lineno}: {raw.strip()}")
            try:
                place = int(parts[0])
                addr = int(parts[1], 16)
                nbytes = int(parts[2])
                value = int(parts[3], 16)
            except ValueError as e:
                raise TrophyError(f"invalid number in patches.txt {path}:{lineno}: {e}") from e
            if nbytes <= 0:
                raise TrophyError(f"invalid byte count in patches.txt {path}:{lineno}: {nbytes}")
            entries.append((lineno, place, addr, nbytes, value))
    return entries


def check_patch_overlaps(hooks, patches, hook_trophies=None):
    errors = []
    for lineno, place, paddr, pbytes, _pval in patches:
        p_phys = paddr & 0x1FFFFFFF if paddr >= 0x80000000 else paddr
        p_end = p_phys + pbytes
        for h in hooks:
            h_phys = h["addr"] & 0x1FFFFFFF if h["addr"] >= 0x80000000 else h["addr"]
            h_end = h_phys + 4
            if p_phys < h_end and h_phys < p_end:
                tids = hook_trophies.get(h["fn"], []) if hook_trophies else []
                tids_str = ", ".join(str(t) for t in sorted(tids)) if tids else "unknown"
                errors.append(
                    f"patch line {lineno} (place={place} 0x{paddr:08X} +{pbytes}) overlaps "
                    f"hook {h['fn']} at 0x{h['addr']:08X} (trophy IDs: {tids_str})"
                )
    return errors


# ---------------------------------------------------------------------------
# Tokenizer
# ---------------------------------------------------------------------------

class Token:
    __slots__ = ("kind", "value", "line")

    def __init__(self, kind, value, line):
        self.kind = kind
        self.value = value
        self.line = line

    def __repr__(self):
        return f"Token({self.kind}, {self.value!r}, L{self.line})"


def tokenize(source):
    tokens = []
    line_comments = {}
    i = 0
    n = len(source)
    line = 1

    while i < n:
        ch = source[i]
        if ch in " \t\f\v":
            i += 1
            continue
        if ch == "\r":
            if i + 1 < n and source[i + 1] == "\n":
                i += 2
            else:
                i += 1
            line += 1
            continue
        if ch == "\n":
            i += 1
            line += 1
            continue

        # Comments
        if ch == "-" and i + 1 < n and source[i + 1] == "-":
            i += 2
            if i + 1 < n and source[i:i + 2] == "[[":
                i += 2
                end = source.find("]]", i)
                if end < 0:
                    raise TrophyError("unterminated block comment", line)
                line += source.count("\n", i, end)
                i = end + 2
            else:
                start = i
                while i < n and source[i] not in "\r\n":
                    i += 1
                comment = source[start:i].strip()
                if comment:
                    line_comments[line] = comment
            continue

        # String literal
        if ch in ('"', "'"):
            quote = ch
            start_line = line
            i += 1
            buf = []
            while i < n and source[i] != quote:
                c = source[i]
                if c == "\\":
                    i += 1
                    if i >= n:
                        raise TrophyError("unterminated escape in string", start_line)
                    esc = source[i]
                    if esc == "n":
                        buf.append("\n")
                    elif esc == "t":
                        buf.append("\t")
                    elif esc == "r":
                        buf.append("\r")
                    elif esc == "\\":
                        buf.append("\\")
                    elif esc == '"':
                        buf.append('"')
                    elif esc == "'":
                        buf.append("'")
                    elif esc == "0":
                        buf.append("\0")
                    else:
                        raise TrophyError(f"unsupported string escape \\{esc}", start_line)
                    i += 1
                elif c in "\r\n":
                    raise TrophyError("unterminated string literal", start_line)
                else:
                    buf.append(c)
                    i += 1
            if i >= n:
                raise TrophyError("unterminated string literal", start_line)
            i += 1
            tokens.append(Token("STR", "".join(buf), start_line))
            continue

        # Number literal (hex, int, float)
        if ch.isdigit():
            start = i
            if ch == "0" and i + 1 < n and source[i + 1] in "xX":
                i += 2
                while i < n and source[i] in "0123456789abcdefABCDEF":
                    i += 1
                val = int(source[start:i], 16)
                tokens.append(Token("NUM", val, line))
            else:
                while i < n and source[i].isdigit():
                    i += 1
                if i < n and source[i] == "." and i + 1 < n and source[i + 1].isdigit():
                    i += 1
                    while i < n and source[i].isdigit():
                        i += 1
                    tokens.append(Token("FLOAT", float(source[start:i]), line))
                else:
                    tokens.append(Token("NUM", int(source[start:i], 10), line))
            continue

        # Identifier / keyword
        if ch.isalpha() or ch == "_":
            start = i
            while i < n and (source[i].isalnum() or source[i] == "_"):
                i += 1
            word = source[start:i]
            if word in KEYWORDS:
                tokens.append(Token("KW", word, line))
            else:
                tokens.append(Token("ID", word, line))
            continue

        # Two-char operators
        two = source[i:i + 2]
        if two in ("==", "~=", "<=", ">="):
            tokens.append(Token("OP", two, line))
            i += 2
            continue

        # Single-char operators / punctuation
        if ch in "+-*=<>()[],.;":
            tokens.append(Token("OP", ch, line))
            i += 1
            continue

        raise TrophyError(f"unsupported character {ch!r}", line)

    tokens.append(Token("EOF", None, line))
    return tokens, line_comments


# ---------------------------------------------------------------------------
# Recursive-Descent Parser
# ---------------------------------------------------------------------------

class Parser:
    def __init__(self, source):
        self.tokens, self.line_comments = tokenize(source)
        self.pos = 0
        self.ee_var = None
        self.emu_var = None
        self.trophy_var = None
        self.savedata_var = None
        self.userid_var = None
        self.trophy_consts = {}      # const_name -> int id
        self.const_values = {}       # const_name -> literal (str/int/bool)
        self.module_locals = {}      # name -> ("str"|"int"|"bool", initial_val)
        self.handlers = {}           # fn_name -> body AST list
        self.hooks = []              # list of {"addr", "anchor", "fn", "line"}
        self.warnings = []
        self.unlock_sites = []       # list of (id_or_none, line, raw_expr)
        self.hook_trophies = {}      # fn_name -> set of trophy ids
        self.mem_reads = []          # list of (fn_name, addr, line)

    def cur(self):
        return self.tokens[self.pos]

    def peek(self, offset=1):
        idx = self.pos + offset
        if idx >= len(self.tokens):
            return self.tokens[-1]
        return self.tokens[idx]

    def advance(self):
        tok = self.tokens[self.pos]
        self.pos += 1
        return tok

    def match(self, kind, value=None):
        t = self.cur()
        if t.kind == kind and (value is None or t.value == value):
            self.pos += 1
            return t
        return None

    def expect(self, kind, value=None):
        t = self.cur()
        if t.kind != kind or (value is not None and t.value != value):
            want = f"{kind}({value})" if value is not None else kind
            raise TrophyError(f"expected {want}, got {t.kind}({t.value!r})", t.line)
        self.pos += 1
        return t

    def parse(self):
        while self.cur().kind != "EOF":
            self.match("OP", ";")
            if self.cur().kind == "EOF":
                break
            self.parse_top_level()
            self.match("OP", ";")

    def parse_top_level(self):
        t = self.cur()
        if t.kind == "KW" and t.value == "local":
            self.advance()
            name_tok = self.expect("ID")
            self.expect("OP", "=")
            # Check function()
            if self.cur().kind == "KW" and self.cur().value == "function":
                body = self.parse_function_body()
                self.handlers[name_tok.value] = body
                return
            expr = self.parse_expr()
            self._handle_top_local(name_tok.value, expr, name_tok.line)
            return

        if t.kind == "ID":
            if t.value == "require":
                self.advance()
                self.expect("OP", "(")
                mod = self.expect("STR")
                self.expect("OP", ")")
                if mod.value not in ("ee-gpr-alias", "ee-cpr0-alias"):
                    raise TrophyError(f"unsupported require({mod.value!r})", mod.line)
                return
            if t.value == "apiRequest":
                self.advance()
                self.expect("OP", "(")
                ver = self.parse_expr()
                self.expect("OP", ")")
                if ver[0] not in ("num", "float"):
                    raise TrophyError("apiRequest expects numeric version", t.line)
                if ver[1] != 0.1 and ver[1] != 0:
                    self.warnings.append(f"line {t.line}: apiRequest({ver[1]}) version may differ from 0.1")
                return
            # Bare call like eeObj.AddHook(...)
            expr = self.parse_expr()
            if expr[0] == "call":
                self._check_top_call(expr)
                return
            raise TrophyError(f"unsupported top-level statement starting with {t.value!r}", t.line)

        raise TrophyError(f"unsupported top-level token {t.kind}({t.value!r})", t.line)

    def _handle_top_local(self, name, expr, line):
        if expr[0] == "call":
            callee = expr[1]
            if callee == ("var", "getEEObject"):
                self.ee_var = name
                return
            if callee == ("var", "getEmuObject"):
                self.emu_var = name
                return
            if callee == ("var", "getTrophyObject"):
                self.trophy_var = name
                return
            if self.emu_var and callee == ("dot", self.emu_var, "LoadConfig"):
                self.savedata_var = name
                return
            if self.ee_var and callee == ("dot", self.ee_var, "AddHook"):
                self._register_hook(expr[2], line)
                return
            self._check_top_call(expr)
            return

        if expr[0] == "num":
            self.const_values[name] = expr[1]
            self.module_locals[name] = ("int", expr[1])
            if name.startswith("TROPHY_"):
                self.trophy_consts[name] = expr[1]
            return
        if expr[0] == "str":
            self.const_values[name] = expr[1]
            self.module_locals[name] = ("str", expr[1])
            return
        if expr[0] == "bool":
            self.const_values[name] = expr[1]
            self.module_locals[name] = ("bool", expr[1])
            return
        raise TrophyError(f"unsupported top-level initializer for {name}", line)

    def _check_top_call(self, expr):
        callee = expr[1]
        line = expr[3]
        if self.ee_var and callee == ("dot", self.ee_var, "AddHook"):
            self._register_hook(expr[2], line)
            return
        if callee[0] == "dot" and callee[2] == "AddVsyncHook":
            raise TrophyError("AddVsyncHook is not supported in v1 (fail-closed)", line)
        raise TrophyError(f"unsupported top-level call {callee}", line)

    def _register_hook(self, args, line):
        if len(args) != 3:
            raise TrophyError("AddHook expects 3 arguments (addr, anchor, fn)", line)
        addr_e, anchor_e, fn_e = args
        if addr_e[0] != "num" or anchor_e[0] != "num" or fn_e[0] != "var":
            raise TrophyError("AddHook expects (int, int, handler_name)", line)
        self.hooks.append({
            "addr": addr_e[1],
            "anchor": anchor_e[1],
            "fn": fn_e[1],
            "line": line,
        })

    def parse_function_body(self):
        self.expect("KW", "function")
        self.expect("OP", "(")
        self.expect("OP", ")")
        stmts = self.parse_block({"end"})
        self.expect("KW", "end")
        return stmts

    def parse_block(self, stop_kws):
        stmts = []
        while self.cur().kind != "EOF":
            self.match("OP", ";")
            t = self.cur()
            if t.kind == "EOF" or (t.kind == "KW" and t.value in stop_kws):
                break
            stmts.append(self.parse_stmt())
            self.match("OP", ";")
        return stmts

    def parse_stmt(self):
        t = self.cur()
        if t.kind == "KW" and t.value == "local":
            self.advance()
            name = self.expect("ID").value
            self.expect("OP", "=")
            expr = self.parse_expr()
            return ("local", name, expr, t.line)

        if t.kind == "KW" and t.value == "if":
            return self.parse_if()

        if t.kind == "ID":
            # Assignment or call
            if self.peek().kind == "OP" and self.peek().value == "=":
                name = self.advance().value
                self.advance()
                expr = self.parse_expr()
                return ("assign", name, expr, t.line)
            if self.peek().kind == "OP" and self.peek().value == "[":
                obj = self.advance().value
                self.advance()
                key = self.parse_expr()
                self.expect("OP", "]")
                self.expect("OP", "=")
                val = self.parse_expr()
                return ("index_assign", obj, key, val, t.line)
            expr = self.parse_expr()
            if expr[0] != "call":
                raise TrophyError("expected statement (call or assignment)", t.line)
            return ("call_stmt", expr, t.line)

        raise TrophyError(f"unsupported statement token {t.kind}({t.value!r})", t.line)

    def parse_if(self):
        if_tok = self.expect("KW", "if")
        branches = []
        cond = self.parse_expr()
        then_tok = self.expect("KW", "then")
        comment = self.line_comments.get(then_tok.line, "")
        body = self.parse_block({"elseif", "else", "end"})
        branches.append((cond, body, comment, if_tok.line))
        while self.match("KW", "elseif"):
            elif_line = self.tokens[self.pos - 1].line
            cond = self.parse_expr()
            then_tok = self.expect("KW", "then")
            comment = self.line_comments.get(then_tok.line, "")
            body = self.parse_block({"elseif", "else", "end"})
            branches.append((cond, body, comment, elif_line))
        else_body = None
        if self.match("KW", "else"):
            else_body = self.parse_block({"end"})
        self.expect("KW", "end")
        return ("if", branches, else_body, if_tok.line)

    def parse_expr(self):
        return self.parse_or()

    def parse_or(self):
        left = self.parse_and()
        while self.match("KW", "or"):
            line = self.tokens[self.pos - 1].line
            right = self.parse_and()
            left = ("logic", "or", left, right, line)
        return left

    def parse_and(self):
        left = self.parse_cmp()
        while self.match("KW", "and"):
            line = self.tokens[self.pos - 1].line
            right = self.parse_cmp()
            left = ("logic", "and", left, right, line)
        return left

    def parse_cmp(self):
        left = self.parse_add()
        if self.cur().kind == "OP" and self.cur().value in ("==", "~=", "<", "<=", ">", ">="):
            op_tok = self.advance()
            right = self.parse_add()
            return ("cmp", op_tok.value, left, right, op_tok.line)
        return left

    def parse_add(self):
        left = self.parse_mul()
        while self.cur().kind == "OP" and self.cur().value in ("+", "-"):
            op_tok = self.advance()
            right = self.parse_mul()
            left = ("bin", op_tok.value, left, right, op_tok.line)
        return left

    def parse_mul(self):
        left = self.parse_unary()
        while self.cur().kind == "OP" and self.cur().value == "*":
            op_tok = self.advance()
            right = self.parse_unary()
            left = ("bin", op_tok.value, left, right, op_tok.line)
        return left

    def parse_unary(self):
        if self.match("KW", "not"):
            line = self.tokens[self.pos - 1].line
            return ("not", self.parse_unary(), line)
        if self.match("OP", "-"):
            line = self.tokens[self.pos - 1].line
            return ("neg", self.parse_unary(), line)
        return self.parse_primary()

    def parse_primary(self):
        t = self.cur()
        if t.kind == "NUM":
            self.advance()
            return ("num", t.value, t.line)
        if t.kind == "FLOAT":
            self.advance()
            return ("float", t.value, t.line)
        if t.kind == "STR":
            self.advance()
            return ("str", t.value, t.line)
        if t.kind == "KW" and t.value == "nil":
            self.advance()
            return ("nil", None, t.line)
        if t.kind == "KW" and t.value in ("true", "false"):
            self.advance()
            return ("bool", t.value == "true", t.line)
        if t.kind == "OP" and t.value == "(":
            self.advance()
            expr = self.parse_expr()
            self.expect("OP", ")")
            return expr
        if t.kind == "ID":
            self.advance()
            node = ("var", t.value)
            while True:
                if self.match("OP", "."):
                    attr = self.expect("ID").value
                    node = ("dot", node[1] if node[0] == "var" else node, attr)
                elif self.match("OP", "["):
                    key = self.parse_expr()
                    self.expect("OP", "]")
                    node = ("index", node, key, t.line)
                elif self.match("OP", "("):
                    args = []
                    if not (self.cur().kind == "OP" and self.cur().value == ")"):
                        args.append(self.parse_expr())
                        while self.match("OP", ","):
                            args.append(self.parse_expr())
                    self.expect("OP", ")")
                    node = ("call", node, args, t.line)
                else:
                    break
            return node
        raise TrophyError(f"unexpected expression token {t.kind}({t.value!r})", t.line)


# ---------------------------------------------------------------------------
# Analysis & C++ Codegen
# ---------------------------------------------------------------------------

def analyze_and_emit(parser, game_id="game", meta_titles=None):
    # Determine which module-level locals are mutated in any handler
    mutated = set()

    def scan_mut(stmts):
        for s in stmts:
            if s[0] == "assign" and s[1] in parser.module_locals:
                mutated.add(s[1])
            elif s[0] == "if":
                for _c, b, _cm, _l in s[1]:
                    scan_mut(b)
                if s[2]:
                    scan_mut(s[2])

    for fn_name, body in parser.handlers.items():
        scan_mut(body)

    transient_fields = {k: parser.module_locals[k] for k in sorted(mutated)}

    # Map trophy id -> description (from enclosing if/elseif comment) and title
    trophy_descs = {}
    trophy_id_to_const = {v: k for k, v in parser.trophy_consts.items()}

    # Validate each handler and generate C++ body lines
    handler_code = {}
    unlock_errors = []
    warnings = list(parser.warnings)

    for h in parser.hooks:
        fn_name = h["fn"]
        if fn_name not in parser.handlers:
            raise TrophyError(f"hook handler {fn_name!r} is not defined", h["line"])
        if fn_name in handler_code:
            continue

        body = parser.handlers[fn_name]
        hook_tids = parser.hook_trophies.setdefault(fn_name, set())
        local_types = {}       # local_name -> "int"|"str"|"bool"
        local_consts = {}      # local_name -> int value (for local trophy_id = TROPHY_...)
        lines = []

        def var_type(name):
            if name in local_types:
                return local_types[name]
            if name in transient_fields:
                return transient_fields[name][0]
            if name in parser.const_values:
                v = parser.const_values[name]
                if isinstance(v, bool):
                    return "bool"
                if isinstance(v, int):
                    return "int"
                if isinstance(v, str):
                    return "str"
            return "unknown"

        def resolve_save_key(key_expr, line):
            if key_expr[0] == "str":
                return key_expr[1]
            if key_expr[0] == "var" and key_expr[1] in parser.const_values:
                v = parser.const_values[key_expr[1]]
                if isinstance(v, str):
                    return v
            raise TrophyError("saveData key must be a string literal or string constant", line)

        def emit_expr(expr):
            kind = expr[0]
            if kind == "num":
                return f"INT64_C({expr[1]})", "int"
            if kind == "str":
                return f'std::string("{c_escape(expr[1])}")', "str"
            if kind == "bool":
                return ("true" if expr[1] else "false"), "bool"
            if kind == "nil":
                return "nullptr", "nil"
            if kind == "var":
                vname = expr[1]
                if vname in transient_fields:
                    return f"g_state.{vname}", transient_fields[vname][0]
                if vname in local_types:
                    return vname, local_types[vname]
                if vname in parser.const_values:
                    v = parser.const_values[vname]
                    if isinstance(v, bool):
                        return ("true" if v else "false"), "bool"
                    if isinstance(v, int):
                        return f"INT64_C({v})", "int"
                    if isinstance(v, str):
                        return f'std::string("{c_escape(v)}")', "str"
                raise TrophyError(f"unknown variable {vname!r}")
            if kind == "index":
                base, key, line = expr[1], expr[2], expr[3]
                if base == ("var", parser.savedata_var):
                    skey = resolve_save_key(key, line)
                    return f'rt.get_save_int("{c_escape(skey)}", 0)', "int"
                raise TrophyError("unsupported table indexing", line)
            if kind == "neg":
                inner_c, inner_t = emit_expr(expr[1])
                if inner_t != "int":
                    raise TrophyError("unary '-' requires numeric operand", expr[2])
                return f"(-static_cast<std::int64_t>({inner_c}))", "int"
            if kind == "not":
                inner_c, inner_t = emit_expr(expr[1])
                if inner_t != "bool":
                    raise TrophyError("non-boolean operand in 'not'", expr[2])
                return f"(!({inner_c}))", "bool"
            if kind == "bin":
                op, l_e, r_e, line = expr[1], expr[2], expr[3], expr[4]
                lc, lt = emit_expr(l_e)
                rc, rt_ = emit_expr(r_e)
                if lt != "int" or rt_ != "int":
                    raise TrophyError(f"arithmetic '{op}' requires integer operands", line)
                return f"(static_cast<std::int64_t>({lc}) {op} static_cast<std::int64_t>({rc}))", "int"
            if kind == "logic":
                op, l_e, r_e, line = expr[1], expr[2], expr[3], expr[4]
                lc, lt = emit_expr(l_e)
                rc, rt_ = emit_expr(r_e)
                if lt != "bool" or rt_ != "bool":
                    raise TrophyError(f"non-boolean operand in '{op}'", line)
                cpp_op = "&&" if op == "and" else "||"
                return f"(({lc}) {cpp_op} ({rc}))", "bool"
            if kind == "cmp":
                op, l_e, r_e, line = expr[1], expr[2], expr[3], expr[4]
                cpp_op = "!=" if op == "~=" else op
                # Special case: saveData[k] == nil / ~= nil
                if (l_e[0] == "index" and l_e[1] == ("var", parser.savedata_var) and r_e[0] == "nil"):
                    skey = resolve_save_key(l_e[2], line)
                    if op == "==":
                        return f'(!rt.has_save_key("{c_escape(skey)}"))', "bool"
                    if op == "~=":
                        return f'(rt.has_save_key("{c_escape(skey)}"))', "bool"
                    raise TrophyError(f"unsupported nil comparison '{op}'", line)
                if (r_e[0] == "index" and r_e[1] == ("var", parser.savedata_var) and l_e[0] == "nil"):
                    skey = resolve_save_key(r_e[2], line)
                    if op == "==":
                        return f'(!rt.has_save_key("{c_escape(skey)}"))', "bool"
                    if op == "~=":
                        return f'(rt.has_save_key("{c_escape(skey)}"))', "bool"
                    raise TrophyError(f"unsupported nil comparison '{op}'", line)
                lc, lt = emit_expr(l_e)
                rc, rt_ = emit_expr(r_e)
                if lt == "int" and rt_ == "int":
                    return f"(static_cast<std::int64_t>({lc}) {cpp_op} static_cast<std::int64_t>({rc}))", "bool"
                if lt == "str" and rt_ == "str" and op in ("==", "~="):
                    return f"(({lc}) {cpp_op} ({rc}))", "bool"
                if lt == "bool" and rt_ == "bool" and op in ("==", "~="):
                    return f"(({lc}) {cpp_op} ({rc}))", "bool"
                raise TrophyError(f"unsupported comparison '{lt} {op} {rt_}'", line)
            if kind == "call":
                callee, args, line = expr[1], expr[2], expr[3]
                if parser.ee_var and callee == ("dot", parser.ee_var, "GetGPR"):
                    reg = _resolve_gpr(args, line)
                    return f"static_cast<std::uint32_t>(c.r[{reg}].w[0])", "int"
                if parser.ee_var and callee == ("dot", parser.ee_var, "GetGpr64"):
                    reg = _resolve_gpr(args, line)
                    return f"static_cast<std::uint64_t>(c.r[{reg}].d[0])", "int"
                if parser.ee_var and callee[0] == "dot" and callee[1] == parser.ee_var:
                    method = callee[2]
                    if method in ("ReadMem8", "ReadMem16", "ReadMem32", "ReadMem64", "ReadMemStr"):
                        if len(args) != 1:
                            raise TrophyError(f"{method} expects 1 argument", line)
                        if args[0][0] == "num":
                            lit_addr = args[0][1]
                            if not is_ram_or_spr_addr(lit_addr):
                                warnings.append(
                                    f"line {line}: {method}(0x{lit_addr:08X}) reads outside EE RAM/SPR (will return 0)"
                                )
                        ac, _ = emit_expr(args[0])
                        addr_cpp = f"static_cast<std::uint32_t>({ac})"
                        if method == "ReadMemStr":
                            return f"ps2::achievements::peek_str({addr_cpp}, 256)", "str"
                        bits = method[len("ReadMem"):]
                        return f"ps2::achievements::peek{bits}({addr_cpp})", "int"
                if callee == ("dot", "string", "format"):
                    # Keep string.format simple for debug_log
                    if args and args[0][0] == "str":
                        return f'std::string("{c_escape(args[0][1])}")', "str"
                    return 'std::string("")', "str"
                raise TrophyError(f"unsupported call {callee}", line)
            raise TrophyError(f"unsupported expression kind {kind}")

        def _resolve_gpr(args, line):
            if len(args) != 1:
                raise TrophyError("GetGPR/GetGpr64 expects 1 argument", line)
            a = args[0]
            if a[0] == "dot" and a[1] == "gpr":
                reg_name = a[2]
                if reg_name not in EE_GPR_ALIAS:
                    raise TrophyError(f"unknown GPR alias gpr.{reg_name}", line)
                return EE_GPR_ALIAS[reg_name]
            if a[0] == "index" and a[1] == ("var", "gpr") and a[2][0] == "str":
                reg_name = a[2][1]
                if reg_name not in EE_GPR_ALIAS:
                    raise TrophyError(f"unknown GPR alias gpr[{reg_name!r}]", line)
                return EE_GPR_ALIAS[reg_name]
            if a[0] == "num" and 0 <= a[1] < 32:
                return a[1]
            raise TrophyError("GetGPR/GetGpr64 requires gpr.<alias> or 0..31", line)

        def emit_stmts(stmts, indent, branch_comment=""):
            pad = " " * indent
            for s in stmts:
                sk = s[0]
                if sk == "local":
                    name, expr, line = s[1], s[2], s[3]
                    ec, et = emit_expr(expr)
                    local_types[name] = et
                    if expr[0] == "var" and expr[1] in parser.trophy_consts:
                        local_consts[name] = parser.trophy_consts[expr[1]]
                    elif expr[0] == "num":
                        local_consts[name] = expr[1]
                    cpp_type = "std::int64_t" if et == "int" else ("std::string" if et == "str" else "bool")
                    lines.append(f"{pad}{cpp_type} {name} = {ec};")
                elif sk == "assign":
                    name, expr, line = s[1], s[2], s[3]
                    ec, _ = emit_expr(expr)
                    if name in transient_fields:
                        lines.append(f"{pad}g_state.{name} = {ec};")
                    else:
                        lines.append(f"{pad}{name} = {ec};")
                elif sk == "index_assign":
                    obj, key, val, line = s[1], s[2], s[3], s[4]
                    if obj != parser.savedata_var:
                        raise TrophyError(f"unsupported table assignment on {obj}", line)
                    skey = resolve_save_key(key, line)
                    vc, vt = emit_expr(val)
                    if vt != "int":
                        raise TrophyError("saveData values must be integers", line)
                    lines.append(f'{pad}rt.set_save_int("{c_escape(skey)}", static_cast<std::int64_t>({vc}));')
                elif sk == "if":
                    branches, else_body, _line = s[1], s[2], s[3]
                    for bi, (cond, bbody, bcomment, bline) in enumerate(branches):
                        cc, ct = emit_expr(cond)
                        if ct != "bool":
                            raise TrophyError("non-boolean operand in 'if' condition", bline)
                        kw = "if" if bi == 0 else "} else if"
                        lines.append(f"{pad}{kw} ({cc}) {{")
                        emit_stmts(bbody, indent + 4, bcomment)
                    if else_body is not None:
                        lines.append(f"{pad}}} else {{")
                        emit_stmts(else_body, indent + 4, "")
                    lines.append(f"{pad}}}")
                elif sk == "call_stmt":
                    expr, line = s[1], s[2]
                    callee, args = expr[1], expr[2]
                    if parser.trophy_var and callee == ("dot", parser.trophy_var, "Unlock"):
                        if len(args) != 1:
                            raise TrophyError("Unlock expects 1 argument", line)
                        tid = None
                        a = args[0]
                        if a[0] == "num":
                            tid = a[1]
                        elif a[0] == "var":
                            if a[1] in parser.trophy_consts:
                                tid = parser.trophy_consts[a[1]]
                            elif a[1] in local_consts:
                                tid = local_consts[a[1]]
                        if tid is None:
                            unlock_errors.append(f"line {line}: Unlock() uses unknown constant or non-constant id")
                            lines.append(f"{pad}// invalid Unlock at line {line}")
                        elif not (0 <= tid <= 127):
                            unlock_errors.append(f"line {line}: Unlock({tid}) out of range 0..127")
                            lines.append(f"{pad}// out-of-range Unlock({tid}) at line {line}")
                        elif tid not in trophy_id_to_const:
                            unlock_errors.append(f"line {line}: Unlock({tid}) not defined in TROPHY_* constants")
                            lines.append(f"{pad}// unknown Unlock({tid}) at line {line}")
                        else:
                            hook_tids.add(tid)
                            if branch_comment and tid not in trophy_descs:
                                trophy_descs[tid] = branch_comment
                            lines.append(f"{pad}rt.unlock({tid}u);")
                    elif parser.emu_var and callee == ("dot", parser.emu_var, "SaveConfig"):
                        lines.append(f"{pad}rt.mark_save_dirty();")
                    elif callee == ("var", "print"):
                        warnings.append(f"line {line}: uncommented print() call (untested in source Lua)")
                        if args and args[0][0] == "str":
                            lines.append(f'{pad}rt.debug_log("{c_escape(args[0][1])}");')
                        else:
                            lines.append(f'{pad}rt.debug_log("trophy_hook");')
                    else:
                        raise TrophyError(f"unsupported call statement {callee}", line)

        emit_stmts(body, 12)
        handler_code[fn_name] = "\n".join(lines)

    # Build trophy metadata list
    trophies = []
    for const_name, tid in sorted(parser.trophy_consts.items(), key=lambda kv: kv[1]):
        title = (meta_titles or {}).get(tid) or derive_title(const_name)
        desc = trophy_descs.get(tid, "")
        trophies.append({
            "id": tid,
            "const": const_name,
            "title": title,
            "desc": desc,
        })

    # Build C++ source
    cpp = []
    cpp.append("#include <ps2/achievements.hpp>")
    cpp.append("#include <ps2/cpu.hpp>")
    cpp.append("#include <ps2/state.hpp>")
    cpp.append("")
    cpp.append("#include <cstdint>")
    cpp.append("#include <string>")
    cpp.append("")
    cpp.append("namespace {")
    cpp.append("")
    cpp.append("const ps2::achievements::TrophyDef kTrophyDefs[] = {")
    for t in trophies:
        cpp.append(
            f'    {{{t["id"]}u, "{c_escape(t["const"])}", "{c_escape(t["title"])}", "{c_escape(t["desc"])}"}},'
        )
    cpp.append("};")
    cpp.append("")
    cpp.append("const ps2::achievements::Module::Anchor kTrophyAnchors[] = {")
    for h in sorted(parser.hooks, key=lambda x: x["addr"]):
        cpp.append(f'    {{0x{h["addr"]:08X}u, 0x{h["anchor"]:08X}u}},')
    cpp.append("};")
    cpp.append("")
    cpp.append("struct TrophyTransientState {")
    for fname, (ftype, fval) in transient_fields.items():
        if ftype == "str":
            cpp.append(f'    std::string {fname} = "{c_escape(fval)}";')
        elif ftype == "int":
            cpp.append(f"    std::int64_t {fname} = INT64_C({fval});")
        elif ftype == "bool":
            cpp.append(f"    bool {fname} = {'true' if fval else 'false'};")
    cpp.append("};")
    cpp.append("")
    cpp.append("TrophyTransientState g_state;")
    cpp.append("")
    cpp.append("void reset_transient() {")
    cpp.append("    g_state = TrophyTransientState{};")
    cpp.append("}")
    cpp.append("")
    cpp.append("void serialize_transient(ps2::state::Stream &s) {")
    if not transient_fields:
        cpp.append("    (void)s;")
    else:
        for fname, (ftype, _fval) in transient_fields.items():
            if ftype == "str":
                cpp.append(f"    {{")
                cpp.append(f"        std::uint32_t len = static_cast<std::uint32_t>(g_state.{fname}.size());")
                cpp.append(f"        s.pod(len);")
                cpp.append(f"        if (s.loading()) {{")
                cpp.append(f"            if (len > 4096u) len = 4096u;")
                cpp.append(f"            g_state.{fname}.resize(len);")
                cpp.append(f"        }}")
                cpp.append(f"        if (len > 0u) s.bytes(g_state.{fname}.data(), len);")
                cpp.append(f"    }}")
            else:
                cpp.append(f"    s.pod(g_state.{fname});")
    cpp.append("}")
    cpp.append("")
    cpp.append("void dispatch_hook(ps2::Cpu &c, std::uint32_t pc, ps2::achievements::Runtime &rt) {")
    cpp.append("    (void)c;")
    cpp.append("    (void)rt;")
    cpp.append("    switch (pc) {")
    for h in sorted(parser.hooks, key=lambda x: x["addr"]):
        cpp.append(f'        case 0x{h["addr"]:08X}u: {{')
        cpp.append(handler_code[h["fn"]])
        cpp.append("            break;")
        cpp.append("        }")
    cpp.append("        default:")
    cpp.append("            break;")
    cpp.append("    }")
    cpp.append("}")
    cpp.append("")
    cpp.append("const ps2::achievements::Module kTrophyModule = {")
    cpp.append(f'    "{c_escape(game_id)}",')
    cpp.append("    kTrophyDefs,")
    cpp.append("    sizeof(kTrophyDefs) / sizeof(kTrophyDefs[0]),")
    cpp.append("    kTrophyAnchors,")
    cpp.append("    sizeof(kTrophyAnchors) / sizeof(kTrophyAnchors[0]),")
    cpp.append("    &dispatch_hook,")
    cpp.append("    &reset_transient,")
    cpp.append("    &serialize_transient,")
    cpp.append("};")
    cpp.append("")
    cpp.append("}  // namespace")
    cpp.append("")
    cpp.append("void register_generated_trophies() {")
    cpp.append("    ps2::achievements::register_module(kTrophyModule);")
    cpp.append("}")
    cpp.append("")

    return trophies, "\n".join(cpp), warnings, unlock_errors


def _load_lua(path):
    with open(path, "r", encoding="utf-8-sig") as f:
        source = f.read()
    parser = Parser(source)
    parser.parse()
    return parser


def _find_sibling_patches(image_path):
    d = os.path.dirname(os.path.abspath(image_path))
    candidates = [
        os.path.join(d, "patches.txt"),
        os.path.join(os.path.dirname(d), "patches.txt"),
    ]
    for c in candidates:
        if os.path.isfile(c):
            return c
    return None


# ---------------------------------------------------------------------------
# TRP Unpacker & SFM / Meta Support
# ---------------------------------------------------------------------------

def _parse_sfm_bytes(data, target_dict):
    root = ET.fromstring(data)
    for elem in root.findall(".//trophy"):
        id_str = elem.attrib.get("id")
        if id_str is None:
            continue
        tid = int(id_str)
        entry = target_dict.setdefault(str(tid), {})
        ttype = elem.attrib.get("ttype", "").lower()
        if ttype in GRADE_MAP:
            entry["grade"] = GRADE_MAP[ttype]
        hidden = elem.attrib.get("hidden", "").lower()
        if hidden in ("yes", "true", "1"):
            entry["hidden"] = True
        elif hidden in ("no", "false", "0"):
            entry["hidden"] = False
        name_el = elem.find("name")
        if name_el is not None and name_el.text:
            entry["title"] = name_el.text.strip()
        detail_el = elem.find("detail")
        if detail_el is not None and detail_el.text:
            entry["desc"] = detail_el.text.strip()


def _validate_meta(meta_obj):
    if not isinstance(meta_obj, dict):
        raise TrophyError("trophy_meta.json root must be an object")
    trophies = meta_obj.get("trophies")
    if not isinstance(trophies, dict):
        raise TrophyError("trophy_meta.json missing 'trophies' object")
    for k, v in trophies.items():
        if not isinstance(v, dict):
            raise TrophyError(f"trophy_meta.json entry {k!r} must be an object")
        grade = v.get("grade")
        if grade is not None and str(grade).lower() not in VALID_GRADES:
            raise TrophyError(f"trophy_meta.json entry {k!r} has invalid grade {grade!r}")


def _write_json(path, obj):
    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        json.dump(obj, f, indent=2)
        f.write("\n")


def cmd_inspect(args):
    errors = []
    warnings = []
    trophies = []
    hooks_out = []
    try:
        parser = _load_lua(args.lua)
        trophies, _cpp, warnings, unlock_errors = analyze_and_emit(parser)
        # In inspect mode, Unlock range violations are warnings
        warnings.extend(unlock_errors)
        _serial, _name, elf_bytes = pnach.read_program(args.image)
        for h in parser.hooks:
            actual = elf_read_word(elf_bytes, h["addr"])
            match = (actual is not None and actual == h["anchor"])
            hooks_out.append({
                "addr": f"0x{h['addr']:08X}",
                "anchor": f"0x{h['anchor']:08X}",
                "actual": f"0x{actual:08X}" if actual is not None else None,
                "match": match,
            })
            if not match:
                got_s = f"0x{actual:08X}" if actual is not None else "unmapped"
                errors.append(
                    f"hook {h['fn']} at 0x{h['addr']:08X}: expected 0x{h['anchor']:08X}, got {got_s}"
                )
        sib_patches = _find_sibling_patches(args.image)
        if sib_patches:
            patches = parse_patches_txt(sib_patches)
            errors.extend(check_patch_overlaps(parser.hooks, patches, parser.hook_trophies))
    except (TrophyError, pnach.Problem, OSError) as e:
        errors.append(str(e))

    result = {
        "ok": len(errors) == 0,
        "trophies": trophies,
        "hooks": hooks_out,
        "warnings": warnings,
        "errors": errors,
    }
    if args.json:
        print(json.dumps(result))
    else:
        print(f"ok={result['ok']} trophies={len(trophies)} hooks={len(hooks_out)} errors={len(errors)}")
        for w in warnings:
            print(f"warning: {w}")
        for e in errors:
            print(f"error: {e}")
    return 0 if result["ok"] else 1


def cmd_generate(args):
    try:
        parser = _load_lua(args.lua)
        game_id = os.path.splitext(os.path.basename(args.lua))[0]
        if game_id.endswith("_trophies"):
            game_id = game_id[:-len("_trophies")]
        trophies, cpp, warnings, unlock_errors = analyze_and_emit(parser, game_id=game_id)
        if unlock_errors:
            for e in unlock_errors:
                print(f"trophy_lua: {e}", file=sys.stderr)
            return 1

        _serial, _name, elf_bytes = pnach.read_program(args.elf)
        mismatches = []
        for h in parser.hooks:
            actual = elf_read_word(elf_bytes, h["addr"])
            if actual is None or actual != h["anchor"]:
                got_s = f"0x{actual:08X}" if actual is not None else "unmapped"
                mismatches.append(
                    f"hook {h['fn']} at 0x{h['addr']:08X}: expected 0x{h['anchor']:08X}, got {got_s}"
                )
        if mismatches:
            for m in mismatches:
                print(f"trophy_lua: {m}", file=sys.stderr)
            return 1

        if args.patches:
            patches = parse_patches_txt(args.patches)
            overlaps = check_patch_overlaps(parser.hooks, patches, parser.hook_trophies)
            if overlaps:
                for ov in overlaps:
                    print(f"trophy_lua: {ov}", file=sys.stderr)
                return 1
        else:
            print("patches overlap check skipped (no --patches)", file=sys.stderr)

        os.makedirs(args.out_dir, exist_ok=True)
        hooks_path = os.path.join(args.out_dir, "trophy_hooks.txt")
        cpp_path = os.path.join(args.out_dir, "trophies_generated.cpp")
        with open(hooks_path, "w", encoding="utf-8", newline="\n") as f:
            for h in sorted(parser.hooks, key=lambda x: x["addr"]):
                f.write(f"{h['addr']:08X} {h['anchor']:08X}\n")
        with open(cpp_path, "w", encoding="utf-8", newline="\n") as f:
            f.write(cpp)
        for w in warnings:
            print(f"trophy_lua warning: {w}", file=sys.stderr)
        return 0
    except (TrophyError, pnach.Problem, OSError) as e:
        print(f"trophy_lua: {e}", file=sys.stderr)
        return 1


def cmd_unpack_trp(args):
    trp_path = args.trp or args.trp_pos
    if not trp_path and not args.sfm_dir and not args.meta:
        print("trophy_lua: unpack-trp requires at least one of --trp, --sfm-dir, or --meta", file=sys.stderr)
        return 1

    out_dir = args.out_dir
    icons_dir = os.path.join(out_dir, "icons")
    os.makedirs(out_dir, exist_ok=True)

    icons_extracted = 0
    metadata_encrypted = False
    embedded_sfm = {}
    default_png_data = None
    default_png_00_data = None
    trp_version = None
    platform_label = None

    try:
        if trp_path:
            with open(trp_path, "rb") as f:
                data = f.read()
            actual_len = len(data)
            if actual_len < 0x30:
                raise TrophyError(f"TRP file too small: {actual_len} bytes")
            magic, version, file_size, files_count, element_size, _dev_flag, _sha1 = struct.unpack_from(
                ">IIQIII20s", data, 0
            )
            if magic != TRP_MAGIC:
                raise TrophyError(f"invalid TRP magic 0x{magic:08X} (expected 0x{TRP_MAGIC:08X})")
            if element_size < 64:
                raise TrophyError(f"invalid TRP element_size {element_size} (must be >= 64)")
            if file_size != actual_len:
                raise TrophyError(f"TRP file_size mismatch: header={file_size}, actual={actual_len}")
            trp_version = version
            if version == 1:
                platform_label = "PS3 (v1)"
            elif version == 2:
                platform_label = "PS3/PSVita (v2)"
            elif version == 3:
                platform_label = "PS4 (v3)"
            else:
                platform_label = f"Unknown (v{version})"
            table_offset = 0x60 if version >= 3 else 0x40
            if table_offset + files_count * element_size > actual_len:
                raise TrophyError("TRP entry table exceeds file length")

            for i in range(files_count):
                eo = table_offset + i * element_size
                raw_name, offset, size, flag, _res = struct.unpack_from(">32sQQI12s", data, eo)
                name = raw_name.split(b"\x00", 1)[0].decode("ascii", errors="strict")
                if "/" in name or "\\" in name or ".." in name or not name:
                    raise TrophyError(f"unsafe TRP entry name: {name!r}")
                if offset + size > actual_len:
                    raise TrophyError(f"TRP entry {name!r} out of bounds ({offset}+{size} > {actual_len})")
                payload = data[offset:offset + size]
                upper = name.upper()
                if flag == 0x3 and upper.endswith(".ESFM"):
                    metadata_encrypted = True
                    continue
                if flag != 0:
                    continue
                m = re.fullmatch(r"TROP(\d+)\.PNG", upper)
                if m:
                    if not payload.startswith(PNG_MAGIC):
                        raise TrophyError(f"TRP entry {name!r} is not a valid PNG")
                    tid = int(m.group(1))
                    os.makedirs(icons_dir, exist_ok=True)
                    with open(os.path.join(icons_dir, f"{tid}.png"), "wb") as out_f:
                        out_f.write(payload)
                    icons_extracted += 1
                elif upper == "ICON0.PNG":
                    if not payload.startswith(PNG_MAGIC):
                        raise TrophyError(f"TRP entry {name!r} is not a valid PNG")
                    default_png_data = payload
                elif upper == "ICON0_00.PNG":
                    if not payload.startswith(PNG_MAGIC):
                        raise TrophyError(f"TRP entry {name!r} is not a valid PNG")
                    default_png_00_data = payload
                elif upper in ("TROPCONF.SFM", "TROP.SFM"):
                    _parse_sfm_bytes(payload, embedded_sfm)

            chosen_default = default_png_data if default_png_data is not None else default_png_00_data
            if chosen_default is not None:
                with open(os.path.join(out_dir, "default.png"), "wb") as out_f:
                    out_f.write(chosen_default)

        meta_out_path = os.path.join(out_dir, "trophy_meta.json")
        meta_written = False
        template_written = False

        if args.meta:
            with open(args.meta, "r", encoding="utf-8-sig") as f:
                meta_obj = json.load(f)
            _validate_meta(meta_obj)
            _write_json(meta_out_path, meta_obj)
            meta_written = True
        elif args.sfm_dir:
            sfm_dict = {}
            for fname in sorted(os.listdir(args.sfm_dir)):
                if fname.upper().endswith(".SFM"):
                    with open(os.path.join(args.sfm_dir, fname), "rb") as f:
                        _parse_sfm_bytes(f.read(), sfm_dict)
            _write_json(meta_out_path, {"schema": 1, "trophies": sfm_dict})
            meta_written = True
        elif embedded_sfm:
            _write_json(meta_out_path, {"schema": 1, "trophies": embedded_sfm})
            meta_written = True

        if metadata_encrypted and not meta_written and args.lua and not os.path.exists(meta_out_path):
            parser = _load_lua(args.lua)
            trophies, _cpp, _w, _ue = analyze_and_emit(parser)
            tmpl = {
                "schema": 1,
                "trophies": {
                    str(t["id"]): {
                        "grade": "bronze",
                        "hidden": False,
                        "title": t["title"],
                        "desc": t["desc"],
                    }
                    for t in trophies
                },
            }
            _write_json(os.path.join(out_dir, "trophy_meta.template.json"), tmpl)
            template_written = True

        summary = {
            "ok": True,
            "trp_version": trp_version,
            "platform_label": platform_label,
            "icons_extracted": icons_extracted,
            "metadata_encrypted": metadata_encrypted,
            "meta_written": meta_written,
            "template_written": template_written,
        }
        print(json.dumps(summary))
        return 0
    except (TrophyError, OSError, json.JSONDecodeError, ET.ParseError, UnicodeDecodeError) as e:
        print(f"trophy_lua: {e}", file=sys.stderr)
        return 1


def main(argv=None):
    ap = argparse.ArgumentParser(description="PS2-on-PS4 trophies.lua translator & TRP unpacker")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_ins = sub.add_parser("inspect")
    p_ins.add_argument("--json", action="store_true")
    p_ins.add_argument("lua")
    p_ins.add_argument("image")

    p_gen = sub.add_parser("generate")
    p_gen.add_argument("lua")
    p_gen.add_argument("elf")
    p_gen.add_argument("--out-dir", required=True)
    p_gen.add_argument("--patches")

    p_trp = sub.add_parser("unpack-trp")
    p_trp.add_argument("trp_pos", nargs="?")
    p_trp.add_argument("--trp")
    p_trp.add_argument("--out-dir", required=True)
    p_trp.add_argument("--sfm-dir")
    p_trp.add_argument("--meta")
    p_trp.add_argument("--lua")

    args = ap.parse_args(argv)
    if args.cmd == "inspect":
        return cmd_inspect(args)
    if args.cmd == "generate":
        return cmd_generate(args)
    if args.cmd == "unpack-trp":
        return cmd_unpack_trp(args)
    return 1


if __name__ == "__main__":
    raise SystemExit(main())

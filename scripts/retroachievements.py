#!/usr/bin/env python3
"""RetroAchievements PS2 hash, lookup, fetch, and C++ achievement generator.

Stdlib only, plus importing read_program() from scripts/pnach.py.
"""

import argparse
import hashlib
import json
import os
import re
import sys
import urllib.error
import urllib.parse
import urllib.request

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
if SCRIPT_DIR not in sys.path:
    sys.path.insert(0, SCRIPT_DIR)

import pnach  # noqa: E402

RA_API_BASE = "https://retroachievements.org/API"
RA_CONNECT_URL = "https://retroachievements.org/dorequest.php"
RA_MEDIA_BASE = "https://media.retroachievements.org/Badge"
PS2_CONSOLE_ID = 21
MAX_HASH_BYTES = 64 * 1024 * 1024


class RAError(Exception):
    pass


def c_escape(s):
    return (
        str(s)
        .replace("\\", "\\\\")
        .replace('"', '\\"')
        .replace("\n", "\\n")
        .replace("\r", "\\r")
        .replace("\t", "\\t")
    )


def compute_ps2_hash(path):
    """Compute standard PS2 RetroAchievements MD5 hash:
    MD5(boot_name_ascii + elf_bytes[:64*1024*1024]).
    """
    _serial, boot_name, elf_bytes = pnach.read_program(path)
    name = (boot_name or os.path.basename(path)).strip()
    h = hashlib.md5()
    h.update(name.encode("ascii", errors="ignore"))
    h.update(elf_bytes[:MAX_HASH_BYTES])
    return h.hexdigest()


def map_grade(points=0, true_ratio=0):
    pts = int(points or 0)
    ratio = int(true_ratio or 0)
    if ratio >= 150 or pts >= 50:
        return "platinum"
    if ratio >= 50 or pts >= 25:
        return "gold"
    if ratio >= 15 or pts >= 10:
        return "silver"
    return "bronze"


def _http_get_bytes(url, timeout=30):
    req = urllib.request.Request(
        url,
        headers={"User-Agent": "PS2-native-recomp-retroachievements/1.0"},
    )
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        return resp.read()


def _http_get_json(url, timeout=30):
    raw = _http_get_bytes(url, timeout=timeout)
    return json.loads(raw.decode("utf-8"))


def _http_post_json(url, form_dict, timeout=30):
    data = urllib.parse.urlencode(form_dict).encode("utf-8")
    req = urllib.request.Request(
        url,
        data=data,
        headers={"User-Agent": "PS2-native-recomp/1.0"},
    )
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        return json.loads(resp.read().decode("utf-8"))


def _connect_login(user, password):
    resp = _http_post_json(RA_CONNECT_URL, {"r": "login2", "u": user, "p": password})
    if not resp.get("Success") or not resp.get("Token"):
        raise RAError(str(resp.get("Error") or "RetroAchievements login failed"))
    return str(resp["Token"])


def _connect_gameid(digest):
    q = urllib.parse.quote(digest, safe="")
    resp = _http_get_json(f"{RA_CONNECT_URL}?r=gameid&m={q}")
    return int(resp.get("GameID") or 0)


def _connect_patch(user, token, game_id):
    qs = urllib.parse.urlencode({"r": "patch", "u": user, "t": token, "g": int(game_id)})
    resp = _http_get_json(f"{RA_CONNECT_URL}?{qs}")
    if not resp.get("Success"):
        raise RAError(str(resp.get("Error") or "RetroAchievements patch fetch failed"))
    return resp.get("PatchData") or {}


def _resolve_token(args):
    if getattr(args, "password", None):
        return _connect_login(args.user, args.password)
    tok = getattr(args, "token", None) or getattr(args, "key", None)
    if not tok:
        raise RAError("provide --password or --token (Connect token)")
    return str(tok)


def _normalize_achievements(raw_ach):
    items = []
    if isinstance(raw_ach, dict):
        values = list(raw_ach.values())
    elif isinstance(raw_ach, list):
        values = [
            a for a in raw_ach
            if int(a.get("Flags", 3) or 0) == 3 and int(a.get("ID", 0) or 0) < 101000000
        ]
    else:
        values = []
    values.sort(key=lambda a: (int(a.get("DisplayOrder", 0) or 0), int(a.get("ID", 0) or 0)))
    for idx, a in enumerate(values):
        pts = int(a.get("Points", 0) or 0)
        ratio = int(a.get("TrueRatio", pts) or pts)
        ach_type = a.get("Type") if a.get("Type") is not None else a.get("type")
        items.append({
            "idx": idx,
            "id": int(a.get("ID", idx) or idx),
            "title": str(a.get("Title", "")),
            "description": str(a.get("Description", "")),
            "points": pts,
            "true_ratio": ratio,
            "badge_name": str(a.get("BadgeName", "")),
            "mem_addr": str(a.get("MemAddr", "")),
            "type": str(ach_type or ""),
            "grade": map_grade(pts, ratio),
        })
    return items


def cmd_hash(args):
    try:
        digest = compute_ps2_hash(args.image)
        print(digest)
        return 0
    except (RAError, pnach.Problem, OSError) as e:
        print(f"retroachievements: {e}", file=sys.stderr)
        return 1


def cmd_lookup(args):
    try:
        digest = compute_ps2_hash(args.image)
        token = _resolve_token(args)
        game_id = _connect_gameid(digest)
        if game_id <= 0:
            result = {
                "ok": False,
                "hash": digest,
                "game_id": None,
                "title": "",
                "num_achievements": 0,
                "points": 0,
                "retro_points": 0,
                "image_icon": "",
                "achievements": [],
                "token": token,
                "error": f"no RetroAchievements PS2 game found for hash {digest}",
            }
            if args.json:
                print(json.dumps(result))
            else:
                print(result["error"], file=sys.stderr)
            return 1

        patch = _connect_patch(args.user, token, game_id)
        achievements = _normalize_achievements(patch.get("Achievements") or [])
        points = sum(a["points"] for a in achievements)
        retro_points = sum(a["true_ratio"] for a in achievements)
        result = {
            "ok": True,
            "hash": digest,
            "game_id": game_id,
            "title": str(patch.get("Title") or ""),
            "num_achievements": len(achievements),
            "points": points,
            "retro_points": retro_points,
            "image_icon": str(patch.get("ImageIcon") or ""),
            "token": token,
            "achievements": achievements,
        }
        if args.json:
            print(json.dumps(result))
        else:
            print(f"{result['game_id']} {result['title']} ({result['num_achievements']} achievements, {points} pts)")
        return 0
    except (RAError, pnach.Problem, OSError, urllib.error.URLError, json.JSONDecodeError) as e:
        err = {"ok": False, "error": str(e)}
        if args.json:
            print(json.dumps(err))
        else:
            print(f"retroachievements: {e}", file=sys.stderr)
        return 1


def cmd_fetch(args):
    try:
        token = _resolve_token(args)
        patch = _connect_patch(args.user, token, int(args.game_id))
        achievements = _normalize_achievements(patch.get("Achievements") or [])

        out_dir = args.out_dir
        icons_dir = os.path.join(out_dir, "icons")
        os.makedirs(icons_dir, exist_ok=True)

        icons_downloaded = 0
        trophies_meta = {}
        for a in achievements:
            idx = a["idx"]
            badge = a["badge_name"]
            if badge:
                badge_url = f"{RA_MEDIA_BASE}/{urllib.parse.quote(badge, safe='')}.png"
                try:
                    png_data = _http_get_bytes(badge_url)
                    with open(os.path.join(icons_dir, f"{idx}.png"), "wb") as f:
                        f.write(png_data)
                    icons_downloaded += 1
                except (OSError, urllib.error.URLError):
                    pass
            trophies_meta[str(idx)] = {
                "grade": a["grade"],
                "hidden": False,
                "title": a["title"],
                "desc": a["description"],
                "points": a["points"],
                "true_ratio": a["true_ratio"],
                "ra_id": a["id"],
            }

        meta_obj = {
            "schema": 1,
            "source": "retroachievements",
            "game_id": int(args.game_id),
            "title": str(patch.get("Title") or ""),
            "trophies": trophies_meta,
        }
        ra_set = {
            "schema": 1,
            "game_id": int(args.game_id),
            "title": str(patch.get("Title") or ""),
            "points": sum(a["points"] for a in achievements),
            "retro_points": sum(a["true_ratio"] for a in achievements),
            "achievements": achievements,
        }

        with open(os.path.join(out_dir, "trophy_meta.json"), "w", encoding="utf-8", newline="\n") as f:
            json.dump(meta_obj, f, indent=2)
            f.write("\n")
        with open(os.path.join(out_dir, "ra_set.json"), "w", encoding="utf-8", newline="\n") as f:
            json.dump(ra_set, f, indent=2)
            f.write("\n")

        result = {
            "ok": True,
            "game_id": int(args.game_id),
            "title": ra_set["title"],
            "num_achievements": len(achievements),
            "icons_downloaded": icons_downloaded,
            "out_dir": out_dir,
        }
        if args.json:
            print(json.dumps(result))
        else:
            print(f"fetched {len(achievements)} achievements ({icons_downloaded} icons) to {out_dir}")
        return 0
    except (RAError, OSError, urllib.error.URLError, json.JSONDecodeError) as e:
        err = {"ok": False, "error": str(e)}
        if args.json:
            print(json.dumps(err))
        else:
            print(f"retroachievements: {e}", file=sys.stderr)
        return 1


# ---------------------------------------------------------------------------
# RetroAchievements MemAddr Parser & C++ Codegen
# ---------------------------------------------------------------------------

_ALT_SPLIT_RE = re.compile(r"(?<!0x)S")
_COND_OP_RE = re.compile(r"(<=|>=|!=|=|<|>)")
_MOD_OP_RE = re.compile(r"([*/&^+\-%])")
_MEM_OP_RE = re.compile(r"^(d|p|b|~)?0x([HhWwXxLlUuMmNnOoPpQqRrSsTtKkIiJjGg ]?)([0-9a-fA-F]+)$")
_FMEM_OP_RE = re.compile(r"^(d|p|b|~)?f([FB])([0-9a-fA-F]+)$")
_FLIT_OP_RE = re.compile(r"^f([+-]?(?:\d+(?:\.\d*)?|\.\d+)(?:[eE][+-]?\d+)?)$")
_LIT_OP_RE = re.compile(r"^(?:0x([0-9a-fA-F]+)|h([0-9a-fA-F]+)|(\d+))$")
_HIT_SUFFIX_RE = re.compile(r"(?:\.(\d+)\.|\((\d+)\))$")
_BIT_SIZE_MAP = {"M": 0, "N": 1, "O": 2, "P": 3, "Q": 4, "R": 5, "S": 6, "T": 7}
_SIZE_MASK_MAP = {
    "H": "0xFFu", " ": "0xFFFFu", "I": "0xFFFFu", "W": "0x00FFFFFFu", "J": "0x00FFFFFFu",
    "X": "0xFFFFFFFFu", "G": "0xFFFFFFFFu", "L": "0x0Fu", "U": "0x0Fu", "K": "0xFFu",
    "M": "1u", "N": "1u", "O": "1u", "P": "1u", "Q": "1u", "R": "1u", "S": "1u", "T": "1u",
}


def _parse_operand(tok):
    tok = tok.strip()
    if tok.lower() == "{recall}":
        return ("recall",)
    m_fmem = _FMEM_OP_RE.match(tok)
    if m_fmem:
        prefix = m_fmem.group(1) or ""
        size_ch = m_fmem.group(2).upper()
        addr = int(m_fmem.group(3), 16)
        return ("mem", prefix, size_ch, addr)
    m_flit = _FLIT_OP_RE.match(tok)
    if m_flit:
        return ("flit", float(m_flit.group(1)))
    m = _MEM_OP_RE.match(tok)
    if m:
        prefix = m.group(1) or ""
        size_ch = (m.group(2) or " ").upper()
        if size_ch == "":
            size_ch = " "
        addr = int(m.group(3), 16)
        return ("mem", prefix, size_ch, addr)
    m_lit = _LIT_OP_RE.match(tok)
    if m_lit:
        if m_lit.group(1) is not None:
            val = int(m_lit.group(1), 16)
        elif m_lit.group(2) is not None:
            val = int(m_lit.group(2), 16)
        else:
            val = int(m_lit.group(3), 10)
        return ("lit", val)
    return None


def _is_float_operand(op):
    if op is None:
        return False
    return op[0] == "flit" or (op[0] == "mem" and op[2] in ("F", "B"))


def parse_mem_addr(mem_addr):
    """Parse an RA MemAddr string into list of groups (core + alt groups).
    Each group is a list of conditions: (flag, lhs, op, rhs, hit_target)
    where flag is one of '', 'R', 'P', 'A', 'B', 'N', 'O', 'C', 'D', 'Z'.
    If a group contains an unsupported flag or unparseable clause, never
    silently drop it (which causes false unlocks); skip the achievement if
    it is in the core group, or omit that alt group.
    """
    if not mem_addr or not str(mem_addr).strip():
        return []
    groups = []
    for g_idx, raw_group in enumerate(_ALT_SPLIT_RE.split(str(mem_addr))):
        raw_group = raw_group.strip()
        if not raw_group:
            continue
        conds = []
        invalid = False
        for raw_cond in raw_group.split("_"):
            c = raw_cond.strip()
            if not c:
                continue
            flag = ""
            if ":" in c:
                prefix, rest = c.split(":", 1)
                pu = prefix.upper()
                if pu in ("R", "P", "A", "B", "N", "O", "C", "D", "Z", "I", "K"):
                    flag = pu
                    c = rest.strip()
                elif pu in ("T", "M", "Q", "G"):
                    flag = ""
                    c = rest.strip()
                else:
                    invalid = True
                    break
            hit_target = 0
            m_hit = _HIT_SUFFIX_RE.search(c)
            if m_hit:
                hit_target = int(m_hit.group(1) or m_hit.group(2))
                c = c[:m_hit.start()].strip()
            if flag in ("A", "B", "I", "K"):
                m_mod = _MOD_OP_RE.search(c)
                if m_mod:
                    mod_op = m_mod.group(1)
                    lhs = _parse_operand(c[:m_mod.start()])
                    rhs = _parse_operand(c[m_mod.end():])
                    if lhs is None or rhs is None:
                        invalid = True
                        break
                    conds.append((flag, lhs, mod_op, rhs, hit_target))
                else:
                    lhs = _parse_operand(c)
                    if lhs is None:
                        invalid = True
                        break
                    conds.append((flag, lhs, "", None, hit_target))
                continue
            m = _COND_OP_RE.search(c)
            if not m:
                invalid = True
                break
            op = m.group(1)
            lhs = _parse_operand(c[:m.start()])
            rhs = _parse_operand(c[m.end():])
            if lhs is None or rhs is None:
                invalid = True
                break
            conds.append((flag, lhs, op, rhs, hit_target))
        if invalid:
            if g_idx == 0:
                return []
            continue
        groups.append(conds)
    return groups


def _collect_tracked_addrs(groups):
    deltas = {}
    priors = {}
    for g in groups:
        for _flag, lhs, _op, rhs, _hit in g:
            for side in (lhs, rhs):
                if side is not None and side[0] == "mem":
                    if side[1] == "d":
                        deltas[(side[2], side[3])] = True
                    elif side[1] == "p":
                        priors[(side[2], side[3])] = True
    return sorted(deltas.keys()), sorted(priors.keys())


def _emit_peek_raw_cpp(size_code, addr, addr_off=None):
    """Emit a uint32_t expression reading raw memory (for F/B, returns raw IEEE-754 bits)."""
    sc = (size_code or " ").upper()
    addr_expr = f"(0x{addr:08X}u + {addr_off})" if addr_off else f"0x{addr:08X}u"
    if sc == "H":
        return f"static_cast<std::uint32_t>(ps2::achievements::peek8({addr_expr}))"
    if sc in ("X", "F"):
        return f"static_cast<std::uint32_t>(ps2::achievements::peek32({addr_expr}))"
    if sc == "G":
        return f"ra_bswap32(ps2::achievements::peek32({addr_expr}))"
    if sc == "B":
        return f"ra_bswap32(ps2::achievements::peek32({addr_expr}))"
    if sc == "I":
        return f"ra_bswap16(ps2::achievements::peek16({addr_expr}))"
    if sc == "J":
        return f"(ra_bswap32(ps2::achievements::peek32({addr_expr})) >> 8)"
    if sc == "W":
        return f"(static_cast<std::uint32_t>(ps2::achievements::peek32({addr_expr})) & 0x00FFFFFFu)"
    if sc == "L":
        return f"(static_cast<std::uint32_t>(ps2::achievements::peek8({addr_expr})) & 0x0Fu)"
    if sc == "U":
        return f"((static_cast<std::uint32_t>(ps2::achievements::peek8({addr_expr})) >> 4) & 0x0Fu)"
    if sc in _BIT_SIZE_MAP:
        bit = _BIT_SIZE_MAP[sc]
        if bit == 0:
            return f"(static_cast<std::uint32_t>(ps2::achievements::peek8({addr_expr})) & 1u)"
        return f"((static_cast<std::uint32_t>(ps2::achievements::peek8({addr_expr})) >> {bit}) & 1u)"
    if sc == "K":
        return f"ra_popcount8(ps2::achievements::peek8({addr_expr}))"
    return f"static_cast<std::uint32_t>(ps2::achievements::peek16({addr_expr}))"


def _emit_operand_cpp(op, delta_index, prior_index, as_float=False, addr_off=None):
    if op[0] == "recall":
        return "static_cast<float>(ra_recall)" if as_float else "ra_recall"
    if op[0] == "lit":
        if as_float:
            return f"static_cast<float>(UINT32_C({op[1]}))"
        return f"UINT32_C({op[1]})"
    if op[0] == "flit":
        val = repr(float(op[1]))
        return f"static_cast<float>({val})"
    _kind, prefix, size_code, addr = op
    if prefix == "d":
        idx = delta_index[(size_code, addr)]
        raw = f"g_prev[{idx}]"
    elif prefix == "p":
        idx = prior_index[(size_code, addr)]
        raw = f"g_prior[{idx}]"
    else:
        raw = _emit_peek_raw_cpp(size_code, addr, addr_off=addr_off)
        if prefix == "b":
            raw = f"ra_bcd({raw})"
        elif prefix == "~":
            mask = _SIZE_MASK_MAP.get(size_code.upper(), "0xFFFFFFFFu")
            raw = f"ra_invert({raw}, {mask})"
    if size_code in ("F", "B"):
        return f"ra_u32_to_f32({raw})"
    if as_float:
        return f"static_cast<float>({raw})"
    return raw


def _emit_mod_cpp(lhs, mod_op, rhs, delta_index, prior_index, addr_off=None):
    lc = _emit_operand_cpp(lhs, delta_index, prior_index, as_float=False, addr_off=addr_off)
    if not mod_op or rhs is None:
        return lc
    rc = _emit_operand_cpp(rhs, delta_index, prior_index, as_float=False, addr_off=addr_off)
    if mod_op == "/":
        return f"(({rc}) ? (({lc}) / ({rc})) : UINT32_C(0))"
    if mod_op == "%":
        return f"(({rc}) ? (({lc}) % ({rc})) : UINT32_C(0))"
    return f"(({lc}) {mod_op} ({rc}))"


def _emit_cond_cpp(lhs, op, rhs, delta_index, prior_index, add_sources=None, addr_off=None):
    cpp_op = "==" if op == "=" else op
    use_float = _is_float_operand(lhs) or _is_float_operand(rhs)
    if add_sources:
        for _sf, slhs, _mop, _mrhs in add_sources:
            if _is_float_operand(slhs) or _is_float_operand(_mrhs):
                use_float = True
                break
    lc = _emit_operand_cpp(lhs, delta_index, prior_index, as_float=use_float, addr_off=addr_off)
    if add_sources:
        terms = []
        for sf, slhs, mop, mrhs in add_sources:
            if mop and mrhs is not None and not use_float:
                se = _emit_mod_cpp(slhs, mop, mrhs, delta_index, prior_index, addr_off=addr_off)
            elif mop and mrhs is not None and use_float:
                sl = _emit_operand_cpp(slhs, delta_index, prior_index, as_float=True, addr_off=addr_off)
                sr = _emit_operand_cpp(mrhs, delta_index, prior_index, as_float=True, addr_off=addr_off)
                if mop == "/":
                    se = f"(({sr} != 0.0f) ? ({sl} / {sr}) : 0.0f)"
                elif mop in ("*", "+", "-"):
                    se = f"({sl} {mop} {sr})"
                else:
                    se = sl
            else:
                se = _emit_operand_cpp(slhs, delta_index, prior_index, as_float=use_float, addr_off=addr_off)
            terms.append(("+" if sf == "A" else "-", se))
        acc = lc
        for sign, se in terms:
            if use_float:
                acc = f"({acc} {sign} {se})"
            else:
                acc = f"static_cast<std::uint32_t>({acc} {sign} {se})"
        lc = acc
    rc = _emit_operand_cpp(rhs, delta_index, prior_index, as_float=use_float, addr_off=addr_off)
    return f"({lc} {cpp_op} {rc})"


def _group_needs_stateful_eval(groups, ach_hit_slots):
    if ach_hit_slots:
        return True
    for gi, g in enumerate(groups):
        for flag, _l, _o, _r, _ht in g:
            if flag in ("C", "D", "Z", "I", "K"):
                return True
            if gi > 0 and flag == "R":
                return True
    return False


def _emit_group_eval(cpp, pad, g, gi, ach_hit_slots, all_deltas, all_priors, collect_resets_var=None):
    """Emit sequential rcheevos-compliant evaluation for a single condition group.
    Returns (normal_exprs, pause_exprs, reset_exprs).
    """
    normal_exprs = []
    pause_exprs = []
    reset_exprs = []

    has_addr = any(flag == "I" for flag, _l, _o, _r, _ht in g)
    has_recall = any(flag == "K" for flag, _l, _o, _r, _ht in g)
    addr_var = f"ra_addr_{gi}" if has_addr else None
    if has_addr:
        cpp.append(f"{pad}std::uint32_t {addr_var} = 0u;")
    if has_recall:
        cpp.append(f"{pad}std::uint32_t ra_recall = 0u;")

    add_sources = []
    chain_expr = None
    chain_op = None  # "&&" for N:, "||" for O:
    add_hit_terms = []  # list of ("+"|"-", slot)
    reset_next_var = None
    addr_active = False

    for ci, (flag, lhs, op, rhs, ht) in enumerate(g):
        eff_off = addr_var if (has_addr and addr_active) else None
        if flag == "I":
            inc = _emit_mod_cpp(lhs, op, rhs, all_deltas, all_priors, addr_off=eff_off)
            if addr_active:
                cpp.append(f"{pad}{addr_var} = static_cast<std::uint32_t>({addr_var} + ({inc}));")
            else:
                cpp.append(f"{pad}{addr_var} = static_cast<std::uint32_t>({inc});")
            addr_active = True
            continue
        if flag == "K":
            val = _emit_mod_cpp(lhs, op, rhs, all_deltas, all_priors, addr_off=eff_off)
            cpp.append(f"{pad}ra_recall = static_cast<std::uint32_t>({val});")
            add_sources = []
            addr_active = False
            continue
        if flag in ("A", "B"):
            add_sources.append((flag, lhs, op, rhs))
            addr_active = False
            continue

        raw_cond = _emit_cond_cpp(lhs, op, rhs, all_deltas, all_priors, add_sources or None, addr_off=eff_off)
        add_sources = []
        addr_active = False

        if chain_expr is not None:
            eff_cond = f"({chain_expr} {chain_op} {raw_cond})"
            chain_expr = None
            chain_op = None
        else:
            eff_cond = raw_cond

        slot = ach_hit_slots.get((gi, ci))

        if flag in ("N", "O"):
            if slot is not None:
                if reset_next_var:
                    cpp.append(f"{pad}if ({reset_next_var}) {{ g_hits[{slot}] = 0u; }} else if ({eff_cond} && g_hits[{slot}] < UINT32_C({ht})) {{ ++g_hits[{slot}]; }}")
                else:
                    cpp.append(f"{pad}if ({eff_cond} && g_hits[{slot}] < UINT32_C({ht})) ++g_hits[{slot}];")
                res_expr = f"(g_hits[{slot}] >= UINT32_C({ht}))"
            else:
                res_expr = eff_cond
            chain_expr = res_expr
            chain_op = "&&" if flag == "N" else "||"
            continue

        if flag == "Z":
            if slot is not None:
                if reset_next_var:
                    cpp.append(f"{pad}if ({reset_next_var}) {{ g_hits[{slot}] = 0u; }} else if ({eff_cond} && g_hits[{slot}] < UINT32_C({ht})) {{ ++g_hits[{slot}]; }}")
                else:
                    cpp.append(f"{pad}if ({eff_cond} && g_hits[{slot}] < UINT32_C({ht})) ++g_hits[{slot}];")
                z_expr = f"(g_hits[{slot}] >= UINT32_C({ht}))"
            else:
                z_expr = eff_cond
            rvar = f"ra_rnext_{gi}_{ci}"
            cpp.append(f"{pad}const bool {rvar} = {z_expr};")
            reset_next_var = rvar
            continue

        if flag in ("C", "D"):
            # C: (AddHits) and D: (SubHits) always have a hit slot.
            cap = f" && g_hits[{slot}] < UINT32_C({ht})" if ht > 0 else ""
            if reset_next_var:
                cpp.append(f"{pad}if ({reset_next_var}) {{ g_hits[{slot}] = 0u; }} else if ({eff_cond}{cap}) {{ ++g_hits[{slot}]; }}")
            else:
                cpp.append(f"{pad}if ({eff_cond}{cap}) ++g_hits[{slot}];")
            add_hit_terms.append(("+" if flag == "C" else "-", slot))
            continue

        # Terminal condition: '', 'R', or 'P'
        if slot is not None or add_hit_terms:
            if slot is not None:
                if reset_next_var:
                    cpp.append(f"{pad}if ({reset_next_var}) {{ g_hits[{slot}] = 0u; }} else if ({eff_cond} && g_hits[{slot}] < UINT32_C({ht})) {{ ++g_hits[{slot}]; }}")
                else:
                    cpp.append(f"{pad}if ({eff_cond} && g_hits[{slot}] < UINT32_C({ht})) ++g_hits[{slot}];")
            if add_hit_terms:
                total_expr = f"static_cast<std::int64_t>(g_hits[{slot}])" if slot is not None else "INT64_C(0)"
                for sign, hslot in add_hit_terms:
                    total_expr = f"({total_expr} {sign} static_cast<std::int64_t>(g_hits[{hslot}]))"
                term_expr = f"({total_expr} >= INT64_C({ht}))" if ht > 0 else f"({total_expr} > INT64_C(0))"
                add_hit_terms = []
            else:
                term_expr = f"(g_hits[{slot}] >= UINT32_C({ht}))"
        else:
            term_expr = eff_cond

        reset_next_var = None

        if flag == "R":
            reset_exprs.append(term_expr)
        elif flag == "P":
            pause_exprs.append(term_expr)
        else:
            normal_exprs.append(term_expr)

    return normal_exprs, pause_exprs, reset_exprs


def generate_cpp(ra_set):
    game_id = f"ra_{ra_set.get('game_id', 'set')}"
    achievements = ra_set.get("achievements") or []

    parsed = []
    all_deltas = {}
    all_priors = {}
    hit_count = 0
    uses_float = False
    uses_popcount = False
    for a in achievements:
        idx = int(a.get("idx", len(parsed)))
        groups = parse_mem_addr(a.get("mem_addr", ""))
        deltas, priors = _collect_tracked_addrs(groups)
        for key in deltas:
            if key not in all_deltas:
                all_deltas[key] = len(all_deltas)
        for key in priors:
            if key not in all_priors:
                all_priors[key] = len(all_priors)
        ach_hit_slots = {}
        for gi, g in enumerate(groups):
            for ci, (f, l, _o, r, ht) in enumerate(g):
                if ht > 0 or f in ("C", "D"):
                    ach_hit_slots[(gi, ci)] = hit_count
                    hit_count += 1
                for side in (l, r):
                    if _is_float_operand(side):
                        uses_float = True
                    if side is not None and side[0] == "mem" and side[2] == "K":
                        uses_popcount = True
        parsed.append((idx, a, groups, ach_hit_slots))

    delta_list = sorted(all_deltas.items(), key=lambda kv: kv[1])
    prior_list = sorted(all_priors.items(), key=lambda kv: kv[1])
    needs_prev_valid = bool(delta_list or prior_list)

    cpp = []
    cpp.append("#include <ps2/achievements.hpp>")
    cpp.append("#include <ps2/cpu.hpp>")
    cpp.append("#include <ps2/state.hpp>")
    cpp.append("")
    cpp.append("#include <cstdint>")
    if uses_float:
        cpp.append("#include <cstring>")
    cpp.append("")
    cpp.append("namespace {")
    cpp.append("")
    if uses_float:
        cpp.append("inline float ra_u32_to_f32(std::uint32_t bits) {")
        cpp.append("    float f = 0.0f;")
        cpp.append("    std::memcpy(&f, &bits, sizeof(f));")
        cpp.append("    return f;")
        cpp.append("}")
        cpp.append("")
    if uses_popcount:
        cpp.append("inline std::uint32_t ra_popcount8(std::uint8_t v) {")
        cpp.append("    std::uint32_t c = 0u;")
        cpp.append("    while (v != 0u) {")
        cpp.append("        c += static_cast<std::uint32_t>(v & 1u);")
        cpp.append("        v >>= 1u;")
        cpp.append("    }")
        cpp.append("    return c;")
        cpp.append("}")
        cpp.append("")
    cpp.append("[[maybe_unused]] inline std::uint32_t ra_bcd(std::uint32_t v) {")
    cpp.append("    std::uint32_t out = 0u, mult = 1u;")
    cpp.append("    for (int i = 0; i < 8; ++i) { out += (v & 0xFu) * mult; v >>= 4u; mult *= 10u; }")
    cpp.append("    return out;")
    cpp.append("}")
    cpp.append("[[maybe_unused]] inline std::uint32_t ra_invert(std::uint32_t v, std::uint32_t mask) { return (~v) & mask; }")
    cpp.append("[[maybe_unused]] inline std::uint32_t ra_bswap16(std::uint16_t v) { return static_cast<std::uint32_t>(((v & 0xFFu) << 8) | ((v >> 8) & 0xFFu)); }")
    cpp.append("[[maybe_unused]] inline std::uint32_t ra_bswap32(std::uint32_t v) { return ((v & 0xFFu) << 24) | ((v & 0xFF00u) << 8) | ((v >> 8) & 0xFF00u) | ((v >> 24) & 0xFFu); }")
    cpp.append("")
    cpp.append("const ps2::achievements::TrophyDef kTrophyDefs[] = {")
    for idx, a, _groups, _hits in parsed:
        const_name = f"RA_{a.get('id', idx)}"
        title = c_escape(a.get("title", ""))
        desc = c_escape(a.get("description", ""))
        cpp.append(f'    {{{idx}u, "{const_name}", "{title}", "{desc}"}},')
    cpp.append("};")
    cpp.append("")
    if delta_list:
        cpp.append(f"std::uint32_t g_prev[{len(delta_list)}] = {{}};")
    if prior_list:
        cpp.append(f"std::uint32_t g_prior[{len(prior_list)}] = {{}};")
        cpp.append(f"std::uint32_t g_prior_prev[{len(prior_list)}] = {{}};")
    if hit_count > 0:
        cpp.append(f"std::uint32_t g_hits[{hit_count}] = {{}};")
    cpp.append("bool g_prev_valid = false;")
    cpp.append("")
    cpp.append("void reset_transient() {")
    if delta_list:
        cpp.append(f"    for (std::size_t i = 0; i < {len(delta_list)}u; ++i) g_prev[i] = 0u;")
    if prior_list:
        cpp.append(f"    for (std::size_t i = 0; i < {len(prior_list)}u; ++i) {{ g_prior[i] = 0u; g_prior_prev[i] = 0u; }}")
    if hit_count > 0:
        cpp.append(f"    for (std::size_t i = 0; i < {hit_count}u; ++i) g_hits[i] = 0u;")
    cpp.append("    g_prev_valid = false;")
    cpp.append("}")
    cpp.append("")
    cpp.append("void serialize_transient(ps2::state::Stream &s) {")
    cpp.append("    s.pod(g_prev_valid);")
    if delta_list:
        cpp.append(f"    for (std::size_t i = 0; i < {len(delta_list)}u; ++i) s.pod(g_prev[i]);")
    if prior_list:
        cpp.append(f"    for (std::size_t i = 0; i < {len(prior_list)}u; ++i) s.pod(g_prior[i]);")
        cpp.append(f"    for (std::size_t i = 0; i < {len(prior_list)}u; ++i) s.pod(g_prior_prev[i]);")
    if hit_count > 0:
        cpp.append(f"    for (std::size_t i = 0; i < {hit_count}u; ++i) s.pod(g_hits[i]);")
    cpp.append("}")
    cpp.append("")
    cpp.append("void dispatch_hook(ps2::Cpu &, std::uint32_t, ps2::achievements::Runtime &) {}")
    cpp.append("")
    cpp.append("void on_vblank(ps2::achievements::Runtime &rt) {")
    cpp.append("    (void)rt;")
    if needs_prev_valid:
        cpp.append("    if (g_prev_valid) {")
        pad = "        "
    else:
        pad = "    "

    for idx, a, groups, ach_hit_slots in parsed:
        if not groups:
            continue
        core = groups[0]
        alts = groups[1:]
        has_any_normal = any(c[0] not in ("R", "P", "A", "B") for c in core) or bool(alts)
        if not has_any_normal:
            continue

        cpp.append(f"{pad}// RA #{a.get('id', idx)}: {c_escape(a.get('title', ''))}")
        cpp.append(f"{pad}{{")
        ip = pad + "    "

        # Evaluate core group
        core_norm, core_pause, core_reset = _emit_group_eval(
            cpp, ip, core, 0, ach_hit_slots, all_deltas, all_priors
        )
        all_resets = list(core_reset)

        # Evaluate alt groups
        alt_conds = []
        for ag_idx, ag in enumerate(alts, start=1):
            anorm, apause, areset = _emit_group_eval(
                cpp, ip, ag, ag_idx, ach_hit_slots, all_deltas, all_priors
            )
            all_resets.extend(areset)
            if not anorm:
                continue
            expr = "(" + " && ".join(anorm) + ")"
            if apause:
                expr = f"(!({' || '.join(apause)}) && {expr})"
            alt_conds.append(expr)

        # Cross-group ResetIf: zeroes all hit counts for this achievement and suppresses unlock this frame
        if all_resets:
            cpp.append(f"{ip}if ({' || '.join(all_resets)}) {{")
            for slot in sorted(ach_hit_slots.values()):
                cpp.append(f"{ip}    g_hits[{slot}] = 0u;")
            cpp.append(f"{ip}}} else {{")
            body_pad = ip + "    "
        else:
            body_pad = ip

        core_cond = " && ".join(core_norm) if core_norm else "true"
        full_cond = core_cond
        if alt_conds:
            full_cond = f"({core_cond}) && (" + " || ".join(alt_conds) + ")"

        if core_pause:
            cpp.append(f"{body_pad}if (!({' || '.join(core_pause)})) {{")
            cpp.append(f"{body_pad}    if ({full_cond}) rt.unlock({idx}u);")
            cpp.append(f"{body_pad}}}")
        else:
            cpp.append(f"{body_pad}if ({full_cond}) rt.unlock({idx}u);")

        if all_resets:
            cpp.append(f"{ip}}}")
        cpp.append(f"{pad}}}")

    if needs_prev_valid:
        cpp.append("    }")
        for (size_code, addr), slot in delta_list:
            cpp.append(f"    g_prev[{slot}] = {_emit_peek_raw_cpp(size_code, addr)};")
        for (size_code, addr), slot in prior_list:
            cpp.append(f"    {{ const std::uint32_t cur = {_emit_peek_raw_cpp(size_code, addr)}; if (g_prev_valid && cur != g_prior_prev[{slot}]) g_prior[{slot}] = g_prior_prev[{slot}]; g_prior_prev[{slot}] = cur; }}")
    cpp.append("    g_prev_valid = true;")
    cpp.append("}")
    cpp.append("")
    cpp.append("const ps2::achievements::Module kTrophyModule = {")
    cpp.append(f'    "{c_escape(game_id)}",')
    cpp.append("    kTrophyDefs,")
    cpp.append("    sizeof(kTrophyDefs) / sizeof(kTrophyDefs[0]),")
    cpp.append("    nullptr,")
    cpp.append("    0u,")
    cpp.append("    &dispatch_hook,")
    cpp.append("    &reset_transient,")
    cpp.append("    &serialize_transient,")
    cpp.append("    &on_vblank,")
    cpp.append("};")
    cpp.append("")
    cpp.append("}  // namespace")
    cpp.append("")
    cpp.append("void register_generated_trophies() {")
    cpp.append("    ps2::achievements::register_module(kTrophyModule);")
    cpp.append("}")
    cpp.append("")
    return "\n".join(cpp)


def cmd_generate(args):
    try:
        with open(args.ra_set, "r", encoding="utf-8-sig") as f:
            ra_set = json.load(f)
        cpp = generate_cpp(ra_set)
        os.makedirs(args.out_dir, exist_ok=True)
        out_path = os.path.join(args.out_dir, "trophies_generated.cpp")
        with open(out_path, "w", encoding="utf-8", newline="\n") as f:
            f.write(cpp)
        return 0
    except (RAError, OSError, json.JSONDecodeError) as e:
        print(f"retroachievements: {e}", file=sys.stderr)
        return 1


def main(argv=None):
    ap = argparse.ArgumentParser(description="RetroAchievements PS2 hash, lookup, fetch, and C++ generator")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_hash = sub.add_parser("hash")
    p_hash.add_argument("image")

    p_lookup = sub.add_parser("lookup")
    p_lookup.add_argument("--json", action="store_true")
    p_lookup.add_argument("--user", required=True)
    p_lookup.add_argument("--key", default="")
    p_lookup.add_argument("--token", default="")
    p_lookup.add_argument("--password", default="")
    p_lookup.add_argument("image")

    p_fetch = sub.add_parser("fetch")
    p_fetch.add_argument("--json", action="store_true")
    p_fetch.add_argument("--user", required=True)
    p_fetch.add_argument("--key", default="")
    p_fetch.add_argument("--token", default="")
    p_fetch.add_argument("--password", default="")
    p_fetch.add_argument("--game-id", required=True)
    p_fetch.add_argument("--out-dir", required=True)

    p_gen = sub.add_parser("generate")
    p_gen.add_argument("ra_set")
    p_gen.add_argument("--out-dir", required=True)

    args = ap.parse_args(argv)
    if args.cmd == "hash":
        return cmd_hash(args)
    if args.cmd == "lookup":
        return cmd_lookup(args)
    if args.cmd == "fetch":
        return cmd_fetch(args)
    if args.cmd == "generate":
        return cmd_generate(args)
    return 1


if __name__ == "__main__":
    raise SystemExit(main())

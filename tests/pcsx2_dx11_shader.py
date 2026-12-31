"""Does the Direct3D 11 pixel shader of PCSX2's renderer compile in every pass that uses destination alpha by primitive ID?

The first pass (PS_DATE 1 or 2) writes no second colour, but Direct3D 11 compiles it with the draw's own PS_NO_COLOR1. PCSX2's file asked
only for that macro, so a draw with two-source blending gave "error X3018: invalid subscript 'c1'" and the pass was left out. An update of
pcsx2-gs/ from PCSX2 would bring that back.

Only the shader's text goes through Windows' own compiler (d3dcompiler_47.dll): no game, no graphics card, no window, about a second.
Usage: python tests/pcsx2_dx11_shader.py [<another tfx.fx>]
"""
import ctypes
import os
import re
import sys

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "pcsx2-gs")

# name of the case, macros that differ from 0
CASES = [
    ("first pass, date 1, two-source blending", {"PS_DATE": 1, "PS_NO_COLOR1": 0}),
    ("first pass, date 2, two-source blending", {"PS_DATE": 2, "PS_NO_COLOR1": 0}),
    ("first pass, date 1, plain blending", {"PS_DATE": 1, "PS_NO_COLOR1": 1}),
    ("second pass, two-source blending", {"PS_DATE": 3, "PS_NO_COLOR1": 0}),
    ("second pass, plain blending", {"PS_DATE": 3, "PS_NO_COLOR1": 1}),
    ("normal draw, two-source blending", {"PS_NO_COLOR1": 0}),
    ("normal draw, plain blending", {"PS_NO_COLOR1": 1}),
    ("normal draw with a texture, two-source blending", {"PS_NO_COLOR1": 0, "PS_TFX": 1, "PS_TCC": 1, "PS_FST": 1}),
]


class Macro(ctypes.Structure):
    _fields_ = [("name", ctypes.c_char_p), ("value", ctypes.c_char_p)]


def blob_bytes(blob):
    """What an ID3DBlob holds: GetBufferPointer and GetBufferSize are the 4th and 5th function of its table."""
    if not blob:
        return b""
    table = ctypes.cast(ctypes.cast(blob, ctypes.POINTER(ctypes.c_void_p))[0], ctypes.POINTER(ctypes.c_void_p))
    pointer = ctypes.WINFUNCTYPE(ctypes.c_void_p, ctypes.c_void_p)(table[3])(blob)
    size = ctypes.WINFUNCTYPE(ctypes.c_size_t, ctypes.c_void_p)(table[4])(blob)
    return ctypes.string_at(pointer, size)


def compile_pixel_shader(compiler, text, names, values):
    wanted = dict.fromkeys(names, "0")
    wanted.update({"PIXEL_SHADER": "1", "SHADER_MODEL": "0x500", "DX12": "0"})
    wanted.update(values)
    macros = (Macro * (len(wanted) + 1))()  # the last one stays empty: the end of the list
    for i, (name, value) in enumerate(wanted.items()):
        macros[i].name, macros[i].value = name.encode(), str(value).encode()
    code, errors = ctypes.c_void_p(), ctypes.c_void_p()
    result = compiler.D3DCompile(text, ctypes.c_size_t(len(text)), b"tfx.fx", macros, None, b"ps_main", b"ps_5_0", 0, 0,
                                 ctypes.byref(code), ctypes.byref(errors))
    lines = [line for line in blob_bytes(errors).decode("utf-8", "replace").splitlines() if "error" in line]
    return result == 0, re.sub(r"^.*tfx\.fx", "tfx.fx", lines[0]) if lines else ""


def main():
    if os.name != "nt":
        print("skipped: Direct3D 11 is on Windows only")
        return 0
    path = sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, "bin", "resources", "shaders", "dx11", "tfx.fx")
    text = open(path, "rb").read()
    device = os.path.join(ROOT, "pcsx2", "GS", "Renderers", "DX11", "GSDevice11.cpp")
    names = sorted(set(re.findall(r'"(PS_[A-Z0-9_]+)"', open(device, encoding="utf-8", errors="replace").read())))
    if len(names) < 40:  # the file has moved or is written differently: this test would check nothing
        print(f"FAIL only {len(names)} macros found in {device}")
        return 1
    compiler, failed = ctypes.WinDLL("d3dcompiler_47.dll"), 0
    for what, values in CASES:
        good, why = compile_pixel_shader(compiler, text, names, values)
        failed += not good
        print("ok  " if good else "FAIL", what, why)
    print(f"{len(CASES)} shaders, {failed} failed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())

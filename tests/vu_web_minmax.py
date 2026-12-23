#!/usr/bin/env python3
"""MAX and MINI in the browser's vector compiler (runtime/src/vu_jit.cpp) go by the bits: -0 is below +0, a denormal stays as it is.

tests/vu_minmax.py checks the compiled programs of the native builds and the interpreter; the browser compiles VU1 programs to WebAssembly itself. No game
data and no browser: one made-up program is translated (recomp/vujit_dump.cpp) and run by Node.js with every pair of a set of edge values.

Usage: python tests/vu_web_minmax.py [c++ compiler]     Node.js must be on the PATH
"""
import pathlib
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[1]
CXX = sys.argv[1] if len(sys.argv) > 1 else 'clang++'
UNOP, LNOP, END = 0x000002FF, 0x8000033C, 0x40000000

RUN = r'''
const memory = new WebAssembly.Memory({initial: 4, maximum: 65536, shared: true});
const compiled = new WebAssembly.Module(require('fs').readFileSync(process.argv[2]));
const env = {memory};
for (const i of WebAssembly.Module.imports(compiled)) if (i.kind === 'function') env[i.name] = () => 0;
const run = new WebAssembly.Instance(compiled, {env}).exports.run;
const words = new Uint32Array(memory.buffer), REGS = 0x4000, MEM = 0x10000;
const pool = [];
for (const x of [0, 1, 3, 0x7FFFFF, 0x800000, 0x3F7FFFFF, 0x3F800000, 0x3F800001, 0x40200000, 0x7F7FFFFF, 0x7F800000, 0x7FFFFFFF]) pool.push(x, (x | 0x80000000) >>> 0);
const order = x => { const m = x & 0x7FFFFFFF; return x >>> 31 ? -m * 2 - 1 : m * 2; };
const larger = (a, b) => order(a) > order(b) ? a : b, smaller = (a, b) => order(a) < order(b) ? a : b, hex = x => x.toString(16).padStart(8, '0');
let runs = 0, wrong = 0;
for (const a of pool) for (const b of pool) {
    words.fill(0, REGS / 4, REGS / 4 + 1024);
    words.fill(a, MEM / 4, MEM / 4 + 4), words.fill(b, MEM / 4 + 4, MEM / 4 + 8);
    run(REGS, MEM);
    ++runs;
    [['MAX', larger(a, b)], ['MINI', smaller(a, b)], ['MAXx vf00x', larger(a, 0)], ['MINIx vf00x', smaller(a, 0)]].forEach(([name, want], q) => {
        for (let i = 0; i < 4; ++i) {
            const got = words[MEM / 4 + 8 + q * 4 + i];
            if (got !== want && wrong++ < 6) console.log(`  ${name}(${hex(a)}, ${hex(b)}) is ${hex(got)}, must be ${hex(want)}`);
        }
    });
}
console.log(`${wrong ? 'FAIL' : 'ok  '} browser compiler: ${runs} runs, ${wrong} wrong lanes`);
process.exit(wrong ? 1 : 0);
'''


def fmac(function, fd, fs, ft):
    return 15 << 21 | ft << 16 | fs << 11 | fd << 6 | function


node = shutil.which('node')
if not node:
    print('skipped: Node.js is not on the PATH')
    sys.exit(0)
pairs = [(UNOP, 0x01E00000 | 1 << 16 | 0), (UNOP, 0x01E00000 | 2 << 16 | 1)] + [(UNOP, LNOP)] * 4          # LQ vf1, 0(vi0); LQ vf2, 1(vi0)
pairs += [(fmac(0x2B, 3, 1, 2), LNOP), (fmac(0x2F, 4, 1, 2), LNOP), (fmac(0x10, 5, 1, 0), LNOP), (fmac(0x14, 6, 1, 0), LNOP)] + [(UNOP, LNOP)] * 4
pairs += [(UNOP, 0x03E00000 | (3 + n) << 11 | (2 + n)) for n in range(4)] + [(UNOP | END, LNOP), (UNOP, LNOP)]  # SQ vf3 to vf6, 2(vi0) and up
code = b''.join(struct.pack('<II', low, up) for up, low in pairs).ljust(16384, b'\0')
with tempfile.TemporaryDirectory(prefix='vu-web-minmax-') as tmp:
    tmp = pathlib.Path(tmp)
    (tmp / 'in').mkdir()
    (tmp / 'in' / '0000000000000001_0000.bin').write_bytes(code)
    (tmp / 'run.cjs').write_text(RUN)
    subprocess.run([CXX, '-std=c++20', '-O1', '-w', f'-I{ROOT}/runtime/include', f'-I{ROOT}/runtime/src', str(ROOT / 'recomp/vujit_dump.cpp'), str(ROOT / 'runtime/src/vu_jit.cpp'),
                    '-o', str(tmp / 'dump.exe')], check=True)
    subprocess.run([str(tmp / 'dump.exe'), str(tmp / 'in'), str(tmp / 'out')], check=True)
    sys.exit(subprocess.run([node, str(tmp / 'run.cjs'), str(tmp / 'out' / '0000000000000001_0000.wasm')]).returncode)

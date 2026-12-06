"""Checks chdunpack's own Zstandard decoder (recomp/chdunpack/zstd.cpp) against the reference: frames written by the Python
`zstandard` package (libzstd) at many levels and settings must come out byte for byte. No game data, no chdman.

    python tests/zstd_check.py                 builds tests/zstd_frames.cpp with clang++ ($CXX wins) and runs every case
    python tests/zstd_check.py --quick         fewer and smaller cases (a few seconds)

Needs the `zstandard` package (pip install zstandard) and a clang++; without either the test says so and stops with code 0, so the
other checks of the .chd reader still run on a machine that lacks them.

The data is made up and the same every run: noise, text, runs, and table-like binary data (rows of small numbers, sector headers).
Table-like data makes libzstd write FSE tables in which one code has a probability above 127 at accuracy log 8 or 9; the decoder kept
those in a signed byte until recently and refused such frames ("bad FSE table").
"""
import os
import random
import shutil
import struct
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)


def find_cxx():
    for c in (os.environ.get('CXX'), 'clang++'):
        if c and shutil.which(c):
            return shutil.which(c)
    return None


def build(cxx, tmp):
    exe = os.path.join(tmp, 'zstd_frames' + ('.exe' if os.name == 'nt' else ''))
    cmd = [cxx, '-std=c++20', '-O2', '-Wall', '-Wextra', os.path.join(HERE, 'zstd_frames.cpp'),
           os.path.join(ROOT, 'recomp', 'chdunpack', 'zstd.cpp'), '-o', exe]
    if os.name == 'nt':
        cmd.append('-static')
    done = subprocess.run(cmd, capture_output=True, text=True)
    if done.returncode != 0:
        print(done.stdout[-2000:] + done.stderr[-2000:], file=sys.stderr)
        raise SystemExit('FAIL: zstd_frames.cpp does not build')
    return exe


# --------------------------------------------------------------------------------------------------------------------
# Made-up data
# --------------------------------------------------------------------------------------------------------------------

def noise(rnd, n):
    return rnd.randbytes(n)


def text(rnd, n):
    words = [b'the', b'sector', b'of', b'a', b'disc', b'image', b'hunk', b'frame', b'table', b'is', b'and', b'zstandard',
             b'literal', b'match', b'offset', b'window', b'\n']
    out = bytearray()
    while len(out) < n:
        out += rnd.choice(words) + (b' ' if rnd.random() < 0.9 else b', ')
    return bytes(out[:n])


def runs(rnd, n):
    out = bytearray()
    while len(out) < n:
        out += bytes([rnd.choice((0, 0, 0, 0xFF, rnd.getrandbits(8)))]) * rnd.randint(1, 300)
    return bytes(out[:n])


def table(rnd, n):
    """Rows of 16 bytes: a counter, small numbers, a flag word: the kind of data a game keeps in its files."""
    out = bytearray()
    i = 0
    while len(out) < n:
        out += struct.pack('<IhhhhHH', i, rnd.randint(-40, 40), rnd.randint(-40, 40), rnd.randint(0, 3), 0, 0x3F80, rnd.choice((0, 1)))
        i += 1
    return bytes(out[:n])


def sectors(rnd, n):
    """2048-byte sectors: a header with the sector number, then mostly zeros with a few short records."""
    out = bytearray()
    lba = 1000
    while len(out) < n:
        s = bytearray(2048)
        s[0:8] = struct.pack('<II', lba, 0x00475343)
        for _ in range(rnd.randint(0, 12)):
            at = rnd.randrange(16, 2000) & ~3
            s[at:at + 8] = struct.pack('<ff', rnd.uniform(-1, 1), rnd.randint(0, 9))
        out += s
        lba += 1
    return bytes(out[:n])


def mixed(rnd, n):
    parts = [noise, text, runs, table, sectors]
    out = bytearray()
    while len(out) < n:
        out += rnd.choice(parts)(rnd, rnd.randint(200, 6000))
    return bytes(out[:n])


def far_repeat(rnd, n):
    """A chunk that comes back far later: matches with offsets of several megabytes (large windows, long distance)."""
    head = mixed(rnd, n // 4)
    return head + noise(rnd, n - 2 * len(head)) + head


KINDS = {'noise': noise, 'text': text, 'runs': runs, 'table': table, 'sectors': sectors, 'mixed': mixed}


def cases(zstd, quick):
    """Yields (name, data, frame): one or more frames, as libzstd writes them."""
    rnd = random.Random(8878)
    sizes = (4096, 19584, 131072) if quick else (2048, 4096, 19584, 65536, 131072, 700000)
    levels = (1, 3, 9, 19) if quick else (-5, 1, 2, 3, 5, 9, 12, 16, 19, 22)
    per = 2 if quick else 4
    for kind, make in KINDS.items():
        for size in sizes:
            for level in levels:
                if level >= 19 and size > 131072:
                    continue  # slow and adds nothing the 128 KiB frames do not
                for k in range(per):
                    data = make(rnd, size)
                    c = zstd.ZstdCompressor(level=level, write_content_size=bool(k & 1), write_checksum=bool(k & 2))
                    yield '%s-%d-L%d-%d' % (kind, size, level, k), data, c.compress(data)
    # long distance matching and large windows
    big = 1 << 20 if quick else 6 << 20
    for wlog in ((23,) if quick else (23, 25, 27)):
        data = far_repeat(rnd, big)
        for ldm in (False, True):
            p = zstd.ZstdCompressionParameters.from_level(3, window_log=wlog, enable_ldm=ldm)
            yield 'far-%d-w%d-ldm%d' % (big, wlog, ldm), data, zstd.ZstdCompressor(compression_params=p).compress(data)
    data = mixed(rnd, big)
    p = zstd.ZstdCompressionParameters.from_level(19, window_log=24 if quick else 27, enable_ldm=True)
    yield 'mixed-%d-L19-ldm' % big, data, zstd.ZstdCompressor(compression_params=p).compress(data)
    # a streamed frame (no content size, several blocks), two frames in a row, a skippable frame in between
    data = mixed(rnd, 400000)
    w = zstd.ZstdCompressor(level=3).compressobj()
    frame = b''.join(w.compress(data[i:i + 5000]) for i in range(0, len(data), 5000)) + w.flush()
    yield 'streamed', data, frame
    a, b = table(rnd, 30000), text(rnd, 30000)
    c = zstd.ZstdCompressor(level=9)
    yield 'two-frames', a + b, c.compress(a) + struct.pack('<II', 0x184D2A53, 5) + b'skip!' + c.compress(b)


def main():
    quick = '--quick' in sys.argv[1:]
    try:
        import zstandard as zstd
    except ImportError:
        print('zstd_check: SKIPPED, the Python package zstandard is missing (pip install zstandard)')
        return 0
    cxx = find_cxx()
    if not cxx:
        print('zstd_check: SKIPPED, no clang++ found (set CXX)')
        return 0
    tmp = tempfile.mkdtemp(prefix='zstd-check-')
    try:
        exe = build(cxx, tmp)
        names, datas = [], []
        rec = os.path.join(tmp, 'in.bin')
        with open(rec, 'wb') as f:
            for name, data, frame in cases(zstd, quick):
                if zstd.ZstdDecompressor().decompressobj().decompress(frame) != data and name != 'two-frames':
                    raise SystemExit('FAIL: the reference decoder disagrees with itself on ' + name)
                f.write(struct.pack('<II', len(frame), len(data)) + frame)
                names.append(name)
                datas.append(data)
        res = os.path.join(tmp, 'out.bin')
        done = subprocess.run([exe, rec, res], capture_output=True, text=True)
        if done.returncode != 0:
            raise SystemExit('FAIL: zstd_frames stopped (%d): %s' % (done.returncode, done.stderr[-500:]))
        with open(res, 'rb') as f:
            out = f.read()
        pos, bad = 0, []
        for name, data in zip(names, datas):
            if pos + 5 > len(out):
                bad.append((name, 'no answer'))
                continue
            status, n = out[pos], struct.unpack_from('<I', out, pos + 1)[0]
            body = out[pos + 5:pos + 5 + n]
            pos += 5 + n
            if status:
                bad.append((name, 'refused: ' + body.decode(errors='replace')))
            elif body != data:
                first = next((i for i in range(min(len(body), len(data))) if body[i] != data[i]), min(len(body), len(data)))
                bad.append((name, 'wrong bytes (%d of %d out, first difference at %d)' % (len(body), len(data), first)))
        for name, why in bad[:20]:
            print('FAIL: %s: %s' % (name, why), file=sys.stderr)
        total = len(names)
        print('zstd_check: %d of %d frames decoded byte for byte (libzstd %s)' % (total - len(bad), total, '.'.join(map(str, zstd.ZSTD_VERSION))))
        return 1 if bad else 0
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == '__main__':
    sys.exit(main())

struct Params {
    v: array<vec4<u32>, 16>,
}

@group(0) @binding(0) var<storage, read_write> vram: array<atomic<u32>>;
@group(0) @binding(1) var<storage, read> tables: array<u32>;
@group(0) @binding(2) var<uniform> params: Params;
@group(0) @binding(3) var<storage, read> data: array<u32>;
@group(0) @binding(4) var<storage, read_write> clut: array<u32>;
@group(0) @binding(5) var<storage, read_write> scratch: array<u32>;
@group(0) @binding(6) var<storage, read> cache: array<u32>;
@group(0) @binding(7) var<storage, read_write> decoded: array<u32>;

override SCALE: u32 = 1u;
override TILE: u32 = 16u;
// The tile lists are kept per strip of two pixel rows (gpu.cpp PS2_GPU_STRIPS, tiles.hpp): a tile's table entry holds one list per strip, and each
// strip is drawn by a workgroup of its own (TILE x 2 threads: ROWS = 2), which walks only the strip's list. One workgroup per strip, not four strips in
// one TILE x TILE workgroup: the list's start and length must be the same for the whole workgroup, or the compiler reads every shape per thread
// (a first try that took the strip from the thread's row ran the raster program 2.8 times as long on Intel graphics, with the same pictures).
override STRIPS: bool = false;
override ROWS: u32 = 16u;  // rows of a raster workgroup: TILE, or 2 with STRIPS or SPLIT (set by gpu.cpp)
// Split tiles (gpu.cpp PS2_GPU_STRIPS=2): the lists stay per tile, as without strips, but each strip of two pixel rows of a tile is drawn by a
// workgroup of its own (TILE x 2 threads, ROWS = 2), which walks the tile's whole list. On a laptop's Intel graphics this alone gave most of what
// the lists per strip saved in the God of War fights, with no extra work for the processor.
override SPLIT: bool = false;

override EXPLICIT_FMA: bool = false;
// Mipmap levels (docs/mipmap.md). The program that reads them takes about twice as long to translate on FXC (Direct3D 12 without DXC), so
// the host builds the draw program twice: HAS_MIP = false (plain, the one every draw without mipmap words uses, built at start) and
// HAS_MIP = true (built in the background, used by the batches that carry a mipmap table). With false every use below folds away.
override HAS_MIP: bool = false;

// Where a*b+c is fused into one rounding differs between shader compilers: FXC and the graphics drivers fuse their own way and
// Microsoft's DXC another, which moved a colour or a texel position by the last bit on a few pixels (docs/speed.md, section DXC).
// With EXPLICIT_FMA the sums below are written as fma() in the order the other compilers' pictures show (checked by the memory
// fingerprint of two saved frames), so DXC draws the same picture. Without it the plain expressions stay as they always were.
fn lerp1(a: f32, b: f32, t: f32) -> f32 {
    if (EXPLICIT_FMA) {
        return fma(b - a, t, a);
    }
    return a + (b - a) * t;
}

fn lerp4(a: vec4<f32>, b: vec4<f32>, t: f32) -> vec4<f32> {
    if (EXPLICIT_FMA) {
        return fma(b - a, vec4<f32>(t), a);
    }
    return a + (b - a) * t;
}

fn bary1(a: f32, b: f32, c: f32, w1: f32, w2: f32) -> f32 {
    if (EXPLICIT_FMA) {
        return fma(c - a, w2, fma(b - a, w1, a));
    }
    return a + (b - a) * w1 + (c - a) * w2;
}

fn bary4(a: vec4<f32>, b: vec4<f32>, c: vec4<f32>, w1: f32, w2: f32) -> vec4<f32> {
    if (EXPLICIT_FMA) {
        return fma(c - a, vec4<f32>(w2), fma(b - a, vec4<f32>(w1), a));
    }
    return a + (b - a) * w1 + (c - a) * w2;
}

fn weighted4(a: vec4<f32>, b: vec4<f32>, c: vec4<f32>, w0: f32, w1: f32, w2: f32) -> vec4<f32> {
    if (EXPLICIT_FMA) {
        return fma(c, vec4<f32>(w2), fma(a, vec4<f32>(w0), b * w1));
    }
    return a * w0 + b * w1 + c * w2;
}

fn weighted2(a: vec4<f32>, b: vec4<f32>, t: f32) -> vec4<f32> {
    if (EXPLICIT_FMA) {
        return fma(b, vec4<f32>(t), a * (1.0 - t));
    }
    return a * (1.0 - t) + b * t;
}

fn cross2(a: f32, b: f32, c: f32, d: f32) -> f32 {
    if (EXPLICIT_FMA) {
        return fma(a, b, -(c * d));
    }
    return a * b - c * d;
}

fn sum2(a: f32, b: f32, w1: f32, w2: f32) -> f32 {
    if (EXPLICIT_FMA) {
        return fma(b, w2, a * w1);
    }
    return a * w1 + b * w2;
}

const PSMCT32: u32 = 0x00u;
const PSMCT24: u32 = 0x01u;
const PSMCT16: u32 = 0x02u;
const PSMCT16S: u32 = 0x0Au;
const PSMT8: u32 = 0x13u;
const PSMT4: u32 = 0x14u;
const PSMT8H: u32 = 0x1Bu;
const PSMT4HL: u32 = 0x24u;
const PSMT4HH: u32 = 0x2Cu;
const PSMZ32: u32 = 0x30u;
const PSMZ24: u32 = 0x31u;
const PSMZ16: u32 = 0x32u;
const PSMZ16S: u32 = 0x3Au;

const T_OFF32: u32 = 0u;
const T_OFFZ32: u32 = 2048u;
const T_OFF16: u32 = 4096u;
const T_OFF16S: u32 = 8192u;
const T_OFFZ16: u32 = 12288u;
const T_OFFZ16S: u32 = 16384u;
const T_OFF8: u32 = 20480u;
const T_OFF4: u32 = 28672u;
const T_LOD: u32 = T_OFF4 + 128u * 128u;

const CLUT_ENTRIES: u32 = 512u;

fn prm(i: u32) -> u32 {
    return params.v[i / 4u][i % 4u];
}

struct Loc {
    word: u32,
    shift: u32,
    mask: u32,
}

fn page_addr(bp: u32, bw: u32, x: u32, y: u32, pw: u32, ph: u32) -> u32 {
    let per_row = max(1u, bw * 64u / pw);
    return bp * 256u + ((x / pw) + (y / ph) * per_row) * 8192u;
}

fn locate(psm: u32, bp: u32, bw: u32, x: u32, y: u32) -> Loc {
    var a = 0u;
    var shift = 0u;
    var mask = 0xFFFFFFFFu;
    switch psm {
        case 0x30u {
            a = page_addr(bp, bw, x, y, 64u, 32u) + tables[T_OFFZ32 + (y & 31u) * 64u + (x & 63u)];
        }
        case 0x31u {
            a = page_addr(bp, bw, x, y, 64u, 32u) + tables[T_OFFZ32 + (y & 31u) * 64u + (x & 63u)];
            mask = 0xFFFFFFu;
        }
        case 0x01u {
            a = page_addr(bp, bw, x, y, 64u, 32u) + tables[T_OFF32 + (y & 31u) * 64u + (x & 63u)];
            mask = 0xFFFFFFu;
        }
        case 0x02u {
            a = page_addr(bp, bw, x, y, 64u, 64u) + tables[T_OFF16 + (y & 63u) * 64u + (x & 63u)];
            shift = (a & 2u) * 8u;
            mask = 0xFFFFu;
        }
        case 0x0Au {
            a = page_addr(bp, bw, x, y, 64u, 64u) + tables[T_OFF16S + (y & 63u) * 64u + (x & 63u)];
            shift = (a & 2u) * 8u;
            mask = 0xFFFFu;
        }
        case 0x32u {
            a = page_addr(bp, bw, x, y, 64u, 64u) + tables[T_OFFZ16 + (y & 63u) * 64u + (x & 63u)];
            shift = (a & 2u) * 8u;
            mask = 0xFFFFu;
        }
        case 0x3Au {
            a = page_addr(bp, bw, x, y, 64u, 64u) + tables[T_OFFZ16S + (y & 63u) * 64u + (x & 63u)];
            shift = (a & 2u) * 8u;
            mask = 0xFFFFu;
        }
        case 0x13u {
            a = page_addr(bp, bw, x, y, 128u, 64u) + tables[T_OFF8 + (y & 63u) * 128u + (x & 127u)];
            shift = (a & 3u) * 8u;
            mask = 0xFFu;
        }
        case 0x14u {
            let n = tables[T_OFF4 + (y & 127u) * 128u + (x & 127u)];
            a = page_addr(bp, bw, x, y, 128u, 128u) + n / 2u;
            shift = (a & 3u) * 8u + (n & 1u) * 4u;
            mask = 0xFu;
        }
        case 0x1Bu {
            a = page_addr(bp, bw, x, y, 64u, 32u) + tables[T_OFF32 + (y & 31u) * 64u + (x & 63u)];
            shift = 24u;
            mask = 0xFFu;
        }
        case 0x24u {
            a = page_addr(bp, bw, x, y, 64u, 32u) + tables[T_OFF32 + (y & 31u) * 64u + (x & 63u)];
            shift = 24u;
            mask = 0xFu;
        }
        case 0x2Cu {
            a = page_addr(bp, bw, x, y, 64u, 32u) + tables[T_OFF32 + (y & 31u) * 64u + (x & 63u)];
            shift = 28u;
            mask = 0xFu;
        }
        default {
            a = page_addr(bp, bw, x, y, 64u, 32u) + tables[T_OFF32 + (y & 31u) * 64u + (x & 63u)];
        }
    }
    return Loc((a & 0x3FFFFFu) >> 2u, shift, mask);
}

struct Fmt {
    base: u32,
    per_row: u32,
    table: u32,
    bits: u32,
    mask: u32,
}

// The three formats of a setup (colour read by the texture, frame, depth) are worked out once per setup by the processor (fmt_words in gpu.cpp)
// and stored after the setup's 25 fields: worked out here they cost every tile pass the same long switch again.
fn fmt_at(at: u32) -> Fmt {
    return Fmt(data[at], data[at + 1u], data[at + 2u], data[at + 3u], data[at + 4u]);
}

fn addr(f: Fmt, x: u32, y: u32) -> Loc {
    let pws = f.bits & 15u;
    let phs = (f.bits >> 4u) & 15u;
    let amask = (f.bits >> 8u) & 3u;
    let nbit = (f.bits >> 10u) & 1u;
    let n = tables[f.table + ((y & ((1u << phs) - 1u)) << pws) + (x & ((1u << pws) - 1u))];
    let a = f.base + ((x >> pws) + (y >> phs) * f.per_row) * 8192u + (n >> nbit);
    return Loc((a & 0x3FFFFFu) >> 2u, (f.bits >> 11u) + (a & amask) * 8u + (n & nbit) * 4u, f.mask);
}

fn load_at(l: Loc, k: u32) -> u32 {
    return (atomicLoad(&vram[l.word * SCALE * SCALE + k]) >> l.shift) & l.mask;
}

fn read_sample(psm: u32, bp: u32, bw: u32, x: u32, y: u32, k: u32) -> u32 {
    let l = locate(psm, bp, bw, x, y);
    return (atomicLoad(&vram[l.word * SCALE * SCALE + k]) >> l.shift) & l.mask;
}

fn read_pixel(psm: u32, bp: u32, bw: u32, x: u32, y: u32) -> u32 {
    return read_sample(psm, bp, bw, x, y, 0u);
}

// Changes the bits of one pixel that is only part of a word (16-bit and 24-bit formats, 8- and 4-bit uploads) while the threads
// of its neighbours change theirs: `old` is what the pixel's bits are now (shifted down, as load_at gives them), `value` what they
// become. One atomic XOR flips exactly the bits that differ, whatever the neighbours do to their own bits in the meantime; the
// earlier atomic AND followed by an atomic OR cost two read-modify-write trips to memory (lane glow, docs/speed.md). Nothing is
// written when nothing changes.
fn store_diff(l: Loc, k: u32, old: u32, value: u32) {
    let flip = (old ^ value) & l.mask;
    if (flip != 0u) {
        atomicXor(&vram[l.word * SCALE * SCALE + k], flip << l.shift);
    }
}

fn store(l: Loc, k: u32, value: u32) {
    let w = l.word * SCALE * SCALE + k;
    if (l.mask == 0xFFFFFFFFu) {
        atomicStore(&vram[w], value);
        return;
    }
    store_diff(l, k, (atomicLoad(&vram[w]) >> l.shift) & l.mask, value);
}

fn write_sample(psm: u32, bp: u32, bw: u32, x: u32, y: u32, k: u32, value: u32) {
    store(locate(psm, bp, bw, x, y), k, value);
}

fn write_pixel(psm: u32, bp: u32, bw: u32, x: u32, y: u32, value: u32) {
    let l = locate(psm, bp, bw, x, y);
    for (var k = 0u; k < SCALE * SCALE; k = k + 1u) {
        store(l, k, value);
    }
}

fn bits_at(offset: u32, bit: u32, count: u32) -> u32 {
    let w = offset + bit / 32u;
    let s = bit % 32u;
    var v = data[w] >> s;
    if (s + count > 32u) {
        v = v | (data[w + 1u] << (32u - s));
    }
    if (count == 32u) {
        return v;
    }
    return v & ((1u << count) - 1u);
}

fn cache_bits_at(offset: u32, bit: u32, count: u32) -> u32 {
    let w = offset + bit / 32u;
    let s = bit % 32u;
    var v = cache[w] >> s;
    if (s + count > 32u) {
        v = v | (cache[w + 1u] << (32u - s));
    }
    if (count == 32u) {
        return v;
    }
    return v & ((1u << count) - 1u);
}


// One upload command: records of 12 words (prm(0) where, prm(1) how many), one thread per pixel in the order the pixels arrive. With prm(3) = 1
// (gpu.cpp emit_pre, PS2_GPU_UPLOAD_BLOCKS) the records have 16 words and each workgroup takes an 8 x 8 square of a record's rectangle instead:
// word 11 is the record's first square, 12 and 13 the column and row of its top-left square, 14 the squares per row. The same pixel gets the same
// value through the same write as before; only which thread does it changes. The squares make the threads that run side by side write
// neighbouring places of graphics memory (a 32-bit texture's 8 x 8 block is 256 bytes in a row), and the search for the record and the
// division of a pixel's number by the row width are done once per square instead of once per pixel.
@compute @workgroup_size(64)
fn upload(@builtin(global_invocation_id) gid: vec3<u32>, @builtin(workgroup_id) wid: vec3<u32>, @builtin(local_invocation_index) lid: u32) {
    let records = prm(0u);
    var r = 0u;
    var k = 0u;
    var x = 0u;
    var y = 0u;
    if (prm(3u) == 1u) {
        let g = wid.x + wid.y * 1024u;
        if (g >= prm(2u)) {
            return;
        }
        var lo = 0u;
        var hi = prm(1u);
        while (hi - lo > 1u) {
            let mid = (lo + hi) / 2u;
            if (data[records + mid * 16u + 11u] <= g) {
                lo = mid;
            } else {
                hi = mid;
            }
        }
        r = records + lo * 16u;
        let b = g - data[r + 11u];
        let across = data[r + 14u];
        let row = b / across;
        let ux = (data[r + 12u] + b - row * across) * 8u + (lid & 7u);
        let uy = (data[r + 13u] + row) * 8u + (lid >> 3u);
        let rrw = data[r + 5u];
        let dx = ux - data[r + 3u];
        let dy = uy - data[r + 4u];
        k = dy * rrw + dx - data[r + 6u];
        if (dx >= rrw || dy > 0x7FFu || k >= data[r + 7u]) {
            return;
        }
        x = ux & 0x7FFu;
        y = uy & 0x7FFu;
    } else {
    let i = gid.x + gid.y * 64u * 1024u;
    if (i >= prm(2u)) {
        return;
    }
    var lo = 0u;
    var hi = prm(1u);
    while (hi - lo > 1u) {
        let mid = (lo + hi) / 2u;
        if (data[records + mid * 12u + 11u] <= i) {
            lo = mid;
        } else {
            hi = mid;
        }
    }
    r = records + lo * 12u;
    k = i - data[r + 11u];
    let rrw = data[r + 5u];
    let p = data[r + 6u] + k;
    x = (data[r + 3u] + p % rrw) & 0x7FFu;
    y = (data[r + 4u] + p / rrw) & 0x7FFu;
    }
    let bpp = data[r + 10u] & 0xFFu;
    var v = 0u;
    if ((data[r + 10u] & 0x80000000u) != 0u) {
        v = cache_bits_at(data[r + 8u], data[r + 9u] + k * bpp, bpp);
    } else {
        v = bits_at(data[r + 8u], data[r + 9u] + k * bpp, bpp);
    }
    let psm = data[r + 2u];
    // A depth buffer that is put back as it was read (Digital Devil Saga reads its depth and writes it back in every frame)
    // keeps its finer samples: a read gives the first sample of each pixel, and a write of that same value would otherwise
    // replace the finer depth of a scaled picture with one value per pixel, and the shapes drawn against it afterwards (lights
    // a hair in front of a slanted ceiling) would fail in stripes. A changed value is written to every sample as before.
    if (SCALE > 1u && (psm == 0x30u || psm == 0x31u || psm == 0x32u || psm == 0x3Au)) {
        let l = locate(psm, data[r], data[r + 1u], x, y);
        if (((atomicLoad(&vram[l.word * SCALE * SCALE]) >> l.shift) & l.mask) == (v & l.mask)) {
            return;
        }
    }
    write_pixel(psm, data[r], data[r + 1u], x, y, v);
}

@compute @workgroup_size(64)
fn copy_read(@builtin(global_invocation_id) gid: vec3<u32>) {
    let i = gid.x + gid.y * 64u * 1024u;
    let w = prm(5u);
    let n = SCALE * SCALE;
    if (i >= w * prm(6u) * n) {
        return;
    }
    let pixel = i / n;
    let x = (prm(3u) + pixel % w) & 0x7FFu;
    let y = (prm(4u) + pixel / w) & 0x7FFu;
    // TRXREG allows up to 4095 x 4095 pixels, more than the copy area of `scratch` holds: such a copy keeps what fits (an explicit
    // bound, so the draw program needs no run-time checks from wgpu, gpu.cpp PS2_GPU_TRUSTED)
    if (i >= arrayLength(&scratch)) {
        return;
    }
    scratch[i] = read_sample(prm(2u), prm(0u), prm(1u), x, y, i % n);
}

@compute @workgroup_size(64)
fn copy_write(@builtin(global_invocation_id) gid: vec3<u32>) {
    let i = gid.x + gid.y * 64u * 1024u;
    let w = prm(5u);
    let h = prm(6u);
    let n = SCALE * SCALE;
    if (i >= w * h * n) {
        return;
    }
    let k = i % n;
    let x = (i / n) % w;
    let y = (i / n) / w;
    // TRXPOS.DIR (prm(7)) only sets the GS scan order for overlapping local-to-local transfers,
    // never mirroring or flipping coordinates; copy_read already snapshots the source into scratch.
    let src_at = (y * w + x) * n + k;
    if (src_at >= arrayLength(&scratch)) {
        return;
    }
    write_sample(prm(2u), prm(0u), prm(1u), (prm(3u) + x) & 0x7FFu, (prm(4u) + y) & 0x7FFu, k, scratch[src_at]);
}

// The colour palette load `k` of record `r` reads from graphics memory.
fn clut_read(r: u32, k: u32) -> u32 {
    let cbp = data[r + 2u];
    let cpsm = data[r + 3u];
    if (data[r + 4u] != 0u) {
        return read_pixel(cpsm, cbp, data[r + 7u], data[r + 8u] * 16u + k, data[r + 9u]);
    }
    var x = k & 7u;
    var y = k >> 3u;
    if (data[r + 6u] != 0u) {
        let j = (k & ~0x18u) | ((k & 0x08u) << 1u) | ((k & 0x10u) >> 1u);
        x = j & 15u;
        y = j >> 4u;
    }
    return read_pixel(cpsm, cbp, 1u, x, y);
}

// Which of its own entries a palette load with the slot entries `d` writes into slot entry j: 0 .. d >> 16 - 1, else d >> 16 or more. `d` is
// record word 10 (gpu.cpp, load_clut): the first slot entry it writes in the low half (CSA * 16 with CSM2, CSA's 16 of the low 256 with CSM1,
// 0 for 8-bit indices with CSM1) and how many it writes in the high half (16 for 4-bit indices, 256 for 8-bit); the entries wrap at 512.
fn clut_entry(d: u32, j: u32) -> u32 {
    return (j - (d & 0xFFFFu)) & 511u;
}

const CLUT_CHUNK: u32 = 16u;
const CLUT_NONE: u32 = 0xFFFFFFFFu;

// The palette loads of one command, records prm(0) on, prm(1) of them. Load n fills slot data[r + 1] with the slot before it (data[r]) and
// then its own 16 or 256 entries; the loads of a command use consecutive slots, each the one before's destination (gpu.cpp, load_clut), and
// no slot twice. One after another in one workgroup with a barrier between them, a command of a few hundred loads kept one part of the chip
// busy for most of a millisecond. Now every thread keeps two of the 512 entries in hand and writes them into each load's slot itself, so no
// load waits for the slot before it to land in memory, and the loads are cut into chunks of CLUT_CHUNK, one chunk per workgroup: a chunk's
// entries start from what the last earlier load that writes each entry read (looked for four loads at a time), else from the slot before the
// first load, which is what they held one by one. Graphics memory does not change during the command, so every read gives what it gave then.
@compute @workgroup_size(256)
fn load_clut(@builtin(local_invocation_index) k: u32, @builtin(workgroup_id) wid: vec3<u32>, @builtin(num_workgroups) groups: vec3<u32>) {
    let first = prm(0u);
    let count = prm(1u);
    let before = data[first] * CLUT_ENTRIES;
    let j0 = k;
    let j1 = k + 256u;
    for (var c = wid.x * CLUT_CHUNK; c < count; c = c + groups.x * CLUT_CHUNK) {
        var m0 = CLUT_NONE;
        var m1 = CLUT_NONE;
        var e0 = 0u;
        var e1 = 0u;
        var m = c;
        while (m > 0u && (m0 == CLUT_NONE || m1 == CLUT_NONE)) {
            var d = vec4<u32>(0u);  // 0: writes no entry
            d.x = data[first + (m - 1u) * 12u + 10u];
            if (m > 1u) {
                d.y = data[first + (m - 2u) * 12u + 10u];
            }
            if (m > 2u) {
                d.z = data[first + (m - 3u) * 12u + 10u];
            }
            if (m > 3u) {
                d.w = data[first + (m - 4u) * 12u + 10u];
            }
            for (var i = 0u; i < 4u; i = i + 1u) {
                let di = d[i];
                let a = clut_entry(di, j0);
                let b = clut_entry(di, j1);
                if (m0 == CLUT_NONE && a < (di >> 16u)) {
                    m0 = m - 1u - i;
                    e0 = a;
                }
                if (m1 == CLUT_NONE && b < (di >> 16u)) {
                    m1 = m - 1u - i;
                    e1 = b;
                }
            }
            m = m - min(m, 4u);
        }
        var v0 = 0u;
        var v1 = 0u;
        if (m0 != CLUT_NONE) {
            v0 = clut_read(first + m0 * 12u, e0);
        } else {
            v0 = clut[before + j0];
        }
        if (m1 != CLUT_NONE) {
            v1 = clut_read(first + m1 * 12u, e1);
        } else {
            v1 = clut[before + j1];
        }
        let end = min(c + CLUT_CHUNK, count);
        for (var n = c; n < end; n = n + 1u) {
            let r = first + n * 12u;
            let d = data[r + 10u];
            let a = clut_entry(d, j0);
            let b = clut_entry(d, j1);
            if (a < (d >> 16u)) {
                v0 = clut_read(r, a);
            }
            if (b < (d >> 16u)) {
                v1 = clut_read(r, b);
            }
            let dst = data[r + 1u] * CLUT_ENTRIES;
            clut[dst + j0] = v0;
            clut[dst + j1] = v1;
        }
    }
}

@compute @workgroup_size(8, 8)
fn display(@builtin(global_invocation_id) gid: vec3<u32>) {
    let w = prm(5u) * SCALE;
    let h = prm(6u) * SCALE;
    if (gid.x >= w || gid.y >= h) {
        return;
    }
    let psm = prm(2u);
    var sy = gid.y;
    if (prm(7u) != 0u) {
        sy = gid.y / 2u;
    }
    var c = read_sample(psm, prm(0u), prm(1u), prm(3u) + gid.x / SCALE, prm(4u) + sy / SCALE, (sy % SCALE) * SCALE + gid.x % SCALE);
    if (psm == PSMCT16 || psm == PSMCT16S) {
        c = ((c & 0x1Fu) << 3u) | ((c & 0x3E0u) << 6u) | ((c & 0x7C00u) << 9u);
    }
    c = c | 0xFF000000u;
    // The second read circuit (prm 9..18): its rectangle goes over the picture of the main one (PMODE ALP is 0xFF, all of it shows).
    if (prm(9u) != 0u) {
        let lx = i32(gid.x) - bitcast<i32>(prm(15u)) * i32(SCALE);
        let ly = i32(gid.y) - bitcast<i32>(prm(16u)) * i32(SCALE);
        if (lx >= 0 && ly >= 0 && u32(lx) < prm(17u) * SCALE && u32(ly) < prm(18u) * SCALE) {
            var oy = u32(ly);
            if (prm(7u) != 0u) {
                oy = oy / 2u;
            }
            let opsm = prm(12u);
            var o = read_sample(opsm, prm(10u), prm(11u), prm(13u) + u32(lx) / SCALE, prm(14u) + oy / SCALE, (oy % SCALE) * SCALE + u32(lx) % SCALE);
            if (opsm == PSMCT16 || opsm == PSMCT16S) {
                o = ((o & 0x1Fu) << 3u) | ((o & 0x3E0u) << 6u) | ((o & 0x7C00u) << 9u);
            }
            c = o | 0xFF000000u;
        }
    }
    // DISPLAY allows pictures up to 2048 x 2048, more than a field's area of `scratch` holds: never write past its end
    let at = prm(8u) + gid.y * w + gid.x;
    if (at < arrayLength(&scratch)) {
        scratch[at] = c;
    }
}

struct Setup {
    flags: u32,
    fbp: u32,
    fbw: u32,
    fpsm: u32,
    fbmsk: u32,
    zbp: u32,
    zpsm: u32,
    modes: u32,
    aref: u32,
    fix: u32,
    scax0: i32,
    scax1: i32,
    scay0: i32,
    scay1: i32,
    tbp: u32,
    tbw: u32,
    tpsm: u32,
    tw: u32,
    th: u32,
    cpsm: u32,
    csa: u32,
    minu: u32,
    maxu: u32,
    minv: u32,
    maxv: u32,
    ta0: u32,
    ta1: u32,
    fogcol: u32,
    clut: u32,
    zmax: u32,
    dec: u32,
    tf: Fmt,
    ff: Fmt,
    zf: Fmt,
    // Mipmapping (make_mip in gpu.cpp, docs/mipmap.md): 0 when the texture is sampled as before, else TEX1's fields; `mip_at` is where the
    // setup's table entry starts (word 0 is `mip`, words 1 to 6 the base pointer and buffer width of levels 1 to 6).
    mip: u32,
    mip_at: u32,
}

const F_IIP: u32 = 1u;
const F_TME: u32 = 2u;
const F_FGE: u32 = 4u;
const F_ABE: u32 = 8u;
const F_FST: u32 = 16u;
const F_ZMSK: u32 = 32u;
const F_ATE: u32 = 64u;
const F_DATE: u32 = 128u;
const F_DATM: u32 = 256u;
const F_ZTE: u32 = 512u;
const F_PABE: u32 = 1024u;
const F_COLCLAMP: u32 = 2048u;
const F_FBA: u32 = 4096u;
const F_TCC: u32 = 8192u;
const F_BILINEAR: u32 = 16384u;
const F_AEM: u32 = 32768u;

fn load_setup(at: u32) -> Setup {
    var s: Setup;
    s.flags = data[at];
    s.fbp = data[at + 1u];
    s.fbw = data[at + 2u];
    s.fpsm = data[at + 3u];
    s.fbmsk = data[at + 4u];
    s.zbp = data[at + 5u];
    s.zpsm = data[at + 6u];
    s.modes = data[at + 7u];
    s.aref = data[at + 8u];
    s.fix = data[at + 9u];
    s.scax0 = i32(data[at + 10u] & 0xFFFFu);
    s.scax1 = i32(data[at + 10u] >> 16u);
    s.scay0 = i32(data[at + 11u] & 0xFFFFu);
    s.scay1 = i32(data[at + 11u] >> 16u);
    s.tbp = data[at + 12u];
    s.tbw = data[at + 13u];
    s.tpsm = data[at + 14u];
    s.tw = data[at + 15u] & 0xFFu;
    s.th = data[at + 15u] >> 8u;
    s.cpsm = data[at + 16u];
    s.csa = data[at + 17u];
    s.minu = data[at + 18u] & 0xFFFFu;
    s.maxu = data[at + 18u] >> 16u;
    s.minv = data[at + 19u] & 0xFFFFu;
    s.maxv = data[at + 19u] >> 16u;
    s.ta0 = data[at + 20u] & 0xFFu;
    s.ta1 = (data[at + 20u] >> 8u) & 0xFFu;
    s.fogcol = data[at + 21u];
    s.clut = data[at + 22u];
    s.zmax = data[at + 23u];
    s.dec = data[at + 24u];
    s.tf = fmt_at(at + 25u);
    s.ff = fmt_at(at + 30u);
    s.zf = fmt_at(at + 35u);
    s.mip = 0u;
    s.mip_at = 0u;
    return s;
}

fn has(s: Setup, f: u32) -> bool {
    return (s.flags & f) != 0u;
}

fn mode(s: Setup, shift: u32, bits: u32) -> u32 {
    return (s.modes >> shift) & ((1u << bits) - 1u);
}

fn clamp255(v: i32) -> i32 {
    return clamp(v, 0, 255);
}

fn expand16(c: u32, s: Setup) -> u32 {
    let r = (c & 0x1Fu) << 3u;
    let g = ((c >> 5u) & 0x1Fu) << 3u;
    let b = ((c >> 10u) & 0x1Fu) << 3u;
    var a = s.ta0;
    if ((c & 0x8000u) != 0u) {
        a = s.ta1;
    } else if (has(s, F_AEM) && (c & 0x7FFFu) == 0u) {
        a = 0u;
    }
    return r | (g << 8u) | (b << 16u) | (a << 24u);
}

fn wrap_coord(v: i32, size: i32, m: u32, mn: u32, mx: u32) -> i32 {
    switch m {
        case 0u {
            return v & (size - 1);
        }
        case 1u {
            return clamp(v, 0, size - 1);
        }
        case 2u {
            return clamp(v, i32(mn), i32(mx));
        }
        default {
            return i32((u32(v) & mn) | mx);
        }
    }
}

fn texel_x(s: Setup, xi: i32) -> u32 {
    return u32(wrap_coord(xi, 1 << s.tw, mode(s, 24u, 2u), s.minu, s.maxu));
}

fn texel_y(s: Setup, yi: i32) -> u32 {
    return u32(wrap_coord(yi, 1 << s.th, mode(s, 26u, 2u), s.minv, s.maxv));
}

var<private> snapshot_lo: u32 = 0u;
var<private> snapshot_hi: u32 = 0u;
// The copy keeps `snapshot_run` words of every `snapshot_stride` (whole pages of a rectangle of the frame); between the runs it holds old data, never read.
var<private> snapshot_stride: u32 = 1u;
var<private> snapshot_run: u32 = 1u;
// A sprite that copies a rendered picture (a colour or depth format) at almost 1:1 but not exactly, with a slight zoom or a
// fractional offset, reads it on the inner-resolution grid (rt_copy, set per pixel in shade_at): texel X / SCALE and sub-sample
// X % SCALE on each axis. Read on the console's grid with the output pixel's own sub-sample, such a copy lands up to one console
// pixel off at SCALE > 1, and the picture blended over the frame draws a blocky fringe around everything with contrast. Digital
// Devil Saga blends the last frame, 0.2 % larger and half a pixel off, over each new one (an afterimage glow); exact 1:1 copies
// are unchanged.
var<private> rt_copy: bool = false;
// 1 / snapshot_stride, so that in_snapshot finds the place in a run without an integer division (the chip has none: it costs a long sequence)
var<private> snapshot_inv: f32 = 1.0;

// Whether graphics memory word `word` is in the batch's snapshot: inside its range and within one of its runs. The remainder by the stride
// comes from a float quotient that is at most one off for these numbers (word counts below 2^24), then put right: exactly what % gives.
fn in_snapshot(word: u32) -> bool {
    if (word < snapshot_lo || word >= snapshot_hi) {
        return false;
    }
    if (snapshot_run >= snapshot_stride) {
        return true;
    }
    let d = word - snapshot_lo;
    var r = i32(d) - i32(u32(f32(d) * snapshot_inv) * snapshot_stride);
    if (r < 0) {
        r = r + i32(snapshot_stride);
    }
    if (r >= i32(snapshot_stride)) {
        r = r - i32(snapshot_stride);
    }
    return u32(r) < snapshot_run;
}

fn load_texel(l: Loc, k: u32) -> u32 {
    if (in_snapshot(l.word)) {
        return (scratch[(l.word - snapshot_lo) * SCALE * SCALE + k] >> l.shift) & l.mask;
    }
    return load_at(l, k);
}

fn fetch_sub(s: Setup, xs: i32, ys: i32) -> u32 {
    let n = i32(SCALE);
    let tx = select(xs / n, (xs - n + 1) / n, xs < 0);
    let ty = select(ys / n, (ys - n + 1) / n, ys < 0);
    return fetch(s, tx, ty, u32(ys - ty * n) * SCALE + u32(xs - tx * n));
}

fn unpack4(c: u32) -> vec4<u32> {
    return vec4<u32>(c & 0xFFu, (c >> 8u) & 0xFFu, (c >> 16u) & 0xFFu, c >> 24u);
}

// The console's bilinear filter spreads over one console texel each way (a tent of half-width 1); on the inner grid that tent is
// exactly the sum of inner-grid bilinear reads at offsets m = -(SCALE-1)..SCALE-1 inner texels, weighted (SCALE - |m|) per axis
// (the tent is linear between multiples of 1/SCALE). So the copy keeps the inner resolution and the blur the game asked for: a
// narrower blur showed the previous frame's fine stripes crisp next to the current ones (flickering lines on striped lights).
fn sample_scaled(s: Setup, uin: f32, vin: f32) -> u32 {
    let nf = f32(SCALE);
    if (!has(s, F_BILINEAR)) {
        return fetch_sub(s, i32(floor(uin * nf)), i32(floor(vin * nf)));
    }
    // The same sum, taken apart by axis: each inner row is filtered across and cut, then the rows are filtered down and cut, in whole
    // numbers, as blend4 cuts its two mixes (rounded once at the end, a copy came out brighter than at native size). The position is
    // taken in whole sixteenths of a console texel first, as the console does; on the inner grid that is SCALE * k + 8 * SCALE - 8
    // sixteenths of an inner texel (k: the console position less half a texel, in sixteenths). Inner pixel x0 + i weighs
    // tent(i) * (16 - g) + tent(i - 1) * g, which is the bilinear sum above, gathered by pixel.
    let n = i32(SCALE);
    let us = n * i32(floor((uin - 0.5) * 16.0)) + 8 * n - 8;
    let vs = n * i32(floor((vin - 0.5) * 16.0)) + 8 * n - 8;
    let x0 = us >> 4u;
    let y0 = vs >> 4u;
    let gx = us & 15;
    let gy = vs & 15;
    let den = u32(16 * n * n);
    var acc = vec4<u32>(0u);
    for (var j = 1 - n; j <= n; j = j + 1) {
        var row = vec4<u32>(0u);
        for (var i = 1 - n; i <= n; i = i + 1) {
            row = row + tent_weight(i, n, gx) * unpack4(fetch_sub(s, x0 + i, y0 + j));
        }
        acc = acc + tent_weight(j, n, gy) * (row / den);
    }
    let o = min(acc / den, vec4<u32>(255u));
    return o.x | (o.y << 8u) | (o.z << 16u) | (o.w << 24u);
}

// Weight of inner pixel i (from the one left of the position) in sample_scaled: the tent at i and at i - 1, by the position g in sixteenths
fn tent_weight(i: i32, n: i32, g: i32) -> u32 {
    return u32(max(n - abs(i), 0) * (16 - g) + max(n - abs(i - 1), 0) * g);
}

fn texel_x_hd(s: Setup, xi: i32, hd_shift: u32) -> u32 {
    let m = mode(s, 24u, 2u);
    let mn = select(s.minu << hd_shift, (s.minu << hd_shift) | ((1u << hd_shift) - 1u), m == 3u);
    let mx = select(((s.maxu + 1u) << hd_shift) - 1u, s.maxu << hd_shift, m == 3u);
    return u32(wrap_coord(xi, 1 << (s.tw + hd_shift), m, mn, mx));
}

fn texel_y_hd(s: Setup, yi: i32, hd_shift: u32) -> u32 {
    let m = mode(s, 26u, 2u);
    let mn = select(s.minv << hd_shift, (s.minv << hd_shift) | ((1u << hd_shift) - 1u), m == 3u);
    let mx = select(((s.maxv + 1u) << hd_shift) - 1u, s.maxv << hd_shift, m == 3u);
    return u32(wrap_coord(yi, 1 << (s.th + hd_shift), m, mn, mx));
}

fn fetch(s: Setup, xi: i32, yi: i32, k: u32) -> u32 {
    return fetch_at(s, texel_x(s, xi), texel_y(s, yi), k);
}

fn fetch_at(s: Setup, x: u32, y: u32, k: u32) -> u32 {
    if (s.dec != 0xFFFFFFFFu) {
        // plan_decodes (gpu.cpp) gives a decoded texture only to a setup whose clamp or repeat region lies inside it, so x and y stay inside the
        // texture; the bound keeps the index inside the buffer in any case (in place of wgpu's run-time check, PS2_GPU_TRUSTED)
        let hd_shift = (s.dec >> 28u) & 7u;
        let dec_base = s.dec & 0x0FFFFFFFu;
        return decoded[min(dec_base + (y << (s.tw + hd_shift)) + x, arrayLength(&decoded) - 1u)];
    }
    return convert(s, load_texel(addr(s.tf, x, y), k));
}

fn convert(s: Setup, raw: u32) -> u32 {
    switch s.tpsm {
        case 0x00u, 0x30u {
            return raw;
        }
        case 0x01u, 0x31u {
            var a = s.ta0;
            if (has(s, F_AEM) && (raw & 0xFFFFFFu) == 0u) {
                a = 0u;
            }
            return (raw & 0xFFFFFFu) | (a << 24u);
        }
        case 0x02u, 0x0Au, 0x32u, 0x3Au {
            return expand16(raw, s);
        }
        case 0x13u, 0x1Bu {
            let e = clut[s.clut * CLUT_ENTRIES + (raw & 255u)];
            if (s.cpsm == PSMCT32 || s.cpsm == PSMCT24) {
                return e;
            }
            return expand16(e, s);
        }
        case 0x14u, 0x24u, 0x2Cu {
            let e = clut[s.clut * CLUT_ENTRIES + (((s.csa & 15u) * 16u + (raw & 15u)) & 511u)];
            if (s.cpsm == PSMCT32 || s.cpsm == PSMCT24) {
                return e;
            }
            return expand16(e, s);
        }
        default {
            return raw;
        }
    }
}

fn spread_x(x: u32) -> u32 {
    return (x & 1u) | ((x & 6u) << 1u) | ((x & 8u) << 3u) | ((x & 16u) << 4u) | ((x & 32u) << 5u);
}

fn spread_y(y: u32) -> u32 {
    return ((y & 1u) << 1u) | ((y & 6u) << 3u) | ((y & 8u) << 4u) | ((y & 16u) << 5u);
}

fn tap32(s: Setup, page: u32, n: u32, k: u32) -> u32 {
    let word = ((page + (n << 2u)) & 0x3FFFFFu) >> 2u;
    var raw = 0u;
    if (in_snapshot(word)) {
        raw = scratch[(word - snapshot_lo) * SCALE * SCALE + k];
    } else {
        raw = atomicLoad(&vram[word * SCALE * SCALE + k]);
    }
    return convert(s, raw & s.tf.mask);
}

// The 2D art of a game (text, icons, menus) is mostly sprites that map one texel to one pixel at the PS2's resolution. Upscaled,
// bilinear filtering spreads every texel edge over SCALE pixels and the text looks soft. With SHARP set (PS2_SHARP_2D), such a
// sprite narrows the blend between two texels to the middle of the step: 1 to two upscaled pixels, 2 to one. Inside a texel the
// colour is the texel's own and the edges stay smooth. A sprite that copies an upscaled picture one to one gets closer to the
// picture's own samples too (plain bilinear blends each with the same sample of the neighbouring pixel).
override SHARP: u32 = 0u;
// A 2D piece drawn as two triangles reads its texture only within the native pixels it covers when upscaled, as a sprite does (shade_at;
// PS2_SCALE_EDGES=0 turns it off)
override EDGE_CLAMP: bool = true;
var<private> sharp_sprite: bool = false;
var<private> upscaled_source: bool = false;
var<private> self_tex: bool = false;

fn sharpen(f: f32) -> f32 {
    return clamp((f - 0.5) * f32(SCALE) * 0.5 * f32(SHARP) + 0.5, 0.0, 1.0);
}

// One sample of an upscaled texture by its position in samples (SCALE per texel each way): the texel, then the sample in it.
fn tap_upscaled(s: Setup, hx: i32, hy: i32) -> u32 {
    let n = i32(SCALE);
    let tx = select(hx / n, (hx - n + 1) / n, hx < 0);
    let ty = select(hy / n, (hy - n + 1) / n, hy < 0);
    return fetch(s, tx, ty, u32(hy - ty * n) * SCALE + u32(hx - tx * n));
}

// Bilinear filtering of a texture the GS drew at the upscaled size (upscaled_source): between its own samples. Filtering between whole
// texels, each read at the sample the target pixel has, put the native pixel grid into copies that are not one to one (Urban
// Reign's knockout trail, a slightly zoomed copy of the last picture laid over the next, showed a mesh of dots and lines).
fn sample_upscaled(s: Setup, uin: f32, vin: f32) -> u32 {
    let u = uin * f32(SCALE) - 0.5;
    let v = vin * f32(SCALE) - 0.5;
    let x0 = i32(floor(u));
    let y0 = i32(floor(v));
    return blend4(tap_upscaled(s, x0, y0), tap_upscaled(s, x0 + 1, y0), tap_upscaled(s, x0, y0 + 1), tap_upscaled(s, x0 + 1, y0 + 1), u - f32(x0), v - f32(y0));
}

fn sample(s: Setup, uin: f32, vin: f32, k: u32) -> u32 {
    if (self_tex) {
        return convert(s, load_at(pix_fl, k));
    }
    if (rt_copy) {
        return sample_scaled(s, uin, vin);
    }
    if (s.dec != 0xFFFFFFFFu) {
        let hd_shift = (s.dec >> 28u) & 7u;
        if (hd_shift > 0u) {
            let scale_f = f32(1u << hd_shift);
            let uhd = uin * scale_f;
            let vhd = vin * scale_f;
            if (!has(s, F_BILINEAR)) {
                return fetch_at(s, texel_x_hd(s, i32(floor(uhd)), hd_shift), texel_y_hd(s, i32(floor(vhd)), hd_shift), k);
            }
            let u = uhd - 0.5;
            let v = vhd - 0.5;
            let x0 = i32(floor(u));
            let y0 = i32(floor(v));
            let xa = texel_x_hd(s, x0, hd_shift);
            let xb = texel_x_hd(s, x0 + 1, hd_shift);
            let ya = texel_y_hd(s, y0, hd_shift);
            let yb = texel_y_hd(s, y0 + 1, hd_shift);
            return blend4(fetch_at(s, xa, ya, k), fetch_at(s, xb, ya, k), fetch_at(s, xa, yb, k), fetch_at(s, xb, yb, k), u - f32(x0), v - f32(y0));
        }
    }
    if (!has(s, F_BILINEAR)) {
        return fetch(s, i32(floor(uin)), i32(floor(vin)), k);
    }
    if (SCALE > 1u && upscaled_source) {
        return sample_upscaled(s, uin, vin);
    }
    let u = uin - 0.5;
    let v = vin - 0.5;
    let x0 = i32(floor(u));
    let y0 = i32(floor(v));
    var fx = u - f32(x0);
    var fy = v - f32(y0);
    if (sharp_sprite) {
        fx = sharpen(fx);
        fy = sharpen(fy);
    }
    let xa = texel_x(s, x0);
    let xb = texel_x(s, x0 + 1);
    let ya = texel_y(s, y0);
    let yb = texel_y(s, y0 + 1);
    if (s.dec == 0xFFFFFFFFu && s.tpsm <= 1u) {
        // 32-bit colour: the page position and the position inside the page are separate sums of the x and the y part
        let pxa = (xa >> 6u) * 8192u + s.tf.base;
        let pxb = (xb >> 6u) * 8192u + s.tf.base;
        let pya = (ya >> 5u) * s.tf.per_row * 8192u;
        let pyb = (yb >> 5u) * s.tf.per_row * 8192u;
        let nxa = spread_x(xa);
        let nxb = spread_x(xb);
        let nya = spread_y(ya);
        let nyb = spread_y(yb);
        return blend4(tap32(s, pxa + pya, nxa | nya, k), tap32(s, pxb + pya, nxb | nya, k), tap32(s, pxa + pyb, nxa | nyb, k), tap32(s, pxb + pyb, nxb | nyb, k), fx, fy);
    }
    return blend4(fetch_at(s, xa, ya, k), fetch_at(s, xb, ya, k), fetch_at(s, xa, yb, k), fetch_at(s, xb, yb, k), fx, fy);
}

// Mip level n of the texture as a setup of its own (raster.cpp, level_setup): its base pointer and buffer width from the table, its size
// (TW and TH shifted by the level, at least one texel), the region of the clamp modes 2 and 3 shifted the same way, never the decoded copy.
fn level_setup(s: Setup, n: u32) -> Setup {
    var l = s;
    let w = data[s.mip_at + n];
    let bp = w & 0x3FFFu;
    let bw = (w >> 14u) & 0x3Fu;
    l.tbp = bp;
    l.tbw = bw;
    l.tf.base = bp * 256u;
    l.tf.per_row = max(1u, (bw * 64u) >> (s.tf.bits & 15u));
    l.tw = select(0u, s.tw - n, s.tw > n);
    l.th = select(0u, s.th - n, s.th > n);
    l.minu = s.minu >> n;
    l.maxu = s.maxu >> n;
    l.minv = s.minv >> n;
    l.maxv = s.maxv >> n;
    l.dec = 0xFFFFFFFFu;
    return l;
}

fn blend_levels(a: u32, b: u32, f: u32) -> u32 {
    let x = vec4<u32>(a & 0xFFu, (a >> 8u) & 0xFFu, (a >> 16u) & 0xFFu, a >> 24u);
    let y = vec4<u32>(b & 0xFFu, (b >> 8u) & 0xFFu, (b >> 16u) & 0xFFu, b >> 24u);
    let o = (x * (16u - f) + y * f) >> vec4<u32>(4u);
    return o.x | (o.y << 8u) | (o.z << 16u) | (o.w << 24u);
}

// Whether a setup's pixels can read a mip level above 0 (as mip_top_of in gpu.cpp): MXL > 0, a *_MIPMAP_* reduction filter, and with LCM = 1 a
// K above 0. A setup whose mipmap words only give reduction a filter of its own (MMIN 0 or 1, or MXL 0) reads level 0 like any other, and
// sprites keep the sampling of `point` (shade_at): Digital Devil Saga squeezes a 384-line picture into 160 lines with LCM = 1, K = 0, MMAG
// bilinear, MMIN nearest (so always MMAG, level 0); the finer rows of its last line must not blend in texture row 384, memory past the
// picture (a line along the bottom of its movies at 2x and 3x), which the clamp to the sprite's own pixels in shade_at prevents.
fn mip_levels(s: Setup) -> bool {
    if (!HAS_MIP || s.mip == 0u) {
        return false;
    }
    let mxl = (s.mip >> 1u) & 7u;
    let mmin = (s.mip >> 5u) & 7u;
    if (mxl == 0u || mmin < 2u) {
        return false;
    }
    if ((s.mip & 1u) != 0u) {
        return bitcast<i32>(((s.mip >> 16u) & 0xFFFu) << 20u) > 0;
    }
    return true;
}

struct Pick {
    level: u32,
    frac: u32,
    linear: u32,
}

// Keep the level of detail in sixteenths through the choice of filter, level and blend weight (lod.hpp, raster.cpp).
// Sampling stays in one place in plot(): each copy of sample() makes the shader slower to compile (FXC took minutes with six).
fn mip_pick(s: Setup, q: f32) -> Pick {
    var lod = bitcast<i32>(((s.mip >> 16u) & 0xFFFu) << 20u) >> 20u;
    if ((s.mip & 1u) == 0u) {
        let bits = bitcast<u32>(q);
        let l = (s.mip >> 8u) & 3u;
        let exponent = i32((bits >> 23u) & 255u) - 127;
        let steps = tables[T_LOD + ((bits >> 16u) & 127u)];
        lod -= (16i << l) * exponent + i32((steps >> (8u * l)) & 255u);
    }
    if (lod <= 0) {
        return Pick(0u, 0u, (s.mip >> 4u) & 1u);
    }
    let mmin = (s.mip >> 5u) & 7u;
    if (mmin < 2u) {
        return Pick(0u, 0u, mmin & 1u);
    }
    let linear = select(0u, 1u, mmin >= 4u);
    let mxl = (s.mip >> 1u) & 7u;
    let capped = min(u32(lod), 16u * mxl);
    if ((mmin & 1u) == 0u) {
        return Pick((capped + 8u) >> 4u, 0u, linear);
    }
    return Pick(capped >> 4u, capped & 15u, linear);
}

fn blend4(c00: u32, c10: u32, c01: u32, c11: u32, fx: f32, fy: f32) -> u32 {
    let a = vec4<f32>(vec4<u32>(c00 & 0xFFu, (c00 >> 8u) & 0xFFu, (c00 >> 16u) & 0xFFu, c00 >> 24u));
    let b = vec4<f32>(vec4<u32>(c10 & 0xFFu, (c10 >> 8u) & 0xFFu, (c10 >> 16u) & 0xFFu, c10 >> 24u));
    let c = vec4<f32>(vec4<u32>(c01 & 0xFFu, (c01 >> 8u) & 0xFFu, (c01 >> 16u) & 0xFFu, c01 >> 24u));
    let d = vec4<f32>(vec4<u32>(c11 & 0xFFu, (c11 >> 8u) & 0xFFu, (c11 >> 16u) & 0xFFu, c11 >> 24u));
    // As the GS (raster.cpp, sample_with): the position in whole sixteenths, each row mixed across and cut, then the rows mixed and
    // cut again. All values are whole numbers below 4096, so the floats are exact; * 0.0625 rather than / 16, which may be inexact.
    let gx = floor(fx * 16.0);
    let gy = floor(fy * 16.0);
    let top = floor((a * (16.0 - gx) + b * gx) * 0.0625);
    let bottom = floor((c * (16.0 - gx) + d * gx) * 0.0625);
    let o = vec4<u32>(min(floor((top * (16.0 - gy) + bottom * gy) * 0.0625), vec4<f32>(255.0)));
    return o.x | (o.y << 8u) | (o.z << 16u) | (o.w << 24u);
}

fn read_frame(s: Setup, l: Loc, k: u32) -> u32 {
    let raw = load_at(l, k);
    switch s.fpsm {
        case 0x01u {
            return raw | 0x80000000u;
        }
        case 0x02u, 0x0Au {
            var a = 0u;
            if ((raw & 0x8000u) != 0u) {
                a = 0x80000000u;
            }
            return ((raw & 0x1Fu) << 3u) | (((raw >> 5u) & 0x1Fu) << 11u) | (((raw >> 10u) & 0x1Fu) << 19u) | a;
        }
        default {
            return raw;
        }
    }
}

fn pack16(v: u32) -> u32 {
    var a = 0u;
    if ((v & 0x80000000u) != 0u) {
        a = 0x8000u;
    }
    return ((v >> 3u) & 0x1Fu) | (((v >> 11u) & 0x1Fu) << 5u) | (((v >> 19u) & 0x1Fu) << 10u) | a;
}

fn write_frame(s: Setup, l: Loc, k: u32, c: u32, mask: u32) {
    switch s.fpsm {
        case 0x02u, 0x0Au {
            let old = load_at(l, k);
            var m16 = pack16(mask);
            if ((mask & 0x80000000u) != 0u) {
                m16 = m16 | 0x8000u;
            }
            store_diff(l, k, old, (pack16(c) & ~m16) | (old & m16));
        }
        case 0x01u {
            let l32 = Loc(l.word, 0u, 0xFFFFFFFFu);
            let old = load_at(l32, k);
            let m = mask | 0xFF000000u;
            store(l32, k, (c & ~m) | (old & m));
        }
        default {
            if (l.mask != 0xFFFFFFFFu) {
                let old = load_at(l, k);
                store_diff(l, k, old, (c & ~mask) | (old & mask));
                return;
            }
            var v = c;
            if (mask != 0u) {
                let old = load_at(l, k);
                v = (c & ~mask) | (old & mask);
            }
            store(l, k, v);
        }
    }
}

struct Attr {
    r: f32,
    g: f32,
    b: f32,
    a: f32,
    s: f32,
    t: f32,
    q: f32,
    f: f32,
    z: u32,
}

// The frame and depth places of this thread's pixel for the current set-up (raster, worked out again only when the set-up changes): they
// depend on nothing else, and working them out for every shape cost two table reads, each a trip to memory before the pixel's own.
var<private> pix_fl: Loc;
var<private> pix_zl: Loc;

// A batch whose frame and depth buffer share memory (prm 11, its serial, is not 0; gpu.cpp, flush_batch). The frame and depth formats lay out
// their blocks differently, so one pixel's colour can land in the word that holds another pixel's depth, and the two threads would write it in
// no fixed order (God of War's ship: a different picture every run). Here each thread keeps its pixel's depth to itself: it starts from the
// memory as it was before the batch (the batch copy, which then covers the shared words) and goes on with the depths this pixel's shapes write,
// so the depth test sees exactly what it would see alone. The depth is written to the batch's list in `scratch` (prm 10) instead of to memory,
// and zmerge writes it after all colours: where a word is both, the depth is written last, the same in every run.
var<private> alias_serial: u32 = 0u;
var<private> alias_z: u32 = 0u;
var<private> alias_have = false;
var<private> alias_written = false;

// The depth now at the pixel's depth place: memory, or in a shared batch the thread's own copy.
fn depth_at(k: u32) -> u32 {
    if (alias_serial == 0u) {
        return load_at(pix_zl, k);
    }
    if (!alias_have) {
        alias_have = true;
        if (in_snapshot(pix_zl.word)) {
            alias_z = (scratch[(pix_zl.word - snapshot_lo) * SCALE * SCALE + k] >> pix_zl.shift) & pix_zl.mask;
        } else {
            alias_z = load_at(pix_zl, k);
        }
    }
    return alias_z;
}

// The scissor, the scan mask and the depth test of a pixel, done by shade_at as soon as the shape's depth there is known, before its colour
// and texture coordinates are worked out (plot then skips them). They only read, so doing them first changes nothing drawn; but in the God of
// War fights every covered pixel of a third of the (shape, 8 x 2 group) pairs fails the depth test, and such a group now leaves before the
// attribute sums.
fn early(s: Setup, x: i32, y: i32, k: u32, zin: u32) -> bool {
    if (x < s.scax0 || x > s.scax1 || y < s.scay0 || y > s.scay1) {
        return false;
    }
    let scanmsk = mode(s, 28u, 2u);
    if (scanmsk == 2u && (y & 1) == 0) {
        return false;
    }
    if (scanmsk == 3u && (y & 1) != 0) {
        return false;
    }
    if (has(s, F_ZTE)) {
        let ztst = mode(s, 8u, 2u);
        if (ztst == 0u) {
            return false;
        }
        if (ztst != 1u) {
            let z = min(zin, s.zmax);
            let old = depth_at(k) & s.zmax;
            if ((ztst == 2u && z < old) || (ztst == 3u && z <= old)) {
                return false;
            }
        }
    }
    return true;
}

fn plot(s: Setup, x: i32, y: i32, k: u32, at: Attr) {
    let ux = u32(x);
    let uy = u32(y);
    let z = min(at.z, s.zmax);
    let fl = pix_fl;
    var zl = Loc(0u, 0u, 0u);

    var dst = 0u;
    var have_dst = false;
    if (has(s, F_DATE)) {
        dst = read_frame(s, fl, k);
        have_dst = true;
        if (((dst & 0x80000000u) != 0u) != has(s, F_DATM)) {
            return;
        }
    }

    let zte = has(s, F_ZTE);
    if (zte) {
        zl = pix_zl;
    }

    var r = i32(at.r);
    var g = i32(at.g);
    var b = i32(at.b);
    var a = i32(at.a);
    if (has(s, F_TME)) {
        var u: f32;
        var v: f32;
        var q = 1.0;
        var nu = 0.0;
        var nv = 0.0;
        if (has(s, F_FST)) {
            u = at.s / 16.0;
            v = at.t / 16.0;
        } else {
            q = at.q;
            if (q == 0.0) {
                q = 1.0;
            }
            nu = at.s / q;
            nv = at.t / q;
            u = nu * f32(1u << s.tw);
            v = nv * f32(1u << s.th);
        }
        // One level (two when *_MIPMAP_LINEAR blends): without mipmap words that is level 0 with the setup as it is, as before.
        var base = s;
        var p = Pick(0u, 0u, 0u);
        if (HAS_MIP && s.mip != 0u) {
            p = mip_pick(s, q);
            if (p.linear != 0u) {
                base.flags = base.flags | F_BILINEAR;
            } else {
                base.flags = base.flags & ~F_BILINEAR;
            }
        }
        let levels = select(1u, 2u, p.frac != 0u);
        var t = 0u;
        for (var i = 0u; i < levels; i = i + 1u) {
            let n = p.level + i;
            var l = base;
            var lu = u;
            var lv = v;
            if (n != 0u) {
                l = level_setup(base, n);
                if (has(s, F_FST)) {
                    lu = u / f32(1u << n);
                    lv = v / f32(1u << n);
                } else {
                    lu = nu * f32(1u << l.tw);
                    lv = nv * f32(1u << l.th);
                }
            }
            let c = sample(l, lu, lv, k);
            if (i == 0u) {
                t = c;
            } else {
                t = blend_levels(t, c, p.frac);
            }
        }
        let tr = i32(t & 0xFFu);
        let tg = i32((t >> 8u) & 0xFFu);
        let tb = i32((t >> 16u) & 0xFFu);
        let ta = i32(t >> 24u);
        let tcc = has(s, F_TCC);
        switch mode(s, 20u, 2u) {
            case 0u {
                r = clamp255((tr * r) >> 7u);
                g = clamp255((tg * g) >> 7u);
                b = clamp255((tb * b) >> 7u);
                if (tcc) {
                    a = clamp255((ta * a) >> 7u);
                }
            }
            case 1u {
                r = tr;
                g = tg;
                b = tb;
                if (tcc) {
                    a = ta;
                }
            }
            case 2u {
                r = clamp255(((tr * r) >> 7u) + a);
                g = clamp255(((tg * g) >> 7u) + a);
                b = clamp255(((tb * b) >> 7u) + a);
                if (tcc) {
                    a = clamp255(ta + a);
                }
            }
            default {
                r = clamp255(((tr * r) >> 7u) + a);
                g = clamp255(((tg * g) >> 7u) + a);
                b = clamp255(((tb * b) >> 7u) + a);
                if (tcc) {
                    a = ta;
                }
            }
        }
    }
    if (has(s, F_FGE)) {
        let f = i32(at.f);
        let fr = i32(s.fogcol & 0xFFu);
        let fg = i32((s.fogcol >> 8u) & 0xFFu);
        let fb = i32((s.fogcol >> 16u) & 0xFFu);
        r = (f * r + (255 - f) * fr) >> 8u;
        g = (f * g + (255 - f) * fg) >> 8u;
        b = (f * b + (255 - f) * fb) >> 8u;
    }

    var write_fb = true;
    var write_z = !has(s, F_ZMSK);
    var write_alpha = true;
    if (has(s, F_ATE)) {
        let av = u32(a);
        var ok = false;
        switch mode(s, 0u, 3u) {
            case 0u {
                ok = false;
            }
            case 1u {
                ok = true;
            }
            case 2u {
                ok = av < s.aref;
            }
            case 3u {
                ok = av <= s.aref;
            }
            case 4u {
                ok = av == s.aref;
            }
            case 5u {
                ok = av >= s.aref;
            }
            case 6u {
                ok = av > s.aref;
            }
            default {
                ok = av != s.aref;
            }
        }
        if (!ok) {
            switch mode(s, 4u, 2u) {
                case 0u {
                    return;
                }
                case 1u {
                    write_z = false;
                }
                case 2u {
                    write_fb = false;
                }
                default {
                    write_z = false;
                    write_alpha = false;
                }
            }
        }
    }

    if (write_fb) {
        let colclamp = has(s, F_COLCLAMP);
        if (has(s, F_ABE) && (!has(s, F_PABE) || (a & 0x80) != 0)) {
            if (!have_dst) {
                dst = read_frame(s, fl, k);
            }
            let cd = vec3<i32>(i32(dst & 0xFFu), i32((dst >> 8u) & 0xFFu), i32((dst >> 16u) & 0xFFu));
            let cs = vec3<i32>(r, g, b);
            let ad = i32(dst >> 24u);
            let ba = mode(s, 12u, 2u);
            let bb = mode(s, 14u, 2u);
            let bc = mode(s, 16u, 2u);
            let bd = mode(s, 18u, 2u);
            var cc = i32(s.fix);
            if (bc == 0u) {
                cc = a;
            } else if (bc == 1u) {
                cc = ad;
            }
            var av = vec3<i32>(0);
            var bv = vec3<i32>(0);
            var dv = vec3<i32>(0);
            if (ba == 0u) {
                av = cs;
            } else if (ba == 1u) {
                av = cd;
            }
            if (bb == 0u) {
                bv = cs;
            } else if (bb == 1u) {
                bv = cd;
            }
            if (bd == 0u) {
                dv = cs;
            } else if (bd == 1u) {
                dv = cd;
            }
            var o = (((av - bv) * cc) >> vec3<u32>(7u)) + dv;
            if (colclamp) {
                o = clamp(o, vec3<i32>(0), vec3<i32>(255));
            } else {
                o = o & vec3<i32>(0xFF);
            }
            r = o.x;
            g = o.y;
            b = o.z;
        } else if (!colclamp) {
            r = r & 0xFF;
            g = g & 0xFF;
            b = b & 0xFF;
        }
        var out_a = u32(a & 0xFF);
        if (has(s, F_FBA)) {
            out_a = out_a | 0x80u;
        }
        var mask = s.fbmsk;
        if (!write_alpha) {
            mask = mask | 0xFF000000u;
        }
        write_frame(s, fl, k, u32(r) | (u32(g) << 8u) | (u32(b) << 16u) | (out_a << 24u), mask);
    }
    if (write_z && zte) {
        if (alias_serial != 0u) {
            alias_z = z & zl.mask;
            alias_have = true;
            alias_written = true;
        } else {
            store(zl, k, z);
        }
    }
}

const PRIM_WORDS: u32 = 28u;
const SETUP_WORDS: u32 = 40u;
const MIP_WORDS: u32 = 8u;

fn fat(i: u32) -> f32 {
    return bitcast<f32>(data[i]);
}

fn vertex_attr(p: u32, n: u32) -> vec4<f32> {
    let c = data[p + 12u + n];
    return vec4<f32>(f32(c & 0xFFu), f32((c >> 8u) & 0xFFu), f32((c >> 16u) & 0xFFu), f32(c >> 24u));
}

fn vertex_tex(p: u32, n: u32) -> vec4<f32> {
    return vec4<f32>(fat(p + 15u + n * 3u), fat(p + 16u + n * 3u), fat(p + 17u + n * 3u), f32((data[p + 11u] >> (n * 8u)) & 0xFFu));
}

fn z_at(p: u32, d: f32) -> u32 {
    let z0 = data[p + 24u];
    let step = floor(d);
    if (step >= 0.0) {
        return z0 + u32(min(step, f32(0xFFFFFFFFu - z0)));
    }
    return z0 - u32(min(-step, f32(z0)));
}

fn edge_in(w: f32, inclusive: u32) -> bool {
    return w > 0.0 || (w == 0.0 && inclusive != 0u);
}

// The edge from (ax, ay) to (bx, by) at (qx, qy), positive on its left, always worked out from the lower of its two corners. Two
// triangles that share an edge name its corners in opposite orders, and only the same operations in the same order give exactly
// opposite values there: a shader compiler may fuse a*b - c*d into one fma, and fma(a, b, -cd) is not -fma(c, d, -ab) in the last
// bit. A sample that lies on the shared edge (at 3x every few samples along the diagonal of a full-screen fade, whose vertices sit
// on whole pixels while the samples sit on thirds) then went to both halves (drawn twice, a dark dot in a fade) or to neither (a
// dot of the picture below showing through a black screen). Computed one way for both, it goes to exactly one, by the edge rule.
fn edge_at(ax: f32, ay: f32, bx: f32, by: f32, qx: f32, qy: f32) -> f32 {
    let swap = bx < ax || (bx == ax && by < ay);
    let lx = select(ax, bx, swap);
    let ly = select(ay, by, swap);
    let hx = select(bx, ax, swap);
    let hy = select(by, ay, swap);
    let w = cross2(lx - qx, hy - qy, hx - qx, ly - qy);
    return select(w, -w, swap);
}

fn shade_at(p: u32, s: Setup, x: i32, y: i32, k: u32, px: f32, py: f32) {
    rt_copy = false;
    // word 1: the kind of shape in the low byte, bit 8 when the texture is an upscaled picture the GS drew (gpu.cpp, kUpscaledSource),
    // bit 9 when a nearest triangle reads strictly its own framebuffer pixel (gpu.cpp, kSelfTex)
    let kind = data[p + 1u] & 0xFFu;
    upscaled_source = (data[p + 1u] & 0x100u) != 0u;
    self_tex = (data[p + 1u] & 0x200u) != 0u;
    var at: Attr;
    sharp_sprite = false;
    switch kind {
        case 0u {
            let x0 = fat(p + 4u);
            let y0 = fat(p + 5u);
            let x1 = fat(p + 6u);
            let y1 = fat(p + 7u);
            let x2 = fat(p + 8u);
            let y2 = fat(p + 9u);
            let inv = fat(p + 10u);
            let s0 = edge_at(x1, y1, x2, y2, px, py) * inv;
            let s1 = edge_at(x2, y2, x0, y0, px, py) * inv;
            let c2 = edge_at(x0, y0, x1, y1, px, py) * inv;
            let inclusive = data[p + 27u];
            // An edge that is exactly horizontal or vertical decides coverage at the console pixel's centre, as a sprite does
            // below: 2D pieces laid side by side for the console's grid (Digital Devil Saga's solar-noise dial is two
            // rectangles, x 27-56.5 and 57-86.5) leave a gap narrower than a pixel that covers no console pixel centre but
            // does cover the finer samples of a scaled picture (a seam). Slanted edges keep the finer samples.
            let cx = f32(x);
            let cy = f32(y);
            // Only for half of an upright rectangle (one horizontal and one vertical edge) at one depth, i.e. a 2D piece: its
            // other half shares the slanted edge and tests it the same way. A triangle with a single straight edge next to other
            // triangles' slanted edges would decide that line differently from its neighbours (specks along the dial's inner
            // fan, drawn untextured), and small 3D triangles often have straight edges by chance on the 1/16-pixel grid (specks
            // in hair). So: textured, one depth, one horizontal and one vertical edge.
            let flat = y0 == y1 || y1 == y2 || y2 == y0;
            let upright = x0 == x1 || x1 == x2 || x2 == x0;
            let level = fat(p + 25u) == 0.0 && fat(p + 26u) == 0.0;
            let rect = SCALE > 1u && flat && upright && level && has(s, F_TME);
            let a0 = rect && (x1 == x2 || y1 == y2);
            let a1 = rect && (x2 == x0 || y2 == y0);
            let a2 = rect && (x0 == x1 || y0 == y1);
            let ce0 = edge_at(x1, y1, x2, y2, cx, cy) * inv;
            let ce1 = edge_at(x2, y2, x0, y0, cx, cy) * inv;
            let ce2 = edge_at(x0, y0, x1, y1, cx, cy) * inv;
            // Such a half covers a sample only when the console pixel's centre lies in the whole rectangle, i.e. the triangle's
            // bounding box (left and top inclusive, as the edge rule): the half's own two straight edges are only two of the
            // rectangle's four. Tested on those two alone, the half below a diagonal took the samples next to its far corner whose
            // pixel centre is in the rectangle to its left or above, while that rectangle took them too (its pixel), and the
            // samples there that neither half wanted stayed empty: every shared edge of a mesh of 2D pieces drew a line, bright
            // where an added glow was drawn twice (Medal of Honor: Vanguard's muzzle flash at 4x, public #114).
            let rx0 = min(x0, min(x1, x2));
            let rx1 = max(x0, max(x1, x2));
            let ry0 = min(y0, min(y1, y2));
            let ry1 = max(y0, max(y1, y2));
            if (rect && (cx < rx0 || cx >= rx1 || cy < ry0 || cy >= ry1)) {
                return;
            }
            // Inside the rectangle the diagonal decides at the sample (the two halves meet there at the finer resolution); a sample
            // outside the rectangle (past its right or bottom edge, in a pixel whose centre is inside) belongs to the half that holds
            // the pixel's centre, as on the console, and takes its colour, texture coordinates and depth from that centre on the axis
            // it is outside on only, not from beyond the shape: past the right edge it keeps its own row, past the bottom edge its own
            // column. Moved to the centre on both, every sample of such a column took the colour of the console pixel's top row, so a
            // detail finer than a console row inside it was lost there: a break in a thin line at 2x and up wherever two 2D pieces
            // leave a gap narrower than a pixel (the top outline of Digital Devil Saga's move-name banner, pieces x 134-243.5,
            // 244-268.5, 269-273.5 and 274-383.5). Both halves see the same rectangle, so each such sample is taken by exactly one of them; a sliver
            // whose straight edge passes a pixel centre does not spread into the rows beyond it (lines along the rain ripples).
            let inside = px >= rx0 && px < rx1 && py >= ry0 && py < ry1;
            let at_s = !rect || inside;
            let in0 = a0 || edge_in(select(ce0, s0, at_s), inclusive & 1u);
            let in1 = a1 || edge_in(select(ce1, s1, at_s), inclusive & 2u);
            let in2 = a2 || edge_in(select(ce2, c2, at_s), inclusive & 4u);
            if (!in0 || !in1 || !in2) {
                return;
            }
            let extended = !at_s;
            var qx = select(px, cx, extended && px >= rx1);
            var qy = select(py, cy, extended && py >= ry1);
            // The finer samples of the last native pixel row and column lie past its corner (x + 1/SCALE ...), where a 2D piece's
            // texture coordinates run on beyond the texels the console reads: the neighbour on the texture sheet (another letter,
            // another icon, the sheet's border) shows as a thin line along the piece's right and bottom edges, filtered or not (lines
            // around text and in menus at 2x and up). As for sprites: the colour, texture coordinates and depth are taken within the
            // native pixels the rectangle covers, so its edges end on its own texels as at native size; inside it nothing changes.
            // Only the last native column and row move (the samples there all take the place of its corner, which the console reads);
            // at 1x `rect` is false. An upscaled picture read back by its own samples (a full-screen effect drawn in strips) is left
            // alone, as for sprites: its samples lie inside the native pixels it covers, and flattening them would make each strip's
            // last column blocky.
            if (rect && EDGE_CLAMP && !upscaled_source) {
                let ax = ceil(rx0);
                let ay = ceil(ry0);
                qx = clamp(qx, ax, max(ax, ceil(rx1) - 1.0));
                qy = clamp(qy, ay, max(ay, ceil(ry1) - 1.0));
            }
            let w0 = cross2(x1 - qx, y2 - qy, x2 - qx, y1 - qy) * inv;
            let w1 = cross2(x2 - qx, y0 - qy, x0 - qx, y2 - qy) * inv;
            let w2 = 1.0 - w0 - w1;
            let tz = z_at(p, sum2(fat(p + 25u), fat(p + 26u), w1, w2));
            if (!early(s, x, y, k, tz)) {
                return;
            }
            // Colour and fog as the first vertex's value plus weighted differences, like the depth: a value that is the same
            // at all vertices (flat shading) comes out exactly instead of a hair below, which truncation would turn into one
            // less (raster.cpp, lerp3).
            let c0 = vertex_attr(p, 0u);
            let c = bary4(c0, vertex_attr(p, 1u), vertex_attr(p, 2u), w1, w2);
            let t0 = vertex_tex(p, 0u);
            let t1 = vertex_tex(p, 1u);
            let t2 = vertex_tex(p, 2u);
            var t = weighted4(t0, t1, t2, w0, w1, w2);
            t.w = bary1(t0.w, t1.w, t2.w, w1, w2);
            at = Attr(c.x, c.y, c.z, c.w, t.x, t.y, t.z, t.w, tz);
        }
        case 1u {
            let x0 = fat(p + 4u);
            let y0 = fat(p + 5u);
            let dx = fat(p + 6u);
            let dy = fat(p + 7u);
            if (SCALE > 1u && (f32(x) < min(x0, x0 + dx) || f32(x) >= max(x0, x0 + dx) || f32(y) < min(y0, y0 + dy) || f32(y) >= max(y0, y0 + dy))) {
                return;
            }
            if (!early(s, x, y, k, data[p + 24u])) {
                return;
            }
            let a = vertex_tex(p, 0u);
            let b = vertex_tex(p, 1u);
            var du = b.x - a.x;
            var dv = b.y - a.y;
            if (has(s, F_FST)) {
                du = du / 16.0;
                dv = dv / 16.0;
            } else {
                var q = b.z;
                if (q == 0.0) {
                    q = 1.0;
                }
                du = du / q * f32(1u << s.tw);
                dv = dv / q * f32(1u << s.th);
            }
            // one texel to one pixel at the PS2's resolution (within 2 %): 2D art drawn at its own size
            sharp_sprite = SHARP != 0u && SCALE > 1u && abs(abs(du) - abs(dx)) <= abs(dx) * 0.02 && abs(abs(dv) - abs(dy)) <= abs(dy) * 0.02;
            // The GS samples a pixel at its top left corner, and 2D art is laid out for that: a sprite from x.5 with texels from u.5
            // puts every pixel on a texel centre. Upscaled, the samples x, x + 1/SCALE ... spread from that corner
            // across the pixel, so half of them fell between two texels and blended them: text was soft and half a pixel off. Each
            // sample stands for its own place in the pixel instead (its centre, less the half pixel the corner is from the middle).
            let centre = select(0.0, 0.5 / f32(SCALE) - 0.5, SCALE > 1u);
            var ux = px + centre;
            var uy = py + centre;
            let is_hd_override = s.dec != 0xFFFFFFFFu && ((s.dec >> 28u) & 7u) > 0u;
            let direct = s.tpsm == 0x00u || s.tpsm == 0x01u || s.tpsm == 0x02u || s.tpsm == 0x0Au || s.tpsm >= 0x30u;
            // (a bilinear read of an upscaled picture is exact one to one by itself: snapped, all its samples would read the same spot)
            let point = has(s, F_TME) && !is_hd_override && (!has(s, F_BILINEAR) || (direct && !upscaled_source)) && !mip_levels(s);
            let near_x = abs(abs(du) - abs(dx)) <= abs(dx) * 0.05;
            let near_y = abs(abs(dv) - abs(dy)) <= abs(dy) * 0.05;
            let exact = abs(du) >= abs(dx) * 0.999 && abs(dv) >= abs(dy) * 0.999;
            rt_copy = SCALE > 1u && has(s, F_TME) && direct && s.dec == 0xFFFFFFFFu && near_x && near_y && !exact;
            // A sprite drawn one texel to one pixel reads at the console pixel's corner, as at native size. A picture shrunk onto
            // the screen does not: snapped, every sample of a pixel read the same spot and the picture came out at the console's
            // resolution in blocks of SCALE x SCALE (Digital Devil Saga's movies, 384 lines squeezed into 160, at 4x). Its
            // samples keep their own places; the clamp below keeps them on the texels the sprite covers.
            if (point && near_x && abs(du) >= abs(dx) * 0.999) {
                ux = f32(x);
            }
            if (point && near_y && abs(dv) >= abs(dy) * 0.999) {
                uy = f32(y);
            }
            let cx = f32(x);
            let cy = f32(y);
            if (SCALE > 1u && (cx < min(x0, x0 + dx) || cx >= max(x0, x0 + dx) || cy < min(y0, y0 + dy) || cy >= max(y0, y0 + dy))) {
                return;
            }
            // Upscaled, the extra samples of the last native pixel row and column sit past it (x + 1/3, x + 2/3 ...), so a bilinear
            // sprite reads up to most of a texel beyond the ones it covers at native size: the neighbour in the texture shows as a
            // line along that edge (button icons cut from a sheet get a dark line under them). Keep the sample within the native
            // pixels the sprite covers: inside it still blends smoothly, at its edges it ends on its own texels as at native size.
            // (An upscaled picture read by its own samples needs no such clamp: they lie inside the native pixels the sprite covers.)
            if (SCALE > 1u && !upscaled_source) {
                let ax = ceil(min(x0, x0 + dx));
                let ay = ceil(min(y0, y0 + dy));
                ux = clamp(ux, ax, max(ax, ceil(max(x0, x0 + dx)) - 1.0));
                uy = clamp(uy, ay, max(ay, ceil(max(y0, y0 + dy)) - 1.0));
            }
            var tx = 0.0;
            var ty = 0.0;
            if (dx != 0.0) {
                tx = (ux - x0) / dx;
            }
            if (dy != 0.0) {
                ty = (uy - y0) / dy;
            }
            let c = vertex_attr(p, 1u);
            at = Attr(c.x, c.y, c.z, c.w, lerp1(a.x, b.x, tx), lerp1(a.y, b.y, ty), b.z, b.w, data[p + 24u]);
        }
        case 2u {
            let x0 = fat(p + 4u);
            let y0 = fat(p + 5u);
            let x1 = fat(p + 6u);
            let y1 = fat(p + 7u);
            let steps = i32(data[p + 8u]);
            let count = max(steps, 1);
            var guess = 0;
            if (abs(x1 - x0) >= abs(y1 - y0)) {
                if (x1 != x0) {
                    guess = i32(round((px - x0) / (x1 - x0) * f32(steps)));
                }
            } else {
                guess = i32(round((py - y0) / (y1 - y0) * f32(steps)));
            }
            var hit = -1;
            for (var k = guess - 1; k <= guess + 1; k = k + 1) {
                if (k < 0 || k >= count || hit >= 0) {
                    continue;
                }
                var t = 0.0;
                if (steps != 0) {
                    t = f32(k) / f32(steps);
                }
                if (i32(round(x0 + (x1 - x0) * t)) == x && i32(round(y0 + (y1 - y0) * t)) == y) {
                    hit = k;
                }
            }
            if (hit < 0) {
                return;
            }
            var t = 0.0;
            if (steps != 0) {
                t = f32(hit) / f32(steps);
            }
            let lz = z_at(p, fat(p + 25u) * t);
            if (!early(s, x, y, k, lz)) {
                return;
            }
            let c0 = vertex_attr(p, 0u);
            let c = lerp4(c0, vertex_attr(p, 1u), t);
            let e0 = vertex_tex(p, 0u);
            let e1 = vertex_tex(p, 1u);
            var tex = weighted2(e0, e1, t);
            tex.w = lerp1(e0.w, e1.w, t);
            at = Attr(c.x, c.y, c.z, c.w, tex.x, tex.y, tex.z, tex.w, lz);
        }
        default {
            if (x != i32(data[p + 4u]) || y != i32(data[p + 5u])) {
                return;
            }
            if (!early(s, x, y, k, data[p + 24u])) {
                return;
            }
            let c = vertex_attr(p, 0u);
            let t = vertex_tex(p, 0u);
            at = Attr(c.x, c.y, c.z, c.w, t.x, t.y, t.z, t.w, data[p + 24u]);
        }
    }
    plot(s, x, y, k, at);
}

@compute @workgroup_size(64)
fn decode(@builtin(global_invocation_id) gid: vec3<u32>) {
    let i = gid.x + gid.y * 64u * 1024u;
    if (i >= prm(2u)) {
        return;
    }
    let s = load_setup(prm(0u));
    let x = i & ((1u << s.tw) - 1u);
    // prm(3u) is the starting texel row (0 for full/cached decodes; >= 0 for partial-row picture decodes).
    let y = prm(3u) + (i >> s.tw);
    decoded[prm(1u) + i] = convert(s, load_at(addr(s.tf, x, y), 0u));
}

@compute @workgroup_size(64)
fn snapshot(@builtin(global_invocation_id) gid: vec3<u32>) {
    let i = gid.x + gid.y * 64u * 1024u;
    if (i >= prm(1u)) {
        return;
    }
    let run = prm(3u) * SCALE * SCALE;
    let at = (i / run) * prm(2u) * SCALE * SCALE + i % run;
    scratch[at] = atomicLoad(&vram[prm(0u) * SCALE * SCALE + at]);
}

// zmerge: the depths a shared batch kept back (raster, depth_at), written after its colours. prm 0 the batch's setups (its depth format words),
// 1 the list in `scratch` (two words per sample of the batch's box: depth, serial), 2 the batch's serial, 3 / 4 the box's first sample column and row,
// 5 its width and 6 its number of samples. With prm 2 = 0 (before the draw) it only clears the list's serials: a sample no shape reaches keeps
// what an earlier user of `scratch` left there, which must not pass for this batch's serial.
@compute @workgroup_size(64)
fn zmerge(@builtin(global_invocation_id) gid: vec3<u32>) {
    let i = gid.x + gid.y * 64u * 1024u;
    if (i >= prm(6u)) {
        return;
    }
    if (prm(2u) == 0u) {
        scratch[prm(1u) + i * 2u + 1u] = 0u;
        return;
    }
    if (scratch[prm(1u) + i * 2u + 1u] != prm(2u)) {
        return;
    }
    let sx = prm(3u) + i % prm(5u);
    let sy = prm(4u) + i / prm(5u);
    store(addr(fmt_at(prm(0u) + 35u), sx / SCALE, sy / SCALE), (sy % SCALE) * SCALE + sx % SCALE, scratch[prm(1u) + i * 2u]);
}

@compute @workgroup_size(64)
fn resolve(@builtin(global_invocation_id) gid: vec3<u32>) {
    let i = prm(0u) + gid.x + gid.y * 64u * 1024u;
    if (i >= 1048576u) {
        return;
    }
    scratch[i] = atomicLoad(&vram[i * SCALE * SCALE]);
}

@compute @workgroup_size(TILE, ROWS)
fn raster(@builtin(workgroup_id) wid: vec3<u32>, @builtin(local_invocation_id) lid: vec3<u32>) {
    let group = wid.x + wid.y * 1024u;
    // with STRIPS or SPLIT the workgroups are the strips, TILE / 2 per tile
    let split = STRIPS || SPLIT;
    let index = select(group, group / (TILE / 2u), split);
    let strip = select(0u, group % (TILE / 2u), split);
    if (index >= prm(3u)) {
        return;
    }
    // per tile: (x | y << 16, start of its list), the next entry's start ends it; with STRIPS: (x | y << 16, start of each strip's list, end of the last)
    let tile = prm(0u) + index * select(2u, TILE / 2u + 2u, STRIPS);
    let origin = data[tile];
    let at = tile + 1u + select(0u, strip, STRIPS);  // SPLIT: every strip walks its tile's one list
    let sx = (origin & 0xFFFFu) * TILE + lid.x;
    let sy = (origin >> 16u) * TILE + strip * 2u + lid.y;
    let x = i32(sx / SCALE);
    let y = i32(sy / SCALE);
    let k = (sy % SCALE) * SCALE + sx % SCALE;
    let px = f32(x) + f32(sx % SCALE) / f32(SCALE);
    let py = f32(y) + f32(sy % SCALE) / f32(SCALE);
    let first = data[at];
    let count = data[at + select(2u, 1u, STRIPS)] - first;
    let lists = prm(4u);
    let prims = prm(1u);
    let setups = prm(2u);
    snapshot_lo = prm(5u);
    snapshot_hi = prm(6u);
    snapshot_stride = max(prm(7u), 1u);
    snapshot_run = prm(8u);
    snapshot_inv = 1.0 / f32(snapshot_stride);
    let mips = prm(9u);
    alias_serial = prm(11u);
    // Every set-up of a batch has the same frame and depth buffer: the batch key (gpu.cpp, cache.key) is FRAME's base, width and format and
    // ZBUF's base and format, the only inputs of a set-up's frame and depth format words (30 to 39, fmt_words). So the pixel's frame and depth
    // places are worked out once here, from the batch's first set-up, instead of on every change of set-up.
    pix_fl = addr(fmt_at(setups + 30u), u32(x), u32(y));
    pix_zl = addr(fmt_at(setups + 35u), u32(x), u32(y));
    // The pixel's place packed as a shape box is (x | y << 16): a box word minus it, or it minus a box word, has its bit 15 or 31 set exactly
    // when that side of the box excludes the pixel (all values are below 2048, a box is never empty, and a borrow out of the low half only
    // happens when the low half already says "outside").
    let xy = u32(x) | (u32(y) << 16u);
    for (var h = first; h < first + count; h = h + 1u) {
        let p = prims + ((data[lists + (h >> 1u)] >> ((h & 1u) * 16u)) & 0xFFFFu) * PRIM_WORDS;
        let lo = data[p + 2u];
        let hi = data[p + 3u];
        if ((((xy - lo) | (hi - xy)) & 0x80008000u) != 0u) {
            continue;
        }
        // The set-up is read again for every shape that reaches the pixel, not kept from the shape before: its words are the same for the whole
        // group of threads and come from the cache, while a set-up kept across the loop (with the index it belongs to) cost the Intel compiler
        // more than the reads (draw program 5 to 6 % faster in the God of War fights).
        let si = data[p];
        var s = load_setup(setups + si * SETUP_WORDS);
        if (HAS_MIP && mips != 0xFFFFFFFFu) {
            s.mip_at = mips + si * MIP_WORDS;
            s.mip = data[s.mip_at];
        }
        shade_at(p, s, x, y, k, px, py);
    }
    if (alias_written) {  // a shared batch (depth_at): the pixel's depth goes to the batch's list, zmerge writes it
        let cx = sx - prm(12u);
        let cy = sy - prm(13u);
        if (cx < prm(14u) && cy < prm(15u)) {
            let at = prm(10u) + (cy * prm(14u) + cx) * 2u;
            scratch[at] = alias_z;
            scratch[at + 1u] = alias_serial;
        }
    }
}

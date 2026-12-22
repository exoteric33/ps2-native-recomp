const SHARPNESS: f32 = 0.14;
// Smooth edges: how slanted an edge must be (smaller direction part / larger one) and how far along it the blend may reach.
const EDGE_SLANT: f32 = 0.04;
const EDGE_REACH: f32 = 6.0;

struct Blit {
    width: u32,
    height: u32,
    current: u32,
    previous: u32,
    blend: u32,
    out_width: u32,
    out_height: u32,
    options: u32,
}

@group(0) @binding(0) var<storage, read> pixels: array<u32>;
@group(0) @binding(1) var<uniform> blit: Blit;

struct VertexOut {
    @builtin(position) position: vec4<f32>,
    @location(0) uv: vec2<f32>,
}

@vertex
fn vs(@builtin(vertex_index) i: u32) -> VertexOut {
    let p = vec2<f32>(f32((i << 1u) & 2u), f32(i & 2u));
    var o: VertexOut;
    o.position = vec4<f32>(p * 2.0 - 1.0, 0.0, 1.0);
    o.uv = vec2<f32>(p.x, 1.0 - p.y);
    return o;
}

// Three ways to enlarge the picture to the window (bit 2 below). Sharp (the default of bit 1 = 0): every PS2 pixel stays a hard square and only
// its border blends, the way an emulator shows it. Soft (bit 1): a plain smooth blend between neighbouring pixels everywhere,
// which is closest to what a TV did to the picture. Sharp (bit 2): see sharp_scene.
// Bits 12-13 are the quick menu's Bilinear filter for the soft and crisp looks: 0 as the look says, 1 off (the nearest pixel),
// 2 smooth, 3 sharp. blit.blend: 0 the picture alone, 1 averaged with the previous field, 2 the picture blended over three lines of itself.
fn sample(base: u32, uv: vec2<f32>) -> vec4<f32> {
    let size = vec2<f32>(f32(blit.width), f32(blit.height));
    let t = uv * size;
    let bilin = (blit.options >> 12u) & 3u;
    var p: vec2<f32>;
    if (bilin == 1u) {
        p = floor(t);
    } else if (bilin == 2u) {
        p = t - 0.5;
    } else if (bilin == 3u) {
        let scale = max(floor(vec2<f32>(f32(blit.out_width), f32(blit.out_height)) / size), vec2<f32>(1.0));
        let d = fract(t) - 0.5;
        let region = 0.5 - 0.5 / scale;
        p = floor(t) + (d - clamp(d, -region, region)) * scale;
    } else if ((blit.options & 6u) != 0u) {
        p = t - 0.5;
    } else {
        let scale = max(floor(vec2<f32>(f32(blit.out_width), f32(blit.out_height)) / size), vec2<f32>(1.0));
        let d = fract(t) - 0.5;
        let region = 0.5 - 0.5 / scale;
        p = floor(t) + (d - clamp(d, -region, region)) * scale;
    }
    let origin = floor(p);
    let f = p - origin;
    let x = i32(origin.x);
    let y = i32(origin.y);
    // Precompute the two clamped columns and two clamped row bases once instead of repeating them per tap.
    let max_x = i32(blit.width) - 1;
    let max_y = i32(blit.height) - 1;
    let x0 = u32(clamp(x, 0, max_x));
    let x1 = u32(clamp(x + 1, 0, max_x));
    let r0 = base + u32(clamp(y, 0, max_y)) * blit.width;
    let r1 = base + u32(clamp(y + 1, 0, max_y)) * blit.width;
    let top = mix(unpack4x8unorm(pixels[r0 + x0]), unpack4x8unorm(pixels[r0 + x1]), f.x);
    let bottom = mix(unpack4x8unorm(pixels[r1 + x0]), unpack4x8unorm(pixels[r1 + x1]), f.x);
    return mix(top, bottom, f.y);
}

fn scene(uv: vec2<f32>) -> vec3<f32> {
    var c = sample(blit.current, uv).rgb;
    if (blit.blend == 1u) {
        c = (c + sample(blit.previous, uv).rgb) * 0.5;
    } else if (blit.blend == 2u) {
        let dy = 1.0 / f32(blit.height);
        let c_up = sample(blit.current, vec2<f32>(uv.x, max(uv.y - dy, 0.0))).rgb;
        let c_dn = sample(blit.current, vec2<f32>(uv.x, min(uv.y + dy, 1.0))).rgb;
        c = c_up * 0.25 + c * 0.5 + c_dn * 0.25;
    }
    return c;
}

// Catmull-Rom weights (the cubic that passes through every source pixel and has a little overshoot at edges) for the four source
// pixels at offsets -1, 0, 1, 2 around a position with fraction f. Published in 1974; this is the textbook polynomial.
fn catmull_rom(f: f32) -> vec4<f32> {
    let f2 = f * f;
    let f3 = f2 * f;
    return vec4<f32>(-0.5 * f3 + f2 - 0.5 * f, 1.5 * f3 - 2.5 * f2 + 1.0, -1.5 * f3 + 2.0 * f2 + 0.5 * f, 0.5 * f3 - 0.5 * f2);
}

// Bilinear weights over the four source columns (or rows) -1, 0, 1, 2 around the pixel at floor(p), for a position u (in pixels
// from floor(p), between -1 and 2).
fn linear_weights(u: f32) -> vec4<f32> {
    let b = floor(u);
    let t = u - b;
    if (b < 0.0) { return vec4<f32>(1.0 - t, t, 0.0, 0.0); }
    if (b < 1.0) { return vec4<f32>(0.0, 1.0 - t, t, 0.0); }
    return vec4<f32>(0.0, 0.0, 1.0 - t, t);
}

fn row4(a: vec3<f32>, b: vec3<f32>, c: vec3<f32>, d: vec3<f32>, w: vec4<f32>) -> vec3<f32> {
    return a * w.x + b * w.y + c * w.z + d * w.w;
}

// Sharp look: a Catmull-Rom cubic enlargement (text and the health bar keep their edges, unlike a plain blend), then a light
// contrast-adaptive sharpening: the pixel is pushed away from the average of its four neighbours on the screen, less where the
// neighbourhood is already near black or white (so that edges do not get halos). Written from the public description of the idea
// (the amount follows how much room there is to the nearest of 0 and 1), not from any source code.
// The 4x4 source pixels around the position are read once (16 reads; the soft look reads 4) into named variables (an array that is
// indexed while running was slower on the Intel chip), and the cubic and the four neighbour blends are all taken from them.
// With `edges` the edge smoothing follows (edge_aa), and the five source pixels its test reads, which always lie in this 4x4 block,
// are taken from these reads: the same values, without reading them again.
fn sharp_scene(uv: vec2<f32>, edges: bool) -> vec3<f32> {
    let size = vec2<f32>(f32(blit.width), f32(blit.height));
    let p = uv * size - 0.5;
    let origin = floor(p);
    let f = p - origin;
    let x = i32(origin.x);
    let y = i32(origin.y);
    // Precompute the 4 clamped X indices and 4 clamped Y row bases once instead of 16 times, and hoist the
    // interlace blend branch out of the 16 reads so non-interlaced frames skip 16 uniform branches and
    // interlaced frames coalesce reads per field buffer.
    let max_x = i32(blit.width) - 1;
    let max_y = i32(blit.height) - 1;
    let x0 = u32(clamp(x - 1, 0, max_x));
    let x1 = u32(clamp(x, 0, max_x));
    let x2 = u32(clamp(x + 1, 0, max_x));
    let x3 = u32(clamp(x + 2, 0, max_x));
    let y0 = u32(clamp(y - 1, 0, max_y)) * blit.width;
    let y1 = u32(clamp(y, 0, max_y)) * blit.width;
    let y2 = u32(clamp(y + 1, 0, max_y)) * blit.width;
    let y3 = u32(clamp(y + 2, 0, max_y)) * blit.width;
    let cur = blit.current;
    var t00 = unpack4x8unorm(pixels[cur + y0 + x0]).rgb;
    var t01 = unpack4x8unorm(pixels[cur + y0 + x1]).rgb;
    var t02 = unpack4x8unorm(pixels[cur + y0 + x2]).rgb;
    var t03 = unpack4x8unorm(pixels[cur + y0 + x3]).rgb;
    var t10 = unpack4x8unorm(pixels[cur + y1 + x0]).rgb;
    var t11 = unpack4x8unorm(pixels[cur + y1 + x1]).rgb;
    var t12 = unpack4x8unorm(pixels[cur + y1 + x2]).rgb;
    var t13 = unpack4x8unorm(pixels[cur + y1 + x3]).rgb;
    var t20 = unpack4x8unorm(pixels[cur + y2 + x0]).rgb;
    var t21 = unpack4x8unorm(pixels[cur + y2 + x1]).rgb;
    var t22 = unpack4x8unorm(pixels[cur + y2 + x2]).rgb;
    var t23 = unpack4x8unorm(pixels[cur + y2 + x3]).rgb;
    var t30 = unpack4x8unorm(pixels[cur + y3 + x0]).rgb;
    var t31 = unpack4x8unorm(pixels[cur + y3 + x1]).rgb;
    var t32 = unpack4x8unorm(pixels[cur + y3 + x2]).rgb;
    var t33 = unpack4x8unorm(pixels[cur + y3 + x3]).rgb;
    if (blit.blend == 1u) {
        let prev = blit.previous;
        t00 = (t00 + unpack4x8unorm(pixels[prev + y0 + x0]).rgb) * 0.5;
        t01 = (t01 + unpack4x8unorm(pixels[prev + y0 + x1]).rgb) * 0.5;
        t02 = (t02 + unpack4x8unorm(pixels[prev + y0 + x2]).rgb) * 0.5;
        t03 = (t03 + unpack4x8unorm(pixels[prev + y0 + x3]).rgb) * 0.5;
        t10 = (t10 + unpack4x8unorm(pixels[prev + y1 + x0]).rgb) * 0.5;
        t11 = (t11 + unpack4x8unorm(pixels[prev + y1 + x1]).rgb) * 0.5;
        t12 = (t12 + unpack4x8unorm(pixels[prev + y1 + x2]).rgb) * 0.5;
        t13 = (t13 + unpack4x8unorm(pixels[prev + y1 + x3]).rgb) * 0.5;
        t20 = (t20 + unpack4x8unorm(pixels[prev + y2 + x0]).rgb) * 0.5;
        t21 = (t21 + unpack4x8unorm(pixels[prev + y2 + x1]).rgb) * 0.5;
        t22 = (t22 + unpack4x8unorm(pixels[prev + y2 + x2]).rgb) * 0.5;
        t23 = (t23 + unpack4x8unorm(pixels[prev + y2 + x3]).rgb) * 0.5;
        t30 = (t30 + unpack4x8unorm(pixels[prev + y3 + x0]).rgb) * 0.5;
        t31 = (t31 + unpack4x8unorm(pixels[prev + y3 + x1]).rgb) * 0.5;
        t32 = (t32 + unpack4x8unorm(pixels[prev + y3 + x2]).rgb) * 0.5;
        t33 = (t33 + unpack4x8unorm(pixels[prev + y3 + x3]).rgb) * 0.5;
    } else if (blit.blend == 2u) {
        let u00 = t00; let u01 = t01; let u02 = t02; let u03 = t03;
        let u10 = t10; let u11 = t11; let u12 = t12; let u13 = t13;
        let u20 = t20; let u21 = t21; let u22 = t22; let u23 = t23;
        let u30 = t30; let u31 = t31; let u32 = t32; let u33 = t33;
        t00 = u00 * 0.75 + u10 * 0.25; t01 = u01 * 0.75 + u11 * 0.25; t02 = u02 * 0.75 + u12 * 0.25; t03 = u03 * 0.75 + u13 * 0.25;
        t10 = u00 * 0.25 + u10 * 0.5 + u20 * 0.25; t11 = u01 * 0.25 + u11 * 0.5 + u21 * 0.25; t12 = u02 * 0.25 + u12 * 0.5 + u22 * 0.25; t13 = u03 * 0.25 + u13 * 0.5 + u23 * 0.25;
        t20 = u10 * 0.25 + u20 * 0.5 + u30 * 0.25; t21 = u11 * 0.25 + u21 * 0.5 + u31 * 0.25; t22 = u12 * 0.25 + u22 * 0.5 + u32 * 0.25; t23 = u13 * 0.25 + u23 * 0.5 + u33 * 0.25;
        t30 = u20 * 0.25 + u30 * 0.75; t31 = u21 * 0.25 + u31 * 0.75; t32 = u22 * 0.25 + u32 * 0.75; t33 = u23 * 0.25 + u33 * 0.75;
    }
    // one screen pixel in source pixels (at most one source pixel, so the neighbours stay inside the 4x4 block)
    let d = clamp(size / vec2<f32>(f32(blit.out_width), f32(blit.out_height)), vec2<f32>(0.0), vec2<f32>(0.99));
    let cx = catmull_rom(f.x);
    let cy = catmull_rom(f.y);
    let lx = linear_weights(f.x);
    let ly = linear_weights(f.y);
    let wxm = linear_weights(f.x - d.x);
    let wxp = linear_weights(f.x + d.x);
    let wyn = linear_weights(f.y - d.y);
    let wys = linear_weights(f.y + d.y);
    let c = row4(t00, t01, t02, t03, cx) * cy.x + row4(t10, t11, t12, t13, cx) * cy.y + row4(t20, t21, t22, t23, cx) * cy.z + row4(t30, t31, t32, t33, cx) * cy.w;
    // Share the four horizontal linear blends between the north and south neighbours (identical arithmetic, half the row4s).
    let r0_lx = row4(t00, t01, t02, t03, lx);
    let r1_lx = row4(t10, t11, t12, t13, lx);
    let r2_lx = row4(t20, t21, t22, t23, lx);
    let r3_lx = row4(t30, t31, t32, t33, lx);
    let n = r0_lx * wyn.x + r1_lx * wyn.y + r2_lx * wyn.z + r3_lx * wyn.w;
    let s = r0_lx * wys.x + r1_lx * wys.y + r2_lx * wys.z + r3_lx * wys.w;
    let w = row4(t00, t01, t02, t03, wxm) * ly.x + row4(t10, t11, t12, t13, wxm) * ly.y + row4(t20, t21, t22, t23, wxm) * ly.z + row4(t30, t31, t32, t33, wxm) * ly.w;
    let e = row4(t00, t01, t02, t03, wxp) * ly.x + row4(t10, t11, t12, t13, wxp) * ly.y + row4(t20, t21, t22, t23, wxp) * ly.z + row4(t30, t31, t32, t33, wxp) * ly.w;
    let mn = min(min(min(n, s), min(w, e)), c);
    let mx = max(max(max(n, s), max(w, e)), c);
    let amp = sqrt(clamp(min(mn, 1.0 - mx) / max(mx, vec3<f32>(0.0001)), vec3<f32>(0.0), vec3<f32>(1.0)));
    let k = -amp * SHARPNESS;
    let sharp = (c + (n + s + w + e) * k) / (1.0 + 4.0 * k);
    if (!edges) { return sharp; }
    // edge_aa's source pixel (the one uv falls in) is the block's (1, 1) or (2, 2) or a mix of the two per axis
    let at = vec2<i32>(floor(uv * size));
    let dx = at.x - x;
    let dy = at.y - y;
    if (dx < 0 || dx > 1 || dy < 0 || dy > 1) { return edge_aa(uv, sharp); }
    let xl = dx == 1;
    let yl = dy == 1;
    // the corners of the 3x3 around it and its middle: block columns dx, dx + 1, dx + 2 and rows dy, dy + 1, dy + 2
    let nw = luma(select(select(t00, t01, xl), select(t10, t11, xl), yl));
    let ne = luma(select(select(t02, t03, xl), select(t12, t13, xl), yl));
    let sw = luma(select(select(t20, t21, xl), select(t30, t31, xl), yl));
    let se = luma(select(select(t22, t23, xl), select(t32, t33, xl), yl));
    let m = luma(select(select(t11, t12, xl), select(t21, t22, xl), yl));
    // (edge_tail reads the plain blend scene(uv) again: the same blend from the block's middle four gave a few window pixels one step
    // apart, PS2_BLIT_CHECK, since the compiler rounds the position's arithmetic differently there)
    return edge_tail(uv, sharp, nw, ne, sw, se, m);
}

fn luma(c: vec3<f32>) -> f32 { return dot(c, vec3<f32>(0.299, 0.587, 0.114)); }

fn edge_aa(uv: vec2<f32>, center: vec3<f32>) -> vec3<f32> {
    // Fast approximate edge AA, evaluated in image space. Flat regions return
    // unchanged, while edge direction controls subpixel reconstruction.
    // The edge test reads the five source pixels around this one (one read each, instead of a smooth
    // blend per neighbour): most of the picture is flat and stops here, so this is what the picture costs.
    let c = vec2<i32>(floor(uv * vec2<f32>(f32(blit.width), f32(blit.height))));
    // Precompute the 3 clamped columns and 3 clamped row bases once, and hoist blit.blend out of the 5 reads.
    let max_x = i32(blit.width) - 1;
    let max_y = i32(blit.height) - 1;
    let xm = u32(clamp(c.x - 1, 0, max_x));
    let x0 = u32(clamp(c.x, 0, max_x));
    let xp = u32(clamp(c.x + 1, 0, max_x));
    let ym = u32(clamp(c.y - 1, 0, max_y)) * blit.width;
    let y0 = u32(clamp(c.y, 0, max_y)) * blit.width;
    let yp = u32(clamp(c.y + 1, 0, max_y)) * blit.width;
    let cur = blit.current;
    var cnw = unpack4x8unorm(pixels[cur + ym + xm]).rgb;
    var cne = unpack4x8unorm(pixels[cur + ym + xp]).rgb;
    var csw = unpack4x8unorm(pixels[cur + yp + xm]).rgb;
    var cse = unpack4x8unorm(pixels[cur + yp + xp]).rgb;
    var cm = unpack4x8unorm(pixels[cur + y0 + x0]).rgb;
    if (blit.blend == 1u) {
        let prev = blit.previous;
        cnw = (cnw + unpack4x8unorm(pixels[prev + ym + xm]).rgb) * 0.5;
        cne = (cne + unpack4x8unorm(pixels[prev + ym + xp]).rgb) * 0.5;
        csw = (csw + unpack4x8unorm(pixels[prev + yp + xm]).rgb) * 0.5;
        cse = (cse + unpack4x8unorm(pixels[prev + yp + xp]).rgb) * 0.5;
        cm = (cm + unpack4x8unorm(pixels[prev + y0 + x0]).rgb) * 0.5;
    }
    let nw = luma(cnw);
    let ne = luma(cne);
    let sw = luma(csw);
    let se = luma(cse);
    let m = luma(cm);
    return edge_tail(uv, center, nw, ne, sw, se, m);
}

// The rest of edge_aa from the brightness of the five source pixels.
fn edge_tail(uv: vec2<f32>, center: vec3<f32>, nw: f32, ne: f32, sw: f32, se: f32, m: f32) -> vec3<f32> {
    let texel_step = 1.0 / vec2<f32>(f32(blit.width), f32(blit.height));
    let low = min(m, min(min(nw, ne), min(sw, se)));
    let high = max(m, max(max(nw, ne), max(sw, se)));
    if (high - low < max(0.0312, high * 0.125)) { return center; }
    var direction = vec2<f32>(-((nw + ne) - (sw + se)), (nw + sw) - (ne + se));
    let reduce = max((nw + ne + sw + se) * 0.03125, 0.0078125);
    // The dotted noise the first version left along hard edges (health bar ends, text) came from here: an edge that is nearly
    // straight up/down or left/right got a direction of up to 8 source pixels, so the blend reached far along the edge and pulled in
    // unrelated dark and bright pixels as dots and ticks. A straight edge has no stairs to smooth, so it is left alone, and the
    // reach along a slanted one is at most EDGE_REACH source pixels.
    let ax = abs(direction.x);
    let ay = abs(direction.y);
    if (min(ax, ay) < max(max(ax, ay) * EDGE_SLANT, reduce)) { return center; }
    direction = clamp(direction / (min(ax, ay) + reduce), vec2<f32>(-EDGE_REACH), vec2<f32>(EDGE_REACH)) * texel_step;
    // The blends along the edge are taken from the plain smooth blend (4 reads each; the cubic would cost 16 each), and what they change
    // against the plain blend at this pixel is added to `center`. For the soft and crisp looks `center` is that blend itself, so the
    // result is the blend along the edge; for Sharp the cubic and the sharpening stay (text stays crisp) and the stairs are smoothed on top.
    let plain = scene(uv);
    let a = 0.5 * (scene(uv - direction / 6.0) + scene(uv + direction / 6.0));
    let b = a * 0.5 + 0.25 * (scene(uv - direction * 0.5) + scene(uv + direction * 0.5));
    let lb = luma(b);
    return center + (select(b, a, lb < low || lb > high) - plain);
}

// A plain smooth blend of the four source pixels around p (in source pixels, from the corner of the first).
fn smooth_at(p: vec2<f32>) -> vec3<f32> {
    let origin = floor(p);
    let f = p - origin;
    let x = i32(origin.x);
    let y = i32(origin.y);
    // Precompute the two clamped columns and two clamped row bases once, and hoist blit.blend out of the 4 reads.
    let max_x = i32(blit.width) - 1;
    let max_y = i32(blit.height) - 1;
    let x0 = u32(clamp(x, 0, max_x));
    let x1 = u32(clamp(x + 1, 0, max_x));
    let y0 = u32(clamp(y, 0, max_y)) * blit.width;
    let y1 = u32(clamp(y + 1, 0, max_y)) * blit.width;
    let cur = blit.current;
    var s00 = unpack4x8unorm(pixels[cur + y0 + x0]).rgb;
    var s01 = unpack4x8unorm(pixels[cur + y0 + x1]).rgb;
    var s10 = unpack4x8unorm(pixels[cur + y1 + x0]).rgb;
    var s11 = unpack4x8unorm(pixels[cur + y1 + x1]).rgb;
    if (blit.blend == 1u) {
        let prev = blit.previous;
        s00 = (s00 + unpack4x8unorm(pixels[prev + y0 + x0]).rgb) * 0.5;
        s01 = (s01 + unpack4x8unorm(pixels[prev + y0 + x1]).rgb) * 0.5;
        s10 = (s10 + unpack4x8unorm(pixels[prev + y1 + x0]).rgb) * 0.5;
        s11 = (s11 + unpack4x8unorm(pixels[prev + y1 + x1]).rgb) * 0.5;
    }
    let top = mix(s00, s01, f.x);
    let bottom = mix(s10, s11, f.x);
    return mix(top, bottom, f.y);
}

// A picture bigger than the window (an upscaled one in a smaller window): the looks above enlarge, and reading a few source pixels
// per screen pixel skips the rest, which put jagged steps along thin edges such as text. Here every screen pixel is the average of
// the source area it covers (2 to 6 smooth reads each way), the clean reduction that upscaling is for; it needs no edge smoothing.
fn reduced_scene(uv: vec2<f32>) -> vec3<f32> {
    let size = vec2<f32>(f32(blit.width), f32(blit.height));
    let footprint = size / vec2<f32>(f32(blit.out_width), f32(blit.out_height));
    let n = vec2<i32>(clamp(ceil(footprint) + 1.0, vec2<f32>(2.0), vec2<f32>(6.0)));
    let centre = uv * size - 0.5;
    var sum = vec3<f32>(0.0);
    for (var j = 0; j < n.y; j = j + 1) {
        for (var i = 0; i < n.x; i = i + 1) {
            let offset = ((vec2<f32>(f32(i), f32(j)) + 0.5) / vec2<f32>(n) - 0.5) * footprint;
            sum = sum + smooth_at(centre + offset);
        }
    }
    return sum / f32(n.x * n.y);
}

@fragment
fn fs(in: VertexOut) -> @location(0) vec4<f32> {
    // Optional overscan crop (bits 8..10 of blit.options: 0=off, 1=3%, 2=5%, 3=7%, 4=10%)
    // trims CRT overscan margins so the active picture fills the viewport edge-to-edge.
    let crop_idx = (blit.options >> 8u) & 7u;
    var crop = 0.0;
    if (crop_idx == 1u) { crop = 0.03; }
    else if (crop_idx == 2u) { crop = 0.05; }
    else if (crop_idx == 3u) { crop = 0.07; }
    else if (crop_idx == 4u) { crop = 0.10; }
    let uv = in.uv * (1.0 - 2.0 * crop) + vec2<f32>(crop, crop);
    var c: vec3<f32>;
    if (blit.width > blit.out_width + blit.out_width / 16u || blit.height > blit.out_height + blit.out_height / 16u) {
        return vec4<f32>(clamp(reduced_scene(uv), vec3<f32>(0.0), vec3<f32>(1.0)), 1.0);
    }
    if ((blit.options & 4u) != 0u) {
        c = sharp_scene(uv, (blit.options & 1u) != 0u);
    } else {
        c = scene(uv);
        if ((blit.options & 1u) != 0u) { c = edge_aa(uv, c); }
    }
    return vec4<f32>(clamp(c, vec3<f32>(0.0), vec3<f32>(1.0)), 1.0);
}

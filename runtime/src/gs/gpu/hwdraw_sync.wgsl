
// ---- Hardware drawing trial: appended to gs.wgsl, so it shares its memory layout code (addr, read_frame, write_frame).
// hw_load copies a rectangle of a frame buffer from graphics memory (swizzled) into the render target texture, hw_store copies it back.
// Parameters: prm(0) = word offset of a setup whose frame format is the target's, prm(1), prm(2) = x, y of the rectangle, prm(3), prm(4) = size.

@group(1) @binding(0) var color_out: texture_storage_2d<rgba8unorm, write>;
@group(1) @binding(0) var color_in: texture_2d<f32>;
@group(1) @binding(0) var depth_in: texture_depth_2d;

@compute @workgroup_size(8, 8)
fn hw_load(@builtin(global_invocation_id) gid: vec3<u32>) {
    let rw = prm(3u) * SCALE;
    let rh = prm(4u) * SCALE;
    if (gid.x >= rw || gid.y >= rh) {
        return;
    }
    let sx = prm(1u) * SCALE + gid.x;
    let sy = prm(2u) * SCALE + gid.y;
    let x = sx / SCALE;
    let y = sy / SCALE;
    let k = (sy % SCALE) * SCALE + (sx % SCALE);
    var s: Setup;
    s.fpsm = data[prm(0u) + 3u];
    let c = read_frame(s, addr(fmt_at(prm(0u) + 30u), x, y), k);
    textureStore(color_out, vec2<i32>(i32(sx), i32(sy)), vec4<f32>(vec4<u32>(c & 0xFFu, (c >> 8u) & 0xFFu, (c >> 16u) & 0xFFu, c >> 24u)) / 255.0);
}

@compute @workgroup_size(8, 8)
fn hw_store(@builtin(global_invocation_id) gid: vec3<u32>) {
    let rw = prm(3u) * SCALE;
    let rh = prm(4u) * SCALE;
    if (gid.x >= rw || gid.y >= rh) {
        return;
    }
    let sx = prm(1u) * SCALE + gid.x;
    let sy = prm(2u) * SCALE + gid.y;
    let x = sx / SCALE;
    let y = sy / SCALE;
    let k = (sy % SCALE) * SCALE + (sx % SCALE);
    var s: Setup;
    s.fpsm = data[prm(0u) + 3u];
    let t = textureLoad(color_in, vec2<i32>(i32(sx), i32(sy)), 0);
    let o = vec4<u32>(clamp(t * 255.0 + vec4<f32>(0.5), vec4<f32>(0.0), vec4<f32>(255.0)));
    write_frame(s, addr(fmt_at(prm(0u) + 30u), x, y), k, o.x | (o.y << 8u) | (o.z << 16u) | (o.w << 24u), 0u);
}

// hw_store_z writes the render target's depth back into the depth buffer's memory in the buffer's format (24 bits in the low bits of each word, the top byte
// stays; 16 bits in their half word). The value is kept to the format's largest (the location's mask), as the chip's depth is.
@compute @workgroup_size(8, 8)
fn hw_store_z(@builtin(global_invocation_id) gid: vec3<u32>) {
    let rw = prm(3u) * SCALE;
    let rh = prm(4u) * SCALE;
    if (gid.x >= rw || gid.y >= rh) {
        return;
    }
    let sx = prm(1u) * SCALE + gid.x;
    let sy = prm(2u) * SCALE + gid.y;
    let x = sx / SCALE;
    let y = sy / SCALE;
    let k = (sy % SCALE) * SCALE + (sx % SCALE);
    let d = textureLoad(depth_in, vec2<i32>(i32(sx), i32(sy)), 0);
    let l = addr(fmt_at(prm(0u) + 35u), x, y);
    store(l, k, min(u32(clamp(d * 16777216.0, 0.0, 16777215.0)), l.mask));
}

// hw_display: the display kernel of gs.wgsl, reading a target's picture instead of graphics memory. Same parameters as `display` (prm 0 to 8);
// only for 32-bit and 24-bit pictures without the second read circuit.
@compute @workgroup_size(8, 8)
fn hw_display(@builtin(global_invocation_id) gid: vec3<u32>) {
    let w = prm(5u) * SCALE;
    let h = prm(6u) * SCALE;
    if (gid.x >= w || gid.y >= h) {
        return;
    }
    var sy = gid.y;
    if (prm(7u) != 0u) {
        sy = gid.y / 2u;
    }
    let t = textureLoad(color_in, vec2<i32>(i32(prm(3u) * SCALE + gid.x), i32(prm(4u) * SCALE + sy)), 0);
    let o = vec4<u32>(clamp(t * 255.0 + vec4<f32>(0.5), vec4<f32>(0.0), vec4<f32>(255.0)));
    let at = prm(8u) + gid.y * w + gid.x;
    if (at < arrayLength(&scratch)) {
        scratch[at] = o.x | (o.y << 8u) | (o.z << 16u) | 0xFF000000u;
    }
}

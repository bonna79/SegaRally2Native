#version 450
#extension GL_EXT_nonuniform_qualifier : require
#extension GL_GOOGLE_include_directive : require
// Final composition: background 2D layers, 3D image and foreground 2D layers,
// with black bars to preserve the Model 3 aspect ratio.
// The 2D layers are upscaled with xBR (Hyllian's xBR-lv2), which rebuilds
// smooth edges from the pixel art instead of blurring or blocking it; with the
// HD HUD off (or --pixel2d) as plain, even pixels (sharp_pixels).
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;
#ifdef PORTABILITY
// Glow and scene modes together (R3DRenderer::record_bloom): the glow into
// color, the scene into scene_color, from the same work
layout(location = 1) out vec4 scene_color;
#endif
layout(set = 0, binding = 0) uniform sampler2D scene3d;
layout(set = 0, binding = 1) uniform sampler2D layer2d_front;
layout(set = 0, binding = 2) uniform sampler2D layer2d_back;
layout(set = 0, binding = 3) uniform sampler2D overlays[256];   // 2D replacement pictures (pack2d.h)
#define ATMOSPHERE_BINDING 4
#include "atmosphere.glsl"
layout(set = 0, binding = 5) uniform sampler2D text_atlas;   // high-resolution text (text_hd.h)
layout(set = 0, binding = 6) uniform sampler2D text_cells;
layout(set = 1, binding = 0) uniform sampler2D bloom;   // blurred glow of luminous surfaces (bloom.frag)
layout(set = 0, binding = 7) uniform sampler2D scene3d_alpha;   // alpha of the 3D image, in red
layout(set = 0, binding = 9) uniform sampler2D sky_coords;   // backdrop replacements (sky_pack.h, tilegen.h)
layout(set = 1, binding = 2) uniform sampler2D diffusion;   // the picture behind the HUD, blurred (bloom.frag)
layout(set = 1, binding = 1) uniform sampler2D exposure_log;   // 1x1: average log brightness of the 3D image, eased
layout(set = 1, binding = 3) uniform sampler2D bloom_tight;   // the same glow, blurred only a little (halos)

layout(push_constant) uniform Compose {
    vec2 scale;       // image size relative to the window
    vec2 offset;      // top-left corner
    vec2 sharpen;     // x: sharpening of the 3D image (0 = off); y: 1 = FXAA on the 3D image
    vec2 window;      // window size in pixels
    vec2 layer2d;     // x offset and width of the 4:3 2D area inside the 3D view
    vec2 filter2d;    // x: 1 = xBR, 0 = plain pixels (sharp_pixels); y: window pixels per 2D pixel
    vec4 hud;         // x: shift of the race HUD's corners towards the screen edges (2D pixels, 0 = none; at most a 16:9 view's); y: 1 = HDR lighting;
                      // z: brightness offset of the foreground layers (fades), applied to the overlays;
                      // w: 1 = background layers continue beside the 4:3 area
    vec4 sky;         // y > 0: glow mode, for the bloom: only the bright part of the sky, times y;
                      // w: 2 = measure mode: average log brightness of the 3D image;
                      // 3 = scene mode: the picture behind the HUD (backdrop and 3D), for the diffusion;
                      // 4 = a black picture
    vec4 effects;     // x: bloom strength (0 = off); y: colour saturation (1 = original);
                      // z: gamma (1 = original, higher = brighter mid-tones)
    vec4 motion;      // x: interpolation of the back layers: the fraction of each row's scroll
                      // since the previous game frame (in sky_coords) to draw them back by;
                      // w: where the race HUD's bands split (R3DRenderer::compose_push)
} pc;

#ifdef PORTABILITY
// To measure the composition part by part (SR2_COMPOSE_SKIP=N, gpu_bench.py):
// the parts whose bit is set are left out of the final composition (the picture
// is then wrong). 1 FXAA and sharpening, 2 back layers, 4 front layer and text,
// 8 the foreground's replacement pictures, 16 bloom and diffusion, 32 scroll fog;
// 64: the composition as before its speed-ups (the same picture, to compare)
layout(constant_id = 1) const int SKIP = 0;
#define SKIPPED(bit) ((SKIP & (bit)) != 0)
#else
#define SKIPPED(bit) false
#endif

const ivec2 SIZE_2D = ivec2(496, 384);
const int BACK_MARGIN = 440;   // tilegen.h: the back layers extend beyond both sides
const ivec2 SIZE_BACK = ivec2(496 + 2 * BACK_MARGIN, 384);

// ---- xBR-lv2 ---------------------------------------------------------------

const vec4 Ao = vec4(1.0, -1.0, -1.0, 1.0);
const vec4 Bo = vec4(1.0, 1.0, -1.0, -1.0);
const vec4 Co = vec4(1.5, 0.5, -0.5, 0.5);
const vec4 Ax = vec4(1.0, -1.0, -1.0, 1.0);
const vec4 Bx = vec4(0.5, 2.0, -0.5, -2.0);
const vec4 Cx = vec4(1.0, 1.0, -0.5, 0.0);
const vec4 Ay = vec4(1.0, -1.0, -1.0, 1.0);
const vec4 By = vec4(2.0, 0.5, -2.0, -0.5);
const vec4 Cy = vec4(2.0, 0.0, -1.0, 0.5);
const vec4 Ci = vec4(0.25);
const float EQ_THRESHOLD = 15.0;
const float LV2_COEFFICIENT = 2.0;

// Edge-detection value of a texel: luma, with transparency far from any colour
float val(vec4 c) {
    return c.a < 0.5 ? -128.0 : dot(c.rgb, vec3(0.2126, 0.7152, 0.0722)) * 255.0;
}
vec4 df(vec4 a, vec4 b) { return abs(a - b); }
bvec4 eq(vec4 a, vec4 b) { return lessThan(df(a, b), vec4(EQ_THRESHOLD)); }
bvec4 neq(vec4 a, vec4 b) { return not(eq(a, b)); }
bvec4 band(bvec4 a, bvec4 b) { return bvec4(a.x && b.x, a.y && b.y, a.z && b.z, a.w && b.w); }
bvec4 bor(bvec4 a, bvec4 b) { return bvec4(a.x || b.x, a.y || b.y, a.z || b.z, a.w || b.w); }
vec4 wdist(vec4 a, vec4 b, vec4 c, vec4 d, vec4 e, vec4 f, vec4 g, vec4 h) {
    return df(a, b) + df(a, c) + df(d, e) + df(d, f) + 4.0 * df(g, h);
}
float cdist(vec4 a, vec4 b) { return dot(abs(a - b), vec4(1.0)); }

vec4 texel(sampler2D layer, ivec2 size, ivec2 p) { return texelFetch(layer, clamp(p, ivec2(0), size - 1), 0); }

vec4 xbr(sampler2D layer, vec2 q, ivec2 size) {
    vec2 pos = q * vec2(size);
    ivec2 e0 = ivec2(floor(pos));
    vec2 fp = pos - vec2(e0);
#ifdef PORTABILITY
    // The result is a blend of E and its four neighbours: where all five are
    // clear (most of the screen in a race) it is clear, without the rest
    {
        vec4 e = texel(layer, size, e0), n = texel(layer, size, e0 + ivec2(0, -1)), w = texel(layer, size, e0 + ivec2(-1, 0));
        vec4 r = texel(layer, size, e0 + ivec2(1, 0)), s = texel(layer, size, e0 + ivec2(0, 1));
        if (all(equal(e, vec4(0.0))) && all(equal(n, vec4(0.0))) && all(equal(w, vec4(0.0))) &&
            all(equal(r, vec4(0.0))) && all(equal(s, vec4(0.0))))
            return vec4(0.0);
    }
#endif
    //    A1 B1 C1
    // A0 A  B  C  C4
    // D0 D  E  F  F4
    // G0 G  H  I  I4
    //    G5 H5 I5
    vec4 A1 = texel(layer, size, e0 + ivec2(-1, -2)), B1 = texel(layer, size, e0 + ivec2(0, -2)), C1 = texel(layer, size, e0 + ivec2(1, -2));
    vec4 A0 = texel(layer, size, e0 + ivec2(-2, -1)), A = texel(layer, size, e0 + ivec2(-1, -1)), B = texel(layer, size, e0 + ivec2(0, -1));
    vec4 C = texel(layer, size, e0 + ivec2(1, -1)), C4 = texel(layer, size, e0 + ivec2(2, -1));
    vec4 D0 = texel(layer, size, e0 + ivec2(-2, 0)), D = texel(layer, size, e0 + ivec2(-1, 0)), E = texel(layer, size, e0);
    vec4 F = texel(layer, size, e0 + ivec2(1, 0)), F4 = texel(layer, size, e0 + ivec2(2, 0));
    vec4 G0 = texel(layer, size, e0 + ivec2(-2, 1)), G = texel(layer, size, e0 + ivec2(-1, 1)), H = texel(layer, size, e0 + ivec2(0, 1));
    vec4 I = texel(layer, size, e0 + ivec2(1, 1)), I4 = texel(layer, size, e0 + ivec2(2, 1));
    vec4 G5 = texel(layer, size, e0 + ivec2(-1, 2)), H5 = texel(layer, size, e0 + ivec2(0, 2)), I5 = texel(layer, size, e0 + ivec2(1, 2));

    // The four corner rotations are evaluated at once in the vector lanes
    vec4 b = vec4(val(B), val(D), val(H), val(F));
    vec4 c = vec4(val(C), val(A), val(G), val(I));
    vec4 e = vec4(val(E));
    vec4 d = b.yzwx, f = b.wxyz, g = c.zwxy, h = b.zwxy, i = c.wxyz;
    vec4 i4 = vec4(val(I4), val(C1), val(A0), val(G5));
    vec4 i5 = vec4(val(I5), val(C4), val(A1), val(G0));
    vec4 h5 = vec4(val(H5), val(F4), val(B1), val(D0));
    vec4 f4 = h5.yzwx;

    // Straight-line inequations for 45, 30 and 60 degree edges
    vec4 fx = Ao * fp.y + Bo * fp.x;
    vec4 fx_left = Ax * fp.y + Bx * fp.x;
    vec4 fx_up = Ay * fp.y + By * fp.x;

    bvec4 restriction_lv1 = band(neq(e, f), neq(e, h));
    bvec4 lv2_extra = bor(bor(band(neq(f, b), neq(f, c)), band(neq(h, d), neq(h, g))),
                          bor(band(eq(e, i), bor(band(neq(f, f4), neq(f, i4)), band(neq(h, h5), neq(h, i5)))),
                              bor(eq(e, g), eq(e, c))));
    restriction_lv1 = band(restriction_lv1, lv2_extra);
    bvec4 restriction_left = band(neq(e, g), neq(d, g));
    bvec4 restriction_up = band(neq(e, c), neq(b, c));

    // Edge smoothing about one window pixel wide
    vec4 delta = vec4(1.0 / max(pc.filter2d.y, 1.0));
    vec4 deltaL = vec4(0.5, 1.0, 0.5, 1.0) * delta;
    vec4 deltaU = deltaL.yxwz;
    vec4 fx45i = clamp((fx + delta - Co - Ci) / (2.0 * delta), 0.0, 1.0);
    vec4 fx45 = clamp((fx + delta - Co) / (2.0 * delta), 0.0, 1.0);
    vec4 fx30 = clamp((fx_left + deltaL - Cx) / (2.0 * deltaL), 0.0, 1.0);
    vec4 fx60 = clamp((fx_up + deltaU - Cy) / (2.0 * deltaU), 0.0, 1.0);

    vec4 wd1 = wdist(e, c, g, i, h5, f4, h, f);
    vec4 wd2 = wdist(h, d, i5, f, i4, b, e, i);
    bvec4 edri = band(lessThanEqual(wd1, wd2), restriction_lv1);
    bvec4 edr = band(lessThan(wd1, wd2), restriction_lv1);
    bvec4 edr_left = band(band(lessThanEqual(LV2_COEFFICIENT * df(f, g), df(h, c)), restriction_left), edr);
    bvec4 edr_up = band(band(greaterThanEqual(df(f, g), LV2_COEFFICIENT * df(h, c)), restriction_up), edr);

    fx45 = vec4(edr) * fx45;
    fx30 = vec4(edr_left) * fx30;
    fx60 = vec4(edr_up) * fx60;
    fx45i = vec4(edri) * fx45i;

    bvec4 px = lessThanEqual(df(e, f), df(e, h));
    vec4 maximos = max(max(fx30, fx60), max(fx45, fx45i));

    vec4 res1 = E;
    res1 = mix(res1, px.x ? F : H, maximos.x);
    res1 = mix(res1, px.z ? D : B, maximos.z);
    vec4 res2 = E;
    res2 = mix(res2, px.y ? B : F, maximos.y);
    res2 = mix(res2, px.w ? H : D, maximos.w);
    return cdist(E, res2) >= cdist(E, res1) ? res2 : res1;
}

// Plain pixels, all the same size: each 2D pixel a solid block, blended with
// its neighbour over one window pixel at its edges. Plain nearest sampling at a
// scale that is not whole (3.75 at 1440p) gives rows and columns of uneven
// width, which makes the letters wobble
vec4 sharp_pixels(sampler2D layer, vec2 q, ivec2 size) {
    vec2 pos = q * vec2(size) - 0.5;
    vec2 i = floor(pos);
    vec2 f = clamp((pos - i - 0.5) * max(pc.filter2d.y, 1.0) + 0.5, 0.0, 1.0);
    ivec2 p = ivec2(i);
    vec4 top = mix(texel(layer, size, p), texel(layer, size, p + ivec2(1, 0)), f.x);
    vec4 bottom = mix(texel(layer, size, p + ivec2(0, 1)), texel(layer, size, p + ivec2(1, 1)), f.x);
    return mix(top, bottom, f.y);   // premultiplied: blends cleanly into transparency
}

vec4 layer(sampler2D tex, vec2 q, ivec2 size) {
    return pc.filter2d.x > 0.5 ? xbr(tex, q, size) : sharp_pixels(tex, q, size);
}

// ---- Backdrop replacements ---------------------------------------------------
// The back layer pixels that show a replaced backdrop say which picture and
// which point of its 512x512 layer they show; the picture is sampled in
// between at full resolution, following the game's scroll.

const uint SKY_FIRST_SLOT = 248u;       // SkyPack::FIRST_SLOT

// Which replacement picture and point each back layer pixel shows: sampled
// in between. dx, dy: screen derivatives of qb * SIZE_BACK / 512 (explicit,
// as the position wraps every 512 pixels)
void sky_layer(vec2 qb, vec2 dx, vec2 dy, inout vec4 back) {
    vec2 pos = qb * vec2(SIZE_BACK);
    ivec2 t = clamp(ivec2(floor(pos)), ivec2(0), SIZE_BACK - 1);
    vec4 v = texelFetch(sky_coords, t, 0);
    if (v.a < 0.5) return;
    uvec4 b = uvec4(round(v * 255.0));
    vec2 at = vec2(b.r | ((b.b & 1u) << 8), b.g | (((b.b >> 1) & 1u) << 8)) + clamp(pos - vec2(t), 0.0, 1.0);
    uint slot = SKY_FIRST_SLOT + ((b.b >> 2) & 7u);
    vec4 s = textureGrad(overlays[nonuniformEXT(slot)], fract(at / 512.0), dx, dy);
    // Fade offset of the layer pair, in the last row
    vec3 offset = (texelFetch(sky_coords, ivec2((b.b >> 5) & 1u, SIZE_BACK.y), 0).rgb * 255.0 - 128.0) * (2.0 / 255.0);
    back = vec4(clamp(s.rgb + offset, 0.0, 1.0) * s.a, s.a);
}

// ---- High-resolution text ----------------------------------------------------
// Cells that hold known letters were left out of the foreground layer; the
// letter is drawn here from the vector-font atlas with the game's colours.

const int TEXT_CELL_TEXELS = 4;
const int OVERLAY_ROW = 48;          // after the cells: the replacement pictures on screen

// The 2D replacement pictures (pack2d.h) of the foreground or of the layers
// below the 3D image over `under` (premultiplied), at `pos` in 2D pixels.
// Listed in the last row of the text cells (text_hd.h): rectangle in cells,
// then slot in R and 1 in G for the layers below the 3D image.
#ifdef PORTABILITY
// (pos_dx, pos_dy: how `pos` changes from one window pixel to the next, taken
// by the caller where every pixel of a 2x2 block runs: in the loop below the
// pixels beside a cell edge look at other pictures, and the derivatives the
// sampler took there itself came out wrong, a thin line along the right and
// bottom edges of the pictures, the rev counter's and the stage top 3's)
vec4 replacement_pictures(vec4 under, vec2 pos, vec2 pos_dx, vec2 pos_dy, bool below_3d) {
#else
vec4 replacement_pictures(vec4 under, vec2 pos, bool below_3d) {
#endif
    int pictures = int(texelFetch(text_cells, ivec2(0, OVERLAY_ROW), 0).r * 255.0 + 0.5);
#ifdef PORTABILITY
    // Only the pictures that can cover this cell (R3DRenderer::set_text_cells):
    // most of the screen has none
    int first = 0;
    if (!SKIPPED(64)) {
        ivec2 at = clamp(ivec2(floor(pos / 8.0)), ivec2(0), SIZE_2D / 8 - 1);
        vec2 range = texelFetch(text_cells, ivec2(at.x, OVERLAY_ROW + 1 + at.y), 0).rg * 255.0 + 0.5;
        first = int(range.x);
        pictures = min(pictures, int(range.y));
    }
    for (int i = first; i < pictures; i++) {
#else
    for (int i = 0; i < pictures; i++) {
#endif
        // its box first: most pixels are outside every picture
        vec4 rect = round(texelFetch(text_cells, ivec2(1 + 2 * i, OVERLAY_ROW), 0) * 255.0) * 8.0;
        vec2 r = (pos - rect.xy) / (rect.zw - rect.xy);
        if (any(lessThan(r, vec2(0.0))) || any(greaterThanEqual(r, vec2(1.0)))) continue;
        vec4 info = texelFetch(text_cells, ivec2(2 + 2 * i, OVERLAY_ROW), 0);
        if ((info.g > 0.5) != below_3d) continue;
        float cover = 1.0;
        if (info.b * 255.0 > 0.5) {
            // a lit state (pack2d.h): only in the cells marked with its slot
            ivec2 cell = clamp(ivec2(pos / 8.0), ivec2(0), SIZE_2D / 8 - 1);
            vec4 mark = texelFetch(text_cells, ivec2(cell.x * TEXT_CELL_TEXELS + 1, cell.y), 0);
            if (mark.a < 0.5 || abs(mark.r - info.r) > 0.5 / 255.0) continue;
            // with a segment map (R: its slot, B: the last lit segment): lit where
            // the map's number is up to that one, smoothed over the window pixel
            // (four samples of the map, whose numbers cannot be filtered)
            vec4 seg = texelFetch(text_cells, ivec2(cell.x * TEXT_CELL_TEXELS + 2, cell.y), 0);
            bool numbered = false;
            if (seg.a > 0.5) {
                uint map = uint(seg.r * 255.0 + 0.5), last = uint(seg.b * 255.0 + 0.5);
                ivec2 size = textureSize(overlays[nonuniformEXT(map)], 0);
                vec2 quarter = 0.25 / (max(pc.filter2d.y, 1e-3) * (rect.zw - rect.xy));
                int lit = 0, counted = 0;
                for (int k = 0; k < 4; k++) {
                    vec2 at = r + quarter * vec2((k & 1) * 2 - 1, (k & 2) - 1);
                    ivec2 t = clamp(ivec2(at * vec2(size)), ivec2(0), size - 1);
                    uint n = uint(texelFetch(overlays[nonuniformEXT(map)], t, 0).r * 255.0 + 0.5);
                    if (n == 0u) continue;
                    counted++;
                    lit += int(n <= last);
                }
                numbered = counted > 0;
                if (numbered) cover = float(lit) / float(counted);
                if (cover <= 0.0) continue;
            }
            // else only some of its 2x2-pixel blocks (G, B: bit y * 4 + x; none = the whole cell)
            uint blocks = uint(mark.g * 255.0 + 0.5) << 8 | uint(mark.b * 255.0 + 0.5);
            ivec2 block = clamp(ivec2((pos - vec2(cell) * 8.0) / 2.0), ivec2(0), ivec2(3));
            if (!numbered && blocks != 0u && ((blocks >> uint(block.y * 4 + block.x)) & 1u) == 0u) continue;
        }
#ifdef PORTABILITY
        vec2 size = rect.zw - rect.xy;
        vec4 o = textureGrad(overlays[nonuniformEXT(uint(info.r * 255.0 + 0.5))], r, pos_dx / size, pos_dy / size);
#else
        vec4 o = texture(overlays[nonuniformEXT(uint(info.r * 255.0 + 0.5))], r);
#endif
        o.a *= cover;
        under = under * (1.0 - o.a) + vec4(clamp(o.rgb + pc.hud.z, 0.0, 1.0) * o.a, o.a);
    }
    return under;
}
const int ATLAS_COLS = 16;           // tools/make_text_atlas.py
const float ATLAS_SLOT = 80.0;       // (8 + 2 * PAD) * SCALE
const float ATLAS_PAD = 8.0;         // PAD * SCALE
const float ATLAS_CELL = 64.0;       // 8 * SCALE

vec4 front_layer(vec2 q) {
    vec4 f = layer(layer2d_front, q, SIZE_2D);
    vec2 pos = q * vec2(SIZE_2D) / 8.0;
    ivec2 cell = clamp(ivec2(pos), ivec2(0), SIZE_2D / 8 - 1);
    ivec2 t = ivec2(cell.x * TEXT_CELL_TEXELS, cell.y);
    vec4 info = texelFetch(text_cells, t, 0);
    if (info.a < 0.5) return f;
    int slot = int(info.r * 255.0 + 0.5) + 256 * int(info.g * 255.0 + 0.5);
    vec2 local = clamp(pos - vec2(cell), 0.0, 1.0);
    vec2 corner = vec2(slot % ATLAS_COLS, slot / ATLAS_COLS) * ATLAS_SLOT + ATLAS_PAD;
    // Explicit mip level: screen derivatives jump at the cell edges, where the
    // atlas coordinates change slot
    float lod = max(log2(ATLAS_CELL / 8.0 / max(pc.filter2d.y, 1e-3)), 0.0);
    vec4 g = textureLod(text_atlas, (corner + local * ATLAS_CELL) / vec2(textureSize(text_atlas, 0)), lod);
    vec4 top = texelFetch(text_cells, t + ivec2(1, 0), 0);
    vec4 bottom = texelFetch(text_cells, t + ivec2(2, 0), 0);
    vec4 edge = texelFetch(text_cells, t + ivec2(3, 0), 0);
    float ea = g.g * edge.a, fa = g.r * top.a;
    f = f * (1.0 - ea) + vec4(edge.rgb, 1.0) * ea;   // premultiplied, like the layer
    f = f * (1.0 - fa) + vec4(mix(top.rgb, bottom.rgb, g.b), 1.0) * fa;
    return f;
}

// HDR lighting: below the knee the image is left as the original drew it;
// above it the highlights roll off smoothly towards white instead of clipping
vec3 tone_curve(vec3 x) {
    // (0.8 until the comparison with the arcade: its white paint and sunlit
    // whites came out light grey, 0.93 at most; at 0.9, 0.96)
    float knee = atm.soft.w > 0.0 ? atm.soft.w : 0.8;
    vec3 over = max(x - knee, 0.0);
    return min(x, vec3(knee)) + (1.0 - knee) * (1.0 - exp(-over / (1.0 - knee)));
}

// How much the eased average brightness opens or closes the exposure: gently,
// within a narrow range, so dark scenes stay dark and bright ones bright
float exposure() {
    // Menus and selection screens (no game world): as the original drew them
    if (atm.view.x == 0.0) return 1.0;
    float average = exp(texelFetch(exposure_log, ivec2(0), 0).r);
    // (a bright stage used to be closed down to 0.9: in the sunlit desert,
    // already brighter with SUN, everything came out darker than the arcade)
    float least = atm.sunlight.w > 0.0 ? atm.sunlight.w : 0.9;
    return clamp(pow(0.17 / max(average, 1e-3), 0.35), least, max(least, 1.15));
}

// ---- FXAA (after Timothy Lottes' FXAA 3.11, quality preset 12) ----------------
// Anti-aliasing for cards without DLAA: finds the edges in the finished 3D
// image by their brightness and samples across them. Far cheaper than MSAA on
// an old card, a little softer.

float fxaa_luma(vec2 q) {
    float l = dot(texture(scene3d, q).rgb, vec3(0.299, 0.587, 0.114));
    return sqrt(l / (1.0 + l));   // HDR values to a perceptual 0..1
}

// Where to sample the 3D image at p (p itself away from edges)
#ifdef PORTABILITY
// (and the centre and its four neighbours, read here, for the sharpening to
// use again instead of reading them a second time)
float luma_of(vec3 c) {
    float l = dot(c, vec3(0.299, 0.587, 0.114));
    return sqrt(l / (1.0 + l));   // (as fxaa_luma)
}
vec2 fxaa(vec2 p, out vec3 cM, out vec3 cN, out vec3 cS, out vec3 cW, out vec3 cE) {
    vec2 t = 1.0 / vec2(textureSize(scene3d, 0));
    cM = texture(scene3d, p).rgb;
    cN = texture(scene3d, p - vec2(0.0, t.y)).rgb, cS = texture(scene3d, p + vec2(0.0, t.y)).rgb;
    cW = texture(scene3d, p - vec2(t.x, 0.0)).rgb, cE = texture(scene3d, p + vec2(t.x, 0.0)).rgb;
    float lM = luma_of(cM);
    float lN = luma_of(cN), lS = luma_of(cS);
    float lW = luma_of(cW), lE = luma_of(cE);
#else
vec2 fxaa(vec2 p) {
    vec2 t = 1.0 / vec2(textureSize(scene3d, 0));
    float lM = fxaa_luma(p);
    float lN = fxaa_luma(p - vec2(0.0, t.y)), lS = fxaa_luma(p + vec2(0.0, t.y));
    float lW = fxaa_luma(p - vec2(t.x, 0.0)), lE = fxaa_luma(p + vec2(t.x, 0.0));
#endif
    float lo = min(lM, min(min(lN, lS), min(lW, lE))), hi = max(lM, max(max(lN, lS), max(lW, lE)));
    float range = hi - lo;
    if (range < max(0.0833, hi * 0.166)) return p;
    float lNW = fxaa_luma(p - t), lSE = fxaa_luma(p + t);
    float lNE = fxaa_luma(p + vec2(t.x, -t.y)), lSW = fxaa_luma(p + vec2(-t.x, t.y));
    // Sub-pixel aliasing (thin lines, single pixels): how far the centre is from its neighbours
    float sub = clamp(abs((2.0 * (lN + lS + lW + lE) + lNW + lNE + lSW + lSE) / 12.0 - lM) / range, 0.0, 1.0);
    sub = smoothstep(0.0, 1.0, sub);
    sub = sub * sub * 0.75;
    // The edge's direction, and its side the steeper one
    float edge_h = abs(lNW + lSW - 2.0 * lW) + 2.0 * abs(lN + lS - 2.0 * lM) + abs(lNE + lSE - 2.0 * lE);
    float edge_v = abs(lNW + lNE - 2.0 * lN) + 2.0 * abs(lW + lE - 2.0 * lM) + abs(lSW + lSE - 2.0 * lS);
    bool horz = edge_h >= edge_v;
    float across = horz ? t.y : t.x;
    float l1 = horz ? lN : lW, l2 = horz ? lS : lE;
    bool first = abs(l1 - lM) >= abs(l2 - lM);
    float grad = 0.25 * max(abs(l1 - lM), abs(l2 - lM));
    if (first) across = -across;
    float l_edge = 0.5 * ((first ? l1 : l2) + lM);
    // Along the edge both ways, in growing steps, to where it ends
    vec2 e = p + (horz ? vec2(0.0, 0.5 * across) : vec2(0.5 * across, 0.0));
    vec2 along = horz ? vec2(t.x, 0.0) : vec2(0.0, t.y);
    vec2 p1 = e - along, p2 = e + along;
    float d1 = fxaa_luma(p1) - l_edge, d2 = fxaa_luma(p2) - l_edge;
    bool done1 = abs(d1) >= grad, done2 = abs(d2) >= grad;
    for (int i = 1; i < 8 && !(done1 && done2); i++) {
        float k = i == 1 ? 1.5 : i < 6 ? 2.0 : i == 6 ? 4.0 : 8.0;
        if (!done1) {
            p1 -= along * k;
            d1 = fxaa_luma(p1) - l_edge;
            done1 = abs(d1) >= grad;
        }
        if (!done2) {
            p2 += along * k;
            d2 = fxaa_luma(p2) - l_edge;
            done2 = abs(d2) >= grad;
        }
    }
    float dist1 = horz ? p.x - p1.x : p.y - p1.y, dist2 = horz ? p2.x - p.x : p2.y - p.y;
    bool near1 = dist1 < dist2;
    // Only the end where the edge turns away from the centre's side
    bool good = ((near1 ? d1 : d2) < 0.0) != (lM < l_edge);
    float shift = max(good ? 0.5 - min(dist1, dist2) / (dist1 + dist2) : 0.0, sub);
    return p + (horz ? vec2(0.0, shift * across) : vec2(shift * across, 0.0));
}

void main() {
    if (pc.sky.w > 3.5) {   // nothing to show (R3DRenderer::sr2_between_screens)
        color = vec4(0.0, 0.0, 0.0, 1.0);
        return;
    }
    if (pc.sky.w > 1.5 && pc.sky.w < 2.5) {   // measure mode (one pixel): log-average brightness of the 3D image
        float sum = 0.0, n = 0.0;
        for (int y = 0; y < 16; y++)
            for (int x = 0; x < 16; x++) {
                vec2 q = (vec2(x, y) + 0.5) / 16.0;
                vec4 s = texture(scene3d, q);
                if (texture(scene3d_alpha, q).r < 0.5) continue;
                sum += log(max(dot(s.rgb, vec3(0.2126, 0.7152, 0.0722)), 1e-3));
                n += 1.0;
            }
        color = vec4(n > 0.0 ? sum / n : log(0.17));
        return;
    }
    vec2 p = (uv - pc.offset) / pc.scale;
    vec3 c = vec3(0.0);
    if (p.x >= 0.0 && p.y >= 0.0 && p.x <= 1.0 && p.y <= 1.0) {
        // FXAA: the 3D image (and its alpha, premultiplied alike) sampled across the edges
#ifdef PORTABILITY
        vec3 cM, cN, cS, cW, cE;
        bool read5 = pc.sharpen.y > 0.5 && !SKIPPED(1);   // (FXAA read the five)
        vec2 pf = read5 ? fxaa(p, cM, cN, cS, cW, cE) : p;
#else
        vec2 pf = pc.sharpen.y > 0.5 ? fxaa(p) : p;
#endif
        vec4 s = texture(scene3d, pf);
        // With DLAA the alpha comes from its own anti-aliasing pass, steady
        // from frame to frame like the colour
        s.a = texture(scene3d_alpha, pf).r;
        // Sharpening (SHARPEN), contrast adaptive like AMD's CAS: detail comes
        // back after the anti-aliasing and the diffusion, flat areas and
        // strong edges are left alone (no halos); not on the edges FXAA smoothed
        if (pc.sharpen.x > 0.0 && s.a > 0.0 && pf == p && !SKIPPED(1)) {
            vec2 t = 1.0 / vec2(textureSize(scene3d, 0));
#ifdef PORTABILITY
            vec3 a = cN, b = cW, d = cE, e = cS;
            if (!read5) {
                a = texture(scene3d, p - vec2(0.0, t.y)).rgb, b = texture(scene3d, p - vec2(t.x, 0.0)).rgb;
                d = texture(scene3d, p + vec2(t.x, 0.0)).rgb, e = texture(scene3d, p + vec2(0.0, t.y)).rgb;
            }
#else
            vec3 a = texture(scene3d, p - vec2(0.0, t.y)).rgb, b = texture(scene3d, p - vec2(t.x, 0.0)).rgb;
            vec3 d = texture(scene3d, p + vec2(t.x, 0.0)).rgb, e = texture(scene3d, p + vec2(0.0, t.y)).rgb;
#endif
            vec3 lo = min(s.rgb, min(min(a, b), min(d, e))), hi = max(s.rgb, max(max(a, b), max(d, e)));
            vec3 amp = sqrt(clamp(min(lo, 1.0 - hi) / max(hi, vec3(1e-4)), 0.0, 1.0));
            vec3 w = -amp * mix(0.125, 0.2, pc.sharpen.x);
            s.rgb = max((a + b + d + e) * w + s.rgb, 0.0) / (1.0 + 4.0 * w);
        }
        if (pc.hud.y > 0.5 && s.a > 0.0) {   // HDR lighting: exposure and tone curve (premultiplied)
            vec3 lit = s.rgb / max(s.a, 1e-4) * exposure();
            s.rgb = tone_curve(lit) * s.a;
        }
        vec2 q = vec2((p.x - pc.layer2d.x) / pc.layer2d.y, p.y);
        // The back layers (sky) were drawn wider than the screen; beyond that
        // and for the front layers the outermost column is repeated
        vec2 qb = vec2((q.x * float(SIZE_2D.x) + float(BACK_MARGIN)) / float(SIZE_BACK.x), q.y);
        // Between game frames the back layers (sky) go part of the way back to
        // where they were, like the 3D image in front of them
        if (pc.motion.x > 0.0) {
            vec4 m = texelFetch(sky_coords, ivec2(clamp(int(q.y * 384.0), 0, 383), SIZE_BACK.y + 1), 0);
            if (m.b > 0.5) qb -= (m.rg * 255.0 - 128.0) * pc.motion.x / vec2(SIZE_BACK);
        }
        qb.x = clamp(qb.x, 0.5 / float(SIZE_BACK.x), 1.0 - 0.5 / float(SIZE_BACK.x));
        q.x = clamp(q.x, 0.5 / 496.0, 1.0 - 0.5 / 496.0);
        bool inside_43 = p.x >= pc.layer2d.x && p.x <= pc.layer2d.x + pc.layer2d.y;
        vec2 sky_dx = dFdx(qb * vec2(SIZE_BACK)) / 512.0, sky_dy = dFdy(qb * vec2(SIZE_BACK)) / 512.0;
        vec4 back = vec4(0.0);
#ifdef PORTABILITY
        // Behind a fully opaque 3D pixel the back layers never show
        // (c = back * (1 - s.a) + s.rgb, and the glow mode alike)
        bool back_hidden = s.a == 1.0 || SKIPPED(2);
#else
        const bool back_hidden = false;
#endif
        if (!back_hidden && (pc.hud.w > 0.5 || inside_43)) {
#ifdef PORTABILITY
            // Where a replacement picture shows, sky_layer replaces the layer's
            // colour entirely: the xBR of the layer only where none does
            ivec2 st = clamp(ivec2(floor(qb * vec2(SIZE_BACK))), ivec2(0), SIZE_BACK - 1);
            if (SKIPPED(64) || texelFetch(sky_coords, st, 0).a < 0.5)
#endif
            back = layer(layer2d_back, qb, SIZE_BACK);
            sky_layer(qb, sky_dx, sky_dy, back);
        }
        // 2D replacement pictures of the layers below the 3D image (title and
        // tutorial screens), inside the 4:3 area
#ifdef PORTABILITY
        vec2 below_pos = q * vec2(SIZE_2D), below_dx = dFdx(below_pos), below_dy = dFdy(below_pos);
        if (inside_43 && !back_hidden) back = replacement_pictures(back, below_pos, below_dx, below_dy, true);
#else
        if (inside_43 && !back_hidden) back = replacement_pictures(back, q * vec2(SIZE_2D), true);
#endif
        vec4 front;
        float shift = pc.hud.x;
        float row = q.y * 384.0;
        // Where the foreground's replacement pictures are looked up (2D pixels):
        // moved with the HUD like the foreground itself (-1: none there).
        // Beside the 4:3 area the outermost column is repeated, as for the
        // foreground: a picture over the whole screen (FOREST's START!!) fills
        // the sides like the game's own screens instead of leaving them black
        vec2 pic_pos = vec2(q.x * 496.0, p.y * 384.0);
        if (shift > 0.0) {
            // The race HUD to the corners: on top the times (left)
            // and the position / stage top 3 (right), the time left and the
            // co-driver's arrow staying in the middle; below the rev counter
            // and the speed (left) and the car / driver (right). The splits
            // are empty columns found in each band (app.cpp, sr2_hud_splits)
            uint split = uint(pc.motion.w);
            float x = (p.x - pc.layer2d.x) / pc.layer2d.y * 496.0;
            float xl = x + shift, xr = x - shift;
            // (the top left goes down to row 200: practice's list of laps)
            bool bottom = row >= 264.0;
            float to_left = row < 200.0 ? float(split & 0xFFu) * 2.0 : bottom ? float(split >> 16 & 0xFFu) * 2.0 : 0.0;
            float to_right = row < 128.0 ? float(split >> 8 & 0xFFu) * 2.0 : bottom ? to_left : 0.0;
            if (to_right <= 0.0) to_right = 496.0;
#ifdef PORTABILITY
            // (where the front layer is read decided first, then one call: four
            // inlined copies of front_layer and its xBR made a far longer shader)
            vec2 fq = q;
            bool none = SKIPPED(4);
            if (none || (to_left <= 0.0 && to_right >= 496.0)) {
            } else if (xl >= 0.0 && xl < to_left) {
                fq = vec2(max(xl, 0.5) / 496.0, q.y);
                pic_pos = vec2(xl, row);
            } else if (xr >= to_right && xr < 496.0) {
                fq = vec2(min(xr, 495.5) / 496.0, q.y);
                pic_pos = vec2(xr, row);
            } else if (!(x >= to_left && x < to_right)) {
                none = true;
                pic_pos = vec2(-1.0);
            }
            front = none ? vec4(0.0) : front_layer(fq);
            if (SKIPPED(64)) {   // (as before, to compare: gpu_bench "compose before")
#else
            {
#endif
            if (to_left <= 0.0 && to_right >= 496.0) {
                front = front_layer(q);
            } else if (xl >= 0.0 && xl < to_left) {
                front = front_layer(vec2(max(xl, 0.5) / 496.0, q.y));
                pic_pos = vec2(xl, row);
            } else if (xr >= to_right && xr < 496.0) {
                front = front_layer(vec2(min(xr, 495.5) / 496.0, q.y));
                pic_pos = vec2(xr, row);
            } else if (x >= to_left && x < to_right) {
                front = front_layer(q);
            } else {
                front = vec4(0.0);
                pic_pos = vec2(-1.0);
            }
            }
        } else {
            front = SKIPPED(4) ? vec4(0.0) : front_layer(q);
        }
        // The original's scroll fog veils the 2D layers behind the 3D image
        vec2 ndc_view = p * 2.0 - 1.0;
        vec3 dir_view = vec3((ndc_view.x + atm.view.z) / atm.view.x, (ndc_view.y + atm.view.w) / atm.view.y, -1.0);
#ifdef PORTABILITY
        // (none of it behind a fully opaque 3D pixel, where the back layers
        // never show, and the fog's light only where there is fog)
        if (SKIPPED(64)) {   // (as before, to compare)
            back.rgb = scroll_fog(back.rgb, p, atm.view.x != 0.0 && atm.view.y != 0.0 ? mist_light(dir_view)
                                                                                   : vec3(1.0));
            if (pc.hud.y > 0.5 && atm.view.x != 0.0 && back.a > 0.0)
                back.rgb = tone_curve(back.rgb / back.a * exposure()) * back.a;
        } else if (!back_hidden) {
            if (!SKIPPED(32) && scroll_fog_amount(p) > 0.0)
                back.rgb = scroll_fog(back.rgb, p, atm.view.x != 0.0 && atm.view.y != 0.0 ? mist_light(dir_view)
                                                                                       : vec3(1.0));
            if (pc.hud.y > 0.5 && atm.view.x != 0.0 && back.a > 0.0)
                back.rgb = tone_curve(back.rgb / back.a * exposure()) * back.a;
        }
#else
        back.rgb = scroll_fog(back.rgb, p, atm.view.x != 0.0 && atm.view.y != 0.0 ? mist_light(dir_view)
                                                                               : vec3(1.0));
        // The sky behind a game world gets the same exposure as the 3D image
        // in front of it, or fully fogged scenery (the same fog colour as the
        // fogged sky) would stand out as a slightly darker silhouette
        if (pc.hud.y > 0.5 && atm.view.x != 0.0 && back.a > 0.0)
            back.rgb = tone_curve(back.rgb / back.a * exposure()) * back.a;
#endif
        // Glow mode (r3d_renderer.cpp, bloom): the sky's bright part where the 3D leaves it visible
        if (pc.sky.y > 0.0) {
            // A sky hidden by the scroll fog is just fog: it glows no more than
            // the fogged scenery in front of it
            vec3 b = back.rgb * (1.0 - s.a) * (1.0 - scroll_fog_amount(p));
            float peak = max(b.r, max(b.g, b.b));
            // Mostly around the sun: a bright sky all over (Hoth) glowing
            // everywhere only washed the picture out in white
            float near_sun = 0.2;
            if (atm.view.x != 0.0 && atm.view.y != 0.0) {
                vec2 ndc = p * 2.0 - 1.0;
                vec3 dir = normalize(vec3((ndc.x + atm.view.z) / atm.view.x, (ndc.y + atm.view.w) / atm.view.y, -1.0));
                near_sun = mix(0.2, 1.0, pow(max(dot(dir, atm.sun.xyz), 0.0), 8.0));
            }
            color = vec4(b * smoothstep(0.55, 1.0, peak) * near_sun * pc.sky.y, 0.0);
#ifdef PORTABILITY
            // (sky.w 3 as well: the scene mode too, into scene_color below)
            if (!(pc.sky.w > 2.5 && pc.sky.w < 3.5))
#endif
            return;
        }
        // Transparent 2D texels are all zero, so filtered 2D colours are
        // premultiplied by their alpha
        c = back.rgb;
        // The 3D image is premultiplied too: it starts cleared to zero, MSAA
        // averages partly covered edges with that zero, and the translucent
        // pass blends over it
        c = c * (1.0 - s.a) + s.rgb;
        if (pc.sky.w > 2.5) {   // scene mode
#ifdef PORTABILITY
            scene_color = vec4(c, 0.0);
            if (pc.sky.y > 0.0) return;   // (with the glow mode: color has the glow)
#endif
            color = vec4(c, 0.0);
            return;
        }
        // Diffusion (part of BLOOM): the picture mixed with a blurred copy of
        // itself, light spilling into the dark around it more than the other
        // way round, like a soft-focus filter: the hard contrasts soften while
        // the overall brightness stays where it was
        // Neither on the menus and selection screens (no game world): their
        // bright art and white cards glowed into a burnt-looking picture
        float bloom_strength = atm.view.x != 0.0 && !SKIPPED(16) ? pc.effects.x : 0.0;
        if (bloom_strength > 0.0) {
            vec3 soft = texture(diffusion, p).rgb;
            float k = 0.3 * bloom_strength * (0.45 + 0.55 * dot(soft, vec3(0.2126, 0.7152, 0.0722)));
            c = mix(c, soft, clamp(k, 0.0, 0.5));
        }
        // Glow of fire, explosions and lights over the 3D image and the backdrop
        // (less the part every pixel of a bright scene shares: a sunlit
        // snowfield glows all over, which only veiled the picture in white)
        if (bloom_strength > 0.0) {
            // and less what is already bright around it: glow should spill
            // into the dark, a lit explosion over sunlit snow needs none
            float average = exp(texelFetch(exposure_log, ivec2(0), 0).r);
            // In a dark scene (space) the glow of engines, lasers and
            // explosions is the light that matters: up to twice as strong,
            // and only a bright scene loses the part its surroundings share
            float dark = 0.35 * (1.0 - smoothstep(0.04, 0.25, average));
            vec3 around = texture(diffusion, p).rgb * (1.0 - dark);
            vec3 cut = vec3(0.5 * average) + 0.7 * around;
            vec3 wide = max(texture(bloom, p).rgb - cut, vec3(0.0));
            // ... and a tight halo hugging lasers, engines and explosions,
            // the coloured glow of the films, strongest in the dark of space
            vec3 tight = max(texture(bloom_tight, p).rgb - cut, vec3(0.0));
            c += (wide * 0.5 * (1.0 + dark) + tight * (0.3 + 1.7 * dark)) * bloom_strength;
        }
        // Sega Rally 2's stages: a little more contrast (a gentle S-curve about
        // the mid-tones). The haze, the diffusion and the lifted shadows of
        // the added lighting each take a little of it, and beside the
        // arcade's hard, clean picture the stages looked flat. Under the HUD;
        // not the menus and selection screens (no game world)
        if (atm.view.x != 0.0) {
            vec3 s_curve = clamp(c, 0.0, 1.0);
            s_curve = s_curve * s_curve * (3.0 - 2.0 * s_curve);
            c = mix(c, s_curve, 0.22);
        }
        // 2D replacement pictures of the foreground: above the 3D image, below
        // what changed in the 2D layer
        if (!SKIPPED(8)) {
#ifdef PORTABILITY
            vec4 pictures = replacement_pictures(vec4(c, 1.0), pic_pos, dFdx(pic_pos), dFdy(pic_pos), false);
#else
            vec4 pictures = replacement_pictures(vec4(c, 1.0), pic_pos, false);
#endif
            c = pictures.rgb;
        }
        c = c * (1.0 - front.a) + front.rgb;
    }
    // Picture settings from the menu: saturation, then gamma
    float luma = dot(c, vec3(0.2126, 0.7152, 0.0722));
    c = clamp(mix(vec3(luma), c, pc.effects.y), 0.0, 1.0);
    c = pow(c, vec3(1.0 / pc.effects.z));
    color = vec4(c, 1.0);
}

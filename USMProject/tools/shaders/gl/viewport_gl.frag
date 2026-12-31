#version 430 core
// [linux-port] OpenGL twin of viewport.frag: same math, plain uniforms/UBO instead of
// descriptor sets and push constants; comic.glsl inlined below.
// [perf] Compiled once per OPENUSM_VARIANT (injected by opengl_viewport.cpp
// after the #version line): 0 wipe, 1 shadow caster, 2 ocean, 3 character,
// 4 building window composite, 5 panel/flat/grade, 6 plain. Sections for
// other variants are compiled out, so no draw pays for branches (or texture
// fetches) its flags can never take. The viewport always defines it; the
// fallback below (6) is only for standalone syntax checks.
// NATIVE: how the characters are drawn, shared by the original picture
// (viewport.vert / viewport.frag) and the remastered one (enhanced/).
// An ink line of one pen, two tones, and a rim in the light of the place.

// The camera a matrix looks through, and how it spreads the picture.
struct Lens { vec3 right, up, forward; float across, down; vec2 shift; };
Lens lens_of(mat4 camera) {
    Lens l;
    vec3 x = vec3(camera[0][0], camera[1][0], camera[2][0]);
    vec3 y = vec3(camera[0][1], camera[1][1], camera[2][1]);
    vec3 w = vec3(camera[0][3], camera[1][3], camera[2][3]);
    float size = max(length(w), 1e-9);
    l.forward = w / size;
    l.shift = vec2(dot(x, l.forward), dot(y, l.forward)) / size;
    x -= dot(x, l.forward) * l.forward;
    y -= dot(y, l.forward) * l.forward;
    l.across = max(length(x), 1e-9);
    l.down = max(length(y), 1e-9);
    l.right = x / l.across;
    l.up = y / l.down;
    return l;
}
// From the point to the eye, in world units. `clip` before Y is turned over.
vec3 to_lens(Lens l, vec4 clip) {
    vec2 at = (clip.xy - l.shift * clip.w) / vec2(l.across, l.down);
    return -(l.right * at.x + l.up * at.y + l.forward * clip.w);
}
// How far the hull of the ink line grows. Retail (0x41DE40) is 0.003 a metre
// from 1 to 10 m under its 90 degree camera: 0.004 of half the window's height.
// Here every camera draws with that same pen, so a close view or a panel can
// never thicken it. It thins from 10 m on and is gone at `range`.
const float kPen = 0.004;
float ink_pen(Lens l, float depth, float metres_per_unit, float range) {
    if (depth <= 0.0) return 0.0;
    float metres = depth * metres_per_unit;
    return kPen * depth / l.down * min(1.0, 10.0 / max(metres, 1e-3)) * (1.0 - smoothstep(range * 0.75, range, metres));
}

// The game's own line, GetDistanceScale 0x41DE40: 0.003 * clamp(depth, 1, 10) *
// g_tan_half_fov_ratio, none past the range. INFERENCE: the vertex depth stands for the node's.
float retail_ink(float depth, float metres_per_unit, float range, float ratio) {
    float metres = depth * metres_per_unit;
    return metres > range ? 0.0 : 0.003 * clamp(metres, 1.0, 10.0) * ratio / metres_per_unit;
}

float drawn_step(float edge, float value, float width) { return smoothstep(edge - width, edge + width, value); }

// The rim: a hard band where the body turns away, fuller from above.
float comic_rim(vec3 n, vec3 view) {
    float turned = 1.0 - max(dot(n, view), 0.0);
    return (0.30 * drawn_step(0.52, turned, 0.05) + 0.70 * drawn_step(0.72, turned, 0.05)) * (0.70 + 0.30 * n.y);
}
// The light of the place on this paint (both as painted, not linear): `keep` is
// how much of the character's own hue stays in it. A strong dye keeps all of it:
// a red tongue has a red edge, not a pink one.
vec3 comic_rim_color(vec3 paint, vec3 place, float keep) {
    float top = max(paint.r, max(paint.g, paint.b));
    vec3 hue = mix(vec3(1.0), paint / max(top, 1e-3), smoothstep(0.02, 0.10, top));
    float dye = 1.0 - min(paint.r, min(paint.g, paint.b)) / max(top, 1e-3);
    return place * mix(vec3(1.0), hue, max(keep, smoothstep(0.55, 0.85, dye) * smoothstep(0.02, 0.10, top)));
}

// The remaster's light on a body, linear: a drawn sun with an inked edge and the
// light around, which keeps little of its own colour so the suit keeps its own.
vec3 comic_body_light(vec3 n, vec3 to_sun, vec3 sun, vec3 sky, vec3 ground, float night, float shade, float open) {
    float facing = dot(n, to_sun);
    vec3 direct = sun * (0.62 * drawn_step(0.10, facing, 0.035) + 0.38 * drawn_step(0.62, facing, 0.05)) * shade;
    vec3 around = mix(ground, sky, n.y * 0.5 + 0.5) * open * 1.15;
    // Night leaves deep blacks on people: a hard edge between the lit and the dark side.
    around *= mix(1.0, mix(0.50, 0.95, drawn_step(0.18, facing * 0.65 + n.y * 0.35, 0.05)), night);
    around += sun * ground * 0.22 * (1.0 - abs(n.y)) * open;
    vec3 light = direct + around;
    return mix(vec3(dot(light, vec3(0.2126, 0.7152, 0.0722))), light, 0.40);
}
// The remaster's print: a little more ink in the darks, a little more dye.
vec3 comic_print(vec3 c) {
    float l = dot(c, vec3(0.2126, 0.7152, 0.0722));
    return mix(vec3(l), c, 1.20) * mix(0.84, 1.07, smoothstep(0.01, 0.42, l));
}
// Keeps hues while the brightest parts roll off, so reds stay comic reds.
vec3 comic_film(vec3 c, float top) {
    float l = max(c.r, max(c.g, c.b));
    if (l <= 0.62) return c;
    float over = l - 0.62, room = top - 0.62, m = 0.62 + room * over / (over + room);
    return mix(c * (m / l), vec3(m), clamp((l - 1.2) * 0.09, 0.0, 0.55));
}
layout(location = 0) in vec4 color;
layout(location = 1) in vec2 texcoord;
layout(location = 2) in vec2 sphere_uv;
layout(location = 3) in vec3 level_color;
layout(location = 4) in vec2 mask_uv;
layout(location = 5) in vec3 world;
layout(location = 6) in vec3 body_normal;
layout(location = 7) in vec3 to_eye;
layout(location = 0) out vec4 pixel;
uniform sampler2D diffuse;
uniform sampler2D windows;
uniform sampler2D mask;
layout(std140) uniform FrameData {
    vec4 shadow_rows[6];  // three per projector: u, v, metres
    vec4 shadow_info;     // projector count, projector length
    vec4 fog_color;
    vec4 fog_range;       // end, 1 / (end - start)
    vec4 lod_steps[4];
    vec4 building_light[512];
    vec4 body_sun;      // ComicLight: towards the sun; w: exposure
    vec4 body_sun_color, body_sky, body_ground;  // ground w: night
} frame;
// One 128 x 128 map per projector, side by side.
uniform sampler2D shadow_map;
// [linux-port] plain uniforms (Mesa returns -1 for block-member locations)
uniform mat4 u_camera;
uniform vec4 u_tint;
uniform vec4 u_view_right;
uniform vec4 u_view_up;
uniform uint u_flags;
uniform float u_extrusion;
uniform float u_light_green;
uniform float u_light_blue;
// [perf] Half-texel sizes of the three bound maps (0.5 / level-0 size),
// updated per draw by the viewport when a binding changes. Replaces
// per-fragment textureSize() calls.
uniform vec2 u_halftex_diffuse;
uniform vec2 u_halftex_windows;
uniform vec2 u_halftex_mask;

// Entity shadows, PS 0x8B0398 / 0x8B03E0: rgb * (1 - map1.a) * (1 - map2.a).
float projected_light() {
    float light = 1.0;
    int count = int(frame.shadow_info.x);
    for (int i = 0; i < count; ++i) {
        vec4 point = vec4(world, 1.0);
        vec3 at = vec3(dot(frame.shadow_rows[i * 3], point), dot(frame.shadow_rows[i * 3 + 1], point),
                       dot(frame.shadow_rows[i * 3 + 2], point));
        if (max(abs(at.x), abs(at.y)) >= 1.0 || at.z < 0.0 || at.z > frame.shadow_info.y) continue;
        light *= 1.0 - textureLod(shadow_map, vec2((at.x * 0.5 + 0.5 + float(i)) * 0.5, 0.5 + 0.5 * at.y), 0.0).r;
    }
    return light;
}

// D3DFOG_LINEAR table fog (0x54E40C); 1 / gl_FragCoord.w is the view depth.
vec4 fogged(vec4 source) {
    if ((u_flags & 16384u) == 0u) return source;
    float visible = clamp((frame.fog_range.x - 1.0 / gl_FragCoord.w) * frame.fog_range.y, 0.0, 1.0);
    return vec4(mix(frame.fog_color.rgb, source.rgb, visible), source.a);
}

// us_<time>_light (row 0) and us_<time>_light_window (row 1), 256 x 1,
// bilinear and clamped, by world height.
vec3 building_light(float at, int row) {
    float texel = clamp(at * 256.0 - 0.5, 0.0, 255.0);
    int low = int(texel);
    return mix(frame.building_light[row * 256 + low].rgb,
               frame.building_light[row * 256 + min(low + 1, 255)].rgb, texel - float(low));
}

// NATIVE: the remaster's black shadow. Its edge leans, is torn like dry ink
// and breaks into printed dots; the solid part is always pure black.
float ink_noise(float y) {
    return sin(y * 9.0) * 0.45 + sin(y * 23.0 + 1.7) * 0.25 + sin(y * 57.0 + 0.6) * 0.14 + sin(y * 131.0) * 0.06;
}
float wipe_shadow(vec2 at, float amount, float mode, float aspect) {
    const float dots = 0.24, lean = 0.20, reach = dots + lean * 0.5 + 0.05;
    float edge = mix(1.0 + reach, -reach, amount) + lean * (0.5 - at.y) + 0.030 * ink_noise(at.y);
    float inside = mode < 1.5 ? at.x - edge : edge - at.x;
    if (inside >= 0.0) return 1.0;
    float near = 1.0 + inside / dots;
    if (near <= 0.0) return 0.0;
    vec2 cell = mat2(0.866, 0.5, -0.5, 0.866) * vec2(at.x * aspect, at.y) * 46.0;
    float radius = near * near * 0.80;
    float gap = length(fract(cell) - 0.5);
    float soft = fwidth(cell.x) + 0.02;
    return max(1.0 - smoothstep(radius - soft, radius + soft, gap), near * near * near * 0.35);
}

#ifndef OPENUSM_VARIANT
#define OPENUSM_VARIANT 6
#endif
void main() {
#if OPENUSM_VARIANT == 0
    if ((u_flags & 10485760u) == 10485760u) {  // kWipe
        pixel = vec4(0.0, 0.0, 0.0, wipe_shadow(texcoord, u_tint.x, u_tint.y, u_tint.w));
        return;
    }
#endif
    // A distant district on its way in or out (frame.h, bits 24..31).
    // Hashed on world xz (fine cells), not screen pixels: a screen-space
    // hash swims against the surface as the camera moves, leaving a pale
    // hole-fringe trailing every edge (the sky seen through the holes).
    // Anchored to the surface, the holes travel with the model. The
    // complementary pair (rest bit) still cancels: same world hash, same
    // threshold, inverted.
    if ((u_flags & 8u) == 0u && (u_flags >> 24) != 0u &&
        (fract(52.9829189 * fract(dot(world.xz * 3.7, vec2(0.06711056, 0.00583715)))) < float((u_flags >> 24) & 127u) / 127.0)
            != (u_flags >> 31 != 0u)) discard;
    // Shadow map pass: the caster's silhouette holds its strength.
#if OPENUSM_VARIANT == 1
    if ((u_flags & 8192u) != 0u) {
        pixel = vec4(u_tint.a);
        return;
    }
#endif
#if OPENUSM_VARIANT == 2
    if ((u_flags & 2048u) != 0u) {
        // USOcean2 PS 0x8ADF60 (ps.1.1): t0 frames (wrap), t1 specular map
        // and t2 mask (both clamp, 0x76DC30 at 0x40D2C6..0x40D30C);
        // v0 = oD0, v1 = oD1 = c6 (pushed as the tint).
        vec4 t0 = texture(diffuse, texcoord);
        // [perf] textureSize() is cheap on real hardware but llvmpipe lowers
        // it to a sampler-metadata lookup per fragment. These clamps only
        // need the level-0 sizes, passed once per draw (opengl_viewport.cpp).
        vec2 half1 = u_halftex_windows;
        vec2 half2 = u_halftex_mask;
        vec4 t1 = texture(windows, clamp(sphere_uv, half1, 1.0 - half1));
        vec4 t2 = texture(mask, clamp(mask_uv, half2, 1.0 - half2));
        vec3 rgb = clamp(t0.rgb * color.rgb + t0.a * u_tint.rgb * t1.rgb, 0.0, 1.0);
        float alpha = min(color.a + t0.a, 1.0) * t2.a;
        // ALPHATESTENABLE, ALPHAFUNC GREATER, ALPHAREF 0 (0x40CC2F..0x40CC8D).
        if (!(alpha > 0.0)) discard;
        pixel = fogged(vec4(rgb, clamp(alpha, 0.0, 1.0)));
        return;
    }
#endif
    if ((u_flags & 1048576u) != 0u && !gl_FrontFacing) discard;
    vec2 at0 = texcoord;
    if ((u_flags & 786432u) != 0u) {  // D3DTADDRESS_CLAMP per axis
        vec2 edge = u_halftex_diffuse;
        if ((u_flags & 262144u) != 0u) at0.x = clamp(at0.x, edge.x, 1.0 - edge.x);
        if ((u_flags & 524288u) != 0u) at0.y = clamp(at0.y, edge.y, 1.0 - edge.y);
    }
    vec4 base = (u_flags & 1u) != 0u ? texture(diffuse, at0) : color;
#if OPENUSM_VARIANT == 5
    if ((u_flags & 8388608u) != 0u) {
        // "Panel" technique 4: texreg2gb of dot(rgb, c0), c0 at 0x402971.
        float grey = dot(base.rgb, vec3(0.299, 0.587, 0.114));
        vec2 edge = u_halftex_windows;
        pixel = vec4(texture(windows, clamp(vec2(grey), edge, 1.0 - edge)).rgb, 1.0);
        return;
    }
#endif
    // ALPHAFUNC GREATER: reference 0 for characters, 0x80 for the world (0x418D64).
    if ((u_flags & 128u) != 0u && !(base.a > ((u_flags & 8u) != 0u ? 0.0 : 128.0 / 255.0))) discard;
#if OPENUSM_VARIANT == 5
    if ((u_flags & 2097152u) != 0u) {
        pixel = fogged(vec4(u_tint.rgb, 1.0));
        return;
    }
#endif
#if OPENUSM_VARIANT == 3
    if ((u_flags & 8u) != 0u) {
        vec2 half_texel = u_halftex_windows;
        vec4 sphere = texture(windows, clamp(sphere_uv, half_texel, 1.0 - half_texel));
        float ink = (u_flags & 16u) != 0u ? sphere.a : 1.0;
        vec3 highlight = (u_flags & 32u) != 0u ? sphere.rgb : vec3(0.0);
        if ((u_flags & 64u) != 0u) {
            pixel = fogged(vec4(0, 0, 0, 1));
            return;
        }
        // The lit pixel shaders (0x8AF404, 0x8AF478, 0x8AF508, 0x8AF598) are mul_x2.
        vec3 paint = base.rgb * clamp(u_tint.rgb + level_color, 0.0, 1.0) * ((u_flags & 512u) != 0u ? 2.0 : 1.0);
        vec3 n = body_normal * inversesqrt(max(dot(body_normal, body_normal), 1e-12));
        vec3 view = to_eye * inversesqrt(max(dot(to_eye, to_eye), 1e-12));
        if ((u_flags & 32768u) != 0u) {  // NATIVE: a panel of the remaster: its light, without lamps or shadows
            vec3 rim = comic_rim(n, view) * comic_rim_color(base.rgb, u_view_right.rgb, u_view_up.x);
            vec3 drawn = pow(max(paint * ink, vec3(0.0)), vec3(2.2)) + pow(highlight, vec3(2.2)) * 0.10;
            drawn = drawn * comic_body_light(n, frame.body_sun.xyz, frame.body_sun_color.rgb, frame.body_sky.rgb, frame.body_ground.rgb,
                                             frame.body_ground.w, 1.0, 0.90) + pow(max(rim, vec3(0.0)), vec3(2.2));
            if ((u_flags & 1024u) != 0u)  // ElectroPower on a Character
                drawn = mix(drawn, pow(clamp(paint * ink + highlight, 0.0, 1.0), vec3(2.2)), min(0.90, highlight.b));
            pixel = vec4(pow(comic_film(comic_print(drawn * frame.body_sun.w), 1.0), vec3(1.0 / 2.2)), base.a);
        } else pixel = fogged(vec4(paint * ink + highlight, base.a));
        pixel.a *= 1.0 - float(u_flags >> 24) / 255.0;  // render/frame.h character_fade
        return;
    }
#endif
#if OPENUSM_VARIANT == 4
    if ((u_flags & 32768u) != 0u) {
        // PS 0x8ACE1C and 0x8ACB40: the window map takes only its own light.
        vec3 wall = base.rgb * color.r * u_tint.rgb * building_light(world.y * 0.02, 0);
        if ((u_flags & 4u) != 0u) {
            vec2 at = (u_flags & 65536u) != 0u ? sphere_uv : texcoord * 0.2;
            wall = mix(texture(windows, at).rgb * building_light(world.y * 0.01, 1), wall, base.a);
        }
        pixel = fogged(vec4(wall, u_tint.a));
        return;
    }
#endif
#if OPENUSM_VARIANT == 5 || OPENUSM_VARIANT == 6
    if ((u_flags & 2u) != 0u) base.rgb *= color.rgb;
    if ((u_flags & 4u) != 0u) {
        vec4 glass = texture(windows, texcoord * 0.2);
        base = vec4(mix(glass.rgb, base.rgb, base.a), glass.a);
    }
    if ((u_flags & 256u) != 0u) base.a *= color.a;
    pixel = base * u_tint;
    if ((u_flags & 4096u) != 0u) pixel.rgb *= projected_light();
    pixel = fogged(pixel);
    if ((u_flags & 1024u) != 0u) pixel.a = u_tint.a;
#endif
}

#version 450
#extension GL_GOOGLE_include_directive : require
#include "comic.glsl"
layout(location = 0) in vec4 color;
layout(location = 1) in vec2 texcoord;
layout(location = 2) in vec2 sphere_uv;
layout(location = 3) in vec3 level_color;
layout(location = 4) in vec2 mask_uv;
layout(location = 5) in vec3 world;
layout(location = 6) in vec3 body_normal;
layout(location = 7) in vec3 to_eye;
layout(location = 0) out vec4 pixel;
layout(set = 0, binding = 0) uniform sampler2D diffuse;
layout(set = 1, binding = 0) uniform sampler2D windows;
layout(set = 2, binding = 0) uniform sampler2D mask;
layout(set = 3, binding = 0) uniform FrameData {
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
layout(set = 3, binding = 1) uniform sampler2D shadow_map;
layout(push_constant) uniform Material {
    mat4 camera;
    vec4 tint;
    vec4 view_right;
    vec4 view_up;
    uint flags;
    float extrusion;
    float light_green;
    float light_blue;
} material;

// Entity shadows, PS 0x8B0398 / 0x8B03E0: rgb * (1 - map1.a) * (1 - map2.a).
float projected_light() {
    float light = 1.0;
    int count = int(frame.shadow_info.x);
    for (int i = 0; i < count; ++i) {
        vec4 point = vec4(world, 1.0);
        vec3 at = vec3(dot(frame.shadow_rows[i * 3], point), dot(frame.shadow_rows[i * 3 + 1], point),
                       dot(frame.shadow_rows[i * 3 + 2], point));
        if (max(abs(at.x), abs(at.y)) >= 1.0 || at.z < 0.0 || at.z > frame.shadow_info.y) continue;
        light *= 1.0 - textureLod(shadow_map, vec2((at.x * 0.5 + 0.5 + float(i)) * 0.5, 0.5 - 0.5 * at.y), 0.0).r;
    }
    return light;
}

// D3DFOG_LINEAR table fog (0x54E40C); 1 / gl_FragCoord.w is the view depth.
vec4 fogged(vec4 source) {
    if ((material.flags & 16384u) == 0u) return source;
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

void main() {
    if ((material.flags & 10485760u) == 10485760u) {  // kWipe
        pixel = vec4(0.0, 0.0, 0.0, wipe_shadow(texcoord, material.tint.x, material.tint.y, material.tint.w));
        return;
    }
    // A distant district on its way in or out (frame.h, bits 24..31).
    // Hashed on world xz (fine cells), not screen pixels: a screen-space
    // hash swims against the surface as the camera moves, leaving a pale
    // hole-fringe trailing every edge (the sky seen through the holes).
    // Anchored to the surface, the holes travel with the model. The
    // complementary pair (rest bit) still cancels: same world hash, same
    // threshold, inverted.
    if ((material.flags & 8u) == 0u && (material.flags >> 24) != 0u &&
        (fract(52.9829189 * fract(dot(world.xz * 3.7, vec2(0.06711056, 0.00583715)))) < float((material.flags >> 24) & 127u) / 127.0)
            != (material.flags >> 31 != 0u)) discard;
    // Shadow map pass: the caster's silhouette holds its strength.
    if ((material.flags & 8192u) != 0u) {
        pixel = vec4(material.tint.a);
        return;
    }
    if ((material.flags & 2048u) != 0u) {
        // USOcean2 PS 0x8ADF60 (ps.1.1): t0 frames (wrap), t1 specular map
        // and t2 mask (both clamp, 0x76DC30 at 0x40D2C6..0x40D30C);
        // v0 = oD0, v1 = oD1 = c6 (pushed as the tint).
        vec4 t0 = texture(diffuse, texcoord);
        vec2 half1 = 0.5 / vec2(textureSize(windows, 0));
        vec2 half2 = 0.5 / vec2(textureSize(mask, 0));
        vec4 t1 = texture(windows, clamp(sphere_uv, half1, 1.0 - half1));
        vec4 t2 = texture(mask, clamp(mask_uv, half2, 1.0 - half2));
        vec3 rgb = clamp(t0.rgb * color.rgb + t0.a * material.tint.rgb * t1.rgb, 0.0, 1.0);
        float alpha = min(color.a + t0.a, 1.0) * t2.a;
        // ALPHATESTENABLE, ALPHAFUNC GREATER, ALPHAREF 0 (0x40CC2F..0x40CC8D).
        if (!(alpha > 0.0)) discard;
        pixel = fogged(vec4(rgb, clamp(alpha, 0.0, 1.0)));
        return;
    }
    if ((material.flags & 1048576u) != 0u && !gl_FrontFacing) discard;
    vec2 at0 = texcoord;
    if ((material.flags & 786432u) != 0u) {  // D3DTADDRESS_CLAMP per axis
        vec2 edge = 0.5 / vec2(textureSize(diffuse, 0));
        if ((material.flags & 262144u) != 0u) at0.x = clamp(at0.x, edge.x, 1.0 - edge.x);
        if ((material.flags & 524288u) != 0u) at0.y = clamp(at0.y, edge.y, 1.0 - edge.y);
    }
    vec4 base = (material.flags & 1u) != 0u ? texture(diffuse, at0) : color;
    if ((material.flags & 8388608u) != 0u) {
        // "Panel" technique 4: texreg2gb of dot(rgb, c0), c0 at 0x402971.
        float grey = dot(base.rgb, vec3(0.299, 0.587, 0.114));
        vec2 edge = 0.5 / vec2(textureSize(windows, 0));
        pixel = vec4(texture(windows, clamp(vec2(grey), edge, 1.0 - edge)).rgb, 1.0);
        return;
    }
    // ALPHAFUNC GREATER: reference 0 for characters, 0x80 for the world (0x418D64).
    if ((material.flags & 128u) != 0u && !(base.a > ((material.flags & 8u) != 0u ? 0.0 : 128.0 / 255.0))) discard;
    if ((material.flags & 2097152u) != 0u) {
        pixel = fogged(vec4(material.tint.rgb, 1.0));
        return;
    }
    if ((material.flags & 8u) != 0u) {
        vec2 half_texel = 0.5 / vec2(textureSize(windows, 0));
        vec4 sphere = texture(windows, clamp(sphere_uv, half_texel, 1.0 - half_texel));
        float ink = (material.flags & 16u) != 0u ? sphere.a : 1.0;
        vec3 highlight = (material.flags & 32u) != 0u ? sphere.rgb : vec3(0.0);
        if ((material.flags & 64u) != 0u) {
            pixel = fogged(vec4(0, 0, 0, 1));
            return;
        }
        // The lit pixel shaders (0x8AF404, 0x8AF478, 0x8AF508, 0x8AF598) are mul_x2.
        vec3 paint = base.rgb * clamp(material.tint.rgb + level_color, 0.0, 1.0) * ((material.flags & 512u) != 0u ? 2.0 : 1.0);
        vec3 n = body_normal * inversesqrt(max(dot(body_normal, body_normal), 1e-12));
        vec3 view = to_eye * inversesqrt(max(dot(to_eye, to_eye), 1e-12));
        if ((material.flags & 32768u) != 0u) {  // NATIVE: a panel of the remaster: its light, without lamps or shadows
            vec3 rim = comic_rim(n, view) * comic_rim_color(base.rgb, material.view_right.rgb, material.view_up.x);
            vec3 drawn = pow(max(paint * ink, vec3(0.0)), vec3(2.2)) + pow(highlight, vec3(2.2)) * 0.10;
            drawn = drawn * comic_body_light(n, frame.body_sun.xyz, frame.body_sun_color.rgb, frame.body_sky.rgb, frame.body_ground.rgb,
                                             frame.body_ground.w, 1.0, 0.90) + pow(max(rim, vec3(0.0)), vec3(2.2));
            if ((material.flags & 1024u) != 0u)  // ElectroPower on a Character
                drawn = mix(drawn, pow(clamp(paint * ink + highlight, 0.0, 1.0), vec3(2.2)), min(0.90, highlight.b));
            pixel = vec4(pow(comic_film(comic_print(drawn * frame.body_sun.w), 1.0), vec3(1.0 / 2.2)), base.a);
        } else pixel = fogged(vec4(paint * ink + highlight, base.a));
        pixel.a *= 1.0 - float(material.flags >> 24) / 255.0;  // render/frame.h character_fade
        return;
    }
    if ((material.flags & 32768u) != 0u) {
        // PS 0x8ACE1C and 0x8ACB40: the window map takes only its own light.
        vec3 wall = base.rgb * color.r * material.tint.rgb * building_light(world.y * 0.02, 0);
        if ((material.flags & 4u) != 0u) {
            vec2 at = (material.flags & 65536u) != 0u ? sphere_uv : texcoord * 0.2;
            wall = mix(texture(windows, at).rgb * building_light(world.y * 0.01, 1), wall, base.a);
        }
        pixel = fogged(vec4(wall, material.tint.a));
        return;
    }
    if ((material.flags & 2u) != 0u) base.rgb *= color.rgb;
    if ((material.flags & 4u) != 0u) {
        vec4 glass = texture(windows, texcoord * 0.2);
        base = vec4(mix(glass.rgb, base.rgb, base.a), glass.a);
    }
    if ((material.flags & 256u) != 0u) base.a *= color.a;
    pixel = base * material.tint;
    if ((material.flags & 4096u) != 0u) pixel.rgb *= projected_light();
    pixel = fogged(pixel);
    if ((material.flags & 1024u) != 0u) pixel.a = material.tint.a;
}

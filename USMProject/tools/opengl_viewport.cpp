// [linux-port] OpenGL backend: a translation of tools/vulkan_viewport.cpp's
// original-picture path onto Mesa r600g. Same Frame, same pass state, same
// reversed-Z depth and Y-flipped vertex shader; descriptor sets and push
// constants become texture units, one UBO and plain uniforms. The remastered
// picture (Vulkan 1.2 features) is not ported: enhanced_available() is false
// and Frame::enhanced is ignored, exactly as on Terakan (Vulkan 1.1).
// Stencil passes (building shadow volumes, actor-line marking) are not
// ported either: stencil() is false, so decal holes/volumes are skipped and
// actor outlines draw directly, as Vulkan does when no marker pipeline exists.

#define GL_GLEXT_PROTOTYPES 1
#include <GL/gl.h>
#include <GL/glext.h>
#include <SDL.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "opengl_viewport.h"
#ifdef OPENUSM_LINUX_PORT
#include "../../port/linux/winshim.h"
#endif
#include "viewport_gl_vert.h"
#include "viewport_gl_frag.h"

namespace openusm::render {
namespace {

using Clock = std::chrono::steady_clock;

double ms_between(Clock::time_point a, Clock::time_point b) {
    return std::chrono::duration<double,std::milli>(b-a).count();
}

void gl_check(const char* what) {
    const GLenum error = glGetError();
    if (error != GL_NO_ERROR) {
        char buffer[128];
        std::snprintf(buffer,sizeof(buffer),"%s (GL error 0x%x)",what,error);
        throw std::runtime_error(buffer);
    }
}

std::array<float,4> rgba_of(std::uint32_t color) {
    return {static_cast<float>((color>>16)&255u)/255,static_cast<float>((color>>8)&255u)/255,
            static_cast<float>(color&255u)/255,static_cast<float>((color>>24)&255u)/255};
}

// Flags only this file sets, matching vulkan_viewport.cpp.
constexpr std::uint32_t kShadowCaster = 8192u, kFogged = 16384u, kWipe = Flat | Grade;
constexpr std::uint32_t kShadowTarget = 256, kShadowMap = 128;
constexpr unsigned kShadowMaps = 2; // kProjectedShadows

struct Material {
    Matrix camera;
    std::array<float,4> tint;
    std::array<float,4> view_right, view_up;
    std::uint32_t flags = 0;
    float extrusion = 0;
    float light_green = 0, light_blue = 0;
};
// Material mirrors the Vulkan push block; sent as plain uniforms (see shaders/gl/)

// Set 3, matching FrameData in viewport.frag (std140 in the GL twin).
struct FrameData {
    std::array<std::array<float,4>,3*2> shadow_rows{};
    std::array<float,4> shadow_info{}, fog_color{}, fog_range{};
    std::array<std::array<float,4>,4> lod_steps{};
    std::array<std::array<float,4>,512> building_light{};
    std::array<float,4> body_sun{}, body_sun_color{}, body_sky{}, body_ground{};
};
static_assert(sizeof(FrameData) == 16*(6+3+4+512+4));

// Half the size on each side that still can be halved (vulkan_scenery.inl).
format::DdsImage halved(const format::DdsImage& from) {
    format::DdsImage out;
    out.width = std::max(1u,from.width/2);
    out.height = std::max(1u,from.height/2);
    out.row_stride = std::size_t{out.width}*4;
    out.rgba.resize(out.row_stride*out.height);
    const auto src_stride = from.row_stride ? from.row_stride : std::size_t{from.width}*4;
    for (std::uint32_t y = 0; y < out.height; ++y)
        for (std::uint32_t x = 0; x < out.width; ++x) {
            const std::uint32_t x0 = std::min(x*2,from.width-1), x1 = std::min(x*2+1,from.width-1);
            const std::uint32_t y0 = std::min(y*2,from.height-1), y1 = std::min(y*2+1,from.height-1);
            for (std::size_t c = 0; c < 4; ++c) {
                const auto at = [&](std::uint32_t px, std::uint32_t py) {
                    return static_cast<unsigned>(from.rgba[py*src_stride+px*4+c]); };
                out.rgba[(std::size_t{y}*out.width+x)*4+c] =
                    static_cast<std::uint8_t>((at(x0,y0)+at(x1,y0)+at(x0,y1)+at(x1,y1)+2)/4);
            }
        }
    return out;
}

struct Tex {
    GLuint id = 0;
    std::uint32_t w = 0, h = 0;
    bool uploaded = false;
};

struct Target {
    GLuint fbo = 0, tex = 0, depth = 0;
    std::uint32_t w = 0, h = 0;
    void destroy() {
        if (fbo) glDeleteFramebuffers(1,&fbo);
        if (tex) glDeleteTextures(1,&tex);
        if (depth) glDeleteRenderbuffers(1,&depth);
        fbo = tex = depth = 0; w = h = 0;
    }
};

// [perf] Fragment variants (see viewport_gl.frag): each section of main()
// compiles only into its variant. 6 (plain) is the fallback for anything
// not matched earlier; 5 (panel) shares the plain tail with extra early-outs.
enum GlVariant : int { kVarWipe = 0, kVarShadow = 1, kVarOcean = 2, kVarCharacter = 3,
                       kVarBuilding = 4, kVarPanel = 5, kVarPlain = 6, kVarCount = 7 };
int variant_of(std::uint32_t flags) {
    if ((flags & (Flat | Grade)) == (Flat | Grade)) return kVarWipe;
    if (flags & kShadowCaster) return kVarShadow;
    if (flags & Ocean) return kVarOcean;
    if (flags & Character) return kVarCharacter;
    if (flags & BuildingLight) return kVarBuilding;
    if (flags & (Flat | Grade)) return kVarPanel;
    return kVarPlain;
}

GLuint compile_program(int variant = -1) {
    const auto stage = [](GLenum type, const char* source) {
        GLuint shader = glCreateShader(type);
        glShaderSource(shader,1,&source,nullptr);
        glCompileShader(shader);
        GLint ok = 0;
        glGetShaderiv(shader,GL_COMPILE_STATUS,&ok);
        if (!ok) {
            char log[4096];
            glGetShaderInfoLog(shader,sizeof(log),nullptr,log);
            glDeleteShader(shader);
            throw std::runtime_error(std::string("OpenGL shader compile: ")+log);
        }
        return shader;
    };
    GLuint vertex = stage(GL_VERTEX_SHADER,viewport_gl_vert_src);
    std::string frag_source;
    const char* frag_ptr = viewport_gl_frag_src;
    if (variant >= 0) {
        // Inject #define after the #version line (must precede everything).
        const std::string src = viewport_gl_frag_src;
        const std::size_t nl = src.find('\n');
        frag_source = src.substr(0,nl+1) + "#define OPENUSM_VARIANT " + std::to_string(variant) + "\n" + src.substr(nl+1);
        frag_ptr = frag_source.c_str();
    }
    GLuint fragment = stage(GL_FRAGMENT_SHADER,frag_ptr);
    GLuint program = glCreateProgram();
    glAttachShader(program,vertex);
    glAttachShader(program,fragment);
    glLinkProgram(program);
    glDeleteShader(vertex);
    glDeleteShader(fragment);
    GLint ok = 0;
    glGetProgramiv(program,GL_LINK_STATUS,&ok);
    if (!ok) {
        char log[4096];
        glGetProgramInfoLog(program,sizeof(log),nullptr,log);
        glDeleteProgram(program);
        throw std::runtime_error(std::string("OpenGL program link: ")+log);
    }
    return program;
}

// Uploads one tightly packed RGBA level (row_stride may pad). Returns the
// texture name; mipmapped requests a full chain through the driver.
GLuint upload_texture(const format::DdsImage& image, bool mipmapped) {
    if (!image.width || !image.height || image.rgba.empty()) return 0;
    GLuint texture = 0;
    glGenTextures(1,&texture);
    glBindTexture(GL_TEXTURE_2D,texture);
    glPixelStorei(GL_UNPACK_ALIGNMENT,1);
    const std::size_t stride = image.row_stride ? image.row_stride : std::size_t{image.width}*4;
    if (stride == std::size_t{image.width}*4) {
        glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA8,static_cast<GLsizei>(image.width),static_cast<GLsizei>(image.height),0,
                     GL_RGBA,GL_UNSIGNED_BYTE,image.rgba.data());
    } else {
        glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA8,static_cast<GLsizei>(image.width),static_cast<GLsizei>(image.height),0,
                     GL_RGBA,GL_UNSIGNED_BYTE,nullptr);
        for (std::uint32_t y = 0; y < image.height; ++y)
            glTexSubImage2D(GL_TEXTURE_2D,0,0,static_cast<GLint>(y),static_cast<GLsizei>(image.width),1,
                            GL_RGBA,GL_UNSIGNED_BYTE,image.rgba.data()+std::size_t{y}*stride);
    }
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_S,GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_T,GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_LINEAR);
    // [perf] Bilinear within the chosen mip (GL_LINEAR_MIPMAP_NEAREST):
    // trilinear doubles the texel fetches per fragment for a quality step
    // the retail mip chain (box-filtered, no anisotropy) barely shows at
    // gameplay distances, and llvmpipe pays full price for it. Set
    // OPENUSM_GL_TRILINEAR=1 to restore trilinear.
    const bool trilinear = [] {
        const char* v = std::getenv("OPENUSM_GL_TRILINEAR");
        return v && v[0] == '1';
    }();
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,
                    mipmapped ? (trilinear ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR_MIPMAP_NEAREST) : GL_LINEAR);
    if (mipmapped && std::max(image.width,image.height) > 1) glGenerateMipmap(GL_TEXTURE_2D);
    gl_check("OpenGL texture upload");
    return texture;
}

}  // namespace

struct OpenGLViewport::State {
    SDL_Window* window = nullptr;
    SDL_GLContext context = nullptr;
    bool alive = false;

    GLuint program = 0;
    // [perf] One compiled program per fragment variant (see variant_of).
    // programs[i] may be 0 until first use. single_program forces the old
    // one-program behaviour (OPENUSM_GL_SINGLE_PROGRAM=1) for A/B tests.
    std::array<GLuint,kVarCount> programs{};
    bool single_program = false;
    struct Locations {
        GLint camera = -1, tint = -1, view_right = -1, view_up = -1, flags = -1;
        GLint extrusion = -1, light_green = -1, light_blue = -1;
        GLint diffuse = -1, windows = -1, mask = -1, shadow_map = -1;
        GLint halftex_diffuse = -1, halftex_windows = -1, halftex_mask = -1;
    };
    std::array<Locations,kVarCount> locs{};
    Locations loc{};  // locations of the currently bound program (mirrors locs[cur])
    int cur_variant = -1;
    GLuint frame_ubo = 0;
    GLuint scene_vao = 0, scene_vbo = 0, scene_ibo = 0;
    std::size_t vbo_capacity = 0, ibo_bytes = 0;
    std::size_t resident_vertex_count = 0;
    // [perf] Round 11: when a scene commit changes the vertex count,
    // the static prefix [0,resident_static) is still valid GPU data
    // (it was uploaded by set_scene from the prepared geometry or a
    // previous full copy); only the tail past it and the dynamic
    // ranges need uploading. patch_partial is the count of prefix
    // vertices known-resident in the CURRENT buffer generation; it
    // is cleared by ensure_vbo realloc (GPU data gone) and set by
    // set_scene / full copies. prefix is valid only while the scene
    // composition did not shift existing vertices: a district commit
    // recomposes the whole scene, so set_scene clears it unless the
    // new scene's static prefix is byte-identical to what is resident
    // (verified by vertex_count equality in render; see there).
    std::size_t resident_static = 0;
    bool patch_partial = false;

    std::vector<Tex> textures;
    std::vector<std::optional<Viewport::TextureKey>> texture_keys;
    std::map<Viewport::TextureKey,GLuint> texture_cache;
    // [perf] Keyed scene textures deferred by the per-frame upload budget
    // in set_scene; uploaded a few MiB at a time from render(). Unkeyed
    // (mod/GLB) images always upload immediately: their pixels are the
    // snapshot the scene was composed with.
    struct PendingTexture {
        Viewport::TextureKey key;
        // Owns a copy: the caller's SceneImage pixels die with the scene,
        // the queue outlives it (dangling pointer crashed the first run).
        format::DdsImage pixels;
    };
    std::vector<PendingTexture> pending_textures;
    bool paced_uploads = false; // env OPENUSM_GL_PACE_UPLOADS=1
    // [perf] Round 11: becomes true after the first presented gameplay
    // frame. Pacing defers keyed textures past the immediate budget;
    // before presentation (initial load behind the loading screen)
    // everything uploads synchronously, so spawn is never white.
    bool scene_presented = false;

    Tex overlay;
    bool overlay_uploaded = false;
    struct Card {
        Tex image;
        Viewport::CardPose pose{};
        bool uploaded = false;
    };
    std::array<Card,Viewport::kCards> cards;
    std::array<Card,Viewport::kStamps> stamps;
    std::vector<Viewport::Stamp> stamp_places;
    float fade = 0;
    Viewport::Wipe wipe{};

    // Render sizes. `extent` is what the scene draws into; the window may be
    // larger, and the picture is fitted into it with black bars.
    std::uint32_t req_w = 0, req_h = 0;
    std::uint32_t surf_w = 0, surf_h = 0;
    std::uint32_t extent_w = 0, extent_h = 0;
    bool scaled = false;
    unsigned requested_samples = 1, samples = 1, sample_support = 1;
    bool vsync = false;
    Target color_target, msaa_target;   // resolve texture + multisample rbos
    Tex frozen_world;
    bool frozen_valid = false;
    // [perf] Optional per-frame CPU timers for the record phases (set
    // OPENUSM_GL_TIMING=1). Printed once per frame next to the timing
    // fields and accumulated into the viewport's last_timing via the
    // record split below. Default off: one getenv at context creation.
    bool timing_on = false;
    double tm_upload_vbo = 0, tm_shadow = 0, tm_world = 0, tm_present_cpu = 0;
    bool tm_partial_copy = false; // [perf] Round 11: tail+dynamic instead of full recopy
    struct Held {
        std::uint64_t key = 0;
        std::array<float,4> box{};
        Tex image;
        bool uploaded = false;
    };
    std::array<Held,4> held;
    Tex page_copy;
    Target shadow_raster, shadow_map_target;
    bool shadow_map_ready = false;
    Viewport::Timing timing{};
    std::size_t scenery_bytes_total = 0;
    std::set<GLScenery*> live_scenery;
    std::mutex live_scenery_mutex; // [perf] prepare_scenery now runs on pool workers

    // [perf] Direct-to-window rendering: when the frame needs no readback
    // (no capture, no freeze/held/page copies) and no scaling/MSAA resolve,
    // draws go straight to the default framebuffer and present is a bare
    // swap, skipping the intermediate FBO blit.
    bool direct_window = false;
    Target window_target{}; // fbo stays 0: the default framebuffer
    // [perf] Force the pre-optimization path (FBO + present blit) for A/B
    // capture comparisons; set from OPENUSM_GL_NO_DIRECT=1.
    bool no_direct = false;
    // [perf] OPENUSM_GL_NO_SORT=1: submission in frame order (pre-sort A/B).
    bool no_sort = false;
    std::vector<const Draw*> sort_scratch;

    Target& draw_target() {
        if (direct_window) return window_target;
        return samples > 1 ? msaa_target : color_target;
    }

    // [perf] GL state mirrors. Mesa's llvmpipe frontend charges every call;
    // with ~1000 draws/frame the unconditional re-specification of identical
    // state dominated the record phase. Every helper compares against the
    // mirror and emits only changes. invalidate_caches() must run after any
    // GL call outside these helpers that touches the mirrored state
    // (upload paths, shadow-map pass, copies, present).
    struct PassState {
        bool cull = false, depth_test = false, depth_mask = false, color_mask = false, blend = false;
        GLenum cull_face = 0, depth_func = 0, blend_eq = 0;
        GLenum blend_srgb = 0, blend_drgb = 0, blend_sa = 0, blend_da = 0;
        bool operator==(const PassState& o) const {
            return cull == o.cull && depth_test == o.depth_test && depth_mask == o.depth_mask &&
                   color_mask == o.color_mask && blend == o.blend && cull_face == o.cull_face &&
                   depth_func == o.depth_func && blend_eq == o.blend_eq && blend_srgb == o.blend_srgb &&
                   blend_drgb == o.blend_drgb && blend_sa == o.blend_sa && blend_da == o.blend_da;
        }
    };
    PassState pass_state{};
    bool pass_valid = false;
    bool polyoffset = false, polyoffset_valid = false;
    float polyfactor = 0, polyunits = 0;
    std::array<GLuint,4> bound_tex{};
    // Tex entries parallel to bound_tex for units 0..2 (slot 0 metadata);
    // needed to publish half-texel sizes (see bind_texture_unit).
    std::array<std::uint32_t,3> bound_tex_w{}, bound_tex_h{};
    std::array<float,2> cur_halftex_d{}, cur_halftex_w{}, cur_halftex_m{};
    bool tex_valid = false;
    int active_unit = -1;
    GLuint bound_vao = 0;
    bool vao_valid = false;
    GLuint bound_fbo = 0;
    bool fbo_valid = false;
    GLuint current_program = 0;
    bool scissor_on = false;
    bool scissor_valid = false;
    GLint sc_x = 0, sc_y = 0;
    GLsizei sc_w = 0, sc_h = 0;
    std::array<float,4> vp_xywh{};
    bool vp_valid = false;
    // Uniform mirrors (program never changes after init, but shadow pass and
    // uploads write uniforms / bindings behind our back -> invalidate there).
    Matrix uni_camera{};
    std::array<float,4> uni_tint{}, uni_vr{}, uni_vu{};
    std::uint32_t uni_flags = 0;
    float uni_extr = 0, uni_lg = 0, uni_lb = 0;
    bool cam_ok = false, tint_ok = false, vr_ok = false, vu_ok = false, flags_ok = false, floats_ok = false;

    void invalidate_caches() {
        pass_valid = polyoffset_valid = tex_valid = vao_valid = fbo_valid = scissor_valid = vp_valid = false;
        cam_ok = tint_ok = vr_ok = vu_ok = flags_ok = floats_ok = false;
        active_unit = -1;
        // current_program deliberately kept: nothing outside use_program()
        // changes the bound program in this file.
    }
    void use_program(GLuint p) {
        if (p != current_program) {
            glUseProgram(p); current_program = p;
            // Uniform locations are program-specific: the value mirrors
            // describe the previous program. Texture-unit mirrors stay
            // valid (bindings are program-independent).
            cam_ok = tint_ok = vr_ok = vu_ok = flags_ok = floats_ok = false;
            cur_halftex_d = cur_halftex_w = cur_halftex_m = {0,0};
        }
    }
    // [perf] Bind the program for a flags word (lazy-compile variants).
    void use_variant(int variant) {
        if (single_program) { use_program(program); loc = locs[kVarPlain]; cur_variant = kVarPlain; return; }
        if (!programs[variant]) {
            programs[variant] = compile_program(variant);
            locs[variant] = query_locations(programs[variant]);
            apply_sampler_units(programs[variant], locs[variant]);
        }
        // loc must track the requested variant even when the program is
        // already bound (render() binds the plain program directly):
        // locations are program-specific, and stale locations from the
        // shadow variant silently wrote uniforms into the wrong slots.
        if (programs[variant] != current_program) use_program(programs[variant]);
        loc = locs[variant];
        cur_variant = variant;
    }
    static Locations query_locations(GLuint prog) {
        Locations l;
        l.camera = glGetUniformLocation(prog,"u_camera");
        l.tint = glGetUniformLocation(prog,"u_tint");
        l.view_right = glGetUniformLocation(prog,"u_view_right");
        l.view_up = glGetUniformLocation(prog,"u_view_up");
        l.flags = glGetUniformLocation(prog,"u_flags");
        l.extrusion = glGetUniformLocation(prog,"u_extrusion");
        l.light_green = glGetUniformLocation(prog,"u_light_green");
        l.light_blue = glGetUniformLocation(prog,"u_light_blue");
        l.diffuse = glGetUniformLocation(prog,"diffuse");
        l.windows = glGetUniformLocation(prog,"windows");
        l.mask = glGetUniformLocation(prog,"mask");
        l.shadow_map = glGetUniformLocation(prog,"shadow_map");
        l.halftex_diffuse = glGetUniformLocation(prog,"u_halftex_diffuse");
        l.halftex_windows = glGetUniformLocation(prog,"u_halftex_windows");
        l.halftex_mask = glGetUniformLocation(prog,"u_halftex_mask");
        return l;
    }
    void apply_sampler_units(GLuint prog, const Locations& l) {
        const GLuint prev = current_program;
        if (prog != prev) glUseProgram(prog);
        if (l.diffuse >= 0) glUniform1i(l.diffuse,0);
        if (l.windows >= 0) glUniform1i(l.windows,1);
        if (l.mask >= 0) glUniform1i(l.mask,2);
        if (l.shadow_map >= 0) glUniform1i(l.shadow_map,3);
        if (prog != prev) { glUseProgram(prev); current_program = prev; }
    }
    // [perf] Binds a texture to a unit and, for units 0..2, keeps the
    // shader's uniform half-texel sizes in sync with the binding. w/h are
    // the level-0 dimensions of `id` (0 = unknown: keep previous size,
    // which textureSize() would have reported as 0 too).
    void bind_texture_unit(unsigned unit, GLuint id, std::uint32_t w = 0, std::uint32_t h = 0) {
        if (!tex_valid || bound_tex[unit] != id) {
            if (active_unit != static_cast<int>(unit)) {
                glActiveTexture(GL_TEXTURE0+unit);
                active_unit = static_cast<int>(unit);
            }
            glBindTexture(GL_TEXTURE_2D,id);
            bound_tex[unit] = id;
            if (unit < 3) { bound_tex_w[unit] = w; bound_tex_h[unit] = h; }
            tex_valid = true;
            if (unit < 3 && w && h && loc.halftex_diffuse >= 0) {
                const std::array<float,2> half{0.5f/static_cast<float>(w),0.5f/static_cast<float>(h)};
                GLint slot = unit == 0 ? loc.halftex_diffuse : unit == 1 ? loc.halftex_windows : loc.halftex_mask;
                auto& cur = unit == 0 ? cur_halftex_d : unit == 1 ? cur_halftex_w : cur_halftex_m;
                if (cur != half) { glUniform2f(slot,half[0],half[1]); cur = half; }
            }
        }
    }
    void bind_vao(GLuint vao) {
        if (!vao_valid || bound_vao != vao) { glBindVertexArray(vao); bound_vao = vao; vao_valid = true; }
    }
    void bind_draw_fbo(GLuint fbo) {
        if (!fbo_valid || bound_fbo != fbo) { glBindFramebuffer(GL_FRAMEBUFFER,fbo); bound_fbo = fbo; fbo_valid = true; }
    }
    void set_viewport(GLint x, GLint y, GLsizei w, GLsizei h) {
        const std::array<float,4> v{static_cast<float>(x),static_cast<float>(y),static_cast<float>(w),static_cast<float>(h)};
        if (!vp_valid || vp_xywh != v) { glViewport(x,y,w,h); vp_xywh = v; vp_valid = true; }
    }
    void set_scissor_enabled(bool on) {
        if (!scissor_valid || scissor_on != on) {
            if (on) glEnable(GL_SCISSOR_TEST); else glDisable(GL_SCISSOR_TEST);
            scissor_on = on; scissor_valid = true;
        }
    }
    void set_scissor_rect(GLint x, GLint y, GLsizei w, GLsizei h) {
        if (!scissor_valid || sc_x != x || sc_y != y || sc_w != w || sc_h != h) {
            glScissor(x,y,w,h);
            sc_x = x; sc_y = y; sc_w = w; sc_h = h; scissor_valid = true;
        }
    }
    void set_polygon_offset(bool on, float factor, float units) {
        if (!polyoffset_valid || polyoffset != on || (on && (polyfactor != factor || polyunits != units))) {
            if (on) { glEnable(GL_POLYGON_OFFSET_FILL); glPolygonOffset(factor,units); }
            else glDisable(GL_POLYGON_OFFSET_FILL);
            polyoffset = on; polyfactor = factor; polyunits = units; polyoffset_valid = true;
        }
    }
    void set_mat(const Matrix& m) {
        if (!cam_ok || uni_camera != m) { glUniformMatrix4fv(loc.camera,1,GL_FALSE,m.data()); uni_camera = m; cam_ok = true; }
    }
    void set_tint(const std::array<float,4>& v) {
        if (!tint_ok || uni_tint != v) { glUniform4fv(loc.tint,1,v.data()); uni_tint = v; tint_ok = true; }
    }
    void set_view_right(const std::array<float,4>& v) {
        if (!vr_ok || uni_vr != v) { glUniform4fv(loc.view_right,1,v.data()); uni_vr = v; vr_ok = true; }
    }
    void set_view_up(const std::array<float,4>& v) {
        if (!vu_ok || uni_vu != v) { glUniform4fv(loc.view_up,1,v.data()); uni_vu = v; vu_ok = true; }
    }
    void set_flags(std::uint32_t f) {
        if (!flags_ok || uni_flags != f) { glUniform1ui(loc.flags,f); uni_flags = f; flags_ok = true; }
    }
    void set_floats(float e, float g, float b) {
        if (!floats_ok || uni_extr != e || uni_lg != g || uni_lb != b) {
            glUniform1f(loc.extrusion,e);
            glUniform1f(loc.light_green,g);
            glUniform1f(loc.light_blue,b);
            uni_extr = e; uni_lg = g; uni_lb = b; floats_ok = true;
        }
    }

    void init(HWND hwnd);
    ~State();
    void setup_attribs(GLuint vao, GLuint vbo, GLuint ibo);
    void ensure_vbo(std::size_t bytes);
    void make_targets();
    Target make_target(std::uint32_t w, std::uint32_t h, unsigned samples, bool texture);
    Tex make_copy_target();
    void copy_window(Tex& target, bool& uploaded);
    void update_frame_data(const Frame& frame);
    void draw_shadow_map(const Frame& frame);
    void apply_pass(Pass pass);
    GLuint texture_for(std::uint32_t slot, const Draw& item) const;
    void set_scene(const std::vector<std::uint32_t>& indices, const std::vector<Viewport::SceneImage>& images,
                   Viewport::Geometry* prepared = nullptr, std::size_t vertex_count = 0);
    bool render(const Frame& frame, Capture* capture);
    bool resize(std::uint32_t width, std::uint32_t height);
};

struct OpenGLViewport::GLScenery : Scenery {
    explicit GLScenery(State& state) : owner(state) {
        std::lock_guard<std::mutex> lock(owner.live_scenery_mutex);
        owner.live_scenery.insert(this);
    }
    ~GLScenery() override {
        { std::lock_guard<std::mutex> lock(owner.live_scenery_mutex); owner.live_scenery.erase(this); }
        if (!owner.alive) return;
        // The binding mirrors below must not survive GL object deletion:
        // a recycled name would be mirror-skipped as "already bound"
        // while the real binding is the default VAO/texture, making the
        // next district's cover draw nothing (round 16). Erases happen
        // in advance_scenery between frames; invalidate unconditionally.
        owner.invalidate_caches();
        if (vao) glDeleteVertexArrays(1,&vao);
        if (vbo) glDeleteBuffers(1,&vbo);
        if (ibo) glDeleteBuffers(1,&ibo);
        if (!textures.empty()) glDeleteTextures(static_cast<GLsizei>(textures.size()),textures.data());
    }
    GLScenery(const GLScenery&) = delete;
    GLScenery& operator=(const GLScenery&) = delete;
    State& owner;
    std::vector<Vertex> vertices;
    std::vector<std::uint32_t> indices;
    std::vector<format::DdsImage> pictures;      // CPU copies until upload
    // [perf] Mip levels per picture, generated in prepare_scenery on the
    // worker thread (the Vulkan path does the same). upload_scenery then
    // only streams bytes; generating halved() chains here used to stall
    // the render thread for whole districts.
    std::vector<std::vector<format::DdsImage>> levels;
    std::vector<GLuint> textures;                // per picture, after upload
    GLuint vao = 0, vbo = 0, ibo = 0;
    std::size_t bytes = 0;
    bool resident = false;
    bool paced = false;                          // upload in flight (upload_scenery(paced=true))
    std::size_t upload_picture = 0;              // next texture to upload while paced
    std::size_t upload_level = 0;                // next mip level of upload_picture
};

struct OpenGLViewport::Geometry : Viewport::Geometry {
    // Filled on any thread; the OpenGL buffers are built on the render thread
    // by set_scene, so this never touches GL.
    std::vector<Vertex> vertices;
    std::vector<std::uint32_t> indices;
};

void OpenGLViewport::State::setup_attribs(GLuint vao, GLuint vbo, GLuint ibo) {
    glBindVertexArray(vao);
    glBindBuffer(GL_ARRAY_BUFFER,vbo);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER,ibo);
    const GLsizei stride = static_cast<GLsizei>(sizeof(Vertex));
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0,3,GL_FLOAT,GL_FALSE,stride,reinterpret_cast<const void*>(offsetof(Vertex,x)));
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1,4,GL_UNSIGNED_BYTE,GL_TRUE,stride,reinterpret_cast<const void*>(offsetof(Vertex,color)));
    glEnableVertexAttribArray(2);
    glVertexAttribPointer(2,2,GL_FLOAT,GL_FALSE,stride,reinterpret_cast<const void*>(offsetof(Vertex,u)));
    glEnableVertexAttribArray(3);
    glVertexAttribPointer(3,3,GL_FLOAT,GL_FALSE,stride,reinterpret_cast<const void*>(offsetof(Vertex,normal)));
    glBindVertexArray(0);
    invalidate_caches(); // [perf] VAO/buffer bindings changed behind the mirrors
}

// [perf] Round 11 (Errata in FLY-HITCH-NOTES.md): the scene VBO is
// sized to the prepared static prefix in set_scene, but render() needs
// vertex_bytes + effects/overlay/marker/freeze slack on top, so it
// reallocated on the first frame after every district commit, zeroed
// resident_vertex_count, and recopied the whole scene (20-40 MiB)
// through glBufferSubData while the GPU could still be reading the old
// buffer: 10-27 ms stalls, clustered at CITY_STREAM commits. Fix:
// grow-only allocation with headroom (never shrink), and orphan the
// old storage on realloc (glBufferData on a fresh name) instead of
// glDeleteBuffers, which can block until the GPU drains. Queries are
// gated on a lightweight env read so the non-timing path pays nothing.
inline bool gl_orphan_vbo() {
    static const bool on = [] {
        const char* e = std::getenv("OPENUSM_GL_ORPHAN_VBO");
        return e && e[0] == '1';
    }();
    return on;
}

void OpenGLViewport::State::ensure_vbo(std::size_t bytes) {
    if (bytes <= vbo_capacity && scene_vbo) return;
    // Grow-only with headroom: districts come and go, the peak scene is
    // the capacity that matters. 1.25x + slack covers growth for a while
    // and avoids re-allocating on every commit near the boundary.
    const std::size_t want = bytes + bytes/4 + (16u<<20);
    const auto vbo_t0 = Clock::now();
    GLuint old = scene_vbo;
    glGenBuffers(1,&scene_vbo);
    glBindBuffer(GL_ARRAY_BUFFER,scene_vbo);
    glBufferData(GL_ARRAY_BUFFER,static_cast<GLsizeiptr>(std::max<std::size_t>(want,sizeof(Vertex))),nullptr,GL_DYNAMIC_DRAW);
    if (old) glDeleteBuffers(1,&old); // orphan: GPU drains async, no stall
    vbo_capacity = std::max(want,bytes);
    setup_attribs(scene_vao,scene_vbo,scene_ibo);
    resident_vertex_count = 0;
    resident_static = 0; // [perf] new storage: nothing resident any more
    if (gl_orphan_vbo()) {
        std::printf("GL_VBO_REALLOC bytes=%zu capacity=%zu ms=%.3f\n",
                    bytes,vbo_capacity,ms_between(vbo_t0,Clock::now()));
    }
    gl_check("OpenGL vertex buffer");
}

void OpenGLViewport::State::init(HWND hwnd) {
#ifdef OPENUSM_LINUX_PORT
    window = usmp_sdl_window(hwnd);
#else
    (void)hwnd;
#endif
    if (!window) throw std::runtime_error("OpenGL viewport: no SDL window");
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK,SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION,4); // [linux-port] 4.3 core: explicit shader locations need GLSL 4.20+
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION,3);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER,1);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE,24);
    SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE,8);
    if (const char* nd = std::getenv("OPENUSM_GL_NO_DIRECT"); nd && nd[0] == '1') no_direct = true;
    if (const char* ns = std::getenv("OPENUSM_GL_NO_SORT"); ns && ns[0] == '1') no_sort = true;
    if (const char* gt = std::getenv("OPENUSM_GL_TIMING"); gt && gt[0] == '1') timing_on = true;
    if (const char* sp = std::getenv("OPENUSM_GL_SINGLE_PROGRAM"); sp && sp[0] == '1') single_program = true;
    // [perf] Round 11: paced by default. set_scene used to upload every
    // uncached keyed texture synchronously on the render thread, so a
    // district commit stalled for the whole texture set (invisible to
    // GL_TIMING, which starts in render()). Keyed textures now defer
    // past 4 MiB and drain 2 MiB/frame from render(); slots show the
    // white fallback until their texture lands. It measured worse on
    // llvmpipe in round 1 (p95 107 vs 70 ms) because the drain runs
    // inside render() there; on Mesa r600g the synchronous burst is
    // the hitch the user reports. OPENUSM_GL_PACE_UPLOADS=0 restores
    // immediate uploads.
    paced_uploads = true;
    if (const char* pu = std::getenv("OPENUSM_GL_PACE_UPLOADS"); pu && pu[0] == '0') paced_uploads = false;
    context = SDL_GL_CreateContext(window);
    if (!context) {
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK,0);
        context = SDL_GL_CreateContext(window);
    }
    if (!context) throw std::runtime_error(std::string("OpenGL context: ")+SDL_GetError());
    if (SDL_GL_MakeCurrent(window,context) != 0)
        throw std::runtime_error(std::string("OpenGL make current: ")+SDL_GetError());
    alive = true;
    const char* renderer = reinterpret_cast<const char*>(glGetString(GL_RENDERER));
    const char* version = reinterpret_cast<const char*>(glGetString(GL_VERSION));
    std::printf("OPENGL_DEVICE renderer=%s version=%s\n",renderer ? renderer : "?",version ? version : "?");
    GLint max_samples = 0;
    glGetIntegerv(GL_MAX_SAMPLES,&max_samples);
    sample_support = 1;
    for (unsigned level : {2u,4u,8u}) if (static_cast<int>(level) <= max_samples) sample_support |= level;
    program = compile_program(single_program ? -1 : kVarPlain);
    programs[kVarPlain] = program;
    locs[kVarPlain] = query_locations(program);
    loc = locs[kVarPlain];
    cur_variant = kVarPlain;
    glGenBuffers(1,&frame_ubo);
    glBindBuffer(GL_UNIFORM_BUFFER,frame_ubo);
    glBufferData(GL_UNIFORM_BUFFER,sizeof(FrameData),nullptr,GL_DYNAMIC_DRAW);
    glBindBufferBase(GL_UNIFORM_BUFFER,0,frame_ubo);
    glGenVertexArrays(1,&scene_vao);
    glGenBuffers(1,&scene_vbo);
    glGenBuffers(1,&scene_ibo);
    setup_attribs(scene_vao,scene_vbo,scene_ibo);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_GEQUAL);
    glDepthMask(GL_TRUE);
    glDisable(GL_CULL_FACE);
    glFrontFace(GL_CCW);
    glClearDepth(0.0);
    // Slot zero is a white texture (render/frame.h).
    textures.push_back({upload_texture(format::DdsImage{1,1,4,{255,255,255,255}},false),1,1,true});
    glUseProgram(program);
    current_program = program;
    apply_sampler_units(program,locs[kVarPlain]);
    gl_check("OpenGL init");
}

OpenGLViewport::State::~State() {
    alive = false;
    if (!context) return;
    // Scenery GL objects die with their owners; deleting textures without a
    // current context would be undefined, and the process is leaving anyway.
    if (program) glDeleteProgram(program);
    for (GLuint vp : programs) if (vp && vp != program) glDeleteProgram(vp);
    if (frame_ubo) glDeleteBuffers(1,&frame_ubo);
    if (scene_vao) glDeleteVertexArrays(1,&scene_vao);
    if (scene_vbo) glDeleteBuffers(1,&scene_vbo);
    if (scene_ibo) glDeleteBuffers(1,&scene_ibo);
    for (auto& texture : textures) if (texture.id) glDeleteTextures(1,&texture.id);
    for (auto& [key,id] : texture_cache) glDeleteTextures(1,&id);
    if (overlay.id) glDeleteTextures(1,&overlay.id);
    for (auto& card : cards) if (card.image.id) glDeleteTextures(1,&card.image.id);
    for (auto& card : stamps) if (card.image.id) glDeleteTextures(1,&card.image.id);
    if (frozen_world.id) glDeleteTextures(1,&frozen_world.id);
    if (page_copy.id) glDeleteTextures(1,&page_copy.id);
    for (auto& one : held) if (one.image.id) glDeleteTextures(1,&one.image.id);
    color_target.destroy();
    msaa_target.destroy();
    shadow_raster.destroy();
    shadow_map_target.destroy();
    SDL_GL_DeleteContext(context);
}

Target OpenGLViewport::State::make_target(std::uint32_t w, std::uint32_t h,
                                                                 unsigned samples, bool texture) {
    Target target;
    target.w = w; target.h = h;
    glGenFramebuffers(1,&target.fbo);
    glBindFramebuffer(GL_FRAMEBUFFER,target.fbo);
    if (samples > 1) {
        glGenRenderbuffers(1,&target.tex);
        glBindRenderbuffer(GL_RENDERBUFFER,target.tex);
        glRenderbufferStorageMultisample(GL_RENDERBUFFER,static_cast<GLsizei>(samples),GL_RGBA8,
                                         static_cast<GLsizei>(w),static_cast<GLsizei>(h));
        glFramebufferRenderbuffer(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_RENDERBUFFER,target.tex);
    } else if (texture) {
        glGenTextures(1,&target.tex);
        glBindTexture(GL_TEXTURE_2D,target.tex);
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_S,GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_T,GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA8,static_cast<GLsizei>(w),static_cast<GLsizei>(h),0,
                     GL_RGBA,GL_UNSIGNED_BYTE,nullptr);
        glFramebufferTexture2D(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D,target.tex,0);
    }
    glGenRenderbuffers(1,&target.depth);
    glBindRenderbuffer(GL_RENDERBUFFER,target.depth);
    if (samples > 1)
        glRenderbufferStorageMultisample(GL_RENDERBUFFER,static_cast<GLsizei>(samples),GL_DEPTH24_STENCIL8,
                                         static_cast<GLsizei>(w),static_cast<GLsizei>(h));
    else
        glRenderbufferStorage(GL_RENDERBUFFER,GL_DEPTH24_STENCIL8,static_cast<GLsizei>(w),static_cast<GLsizei>(h));
    glFramebufferRenderbuffer(GL_FRAMEBUFFER,GL_DEPTH_STENCIL_ATTACHMENT,GL_RENDERBUFFER,target.depth);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        throw std::runtime_error("OpenGL framebuffer incomplete");
    glBindFramebuffer(GL_FRAMEBUFFER,0);
    gl_check("OpenGL target");
    return target;
}

Tex OpenGLViewport::State::make_copy_target() {
    Tex tex;
    tex.w = extent_w; tex.h = extent_h; tex.uploaded = false;
    glGenTextures(1,&tex.id);
    glBindTexture(GL_TEXTURE_2D,tex.id);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_S,GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_T,GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA8,static_cast<GLsizei>(extent_w),static_cast<GLsizei>(extent_h),0,
                 GL_RGBA,GL_UNSIGNED_BYTE,nullptr);
    return tex;
}

void OpenGLViewport::State::copy_window(Tex& target, bool& uploaded) {
    if (!target.id || target.w != extent_w || target.h != extent_h) {
        if (target.id) glDeleteTextures(1,&target.id);
        target = make_copy_target();
    }
    GLuint target_fbo = 0;
    glGenFramebuffers(1,&target_fbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER,target_fbo);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D,target.id,0);
    // [fix] Read from the resolved colour target, never the (possibly
    // direct) draw target: when the previous frame presented direct,
    // color_target still holds the last non-direct frame and blitting
    // from it would freeze the picture. Callers resolve MSAA first.
    glBindFramebuffer(GL_READ_FRAMEBUFFER,color_target.fbo);
    glBlitFramebuffer(0,0,static_cast<GLint>(extent_w),static_cast<GLint>(extent_h),
                      0,0,static_cast<GLint>(extent_w),static_cast<GLint>(extent_h),GL_COLOR_BUFFER_BIT,GL_NEAREST);
    invalidate_caches(); // [perf] read/draw bindings changed outside the mirrors
    bind_draw_fbo(draw_target().fbo);
    glDeleteFramebuffers(1,&target_fbo);
    uploaded = true;
    gl_check("OpenGL copy window");
}

bool OpenGLViewport::State::resize(std::uint32_t width, std::uint32_t height) {
    if (!width || !height) return false;
    int win_w = 0, win_h = 0;
#if SDL_VERSION_ATLEAST(2, 0, 22)
    SDL_GetWindowSizeInPixels(window,&win_w,&win_h);
#else
    SDL_GetWindowSize(window,&win_w,&win_h); // [linux-port] SDL < 2.0.22 (e.g. Ubuntu 22.04)
#endif
    if (win_w <= 0 || win_h <= 0) return false;
    const std::uint32_t surface_w = static_cast<std::uint32_t>(win_w), surface_h = static_cast<std::uint32_t>(win_h);
    unsigned wanted = 1;
    for (unsigned level : {8u,4u,2u})
        if ((sample_support & level) && level <= requested_samples) { wanted = level; break; }
    const bool same = req_w == width && req_h == height && surf_w == surface_w && surf_h == surface_h &&
                      samples == wanted && color_target.fbo && extent_w && extent_h;
    if (same) return true;
    req_w = width; req_h = height; surf_w = surface_w; surf_h = surface_h;
    scaled = width != surface_w || height != surface_h;
    extent_w = scaled ? width : surface_w;
    extent_h = scaled ? height : surface_h;
    samples = wanted;
    color_target.destroy();
    msaa_target.destroy();
    if (frozen_world.id) glDeleteTextures(1,&frozen_world.id);
    if (page_copy.id) glDeleteTextures(1,&page_copy.id);
    frozen_world = {}; frozen_valid = false;
    page_copy = {};
    for (auto& one : held) { if (one.image.id) glDeleteTextures(1,&one.image.id); one = {}; }
    color_target = make_target(extent_w,extent_h,1,true);
    if (samples > 1) msaa_target = make_target(extent_w,extent_h,samples,false);
    direct_window = false; // [perf] extent/samples changed; re-decided per frame
    invalidate_caches();
    std::printf("OPENGL_SWAPCHAIN width=%u height=%u surface=%ux%u scaled=%d msaa=%u supported=%u vsync=%d\n",
                extent_w,extent_h,surf_w,surf_h,scaled?1:0,samples,sample_support,vsync?1:0);
    return true;
}

void OpenGLViewport::State::set_scene(const std::vector<std::uint32_t>& indices,
                                      const std::vector<Viewport::SceneImage>& images,
                                      Viewport::Geometry* prepared, std::size_t vertex_count) {
    auto* prep = static_cast<const Geometry*>(prepared);
    const bool use_prepared = prep && prep->indices.size() <= indices.size() &&
                              prep->vertices.size() <= vertex_count;
    if (use_prepared) {
        const std::size_t vbytes = prep->vertices.size()*sizeof(Vertex);
        ensure_vbo(vbytes);
        glBindBuffer(GL_ARRAY_BUFFER,scene_vbo);
        if (vbytes) glBufferSubData(GL_ARRAY_BUFFER,0,static_cast<GLsizeiptr>(vbytes),prep->vertices.data());
        // [fix] Round 13: ELEMENT_ARRAY_BUFFER binding is per-VAO state.
        // Bind the scene VAO first, or the IBO attach lands on whatever
        // VAO is current (a scenery VAO from last frame) and that VAO
        // later draws scene indices (and vice versa in upload_scenery).
        bind_vao(scene_vao);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER,scene_ibo);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER,
                     static_cast<GLsizeiptr>(std::max<std::size_t>(indices.size()*sizeof(std::uint32_t),sizeof(std::uint32_t))),
                     nullptr,GL_STATIC_DRAW);
        const std::size_t ibytes = prep->indices.size()*sizeof(std::uint32_t);
        if (ibytes) glBufferSubData(GL_ELEMENT_ARRAY_BUFFER,0,static_cast<GLsizeiptr>(ibytes),prep->indices.data());
        // [fix] The prepared prefix covers only the static scene; the tail
        // (hero/rival/actors appended after it) must come from `indices`
        // like Vulkan does (vulkan_viewport.cpp memcpy past `written`).
        // Leaving it uninitialized zeroed the model indices: the menu
        // backdrop hero vanished as soon as the async scene committed.
        if (indices.size() > prep->indices.size()) {
            const std::size_t tail = (indices.size()-prep->indices.size())*sizeof(std::uint32_t);
            glBufferSubData(GL_ELEMENT_ARRAY_BUFFER,static_cast<GLintptr>(ibytes),
                            static_cast<GLsizeiptr>(tail),indices.data()+prep->indices.size());
        }
        ibo_bytes = indices.size()*sizeof(std::uint32_t);
        setup_attribs(scene_vao,scene_vbo,scene_ibo);
        resident_vertex_count = vertex_count;
        // [perf] Round 11: the prepared prefix is now GPU-resident and
        // is the stable-static prefix render() may keep across
        // append-only growth (see render()). A district commit
        // recomposes the scene, so a non-prepared set_scene clears it.
        resident_static = prep->vertices.size();
    } else {
        // Index buffer first: attribs are rebound onto the new buffer.
        bind_vao(scene_vao); // [fix] per-VAO element binding, see above
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER,scene_ibo);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER,static_cast<GLsizeiptr>(std::max<std::size_t>(indices.size()*sizeof(std::uint32_t),sizeof(std::uint32_t))),
                     indices.data(),GL_STATIC_DRAW);
        ibo_bytes = indices.size()*sizeof(std::uint32_t);
        setup_attribs(scene_vao,scene_vbo,scene_ibo);
        resident_vertex_count = 0;
        resident_static = 0; // [perf] Round 11: no verified prefix resident
    }

    std::set<Viewport::TextureKey> used;
    std::vector<Tex> next;
    std::vector<std::optional<Viewport::TextureKey>> next_keys;
    next.push_back(textures.front());
    next_keys.push_back(std::nullopt);
    next.reserve(images.size()+1);
    next_keys.reserve(images.size()+1);
    // [perf] Paced mode: defer keyed uploads past a 4 MiB immediate budget;
    // render() drains the queue a few MiB per frame (see pending_textures).
    std::size_t immediate_bytes = 0;
    for (const auto& image : images) {
        GLuint id = textures.front().id;
        if (image.pixels && !image.pixels->rgba.empty()) {
            const auto cached = image.key ? texture_cache.find(*image.key) : texture_cache.end();
            if (cached != texture_cache.end()) {
                id = cached->second;
                used.insert(*image.key);
            } else if (paced_uploads && scene_presented && image.key && immediate_bytes >= (4u<<20)) {
                const bool queued = std::any_of(pending_textures.begin(),pending_textures.end(),
                    [&](const PendingTexture& p) { return p.key == *image.key; });
                if (!queued) pending_textures.push_back({*image.key,*image.pixels});
                used.insert(*image.key); // keep the slot, texture arrives later
            } else {
                if (image.key) immediate_bytes += image.pixels->rgba.size();
                id = upload_texture(*image.pixels,true);
                tex_valid = false; active_unit = -1; // [fix] raw bind in upload_texture
                if (image.key) { texture_cache[*image.key] = id; used.insert(*image.key); }
            }
        }
        next.push_back({id,image.pixels ? image.pixels->width : 1,image.pixels ? image.pixels->height : 1,id != textures.front().id});
        next_keys.push_back(image.key);
    }
    // [perf] Keep cached textures across scenes: districts stream in and
    // out as the camera moves, and re-uploading shared building textures
    // every crossing was a hitch source. The cache is bounded below.
    if (texture_cache.size() > 4096) {
        for (auto it = texture_cache.begin(); it != texture_cache.end() && texture_cache.size() > 2048;) {
            if (used.count(it->first)) { ++it; continue; }
            glDeleteTextures(1,&it->second);
            it = texture_cache.erase(it);
        }
    }
    textures = std::move(next);
    texture_keys = std::move(next_keys);
    gl_check("OpenGL set scene");
}

void OpenGLViewport::State::update_frame_data(const Frame& frame) {
    FrameData data;
    const auto count = std::min(frame.projected_shadows.size(),std::size_t{2});
    for (std::size_t i = 0; i < count; ++i) {
        const auto& shadow = frame.projected_shadows[i];
        std::copy(shadow.rows.begin(),shadow.rows.end(),data.shadow_rows.begin()+static_cast<std::ptrdiff_t>(i*3));
        data.shadow_info[1] = shadow.depth;
    }
    data.shadow_info[0] = static_cast<float>(count);
    data.fog_color = rgba_of(frame.fog.colour);
    data.fog_range = {frame.fog.end,1.0f/std::max(frame.fog.end-frame.fog.start,1e-3f),0,0};
    data.lod_steps = frame.lod_steps;
    if (frame.building_light.size() == data.building_light.size())
        std::copy(frame.building_light.begin(),frame.building_light.end(),data.building_light.begin());
    const auto& e = frame.enhanced;
    data.body_sun = {e.sun[0],e.sun[1],e.sun[2],e.exposure};
    data.body_sun_color = {e.sun_color[0],e.sun_color[1],e.sun_color[2],0};
    data.body_sky = {e.sky_color[0],e.sky_color[1],e.sky_color[2],0};
    data.body_ground = {e.ground_color[0],e.ground_color[1],e.ground_color[2],e.night};
    glBindBuffer(GL_UNIFORM_BUFFER,frame_ubo);
    glBufferSubData(GL_UNIFORM_BUFFER,0,sizeof(data),&data);
}

void OpenGLViewport::State::draw_shadow_map(const Frame& frame) {
    const auto count = std::min(frame.projected_shadows.size(),std::size_t{2});
    if (!shadow_map_target.tex) {
        shadow_raster = make_target(kShadowTarget*kShadowMaps,kShadowTarget,1,true);
        shadow_map_target = make_target(kShadowMap*kShadowMaps,kShadowMap,1,true);
        glBindFramebuffer(GL_FRAMEBUFFER,shadow_map_target.fbo);
        const float clear[4] = {0,0,0,0};
        glClearBufferfv(GL_COLOR,0,clear);
        glBindFramebuffer(GL_FRAMEBUFFER,0);
        shadow_map_ready = true;
    }
    if (!count) return;
    // [perf] Routed through the mirrors; raw depth/blend/colour-mask calls
    // below are invalidated at the end of the pass.
    GLuint white = textures.front().id;
    bind_draw_fbo(shadow_raster.fbo);
    set_viewport(0,0,static_cast<GLsizei>(kShadowTarget*kShadowMaps),static_cast<GLsizei>(kShadowTarget));
    const float clear[4] = {0,0,0,0};
    glClearBufferfv(GL_COLOR,0,clear);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glColorMask(GL_TRUE,GL_TRUE,GL_TRUE,GL_TRUE);
    set_scissor_enabled(true);
    use_variant(kVarShadow);
    bind_texture_unit(0,white);
    bind_texture_unit(1,white);
    bind_texture_unit(2,white);
    bind_texture_unit(3,shadow_map_target.tex ? shadow_map_target.tex : white);
    bind_vao(scene_vao);
    constexpr std::uint32_t border = kShadowTarget/kShadowMap;
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto& shadow = frame.projected_shadows[i];
        set_viewport(static_cast<GLint>(i*kShadowTarget),0,static_cast<GLsizei>(kShadowTarget),static_cast<GLsizei>(kShadowTarget));
        // Vulkan scissor counts from the top; the strip is symmetric, so the
        // 2-texel border lands identically from the bottom.
        set_scissor_rect(static_cast<GLint>(i*kShadowTarget+border),static_cast<GLint>(border),
                  static_cast<GLsizei>(kShadowTarget-2*border),static_cast<GLsizei>(kShadowTarget-2*border));
        Material material{};
        for (std::size_t axis = 0; axis < 4; ++axis) {
            material.camera[axis*4] = shadow.rows[0][axis];
            material.camera[axis*4+1] = shadow.rows[1][axis];
            material.camera[axis*4+2] = shadow.rows[2][axis]*0.0005f+(axis == 3 ? 0.5f : 0.0f);
        }
        material.camera[15] = 1;
        material.tint = {0,0,0,shadow.alpha};
        material.flags = kShadowCaster;
        set_mat(material.camera);
        set_tint(material.tint);
        set_view_right(material.view_right);
        set_view_up(material.view_up);
        set_flags(material.flags);
        set_floats(material.extrusion,material.light_green,material.light_blue);
        for (const auto& range : shadow.casters)
            glDrawElements(GL_TRIANGLES,static_cast<GLsizei>(range.count),GL_UNSIGNED_INT,
                           reinterpret_cast<const void*>(range.first*sizeof(std::uint32_t)));
    }
    set_scissor_enabled(false);
    glBindFramebuffer(GL_READ_FRAMEBUFFER,shadow_raster.fbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER,shadow_map_target.fbo);
    glBlitFramebuffer(0,0,static_cast<GLint>(kShadowTarget*kShadowMaps),static_cast<GLint>(kShadowTarget),
                      0,0,static_cast<GLint>(kShadowMap*kShadowMaps),static_cast<GLint>(kShadowMap),
                      GL_COLOR_BUFFER_BIT,GL_LINEAR);
    invalidate_caches(); // read/draw framebuffer bindings changed outside the mirrors
    bind_draw_fbo(draw_target().fbo);
    set_viewport(0,0,static_cast<GLsizei>(extent_w),static_cast<GLsizei>(extent_h));
    shadow_map_ready = true;
    gl_check("OpenGL shadow map");
}

void OpenGLViewport::State::apply_pass(Pass pass) {
    // [perf] Desired state is table-looked-up per pass, then diffed against
    // the mirror: passes repeat heavily (917 draws) and llvmpipe charges
    // every GL call. Semantics identical to the previous unconditional code.
    // Cull, from make_pipeline in vulkan_viewport.cpp.
    PassState want{};
    if (pass == Pass::Character || pass == Pass::CharacterBlend ||
        pass == Pass::OpaqueFront || pass == Pass::OpaqueFrontDecal) {
        want.cull = true; want.cull_face = GL_BACK;
    } else if (pass == Pass::Outline) {
        want.cull = true; want.cull_face = GL_FRONT;
    }
    const bool overlay = pass == Pass::Sky || pass == Pass::SkyOverlay || pass == Pass::Overlay;
    want.depth_test = !overlay;
    want.depth_func = GL_GEQUAL;
    want.depth_mask = pass == Pass::Opaque || pass == Pass::OpaqueDecal ||
        pass == Pass::OpaqueFront || pass == Pass::OpaqueFrontDecal ||
        pass == Pass::Character || pass == Pass::Outline || pass == Pass::DecalHole;
    const bool hole = pass == Pass::DecalHole;
    want.color_mask = !(pass == Pass::DecalMark || hole);
    if (hole) want.depth_func = GL_ALWAYS;
    const bool additive = pass == Pass::Additive || pass == Pass::AdditiveDecal || pass == Pass::Subtractive; // [linux-port] match make_pipeline
    want.blend = additive || pass == Pass::Translucent || pass == Pass::Decal ||
        pass == Pass::SkyOverlay || pass == Pass::Overlay || pass == Pass::CharacterBlend;
    want.blend_eq = pass == Pass::Subtractive ? GL_FUNC_REVERSE_SUBTRACT : GL_FUNC_ADD;
    want.blend_srgb = GL_SRC_ALPHA;
    want.blend_drgb = additive ? GL_ONE : GL_ONE_MINUS_SRC_ALPHA;
    want.blend_sa = GL_SRC_ALPHA;
    want.blend_da = GL_ONE_MINUS_SRC_ALPHA;
    if (pass_valid && pass_state == want) return;
    if (!pass_valid || pass_state.cull != want.cull || pass_state.cull_face != want.cull_face) {
        if (want.cull) { glEnable(GL_CULL_FACE); glCullFace(want.cull_face); }
        else glDisable(GL_CULL_FACE);
    }
    if (!pass_valid || pass_state.depth_test != want.depth_test) {
        if (want.depth_test) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST);
    }
    if (!pass_valid || pass_state.depth_func != want.depth_func) glDepthFunc(want.depth_func);
    if (!pass_valid || pass_state.depth_mask != want.depth_mask)
        glDepthMask(want.depth_mask ? GL_TRUE : GL_FALSE);
    if (!pass_valid || pass_state.color_mask != want.color_mask)
        glColorMask(want.color_mask ? GL_TRUE : GL_FALSE,
                    want.color_mask ? GL_TRUE : GL_FALSE,
                    want.color_mask ? GL_TRUE : GL_FALSE,
                    want.color_mask ? GL_TRUE : GL_FALSE);
    if (!pass_valid || pass_state.blend != want.blend) {
        if (want.blend) glEnable(GL_BLEND); else glDisable(GL_BLEND);
    }
    if (want.blend && (!pass_valid || pass_state.blend_eq != want.blend_eq ||
                       pass_state.blend_srgb != want.blend_srgb || pass_state.blend_drgb != want.blend_drgb ||
                       pass_state.blend_sa != want.blend_sa || pass_state.blend_da != want.blend_da)) {
        glBlendEquation(want.blend_eq);
        glBlendFuncSeparate(want.blend_srgb,want.blend_drgb,want.blend_sa,want.blend_da);
    }
    pass_state = want;
    pass_valid = true;
}

GLuint OpenGLViewport::State::texture_for(std::uint32_t slot, const Draw& item) const {
    if (slot & kSceneryPicture) {
        const std::uint32_t picture = slot & ~kSceneryPicture;
        if (item.scenery && item.scenery <= 0) return textures.front().id;
        return textures.front().id; // scenery handled by the caller binding its VAO textures
    }
    return slot < textures.size() && textures[slot].id ? textures[slot].id : textures.front().id;
}

namespace {
struct Rect { GLint x = 0, y = 0; GLsizei w = 0, h = 0; };
}

namespace {
// A rectangle in Vulkan coordinates (origin top-left), as the assembly in
// vulkan_viewport.cpp computes them. Converted at the GL call.
struct VRect { GLint x = 0, y = 0; GLsizei w = 0, h = 0; };
}  // namespace

bool OpenGLViewport::State::render(const Frame& frame, Capture* capture) {
    const auto started = Clock::now();
    // [perf] Drain deferred keyed textures, ~2 MiB per frame (the Vulkan
    // staging budget). Slots already point at the white fallback until
    // their texture lands; see pending_textures in set_scene.
    if (!pending_textures.empty()) {
        constexpr std::size_t kDrainBudget = 2u<<20;
        std::size_t spent = 0;
        std::size_t done = 0;
        for (const auto& pending : pending_textures) {
            if (texture_cache.count(pending.key)) { ++done; continue; }
            if (pending.pixels.rgba.empty()) { ++done; continue; }
            if (spent && spent + pending.pixels.rgba.size() > kDrainBudget) break;
            texture_cache[pending.key] = upload_texture(pending.pixels,true);
            tex_valid = false; active_unit = -1;
            spent += pending.pixels.rgba.size();
            ++done;
            // Patch live slots that referenced the white fallback.
            for (std::size_t i = 1; i < texture_keys.size(); ++i)
                if (texture_keys[i] && *texture_keys[i] == pending.key) {
                    textures[i].id = texture_cache[pending.key];
                    textures[i].uploaded = textures[i].id != textures.front().id;
                }
        }
        pending_textures.erase(pending_textures.begin(),
                               pending_textures.begin()+static_cast<std::ptrdiff_t>(done));
        if (timing_on && spent)
            std::printf("GL_UPLOAD_DRAIN bytes=%zu left=%zu\\n",spent,pending_textures.size());
    }
    const auto vertex_bytes = frame.vertex_count*sizeof(Vertex);
    const auto overlay_bytes = frame.has_overlay ? sizeof(frame.overlay) : 0;
    const auto marker_bytes = frame.marker.size()*sizeof(Vertex);
    const auto effects_bytes = frame.effects.size()*sizeof(Vertex);
    const bool use_frozen = frame.freeze_world; // GL can always read back its resolve target
    const bool refresh_frozen = use_frozen && !frozen_valid;
    // [perf] Direct-to-window fast path: nothing below reads the colour
    // target back this frame (no capture, no copies) and the extent matches
    // the window unscaled without MSAA, so the intermediate FBO + present
    // blit is pure waste.
    {
        const bool want_direct = !no_direct && !capture && !use_frozen && !refresh_frozen &&
            frame.camera_regions.empty() && frame.page.empty() && frame.insets.empty() &&
            !scaled && samples <= 1 && extent_w == surf_w && extent_h == surf_h;
        if (want_direct != direct_window) {
            direct_window = want_direct;
            invalidate_caches();
        }
    }
    if (refresh_frozen && !frozen_world.id) frozen_world = make_copy_target();
    const auto held_slot = [&](std::uint64_t key) {
        return std::find_if(held.begin(),held.end(),[key](const Held& one) { return one.key == key; });
    };
    for (auto& one : held)
        if (one.key && std::none_of(frame.camera_regions.begin(),frame.camera_regions.end(),
                                    [&](const auto& region) { return region.hold == one.key; })) one.key = 0;
    std::vector<std::size_t> to_hold;
    for (std::size_t i = 0; i < frame.camera_regions.size(); ++i) {
        const auto& region = frame.camera_regions[i];
        if (!region.hold || region.x >= extent_w || region.y >= extent_h || held_slot(region.hold) != held.end()) continue;
        const auto free = held_slot(0);
        if (free == held.end()) break;
        free->key = region.hold;
        free->box = region.box;
        to_hold.push_back(i);
    }
    const bool grade_page = std::any_of(frame.page.begin(),frame.page.end(),[](const PageDraw& piece) { return piece.grade; });
    if (grade_page && !page_copy.id) page_copy = make_copy_target();
    const bool any_held = std::any_of(held.begin(),held.end(),[](const Held& one) { return one.key != 0; });
    const bool any_card = fade > 0 || !stamp_places.empty() ||
        std::any_of(cards.begin(),cards.end(),[](const Card& c) { return c.pose.alpha > 0; });
    const std::array<Vertex,6> fullscreen{{
        {-1,1,0,0xffffffffu,0,0},{1,1,0,0xffffffffu,1,0},{-1,-1,0,0xffffffffu,0,1},
        {1,1,0,0xffffffffu,1,0},{-1,-1,0,0xffffffffu,0,1},{1,-1,0,0xffffffffu,1,1}}};
    // [linux-port] glBlitFramebuffer stores row 0 at the bottom, unlike
    // Vulkan's copy: copied pictures (frozen/held/page) sample V-flipped.
    const std::array<Vertex,6> fullscreen_flipped{{
        {-1,1,0,0xffffffffu,0,1},{1,1,0,0xffffffffu,1,1},{-1,-1,0,0xffffffffu,0,0},
        {1,1,0,0xffffffffu,1,1},{-1,-1,0,0xffffffffu,0,0},{1,-1,0,0xffffffffu,1,0}}};
    const auto world_offset = vertex_bytes+overlay_bytes+marker_bytes+effects_bytes;
    const auto freeze_bytes = (use_frozen || any_held || grade_page || wipe.mode || any_card) ? sizeof(fullscreen) : 0;
    const auto buffer_bytes = std::max(sizeof(Vertex),world_offset+freeze_bytes*2); // [linux-port] flipped quad after the normal one
    // [perf] Round 11: between district commits the scene only grows
    // by appends (actors/props composed after the static prefix) or
    // shrinks when one leaves, and dynamic ranges carry the moving
    // vertices. Uploading the whole vertex array on every count
    // change (the old rule) cost 10-27 ms on the CAICOS logs. Now:
    // full copy only when static preservation is off, the buffer was
    // reallocated (ensure_vbo zeroed resident_static), or the count
    // shrank below the resident prefix (an erase shifted vertices).
    // Otherwise upload the tail past the resident prefix plus the
    // dynamic ranges (overlaps are harmless re-writes), which keeps
    // the stable prefix resident. A district commit recomposes the
    // scene and set_scene clears resident_static, so this never
    // patches across a recomposition.
    const bool need_full = !frame.preserve_static_vertices ||
        frame.vertex_count < resident_static;
    ensure_vbo(buffer_bytes); // realloc zeroes resident_static: need_full recomputed below
    const bool copy_all_vertices = need_full || !resident_static;
    glBindBuffer(GL_ARRAY_BUFFER,scene_vbo);
    tm_partial_copy = !copy_all_vertices;
    std::size_t copied_vertices = 0;
    if (copy_all_vertices && vertex_bytes) {
        glBufferSubData(GL_ARRAY_BUFFER,0,static_cast<GLsizeiptr>(vertex_bytes),frame.vertices);
        copied_vertices = frame.vertex_count;
        resident_static = frame.vertex_count;
    } else {
        if (frame.vertex_count > resident_static && frame.vertices)
            glBufferSubData(GL_ARRAY_BUFFER,static_cast<GLintptr>(resident_static*sizeof(Vertex)),
                            static_cast<GLsizeiptr>((frame.vertex_count-resident_static)*sizeof(Vertex)),
                            frame.vertices+resident_static);
        copied_vertices = frame.vertex_count > resident_static
            ? frame.vertex_count-resident_static : 0;
        for (const auto& range : frame.dynamic_vertices) {
            if (range.first > frame.vertex_count || range.count > frame.vertex_count-range.first)
                throw std::invalid_argument("OpenGL dynamic vertex range exceeds the scene");
            glBufferSubData(GL_ARRAY_BUFFER,static_cast<GLintptr>(range.first*sizeof(Vertex)),
                            static_cast<GLsizeiptr>(range.count*sizeof(Vertex)),frame.vertices+range.first);
            copied_vertices += range.count;
        }
        // The contiguous tail upload above makes [0,count) resident;
        // dynamic ranges only refresh moving vertices inside it.
        resident_static = frame.vertex_count;
    }
    resident_vertex_count = frame.vertex_count;
    GLintptr destination = static_cast<GLintptr>(vertex_bytes);
    if (effects_bytes) glBufferSubData(GL_ARRAY_BUFFER,destination,static_cast<GLsizeiptr>(effects_bytes),frame.effects.data());
    destination += static_cast<GLintptr>(effects_bytes);
    if (overlay_bytes) glBufferSubData(GL_ARRAY_BUFFER,destination,static_cast<GLsizeiptr>(overlay_bytes),frame.overlay.data());
    if (marker_bytes)
        glBufferSubData(GL_ARRAY_BUFFER,destination+static_cast<GLintptr>(overlay_bytes),
                        static_cast<GLsizeiptr>(marker_bytes),frame.marker.data());
    if (freeze_bytes) {
        glBufferSubData(GL_ARRAY_BUFFER,static_cast<GLintptr>(world_offset),sizeof(fullscreen),fullscreen.data());
        glBufferSubData(GL_ARRAY_BUFFER,static_cast<GLintptr>(world_offset)+static_cast<GLintptr>(sizeof(fullscreen)),
                        static_cast<GLsizeiptr>(sizeof(fullscreen_flipped)),fullscreen_flipped.data());
    }
    const auto vbo_done = Clock::now();
    update_frame_data(frame);
    const auto uploaded = Clock::now();
    if (timing_on) tm_upload_vbo = ms_between(started,vbo_done);

    const auto background = rgba_of(frame.background);
    const float depth_zero = 0.0f;
    auto bind_main = [&] {
        bind_draw_fbo(draw_target().fbo);
        set_viewport(0,0,static_cast<GLsizei>(extent_w),static_cast<GLsizei>(extent_h));
        set_scissor_enabled(false);
    };
    // [linux-port] GL clears honour the depth/colour masks: a frame that
    // ends on a translucent/overlay pass leaves depth-mask off, and the
    // next frame's depth clear would silently do nothing (stale depth
    // from last frame, in last frame's camera). Vulkan clear attachments
    // have no such mask. Force both masks on -- and drop the pass mirror
    // so apply_pass re-asserts state -- before every clear.
    const auto clear_masks = [&] {
        glDepthMask(GL_TRUE);
        glColorMask(GL_TRUE,GL_TRUE,GL_TRUE,GL_TRUE);
        pass_valid = false;
    };
    const auto clear_main = [&] {
        clear_masks();
        glClearColor(background[0],background[1],background[2],background[3]);
        glClearBufferfv(GL_DEPTH,0,&depth_zero);
        glClear(GL_COLOR_BUFFER_BIT);
    };
    const auto set_scissor = [&](const VRect& rect) {
        set_scissor_enabled(true);
        set_scissor_rect(rect.x,static_cast<GLint>(extent_h)-rect.y-rect.h,rect.w,rect.h);
    };
    const auto full_scissor = [&] { set_scissor_enabled(false); };
    const auto resolve_msaa = [&] {
        if (samples <= 1) return;
        glBindFramebuffer(GL_READ_FRAMEBUFFER,msaa_target.fbo);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER,color_target.fbo);
        glBlitFramebuffer(0,0,static_cast<GLint>(extent_w),static_cast<GLint>(extent_h),
                          0,0,static_cast<GLint>(extent_w),static_cast<GLint>(extent_h),GL_COLOR_BUFFER_BIT,GL_NEAREST);
        invalidate_caches();
        bind_draw_fbo(draw_target().fbo);
    };
    const auto copy_to = [&](Tex& target, bool& done) {
        resolve_msaa();
        copy_window(target,done);
        bind_main();
    };

    const auto pre_shadow = Clock::now();
    draw_shadow_map(frame);
    const auto shadow_done = Clock::now();
    if (timing_on) tm_shadow = ms_between(pre_shadow,shadow_done);
    bind_main();
    clear_main();
    use_program(program);
    const GLuint white = textures.front().id;
    float ink = frame.ink;
    const auto draw = [&](const Draw& item, const Matrix& matrix, GLuint texture_override = 0, bool copied = false) {
        apply_pass(item.pass);
        use_variant(variant_of(item.flags | (frame.fog.end > 0 && item.pass != Pass::Sky && item.pass != Pass::SkyOverlay && item.pass != Pass::Overlay ? kFogged : 0u)));
        const bool bias_pass = item.pass == Pass::Decal || item.pass == Pass::OpaqueDecal ||
            item.pass == Pass::OpaqueFrontDecal || item.pass == Pass::AdditiveDecal;
        const float retail_offset = item.depth_bias != 0 ? 1e-5f*item.depth_bias : 0.0f;
        if (bias_pass && retail_offset == 0)
            set_polygon_offset(true,8.0f*item.depth_layer,0.1f*item.depth_layer);
        else set_polygon_offset(false,0,0);
        Matrix biased_matrix = matrix;
        if (retail_offset != 0)
            for (std::size_t row = 0; row < 4; ++row) biased_matrix[row*4+2] += retail_offset*matrix[row*4+3];
        Material material{biased_matrix,item.tint,frame.view_right,frame.view_up,item.flags,item.extrusion,
                          item.scroll[0],item.scroll[1]};
        if (frame.fog.end > 0 && item.pass != Pass::Sky && item.pass != Pass::SkyOverlay && item.pass != Pass::Overlay)
            material.flags |= kFogged;
        if (item.flags & Ocean) material.view_right = item.texgen;
        else if (item.flags & (Silhouette | DepthOutline)) material.view_right = {frame.pen[0],frame.pen[1],ink,0};
        else if (item.flags & Character) {
            material.view_right = {item.texgen[0],item.texgen[1],item.texgen[2],0};
            material.view_up = {item.texgen[3],0,0,0};
        }
        if (item.flags & LevelLight) {
            material.view_right[3] = item.light_direction[0];
            material.view_up[3] = item.light_direction[1];
            material.tint[3] = item.light_direction[2];
            material.extrusion = item.light_color[0];
            material.light_green = item.light_color[1];
            material.light_blue = item.light_color[2];
        }
        GLuint diffuse = texture_override;
        std::uint32_t diffuse_w = 0, diffuse_h = 0;
        const GLScenery* scenery = nullptr;
        if (item.scenery) {
            scenery = static_cast<const GLScenery*>(frame.scenery.at(item.scenery-1));
            const std::uint32_t slot = item.diffuse & ~kSceneryPicture;
            if (!diffuse && (item.diffuse & kSceneryPicture) && scenery && slot < scenery->textures.size()) {
                diffuse = scenery->textures[slot] ? scenery->textures[slot] : white;
                if (slot < scenery->pictures.size()) {
                    diffuse_w = scenery->pictures[slot].width;
                    diffuse_h = scenery->pictures[slot].height;
                }
            }
        }
        if (!diffuse) {
            diffuse = texture_for(item.diffuse,item);
            if (item.diffuse < textures.size()) {
                diffuse_w = textures[item.diffuse].w;
                diffuse_h = textures[item.diffuse].h;
            }
        }
        auto slot_size = [&](std::uint32_t slot) -> std::pair<std::uint32_t,std::uint32_t> {
            return slot < textures.size()
                ? std::pair<std::uint32_t,std::uint32_t>{textures[slot].w,textures[slot].h}
                : std::pair<std::uint32_t,std::uint32_t>{0,0};
        };
        const auto [sec_w,sec_h] = slot_size(item.secondary);
        const auto [ter_w,ter_h] = slot_size(item.tertiary);
        bind_texture_unit(0,diffuse,diffuse_w,diffuse_h);
        bind_texture_unit(1,texture_for(item.secondary,item),sec_w,sec_h);
        bind_texture_unit(2,texture_for(item.tertiary,item),ter_w,ter_h);
        bind_texture_unit(3,shadow_map_target.tex ? shadow_map_target.tex : white);
        set_mat(material.camera);
        set_tint(material.tint);
        set_view_right(material.view_right);
        set_view_up(material.view_up);
        set_flags(material.flags);
        set_floats(material.extrusion,material.light_green,material.light_blue);
        bind_vao(scenery && scenery->vao ? scenery->vao : scene_vao);
        // [fix] Round 16: re-specify the element binding for scenery
        // draws instead of trusting VAO state alone. Erase/reload
        // cycles recycle VAO names (see ~GLScenery), and some drivers
        // do not restore a recycled VAO's element buffer on the
        // mirror-short-circuited bind above; an explicit bind after
        // bind_vao is a no-op on correct drivers.
        if (scenery && scenery->vao && item.indexed)
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER,scenery->ibo);
        const GLenum topology = item.pass == Pass::Marker ? GL_LINES : GL_TRIANGLES;
        // Copied pictures (held/frozen/backdrop) sample V-flipped from the
        // flipped quad at world_offset+6. Page pieces are ordinary effects
        // quads though: they must draw at their own first vertex, or every
        // still becomes a fullscreen picture (the gun-panel blow-up).
        const GLint first_vertex = copied && !item.indexed && item.count == 6 && !item.scenery &&
                                   item.first == static_cast<std::uint32_t>(world_offset/sizeof(Vertex))
            ? static_cast<GLint>(world_offset/sizeof(Vertex)) + 6 : static_cast<GLint>(item.first);
        if (item.indexed && !copied)
            glDrawElements(topology,static_cast<GLsizei>(item.count),GL_UNSIGNED_INT,
                           reinterpret_cast<const void*>(std::size_t{item.first}*sizeof(std::uint32_t)));
        else if (item.indexed)
            glDrawElements(topology,static_cast<GLsizei>(item.count),GL_UNSIGNED_INT,
                           reinterpret_cast<const void*>(std::size_t{item.first}*sizeof(std::uint32_t)));
        else
            glDrawArrays(topology,first_vertex,static_cast<GLsizei>(item.count));
    };
    const VRect full{0,0,static_cast<GLsizei>(extent_w),static_cast<GLsizei>(extent_h)};
    // [perf] Submission sorting. Depth-writing opaque draws resolve
    // overlaps by depth test, so their order is free: sort them by
    // (pass, textures, flags, tint) to cut binds/switches, then merge
    // adjacent contiguous ranges sharing full state into one draw call.
    // Blended/ordered segments (translucent, decals, outlines, effects)
    // keep assembly order exactly. Sorts happen only inside contiguous
    // runs of sortable items, so cross-segment order never changes.
    const auto pass_rank = [](Pass p) {
        switch (p) {
            case Pass::Opaque: return 0;
            case Pass::OpaqueFront: return 1;
            case Pass::Character: return 2;
            default: return 3;
        }
    };
    const auto sortable = [&](const Draw& d) {
        return d.pass == Pass::Opaque || d.pass == Pass::OpaqueFront || d.pass == Pass::Character;
    };
    const auto bits = [](float f) { std::uint32_t u; std::memcpy(&u,&f,sizeof u); return u; };
    const auto sort_key_less = [&](const Draw* a, const Draw* b) {
        const auto key = [&](const Draw* d) {
            return std::make_tuple(pass_rank(d->pass),d->scenery,d->diffuse,d->secondary,d->tertiary,d->flags,
                                   bits(d->tint[0]),bits(d->tint[1]),bits(d->tint[2]),bits(d->tint[3]));
        };
        return key(a) < key(b);
    };
    const auto same_state = [&](const Draw& a, const Draw& b) {
        return a.pass == b.pass && a.flags == b.flags && a.diffuse == b.diffuse &&
               a.secondary == b.secondary && a.tertiary == b.tertiary && a.scenery == b.scenery &&
               a.indexed == b.indexed && a.tint == b.tint && a.texgen == b.texgen &&
               a.scroll == b.scroll && a.depth_layer == b.depth_layer && a.depth_bias == b.depth_bias &&
               a.extrusion == b.extrusion && a.light_direction == b.light_direction &&
               a.light_color == b.light_color;
    };
    const auto mergeable = [&](const Draw& a, const Draw& b) {
        return same_state(a,b) && a.first + a.count == b.first;
    };
    // Draw items [begin,end) of `items` (already in submission order):
    // stable-sort each maximal sortable run, merge adjacent equals.
    const auto draw_sorted_runs = [&](std::vector<const Draw*>& items, const auto& emit, const auto& is_sortable,
                                      const auto& emit_ranges) {
        std::size_t i = 0;
        while (i < items.size()) {
            if (no_sort || !is_sortable(*items[i])) { emit(*items[i]); ++i; continue; }
            std::size_t j = i + 1;
            while (j < items.size() && is_sortable(*items[j])) ++j;
            std::stable_sort(items.begin()+static_cast<std::ptrdiff_t>(i),
                             items.begin()+static_cast<std::ptrdiff_t>(j), sort_key_less);
            // Group consecutive equal-state items. Indexed groups submit as
            // one glMultiDrawElements (ranges need not be contiguous);
            // non-indexed groups merge only when contiguous (effects).
            std::size_t k = i;
            while (k < j) {
                std::size_t m = k + 1;
                while (m < j && same_state(*items[k],*items[m])) ++m;
                if (m == k + 1) {
                    emit(*items[k]);
                } else if (items[k]->indexed) {
                    std::vector<std::pair<std::uint32_t,std::uint32_t>> ranges;
                    ranges.reserve(m-k);
                    for (std::size_t q = k; q < m; ++q) ranges.emplace_back(items[q]->first,items[q]->count);
                    emit_ranges(*items[k],ranges);
                } else {
                    Draw merged = *items[k];
                    bool chain = true;
                    for (std::size_t q = k + 1; q < m; ++q) {
                        if (merged.first + merged.count == items[q]->first) merged.count += items[q]->count;
                        else { chain = false; break; }
                    }
                    if (chain) emit(merged);
                    else for (std::size_t q = k; q < m; ++q) emit(*items[q]);
                }
                k = m;
            }
            i = j;
        }
    };
    const auto draw_background = [&](std::size_t region, const Matrix& view) {
        // [linux-port] Background and world share one projection and one
        // depth buffer (the assembly sets background_camera to the world
        // view): the far city depth-tests against the resident city and
        // vice versa. No depth clear separates them -- a clear made every
        // world fragment win over every background fragment, slicing
        // world planes through background structures.
        sort_scratch.clear();
        for (const auto& item : frame.draws)
            if (item.background && item.camera_region == region) sort_scratch.push_back(&item);
        // Translucent far ring first (assembly order, no depth write);
        // opaque runs (LOD + ocean + opaque ring) sorted inside.
        std::vector<const Draw*> head;
        for (const Draw* d : sort_scratch) if (!sortable(*d)) head.push_back(d);
        for (const Draw* d : head) draw(*d,view);
        std::vector<const Draw*> rest;
        for (const Draw* d : sort_scratch) if (sortable(*d)) rest.push_back(d);
        const auto emit_ranges_bg = [&](const Draw& state, const std::vector<std::pair<std::uint32_t,std::uint32_t>>& ranges) {
            Draw setup = state; setup.count = 0;
            draw(setup,view);
            std::vector<GLsizei> counts; std::vector<const void*> offs;
            counts.reserve(ranges.size()); offs.reserve(ranges.size());
            for (const auto& r : ranges) { counts.push_back(static_cast<GLsizei>(r.second)); offs.push_back(reinterpret_cast<const void*>(std::size_t{r.first}*sizeof(std::uint32_t))); }
            glMultiDrawElements(GL_TRIANGLES,counts.data(),GL_UNSIGNED_INT,offs.data(),static_cast<GLsizei>(counts.size()));
        };
        draw_sorted_runs(rest,[&](const Draw& d){ draw(d,view); },sortable,emit_ranges_bg);
    };
    const auto draw_look = [&](Draw item, const CastLook& look, const Matrix& matrix) {
        if (item.pass == Pass::Outline) {
            if (look.flags & CastLook::Ink) draw(item,matrix);
            return;
        }
        if (look.flags & CastLook::Line) {
            auto line = item;
            line.pass = Pass::Outline;
            line.flags = Textured | Character | Flat | DepthOutline;
            line.tint = {look.line[0],look.line[1],look.line[2],1};
            line.extrusion = look.width;
            draw(line,matrix); // no stencil marker pipelines: drawn directly
        }
        if (look.flags & CastLook::Silhouette) {
            item.flags = (item.flags & (Textured | Character | AlphaTest)) | Flat;
            item.tint = {look.fill[0],look.fill[1],look.fill[2],1};
        }
        draw(item,matrix);
    };
    const auto draw_world = [&](const Matrix& camera, const Matrix& sky, std::size_t region, std::uint32_t shows = 0x7f,
                                const std::array<CastLook,5>* looks = nullptr, const Matrix* far_camera = nullptr) {
        const auto& far_view = far_camera ? *far_camera : frame.background_camera;
        // Sky dome first (assembly emits it before the far city), then the
        // background block, then the world in assembly segment order with
        // depth-writing runs sorted/merged ([perf] above). With looks
        // (comic regions) Character draws keep their place: draw_look
        // emits an outline+body pair whose pairing must not split.
        for (const auto& item : frame.draws) {
            if (item.camera_region && item.camera_region != region) continue;
            if (item.background) continue;
            const bool sky_pass = item.pass == Pass::Sky || item.pass == Pass::SkyOverlay;
            if (!sky_pass) continue;
            if (!(shows & 0x40u)) continue;
            draw(item,sky);
        }
        draw_background(region,far_view);
        sort_scratch.clear();
        for (const auto& item : frame.draws) {
            if (item.camera_region && item.camera_region != region) continue;
            if (item.background) continue;
            const bool sky_pass = item.pass == Pass::Sky || item.pass == Pass::SkyOverlay;
            if (sky_pass) continue;
            if (!(shows & (item.cast_list ? 1u << (item.cast_list-1u) : 0x20u))) continue;
            sort_scratch.push_back(&item);
        }
        const auto world_sortable = [&](const Draw& d) {
            return sortable(d) && !(looks && (d.flags & Character));
        };
        const auto emit_ranges_world = [&](const Draw& state, const std::vector<std::pair<std::uint32_t,std::uint32_t>>& ranges) {
            Draw setup = state; setup.count = 0;
            draw(setup,camera);
            std::vector<GLsizei> counts; std::vector<const void*> offs;
            counts.reserve(ranges.size()); offs.reserve(ranges.size());
            for (const auto& r : ranges) { counts.push_back(static_cast<GLsizei>(r.second)); offs.push_back(reinterpret_cast<const void*>(std::size_t{r.first}*sizeof(std::uint32_t))); }
            glMultiDrawElements(GL_TRIANGLES,counts.data(),GL_UNSIGNED_INT,offs.data(),static_cast<GLsizei>(counts.size()));
        };
        draw_sorted_runs(sort_scratch,[&](const Draw& item){
            if (looks && (item.flags & Character))
                if (const auto& look = (*looks)[item.cast_list ? item.cast_list-1u : 0u]; look.flags) {
                    draw_look(item,look,camera);
                    return;
                }
            draw(item,camera);
        },world_sortable,emit_ranges_world);
        // Building shadow volumes need stencil; OpenGL v1 leaves them off.
    };
    const auto draw_insets = [&] {
        for (const auto& inset : frame.insets) {
            const GLint x0 = std::min<GLint>(static_cast<GLint>(inset.border[0]),static_cast<GLint>(extent_w));
            const GLint y0 = std::min<GLint>(static_cast<GLint>(inset.border[1]),static_cast<GLint>(extent_h));
            const VRect border{x0,y0,
                static_cast<GLsizei>(std::min<GLint>(static_cast<GLint>(inset.border[2]),static_cast<GLint>(extent_w)-x0)),
                static_cast<GLsizei>(std::min<GLint>(static_cast<GLint>(inset.border[3]),static_cast<GLint>(extent_h)-y0))};
            const VRect inner{std::min<GLint>(static_cast<GLint>(inset.view.x),static_cast<GLint>(extent_w)),
                              std::min<GLint>(static_cast<GLint>(inset.view.y),static_cast<GLint>(extent_h)),
                              0,0};
            VRect inner_rect = inner;
            inner_rect.w = static_cast<GLsizei>(std::min<GLint>(static_cast<GLint>(inset.view.width),static_cast<GLint>(extent_w)-inner.x));
            inner_rect.h = static_cast<GLsizei>(std::min<GLint>(static_cast<GLint>(inset.view.height),static_cast<GLint>(extent_h)-inner.y));
            if (!inner_rect.w || !inner_rect.h) continue;
            const auto fill = [&](const VRect& rect, std::uint32_t colour) {
                if (!rect.w || !rect.h) return;
                set_scissor(rect);
                clear_masks();
                const auto c = rgba_of(colour);
                glClearColor(c[0],c[1],c[2],c[3]);
                glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
            };
            fill(border,inset.border_colour);
            fill(inner_rect,frame.world_background);
            set_scissor(inner_rect);
            draw_world(inset.view.camera,inset.view.sky,1,inset.view.shows,nullptr,&inset.view.background);
            full_scissor();
            const Matrix identity{1,0,0,0,0,1,0,0,0,0,1,0,0,0,0,1};
            for (const auto& line : inset.lines) draw(line,identity);
        }
    };

    if ((!use_frozen || refresh_frozen) && frame.camera_regions.empty() && frame.page.empty()) {
        draw_world(frame.camera,frame.sky,0);
        draw_insets();
    } else if (!use_frozen || refresh_frozen) {
        const auto clipped = [&](std::uint32_t x, std::uint32_t y, std::uint32_t w, std::uint32_t h) {
            const std::uint32_t cx = std::min(x,extent_w), cy = std::min(y,extent_h);
            return VRect{static_cast<GLint>(cx),static_cast<GLint>(cy),
                         static_cast<GLsizei>(std::min(w,extent_w-cx)),static_cast<GLsizei>(std::min(h,extent_h-cy))};
        };
        std::size_t page_next = 0;
        const auto draw_page = [&](std::size_t before) {
            for (; page_next < frame.page.size() && frame.page[page_next].before <= before; ++page_next) {
                const auto& piece = frame.page[page_next];
                const VRect clip = clipped(piece.clip[0],piece.clip[1],piece.clip[2],piece.clip[3]);
                if (!clip.w || !clip.h) continue;
                const Matrix identity{1,0,0,0,0,1,0,0,0,0,1,0,0,0,0,1};
                if (piece.grade) {
                    copy_to(page_copy,page_copy.uploaded);
                    clear_main();
                    Draw back{static_cast<std::uint32_t>(world_offset/sizeof(Vertex)),6};
                    back.pass = Pass::Overlay;
                    back.flags = Textured | OpaqueAlpha;
                    back.indexed = false;
                    draw(back,identity,page_copy.id,true);
                }
                set_scissor(clip);
                draw(piece.draw,identity,piece.grade ? page_copy.id : 0,true);
                full_scissor();
            }
        };
        for (const auto i : to_hold) {
            const auto& region = frame.camera_regions[i];
            const auto low = [](float v, std::uint32_t limit) {
                return static_cast<std::int32_t>(std::clamp(v,0.0f,static_cast<float>(limit)));
            };
            const GLint fx = low(region.box[0],extent_w), fy = low(region.box[1],extent_h);
            const VRect whole{fx,fy,
                static_cast<GLsizei>(low(region.box[2]+1,extent_w)-fx),
                static_cast<GLsizei>(low(region.box[3]+1,extent_h)-fy)};
            auto& one = *held_slot(region.hold);
            if (!whole.w || !whole.h) { one.key = 0; continue; }
            set_scissor(whole);
            clear_masks();
            if ((region.shows & 0x60u) == 0x60u) {
                const auto c = rgba_of(frame.world_background);
                glClearColor(c[0],c[1],c[2],c[3]);
                glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
            } else {
                glClearColor(0,0,0,0);
                glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
            }
            ink = region.ink;
            draw_world(region.camera,region.sky,i+1,region.shows,&region.looks,&region.background);
            ink = frame.ink;
            full_scissor();
            copy_to(one.image,one.uploaded);
        }
        for (std::size_t i = 0; i < frame.camera_regions.size(); ++i) {
            draw_page(i);
            const auto& region = frame.camera_regions[i];
            if (region.x >= extent_w || region.y >= extent_h) continue;
            const VRect clip = clipped(region.x,region.y,region.width,region.height);
            if (const auto kept = region.hold ? held_slot(region.hold) : held.end(); kept != held.end() && kept->uploaded) {
                Matrix place{1,0,0,0,0,1,0,0,0,0,1,0,0,0,0,1};
                for (const std::size_t axis : {0u,1u}) {
                    const float size = static_cast<float>(axis ? extent_h : extent_w), sign = axis ? -1.0f : 1.0f;
                    const auto ndc = [&](float v) { return sign*(v/size*2-1); };
                    const float scale = (region.box[axis+2]-region.box[axis])/(kept->box[axis+2]-kept->box[axis]);
                    place[axis*5] = scale;
                    place[12+axis] = ndc(region.box[axis])-ndc(kept->box[axis])*scale;
                }
                Draw saved{static_cast<std::uint32_t>(world_offset/sizeof(Vertex)),6};
                saved.pass = Pass::Overlay;
                saved.flags = Textured | ((region.shows & 0x60u) == 0x60u ? OpaqueAlpha : 0u);
                saved.indexed = false;
                set_scissor(clip);
                draw(saved,place,kept->image.id,true);
                full_scissor();
                continue;
            }
            set_scissor(clip);
            clear_masks();
            if ((region.shows & 0x60u) == 0x60u) {
                const auto c = rgba_of(frame.world_background);
                glClearColor(c[0],c[1],c[2],c[3]);
                glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
            } else glClearBufferfv(GL_DEPTH,0,&depth_zero);
            ink = region.ink;
            draw_world(region.camera,region.sky,i+1,region.shows,&region.looks,&region.background);
            ink = frame.ink;
            full_scissor();
        }
        draw_page(frame.camera_regions.size());
    }
    if ((!use_frozen || refresh_frozen) && !frame.marker.empty()) {
        Draw marker{static_cast<std::uint32_t>(frame.vertex_count+frame.effects.size()+
                                              (frame.has_overlay ? frame.overlay.size() : 0)),
                    static_cast<std::uint32_t>(frame.marker.size())};
        marker.pass = Pass::Marker;
        marker.indexed = false;
        draw(marker,frame.camera);
    }
    if (refresh_frozen) {
        copy_to(frozen_world,frozen_world.uploaded);
        clear_main();
        frozen_valid = true;
    }
    const Matrix identity{1,0,0,0,0,1,0,0,0,0,1,0,0,0,0,1};
    if (use_frozen) {
        Draw backdrop{static_cast<std::uint32_t>(world_offset/sizeof(Vertex)),6};
        backdrop.pass = Pass::Overlay;
        backdrop.flags = Textured | OpaqueAlpha;
        backdrop.indexed = false;
        draw(backdrop,identity,frozen_world.id,true);
    }
    if (frame.has_overlay && overlay.id && overlay_uploaded) {
        Draw hud{static_cast<std::uint32_t>(frame.vertex_count+frame.effects.size()),6};
        hud.pass = Pass::Overlay;
        hud.flags = Textured;
        hud.indexed = false;
        draw(hud,identity,overlay.id);
    }
    if (frame.overlay_bars_count) {
        Draw bars{static_cast<std::uint32_t>(frame.vertex_count)+frame.overlay_bars_first,frame.overlay_bars_count};
        bars.pass = Pass::Overlay;
        bars.indexed = false;
        draw(bars,identity);
    }
    if (any_card) {
        Draw quad{static_cast<std::uint32_t>(world_offset/sizeof(Vertex)),6};
        quad.pass = Pass::Overlay;
        quad.indexed = false;
        const auto shade = [&](float amount) {
            if (amount <= 0) return;
            quad.flags = 0;
            quad.tint = {0,0,0,amount};
            draw(quad,identity);
        };
        const auto stamped = std::exchange(stamp_places,{});
        for (const auto& p : stamped) {
            const auto& picture = stamps.at(p.picture);
            if (p.alpha <= 0 || !picture.uploaded || !picture.image.id) continue;
            const float wide = static_cast<float>(extent_w)/static_cast<float>(extent_h);
            const float cosine = std::cos(p.angle), sine = std::sin(p.angle);
            Matrix place = identity;
            place[0] = p.w*cosine;
            place[1] = -p.w*wide*sine;
            place[4] = p.h/wide*sine;
            place[5] = p.h*cosine;
            place[12] = 2*p.x-1;
            place[13] = 1-2*p.y;
            quad.flags = Textured;
            quad.tint = {1,1,1,p.alpha};
            draw(quad,place,picture.image.id);
        }
        for (std::size_t i = 0; i < cards.size(); ++i) {
            if (i == Viewport::kUnderFade) shade(fade);
            const auto& card = cards[i];
            const auto& p = card.pose;
            if (p.alpha <= 0 || !card.uploaded || !card.image.id) continue;
            shade(p.dim*p.alpha);
            Matrix place = identity;
            place[0] = p.w;
            place[5] = p.h;
            place[12] = 2*p.x+p.w-1;
            place[13] = 1-2*p.y-p.h;
            quad.flags = Textured;
            quad.tint = {1,1,1,p.alpha};
            draw(quad,place,card.image.id);
        }
    }
    if (wipe.mode) {
        Draw shadow{static_cast<std::uint32_t>(world_offset/sizeof(Vertex)),6};
        shadow.pass = Pass::Overlay;
        shadow.flags = kWipe;
        shadow.indexed = false;
        shadow.tint = {wipe.amount,static_cast<float>(wipe.mode),wipe.seconds,
                       static_cast<float>(extent_w)/static_cast<float>(extent_h)};
        draw(shadow,identity);
    }
    const auto recorded = Clock::now();
    if (timing_on) tm_world = ms_between(shadow_done,recorded);

    resolve_msaa();
    const std::size_t image_bytes = std::size_t{extent_w}*extent_h*4;
    if (capture) {
        std::vector<std::uint8_t> pixels(image_bytes);
        glBindFramebuffer(GL_READ_FRAMEBUFFER,color_target.fbo);
        glPixelStorei(GL_PACK_ALIGNMENT,1);
        glReadPixels(0,0,static_cast<GLsizei>(extent_w),static_cast<GLsizei>(extent_h),
                     GL_RGBA,GL_UNSIGNED_BYTE,pixels.data());
        capture->width = extent_w;
        capture->height = extent_h;
        capture->bgra.resize(image_bytes);
        const std::size_t row = std::size_t{extent_w}*4;
        for (std::uint32_t y = 0; y < extent_h; ++y) {
            const std::uint8_t* src = pixels.data()+(std::size_t{extent_h-1-y}*row);
            std::uint8_t* dst = capture->bgra.data()+std::size_t{y}*row;
            for (std::uint32_t x = 0; x < extent_w; ++x) {
                dst[x*4+0] = src[x*4+2];
                dst[x*4+1] = src[x*4+1];
                dst[x*4+2] = src[x*4+0];
                dst[x*4+3] = src[x*4+3];
            }
        }
    }
    if (direct_window) {
        // [perf] Already on the default framebuffer: just swap.
        const auto pre_swap = Clock::now();
        SDL_GL_SwapWindow(window);
        if (timing_on) tm_present_cpu = ms_between(pre_swap,Clock::now());
        gl_check("OpenGL present");
        timing.wait = 0;
        timing.upload = ms_between(started,uploaded);
        timing.record = ms_between(uploaded,recorded);
        timing.present = ms_between(recorded,Clock::now());
        timing.draws = frame.draws.size();
    if (!frame.draws.empty()) scene_presented = true; // [perf] Round 11 pacing gate
        timing.vertex_bytes = copied_vertices*sizeof(Vertex);
        if (timing_on)
            std::printf("GL_TIMING vbo_ms=%.3f shadow_ms=%.3f world_ms=%.3f present_cpu_ms=%.3f draws=%zu vtx=%zu part=%d\n",
                        tm_upload_vbo,tm_shadow,tm_world,tm_present_cpu,frame.draws.size(),copied_vertices,tm_partial_copy?1:0);
        return true;
    }
    // Present: fitted into the window with black bars, as the scaled path does.
    glBindFramebuffer(GL_READ_FRAMEBUFFER,color_target.fbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER,0);
    set_viewport(0,0,static_cast<GLint>(surf_w),static_cast<GLint>(surf_h));
    set_scissor_enabled(false);
    glClearColor(0,0,0,1);
    glClear(GL_COLOR_BUFFER_BIT);
    GLint dst_x = 0, dst_y = 0;
    GLsizei dst_w = static_cast<GLsizei>(surf_w), dst_h = static_cast<GLsizei>(surf_h);
    if (scaled) {
        const double scale = std::min(static_cast<double>(surf_w)/static_cast<double>(extent_w),
                                      static_cast<double>(surf_h)/static_cast<double>(extent_h));
        const auto side = [](double v, std::uint32_t limit) {
            return static_cast<GLsizei>(std::clamp(static_cast<std::uint32_t>(v+0.5),1u,limit));
        };
        dst_w = side(static_cast<double>(extent_w)*scale,surf_w);
        dst_h = side(static_cast<double>(extent_h)*scale,surf_h);
        dst_x = static_cast<GLint>((surf_w-static_cast<std::uint32_t>(dst_w))/2);
        dst_y = static_cast<GLint>(surf_h) - static_cast<GLint>((surf_h-static_cast<std::uint32_t>(dst_h))/2) - dst_h;
    }
    glBlitFramebuffer(0,0,static_cast<GLint>(extent_w),static_cast<GLint>(extent_h),
                      dst_x,dst_y,dst_x+dst_w,dst_y+dst_h,GL_COLOR_BUFFER_BIT,GL_LINEAR);
    const auto pre_swap_fb = Clock::now();
    SDL_GL_SwapWindow(window);
    if (timing_on) tm_present_cpu = ms_between(pre_swap_fb,Clock::now());
    gl_check("OpenGL present");
    // [fix] Present bound DRAW=0/READ=color behind the mirror's back.
    // Without this the next non-direct frame whose shadow pass
    // early-outs (no casters: pause/menus) skips the FBO rebind in
    // bind_main, draws land on the backbuffer, and this blit then
    // covers them with the stale colour target: frozen screen.
    fbo_valid = false;

    timing.wait = 0;
    timing.upload = ms_between(started,uploaded);
    timing.record = ms_between(uploaded,recorded);
    timing.present = ms_between(recorded,Clock::now());
    timing.draws = frame.draws.size();
    if (!frame.draws.empty()) scene_presented = true; // [perf] Round 11 pacing gate
    timing.vertex_bytes = copied_vertices*sizeof(Vertex);
    if (timing_on)
        std::printf("GL_TIMING vbo_ms=%.3f shadow_ms=%.3f world_ms=%.3f present_cpu_ms=%.3f draws=%zu vtx=%zu part=%d\n",
                    tm_upload_vbo,tm_shadow,tm_world,tm_present_cpu,frame.draws.size(),copied_vertices,tm_partial_copy?1:0);
    return true;
}

OpenGLViewport::OpenGLViewport(HWND window) : state_(std::make_unique<State>()) { state_->init(window); }
OpenGLViewport::~OpenGLViewport() = default;

std::shared_ptr<Viewport::Geometry> OpenGLViewport::prepare_geometry(
    const std::vector<Vertex>& vertices, const std::vector<std::uint32_t>& indices,
    std::size_t extra_vertices, std::size_t extra_indices) {
    auto result = std::make_shared<Geometry>();
    result->vertices = vertices;
    result->indices = indices;
    if (extra_vertices) result->vertices.reserve(vertices.size()+extra_vertices);
    if (extra_indices) result->indices.reserve(indices.size()+extra_indices);
    return result;
}

bool OpenGLViewport::upload_ahead(const std::vector<Viewport::SceneImage>& textures, std::size_t budget, std::size_t max_images) {
    const auto t0 = Clock::now();
    std::size_t bytes = 0, uploaded = 0;
    for (const auto& image : textures) {
        if (uploaded >= max_images) break; // [linux-port] count bound mirrors Vulkan upload_ahead
        if (!image.key || !image.pixels || image.pixels->rgba.empty()) continue;
        if (state_->texture_cache.count(*image.key)) continue;
        if (bytes && bytes + image.pixels->rgba.size() > budget) break;
        state_->texture_cache[*image.key] = upload_texture(*image.pixels,true);
        bytes += image.pixels->rgba.size();
        ++uploaded;
        state_->tex_valid = false; state_->active_unit = -1; // [fix] raw bind
    }
    if (state_->timing_on && bytes)
        std::printf("GL_UPLOAD_AHEAD bytes=%zu ms=%.3f\n",bytes,ms_between(t0,Clock::now()));
    for (const auto& image : textures)
        if (image.key && image.pixels && !image.pixels->rgba.empty() && !state_->texture_cache.count(*image.key))
            return false;
    return true;
}

void OpenGLViewport::set_scene(const std::vector<std::uint32_t>& indices,
                               const std::vector<Viewport::SceneImage>& textures,
                               Viewport::Geometry* prepared, std::size_t vertex_count) {
    // [perf] Honour the static prefix the worker prepared (same contract
    // as Vulkan): upload its vertices/indices once inside State::set_scene,
    // then per-frame renders only stream dynamic ranges.
    // [perf] Round 11: time the commit itself. It runs on the render
    // thread between frames, so GL_TIMING (which starts in render())
    // never saw it; district-commit hitches that were not vertex
    // copies were invisible in the logs.
    const auto t0 = Clock::now();
    state_->set_scene(indices,textures,prepared,vertex_count);
    if (state_->timing_on)
        std::printf("GL_SET_SCENE ms=%.3f pending=%zu\n",ms_between(t0,Clock::now()),
                    state_->pending_textures.size());
}

std::shared_ptr<Scenery> OpenGLViewport::prepare_scenery(const SceneryModel& model) {
    if (model.vertices.empty() || model.indices.empty()) return nullptr;
    auto mesh = std::make_shared<GLScenery>(*state_);
    mesh->vertices = model.vertices;
    mesh->indices = model.indices;
    mesh->pictures.reserve(model.pictures.size());
    mesh->levels.reserve(model.pictures.size());
    std::size_t bytes = model.vertices.size()*sizeof(Vertex)+model.indices.size()*sizeof(std::uint32_t);
    for (const auto* picture : model.pictures) {
        if (picture) {
            mesh->pictures.push_back(*picture);
            bytes += picture->rgba.size();
            // [perf] Build the mip chain here (worker thread), as the
            // Vulkan prepare does. upload_scenery previously ran halved()
            // for every level on the render thread: tens of ms for large
            // buildings, i.e. the draw-distance hitch.
            std::vector<format::DdsImage> levels;
            if (picture->width && picture->height && !picture->rgba.empty()) {
                if (std::max(picture->width,picture->height) > 32) levels.push_back(halved(*picture));
                else levels.push_back(*picture);
                while (std::max(levels.back().width,levels.back().height) > 1)
                    levels.push_back(halved(levels.back()));
            }
            mesh->levels.push_back(std::move(levels));
        } else {
            mesh->pictures.push_back({});
            mesh->levels.push_back({});
        }
    }
    mesh->bytes = bytes;
    return mesh;
}

void OpenGLViewport::upload_scenery(const std::shared_ptr<Scenery>& item, bool paced) {
    auto* mesh = static_cast<GLScenery*>(item.get());
    if (!mesh || mesh->resident) return;
    State& s = *state_;
    if (!mesh->vao) {
        glGenVertexArrays(1,&mesh->vao);
        glGenBuffers(1,&mesh->vbo);
        glGenBuffers(1,&mesh->ibo);
        // [fix] Round 13: bind the mesh VAO before touching ELEMENT
        // state, or the mesh IBO attaches to the currently bound VAO
        // (the scene VAO): scene draws then read scenery indices, and
        // deleting the mesh later zeroes the scene VAO's element
        // binding (llvmpipe SIGSEGV in the sky draw, measured).
        s.bind_vao(mesh->vao);
        glBindBuffer(GL_ARRAY_BUFFER,mesh->vbo);
        glBufferData(GL_ARRAY_BUFFER,static_cast<GLsizeiptr>(mesh->vertices.size()*sizeof(Vertex)),
                     mesh->vertices.data(),GL_STATIC_DRAW);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER,mesh->ibo);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER,static_cast<GLsizeiptr>(mesh->indices.size()*sizeof(std::uint32_t)),
                     mesh->indices.data(),GL_STATIC_DRAW);
        s.setup_attribs(mesh->vao,mesh->vbo,mesh->ibo);
        mesh->textures.assign(mesh->pictures.size(),0);
        mesh->paced = paced;
        mesh->upload_picture = 0;
        mesh->upload_level = 0;
    }
    // [perf] Paced mode: at most ~2 MiB of texture levels per call (the
    // Vulkan staging budget), finishing a picture's mip chain in one go
    // once started. The caller re-invokes until resident; the district
    // stays a scenery shell meanwhile. Mip generation already happened
    // in prepare_scenery on the worker thread.
    constexpr std::size_t kSceneryBudget = 2u<<20;
    std::size_t spent = 0;
    while (mesh->upload_picture < mesh->levels.size()) {
        auto& chain = mesh->levels[mesh->upload_picture];
        if (mesh->upload_level >= chain.size()) { ++mesh->upload_picture; mesh->upload_level = 0; continue; }
        const auto& image = chain[mesh->upload_level];
        if (mesh->paced && mesh->upload_level == 0 && spent && spent + image.rgba.size() > kSceneryBudget) break;
        if (mesh->upload_level == 0) {
            GLuint texture = 0;
            glGenTextures(1,&texture);
            glBindTexture(GL_TEXTURE_2D,texture);
            glPixelStorei(GL_UNPACK_ALIGNMENT,1);
            mesh->textures[mesh->upload_picture] = texture;
        } else {
            glBindTexture(GL_TEXTURE_2D,mesh->textures[mesh->upload_picture]);
        }
        s.tex_valid = false; s.active_unit = -1; // [fix] raw bind above
        glTexImage2D(GL_TEXTURE_2D,static_cast<GLint>(mesh->upload_level),GL_RGBA8,
                     static_cast<GLsizei>(image.width),static_cast<GLsizei>(image.height),0,
                     GL_RGBA,GL_UNSIGNED_BYTE,image.rgba.data());
        s.scenery_bytes_total += image.rgba.size();
        spent += image.rgba.size();
        ++mesh->upload_level;
        if (mesh->upload_level >= chain.size()) {
            glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_S,GL_REPEAT);
            glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_T,GL_REPEAT);
            glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_LINEAR_MIPMAP_NEAREST); // [perf] see upload_texture
            ++mesh->upload_picture;
            mesh->upload_level = 0;
        }
    }
    mesh->resident = mesh->upload_picture >= mesh->levels.size();
    if (mesh->resident) {
        // CPU copies are dead weight once on the card; without this the
        // fly-through retains every promoted district's pictures forever.
        std::vector<format::DdsImage>().swap(mesh->pictures);
        std::vector<std::vector<format::DdsImage>>().swap(mesh->levels);
    }
    gl_check("OpenGL scenery upload");
}

bool OpenGLViewport::scenery_resident(const Scenery& item) const {
    return static_cast<const GLScenery&>(item).resident;
}

std::uint32_t OpenGLViewport::scenery_texture(const Scenery& item, std::size_t picture) const {
    (void)item;
    return kSceneryPicture|static_cast<std::uint32_t>(picture);
}

std::size_t OpenGLViewport::scenery_bytes(const Scenery& item) const {
    return static_cast<const GLScenery&>(item).bytes;
}

std::size_t OpenGLViewport::scenery_picture_bytes() const { return state_->scenery_bytes_total; }

void OpenGLViewport::set_graphics(unsigned samples, bool vsync) {
    if (samples == state_->requested_samples && vsync == state_->vsync && state_->context) return;
    state_->requested_samples = samples;
    state_->vsync = vsync;
    if (state_->context) {
        SDL_GL_MakeCurrent(state_->window,state_->context);
        SDL_GL_SetSwapInterval(vsync ? 1 : 0);
    }
}

void OpenGLViewport::window_changed() { state_->surf_w = state_->surf_h = 0; }

unsigned OpenGLViewport::supported_samples() const { return state_->sample_support; }
unsigned OpenGLViewport::active_samples() const { return state_->samples; }
bool OpenGLViewport::vsync_active() const { return state_->vsync; }
bool OpenGLViewport::can_disable_vsync() const { return true; }
bool OpenGLViewport::stencil() const { return false; } // v1: no stencil passes (see file header)
bool OpenGLViewport::enhanced_available() const { return false; }
bool OpenGLViewport::rays_available() const { return false; }
bool OpenGLViewport::hdr_available() const { return false; }
void OpenGLViewport::set_hdr(bool) {}

namespace {
void upload_into(Tex& tex, const format::DdsImage& image, bool mipmapped) {
    if (!image.width || !image.height || image.rgba.empty()) return;
    if (!tex.id || tex.w != image.width || tex.h != image.height) {
        if (tex.id) glDeleteTextures(1,&tex.id);
        tex.id = upload_texture(image,mipmapped);
        tex.w = image.width; tex.h = image.height; tex.uploaded = tex.id != 0;
        return;
    }
    glBindTexture(GL_TEXTURE_2D,tex.id);
    glPixelStorei(GL_UNPACK_ALIGNMENT,1);
    const std::size_t stride = image.row_stride ? image.row_stride : std::size_t{image.width}*4;
    if (stride == std::size_t{image.width}*4) {
        glTexSubImage2D(GL_TEXTURE_2D,0,0,0,static_cast<GLsizei>(image.width),static_cast<GLsizei>(image.height),
                        GL_RGBA,GL_UNSIGNED_BYTE,image.rgba.data());
    } else {
        for (std::uint32_t y = 0; y < image.height; ++y)
            glTexSubImage2D(GL_TEXTURE_2D,0,0,static_cast<GLint>(y),static_cast<GLsizei>(image.width),1,
                            GL_RGBA,GL_UNSIGNED_BYTE,image.rgba.data()+std::size_t{y}*stride);
    }
    if (mipmapped && std::max(image.width,image.height) > 1) glGenerateMipmap(GL_TEXTURE_2D);
    tex.uploaded = true;
}
}  // namespace

void OpenGLViewport::set_overlay(const format::DdsImage& image) {
    upload_into(state_->overlay,image,false);
    state_->overlay_uploaded = state_->overlay.id != 0;
    state_->tex_valid = false; state_->active_unit = -1; // [fix] raw bind in upload_into
}

void OpenGLViewport::set_card(std::size_t card, const format::DdsImage& image) {
    auto& target = state_->cards.at(card);
    upload_into(target.image,image,false);
    target.uploaded = target.image.id != 0;
    state_->tex_valid = false; state_->active_unit = -1; // [fix] raw bind in upload_into
}

void OpenGLViewport::set_card_pose(std::size_t card, const CardPose& pose) { state_->cards.at(card).pose = pose; }

void OpenGLViewport::set_stamp(std::size_t picture, const format::DdsImage& image) {
    auto& target = state_->stamps.at(picture);
    upload_into(target.image,image,false);
    target.uploaded = target.image.id != 0;
    state_->tex_valid = false; state_->active_unit = -1; // [fix] raw bind in upload_into
}

void OpenGLViewport::place_stamps(std::vector<Stamp> places) { state_->stamp_places = std::move(places); }
void OpenGLViewport::set_fade(float amount) { state_->fade = amount; }
void OpenGLViewport::set_wipe(const Wipe& wipe) { state_->wipe = wipe; }
void OpenGLViewport::invalidate_frozen_world() { state_->frozen_valid = false; }

bool OpenGLViewport::has_frozen_world(std::uint32_t width, std::uint32_t height) const {
    return state_->frozen_valid && state_->req_w == width && state_->req_h == height;
}

bool OpenGLViewport::render(std::uint32_t width, std::uint32_t height, const Frame& frame, Capture* capture) {
    if (SDL_GL_MakeCurrent(state_->window,state_->context) != 0) return false;
    return state_->resize(width,height) && state_->render(frame,capture);
}

Viewport::Timing OpenGLViewport::last_timing() const { return state_->timing; }

}  // namespace openusm::render

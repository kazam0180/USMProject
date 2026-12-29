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
#include <cstring>
#include <map>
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

GLuint compile_program() {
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
    GLuint fragment = stage(GL_FRAGMENT_SHADER,viewport_gl_frag_src);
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
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,mipmapped ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR);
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
    struct Locations {
        GLint camera = -1, tint = -1, view_right = -1, view_up = -1, flags = -1;
        GLint extrusion = -1, light_green = -1, light_blue = -1;
        GLint diffuse = -1, windows = -1, mask = -1, shadow_map = -1;
    } loc;
    GLuint frame_ubo = 0;
    GLuint scene_vao = 0, scene_vbo = 0, scene_ibo = 0;
    std::size_t vbo_capacity = 0, ibo_bytes = 0;
    std::size_t resident_vertex_count = 0;

    std::vector<Tex> textures;
    std::vector<std::optional<Viewport::TextureKey>> texture_keys;
    std::map<Viewport::TextureKey,GLuint> texture_cache;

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

    Target& draw_target() { return samples > 1 ? msaa_target : color_target; }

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
    void set_scene(const std::vector<std::uint32_t>& indices, const std::vector<Viewport::SceneImage>& images);
    bool render(const Frame& frame, Capture* capture);
    bool resize(std::uint32_t width, std::uint32_t height);
};

struct OpenGLViewport::GLScenery : Scenery {
    explicit GLScenery(State& state) : owner(state) { owner.live_scenery.insert(this); }
    ~GLScenery() override {
        owner.live_scenery.erase(this);
        if (!owner.alive) return;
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
    std::vector<GLuint> textures;                // per picture, after upload
    GLuint vao = 0, vbo = 0, ibo = 0;
    std::size_t bytes = 0;
    bool resident = false;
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
}

void OpenGLViewport::State::ensure_vbo(std::size_t bytes) {
    if (bytes <= vbo_capacity && scene_vbo) return;
    if (scene_vbo) glDeleteBuffers(1,&scene_vbo);
    glGenBuffers(1,&scene_vbo);
    glBindBuffer(GL_ARRAY_BUFFER,scene_vbo);
    glBufferData(GL_ARRAY_BUFFER,static_cast<GLsizeiptr>(std::max<std::size_t>(bytes,sizeof(Vertex))),nullptr,GL_DYNAMIC_DRAW);
    vbo_capacity = bytes;
    setup_attribs(scene_vao,scene_vbo,scene_ibo);
    resident_vertex_count = 0;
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
    program = compile_program();
    loc.camera = glGetUniformLocation(program,"u_camera");
    loc.tint = glGetUniformLocation(program,"u_tint");
    loc.view_right = glGetUniformLocation(program,"u_view_right");
    loc.view_up = glGetUniformLocation(program,"u_view_up");
    loc.flags = glGetUniformLocation(program,"u_flags");
    loc.extrusion = glGetUniformLocation(program,"u_extrusion");
    loc.light_green = glGetUniformLocation(program,"u_light_green");
    loc.light_blue = glGetUniformLocation(program,"u_light_blue");
    loc.diffuse = glGetUniformLocation(program,"diffuse");
    loc.windows = glGetUniformLocation(program,"windows");
    loc.mask = glGetUniformLocation(program,"mask");
    loc.shadow_map = glGetUniformLocation(program,"shadow_map");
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
    glUniform1i(loc.diffuse,0);
    glUniform1i(loc.windows,1);
    glUniform1i(loc.mask,2);
    glUniform1i(loc.shadow_map,3);
    gl_check("OpenGL init");
}

OpenGLViewport::State::~State() {
    alive = false;
    if (!context) return;
    // Scenery GL objects die with their owners; deleting textures without a
    // current context would be undefined, and the process is leaving anyway.
    if (program) glDeleteProgram(program);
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
    glBindFramebuffer(GL_READ_FRAMEBUFFER,color_target.fbo);
    glBlitFramebuffer(0,0,static_cast<GLint>(extent_w),static_cast<GLint>(extent_h),
                      0,0,static_cast<GLint>(extent_w),static_cast<GLint>(extent_h),GL_COLOR_BUFFER_BIT,GL_NEAREST);
    glBindFramebuffer(GL_FRAMEBUFFER,draw_target().fbo);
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
    std::printf("OPENGL_SWAPCHAIN width=%u height=%u surface=%ux%u scaled=%d msaa=%u supported=%u vsync=%d\n",
                extent_w,extent_h,surf_w,surf_h,scaled?1:0,samples,sample_support,vsync?1:0);
    return true;
}

void OpenGLViewport::State::set_scene(const std::vector<std::uint32_t>& indices,
                                      const std::vector<Viewport::SceneImage>& images) {
    // Index buffer first: attribs are rebound onto the new buffer.
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER,scene_ibo);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER,static_cast<GLsizeiptr>(std::max<std::size_t>(indices.size()*sizeof(std::uint32_t),sizeof(std::uint32_t))),
                 indices.data(),GL_STATIC_DRAW);
    ibo_bytes = indices.size()*sizeof(std::uint32_t);
    setup_attribs(scene_vao,scene_vbo,scene_ibo);
    resident_vertex_count = 0;

    std::set<Viewport::TextureKey> used;
    std::vector<Tex> next;
    std::vector<std::optional<Viewport::TextureKey>> next_keys;
    next.push_back(textures.front());
    next_keys.push_back(std::nullopt);
    next.reserve(images.size()+1);
    next_keys.reserve(images.size()+1);
    for (const auto& image : images) {
        GLuint id = textures.front().id;
        if (image.pixels && !image.pixels->rgba.empty()) {
            const auto cached = image.key ? texture_cache.find(*image.key) : texture_cache.end();
            if (cached != texture_cache.end()) {
                id = cached->second;
                used.insert(*image.key);
            } else {
                id = upload_texture(*image.pixels,true);
                if (image.key) { texture_cache[*image.key] = id; used.insert(*image.key); }
            }
        }
        next.push_back({id,image.pixels ? image.pixels->width : 1,image.pixels ? image.pixels->height : 1,id != textures.front().id});
        next_keys.push_back(image.key);
    }
    // Retire cached textures this scene does not use (upload_ahead preloads
    // are re-made if a later scene still needs them).
    for (auto it = texture_cache.begin(); it != texture_cache.end();) {
        if (used.count(it->first)) { ++it; continue; }
        glDeleteTextures(1,&it->second);
        it = texture_cache.erase(it);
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
    GLuint white = textures.front().id;
    glBindFramebuffer(GL_FRAMEBUFFER,shadow_raster.fbo);
    glViewport(0,0,static_cast<GLsizei>(kShadowTarget*kShadowMaps),static_cast<GLsizei>(kShadowTarget));
    const float clear[4] = {0,0,0,0};
    glClearBufferfv(GL_COLOR,0,clear);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glColorMask(GL_TRUE,GL_TRUE,GL_TRUE,GL_TRUE);
    glEnable(GL_SCISSOR_TEST);
    glUseProgram(program);
    glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D,white);
    glActiveTexture(GL_TEXTURE1); glBindTexture(GL_TEXTURE_2D,white);
    glActiveTexture(GL_TEXTURE2); glBindTexture(GL_TEXTURE_2D,white);
    glActiveTexture(GL_TEXTURE3); glBindTexture(GL_TEXTURE_2D,shadow_map_target.tex ? shadow_map_target.tex : white);
    glBindVertexArray(scene_vao);
    constexpr std::uint32_t border = kShadowTarget/kShadowMap;
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto& shadow = frame.projected_shadows[i];
        glViewport(static_cast<GLint>(i*kShadowTarget),0,static_cast<GLsizei>(kShadowTarget),static_cast<GLsizei>(kShadowTarget));
        // Vulkan scissor counts from the top; the strip is symmetric, so the
        // 2-texel border lands identically from the bottom.
        glScissor(static_cast<GLint>(i*kShadowTarget+border),static_cast<GLint>(border),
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
        glUniformMatrix4fv(loc.camera,1,GL_FALSE,material.camera.data());
        glUniform4fv(loc.tint,1,material.tint.data());
        glUniform4fv(loc.view_right,1,material.view_right.data());
        glUniform4fv(loc.view_up,1,material.view_up.data());
        glUniform1ui(loc.flags,material.flags);
        glUniform1f(loc.extrusion,material.extrusion);
        glUniform1f(loc.light_green,material.light_green);
        glUniform1f(loc.light_blue,material.light_blue);
        for (const auto& range : shadow.casters)
            glDrawElements(GL_TRIANGLES,static_cast<GLsizei>(range.count),GL_UNSIGNED_INT,
                           reinterpret_cast<const void*>(range.first*sizeof(std::uint32_t)));
    }
    glDisable(GL_SCISSOR_TEST);
    glBindFramebuffer(GL_READ_FRAMEBUFFER,shadow_raster.fbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER,shadow_map_target.fbo);
    glBlitFramebuffer(0,0,static_cast<GLint>(kShadowTarget*kShadowMaps),static_cast<GLint>(kShadowTarget),
                      0,0,static_cast<GLint>(kShadowMap*kShadowMaps),static_cast<GLint>(kShadowMap),
                      GL_COLOR_BUFFER_BIT,GL_LINEAR);
    glBindFramebuffer(GL_FRAMEBUFFER,draw_target().fbo);
    glViewport(0,0,static_cast<GLsizei>(extent_w),static_cast<GLsizei>(extent_h));
    shadow_map_ready = true;
    gl_check("OpenGL shadow map");
}

void OpenGLViewport::State::apply_pass(Pass pass) {
    // Cull, from make_pipeline in vulkan_viewport.cpp.
    if (pass == Pass::Character || pass == Pass::CharacterBlend ||
        pass == Pass::OpaqueFront || pass == Pass::OpaqueFrontDecal) {
        glEnable(GL_CULL_FACE); glCullFace(GL_BACK);
    } else if (pass == Pass::Outline) {
        glEnable(GL_CULL_FACE); glCullFace(GL_FRONT);
    } else glDisable(GL_CULL_FACE);
    const bool overlay = pass == Pass::Sky || pass == Pass::SkyOverlay || pass == Pass::Overlay;
    if (overlay) glDisable(GL_DEPTH_TEST);
    else { glEnable(GL_DEPTH_TEST); glDepthFunc(GL_GEQUAL); }
    const bool write_depth = pass == Pass::Opaque || pass == Pass::OpaqueDecal ||
        pass == Pass::OpaqueFront || pass == Pass::OpaqueFrontDecal ||
        pass == Pass::Character || pass == Pass::Outline || pass == Pass::DecalHole;
    glDepthMask(write_depth ? GL_TRUE : GL_FALSE);
    const bool hole = pass == Pass::DecalHole;
    if (pass == Pass::DecalMark || hole) { glDepthFunc(hole ? GL_ALWAYS : GL_GEQUAL); glColorMask(GL_FALSE,GL_FALSE,GL_FALSE,GL_FALSE); }
    else glColorMask(GL_TRUE,GL_TRUE,GL_TRUE,GL_TRUE);
    const bool additive = pass == Pass::Additive || pass == Pass::AdditiveDecal || pass == Pass::Subtractive; // [linux-port] match make_pipeline
    const bool blend = additive || pass == Pass::Translucent || pass == Pass::Decal ||
        pass == Pass::SkyOverlay || pass == Pass::Overlay || pass == Pass::CharacterBlend;
    if (blend) {
        glEnable(GL_BLEND);
        glBlendEquation(pass == Pass::Subtractive ? GL_FUNC_REVERSE_SUBTRACT : GL_FUNC_ADD);
        glBlendFuncSeparate(GL_SRC_ALPHA,additive ? GL_ONE : GL_ONE_MINUS_SRC_ALPHA,GL_SRC_ALPHA,GL_ONE_MINUS_SRC_ALPHA);
    } else glDisable(GL_BLEND);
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
    const auto vertex_bytes = frame.vertex_count*sizeof(Vertex);
    const auto overlay_bytes = frame.has_overlay ? sizeof(frame.overlay) : 0;
    const auto marker_bytes = frame.marker.size()*sizeof(Vertex);
    const auto effects_bytes = frame.effects.size()*sizeof(Vertex);
    const bool use_frozen = frame.freeze_world; // GL can always read back its resolve target
    const bool refresh_frozen = use_frozen && !frozen_valid;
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
    const bool copy_all_vertices = !frame.preserve_static_vertices || vbo_capacity < buffer_bytes ||
        resident_vertex_count != frame.vertex_count;
    ensure_vbo(buffer_bytes);
    glBindBuffer(GL_ARRAY_BUFFER,scene_vbo);
    std::size_t copied_vertices = 0;
    if (copy_all_vertices && vertex_bytes) {
        glBufferSubData(GL_ARRAY_BUFFER,0,static_cast<GLsizeiptr>(vertex_bytes),frame.vertices);
        copied_vertices = frame.vertex_count;
    } else {
        for (const auto& range : frame.dynamic_vertices) {
            if (range.first > frame.vertex_count || range.count > frame.vertex_count-range.first)
                throw std::invalid_argument("OpenGL dynamic vertex range exceeds the scene");
            glBufferSubData(GL_ARRAY_BUFFER,static_cast<GLintptr>(range.first*sizeof(Vertex)),
                            static_cast<GLsizeiptr>(range.count*sizeof(Vertex)),frame.vertices+range.first);
            copied_vertices += range.count;
        }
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
    update_frame_data(frame);
    const auto uploaded = Clock::now();

    const auto background = rgba_of(frame.background);
    const float depth_zero = 0.0f;
    auto bind_main = [&] {
        glBindFramebuffer(GL_FRAMEBUFFER,draw_target().fbo);
        glViewport(0,0,static_cast<GLsizei>(extent_w),static_cast<GLsizei>(extent_h));
        glDisable(GL_SCISSOR_TEST);
    };
    const auto clear_main = [&] {
        glClearColor(background[0],background[1],background[2],background[3]);
        glClearBufferfv(GL_DEPTH,0,&depth_zero);
        glClear(GL_COLOR_BUFFER_BIT);
    };
    const auto set_scissor = [&](const VRect& rect) {
        glEnable(GL_SCISSOR_TEST);
        glScissor(rect.x,static_cast<GLint>(extent_h)-rect.y-rect.h,rect.w,rect.h);
    };
    const auto full_scissor = [&] { glDisable(GL_SCISSOR_TEST); };
    const auto resolve_msaa = [&] {
        if (samples <= 1) return;
        glBindFramebuffer(GL_READ_FRAMEBUFFER,msaa_target.fbo);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER,color_target.fbo);
        glBlitFramebuffer(0,0,static_cast<GLint>(extent_w),static_cast<GLint>(extent_h),
                          0,0,static_cast<GLint>(extent_w),static_cast<GLint>(extent_h),GL_COLOR_BUFFER_BIT,GL_NEAREST);
        glBindFramebuffer(GL_FRAMEBUFFER,draw_target().fbo);
    };
    const auto copy_to = [&](Tex& target, bool& done) {
        resolve_msaa();
        copy_window(target,done);
        bind_main();
    };

    draw_shadow_map(frame);
    bind_main();
    clear_main();
    glUseProgram(program);
    const GLuint white = textures.front().id;
    float ink = frame.ink;
    const auto draw = [&](const Draw& item, const Matrix& matrix, GLuint texture_override = 0, bool copied = false) {
        apply_pass(item.pass);
        const bool bias_pass = item.pass == Pass::Decal || item.pass == Pass::OpaqueDecal ||
            item.pass == Pass::OpaqueFrontDecal || item.pass == Pass::AdditiveDecal;
        const float retail_offset = item.depth_bias != 0 ? 1e-5f*item.depth_bias : 0.0f;
        if (bias_pass && retail_offset == 0) {
            glEnable(GL_POLYGON_OFFSET_FILL);
            glPolygonOffset(8.0f*item.depth_layer,0.1f*item.depth_layer);
        } else glDisable(GL_POLYGON_OFFSET_FILL);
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
        const GLScenery* scenery = nullptr;
        if (item.scenery) {
            scenery = static_cast<const GLScenery*>(frame.scenery.at(item.scenery-1));
            const std::uint32_t slot = item.diffuse & ~kSceneryPicture;
            if (!diffuse && (item.diffuse & kSceneryPicture) && scenery && slot < scenery->textures.size())
                diffuse = scenery->textures[slot] ? scenery->textures[slot] : white;
        }
        if (!diffuse) diffuse = texture_for(item.diffuse,item);
        glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D,diffuse);
        glActiveTexture(GL_TEXTURE1); glBindTexture(GL_TEXTURE_2D,texture_for(item.secondary,item));
        glActiveTexture(GL_TEXTURE2); glBindTexture(GL_TEXTURE_2D,texture_for(item.tertiary,item));
        glActiveTexture(GL_TEXTURE3); glBindTexture(GL_TEXTURE_2D,shadow_map_target.tex ? shadow_map_target.tex : white);
        glUniformMatrix4fv(loc.camera,1,GL_FALSE,material.camera.data());
        glUniform4fv(loc.tint,1,material.tint.data());
        glUniform4fv(loc.view_right,1,material.view_right.data());
        glUniform4fv(loc.view_up,1,material.view_up.data());
        glUniform1ui(loc.flags,material.flags);
        glUniform1f(loc.extrusion,material.extrusion);
        glUniform1f(loc.light_green,material.light_green);
        glUniform1f(loc.light_blue,material.light_blue);
        glBindVertexArray(scenery && scenery->vao ? scenery->vao : scene_vao);
        const GLenum topology = item.pass == Pass::Marker ? GL_LINES : GL_TRIANGLES;
        const GLint first_vertex = copied && !item.indexed && item.count == 6 && !item.scenery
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
    const auto draw_background = [&](std::size_t region, const Matrix& view) {
        bool any = false;
        for (const auto& item : frame.draws) {
            if (!item.background || item.camera_region != region) continue;
            draw(item,view);
            any = true;
        }
        if (!any) return;
        set_scissor(full);
        glClearBufferfv(GL_DEPTH,0,&depth_zero);
        full_scissor();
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
        bool background_done = false;
        const auto& far_view = far_camera ? *far_camera : frame.background_camera;
        for (const auto& item : frame.draws) {
            if (item.camera_region && item.camera_region != region) continue;
            if (item.background) continue;
            const bool sky_pass = item.pass == Pass::Sky || item.pass == Pass::SkyOverlay;
            if (!(shows & (sky_pass ? 0x40u : item.cast_list ? 1u << (item.cast_list-1u) : 0x20u))) continue;
            if (!background_done && !sky_pass) {
                draw_background(region,far_view);
                background_done = true;
            }
            if (looks && (item.flags & Character))
                if (const auto& look = (*looks)[item.cast_list ? item.cast_list-1u : 0u]; look.flags) {
                    draw_look(item,look,camera);
                    continue;
                }
            draw(item,sky_pass ? sky : camera);
        }
        if (!background_done) draw_background(region,far_view);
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
                const auto c = rgba_of(colour);
                glClearColor(c[0],c[1],c[2],c[3]);
                glClear(GL_COLOR_BUFFER_BIT);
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
    // Present: fitted into the window with black bars, as the scaled path does.
    glBindFramebuffer(GL_READ_FRAMEBUFFER,color_target.fbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER,0);
    glViewport(0,0,static_cast<GLint>(surf_w),static_cast<GLint>(surf_h));
    glDisable(GL_SCISSOR_TEST);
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
    SDL_GL_SwapWindow(window);
    gl_check("OpenGL present");

    timing.wait = 0;
    timing.upload = ms_between(started,uploaded);
    timing.record = ms_between(uploaded,recorded);
    timing.present = ms_between(recorded,Clock::now());
    timing.draws = frame.draws.size();
    timing.vertex_bytes = copied_vertices*sizeof(Vertex);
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
    std::size_t bytes = 0, uploaded = 0;
    for (const auto& image : textures) {
        if (uploaded >= max_images) break; // [linux-port] count bound mirrors Vulkan upload_ahead
        if (!image.key || !image.pixels || image.pixels->rgba.empty()) continue;
        if (state_->texture_cache.count(*image.key)) continue;
        if (bytes && bytes + image.pixels->rgba.size() > budget) break;
        state_->texture_cache[*image.key] = upload_texture(*image.pixels,true);
        bytes += image.pixels->rgba.size();
        ++uploaded;
    }
    for (const auto& image : textures)
        if (image.key && image.pixels && !image.pixels->rgba.empty() && !state_->texture_cache.count(*image.key))
            return false;
    return true;
}

void OpenGLViewport::set_scene(const std::vector<std::uint32_t>& indices,
                               const std::vector<Viewport::SceneImage>& textures,
                               Viewport::Geometry* prepared, std::size_t vertex_count) {
    (void)prepared; (void)vertex_count; // GL re-uploads frame.vertices each frame
    state_->set_scene(indices,textures);
}

std::shared_ptr<Scenery> OpenGLViewport::prepare_scenery(const SceneryModel& model) {
    if (model.vertices.empty() || model.indices.empty()) return nullptr;
    auto mesh = std::make_shared<GLScenery>(*state_);
    mesh->vertices = model.vertices;
    mesh->indices = model.indices;
    mesh->pictures.reserve(model.pictures.size());
    std::size_t bytes = model.vertices.size()*sizeof(Vertex)+model.indices.size()*sizeof(std::uint32_t);
    for (const auto* picture : model.pictures) {
        if (picture) { mesh->pictures.push_back(*picture); bytes += picture->rgba.size(); }
        else mesh->pictures.push_back({});
    }
    mesh->bytes = bytes;
    return mesh;
}

void OpenGLViewport::upload_scenery(const std::shared_ptr<Scenery>& item, bool paced) {
    (void)paced; // one-shot upload; pacing only bounds hitch, not correctness
    auto* mesh = static_cast<GLScenery*>(item.get());
    if (!mesh || mesh->resident) return;
    State& s = *state_;
    glGenVertexArrays(1,&mesh->vao);
    glGenBuffers(1,&mesh->vbo);
    glGenBuffers(1,&mesh->ibo);
    glBindBuffer(GL_ARRAY_BUFFER,mesh->vbo);
    glBufferData(GL_ARRAY_BUFFER,static_cast<GLsizeiptr>(mesh->vertices.size()*sizeof(Vertex)),
                 mesh->vertices.data(),GL_STATIC_DRAW);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER,mesh->ibo);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER,static_cast<GLsizeiptr>(mesh->indices.size()*sizeof(std::uint32_t)),
                 mesh->indices.data(),GL_STATIC_DRAW);
    s.setup_attribs(mesh->vao,mesh->vbo,mesh->ibo);
    mesh->textures.assign(mesh->pictures.size(),0);
    for (std::size_t i = 0; i < mesh->pictures.size(); ++i) {
        const auto& full = mesh->pictures[i];
        if (!full.width || !full.height || full.rgba.empty()) continue;
        std::vector<format::DdsImage> levels;
        if (std::max(full.width,full.height) > 32) levels.push_back(halved(full));
        else levels.push_back(full);
        while (std::max(levels.back().width,levels.back().height) > 1) levels.push_back(halved(levels.back()));
        GLuint texture = 0;
        glGenTextures(1,&texture);
        glBindTexture(GL_TEXTURE_2D,texture);
        glPixelStorei(GL_UNPACK_ALIGNMENT,1);
        for (std::size_t level = 0; level < levels.size(); ++level) {
            const auto& image = levels[level];
            glTexImage2D(GL_TEXTURE_2D,static_cast<GLint>(level),GL_RGBA8,
                         static_cast<GLsizei>(image.width),static_cast<GLsizei>(image.height),0,
                         GL_RGBA,GL_UNSIGNED_BYTE,image.rgba.data());
            s.scenery_bytes_total += image.rgba.size();
        }
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_S,GL_REPEAT);
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_T,GL_REPEAT);
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_LINEAR_MIPMAP_LINEAR);
        mesh->textures[i] = texture;
    }
    mesh->resident = true;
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
}

void OpenGLViewport::set_card(std::size_t card, const format::DdsImage& image) {
    auto& target = state_->cards.at(card);
    upload_into(target.image,image,false);
    target.uploaded = target.image.id != 0;
}

void OpenGLViewport::set_card_pose(std::size_t card, const CardPose& pose) { state_->cards.at(card).pose = pose; }

void OpenGLViewport::set_stamp(std::size_t picture, const format::DdsImage& image) {
    auto& target = state_->stamps.at(picture);
    upload_into(target.image,image,false);
    target.uploaded = target.image.id != 0;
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

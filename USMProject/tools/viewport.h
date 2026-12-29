#pragma once
// [linux-port] The renderer interface shared by the Vulkan and OpenGL
// viewports: the application builds a render::Frame and hands it to whichever
// backend --renderer selected. Scenery is the opaque distant-district handle
// a Draw refers to (Draw::scenery counts into Frame::scenery); each backend
// defines its own derived type and resolves it in its draw path.

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "format/dds_image.h"
#include "render/frame.h"

namespace openusm::render {

struct Capture {
    std::uint32_t width = 0, height = 0;
    std::vector<std::uint8_t> bgra;
};

// A distant district for the card. The first `solid` indices belong to
// surfaces that throw shadows.
struct SceneryModel {
    std::vector<Vertex> vertices;
    std::vector<std::uint32_t> indices;
    std::size_t solid = 0;
    std::vector<const format::DdsImage*> pictures;
    std::vector<bool> mipmapped;
};

struct Scenery {
    virtual ~Scenery() = default;
};

class Viewport {
public:
    using TextureKey = std::pair<std::wstring,std::size_t>;
    struct SceneImage {
        const format::DdsImage* pixels;
        std::optional<TextureKey> key; // Stable across scene updates for immutable images.
        bool mipmapped=false; // Only textures used exclusively by buildings.
    };
    // U11: the buffers of a scene that is still being composed. Any thread may
    // fill one; it must be released before the viewport.
    struct Geometry {
        virtual ~Geometry() = default;
    };
    virtual ~Viewport() = default;
    virtual std::shared_ptr<Geometry> prepare_geometry(const std::vector<Vertex>& vertices,
                                                       const std::vector<std::uint32_t>& indices,
                                                       std::size_t extra_vertices,
                                                       std::size_t extra_indices) = 0;
    // Uploads keyed images the next scene will use, up to `budget` bytes per
    // call (at least one image). True once every one of them is resident.
    virtual bool upload_ahead(const std::vector<SceneImage>& textures, std::size_t budget, std::size_t max_images = 48) = 0;
    // `prepared` holds the first vertices and indices of a scene of
    // `vertex_count` vertices; the rest are the frame's dynamic vertices.
    virtual void set_scene(const std::vector<std::uint32_t>& indices,
                           const std::vector<SceneImage>& textures,
                           Geometry* prepared = nullptr, std::size_t vertex_count = 0) = 0;
    // Distant districts. Any thread may prepare one. The render thread uploads
    // it in stages; only resident meshes may draw. Release them before the viewport.
    virtual std::shared_ptr<Scenery> prepare_scenery(const SceneryModel& model) = 0;
    virtual void upload_scenery(const std::shared_ptr<Scenery>& item, bool paced) = 0;
    virtual bool scenery_resident(const Scenery& item) const = 0;
    virtual std::uint32_t scenery_texture(const Scenery& item, std::size_t picture) const = 0;
    virtual std::size_t scenery_bytes(const Scenery& item) const = 0;
    virtual std::size_t scenery_picture_bytes() const = 0;
    virtual void set_graphics(unsigned samples, bool vsync) = 0;
    // The window changed. render() draws at the size it is given; when that is
    // not the window's, the picture is fitted into it with black bars.
    virtual void window_changed() = 0;
    virtual unsigned supported_samples() const = 0;
    virtual unsigned active_samples() const = 0;
    virtual bool vsync_active() const = 0;
    virtual bool can_disable_vsync() const = 0;
    virtual bool stencil() const = 0;  // the passes DecalMark and DecalHole need it
    // The remastered picture (Frame::enhanced), and whether it can trace rays.
    virtual bool enhanced_available() const = 0;
    virtual bool rays_available() const = 0;
    // HDR10 output: the screen offers it, and whether to use it.
    virtual bool hdr_available() const = 0;
    virtual void set_hdr(bool on) = 0;
    virtual void set_overlay(const format::DdsImage& image) = 0;
    // Small pictures over the overlay (a tip, a question): painted once, they
    // appear and leave by their pose alone. `x`, `y`, `w`, `h` in shares of the window.
    // The first kUnderFade of them go dark with the picture, the rest do not.
    static constexpr std::size_t kCards = 9, kUnderFade = 6;
    struct CardPose { float x = 0, y = 0, w = 0, h = 0, alpha = 0, dim = 0; };  // dim: how dark everything behind gets
    virtual void set_card(std::size_t card, const format::DdsImage& image) = 0;
    virtual void set_card_pose(std::size_t card, const CardPose& pose) = 0;
    virtual void set_stamp(std::size_t picture, const format::DdsImage& image) = 0;
    static constexpr std::size_t kStamps = 32;
    struct Stamp { std::size_t picture = 0; float x = 0, y = 0, w = 0, h = 0, angle = 0, alpha = 1; };
    virtual void place_stamps(std::vector<Stamp> places) = 0;
    // Black over the picture, the overlay and the first cards.
    virtual void set_fade(float amount) = 0;
    // The black shadow over the whole picture: mode 1 enters from the right,
    // mode 2 leaves to the left, `amount` of the way.
    struct Wipe { int mode = 0; float amount = 0, seconds = 0; };
    virtual void set_wipe(const Wipe& wipe) = 0;
    virtual void invalidate_frozen_world() = 0;
    virtual bool has_frozen_world(std::uint32_t width, std::uint32_t height) const = 0;
    virtual bool render(std::uint32_t width, std::uint32_t height, const Frame& frame, Capture* capture) = 0;
    // CPU milliseconds spent in the phases of the last render() call.
    struct Timing {
        double wait = 0, upload = 0, record = 0, present = 0;
        std::size_t draws = 0, vertex_bytes = 0;
    };
    virtual Timing last_timing() const = 0;
};

}  // namespace openusm::render

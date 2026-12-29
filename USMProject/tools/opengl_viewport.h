#pragma once
// [linux-port] OpenGL twin of VulkanViewport: same Viewport interface, same
// Frame assembly and shaders (tools/shaders/gl/), rendered through Mesa
// r600g instead of the experimental Terakan Vulkan driver.

#include <memory>
#include <vector>
#include <windows.h>

#include "viewport.h"

namespace openusm::render {

class OpenGLViewport : public Viewport {
public:
    explicit OpenGLViewport(HWND window);
    ~OpenGLViewport() override;
    std::shared_ptr<Viewport::Geometry> prepare_geometry(const std::vector<Vertex>& vertices,
                                                         const std::vector<std::uint32_t>& indices,
                                                         std::size_t extra_vertices,
                                                         std::size_t extra_indices) override;
    bool upload_ahead(const std::vector<SceneImage>& textures, std::size_t budget, std::size_t max_images = 48) override;
    void set_scene(const std::vector<std::uint32_t>& indices,
                   const std::vector<SceneImage>& textures,
                   Viewport::Geometry* prepared = nullptr, std::size_t vertex_count = 0) override;
    std::shared_ptr<Scenery> prepare_scenery(const SceneryModel& model) override;
    void upload_scenery(const std::shared_ptr<Scenery>& item, bool paced) override;
    bool scenery_resident(const Scenery& item) const override;
    std::uint32_t scenery_texture(const Scenery& item, std::size_t picture) const override;
    std::size_t scenery_bytes(const Scenery& item) const override;
    std::size_t scenery_picture_bytes() const override;
    void set_graphics(unsigned samples, bool vsync) override;
    void window_changed() override;
    unsigned supported_samples() const override;
    unsigned active_samples() const override;
    bool vsync_active() const override;
    bool can_disable_vsync() const override;
    bool stencil() const override;
    bool enhanced_available() const override;
    bool rays_available() const override;
    bool hdr_available() const override;
    void set_hdr(bool on) override;
    void set_overlay(const format::DdsImage& image) override;
    void set_card(std::size_t card, const format::DdsImage& image) override;
    void set_card_pose(std::size_t card, const CardPose& pose) override;
    void set_stamp(std::size_t picture, const format::DdsImage& image) override;
    void place_stamps(std::vector<Stamp> places) override;
    void set_fade(float amount) override;
    void set_wipe(const Wipe& wipe) override;
    void invalidate_frozen_world() override;
    bool has_frozen_world(std::uint32_t width, std::uint32_t height) const override;
    bool render(std::uint32_t width, std::uint32_t height, const Frame& frame, Capture* capture) override;
    Timing last_timing() const override;

    struct Geometry;

private:
    struct State;
    struct GLScenery;
    friend struct GLScenery;
    std::unique_ptr<State> state_;
};

}  // namespace openusm::render

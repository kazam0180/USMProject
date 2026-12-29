#pragma once

#include <memory>
#include <optional>
#include <vector>
#include <windows.h>

#include "viewport.h" // [linux-port] shared with the OpenGL backend

namespace openusm::render {

struct VulkanScenery; // [linux-port] defined in vulkan_scenery.inl (namespace scope, as Scenery was)

class VulkanViewport : public Viewport {
public:
    // Launcher probe. Enumerates display-capable adapters without creating a window.
    static void list_gpus();
    struct AdapterInfo {
        std::uint32_t vendor = 0, device = 0, driver = 0;
        const char* type = "unknown";
        unsigned count = 0;
        bool fallback = false;
    };
    explicit VulkanViewport(HWND window, bool enhanced = true, bool safe = false);
    ~VulkanViewport() override;
    std::shared_ptr<Viewport::Geometry> prepare_geometry(const std::vector<Vertex>& vertices,
                                                         const std::vector<std::uint32_t>& indices,
                                                         std::size_t extra_vertices,
                                                         std::size_t extra_indices) override;
    AdapterInfo adapter_info() const;
    std::optional<std::array<unsigned char,16>> nvidia_uuid() const;
    void release_game_scene();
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
    bool prepare_surface(std::uint32_t width, std::uint32_t height);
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

    // The buffers of a scene that is still being composed (U11). Filling one
    // is any thread's work; releasing it waits for no frame.
    struct Geometry;

private:
    struct State;
    friend struct VulkanScenery;
    friend struct SceneryTexture;
    friend struct SceneryStaging;
    std::unique_ptr<State> state_;
};

}  // namespace openusm::render

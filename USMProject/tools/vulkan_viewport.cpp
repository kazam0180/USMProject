#if defined(__MINGW32__) && !defined(_WIN32_WINNT)
#define _WIN32_WINNT 0x0601
#endif
#define NOMINMAX
#ifdef OPENUSM_LINUX_PORT
#include <SDL.h> // [linux-port] surface via SDL (xcb/wayland chosen by SDL)
#include <SDL_vulkan.h>
#include "../../port/linux/winshim.h"
#else
#define VK_USE_PLATFORM_WIN32_KHR
#endif
#include <chrono>
#include <volk.h>

#include "vulkan_viewport.h"
#include "vulkan_devices.h"
#include "session_report.h"
#include "render_stages.h" // gated experiments
#include "cost_span.h"

#include <map>
#include <set>
#include "viewport_frag.h"
#include "viewport_vert.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <utility>

namespace openusm::render {
namespace {

void check(VkResult result, const char* operation) {
    if (result != VK_SUCCESS) usm_report::line("Vulkan failure: %s result=%d",operation,static_cast<int>(result));
    if (result != VK_SUCCESS)
        throw std::runtime_error(std::string(operation)+" (VkResult "+std::to_string(result)+")");
}

// The Windows Vulkan loader reads these process variables when it builds the
// instance layer chain. Restore the caller's settings even if creation fails.
class ScopedLayerSetting {
public:
    ScopedLayerSetting(const wchar_t* key, const wchar_t* value, bool append = false) : key_(key) {
        const DWORD size = GetEnvironmentVariableW(key_,nullptr,0);
        present_ = size != 0 || GetLastError() != ERROR_ENVVAR_NOT_FOUND;
        if (size) {
            previous_.resize(size);
            const auto length = GetEnvironmentVariableW(key_,previous_.data(),size);
            if (length != size - 1) throw std::runtime_error("Vulkan layer settings changed during startup");
            previous_.resize(length);
        }
        const std::wstring next = append && !previous_.empty() ? previous_ + L"," + value : value;
        if (!SetEnvironmentVariableW(key_,next.c_str()))
            throw std::runtime_error("Could not set temporary Vulkan layer filter");
    }
    ScopedLayerSetting(const ScopedLayerSetting&) = delete;
    ScopedLayerSetting& operator=(const ScopedLayerSetting&) = delete;
    ~ScopedLayerSetting() {
        if (!SetEnvironmentVariableW(key_,present_ ? previous_.c_str() : nullptr))
            std::fprintf(stderr,"USMProject: Could not restore Vulkan layer settings\n");
    }
private:
    const wchar_t* key_;
    bool present_;
    std::wstring previous_;
};

template<class T>
T info(VkStructureType type) {
    T result{};
    result.sType = type;
    return result;
}

struct Buffer {
    VkBuffer handle{};
    VkDeviceMemory memory{};
    VkDeviceSize size{};
    void* mapped = nullptr;
};

constexpr std::size_t kNoTexturePage = static_cast<std::size_t>(-1);
constexpr VkDeviceSize kTexturePageBytes = 8u*1024u*1024u;

struct Image {
    VkImage handle{};
    VkDeviceMemory memory{};
    VkImageView view{};
    VkDescriptorSet descriptor{};
    bool uploaded = false;
    std::size_t page = kNoTexturePage;
    VkDeviceSize page_offset{};
    unsigned mods_levels=1; // MODS: defaults to retail
    VkDeviceSize bytes{};   // of a distant texture (vulkan_scenery.inl)
};
constexpr std::uint32_t kSceneryTextures = 4096;
struct SceneryLock {  // this toolchain has no std::mutex
    SceneryLock() { InitializeCriticalSection(&section); }
    ~SceneryLock() { DeleteCriticalSection(&section); }
    SceneryLock(const SceneryLock&) = delete;
    SceneryLock& operator=(const SceneryLock&) = delete;
    CRITICAL_SECTION section;
};
struct SceneryGuard {
    explicit SceneryGuard(SceneryLock& of) : lock(of) { EnterCriticalSection(&lock.section); }
    ~SceneryGuard() { LeaveCriticalSection(&lock.section); }
    SceneryGuard(const SceneryGuard&) = delete;
    SceneryGuard& operator=(const SceneryGuard&) = delete;
    SceneryLock& lock;
};
struct RetiredScenery {
    Buffer first, second;
    Image image;
    std::uint32_t slot = 0;
    VkAccelerationStructureKHR accel{};
};

struct TexturePage {
    VkDeviceMemory memory{};
    std::uint32_t type{};
    std::map<VkDeviceSize,VkDeviceSize> occupied;

    std::optional<VkDeviceSize> first_fit(VkDeviceSize size, VkDeviceSize alignment) const {
        VkDeviceSize end = 0;
        const auto fitting = [&](VkDeviceSize limit) -> std::optional<VkDeviceSize> {
            const auto padding = (alignment-end%alignment)%alignment;
            if (padding > limit-end || size > limit-end-padding) return std::nullopt;
            return end+padding;
        };
        for (const auto& [start, bytes] : occupied) {
            if (const auto offset = fitting(start)) return offset;
            end = start+bytes;
        }
        return fitting(kTexturePageBytes);
    }
};

enum class ImageMemory { Individual, SceneTexture };

std::array<float,4> rgba(std::uint32_t color) {
    return {static_cast<float>((color>>16)&255u)/255,static_cast<float>((color>>8)&255u)/255,
            static_cast<float>(color&255u)/255,static_cast<float>(color>>24)/255};
}

struct Material {
    Matrix camera;
    std::array<float,4> tint;
    std::array<float,4> view_right, view_up;
    std::uint32_t flags;
    float extrusion;
    float light_green, light_blue;
};
static_assert(sizeof(Material) == 128);

// Flags only this file sets: the shadow map pass and the fogged world.
constexpr std::uint32_t kShadowCaster = 8192u, kFogged = 16384u,
    kWipe = Flat | Grade;  // no draw has both
// 0x592F80 / 0x593060: each projected shadow is drawn at 256 x 256 and
// filtered once to 128 x 128, with an empty border of one texel.
constexpr std::uint32_t kShadowTarget = 256, kShadowMap = 128;
constexpr VkFormat kShadowFormat = VK_FORMAT_R8_UNORM;

// Set 3, matching FrameData in viewport.frag.
struct FrameData {
    std::array<std::array<float,4>,3*kProjectedShadows> shadow_rows{};
    std::array<float,4> shadow_info{}, fog_color{}, fog_range{};
    std::array<std::array<float,4>,4> lod_steps{};
    std::array<std::array<float,4>,512> building_light{};
    std::array<float,4> body_sun{}, body_sun_color{}, body_sky{}, body_ground{};
};
static_assert(sizeof(FrameData) == 16*(3*kProjectedShadows+3+4+512+4));

// Pipelines that are not a Pass of the frame.
enum class Special { None, ShadowCaster, ShadowVolume, Darken, LinedActor, ActorLine };

}  // namespace

struct SceneryTexture;

struct VulkanViewport::State {
#include "frame_times.inl"

    VkInstance instance{};
    VkSurfaceKHR surface{};
    VkPhysicalDevice physical{};
    VulkanViewport::AdapterInfo adapter{};
    VkDevice device{};
    VkQueue queue{};
    std::uint32_t family = 0;
    VkPhysicalDeviceMemoryProperties memory{};
    bool filtered_mipmaps=false;
    std::optional<std::array<unsigned char,16>> nv_uuid;
    VkCommandPool commands{};
    VkCommandBuffer command{};
    VkFence frame_fence{};
    VkSemaphore acquired{};
    VkDescriptorSetLayout texture_layout{};
    VkDescriptorPool texture_pool{};
    VkSampler sampler{};
    VkSampler mods_sampler{}; // MODS: trilinear replacement sampling
    VkPipelineLayout pipeline_layout{};
    // Frame constants, projected shadow map and building shadow volumes.
    VkDescriptorSetLayout frame_layout{};
    VkDescriptorPool frame_pool{};
    VkDescriptorSet frame_set{};
    VkSampler shadow_sampler{};
    Buffer frame_data, volumes;
    std::uint64_t volume_revision = 0;
    const void* volume_source = nullptr;
    Image shadow_target, shadow_map;
    bool shadow_map_ready = false;
    VkRenderPass shadow_pass{};
    VkFramebuffer shadow_framebuffer{};
    VkPipeline shadow_pipeline{}, volume_pipeline{}, darken_pipeline{};
    VkPipeline lined_actor{}, lined_actor_blend{}, actor_line{};
    bool has_stencil = false;
    bool depth_clamp = false;  // the shadow volumes past a lens's far plane still count
    Buffer vertices, indices, readback;
    std::size_t resident_vertex_count = 0;
    struct SceneUpload {
        std::size_t slot;
        VkDeviceSize offset;
        VkExtent2D extent;
    };
    Buffer scene_staging;
    std::vector<SceneUpload> scene_uploads;
    std::vector<Image> textures;
    std::vector<TexturePage> texture_pages;
    std::vector<std::optional<VulkanViewport::TextureKey>> texture_keys;
    bool dedicated_requirements = false;
    std::size_t image_memory_allocations = 0;
    std::uint32_t descriptor_capacity = 0;
    Image overlay;
    // The overlay is rewritten every few frames. Its image and staging
    // buffer are kept while the size is unchanged.
    Buffer overlay_staging;
    VkExtent2D overlay_extent{};
    bool overlay_pending = false, overlay_uploaded = false;
    Image frozen_world;
    bool frozen_valid = false, frozen_uploaded = false;
    // N05: the frozen pictures of a comic page, each a copy of the window.
    // Four at once is the most any scene of the packs holds.
    struct Held {
        std::uint64_t key = 0;
        std::array<float,4> box{};
        Image image;
        bool uploaded = false;
    };
    std::array<Held,4> held;
    Held page_copy;  // N05: the page so far, for a PageDraw::grade

    VkSwapchainKHR swapchain{};
    bool avoid_exclusive = false, recheck_surface = false;
    VkSurfaceTransformFlagBitsKHR swap_transform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    VkFormat color_format = VK_FORMAT_UNDEFINED;
    // HDR10: the frame is drawn in a wide image (color_format) and converted
    // to the screen's own format at the end.
    VkFormat swap_format = VK_FORMAT_UNDEFINED;
    bool hdr = false, hdr_wanted = false, hdr_offered = false, wide_colors = false;
    bool hdr_test = false;  // OPENUSM_HDR_TEST: the same path on a usual screen
    Image hdr_frame;
    VkFormat depth_format = VK_FORMAT_UNDEFINED;
    VkExtent2D extent{}, requested{};  // the drawn picture
    VkExtent2D surface_extent{};       // the window
    bool scaled = false;               // the two differ
    Image scaled_frame;
    VkRect2D fitted() const {
        const auto w = static_cast<double>(surface_extent.width), h = static_cast<double>(surface_extent.height);
        const double scale = std::min(w/extent.width,h/extent.height);
        const auto side = [](double value, std::uint32_t limit) {
            return std::clamp(static_cast<std::uint32_t>(value+0.5),1u,limit);
        };
        const VkExtent2D size{side(extent.width*scale,surface_extent.width),side(extent.height*scale,surface_extent.height)};
        return {{static_cast<std::int32_t>((surface_extent.width-size.width)/2),
                 static_cast<std::int32_t>((surface_extent.height-size.height)/2)},size};
    }
    bool can_capture = false;
    std::vector<VkImage> swap_images;
    std::vector<VkImageView> swap_views;
    std::vector<VkSemaphore> rendered;
    std::vector<VkFramebuffer> framebuffers;
    Image depth, multisampled_color;
    VkSampleCountFlags sample_support = VK_SAMPLE_COUNT_1_BIT;
    VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
    unsigned requested_samples = 1;
    bool vsync = false;
    bool immediate_available = false;
    bool immediate_active = false;
    VkRenderPass render_pass{};
    std::array<VkPipeline,static_cast<std::size_t>(Pass::Count)> pipelines{};
    VulkanViewport::Timing timing{};
    VulkanViewport::Wipe wipe{};
    // The remastered picture (vulkan_enhanced.inl); null when the device lacks what it needs.
    struct Enhanced;
    std::unique_ptr<Enhanced> enhanced;
    std::size_t scene_index_bytes = 0;
    std::vector<VkExtent2D> texture_sizes;
    // Distant districts (vulkan_scenery.inl). The mutex guards what workers share.
    SceneryLock scenery_mutex;
    std::vector<RetiredScenery> scenery_retired;
    std::map<std::uint64_t,std::weak_ptr<SceneryTexture>> scenery_textures;
    std::vector<TexturePage> scenery_pages;
    VkDescriptorPool scenery_pool{};
    std::vector<std::pair<VkDescriptorSet,VkImageView>> scenery_descriptors;  // by slot
    std::vector<std::uint32_t> scenery_free, scenery_fresh;  // slots; `fresh`: new to the remastered picture
    VkDeviceSize scenery_texture_bytes = 0;
    std::vector<std::shared_ptr<VulkanScenery>> scenery_queue; // [linux-port]
    bool scenery_rays = false;
    void retire(RetiredScenery item);
    void free_retired_scenery(bool flush = false);
    void release_scenery();
    void make_scenery_image(Image& image, VkExtent2D size, std::uint32_t levels);
    std::shared_ptr<VulkanScenery> prepare_scenery(const SceneryModel& model); // [linux-port]
    void record_scenery_uploads();

    HWND output_window{};
    bool safe_graphics=false, popup_mode=false;
    struct DeviceList {
        std::uint32_t api_version;
        bool surface2;
        std::vector<VulkanCandidate> choices;
        std::vector<VkPhysicalDeviceProperties> details;
    };
    DeviceList discover(HWND window = nullptr); // [linux-port] window enables the SDL platform extension
    void init(HWND hwnd,bool allow_enhanced,bool safe);
    VkResult open_adapter(const VkPhysicalDeviceProperties& properties,std::uint32_t api_version,
                          bool allow_enhanced,bool& can_enhance,bool& can_trace);
    ~State();
    void reset_swapchain();
    bool resize(std::uint32_t width, std::uint32_t height);
    void create_pass();
    VkPipeline make_pipeline(VkShaderModule vertex, VkShaderModule fragment, Pass pass,
                             Special special = Special::None);
    VkShaderModule make_shader(const std::uint32_t* code, std::size_t size);
    void init_shadow_map();
    VkImageAspectFlags depth_aspect() const {
        return static_cast<VkImageAspectFlags>(has_stencil ? VK_IMAGE_ASPECT_DEPTH_BIT|VK_IMAGE_ASPECT_STENCIL_BIT
                                                           : VK_IMAGE_ASPECT_DEPTH_BIT);
    }
    void update_frame_data(const Frame& frame);
    void draw_shadow_map(const Frame& frame);
    std::uint32_t memory_type(std::uint32_t bits, VkMemoryPropertyFlags flags) const;
    void make_buffer(Buffer& buffer, VkDeviceSize size, VkBufferUsageFlags usage);
    VkImageView make_view(VkImage image, VkFormat format, VkImageAspectFlags aspect);
    void make_image(Image& image, VkExtent2D size, VkFormat format, VkImageUsageFlags usage, VkImageAspectFlags aspect,
                    VkSampleCountFlagBits sample_count = VK_SAMPLE_COUNT_1_BIT,
                    ImageMemory placement = ImageMemory::Individual);
    bool bind_scene_image(Image& image, const VkMemoryRequirements& requirements, std::uint32_t type);
    void destroy(Buffer& buffer);
    void destroy(Image& image);
    void release_frozen_world();
    void describe_texture(Image& image);
    void describe_textures(Image* const* images, std::size_t count);
    void begin_commands();
    void image_barrier(VkImage image, VkImageLayout old_layout, VkImageLayout new_layout,
                       VkPipelineStageFlags from, VkPipelineStageFlags to, VkAccessFlags read, VkAccessFlags write);
    void record_scene_uploads();
    void set_scene(const std::vector<std::uint32_t>& geometry, const std::vector<VulkanViewport::SceneImage>& images,
                   VulkanViewport::Geometry* prepared = nullptr, std::size_t vertex_count = 0);
    bool upload_ahead(const std::vector<VulkanViewport::SceneImage>& images, std::size_t budget, std::size_t max_images);
    void set_overlay(const format::DdsImage& image);
    struct Card {
        Image image;
        Buffer staging;
        VkExtent2D extent{};
        bool pending = false, uploaded = false;
        VulkanViewport::CardPose pose{};
    };
    std::array<Card,VulkanViewport::kCards> cards;
    std::array<Card,VulkanViewport::kStamps> stamps;
    std::vector<VulkanViewport::Stamp> stamp_places;
    float fade = 0;
    void set_card(Card& card, const format::DdsImage& image);
    void upload_card(Card& card);
    bool render(const Frame& frame, Capture* capture);
};

// The rows of two textures differ far more often than their long pack paths.
struct RowFirst {
    bool operator()(const VulkanViewport::TextureKey& a, const VulkanViewport::TextureKey& b) const {
        return a.second != b.second ? a.second < b.second : a.first < b.first;
    }
};

struct VulkanViewport::Geometry : Viewport::Geometry { // [linux-port]
    explicit Geometry(State& state) : owner(state) {}
    ~Geometry() {
        owner.destroy(vertices);
        owner.destroy(indices);
    }
    Geometry(const Geometry&) = delete;
    Geometry& operator=(const Geometry&) = delete;
    State& owner;
    Buffer vertices, indices;
    std::size_t index_count = 0;
};

#ifdef __GNUC__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsubobject-linkage"  // only this file includes them
#endif
static VkImageMemoryBarrier texture_transition(VkImage image, VkImageLayout old_layout,
                                               VkImageLayout new_layout, VkAccessFlags read, VkAccessFlags write);
#include "vulkan_scenery.inl"
#ifdef __GNUC__
#pragma GCC diagnostic pop
#endif
#if OPENUSM_REMASTER
#include "vulkan_enhanced.inl"
#else
#include "vulkan_original.inl"
#endif

VkResult VulkanViewport::State::open_adapter(const VkPhysicalDeviceProperties& properties,std::uint32_t api_version,
                                              bool allow_enhanced,bool& can_enhance,bool& can_trace) {
    vkGetPhysicalDeviceMemoryProperties(physical,&memory);
    VkFormatProperties scene_format{};
    vkGetPhysicalDeviceFormatProperties(physical,VK_FORMAT_R8G8B8A8_UNORM,&scene_format);
    constexpr auto mip_features=VK_FORMAT_FEATURE_BLIT_SRC_BIT|VK_FORMAT_FEATURE_BLIT_DST_BIT|
        VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    filtered_mipmaps=(scene_format.optimalTilingFeatures&mip_features)==mip_features;
    // The building shadows need a stencil; without one they are not drawn.
    for (const auto format : {VK_FORMAT_D32_SFLOAT_S8_UINT,VK_FORMAT_D24_UNORM_S8_UINT,
                              VK_FORMAT_D32_SFLOAT,VK_FORMAT_X8_D24_UNORM_PACK32,VK_FORMAT_D16_UNORM}) {
        VkFormatProperties features{};
        vkGetPhysicalDeviceFormatProperties(physical,format,&features);
        if (features.optimalTilingFeatures&VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) {
            depth_format = format;
            has_stencil = format == VK_FORMAT_D32_SFLOAT_S8_UINT || format == VK_FORMAT_D24_UNORM_S8_UINT;
            break;
        }
    }
    if (depth_format == VK_FORMAT_UNDEFINED) return VK_ERROR_FORMAT_NOT_SUPPORTED;
    const float priority = 1;
    auto queue_info = info<VkDeviceQueueCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO);
    queue_info.queueFamilyIndex = family;
    queue_info.queueCount = 1;
    queue_info.pQueuePriorities = &priority;
    std::vector<const char*> device_extensions{VK_KHR_SWAPCHAIN_EXTENSION_NAME};
#ifndef OPENUSM_LINUX_PORT // [linux-port] extension absent from trimmed headers
    if (avoid_exclusive) device_extensions.push_back(VK_EXT_FULL_SCREEN_EXCLUSIVE_EXTENSION_NAME);
#endif
    // Optional features for enhanced lighting.
    auto wanted = info<VkPhysicalDeviceFeatures2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2);
    auto wanted12 = info<VkPhysicalDeviceVulkan12Features>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES);
    auto wanted_rendering = info<VkPhysicalDeviceDynamicRenderingFeaturesKHR>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES_KHR);
    auto wanted_structures = info<VkPhysicalDeviceAccelerationStructureFeaturesKHR>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR);
    auto wanted_rays = info<VkPhysicalDeviceRayQueryFeaturesKHR>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR);
    can_enhance = can_trace = false;
    const auto basic_extensions=device_extensions.size();
    if (OPENUSM_REMASTER && allow_enhanced && !safe_graphics && api_version >= VK_API_VERSION_1_2 && properties.apiVersion >= VK_API_VERSION_1_2) {
        std::uint32_t extension_count = 0;
        check(vkEnumerateDeviceExtensionProperties(physical,nullptr,&extension_count,nullptr),"Count device extensions");
        std::vector<VkExtensionProperties> extensions(extension_count);
        check(vkEnumerateDeviceExtensionProperties(physical,nullptr,&extension_count,extensions.data()),"List device extensions");
        const auto has = [&](const char* name) {
            return std::any_of(extensions.begin(),extensions.end(),[&](const auto& e) { return std::strcmp(e.extensionName,name) == 0; });
        };
        const bool drawing = has(VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME) && has(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);
        const bool tracing = has(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME) && has(VK_KHR_RAY_QUERY_EXTENSION_NAME) &&
                             has(VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME);
        auto have = wanted;
        auto have12 = wanted12;
        auto have_rendering = wanted_rendering;
        auto have_structures = wanted_structures;
        auto have_rays = wanted_rays;
        have.pNext = &have12;
        if (drawing) have12.pNext = &have_rendering;
        if (drawing && tracing) {
            have_rendering.pNext = &have_structures;
            have_structures.pNext = &have_rays;
        }
        vkGetPhysicalDeviceFeatures2(physical,&have);
        can_enhance = drawing && have_rendering.dynamicRendering && have12.scalarBlockLayout && have12.runtimeDescriptorArray &&
            have12.descriptorBindingPartiallyBound && have12.shaderSampledImageArrayNonUniformIndexing &&
            have.features.independentBlend && have.features.samplerAnisotropy && have.features.shaderSampledImageArrayDynamicIndexing;
        can_trace = can_enhance && tracing && have12.bufferDeviceAddress && have_structures.accelerationStructure && have_rays.rayQuery;
        if (can_enhance) {
            wanted.features.independentBlend = wanted.features.samplerAnisotropy = VK_TRUE;
            wanted.features.shaderSampledImageArrayDynamicIndexing = VK_TRUE;
            wanted12.scalarBlockLayout = wanted12.runtimeDescriptorArray = wanted12.descriptorBindingPartiallyBound = VK_TRUE;
            wanted12.shaderSampledImageArrayNonUniformIndexing = wanted12.descriptorIndexing = VK_TRUE;
            wanted12.descriptorIndexing = have12.descriptorIndexing;
            wanted12.bufferDeviceAddress = can_trace;
            wanted_rendering.dynamicRendering = VK_TRUE;
            wanted_structures.accelerationStructure = wanted_rays.rayQuery = VK_TRUE;
            wanted.pNext = &wanted12;
            wanted12.pNext = &wanted_rendering;
            device_extensions.push_back(VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME);
            device_extensions.push_back(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);
            if (can_trace) {
                wanted_rendering.pNext = &wanted_structures;
                wanted_structures.pNext = &wanted_rays;
                device_extensions.push_back(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME);
                device_extensions.push_back(VK_KHR_RAY_QUERY_EXTENSION_NAME);
                device_extensions.push_back(VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME);
            }
        }
    }
    auto device_info = info<VkDeviceCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO);
    device_info.queueCreateInfoCount = 1;
    device_info.pQueueCreateInfos = &queue_info;
    // Either list of features, never both.
    VkPhysicalDeviceFeatures supported{}, plain{};
    vkGetPhysicalDeviceFeatures(physical,&supported);
    plain.depthClamp = wanted.features.depthClamp = supported.depthClamp;
    depth_clamp = supported.depthClamp != VK_FALSE;
    device_info.pNext = can_enhance ? &wanted : nullptr;
    device_info.pEnabledFeatures = can_enhance ? nullptr : &plain;
    device_info.enabledExtensionCount = static_cast<std::uint32_t>(device_extensions.size());
    device_info.ppEnabledExtensionNames = device_extensions.data();
    usm_report::line("Vulkan: creating logical device");
    VkDevice next{};
    auto status=vkCreateDevice(physical,&device_info,nullptr,&next);
    // Some drivers enumerate optional features but reject the combined device.
    // Retry only a failed initialization, never a running or lost device.
    if (can_enhance && (status==VK_ERROR_FEATURE_NOT_PRESENT || status==VK_ERROR_EXTENSION_NOT_PRESENT ||
                        status==VK_ERROR_INITIALIZATION_FAILED)) {
        usm_report::line("Vulkan: extended device failed (%d), retrying base graphics",static_cast<int>(status));
        can_enhance=can_trace=false;
        device_info.pNext=nullptr;
        device_info.pEnabledFeatures=&plain;
        device_info.enabledExtensionCount=static_cast<std::uint32_t>(basic_extensions);
        device_info.ppEnabledExtensionNames=device_extensions.data();
        next=VK_NULL_HANDLE;
        status=vkCreateDevice(physical,&device_info,nullptr,&next);
    }
    if (status==VK_SUCCESS) device=next;
    return status;
}

VulkanViewport::State::DeviceList VulkanViewport::State::discover(HWND window) {
    check(volkInitialize(),"Load Vulkan runtime");
    auto app = info<VkApplicationInfo>(VK_STRUCTURE_TYPE_APPLICATION_INFO);
    app.pApplicationName = "USMProject";
    std::uint32_t loader_version = VK_API_VERSION_1_0;
    if (vkEnumerateInstanceVersion)
        check(vkEnumerateInstanceVersion(&loader_version),"Query Vulkan loader version");
    app.apiVersion = std::min(loader_version,VK_API_VERSION_1_2);
#ifdef OPENUSM_LINUX_PORT
    // [linux-port] The windowless --list-gpus probe has no SDL window, so it
    // gets only the generic surface extension; the real init path passes its
    // window and negotiates that window's platform surface extension here.
    SDL_Vulkan_LoadLibrary(nullptr);
    std::vector<const char*> instance_extensions{VK_KHR_SURFACE_EXTENSION_NAME};
    if (window) {
        std::uint32_t sdl_ext_count = 0;
        if (SDL_Window* sdl_window = usmp_sdl_window(window)) {
            if (SDL_Vulkan_GetInstanceExtensions(sdl_window,&sdl_ext_count,nullptr) == SDL_TRUE) {
                std::vector<const char*> sdl_exts(sdl_ext_count);
                if (SDL_Vulkan_GetInstanceExtensions(sdl_window,&sdl_ext_count,sdl_exts.data()) == SDL_TRUE)
                    for (const char* e : sdl_exts)
                        if (std::strcmp(e,VK_KHR_SURFACE_EXTENSION_NAME) != 0) instance_extensions.push_back(e);
            }
        }
    }
#else
    std::vector<const char*> instance_extensions{VK_KHR_SURFACE_EXTENSION_NAME,VK_KHR_WIN32_SURFACE_EXTENSION_NAME};
#endif
    auto instance_info = info<VkInstanceCreateInfo>(VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO);
    std::uint32_t offered = 0;
    check(vkEnumerateInstanceExtensionProperties(nullptr,&offered,nullptr),"Count instance extensions");
    std::vector<VkExtensionProperties> instance_list(offered);
    check(vkEnumerateInstanceExtensionProperties(nullptr,&offered,instance_list.data()),"List instance extensions");
    wide_colors = std::any_of(instance_list.begin(),instance_list.end(),[](const auto& extension) {
        return std::strcmp(extension.extensionName,VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME) == 0; });
    if (wide_colors) instance_extensions.push_back(VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME);
    const bool surface2 = app.apiVersion >= VK_API_VERSION_1_1 &&
        std::any_of(instance_list.begin(),instance_list.end(),[](const auto& e) {
            return std::strcmp(e.extensionName,VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME) == 0;
        });
    if (surface2) instance_extensions.push_back(VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME);
    instance_info.pApplicationInfo = &app;
    instance_info.enabledExtensionCount = static_cast<std::uint32_t>(instance_extensions.size());
    instance_info.ppEnabledExtensionNames = instance_extensions.data();
    const auto create_instance = [this,&instance_info] {
        usm_report::line("Vulkan: creating instance");
        VkInstance next{};
        check(vkCreateInstance(&instance_info,nullptr,&next),"Create Vulkan instance");
        instance = next;
        volkLoadInstance(instance);
    };
    create_instance();
    const auto devices = enumerate_vulkan_devices([this](std::uint32_t* count, VkPhysicalDevice* out) {
        const auto capacity = *count;
        const auto result = vkEnumeratePhysicalDevices(instance,count,out);
        usm_report::line("Vulkan: device enumeration result=%d count=%u",static_cast<int>(result),*count);
        std::fprintf(stderr,"USMProject Vulkan GPU list capacity=%u returned=%u VkResult=%d\n",
                     capacity,*count,static_cast<int>(result));
        return result;
    }, [this,&create_instance] {
        // Older AMD switchable graphics layers can truncate a two-GPU list
        // indefinitely (KhronosGroup/Vulkan-Loader#1165). No surface or device
        // exists yet. Rebuild the instance once, leaving OBS and NVIDIA alone.
        std::fprintf(stderr,"USMProject Vulkan: persistent VK_INCOMPLETE, retrying without VK_LAYER_AMD_switchable_graphics\n");
        vkDestroyInstance(instance,nullptr);
        instance = VK_NULL_HANDLE;
        ScopedLayerSetting legacy(L"DISABLE_LAYER_AMD_SWITCHABLE_GRAPHICS_1",L"1");
        ScopedLayerSetting filter(L"VK_LOADER_LAYERS_DISABLE",L"VK_LAYER_AMD_switchable_graphics",true);
        create_instance();
        return true;
    });
    DeviceList list{app.apiVersion,surface2,{},{}};
    list.details.resize(devices.size());
    for (std::uint32_t i=0;i<devices.size();++i) {
        auto& p=list.details[i];
        vkGetPhysicalDeviceProperties(devices[i],&p);
        VulkanCandidate entry{devices[i],p.deviceType,p.vendorID,i,p.deviceID};
        if (app.apiVersion>=VK_API_VERSION_1_1 && p.apiVersion>=VK_API_VERSION_1_1 && vkGetPhysicalDeviceProperties2) {
            auto device_id=info<VkPhysicalDeviceIDProperties>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES);
            auto properties2=info<VkPhysicalDeviceProperties2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2);
            properties2.pNext=&device_id;
            vkGetPhysicalDeviceProperties2(devices[i],&properties2);
            std::copy_n(device_id.deviceUUID,entry.uuid.size(),entry.uuid.begin());
        }
        list.choices.push_back(entry);
        usm_report::line("Vulkan: candidate=%u type=%s vendor=%04X device=%04X name=%s",
                         i,gpu_type(p.deviceType),p.vendorID,p.deviceID,p.deviceName);
    }
    identify_vulkan_devices(list.choices);
    return list;
}

namespace {
bool supports_swapchain(VkPhysicalDevice candidate,std::vector<VkExtensionProperties>& extensions) {
    std::uint32_t count=0;
    check(vkEnumerateDeviceExtensionProperties(candidate,nullptr,&count,nullptr),"Count device extensions");
    extensions.resize(count);
    check(vkEnumerateDeviceExtensionProperties(candidate,nullptr,&count,extensions.data()),"List device extensions");
    return std::any_of(extensions.begin(),extensions.end(),[](const auto& extension) {
        return std::strcmp(extension.extensionName,VK_KHR_SWAPCHAIN_EXTENSION_NAME)==0;
    });
}

std::optional<std::uint32_t> presentation_family(VkPhysicalDevice candidate,VkSurfaceKHR target) {
    std::uint32_t families=0;
    vkGetPhysicalDeviceQueueFamilyProperties(candidate,&families,nullptr);
    std::vector<VkQueueFamilyProperties> properties(families);
    vkGetPhysicalDeviceQueueFamilyProperties(candidate,&families,properties.data());
    for (std::uint32_t i=0;i<families;++i) {
        if (!(properties[i].queueFlags&VK_QUEUE_GRAPHICS_BIT)) continue;
        VkBool32 presents=VK_FALSE;
        if (target) check(vkGetPhysicalDeviceSurfaceSupportKHR(candidate,i,target,&presents),"Query Vulkan present queue");
#ifndef OPENUSM_LINUX_PORT // [linux-port] no Win32 presentation on Linux
        else if (vkGetPhysicalDeviceWin32PresentationSupportKHR)
            presents=vkGetPhysicalDeviceWin32PresentationSupportKHR(candidate,i);
#endif
        if (presents) return i;
    }
    return std::nullopt;
}
}  // namespace

void VulkanViewport::list_gpus() {
    auto probe=std::make_unique<State>();
    const auto devices=probe->discover();
    for (const auto& entry:devices.choices) {
        if (entry.type==VK_PHYSICAL_DEVICE_TYPE_CPU) continue;
        std::vector<VkExtensionProperties> extensions;
        if (!supports_swapchain(entry.handle,extensions) || !presentation_family(entry.handle,VK_NULL_HANDLE)) continue;
        std::string name=devices.details[entry.index].deviceName;
        for (auto& ch:name) if (static_cast<unsigned char>(ch)<32) ch=' ';
        std::printf("USMPROJECT_GPU\t%s\t%s\t%04x\t%s\n",entry.id.c_str(),gpu_type(entry.type),
                    static_cast<unsigned>(entry.vendor),name.c_str());
    }
}

void VulkanViewport::State::init(HWND hwnd,bool allow_enhanced,bool safe) {
    output_window=hwnd;
    safe_graphics=safe;
    usm_report::line("Vulkan: compatibility=%d request_enhanced=%d",safe,allow_enhanced);
    auto devices=discover(hwnd); // [linux-port] supplies the SDL platform extension
#ifdef OPENUSM_LINUX_PORT
    // [linux-port] SDL creates the platform surface through the Vulkan loader.
    if (SDL_Vulkan_CreateSurface(usmp_sdl_window(hwnd),instance,&surface) == SDL_FALSE)
        throw std::runtime_error(std::string("Create Vulkan surface (")+SDL_GetError()+")");
#else
    auto surface_info = info<VkWin32SurfaceCreateInfoKHR>(VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR);
    surface_info.hinstance = GetModuleHandleW(nullptr);
    surface_info.hwnd = hwnd;
    check(vkCreateWin32SurfaceKHR(instance,&surface_info,nullptr,&surface),"Create Vulkan Win32 surface");
#endif
    const auto* gpu_request=std::getenv("USMPROJECT_GPU");
    const auto pref=gpu_preference(gpu_request ? gpu_request : "");
    bool can_enhance=false, can_trace=false;
    VulkanCandidate chosen{};
    VkResult last=VK_SUCCESS;
    const bool selected=select_vulkan_device(devices.choices,pref,[&](const VulkanCandidate& entry) {
        const auto candidate=entry.handle;
        std::vector<VkExtensionProperties> extensions;
        if (!supports_swapchain(candidate,extensions)) {
            usm_report::line("Vulkan: skipping candidate=%u missing swapchain",entry.index);
            return false;
        }
        if (const auto index=presentation_family(candidate,surface)) {
            physical = candidate;
            family = *index;
#ifdef OPENUSM_LINUX_PORT
            avoid_exclusive = false; // [linux-port] trimmed repo headers lack EXT_full_screen_exclusive
#else
            avoid_exclusive = devices.surface2 && std::any_of(extensions.begin(),extensions.end(),[](const auto& e) {
                return std::strcmp(e.extensionName,VK_EXT_FULL_SCREEN_EXCLUSIVE_EXTENSION_NAME) == 0;
            });
#endif
            depth_format=VK_FORMAT_UNDEFINED;
            has_stencil=false;
            last=open_adapter(devices.details[entry.index],devices.api_version,allow_enhanced,can_enhance,can_trace);
            if (last==VK_SUCCESS) {
                chosen=entry;
                return true;
            }
            // Retry only an unsupported or unavailable adapter at startup.
            if (last!=VK_ERROR_INITIALIZATION_FAILED && last!=VK_ERROR_FEATURE_NOT_PRESENT &&
                last!=VK_ERROR_EXTENSION_NOT_PRESENT && last!=VK_ERROR_FORMAT_NOT_SUPPORTED)
                check(last,"Create Vulkan device");
            usm_report::line("Vulkan: skipping candidate=%u startup result=%d",entry.index,static_cast<int>(last));
            physical=VK_NULL_HANDLE;
            return false;
        }
        usm_report::line("Vulkan: skipping candidate=%u no graphics/present queue",entry.index);
        return false;
    });
    if (!selected) {
        check(last,"Create Vulkan device");
        throw std::runtime_error("Vulkan has no graphics queue that can present to this window");
    }
    const auto& properties=devices.details[chosen.index];
    // Stable hardware identifiers stay in the local preference and probe pipe.
    const char* label=pref.mode==GpuPreference::Device ? "device" :
                      pref.mode==GpuPreference::Auto ? "auto" : gpu_request;
    usm_report::line("Vulkan: selected=%u type=%s preference=%s fallback=%d",chosen.index,
        gpu_type(chosen.type),label,!matches_gpu(chosen,pref));
    adapter = {properties.vendorID,properties.deviceID,properties.driverVersion,gpu_type(properties.deviceType),
               static_cast<unsigned>(devices.choices.size()),!matches_gpu(chosen,pref)};
    if (properties.vendorID==0x10de && devices.api_version>=VK_API_VERSION_1_1 &&
        properties.apiVersion>=VK_API_VERSION_1_1 && vkGetPhysicalDeviceProperties2) nv_uuid=chosen.uuid;
    usm_report::line("GPU=%s vendor=%04X device=%04X Vulkan=%u.%u.%u driver_raw=%u",
        properties.deviceName,properties.vendorID,properties.deviceID,VK_VERSION_MAJOR(properties.apiVersion),
        VK_VERSION_MINOR(properties.apiVersion),VK_VERSION_PATCH(properties.apiVersion),properties.driverVersion);
    volkLoadDevice(device);
    dedicated_requirements = devices.api_version >= VK_API_VERSION_1_1 &&
                             properties.apiVersion >= VK_API_VERSION_1_1 && vkGetImageMemoryRequirements2;
    vkGetDeviceQueue(device,family,0,&queue);
    std::printf("VULKAN_DEVICE name=%s api=%u.%u\n",properties.deviceName,
                VK_VERSION_MAJOR(properties.apiVersion),VK_VERSION_MINOR(properties.apiVersion));
    auto pool_info = info<VkCommandPoolCreateInfo>(VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO);
    pool_info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pool_info.queueFamilyIndex = family;
    check(vkCreateCommandPool(device,&pool_info,nullptr,&commands),"Create command pool");
    auto allocation = info<VkCommandBufferAllocateInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO);
    allocation.commandPool = commands;
    allocation.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocation.commandBufferCount = 1;
    check(vkAllocateCommandBuffers(device,&allocation,&command),"Allocate command buffer");
    auto fence_info = info<VkFenceCreateInfo>(VK_STRUCTURE_TYPE_FENCE_CREATE_INFO);
    fence_info.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    check(vkCreateFence(device,&fence_info,nullptr,&frame_fence),"Create frame fence");
    const auto semaphore_info = info<VkSemaphoreCreateInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO);
    check(vkCreateSemaphore(device,&semaphore_info,nullptr,&acquired),"Create acquire semaphore");
    auto sampler_info = info<VkSamplerCreateInfo>(VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO);
    sampler_info.magFilter = sampler_info.minFilter = VK_FILTER_LINEAR;
    sampler_info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR; sampler_info.maxLod = VK_LOD_CLAMP_NONE; // [linux-port] trilinear (was NEAREST-clamped by zero-init)
    sampler_info.addressModeU = sampler_info.addressModeV = sampler_info.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    check(vkCreateSampler(device,&sampler_info,nullptr,&sampler),"Create material sampler");
    sampler_info.mipmapMode=VK_SAMPLER_MIPMAP_MODE_LINEAR; sampler_info.maxLod=VK_LOD_CLAMP_NONE; // MODS: private sampler
    check(vkCreateSampler(device,&sampler_info,nullptr,&mods_sampler),"Create mods sampler"); // MODS: only for mods
    const VkDescriptorSetLayoutBinding binding{0,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,1,VK_SHADER_STAGE_FRAGMENT_BIT,nullptr};
    auto descriptor_info = info<VkDescriptorSetLayoutCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO);
    descriptor_info.bindingCount = 1;
    descriptor_info.pBindings = &binding;
    check(vkCreateDescriptorSetLayout(device,&descriptor_info,nullptr,&texture_layout),"Create texture layout");
    // Set 2 is the third texture stage (the USOcean2 mask).
    const VkDescriptorSetLayoutBinding frame_bindings[]{
        {0,VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,1,VK_SHADER_STAGE_VERTEX_BIT|VK_SHADER_STAGE_FRAGMENT_BIT,nullptr},
        {1,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,1,VK_SHADER_STAGE_FRAGMENT_BIT,nullptr}};
    descriptor_info.bindingCount = 2;
    descriptor_info.pBindings = frame_bindings;
    check(vkCreateDescriptorSetLayout(device,&descriptor_info,nullptr,&frame_layout),"Create frame layout");
    const VkDescriptorSetLayout layouts[]{texture_layout,texture_layout,texture_layout,frame_layout};
    const VkPushConstantRange constants{VK_SHADER_STAGE_VERTEX_BIT|VK_SHADER_STAGE_FRAGMENT_BIT,0,sizeof(Material)};
    auto layout_info = info<VkPipelineLayoutCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
    layout_info.setLayoutCount = 4;
    layout_info.pSetLayouts = layouts;
    layout_info.pushConstantRangeCount = 1;
    layout_info.pPushConstantRanges = &constants;
    check(vkCreatePipelineLayout(device,&layout_info,nullptr,&pipeline_layout),"Create pipeline layout");
    init_shadow_map();
    if (can_enhance) {
        try {
            enhanced = std::make_unique<Enhanced>(*this);
            enhanced->rays = can_trace;
            enhanced->init(properties);
            scenery_rays = can_trace;
        } catch (const std::exception& error) {
            std::fprintf(stderr,"VULKAN_ENHANCED off: %s\n",error.what());
            enhanced.reset();
        }
    }
    usm_report::line("Vulkan: enhanced=%d rays=%d",enhanced!=nullptr,enhanced && enhanced->rays);
    std::printf("VULKAN_ENHANCED available=%d rays=%d\n",enhanced != nullptr,enhanced && enhanced->rays);
}

void VulkanViewport::State::init_shadow_map() {
    make_buffer(frame_data,sizeof(FrameData),VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
    constexpr auto maps = static_cast<std::uint32_t>(kProjectedShadows);
    make_image(shadow_target,{kShadowTarget*maps,kShadowTarget},kShadowFormat,
               VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT|VK_IMAGE_USAGE_TRANSFER_SRC_BIT,VK_IMAGE_ASPECT_COLOR_BIT);
    make_image(shadow_map,{kShadowMap*maps,kShadowMap},kShadowFormat,
               VK_IMAGE_USAGE_TRANSFER_DST_BIT|VK_IMAGE_USAGE_SAMPLED_BIT,VK_IMAGE_ASPECT_COLOR_BIT);
    auto sampler_info = info<VkSamplerCreateInfo>(VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO);
    sampler_info.magFilter = sampler_info.minFilter = VK_FILTER_LINEAR;
    sampler_info.addressModeU = sampler_info.addressModeV = sampler_info.addressModeW =
        VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    check(vkCreateSampler(device,&sampler_info,nullptr,&shadow_sampler),"Create shadow map sampler");
    const VkDescriptorPoolSize sizes[]{{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,1},
                                       {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,1}};
    auto pool = info<VkDescriptorPoolCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO);
    pool.maxSets = 1;
    pool.poolSizeCount = 2;
    pool.pPoolSizes = sizes;
    check(vkCreateDescriptorPool(device,&pool,nullptr,&frame_pool),"Create frame descriptor pool");
    auto allocation = info<VkDescriptorSetAllocateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO);
    allocation.descriptorPool = frame_pool;
    allocation.descriptorSetCount = 1;
    allocation.pSetLayouts = &frame_layout;
    check(vkAllocateDescriptorSets(device,&allocation,&frame_set),"Allocate frame descriptor");
    const VkDescriptorBufferInfo constants{frame_data.handle,0,sizeof(FrameData)};
    const VkDescriptorImageInfo sampled{shadow_sampler,shadow_map.view,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet writes[]{info<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET),
                                  info<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET)};
    writes[0].dstSet = writes[1].dstSet = frame_set;
    writes[0].descriptorCount = writes[1].descriptorCount = 1;
    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    writes[0].pBufferInfo = &constants;
    writes[1].dstBinding = 1;
    writes[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    writes[1].pImageInfo = &sampled;
    vkUpdateDescriptorSets(device,2,writes,0,nullptr);

    const VkAttachmentDescription attachment{0,kShadowFormat,VK_SAMPLE_COUNT_1_BIT,VK_ATTACHMENT_LOAD_OP_CLEAR,
        VK_ATTACHMENT_STORE_OP_STORE,VK_ATTACHMENT_LOAD_OP_DONT_CARE,VK_ATTACHMENT_STORE_OP_DONT_CARE,
        VK_IMAGE_LAYOUT_UNDEFINED,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL};
    const VkAttachmentReference color{0,VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &color;
    const VkSubpassDependency dependencies[]{
        {VK_SUBPASS_EXTERNAL,0,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
         VK_ACCESS_TRANSFER_READ_BIT,VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,0},
        {0,VK_SUBPASS_EXTERNAL,VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,
         VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,VK_ACCESS_TRANSFER_READ_BIT,0}};
    auto create = info<VkRenderPassCreateInfo>(VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO);
    create.attachmentCount = create.subpassCount = 1;
    create.pAttachments = &attachment;
    create.pSubpasses = &subpass;
    create.dependencyCount = 2;
    create.pDependencies = dependencies;
    check(vkCreateRenderPass(device,&create,nullptr,&shadow_pass),"Create shadow map render pass");
    auto framebuffer = info<VkFramebufferCreateInfo>(VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO);
    framebuffer.renderPass = shadow_pass;
    framebuffer.attachmentCount = 1;
    framebuffer.pAttachments = &shadow_target.view;
    framebuffer.width = kShadowTarget*maps;
    framebuffer.height = kShadowTarget;
    framebuffer.layers = 1;
    check(vkCreateFramebuffer(device,&framebuffer,nullptr,&shadow_framebuffer),"Create shadow map framebuffer");
    const auto vertex = make_shader(viewport_vert,sizeof(viewport_vert));
    const auto fragment = make_shader(viewport_frag,sizeof(viewport_frag));
    shadow_pipeline = make_pipeline(vertex,fragment,Pass::Overlay,Special::ShadowCaster);
    vkDestroyShaderModule(device,fragment,nullptr);
    vkDestroyShaderModule(device,vertex,nullptr);
}

VkShaderModule VulkanViewport::State::make_shader(const std::uint32_t* code, std::size_t size) {
    auto module_info = info<VkShaderModuleCreateInfo>(VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
    module_info.codeSize = size;
    module_info.pCode = code;
    VkShaderModule module{};
    check(vkCreateShaderModule(device,&module_info,nullptr,&module),"Create SPIR-V shader module");
    return module;
}

void VulkanViewport::State::update_frame_data(const Frame& frame) {
    FrameData data;
    const auto count = std::min(frame.projected_shadows.size(),kProjectedShadows);
    for (std::size_t i = 0; i < count; ++i) {
        const auto& shadow = frame.projected_shadows[i];
        std::copy(shadow.rows.begin(),shadow.rows.end(),data.shadow_rows.begin()+static_cast<std::ptrdiff_t>(i*3));
        data.shadow_info[1] = shadow.depth;
    }
    data.shadow_info[0] = static_cast<float>(count);
    data.fog_color = rgba(frame.fog.colour);
    data.fog_range = {frame.fog.end,1.0f/std::max(frame.fog.end-frame.fog.start,1e-3f),0,0};
    data.lod_steps = frame.lod_steps;
    if (frame.building_light.size() == data.building_light.size())
        std::copy(frame.building_light.begin(),frame.building_light.end(),data.building_light.begin());
    const auto& e = frame.enhanced;
    data.body_sun = {e.sun[0],e.sun[1],e.sun[2],e.exposure};
    data.body_sun_color = {e.sun_color[0],e.sun_color[1],e.sun_color[2],0};
    data.body_sky = {e.sky_color[0],e.sky_color[1],e.sky_color[2],0};
    data.body_ground = {e.ground_color[0],e.ground_color[1],e.ground_color[2],e.night};
    std::memcpy(frame_data.mapped,&data,sizeof(data));
}

// Renders the casters' silhouettes and filters them down once.
void VulkanViewport::State::draw_shadow_map(const Frame& frame) {
    const auto count = std::min(frame.projected_shadows.size(),kProjectedShadows);
    const auto sampled = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    if (!count) {
        if (!shadow_map_ready)
            image_barrier(shadow_map.handle,VK_IMAGE_LAYOUT_UNDEFINED,sampled,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                          VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,0,VK_ACCESS_SHADER_READ_BIT);
        shadow_map_ready = true;
        return;
    }
    const VkClearValue clear{};
    auto begin = info<VkRenderPassBeginInfo>(VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO);
    begin.renderPass = shadow_pass;
    begin.framebuffer = shadow_framebuffer;
    begin.renderArea.extent = {kShadowTarget*static_cast<std::uint32_t>(kProjectedShadows),kShadowTarget};
    begin.clearValueCount = 1;
    begin.pClearValues = &clear;
    vkCmdBeginRenderPass(command,&begin,VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(command,VK_PIPELINE_BIND_POINT_GRAPHICS,shadow_pipeline);
    const VkDeviceSize offset = 0;
    vkCmdBindVertexBuffers(command,0,1,&vertices.handle,&offset);
    vkCmdBindIndexBuffer(command,indices.handle,0,VK_INDEX_TYPE_UINT32);
    const VkDescriptorSet sets[]{textures.front().descriptor,textures.front().descriptor,textures.front().descriptor,frame_set};
    vkCmdBindDescriptorSets(command,VK_PIPELINE_BIND_POINT_GRAPHICS,pipeline_layout,0,4,sets,0,nullptr);
    constexpr std::uint32_t border = kShadowTarget/kShadowMap;
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto& shadow = frame.projected_shadows[i];
        const VkViewport viewport{static_cast<float>(i*kShadowTarget),0,static_cast<float>(kShadowTarget),
                                  static_cast<float>(kShadowTarget),0,1};
        const VkRect2D scissor{{static_cast<std::int32_t>(i*kShadowTarget+border),static_cast<std::int32_t>(border)},
                               {kShadowTarget-2*border,kShadowTarget-2*border}};
        vkCmdSetViewport(command,0,1,&viewport);
        vkCmdSetScissor(command,0,1,&scissor);
        Material material{};
        for (std::size_t axis = 0; axis < 4; ++axis) {
            material.camera[axis*4] = shadow.rows[0][axis];
            material.camera[axis*4+1] = shadow.rows[1][axis];
            // The silhouette holds the whole caster: depth only has to fit.
            material.camera[axis*4+2] = shadow.rows[2][axis]*0.0005f+(axis == 3 ? 0.5f : 0.0f);
        }
        material.camera[15] = 1;
        material.tint = {0,0,0,shadow.alpha};
        material.flags = kShadowCaster;
        vkCmdPushConstants(command,pipeline_layout,VK_SHADER_STAGE_VERTEX_BIT|VK_SHADER_STAGE_FRAGMENT_BIT,
                           0,sizeof(material),&material);
        for (const auto& range : shadow.casters)
            vkCmdDrawIndexed(command,static_cast<std::uint32_t>(range.count),1,static_cast<std::uint32_t>(range.first),0,0);
    }
    vkCmdEndRenderPass(command);
    image_barrier(shadow_map.handle,shadow_map_ready ? sampled : VK_IMAGE_LAYOUT_UNDEFINED,
                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                  shadow_map_ready ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                  VK_PIPELINE_STAGE_TRANSFER_BIT,shadow_map_ready ? VK_ACCESS_SHADER_READ_BIT : 0,VK_ACCESS_TRANSFER_WRITE_BIT);
    constexpr auto maps = static_cast<std::int32_t>(kProjectedShadows);
    VkImageBlit blit{};
    blit.srcSubresource = blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};
    blit.srcOffsets[1] = {static_cast<std::int32_t>(kShadowTarget)*maps,static_cast<std::int32_t>(kShadowTarget),1};
    blit.dstOffsets[1] = {static_cast<std::int32_t>(kShadowMap)*maps,static_cast<std::int32_t>(kShadowMap),1};
    vkCmdBlitImage(command,shadow_target.handle,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   shadow_map.handle,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1,&blit,VK_FILTER_LINEAR);
    image_barrier(shadow_map.handle,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,sampled,VK_PIPELINE_STAGE_TRANSFER_BIT,
                  VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,VK_ACCESS_TRANSFER_WRITE_BIT,VK_ACCESS_SHADER_READ_BIT);
    shadow_map_ready = true;
}

VulkanViewport::State::~State() {
    frame_timing_probe.report();
    if (device) {
        vkDeviceWaitIdle(device);
        reset_swapchain();
        enhanced.reset();
        release_scenery();
        vkDestroyPipeline(device,shadow_pipeline,nullptr);
        vkDestroyFramebuffer(device,shadow_framebuffer,nullptr);
        vkDestroyRenderPass(device,shadow_pass,nullptr);
        vkDestroyDescriptorPool(device,frame_pool,nullptr);
        vkDestroyDescriptorSetLayout(device,frame_layout,nullptr);
        vkDestroySampler(device,shadow_sampler,nullptr);
        destroy(shadow_target);
        destroy(shadow_map);
        destroy(frame_data);
        destroy(volumes);
        destroy(vertices);
        destroy(indices);
        destroy(readback);
        destroy(scene_staging);
        for (auto& texture : textures) destroy(texture);
        for (const auto& page : texture_pages) vkFreeMemory(device,page.memory,nullptr);
        destroy(overlay);
        destroy(overlay_staging);
        for (auto& card : cards) {
            destroy(card.image);
            destroy(card.staging);
        }
        for (auto& card : stamps) {
            destroy(card.image);
            destroy(card.staging);
        }
        vkDestroyDescriptorPool(device,texture_pool,nullptr);
        vkDestroyPipelineLayout(device,pipeline_layout,nullptr);
        vkDestroyDescriptorSetLayout(device,texture_layout,nullptr);
        vkDestroySampler(device,mods_sampler,nullptr); // MODS: release with viewport
        vkDestroySampler(device,sampler,nullptr);
        vkDestroySemaphore(device,acquired,nullptr);
        vkDestroyFence(device,frame_fence,nullptr);
        vkDestroyCommandPool(device,commands,nullptr);
        vkDestroyDevice(device,nullptr);
    }
    if (surface) vkDestroySurfaceKHR(instance,surface,nullptr);
    if (instance) vkDestroyInstance(instance,nullptr);
}

std::uint32_t VulkanViewport::State::memory_type(std::uint32_t bits, VkMemoryPropertyFlags flags) const {
    for (std::uint32_t i = 0; i < memory.memoryTypeCount; ++i)
        if ((bits&(1u<<i)) && (memory.memoryTypes[i].propertyFlags&flags) == flags) return i;
    throw std::runtime_error("No compatible Vulkan memory type");
}

void VulkanViewport::State::make_buffer(Buffer& buffer, VkDeviceSize size, VkBufferUsageFlags usage) {
    if (buffer.size >= size) return;
    destroy(buffer);
    auto create = info<VkBufferCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO);
    create.size = size;
    create.usage = usage;
    check(vkCreateBuffer(device,&create,nullptr,&buffer.handle),"Create Vulkan buffer");
    VkMemoryRequirements requirements{};
    vkGetBufferMemoryRequirements(device,buffer.handle,&requirements);
    auto allocation = info<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
    allocation.allocationSize = requirements.size;
    allocation.memoryTypeIndex = memory_type(requirements.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    check(vkAllocateMemory(device,&allocation,nullptr,&buffer.memory),"Allocate Vulkan buffer memory");
    check(vkBindBufferMemory(device,buffer.handle,buffer.memory,0),"Bind Vulkan buffer memory");
    check(vkMapMemory(device,buffer.memory,0,size,0,&buffer.mapped),"Map Vulkan buffer");
    buffer.size = size;
}

VkImageView VulkanViewport::State::make_view(VkImage image, VkFormat format, VkImageAspectFlags aspect) {
    auto create = info<VkImageViewCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);
    create.image = image;
    create.viewType = VK_IMAGE_VIEW_TYPE_2D;
    create.format = format;
    create.subresourceRange = {aspect,0,VK_REMAINING_MIP_LEVELS,0,1}; // MODS: retail still has one
    VkImageView view{};
    check(vkCreateImageView(device,&create,nullptr,&view),"Create Vulkan image view");
    return view;
}

void VulkanViewport::State::make_image(Image& image, VkExtent2D size, VkFormat format,
                                       VkImageUsageFlags usage, VkImageAspectFlags aspect,
                                       VkSampleCountFlagBits sample_count, ImageMemory placement) {
    auto create = info<VkImageCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO);
    create.imageType = VK_IMAGE_TYPE_2D;
    create.format = format;
    create.extent = {size.width,size.height,1};
    create.mipLevels = create.arrayLayers = 1;
    create.mipLevels=image.mods_levels; // MODS: dimensions of private images
    create.samples = sample_count;
    create.usage = usage;
    if (image.mods_levels>1) create.usage|=VK_IMAGE_USAGE_TRANSFER_SRC_BIT; // MODS: blits
    check(vkCreateImage(device,&create,nullptr,&image.handle),"Create Vulkan image");
    VkMemoryRequirements requirements{};
    auto dedicated = info<VkMemoryDedicatedRequirements>(VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS);
    if (dedicated_requirements) {
        auto query = info<VkImageMemoryRequirementsInfo2>(VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2);
        query.image = image.handle;
        auto reply = info<VkMemoryRequirements2>(VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2);
        reply.pNext = &dedicated;
        vkGetImageMemoryRequirements2(device,&query,&reply);
        requirements = reply.memoryRequirements;
    } else {
        vkGetImageMemoryRequirements(device,image.handle,&requirements);
    }
    const auto type = memory_type(requirements.memoryTypeBits,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    const bool shared = placement == ImageMemory::SceneTexture && dedicated_requirements &&
                        !dedicated.requiresDedicatedAllocation && !dedicated.prefersDedicatedAllocation &&
                        bind_scene_image(image,requirements,type);
    if (!shared) {
        auto owner = info<VkMemoryDedicatedAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO);
        owner.image = image.handle;
        auto allocation = info<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
        allocation.pNext = (dedicated.requiresDedicatedAllocation || dedicated.prefersDedicatedAllocation) ? &owner : nullptr;
        allocation.allocationSize = requirements.size;
        allocation.memoryTypeIndex = type;
        check(vkAllocateMemory(device,&allocation,nullptr,&image.memory),"Allocate Vulkan image memory");
        ++image_memory_allocations;
        check(vkBindImageMemory(device,image.handle,image.memory,0),"Bind Vulkan image memory");
    }
    image.view = make_view(image.handle,format,aspect);
}

bool VulkanViewport::State::bind_scene_image(Image& image, const VkMemoryRequirements& requirements,
                                             std::uint32_t type) {
    // Pages contain only optimal-tiling scene images of one memory type.
    // Leave large images independent so one texture cannot pin a mostly empty page.
    if (requirements.size > kTexturePageBytes/2) return false;
    const auto bind = [&](std::size_t index, VkDeviceSize offset) {
        auto& page = texture_pages[index];
        page.occupied.emplace(offset,requirements.size);
        image.page = index;
        image.page_offset = offset;
        check(vkBindImageMemory(device,image.handle,page.memory,offset),"Bind scene image memory");
    };
    auto available = texture_pages.size();
    for (std::size_t i = 0; i < texture_pages.size(); ++i) {
        const auto& page = texture_pages[i];
        if (!page.memory && available == texture_pages.size()) available = i;
        if (!page.memory || page.type != type) continue;
        if (const auto offset = page.first_fit(requirements.size,requirements.alignment)) {
            bind(i,*offset);
            return true;
        }
    }
    if (available == texture_pages.size()) texture_pages.emplace_back();
    auto& page = texture_pages[available];
    auto allocation = info<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
    allocation.allocationSize = kTexturePageBytes;
    allocation.memoryTypeIndex = type;
    VkDeviceMemory memory_block{};
    const auto result = vkAllocateMemory(device,&allocation,nullptr,&memory_block);
    if (result == VK_ERROR_OUT_OF_DEVICE_MEMORY) return false;
    check(result,"Allocate scene image page");
    ++image_memory_allocations;
    page.memory = memory_block;
    page.type = type;
    bind(available,0);
    return true;
}

void VulkanViewport::State::destroy(Buffer& buffer) {
    if (buffer.mapped) vkUnmapMemory(device,buffer.memory);
    vkDestroyBuffer(device,buffer.handle,nullptr);
    vkFreeMemory(device,buffer.memory,nullptr);
    buffer = {};
}

void VulkanViewport::State::destroy(Image& image) {
    if (enhanced && image.handle) enhanced->forget(image.handle);
    vkDestroyImageView(device,image.view,nullptr);
    vkDestroyImage(device,image.handle,nullptr);
    if (image.page == kNoTexturePage) {
        vkFreeMemory(device,image.memory,nullptr);
    } else {
        auto& page = texture_pages[image.page];
        page.occupied.erase(image.page_offset);
        if (page.occupied.empty()) {
            vkFreeMemory(device,page.memory,nullptr);
            page = {};
        }
    }
    image = {};
}

void VulkanViewport::State::reset_swapchain() {
    if (enhanced) enhanced->swapchain_lost();
    release_frozen_world();
    for (const auto framebuffer : framebuffers) vkDestroyFramebuffer(device,framebuffer,nullptr);
    for (const auto semaphore : rendered) vkDestroySemaphore(device,semaphore,nullptr);
    for (const auto view : swap_views) vkDestroyImageView(device,view,nullptr);
    for (auto& pipeline : pipelines) {
        vkDestroyPipeline(device,pipeline,nullptr);
        pipeline = {};
    }
    vkDestroyPipeline(device,volume_pipeline,nullptr);
    vkDestroyPipeline(device,darken_pipeline,nullptr);
    volume_pipeline = darken_pipeline = {};
    for (auto* pipeline : {&lined_actor,&lined_actor_blend,&actor_line}) {
        vkDestroyPipeline(device,*pipeline,nullptr);
        *pipeline = {};
    }
    vkDestroyRenderPass(device,render_pass,nullptr);
    render_pass = {};
    destroy(depth);
    destroy(multisampled_color);
    destroy(hdr_frame);
    destroy(scaled_frame);
    vkDestroySwapchainKHR(device,swapchain,nullptr);
    swapchain = {};
    swap_images.clear();
    swap_views.clear();
    rendered.clear();
    framebuffers.clear();
}

bool VulkanViewport::State::resize(std::uint32_t width, std::uint32_t height) {
    const bool popup=(static_cast<DWORD>(GetWindowLongW(output_window,GWL_STYLE))&WS_POPUP)!=0;
    const bool same_picture = swapchain && popup==popup_mode && requested.width == width && requested.height == height;
    if (same_picture && !recheck_surface) return true;
    VkSurfaceCapabilitiesKHR caps{};
    check(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical,surface,&caps),"Query surface limits");
    const auto next_extent = caps.currentExtent.width != UINT32_MAX ? caps.currentExtent : VkExtent2D{
        std::clamp(width,caps.minImageExtent.width,caps.maxImageExtent.width),
        std::clamp(height,caps.minImageExtent.height,caps.maxImageExtent.height)};
    if (!next_extent.width || !next_extent.height || !width || !height) return false;
    // SUBOPTIMAL can persist through an overlay or a focus change. A usable
    // swapchain with the same presentation geometry need not be torn down.
    recheck_surface = false;
    if (same_picture && next_extent.width == surface_extent.width && next_extent.height == surface_extent.height &&
        caps.currentTransform == swap_transform) return true;
    check(vkDeviceWaitIdle(device),"Wait for Vulkan resize");
    reset_swapchain();
    popup_mode=popup;
    requested = {width,height};
    surface_extent = next_extent;
    swap_transform = caps.currentTransform;
    VkPhysicalDeviceProperties device_info{};
    vkGetPhysicalDeviceProperties(physical,&device_info);
    const auto& limits = device_info.limits;
    scaled = (width != surface_extent.width || height != surface_extent.height) &&
             (caps.supportedUsageFlags&VK_IMAGE_USAGE_TRANSFER_DST_BIT) != 0 &&
             width <= std::min(limits.maxImageDimension2D,limits.maxFramebufferWidth) &&
             height <= std::min(limits.maxImageDimension2D,limits.maxFramebufferHeight);
    extent = scaled ? VkExtent2D{width,height} : surface_extent;
    std::uint32_t count = 0;
    check(vkGetPhysicalDeviceSurfaceFormatsKHR(physical,surface,&count,nullptr),"Count surface formats");
    if (!count) throw std::runtime_error("Vulkan surface has no formats");
    std::vector<VkSurfaceFormatKHR> formats(count);
    check(vkGetPhysicalDeviceSurfaceFormatsKHR(physical,surface,&count,formats.data()),"Read surface formats");
    const auto preferred = std::find_if(formats.begin(),formats.end(),[](const auto& format) {
        return format.format == VK_FORMAT_B8G8R8A8_UNORM;
    });
    auto format = preferred != formats.end() ? *preferred : formats.front();
    if (format.format == VK_FORMAT_UNDEFINED) format.format = VK_FORMAT_B8G8R8A8_UNORM;
    const auto hdr10 = std::find_if(formats.begin(),formats.end(),[](const auto& one) {
        return one.colorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT && (one.format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 ||
                                                                    one.format == VK_FORMAT_A2R10G10B10_UNORM_PACK32); });
    hdr_test = enhanced && hdr10 == formats.end() && std::getenv("OPENUSM_HDR_TEST") != nullptr;
    hdr_offered = enhanced && (hdr_test || hdr10 != formats.end());
    hdr = hdr_wanted && hdr_offered;
    if (hdr && !hdr_test) format = *hdr10;
    swap_format = format.format;
    color_format = hdr ? VK_FORMAT_R16G16B16A16_SFLOAT : swap_format;
    const auto attachment_samples = [&](VkFormat attachment, VkImageUsageFlags usage) -> VkSampleCountFlags {
        VkImageFormatProperties properties{};
        const auto status = vkGetPhysicalDeviceImageFormatProperties(physical,attachment,VK_IMAGE_TYPE_2D,
            VK_IMAGE_TILING_OPTIMAL,usage,0,&properties);
        if (status == VK_ERROR_FORMAT_NOT_SUPPORTED) return VK_SAMPLE_COUNT_1_BIT;
        check(status,"Query Vulkan attachment sample counts");
        if (extent.width > properties.maxExtent.width || extent.height > properties.maxExtent.height)
            return VK_SAMPLE_COUNT_1_BIT;
        return properties.sampleCounts;
    };
    sample_support = attachment_samples(color_format,VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) &
                     attachment_samples(depth_format,VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
    samples = VK_SAMPLE_COUNT_1_BIT;
    for (const auto level : {VK_SAMPLE_COUNT_8_BIT,VK_SAMPLE_COUNT_4_BIT,VK_SAMPLE_COUNT_2_BIT}) {
        if ((sample_support & static_cast<VkSampleCountFlags>(level)) && static_cast<unsigned>(level) <= requested_samples) {
            samples = level;
            break;
        }
    }
    can_capture = (scaled || (caps.supportedUsageFlags&VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) &&
        (color_format == VK_FORMAT_B8G8R8A8_UNORM || color_format == VK_FORMAT_B8G8R8A8_SRGB ||
         color_format == VK_FORMAT_R8G8B8A8_UNORM || color_format == VK_FORMAT_R8G8B8A8_SRGB);
    auto create = info<VkSwapchainCreateInfoKHR>(VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR);
    create.surface = surface;
    create.minImageCount = caps.minImageCount+1;
    if (caps.maxImageCount) create.minImageCount = std::min(create.minImageCount,caps.maxImageCount);
    create.imageFormat = swap_format;
    create.imageColorSpace = format.colorSpace;
    create.imageExtent = surface_extent;
    create.imageArrayLayers = 1;
    create.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if (scaled) create.imageUsage |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    // A recorder reads the final presentation image even if the game uses a
    // separate, lower-resolution color target for its own screenshots.
    if (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) create.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    create.preTransform = caps.currentTransform;
    for (const auto alpha : {VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
                             VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR,VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR})
        if (caps.supportedCompositeAlpha&static_cast<VkFlags>(alpha)) {
            create.compositeAlpha = alpha;
            break;
        }
    create.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    check(vkGetPhysicalDeviceSurfacePresentModesKHR(physical,surface,&count,nullptr),"Count present modes");
    std::vector<VkPresentModeKHR> modes(count);
    check(vkGetPhysicalDeviceSurfacePresentModesKHR(physical,surface,&count,modes.data()),"Read present modes");
    modes.resize(count);
    const bool mailbox=std::find(modes.begin(),modes.end(),VK_PRESENT_MODE_MAILBOX_KHR)!=modes.end();
    const bool immediate=std::find(modes.begin(),modes.end(),VK_PRESENT_MODE_IMMEDIATE_KHR)!=modes.end();
    // A borderless surface can be promoted to independent flip by Windows.
    // Keep whole frames available to the compositor and capture clients.
    immediate_available=!safe_graphics && (mailbox || (!popup && immediate));
    immediate_active=!vsync && immediate_available;
    if (immediate_active)
        create.presentMode=mailbox ? VK_PRESENT_MODE_MAILBOX_KHR : VK_PRESENT_MODE_IMMEDIATE_KHR;
    usm_report::line("Presentation: mode=%s borderless=%d transfer_src=%d extent=%ux%u",
        !immediate_active?"FIFO":mailbox?"MAILBOX":"IMMEDIATE",popup,
        (create.imageUsage&VK_IMAGE_USAGE_TRANSFER_SRC_BIT)!=0,surface_extent.width,surface_extent.height);
    create.clipped = VK_FALSE;  // keep pixels covered by other desktop windows
#ifndef OPENUSM_LINUX_PORT // [linux-port] extension absent from trimmed headers
    auto fullscreen = info<VkSurfaceFullScreenExclusiveInfoEXT>(VK_STRUCTURE_TYPE_SURFACE_FULL_SCREEN_EXCLUSIVE_INFO_EXT);
    fullscreen.fullScreenExclusive = VK_FULL_SCREEN_EXCLUSIVE_DISALLOWED_EXT;
    if (avoid_exclusive) create.pNext = &fullscreen;
#endif
    check(vkCreateSwapchainKHR(device,&create,nullptr,&swapchain),"Create Vulkan swapchain");
    if (std::getenv("OPENUSM_TEST_FOCUS"))
        std::printf("VULKAN_PRESENT_POLICY clipped=%d transfer_src=%d nonexclusive=%d scaled=%d\n",
                    create.clipped != VK_FALSE,(create.imageUsage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0,
                    avoid_exclusive,scaled);
    check(vkGetSwapchainImagesKHR(device,swapchain,&count,nullptr),"Count swapchain images");
    swap_images.resize(count);
    check(vkGetSwapchainImagesKHR(device,swapchain,&count,swap_images.data()),"Read swapchain images");
    make_image(depth,extent,depth_format,VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,depth_aspect(),samples);
    const bool multisample = samples != VK_SAMPLE_COUNT_1_BIT;
    if (multisample) make_image(multisampled_color,extent,color_format,VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
                                VK_IMAGE_ASPECT_COLOR_BIT,samples);
    if (hdr) make_image(hdr_frame,extent,color_format,VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT|VK_IMAGE_USAGE_SAMPLED_BIT|
                        VK_IMAGE_USAGE_TRANSFER_SRC_BIT,VK_IMAGE_ASPECT_COLOR_BIT);
    else if (scaled) make_image(scaled_frame,extent,color_format,VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT|
                                VK_IMAGE_USAGE_TRANSFER_SRC_BIT,VK_IMAGE_ASPECT_COLOR_BIT);
    create_pass();
    const auto semaphore_info = info<VkSemaphoreCreateInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO);
    for (const auto image : swap_images) {
        swap_views.push_back(make_view(image,swap_format,VK_IMAGE_ASPECT_COLOR_BIT));
        const auto swap_view = hdr ? hdr_frame.view : scaled ? scaled_frame.view : swap_views.back();
        const VkImageView attachments[]{multisample ? multisampled_color.view : swap_view,depth.view,swap_view};
        auto framebuffer = info<VkFramebufferCreateInfo>(VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO);
        framebuffer.renderPass = render_pass;
        framebuffer.attachmentCount = multisample ? 3u : 2u;
        framebuffer.pAttachments = attachments;
        framebuffer.width = extent.width;
        framebuffer.height = extent.height;
        framebuffer.layers = 1;
        framebuffers.emplace_back();
        check(vkCreateFramebuffer(device,&framebuffer,nullptr,&framebuffers.back()),"Create Vulkan framebuffer");
        rendered.emplace_back();
        check(vkCreateSemaphore(device,&semaphore_info,nullptr,&rendered.back()),"Create present semaphore");
    }
    if (scaled) std::printf("VULKAN_SCALED window=%ux%u drawn=%ux%u\n",surface_extent.width,surface_extent.height,extent.width,extent.height);
    std::printf("VULKAN_SWAPCHAIN width=%u height=%u images=%u immediate=%d msaa=%u supported=%u vsync=%d hdr=%d/%d\n",
                extent.width,extent.height,count,immediate_active,static_cast<unsigned>(samples),
                static_cast<unsigned>(sample_support),!immediate_active,hdr,hdr_offered);
    return true;
}

void VulkanViewport::State::create_pass() {
    const bool multisample = samples != VK_SAMPLE_COUNT_1_BIT;
    const VkAttachmentDescription attachments[]{
        {0,color_format,samples,VK_ATTACHMENT_LOAD_OP_CLEAR,
         multisample ? VK_ATTACHMENT_STORE_OP_DONT_CARE : VK_ATTACHMENT_STORE_OP_STORE,
         VK_ATTACHMENT_LOAD_OP_DONT_CARE,VK_ATTACHMENT_STORE_OP_DONT_CARE,VK_IMAGE_LAYOUT_UNDEFINED,
         VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},
        {0,depth_format,samples,VK_ATTACHMENT_LOAD_OP_CLEAR,VK_ATTACHMENT_STORE_OP_DONT_CARE,
         has_stencil ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_DONT_CARE,VK_ATTACHMENT_STORE_OP_DONT_CARE,VK_IMAGE_LAYOUT_UNDEFINED,
         VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL},
        {0,color_format,VK_SAMPLE_COUNT_1_BIT,VK_ATTACHMENT_LOAD_OP_DONT_CARE,VK_ATTACHMENT_STORE_OP_STORE,
         VK_ATTACHMENT_LOAD_OP_DONT_CARE,VK_ATTACHMENT_STORE_OP_DONT_CARE,VK_IMAGE_LAYOUT_UNDEFINED,
         VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}};
    const VkAttachmentReference color{0,VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    const VkAttachmentReference resolved{2,VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    const VkAttachmentReference depth_ref{1,VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &color;
    subpass.pResolveAttachments = multisample ? &resolved : nullptr;
    subpass.pDepthStencilAttachment = &depth_ref;
    constexpr VkPipelineStageFlags stages = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT|
        VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT|VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    const VkSubpassDependency dependency{VK_SUBPASS_EXTERNAL,0,stages,stages,0,
        VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT|VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,0};
    auto create = info<VkRenderPassCreateInfo>(VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO);
    create.attachmentCount = multisample ? 3u : 2u;
    create.pAttachments = attachments;
    create.subpassCount = 1;
    create.pSubpasses = &subpass;
    create.dependencyCount = 1;
    create.pDependencies = &dependency;
    check(vkCreateRenderPass(device,&create,nullptr,&render_pass),"Create Vulkan render pass");
    VkShaderModule vertex{}, fragment{};
    try {
        vertex = make_shader(viewport_vert,sizeof(viewport_vert));
        fragment = make_shader(viewport_frag,sizeof(viewport_frag));
        for (std::size_t i = 0; i < pipelines.size(); ++i)
            pipelines[i] = make_pipeline(vertex,fragment,static_cast<Pass>(i));
        if (has_stencil) {
            volume_pipeline = make_pipeline(vertex,fragment,Pass::Opaque,Special::ShadowVolume);
            darken_pipeline = make_pipeline(vertex,fragment,Pass::Overlay,Special::Darken);
            lined_actor = make_pipeline(vertex,fragment,Pass::Character,Special::LinedActor);
            lined_actor_blend = make_pipeline(vertex,fragment,Pass::CharacterBlend,Special::LinedActor);
            actor_line = make_pipeline(vertex,fragment,Pass::Outline,Special::ActorLine);
        }
    } catch (...) {
        vkDestroyShaderModule(device,fragment,nullptr);
        vkDestroyShaderModule(device,vertex,nullptr);
        throw;
    }
    vkDestroyShaderModule(device,fragment,nullptr);
    vkDestroyShaderModule(device,vertex,nullptr);
    if (enhanced) enhanced->swapchain_created();
}

VkPipeline VulkanViewport::State::make_pipeline(VkShaderModule vertex, VkShaderModule fragment, Pass pass,
                                               Special special) {
    VkPipelineShaderStageCreateInfo shaders[]{
        info<VkPipelineShaderStageCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO),
        info<VkPipelineShaderStageCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO)};
    shaders[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    shaders[0].module = vertex;
    shaders[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    shaders[1].module = fragment;
    shaders[0].pName = shaders[1].pName = "main";
    // Shadow volumes hold bare positions; the unused inputs read them again.
    const bool volume = special == Special::ShadowVolume;
    const VkVertexInputBindingDescription binding{0,volume ? 12u : static_cast<std::uint32_t>(sizeof(Vertex)),
                                                  VK_VERTEX_INPUT_RATE_VERTEX};
    const auto field = [&](std::size_t offset) { return volume ? 0u : static_cast<std::uint32_t>(offset); };
    const VkVertexInputAttributeDescription attributes[]{
        {0,0,VK_FORMAT_R32G32B32_SFLOAT,field(offsetof(Vertex,x))},
        {1,0,VK_FORMAT_R8G8B8A8_UNORM,field(offsetof(Vertex,color))},
        {2,0,VK_FORMAT_R32G32_SFLOAT,field(offsetof(Vertex,u))},
        {3,0,VK_FORMAT_R32G32B32_SFLOAT,field(offsetof(Vertex,normal))}};
    auto input = info<VkPipelineVertexInputStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO);
    input.vertexBindingDescriptionCount = 1;
    input.pVertexBindingDescriptions = &binding;
    input.vertexAttributeDescriptionCount = 4;
    input.pVertexAttributeDescriptions = attributes;
    auto assembly = info<VkPipelineInputAssemblyStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO);
    assembly.topology = pass == Pass::Marker ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    auto viewport = info<VkPipelineViewportStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO);
    viewport.viewportCount = viewport.scissorCount = 1;
    auto raster = info<VkPipelineRasterizationStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO);
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    // 0x53D78A draws the volumes with a far plane of 10000: counting by depth
    // failure needs their far side too, and a cut's lens can end much nearer.
    raster.depthClampEnable = volume && depth_clamp;
    raster.cullMode = VK_CULL_MODE_NONE;
    if (pass == Pass::Character || pass == Pass::CharacterBlend ||
        pass == Pass::OpaqueFront || pass == Pass::OpaqueFrontDecal) raster.cullMode = VK_CULL_MODE_BACK_BIT;
    if (pass == Pass::Outline) raster.cullMode = VK_CULL_MODE_FRONT_BIT;
    raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    raster.lineWidth = 1;
    raster.depthBiasEnable = pass == Pass::Decal || pass == Pass::OpaqueDecal ||
        pass == Pass::OpaqueFrontDecal || pass == Pass::AdditiveDecal;
    auto multisampling = info<VkPipelineMultisampleStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO);
    multisampling.rasterizationSamples = special == Special::ShadowCaster ? VK_SAMPLE_COUNT_1_BIT : samples;
    auto depth_state = info<VkPipelineDepthStencilStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO);
    depth_state.depthTestEnable = pass != Pass::Sky && pass != Pass::SkyOverlay && pass != Pass::Overlay;
    depth_state.depthWriteEnable = pass == Pass::Opaque || pass == Pass::OpaqueDecal ||
        pass == Pass::OpaqueFront || pass == Pass::OpaqueFrontDecal || pass == Pass::Character || pass == Pass::Outline;
    depth_state.depthCompareOp = VK_COMPARE_OP_GREATER_OR_EQUAL;
    if (volume) {
        // 0x4066F0: depth-fail counting, back faces up and front faces down.
        depth_state.depthWriteEnable = VK_FALSE;
        depth_state.depthCompareOp = VK_COMPARE_OP_GREATER;
        depth_state.stencilTestEnable = VK_TRUE;
        depth_state.back = {VK_STENCIL_OP_KEEP,VK_STENCIL_OP_KEEP,VK_STENCIL_OP_INCREMENT_AND_WRAP,
                            VK_COMPARE_OP_ALWAYS,0xff,0xff,0};
        depth_state.front = depth_state.back;
        depth_state.front.depthFailOp = VK_STENCIL_OP_DECREMENT_AND_WRAP;
    } else if (special == Special::Darken) {
        depth_state.stencilTestEnable = VK_TRUE;
        depth_state.front = {VK_STENCIL_OP_KEEP,VK_STENCIL_OP_KEEP,VK_STENCIL_OP_KEEP,
                             VK_COMPARE_OP_NOT_EQUAL,0xff,0,0};
        depth_state.back = depth_state.front;
    } else if (special == Special::LinedActor || special == Special::ActorLine) {
        // USPersonNode::Render 0x41C672 (mode 1: always, replace) and 0x41C6BE
        // (mode 3: not equal, keep). The decals use bit 0, so these use bit 7.
        const bool body = special == Special::LinedActor;
        depth_state.stencilTestEnable = VK_TRUE;
        depth_state.front = {VK_STENCIL_OP_KEEP,body ? VK_STENCIL_OP_REPLACE : VK_STENCIL_OP_KEEP,VK_STENCIL_OP_KEEP,
                             body ? VK_COMPARE_OP_ALWAYS : VK_COMPARE_OP_NOT_EQUAL,0x80,0x80,0x80};
        depth_state.back = depth_state.front;
    }
    const bool mark = pass == Pass::DecalMark, hole = pass == Pass::DecalHole;
    if (mark || hole) {
        // 0x40772E..0x4078C0 and 0x407513..0x4075D3: fail, pass, depth fail, func.
        depth_state.depthWriteEnable = hole;
        if (hole) depth_state.depthCompareOp = VK_COMPARE_OP_ALWAYS;
        depth_state.stencilTestEnable = has_stencil;
        depth_state.front = {VK_STENCIL_OP_KEEP,mark ? VK_STENCIL_OP_REPLACE : VK_STENCIL_OP_ZERO,
                             mark ? VK_STENCIL_OP_KEEP : VK_STENCIL_OP_ZERO,
                             mark ? VK_COMPARE_OP_ALWAYS : VK_COMPARE_OP_EQUAL,1,1,1};
        depth_state.back = depth_state.front;
    }
    VkPipelineColorBlendAttachmentState attachment{};
    attachment.colorWriteMask = volume || mark || hole ? 0u : 0xfu;
    const bool additive = pass == Pass::Additive || pass == Pass::AdditiveDecal || pass == Pass::Subtractive;
    if (pass == Pass::Subtractive) attachment.colorBlendOp = VK_BLEND_OP_REVERSE_SUBTRACT;  // nglBlendMode 4
    attachment.blendEnable = additive || pass == Pass::Translucent || pass == Pass::Decal ||
        pass == Pass::SkyOverlay || (pass == Pass::Overlay && special != Special::ShadowCaster) ||
        pass == Pass::CharacterBlend;
    attachment.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
    attachment.dstColorBlendFactor = additive ? VK_BLEND_FACTOR_ONE : VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    attachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    attachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    auto blend = info<VkPipelineColorBlendStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO);
    blend.attachmentCount = 1;
    blend.pAttachments = &attachment;
    const VkDynamicState states[]{VK_DYNAMIC_STATE_VIEWPORT,VK_DYNAMIC_STATE_SCISSOR,VK_DYNAMIC_STATE_DEPTH_BIAS};
    auto dynamic = info<VkPipelineDynamicStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO);
    dynamic.dynamicStateCount = 3;
    dynamic.pDynamicStates = states;
    auto create = info<VkGraphicsPipelineCreateInfo>(VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO);
    create.stageCount = volume ? 1u : 2u;
    create.pStages = shaders;
    create.pVertexInputState = &input;
    create.pInputAssemblyState = &assembly;
    create.pViewportState = &viewport;
    create.pRasterizationState = &raster;
    create.pMultisampleState = &multisampling;
    create.pDepthStencilState = &depth_state;
    create.pColorBlendState = &blend;
    create.pDynamicState = &dynamic;
    create.layout = pipeline_layout;
    create.renderPass = special == Special::ShadowCaster ? shadow_pass : render_pass;
    VkPipeline pipeline{};
    check(vkCreateGraphicsPipelines(device,VK_NULL_HANDLE,1,&create,nullptr,&pipeline),"Create viewport pipeline");
    return pipeline;
}

void VulkanViewport::State::begin_commands() {
    check(vkResetCommandBuffer(command,0),"Reset Vulkan commands");
    auto begin = info<VkCommandBufferBeginInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO);
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    check(vkBeginCommandBuffer(command,&begin),"Begin Vulkan commands");
}

static VkImageMemoryBarrier texture_transition(VkImage image, VkImageLayout old_layout,
                                               VkImageLayout new_layout, VkAccessFlags read, VkAccessFlags write) {
    auto barrier = info<VkImageMemoryBarrier>(VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER);
    barrier.oldLayout = old_layout;
    barrier.newLayout = new_layout;
    barrier.srcAccessMask = read;
    barrier.dstAccessMask = write;
    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
    return barrier;
}

void VulkanViewport::State::image_barrier(VkImage image, VkImageLayout old_layout, VkImageLayout new_layout,
    VkPipelineStageFlags from, VkPipelineStageFlags to, VkAccessFlags read, VkAccessFlags write) {
    const auto barrier = texture_transition(image,old_layout,new_layout,read,write);
    vkCmdPipelineBarrier(command,from,to,0,0,nullptr,0,nullptr,1,&barrier);
}

#include "mods_mips.inl" // MODS: replacement mip chains
void VulkanViewport::State::record_scene_uploads() {
    if (scene_uploads.empty()) return;
    std::vector<VkImageMemoryBarrier> barriers;
    barriers.reserve(scene_uploads.size());
    for (const auto& upload : scene_uploads)
        barriers.push_back(texture_transition(textures[upload.slot].handle,
            VK_IMAGE_LAYOUT_UNDEFINED,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,0,VK_ACCESS_TRANSFER_WRITE_BIT));
    const auto count = static_cast<std::uint32_t>(barriers.size());
    vkCmdPipelineBarrier(command,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,
        0,0,nullptr,0,nullptr,count,barriers.data());
    for (const auto& upload : scene_uploads) {
        const auto image = textures[upload.slot].handle;
        VkBufferImageCopy region{};
        region.bufferOffset = upload.offset;
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};
        region.imageExtent = {upload.extent.width,upload.extent.height,1};
        vkCmdCopyBufferToImage(command,scene_staging.handle,image,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1,&region);
        if (textures[upload.slot].mods_levels>1) mods_downsample(command,textures[upload.slot],upload.extent); // MODS: before batch barrier
    }
    for (auto& barrier : barriers)
        barrier = texture_transition(barrier.image,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,VK_ACCESS_TRANSFER_WRITE_BIT,VK_ACCESS_SHADER_READ_BIT);
    vkCmdPipelineBarrier(command,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
        0,0,nullptr,0,nullptr,count,barriers.data());
}

void VulkanViewport::State::describe_texture(Image& image) {
    auto allocation = info<VkDescriptorSetAllocateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO);
    allocation.descriptorPool = texture_pool;
    allocation.descriptorSetCount = 1;
    allocation.pSetLayouts = &texture_layout;
    check(vkAllocateDescriptorSets(device,&allocation,&image.descriptor),"Allocate texture descriptor");
    const VkDescriptorImageInfo sampled{image.mods_levels>1 ? mods_sampler : sampler,image.view,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}; // [linux-port] was always nearest-mip sampler
    auto write = info<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
    write.dstSet = image.descriptor;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    write.pImageInfo = &sampled;
    vkUpdateDescriptorSets(device,1,&write,0,nullptr);
}

void VulkanViewport::State::describe_textures(Image* const* images, std::size_t count) {
    if (!count) return;
    const auto size = static_cast<std::uint32_t>(count);
    const std::vector<VkDescriptorSetLayout> layouts(count,texture_layout);
    std::vector<VkDescriptorSet> sets(count);
    auto allocation = info<VkDescriptorSetAllocateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO);
    allocation.descriptorPool = texture_pool;
    allocation.descriptorSetCount = size;
    allocation.pSetLayouts = layouts.data();
    check(vkAllocateDescriptorSets(device,&allocation,sets.data()),"Allocate scene texture descriptors");
    std::vector<VkDescriptorImageInfo> sampled(count);
    std::vector<VkWriteDescriptorSet> writes(count);
    for (std::size_t i = 0; i < count; ++i) {
        images[i]->descriptor = sets[i];
        sampled[i] = {sampler,images[i]->view,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        if (images[i]->mods_levels>1) sampled[i].sampler=mods_sampler; // MODS: trilinear
        auto& write = writes[i];
        write = info<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
        write.dstSet = sets[i];
        write.descriptorCount = 1;
        write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        write.pImageInfo = &sampled[i];
    }
    vkUpdateDescriptorSets(device,size,writes.data(),0,nullptr);
}

void VulkanViewport::State::release_frozen_world() {
    if (frozen_world.descriptor)
        check(vkFreeDescriptorSets(device,texture_pool,1,&frozen_world.descriptor),"Free frozen scene descriptor");
    destroy(frozen_world);
    frozen_valid = frozen_uploaded = false;
    for (auto& one : held) {
        if (one.image.descriptor)
            check(vkFreeDescriptorSets(device,texture_pool,1,&one.image.descriptor),"Free held picture descriptor");
        destroy(one.image);
        one = {};
    }
    if (page_copy.image.descriptor)
        check(vkFreeDescriptorSets(device,texture_pool,1,&page_copy.image.descriptor),"Free page copy descriptor");
    destroy(page_copy.image);
    page_copy = {};
}

bool VulkanViewport::State::upload_ahead(const std::vector<VulkanViewport::SceneImage>& images, std::size_t budget, std::size_t max_images) {
    if (textures.empty() || !scene_uploads.empty()) return false;  // the last scene is still going up
    std::set<VulkanViewport::TextureKey,RowFirst> resident;
    for (std::size_t i = 1; i < textures.size(); ++i)
        if (textures[i].handle && texture_keys[i]) resident.insert(*texture_keys[i]);
    std::vector<const VulkanViewport::SceneImage*> batch;
    std::size_t bytes = 0;
    bool complete = true;
    for (const auto& image : images) {
        if (!image.key || !image.pixels || image.pixels->rgba.empty() || !resident.insert(*image.key).second) continue;
        const auto size = image.pixels->rgba.size();
        // Many tiny textures can be more expensive to create than one
        // large upload. Bound both costs, but always admit the first image.
        if (batch.size() >= max_images || (!batch.empty() && bytes+size > budget)) {
            complete = false;
            break;
        }
        batch.push_back(&image);
        bytes += size;
    }
    if (batch.empty()) return true;
    {
        const CostSpan waiting("gpu_wait");
        check(vkWaitForFences(device,1,&frame_fence,VK_TRUE,UINT64_MAX),"Wait before staging scene textures");
    }
    make_buffer(scene_staging,bytes,VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    auto* destination = static_cast<std::uint8_t*>(scene_staging.mapped);
    VkDeviceSize offset = 0;
    // The new images wait behind the current scene's slots, where no draw
    // reaches them; set_scene moves them by key and describes them.
    for (const auto* image : batch) {
        const auto& pixels = *image->pixels;
        std::memcpy(destination+static_cast<std::size_t>(offset),pixels.rgba.data(),pixels.rgba.size());
        const auto slot = textures.size();
        const VkExtent2D image_extent{pixels.width,pixels.height};
        textures.emplace_back();
        texture_keys.push_back(image->key);
        // Make preloaded images eligible for enhanced filtering in this
        // batch. Otherwise every new mip chain waits for the district swap.
        texture_sizes.push_back(image_extent);
        if (image->mipmapped) textures.back().mods_levels=scene_mip_levels(filtered_mipmaps,image_extent);
        make_image(textures.back(),image_extent,VK_FORMAT_R8G8B8A8_UNORM,
            VK_IMAGE_USAGE_TRANSFER_DST_BIT|VK_IMAGE_USAGE_SAMPLED_BIT,VK_IMAGE_ASPECT_COLOR_BIT,
            VK_SAMPLE_COUNT_1_BIT,ImageMemory::SceneTexture);
        scene_uploads.push_back({slot,offset,image_extent});
        offset += pixels.rgba.size();
    }
    return complete;
}

void VulkanViewport::State::set_scene(const std::vector<std::uint32_t>& geometry,
                                      const std::vector<VulkanViewport::SceneImage>& images,
                                      VulkanViewport::Geometry* prepared, std::size_t vertex_count) {
    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    {
        const CostSpan waiting("gpu_wait");
        check(vkWaitForFences(device,1,&frame_fence,VK_TRUE,UINT64_MAX),"Wait before replacing Vulkan scene");
    }
    const auto waited = Clock::now();
    resident_vertex_count = 0;
    release_frozen_world();
    scene_uploads.clear();
    std::vector<Image> next(images.size()+1);
    const auto minimum_descriptors = static_cast<std::uint32_t>(next.size()+3+held.size()+VulkanViewport::kCards+VulkanViewport::kStamps);
    std::size_t reused = 0, sent = 0;
    std::map<VulkanViewport::TextureKey,std::size_t,RowFirst> active;
    for (std::size_t i = 1; i < textures.size(); ++i)
        if (textures[i].uploaded && texture_keys[i]) active.emplace(*texture_keys[i],i);
    const bool grow = minimum_descriptors > descriptor_capacity;
    std::vector<VkDescriptorSet> removed;
    if (!grow) removed.reserve(textures.size());
    if (grow) {
        const auto capacity = std::max(minimum_descriptors,descriptor_capacity*2);
        VkDescriptorPool replacement{};
        const VkDescriptorPoolSize pool_size{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,capacity};
        auto pool = info<VkDescriptorPoolCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO);
        pool.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
        pool.maxSets = capacity;
        pool.poolSizeCount = 1;
        pool.pPoolSizes = &pool_size;
        check(vkCreateDescriptorPool(device,&pool,nullptr,&replacement),"Create texture descriptor pool");
        vkDestroyDescriptorPool(device,texture_pool,nullptr);
        texture_pool = replacement;
        descriptor_capacity = capacity;
        // The pool owns the descriptors, not the loaded image memory.
        for (auto& texture : textures) texture.descriptor = {};
        overlay.descriptor = {};
        for (auto& card : cards) card.image.descriptor = {};
        for (auto& card : stamps) card.image.descriptor = {};
    }
    if (!textures.empty() && textures[0].uploaded) next[0] = std::exchange(textures[0],{});
    for (std::size_t i = 0; i < images.size(); ++i) {
        const auto& image = images[i];
        if (!image.key || !image.pixels || image.pixels->rgba.empty()) continue;
        const auto found = active.find(*image.key);
        const auto mip_levels=image.mipmapped
            ? scene_mip_levels(filtered_mipmaps,{image.pixels->width,image.pixels->height}) : 1u;
        if (found != active.end() && textures[found->second].handle &&
            textures[found->second].mods_levels==mip_levels) {
            next[i+1] = std::exchange(textures[found->second],{});
            ++reused;
        }
    }
    if (!grow) {
        for (const auto& texture : textures)
            if (texture.descriptor) removed.push_back(texture.descriptor);
        if (!removed.empty())
            check(vkFreeDescriptorSets(device,texture_pool,static_cast<std::uint32_t>(removed.size()),removed.data()),
                  "Free old scene texture descriptors");
    }
    for (auto& texture : textures) destroy(texture);
    textures = std::move(next);
    texture_keys.assign(textures.size(),std::nullopt);
    for (std::size_t i = 0; i < images.size(); ++i) texture_keys[i+1] = images[i].key;
    texture_sizes.assign(textures.size(),VkExtent2D{});
    texture_sizes[0] = {1,1};
    for (std::size_t i = 0; i < images.size(); ++i)
        if (images[i].pixels) texture_sizes[i+1] = {images[i].pixels->width,images[i].pixels->height};
    scene_index_bytes = geometry.size()*sizeof(std::uint32_t);
    if (enhanced) enhanced->scene_changed = enhanced->textures_changed = true;
    const auto retired = Clock::now();
    const auto index_bytes = geometry.size()*sizeof(geometry.front());
    std::size_t written = 0;
    if (prepared && prepared->index_count <= geometry.size() && prepared->indices.size >= index_bytes) {
        std::swap(vertices,prepared->vertices);
        std::swap(indices,prepared->indices);
        written = prepared->index_count;
        resident_vertex_count = vertex_count;
    }
    make_buffer(indices,std::max<std::size_t>(sizeof(std::uint32_t),index_bytes),VK_BUFFER_USAGE_INDEX_BUFFER_BIT|VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    if (geometry.size() > written)
        std::memcpy(static_cast<std::uint32_t*>(indices.mapped)+written,geometry.data()+written,
                    (geometry.size()-written)*sizeof(geometry.front()));
    const format::DdsImage white{1,1,4,{255,255,255,255}};
    VkDeviceSize size = textures.front().handle ? 0 : white.rgba.size();
    for (std::size_t i = 0; i < images.size(); ++i)
        if (images[i].pixels && !textures[i+1].handle) size += images[i].pixels->rgba.size();
    if (size) make_buffer(scene_staging,size,VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    auto* destination = static_cast<std::uint8_t*>(scene_staging.mapped);
    VkDeviceSize offset = 0;
    scene_uploads.reserve(textures.size());
    const auto prepare = [&](std::size_t slot, const format::DdsImage& image) {
        std::memcpy(destination+static_cast<std::size_t>(offset),image.rgba.data(),image.rgba.size());
        const VkExtent2D image_extent{image.width,image.height};
        scene_uploads.push_back({slot,offset,image_extent});
        offset += image.rgba.size();
    };
    if (!textures.front().handle) prepare(0,white);
    for (std::size_t i = 0; i < images.size(); ++i)
        if (!textures[i+1].handle && images[i].pixels && !images[i].pixels->rgba.empty()) {
            prepare(i+1,*images[i].pixels);
            textures[i+1].mods_levels=scene_mip_levels(filtered_mipmaps,texture_sizes[i+1]); // [linux-port] retail chains too (upstream building-only rule kept via filtered_mipmaps)
            ++sent;
        }
    const auto staged = Clock::now();
    const auto initial_allocations = image_memory_allocations;
    for (const auto& upload : scene_uploads)
        make_image(textures[upload.slot],upload.extent,VK_FORMAT_R8G8B8A8_UNORM,
            VK_IMAGE_USAGE_TRANSFER_DST_BIT|VK_IMAGE_USAGE_SAMPLED_BIT,VK_IMAGE_ASPECT_COLOR_BIT,
            VK_SAMPLE_COUNT_1_BIT,ImageMemory::SceneTexture);
    const auto images_created = Clock::now();
    std::vector<Image*> undescribed;
    undescribed.reserve(textures.size()+1);
    for (auto& texture : textures)
        if (texture.handle && !texture.descriptor) undescribed.push_back(&texture);
    if (overlay.handle && !overlay.descriptor) undescribed.push_back(&overlay);
    for (auto& card : cards)
        if (card.image.handle && !card.image.descriptor) undescribed.push_back(&card.image);
    for (auto& card : stamps)
        if (card.image.handle && !card.image.descriptor) undescribed.push_back(&card.image);
    describe_textures(undescribed.data(),undescribed.size());
    const auto finished = Clock::now();
    const auto time_ms = [](auto duration) { return std::chrono::duration<double,std::milli>(duration).count(); };
    std::printf("VULKAN_SCENE_UPLOAD reused=%zu uploaded=%zu bytes=%llu ms=%.3f pool_grew=%d\n",
                reused,sent,static_cast<unsigned long long>(size),time_ms(finished-start),grow);
    const auto live_pages = std::count_if(texture_pages.begin(),texture_pages.end(),
        [](const TexturePage& page) { return page.memory != VK_NULL_HANDLE; });
    std::printf("VULKAN_SCENE_CPU wait_ms=%.3f retire_ms=%.3f staging_ms=%.3f images_ms=%.3f descriptors_ms=%.3f "
                "image_allocations=%zu pages=%zu\n",
                time_ms(waited-start),time_ms(retired-waited),time_ms(staged-retired),
                time_ms(images_created-staged),time_ms(finished-images_created),
                image_memory_allocations-initial_allocations,static_cast<std::size_t>(live_pages));
}

void VulkanViewport::State::set_overlay(const format::DdsImage& image) {
    if (!texture_pool) set_scene({},{});
    {
        const CostSpan waiting("gpu_wait");
        const auto waiting_since = frame_timing_probe.enabled ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        check(vkWaitForFences(device,1,&frame_fence,VK_TRUE,UINT64_MAX),"Wait for overlay texture");
        if (frame_timing_probe.enabled)
            frame_timing_probe.overlay_wait += FrameTimingProbe::ms(std::chrono::steady_clock::now()-waiting_since);
    }
    const bool reuse = overlay.descriptor && overlay_extent.width == image.width && overlay_extent.height == image.height;
    if (overlay.descriptor && !reuse) {
        check(vkFreeDescriptorSets(device,texture_pool,1,&overlay.descriptor),"Free overlay texture descriptor");
        destroy(overlay);
        overlay_uploaded = false;
    }
    if (!reuse) {
        overlay_extent = {image.width,image.height};
        make_image(overlay,overlay_extent,VK_FORMAT_R8G8B8A8_UNORM,
                   VK_IMAGE_USAGE_TRANSFER_DST_BIT|VK_IMAGE_USAGE_SAMPLED_BIT,VK_IMAGE_ASPECT_COLOR_BIT);
        describe_texture(overlay);
    }
    make_buffer(overlay_staging,image.rgba.size(),VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    std::memcpy(overlay_staging.mapped,image.rgba.data(),image.rgba.size());
    overlay_pending = true;
}

void VulkanViewport::State::set_card(Card& card, const format::DdsImage& image) {
    if (!image.width || !image.height || image.rgba.empty()) return;
    if (!texture_pool) set_scene({},{});
    {
        const CostSpan waiting("gpu_wait");
        check(vkWaitForFences(device,1,&frame_fence,VK_TRUE,UINT64_MAX),"Wait for card texture");
    }
    const bool reuse = card.image.descriptor && card.extent.width == image.width && card.extent.height == image.height;
    if (!reuse) {
        if (card.image.descriptor)
            check(vkFreeDescriptorSets(device,texture_pool,1,&card.image.descriptor),"Free card texture descriptor");
        destroy(card.image);
        card.uploaded = false;
        card.extent = {image.width,image.height};
        make_image(card.image,card.extent,VK_FORMAT_R8G8B8A8_UNORM,
                   VK_IMAGE_USAGE_TRANSFER_DST_BIT|VK_IMAGE_USAGE_SAMPLED_BIT,VK_IMAGE_ASPECT_COLOR_BIT);
        describe_texture(card.image);
    }
    make_buffer(card.staging,image.rgba.size(),VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    std::memcpy(card.staging.mapped,image.rgba.data(),image.rgba.size());
    card.pending = true;
}
void VulkanViewport::State::upload_card(Card& card) {
    if (!card.pending) return;
    image_barrier(card.image.handle,card.uploaded ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                  card.uploaded ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                  VK_PIPELINE_STAGE_TRANSFER_BIT,card.uploaded ? VK_ACCESS_SHADER_READ_BIT : 0,VK_ACCESS_TRANSFER_WRITE_BIT);
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};
    region.imageExtent = {card.extent.width,card.extent.height,1};
    vkCmdCopyBufferToImage(command,card.staging.handle,card.image.handle,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1,&region);
    image_barrier(card.image.handle,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                  VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                  VK_ACCESS_TRANSFER_WRITE_BIT,VK_ACCESS_SHADER_READ_BIT);
    card.pending = false;
    card.uploaded = true;
}

bool VulkanViewport::State::render(const Frame& frame, Capture* capture) {
    if (capture && !can_capture) throw std::runtime_error("Vulkan surface format does not support capture");
    using clock = std::chrono::steady_clock;
    const auto ms = [](clock::time_point a, clock::time_point b) {
        return std::chrono::duration<double,std::milli>(b-a).count();
    };
    const auto started = clock::now();
    {
        const CostSpan waiting("gpu_wait");
        frame_timing_probe.begin();
        check(vkWaitForFences(device,1,&frame_fence,VK_TRUE,UINT64_MAX),"Wait for Vulkan frame");
        frame_timing_probe.mark(frame_timing_probe.sample.fence);
    }
    free_retired_scenery();
    std::uint32_t image_index = 0;
    const auto acquire = [&] {
        const CostSpan waiting("present");
        // Let the Win32 thread drain messages if the compositor temporarily
        // stops handing out images. No semaphore or fence is reset on timeout.
        return vkAcquireNextImageKHR(device,swapchain,100000000ULL,acquired,VK_NULL_HANDLE,&image_index);
    }();
    if (acquire == VK_TIMEOUT || acquire == VK_NOT_READY) return false;
    if (acquire == VK_ERROR_OUT_OF_DATE_KHR) {
        requested = {};
        return false;
    }
    if (acquire != VK_SUBOPTIMAL_KHR) check(acquire,"Acquire Vulkan frame");
    const auto stamped = std::exchange(stamp_places,{});
    const auto waited = clock::now();
    frame_timing_probe.mark(frame_timing_probe.sample.acquire);
    const auto vertex_bytes = frame.vertex_count*sizeof(Vertex);
    const auto overlay_bytes = frame.has_overlay ? sizeof(frame.overlay) : 0;
    const auto marker_bytes = frame.marker.size()*sizeof(Vertex);
    const auto effects_bytes = frame.effects.size()*sizeof(Vertex);
    if (!frame.freeze_world) frozen_valid=false;
    const bool use_frozen = frame.freeze_world && (can_capture || hdr);
    const bool refresh_frozen = use_frozen && !frozen_valid;
    if (refresh_frozen && !frozen_world.handle) {
        make_image(frozen_world,extent,color_format,VK_IMAGE_USAGE_TRANSFER_DST_BIT|VK_IMAGE_USAGE_SAMPLED_BIT,
                   VK_IMAGE_ASPECT_COLOR_BIT);
        describe_texture(frozen_world);
    }
    // N05: which slot each held region uses; a picture nobody asks for is let go.
    const auto held_slot = [&](std::uint64_t key) {
        return std::find_if(held.begin(),held.end(),[key](const Held& one) { return one.key == key; });
    };
    for (auto& one : held)
        if (one.key && std::none_of(frame.camera_regions.begin(),frame.camera_regions.end(),
                                    [&](const auto& region) { return region.hold == one.key; })) one.key = 0;
    std::vector<std::size_t> to_hold;  // regions to draw and copy before the page
    for (std::size_t i = 0; can_capture && (!use_frozen || refresh_frozen) && i < frame.camera_regions.size(); ++i) {
        const auto& region = frame.camera_regions[i];
        if (!region.hold || region.x >= extent.width || region.y >= extent.height || held_slot(region.hold) != held.end()) continue;
        const auto free = held_slot(0);
        if (free == held.end()) break;
        free->key = region.hold;
        free->box = region.box;
        if (!free->image.handle) {
            make_image(free->image,extent,color_format,VK_IMAGE_USAGE_TRANSFER_DST_BIT|VK_IMAGE_USAGE_SAMPLED_BIT,
                       VK_IMAGE_ASPECT_COLOR_BIT);
            describe_texture(free->image);
        }
        to_hold.push_back(i);
    }
    const bool grade_page = can_capture && std::any_of(frame.page.begin(),frame.page.end(),[](const auto& piece) { return piece.grade; });
    if (grade_page && !page_copy.image.handle) {
        make_image(page_copy.image,extent,color_format,VK_IMAGE_USAGE_TRANSFER_DST_BIT|VK_IMAGE_USAGE_SAMPLED_BIT,
                   VK_IMAGE_ASPECT_COLOR_BIT);
        describe_texture(page_copy.image);
    }
    const bool any_held = std::any_of(held.begin(),held.end(),[](const Held& one) { return one.key != 0; });
    const std::array<Vertex,6> fullscreen{{
        {-1,1,0,0xffffffffu,0,0},{1,1,0,0xffffffffu,1,0},{-1,-1,0,0xffffffffu,0,1},
        {1,1,0,0xffffffffu,1,0},{-1,-1,0,0xffffffffu,0,1},{1,-1,0,0xffffffffu,1,1}}};
    const auto world_offset = vertex_bytes+overlay_bytes+marker_bytes+effects_bytes;
    const bool draw_volumes = has_stencil && frame.shadow_volumes.vertices && !frame.shadow_volumes.ranges.empty();
    const bool any_card = fade > 0 || !stamped.empty() || std::any_of(cards.begin(),cards.end(),[](const Card& c) { return c.pose.alpha > 0; });
    const auto freeze_bytes = use_frozen || draw_volumes || any_held || grade_page || wipe.mode || any_card ? sizeof(fullscreen) : 0;
    const auto buffer_bytes = std::max(sizeof(Vertex),world_offset+freeze_bytes);
    const bool copy_all_vertices = !frame.preserve_static_vertices || vertices.size < buffer_bytes ||
        resident_vertex_count != frame.vertex_count;
    make_buffer(vertices,buffer_bytes,VK_BUFFER_USAGE_VERTEX_BUFFER_BIT|VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    std::size_t copied_vertices = 0;
    if (copy_all_vertices && vertex_bytes) {
        std::memcpy(vertices.mapped,frame.vertices,vertex_bytes);
        copied_vertices = frame.vertex_count;
    } else {
        auto* mapped_vertices = static_cast<Vertex*>(vertices.mapped);
        for (const auto& range : frame.dynamic_vertices) {
            if (range.first > frame.vertex_count || range.count > frame.vertex_count-range.first)
                throw std::invalid_argument("Vulkan dynamic vertex range exceeds the scene");
            std::memcpy(mapped_vertices+range.first,frame.vertices+range.first,range.count*sizeof(Vertex));
            copied_vertices += range.count;
        }
    }
    resident_vertex_count = frame.vertex_count;
    auto* destination = static_cast<std::uint8_t*>(vertices.mapped)+vertex_bytes;
    if (effects_bytes) std::memcpy(destination,frame.effects.data(),effects_bytes);
    destination += effects_bytes;
    if (frame.has_overlay) std::memcpy(destination,frame.overlay.data(),overlay_bytes);
    if (marker_bytes)
        std::memcpy(destination+overlay_bytes,frame.marker.data(),marker_bytes);
    if (freeze_bytes)
        std::memcpy(static_cast<std::uint8_t*>(vertices.mapped)+world_offset,fullscreen.data(),freeze_bytes);
    if (draw_volumes && (volume_source != frame.shadow_volumes.vertices ||
                         volume_revision != frame.shadow_volumes.revision)) {
        const auto& source = *frame.shadow_volumes.vertices;
        make_buffer(volumes,source.size()*sizeof(source.front()),VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
        std::memcpy(volumes.mapped,source.data(),source.size()*sizeof(source.front()));
        volume_source = &source;
        volume_revision = frame.shadow_volumes.revision;
    }
    update_frame_data(frame);
    const auto image_bytes = static_cast<VkDeviceSize>(extent.width)*extent.height*4;
    if (capture) make_buffer(readback,image_bytes,VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    const auto uploaded = clock::now();
    frame_timing_probe.mark(frame_timing_probe.sample.upload);
    begin_commands();
    frame_timing_probe.other("begin_commands");
    record_scene_uploads();
    frame_timing_probe.other("record_scene_uploads");
    record_scenery_uploads();
    frame_timing_probe.other("record_scenery_uploads");
    if (overlay_pending) {
        image_barrier(overlay.handle,overlay_uploaded ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                      overlay_uploaded ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                      VK_PIPELINE_STAGE_TRANSFER_BIT,overlay_uploaded ? VK_ACCESS_SHADER_READ_BIT : 0,VK_ACCESS_TRANSFER_WRITE_BIT);
        VkBufferImageCopy region{};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};
        region.imageExtent = {overlay_extent.width,overlay_extent.height,1};
        vkCmdCopyBufferToImage(command,overlay_staging.handle,overlay.handle,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1,&region);
        image_barrier(overlay.handle,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                      VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                      VK_ACCESS_TRANSFER_WRITE_BIT,VK_ACCESS_SHADER_READ_BIT);
    }
    for (auto& card : cards) upload_card(card);
    for (auto& card : stamps) upload_card(card);
    frame_timing_probe.other("overlay_cards");
    draw_shadow_map(frame);
    frame_timing_probe.other("shadow_map");
    if (enhanced) {
        enhanced->hold_state.assign(frame.camera_regions.size(),char{0});
        for (std::size_t i = 0; i < frame.camera_regions.size(); ++i)
            if (const auto key = frame.camera_regions[i].hold)
                if (const auto kept = held_slot(key); kept != held.end())
                    enhanced->hold_state[i] = std::find(to_hold.begin(),to_hold.end(),i) != to_hold.end() ? char{1} : kept->uploaded ? char{2} : char{0};
    }
    const bool remastered = enhanced && frame.enhanced.level && (!use_frozen || refresh_frozen) &&
                            enhanced->draw(frame,copy_all_vertices);
    frame_timing_probe.other("finish_enhanced");
    if (const auto* probe=std::getenv("USMPROJECT_RENDER_TEST"); probe && *probe) {
        const auto mipmaps=std::count_if(textures.begin(),textures.end(),[](const auto& texture) {
            return texture.mods_levels>1;
        });
        std::printf("RENDER_TEST enhanced=%d rain=%d regions=%zu mip_textures=%zu\n",
            remastered,frame.enhanced.rain!=0,frame.camera_regions.size(),static_cast<std::size_t>(mipmaps));
    }
    VkClearValue clear[2]{};
    const auto background = rgba(frame.background);
    std::copy(background.begin(),background.end(),clear[0].color.float32);
    clear[1].depthStencil.depth = 0;
    auto begin = info<VkRenderPassBeginInfo>(VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO);
    begin.renderPass = render_pass;
    begin.framebuffer = framebuffers[image_index];
    begin.renderArea.extent = extent;
    begin.clearValueCount = 2;
    begin.pClearValues = clear;
    const VkViewport viewport{0,0,static_cast<float>(extent.width),static_cast<float>(extent.height),0,1};
    const VkRect2D scissor{{0,0},extent};
    const VkDeviceSize offset = 0;
    VkPipeline bound_pipeline{};
    std::uint32_t bound_scenery = 0;  // Draw::scenery of the bound buffers
    const auto begin_pass = [&] {
        vkCmdBeginRenderPass(command,&begin,VK_SUBPASS_CONTENTS_INLINE);
        vkCmdSetViewport(command,0,1,&viewport);
        vkCmdSetScissor(command,0,1,&scissor);
        vkCmdBindVertexBuffers(command,0,1,&vertices.handle,&offset);
        vkCmdBindIndexBuffer(command,indices.handle,0,VK_INDEX_TYPE_UINT32);
        bound_pipeline = {};
        bound_scenery = 0;
    };
    const auto image = hdr ? hdr_frame.handle : scaled ? scaled_frame.handle : swap_images[image_index];
    // Between two passes: keeps what this frame has drawn so far.
    const auto copy_window = [&](VkImage target, bool used_before) {
        image_barrier(image,VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                      VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,
                      VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,VK_ACCESS_TRANSFER_READ_BIT);
        image_barrier(target,used_before ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                      used_before ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                      VK_PIPELINE_STAGE_TRANSFER_BIT,used_before ? VK_ACCESS_SHADER_READ_BIT : 0,VK_ACCESS_TRANSFER_WRITE_BIT);
        VkImageCopy copy{};
        copy.srcSubresource = copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};
        copy.extent = {extent.width,extent.height,1};
        vkCmdCopyImage(command,image,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       target,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1,&copy);
        image_barrier(target,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                      VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                      VK_ACCESS_TRANSFER_WRITE_BIT,VK_ACCESS_SHADER_READ_BIT);
        image_barrier(image,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                      VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                      VK_ACCESS_TRANSFER_READ_BIT,VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
    };
    begin_pass();
    const auto descriptor = [&](std::uint32_t slot) {
        if (slot & kSceneryPicture) {
            const auto one = scenery_descriptors.at(slot&~kSceneryPicture).first;
            return one ? one : textures.front().descriptor;
        }
        return slot < textures.size() && textures[slot].descriptor ? textures[slot].descriptor : textures.front().descriptor;
    };
    float ink = frame.ink;  // of the camera that draws now
    const auto draw = [&](const Draw& item, const Matrix& matrix, VkDescriptorSet texture = {}, VkPipeline special = {}) {
        const auto pipeline = special ? special : pipelines[static_cast<std::size_t>(item.pass)];
        if (pipeline != bound_pipeline) {
            vkCmdBindPipeline(command,VK_PIPELINE_BIND_POINT_GRAPHICS,pipeline);
            bound_pipeline = pipeline;
        }
        const bool bias_pass = item.pass == Pass::Decal || item.pass == Pass::OpaqueDecal ||
            item.pass == Pass::OpaqueFrontDecal || item.pass == Pass::AdditiveDecal;
        // U10: a retail material bias b (0x76DBA0) moves the depth by 1e-5*b
        // toward the camera, constant and slope-scaled alike (D3DRS_DEPTHBIAS
        // and D3DRS_SLOPESCALEDEPTHBIAS = -1e-5*b on a LESSEQUAL buffer). This
        // depth range is reversed (1 - D3D depth), so the sign flips. The
        // constant part is absolute in depth units, so it is added to clip z
        // (z += d*w); Vulkan's constant factor is format-relative.
        const float retail_offset = item.depth_bias != 0 ? 1e-5f*item.depth_bias : 0.0f;
        if (bias_pass) {
            if (retail_offset != 0) vkCmdSetDepthBias(command,0,0,retail_offset);
            else vkCmdSetDepthBias(command,8.0f*item.depth_layer,0,0.1f*item.depth_layer);
        }
        Matrix biased_matrix = matrix;
        if (retail_offset != 0)
            for (std::size_t row = 0; row < 4; ++row) biased_matrix[row*4+2] += retail_offset*matrix[row*4+3];
        const VkDescriptorSet descriptors[]{texture ? texture : descriptor(item.diffuse),descriptor(item.secondary),
                                            descriptor(item.tertiary),frame_set};
        vkCmdBindDescriptorSets(command,VK_PIPELINE_BIND_POINT_GRAPHICS,pipeline_layout,0,4,descriptors,0,nullptr);
        Material material{biased_matrix,item.tint,frame.view_right,frame.view_up,item.flags,item.extrusion,
                          item.scroll[0],item.scroll[1]};
        // Fog starts after the sky scene (0x54E40C) and ends before the HUD.
        if (frame.fog.end > 0 && item.pass != Pass::Sky && item.pass != Pass::SkyOverlay && item.pass != Pass::Overlay)
            material.flags |= kFogged;
        // The ocean has no sphere map: view_right carries its oT2 texgen. A body
        // takes its axes from the camera: they carry its rim, or the pen of its line.
        if (item.flags & Ocean) material.view_right = item.texgen;
        else if (item.flags & (Silhouette | DepthOutline)) material.view_right = {frame.pen[0],frame.pen[1],ink,0};
        else if (item.flags & Character) {
            material.view_right = {item.texgen[0],item.texgen[1],item.texgen[2],0};
            material.view_up = {item.texgen[3],0,0,0};
        }
        if (item.flags & LevelLight) {
            // Keep the Vulkan 1.0 push block within its guaranteed 128 bytes.
            // Lit draws use the spare vector components and never extrude.
            material.view_right[3] = item.light_direction[0];
            material.view_up[3] = item.light_direction[1];
            material.tint[3] = item.light_direction[2];
            material.extrusion = item.light_color[0];
            material.light_green = item.light_color[1];
            material.light_blue = item.light_color[2];
        }
        vkCmdPushConstants(command,pipeline_layout,VK_SHADER_STAGE_VERTEX_BIT|VK_SHADER_STAGE_FRAGMENT_BIT,
                           0,sizeof(material),&material);
        if (item.scenery != bound_scenery) {
            const auto* far_one = item.scenery ? static_cast<VulkanScenery*>(frame.scenery.at(item.scenery-1)) : nullptr; // [linux-port]
            vkCmdBindVertexBuffers(command,0,1,far_one ? &far_one->buffer.handle : &vertices.handle,&offset);
            vkCmdBindIndexBuffer(command,far_one ? far_one->buffer.handle : indices.handle,far_one ? far_one->indices : 0,VK_INDEX_TYPE_UINT32);
            bound_scenery = item.scenery;
        }
        if (item.indexed) vkCmdDrawIndexed(command,item.count,1,item.first,0,0);
        else vkCmdDraw(command,item.count,1,item.first,0);
    };
    // City LOD (city_lod::render 0x540380) draws after the sky.
    // [linux-port] Background and world share one projection and one
    // depth buffer (the assembly sets background_camera to the world
    // view): the far city depth-tests against the resident city and
    // vice versa. No depth clear separates them -- a clear made every
    // world fragment win over every background fragment, slicing
    // world planes through background structures.
    const auto draw_background = [&](const VkRect2D& clip, std::size_t region, const Matrix& view) {
        (void)clip;
        for (const auto& item : frame.draws) {
            if (!item.background || item.camera_region != region) continue;
            draw(item,view);
        }
    };
    bool marked_stencil = false;  // by the actors with a second outline
    // Building shadows (0x53D5E0): count the volumes in the stencil, then lay
    // one black quad over every pixel left inside one.
    const auto draw_building_shadows = [&](const Matrix& camera) {
        if (!draw_volumes) return;
        if (std::exchange(marked_stencil,false) ||
            std::any_of(frame.draws.begin(),frame.draws.end(),[](const auto& item) { return item.pass == Pass::DecalMark; })) {
            VkClearAttachment stencil_clear{};
            stencil_clear.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
            const VkClearRect area{scissor,0,1};
            vkCmdClearAttachments(command,1,&stencil_clear,1,&area);
        }
        // What is clamped lies a hair before the sky (depth 0), so the sky stays clear.
        auto clamped = viewport;
        clamped.minDepth = 1e-7f;
        if (depth_clamp) vkCmdSetViewport(command,0,1,&clamped);
        vkCmdBindPipeline(command,VK_PIPELINE_BIND_POINT_GRAPHICS,volume_pipeline);
        if (std::exchange(bound_scenery,0u)) vkCmdBindIndexBuffer(command,indices.handle,0,VK_INDEX_TYPE_UINT32);
        vkCmdBindVertexBuffers(command,0,1,&volumes.handle,&offset);
        Material material{};
        material.camera = camera;
        vkCmdPushConstants(command,pipeline_layout,VK_SHADER_STAGE_VERTEX_BIT|VK_SHADER_STAGE_FRAGMENT_BIT,
                           0,sizeof(material),&material);
        const auto limit = frame.shadow_volumes.vertices->size();
        for (const auto& range : frame.shadow_volumes.ranges) {
            if (range.first > limit || range.count > limit-range.first)
                throw std::invalid_argument("Vulkan shadow volume range exceeds its buffer");
            vkCmdDraw(command,static_cast<std::uint32_t>(range.count),1,static_cast<std::uint32_t>(range.first),0);
        }
        if (depth_clamp) vkCmdSetViewport(command,0,1,&viewport);
        vkCmdBindVertexBuffers(command,0,1,&vertices.handle,&offset);
        vkCmdBindPipeline(command,VK_PIPELINE_BIND_POINT_GRAPHICS,darken_pipeline);
        const VkDescriptorSet sets[]{textures.front().descriptor,textures.front().descriptor,
                                     textures.front().descriptor,frame_set};
        vkCmdBindDescriptorSets(command,VK_PIPELINE_BIND_POINT_GRAPHICS,pipeline_layout,0,4,sets,0,nullptr);
        material.camera = {1,0,0,0,0,1,0,0,0,0,1,0,0,0,0,1};
        material.tint = {0,0,0,frame.shadow_volumes.darkness};
        vkCmdPushConstants(command,pipeline_layout,VK_SHADER_STAGE_VERTEX_BIT|VK_SHADER_STAGE_FRAGMENT_BIT,
                           0,sizeof(material),&material);
        vkCmdDraw(command,6,1,static_cast<std::uint32_t>(world_offset/sizeof(Vertex)),0);
        bound_pipeline = {};
    };
    // N05: an actor as the comic picture wants it. Its second outline (0x41C2A0)
    // waits in `actor_lines`: it only shows where no lined actor marked the stencil.
    std::vector<Draw> actor_lines;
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
            if (lined_actor) actor_lines.push_back(line);
            else draw(line,matrix);
        }
        if (look.flags & CastLook::Silhouette) {
            item.flags = (item.flags & (Textured | Character | AlphaTest)) | Flat;
            item.tint = {look.fill[0],look.fill[1],look.fill[2],1};
        }
        draw(item,matrix,{},!(look.flags & CastLook::Line) ? VkPipeline{} :
             item.pass == Pass::Character ? lined_actor : item.pass == Pass::CharacterBlend ? lined_actor_blend : VkPipeline{});
    };
    const auto draw_actor_lines = [&](const Matrix& matrix) {
        for (const auto& line : actor_lines) draw(line,matrix,{},actor_line);
        marked_stencil = marked_stencil || !actor_lines.empty();
        actor_lines.clear();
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
                draw_background(scissor,region,far_view);
                background_done = true;
            }
            if (!actor_lines.empty() && (item.pass == Pass::Translucent || item.pass == Pass::Additive ||
                                         item.pass == Pass::Subtractive)) draw_actor_lines(camera);
            if (looks && (item.flags & Character))
                if (const auto& look = (*looks)[item.cast_list ? item.cast_list-1u : 0u]; look.flags) {
                    draw_look(item,look,camera);
                    continue;
                }
            draw(item,sky_pass ? sky : camera);
        }
        draw_actor_lines(camera);
        if (!background_done) draw_background(scissor,region,far_view);
        if ((shows & 0xa0u) == 0x20u) draw_building_shadows(camera);
    };
    // The comic panels over the play (Sable's in V09), in either picture.
    const auto draw_insets = [&] {
        const auto area_of = [&](const std::array<std::uint32_t,4>& box) {
            const auto x = std::min(box[0],extent.width), y = std::min(box[1],extent.height);
            return VkClearRect{{{static_cast<std::int32_t>(x),static_cast<std::int32_t>(y)},
                                {std::min(box[2],extent.width-x),std::min(box[3],extent.height-y)}},0,1};
        };
        for (const auto& inset : frame.insets) {
            const auto fill = [&](const VkClearRect& area, std::uint32_t colour) {
                if (!area.rect.extent.width || !area.rect.extent.height) return;
                VkClearAttachment attachments[2]{};
                attachments[0].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                const auto value = rgba(colour);
                std::copy(value.begin(),value.end(),attachments[0].clearValue.color.float32);
                attachments[1].aspectMask = depth_aspect();
                vkCmdClearAttachments(command,2,attachments,1,&area);
            };
            const auto inner = area_of({inset.view.x,inset.view.y,inset.view.width,inset.view.height});
            if (!inner.rect.extent.width || !inner.rect.extent.height) continue;
            fill(area_of(inset.border),inset.border_colour);
            fill(inner,frame.world_background);
            vkCmdSetScissor(command,0,1,&inner.rect);
            draw_world(inset.view.camera,inset.view.sky,1,inset.view.shows,nullptr,&inset.view.background);
            vkCmdSetScissor(command,0,1,&scissor);
            for (const auto& line : inset.lines) draw(line,{1,0,0,0,0,1,0,0,0,0,1,0,0,0,0,1});
        }
    };
#include "comic_panels.inl" // keep the page composition order
    if (remastered && !frame.paged()) { // ordinary full frame
        enhanced->present();
        frame_timing_probe.other("present_enhanced");
        vkCmdSetViewport(command,0,1,&viewport);
        vkCmdSetScissor(command,0,1,&scissor);
        vkCmdBindVertexBuffers(command,0,1,&vertices.handle,&offset);
        vkCmdBindIndexBuffer(command,indices.handle,0,VK_INDEX_TYPE_UINT32);
        bound_pipeline = {};
        bound_scenery = 0;
        if (frame.camera_regions.empty() && frame.page.empty()) draw_insets();
    } else if ((!use_frozen || refresh_frozen) && frame.camera_regions.empty() && frame.page.empty()) {
        draw_world(frame.camera,frame.sky,0);
        draw_insets();
    } else if (!use_frozen || refresh_frozen) {
        VkClearAttachment attachments[2]{};
        attachments[0].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        const auto sky_color = rgba(frame.world_background);
        std::copy(sky_color.begin(),sky_color.end(),attachments[0].clearValue.color.float32);
        attachments[1].aspectMask = depth_aspect();
        attachments[1].clearValue.depthStencil.depth = 0;
        std::size_t page_next = 0;
        const auto draw_page = [&](std::size_t before) {
            for (; page_next < frame.page.size() && frame.page[page_next].before <= before; ++page_next) {
                const auto& piece = frame.page[page_next];
                const auto x = std::min(piece.clip[0],extent.width), y = std::min(piece.clip[1],extent.height);
                const VkRect2D clip{{static_cast<std::int32_t>(x),static_cast<std::int32_t>(y)},
                                    {std::min(piece.clip[2],extent.width-x),std::min(piece.clip[3],extent.height-y)}};
                if (!clip.extent.width || !clip.extent.height) continue;
                if (piece.grade) {
                    if (!grade_page) continue;
                    vkCmdEndRenderPass(command);
                    copy_window(page_copy.image.handle,page_copy.uploaded);
                    page_copy.uploaded = true;
                    begin_pass();  // starts empty: the page goes back first
                    Draw back{static_cast<std::uint32_t>(world_offset/sizeof(Vertex)),6};
                    back.pass = Pass::Overlay;
                    back.flags = Textured | OpaqueAlpha;
                    back.indexed = false;
                    vkCmdSetScissor(command,0,1,&scissor);
                    draw(back,{1,0,0,0,0,1,0,0,0,0,1,0,0,0,0,1},page_copy.image.descriptor);
                }
                vkCmdSetScissor(command,0,1,&clip);
                draw(piece.draw,{1,0,0,0,0,1,0,0,0,0,1,0,0,0,0,1},piece.grade ? page_copy.image.descriptor : VkDescriptorSet{});
            }
        };
        for (const auto i : to_hold) {
            // Drawn alone, so nothing that lies over the panel is in the copy.
            const auto& region = frame.camera_regions[i];
            const auto low = [](float v, std::uint32_t limit) {
                return static_cast<std::int32_t>(std::clamp(v,0.0f,static_cast<float>(limit)));
            };
            const VkOffset2D from{low(region.box[0],extent.width),low(region.box[1],extent.height)};
            const VkRect2D whole{from,{static_cast<std::uint32_t>(low(region.box[2]+1,extent.width)-from.x),
                                       static_cast<std::uint32_t>(low(region.box[3]+1,extent.height)-from.y)}};
            auto& one = *held_slot(region.hold);
            if (!whole.extent.width || !whole.extent.height) {
                one.key = 0;
                continue;
            }
            const VkClearRect area{whole,0,1};
            auto empty = attachments[0];
            if ((region.shows & 0x60u) != 0x60u) empty.clearValue.color = {};  // kept with its holes
            const VkClearAttachment blank[]{empty,attachments[1]};
            vkCmdClearAttachments(command,2,blank,1,&area);
            vkCmdSetScissor(command,0,1,&whole);
            if (!draw_comic_panel(i)) {
                vkCmdSetScissor(command,0,1,&whole);
                ink = region.ink;
                draw_world(region.camera,region.sky,i+1,region.shows,&region.looks,&region.background);
                ink = frame.ink;
                if (panel_needs_coverage(region.shows)) draw_comic_panel(i,true);
            }
            vkCmdEndRenderPass(command);
            copy_window(one.image.handle,one.uploaded);
            one.uploaded = true;
            begin_pass();
        }
        for (std::size_t i = 0; i < frame.camera_regions.size(); ++i) {
            draw_page(i);
            const auto& region = frame.camera_regions[i];
            if (region.x >= extent.width || region.y >= extent.height) continue;
            const VkRect2D clip{{static_cast<std::int32_t>(region.x),static_cast<std::int32_t>(region.y)},
                                {std::min(region.width,extent.width-region.x),
                                 std::min(region.height,extent.height-region.y)}};
            if (const auto kept = region.hold ? held_slot(region.hold) : held.end(); kept != held.end() && kept->uploaded) {
                // The saved window, moved and scaled with its panel.
                Matrix place{1,0,0,0,0,1,0,0,0,0,1,0,0,0,0,1};
                for (const std::size_t axis : {0u,1u}) {
                    const float size = static_cast<float>(axis ? extent.height : extent.width), sign = axis ? -1.0f : 1.0f;
                    const auto ndc = [&](float v) { return sign*(v/size*2-1); };
                    const float scale = (region.box[axis+2]-region.box[axis])/(kept->box[axis+2]-kept->box[axis]);
                    place[axis*5] = scale;
                    place[12+axis] = ndc(region.box[axis])-ndc(kept->box[axis])*scale;
                }
                Draw saved{static_cast<std::uint32_t>(world_offset/sizeof(Vertex)),6};
                saved.pass = Pass::Overlay;
                saved.flags = Textured | ((region.shows & 0x60u) == 0x60u ? OpaqueAlpha : 0u);
                saved.indexed = false;
                vkCmdSetScissor(command,0,1,&clip);
                draw(saved,place,kept->image.descriptor);
                continue;
            }
            const VkClearRect area{clip,0,1};
            if (draw_comic_panel(i)) continue; // preserve the other layers
            const bool whole = (region.shows & 0x60u) == 0x60u;
            vkCmdClearAttachments(command,whole ? 2 : 1,attachments+(whole ? 0 : 1),1,&area);
            vkCmdSetScissor(command,0,1,&clip);
            ink = region.ink;
            draw_world(region.camera,region.sky,i+1,region.shows,&region.looks,&region.background);
            ink = frame.ink;
            // Preserve the authored borders, holes and translucency.
            if (panel_needs_coverage(region.shows)) draw_comic_panel(i,true);
        }
        draw_page(frame.camera_regions.size());
        vkCmdSetScissor(command,0,1,&scissor);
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
        vkCmdEndRenderPass(command);
        copy_window(frozen_world.handle,frozen_uploaded);
        begin_pass();
    }
    const Matrix identity{1,0,0,0,0,1,0,0,0,0,1,0,0,0,0,1};
    if (use_frozen) {
        Draw backdrop{static_cast<std::uint32_t>(world_offset/sizeof(Vertex)),6};
        backdrop.pass = Pass::Overlay;
        backdrop.flags = Textured | OpaqueAlpha;
        backdrop.indexed = false;
        draw(backdrop,identity,frozen_world.descriptor);
    }
    if (frame.has_overlay && overlay.descriptor) {
        Draw hud{static_cast<std::uint32_t>(frame.vertex_count+frame.effects.size()),6};
        hud.pass = Pass::Overlay;
        hud.flags = Textured;
        hud.indexed = false;
        draw(hud,identity,overlay.descriptor);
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
        for (const auto& p : stamped) {
            const auto& picture = stamps.at(p.picture);
            if (p.alpha <= 0 || !picture.uploaded || !picture.image.descriptor) continue;
            const float wide = static_cast<float>(extent.width)/static_cast<float>(extent.height);
            const float cosine = std::cos(p.angle), sine = std::sin(p.angle);  // clockwise
            Matrix place = identity;
            place[0] = p.w*cosine;
            place[1] = -p.w*wide*sine;
            place[4] = p.h/wide*sine;
            place[5] = p.h*cosine;
            place[12] = 2*p.x-1;
            place[13] = 1-2*p.y;
            quad.flags = Textured;
            quad.tint = {1,1,1,p.alpha};
            draw(quad,place,picture.image.descriptor);
        }
        for (std::size_t i = 0; i < cards.size(); ++i) {
            if (i == VulkanViewport::kUnderFade) shade(fade);
            const auto& card = cards[i];
            const auto& p = card.pose;
            if (p.alpha <= 0 || !card.uploaded || !card.image.descriptor) continue;
            shade(p.dim*p.alpha);
            Matrix place = identity;  // from the whole window to the card's rectangle
            place[0] = p.w;
            place[5] = p.h;
            place[12] = 2*p.x+p.w-1;
            place[13] = 1-2*p.y-p.h;
            quad.flags = Textured;
            quad.tint = {1,1,1,p.alpha};
            draw(quad,place,card.image.descriptor);
        }
    }
    if (wipe.mode) {
        Draw shadow{static_cast<std::uint32_t>(world_offset/sizeof(Vertex)),6};
        shadow.pass = Pass::Overlay;
        shadow.flags = kWipe;
        shadow.indexed = false;
        shadow.tint = {wipe.amount,static_cast<float>(wipe.mode),wipe.seconds,
                       static_cast<float>(extent.width)/static_cast<float>(extent.height)};
        draw(shadow,identity);
    }
    vkCmdEndRenderPass(command);
    frame_timing_probe.other("swapchain_pass");
    if (hdr) {
        image_barrier(image,VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                      VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                      VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,VK_ACCESS_SHADER_READ_BIT);
        image_barrier(swap_images[image_index],VK_IMAGE_LAYOUT_UNDEFINED,VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                      VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                      0,VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
        enhanced->to_hdr_screen(hdr_frame.view,swap_views[image_index]);
        image_barrier(swap_images[image_index],VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                      VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                      VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,0);
    } else if (scaled) {
        image_barrier(image,VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                      VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,
                      VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,VK_ACCESS_TRANSFER_READ_BIT);
        if (capture) {
            VkBufferImageCopy copy{};
            copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};
            copy.imageExtent = {extent.width,extent.height,1};
            vkCmdCopyImageToBuffer(command,image,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,readback.handle,1,&copy);
        }
        const auto screen = swap_images[image_index];
        image_barrier(screen,VK_IMAGE_LAYOUT_UNDEFINED,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                      VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,VK_ACCESS_TRANSFER_WRITE_BIT);
        const VkClearColorValue black{{0,0,0,1}};
        const VkImageSubresourceRange whole{VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
        vkCmdClearColorImage(command,screen,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,&black,1,&whole);
        image_barrier(screen,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                      VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,
                      VK_ACCESS_TRANSFER_WRITE_BIT,VK_ACCESS_TRANSFER_WRITE_BIT);
        const auto place = fitted();
        VkImageBlit part{};
        part.srcSubresource = part.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};
        part.srcOffsets[1] = {static_cast<std::int32_t>(extent.width),static_cast<std::int32_t>(extent.height),1};
        part.dstOffsets[0] = {place.offset.x,place.offset.y,0};
        part.dstOffsets[1] = {place.offset.x+static_cast<std::int32_t>(place.extent.width),
                              place.offset.y+static_cast<std::int32_t>(place.extent.height),1};
        vkCmdBlitImage(command,image,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,screen,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       1,&part,VK_FILTER_LINEAR);
        image_barrier(screen,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                      VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,VK_ACCESS_TRANSFER_WRITE_BIT,0);
    } else if (capture) {
        image_barrier(image,VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                      VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,
                      VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,VK_ACCESS_TRANSFER_READ_BIT);
        VkBufferImageCopy copy{};
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};
        copy.imageExtent = {extent.width,extent.height,1};
        vkCmdCopyImageToBuffer(command,image,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,readback.handle,1,&copy);
        image_barrier(image,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                      VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,VK_ACCESS_TRANSFER_READ_BIT,0);
    } else {
        image_barrier(image,VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                      VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                      VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,0);
    }
    frame_timing_probe.other("output_blit_capture");
    check(vkEndCommandBuffer(command),"Finish Vulkan frame");
    const auto recorded = clock::now();
    frame_timing_probe.other("vkEndCommandBuffer");
    check(vkResetFences(device,1,&frame_fence),"Reset Vulkan frame fence");
    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    if (scaled && !hdr) wait_stage |= VK_PIPELINE_STAGE_TRANSFER_BIT;
    auto submit = info<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
    submit.waitSemaphoreCount = submit.commandBufferCount = submit.signalSemaphoreCount = 1;
    submit.pWaitSemaphores = &acquired;
    submit.pWaitDstStageMask = &wait_stage;
    submit.pCommandBuffers = &command;
    submit.pSignalSemaphores = &rendered[image_index];
    {
        const CostSpan waiting("gpu_submit");
        check(vkQueueSubmit(queue,1,&submit,frame_fence),"Submit Vulkan frame");
        frame_timing_probe.mark(frame_timing_probe.sample.submit);
    }
    for (const auto& upload : scene_uploads) textures[upload.slot].uploaded = true;
    scene_uploads.clear();
    if (overlay_pending) {
        overlay_pending = false;
        overlay_uploaded = true;
    }
    if (refresh_frozen) frozen_valid = frozen_uploaded = true;
    auto present = info<VkPresentInfoKHR>(VK_STRUCTURE_TYPE_PRESENT_INFO_KHR);
    present.waitSemaphoreCount = present.swapchainCount = 1;
    present.pWaitSemaphores = &rendered[image_index];
    present.pSwapchains = &swapchain;
    present.pImageIndices = &image_index;
    const auto result = [&] {
        const CostSpan waiting("present");
        return vkQueuePresentKHR(queue,&present);
    }();
    if (result == VK_ERROR_OUT_OF_DATE_KHR) {
        requested = {};
        return false;
    }
    if (result == VK_SUBOPTIMAL_KHR || acquire == VK_SUBOPTIMAL_KHR) recheck_surface = true;
    if (result != VK_SUBOPTIMAL_KHR) check(result,"Present Vulkan frame");
    timing.wait = ms(started,waited);
    timing.upload = ms(waited,uploaded);
    timing.record = ms(uploaded,recorded);
    timing.present = ms(recorded,clock::now());
    frame_timing_probe.end(frame.draws.size());
    timing.draws = frame.draws.size();
    timing.vertex_bytes = copied_vertices*sizeof(Vertex);
    if (capture) {
        {
            const CostSpan waiting("gpu_wait");
            check(vkWaitForFences(device,1,&frame_fence,VK_TRUE,UINT64_MAX),"Read Vulkan frame");
        }
        capture->width = extent.width;
        capture->height = extent.height;
        const auto* first = static_cast<const std::uint8_t*>(readback.mapped);
        capture->bgra.assign(first,first+static_cast<std::size_t>(image_bytes));
        if (color_format == VK_FORMAT_R8G8B8A8_UNORM || color_format == VK_FORMAT_R8G8B8A8_SRGB)
            for (std::size_t i = 0; i < capture->bgra.size(); i += 4) std::swap(capture->bgra[i],capture->bgra[i+2]);
    }
    return true;
}

VulkanViewport::VulkanViewport(HWND window,bool enhanced,bool safe) : state_(std::make_unique<State>()) {
    state_->init(window,enhanced,safe);
}
VulkanViewport::~VulkanViewport() = default;

void VulkanViewport::set_scene(const std::vector<std::uint32_t>& indices,
                               const std::vector<SceneImage>& textures,
                               Viewport::Geometry* prepared, std::size_t vertex_count) {
    state_->set_scene(indices,textures,static_cast<VulkanViewport::Geometry*>(prepared),vertex_count);
}

VulkanViewport::AdapterInfo VulkanViewport::adapter_info() const { return state_->adapter; }
std::optional<std::array<unsigned char,16>> VulkanViewport::nvidia_uuid() const {
    return state_->nv_uuid;
}
void VulkanViewport::release_game_scene() {
    // set_scene waits for the previous frame, including readback and staging.
    state_->set_scene({},{},nullptr,0);
    if (state_->scene_uploads.empty()) state_->destroy(state_->scene_staging);
    state_->destroy(state_->readback);
    if (state_->enhanced) state_->enhanced->release_frame_targets();
}
bool VulkanViewport::upload_ahead(const std::vector<SceneImage>& textures, std::size_t budget, std::size_t max_images) {
    return state_->upload_ahead(textures,budget,max_images);
}

std::shared_ptr<Viewport::Geometry> VulkanViewport::prepare_geometry(
    const std::vector<Vertex>& vertices, const std::vector<std::uint32_t>& indices,
    std::size_t extra_vertices, std::size_t extra_indices) {
    auto result = std::make_shared<Geometry>(*state_);
    state_->make_buffer(result->vertices,std::max<std::size_t>(1,vertices.size()+extra_vertices)*sizeof(Vertex),
                        VK_BUFFER_USAGE_VERTEX_BUFFER_BIT|VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    state_->make_buffer(result->indices,std::max<std::size_t>(1,indices.size()+extra_indices)*sizeof(std::uint32_t),
                        VK_BUFFER_USAGE_INDEX_BUFFER_BIT|VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    if (!vertices.empty()) std::memcpy(result->vertices.mapped,vertices.data(),vertices.size()*sizeof(Vertex));
    if (!indices.empty()) std::memcpy(result->indices.mapped,indices.data(),indices.size()*sizeof(std::uint32_t));
    result->index_count = indices.size();
    return result;
}

void VulkanViewport::set_graphics(unsigned samples, bool vsync) {
    if (state_->safe_graphics) {samples=1;vsync=true;}
    if (samples == state_->requested_samples && vsync == state_->vsync) return;
    state_->requested_samples = samples;
    state_->vsync = vsync;
    state_->requested = {};
}

unsigned VulkanViewport::supported_samples() const { return state_->sample_support; }
unsigned VulkanViewport::active_samples() const { return state_->samples; }
bool VulkanViewport::vsync_active() const { return !state_->immediate_active; }
bool VulkanViewport::can_disable_vsync() const { return state_->immediate_available; }
bool VulkanViewport::stencil() const { return state_->has_stencil; }

bool VulkanViewport::enhanced_available() const { return state_->enhanced != nullptr; }
bool VulkanViewport::hdr_available() const { return state_->hdr_offered; }
bool VulkanViewport::prepare_surface(std::uint32_t width, std::uint32_t height) {
    return state_->resize(width,height);
}

void VulkanViewport::set_hdr(bool on) {
    if (on == state_->hdr_wanted) return;
    state_->hdr_wanted = on;
    if (on != state_->hdr && (!on || state_->hdr_offered)) state_->requested = {};
}
bool VulkanViewport::rays_available() const { return state_->enhanced && state_->enhanced->rays; }

void VulkanViewport::set_overlay(const format::DdsImage& image) { state_->set_overlay(image); }

void VulkanViewport::set_wipe(const Wipe& wipe) { state_->wipe = wipe; }
void VulkanViewport::set_card(std::size_t card, const format::DdsImage& image) { state_->set_card(state_->cards.at(card),image); }
void VulkanViewport::set_card_pose(std::size_t card, const CardPose& pose) { state_->cards.at(card).pose = pose; }
void VulkanViewport::set_stamp(std::size_t picture, const format::DdsImage& image) { state_->set_card(state_->stamps.at(picture),image); }
void VulkanViewport::place_stamps(std::vector<Stamp> places) { state_->stamp_places = std::move(places); }
void VulkanViewport::set_fade(float amount) { state_->fade = amount; }

void VulkanViewport::window_changed() { state_->requested = {}; }

void VulkanViewport::invalidate_frozen_world() { state_->frozen_valid = false; }

bool VulkanViewport::has_frozen_world(std::uint32_t width, std::uint32_t height) const {
    return state_->frozen_valid && state_->requested.width == width && state_->requested.height == height;
}
VulkanViewport::Timing VulkanViewport::last_timing() const { return state_->timing; }

bool VulkanViewport::render(std::uint32_t width, std::uint32_t height, const Frame& frame, Capture* capture) {
    return state_->resize(width,height) && state_->render(frame,capture);
}

}  // namespace openusm::render

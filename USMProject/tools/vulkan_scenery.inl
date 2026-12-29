// Distant districts for the option "DISTANCIA DE DIBUJADO". Included by
// vulkan_viewport.cpp, after State. NATIVE: retail draws nothing past 167 m but
// the boxes of the far city.
//
// Each district is one Scenery: its vertices, their bare positions (the second
// stream of the remastered picture) and its indices in one buffer of the card,
// never rewritten. A worker fills it in system memory; frames copy it in chunks.
// Distant pictures share a reduced base level. Only buildings get a mip chain.
// Identical pictures can be shared across districts with the same mip policy.

struct SceneryStaging {
    explicit SceneryStaging(VulkanViewport::State& state) : owner(state) {}
    ~SceneryStaging() { owner.retire({buffer,{},{},{}}); }
    SceneryStaging(const SceneryStaging&) = delete;
    SceneryStaging& operator=(const SceneryStaging&) = delete;
    VulkanViewport::State& owner;
    Buffer buffer;
};

struct SceneryTexture {
    explicit SceneryTexture(VulkanViewport::State& state) : owner(state) {}
    ~SceneryTexture() {
        if (image.handle) owner.retire({{},{},image,slot});
    }
    SceneryTexture(const SceneryTexture&) = delete;
    SceneryTexture& operator=(const SceneryTexture&) = delete;
    VulkanViewport::State& owner;
    Image image;
    std::uint32_t slot = 0;
    VkExtent2D size{};
    std::vector<VkDeviceSize> levels;  // offsets in `from`, until it is on the card
    std::shared_ptr<SceneryStaging> from;
    std::uint64_t key = 0;
};

struct VulkanScenery : Scenery {
    explicit VulkanScenery(VulkanViewport::State& state) : owner(state) {}
    ~VulkanScenery() { owner.retire({buffer,accel_storage,{},0,accel}); }
    VulkanScenery(const VulkanScenery&) = delete;
    VulkanScenery& operator=(const VulkanScenery&) = delete;
    VulkanViewport::State& owner;
    Buffer buffer;
    VkDeviceSize positions = 0, indices = 0, bytes = 0;
    std::uint32_t vertex_count = 0, solid = 0;  // the first `solid` indices throw shadows
    std::vector<std::shared_ptr<SceneryTexture>> textures;
    std::shared_ptr<SceneryStaging> from;
    VkDeviceSize copied = 0;
    bool queued = false, resident = false, paced = false;
    // Sun shadows of the remastered picture.
    VkAccelerationStructureKHR accel{};
    Buffer accel_storage;
    VkDeviceAddress accel_address{};
};

void VulkanViewport::State::retire(RetiredScenery item) {
    const SceneryGuard lock(scenery_mutex);
    scenery_retired.push_back(item);
}

// After the fence of the last frame: nothing on the card uses them any more.
void VulkanViewport::State::free_retired_scenery(bool flush) {
    // A teleport or a distance change can retire hundreds of images at once.
    // Keep the slots reserved until each descriptor has actually been released.
    constexpr std::size_t per_frame = 48;
    std::vector<RetiredScenery> gone;
    const SceneryGuard lock(scenery_mutex);
    if (flush || scenery_retired.size() <= per_frame) gone.swap(scenery_retired);
    else {
        const auto first = scenery_retired.end()-per_frame;
        gone.assign(first,scenery_retired.end());
        scenery_retired.erase(first,scenery_retired.end());
    }
    for (auto& item : gone) {
        if (item.accel) vkDestroyAccelerationStructureKHR(device,item.accel,nullptr);
        destroy(item.first);
        destroy(item.second);
        if (!item.image.handle) continue;
        scenery_texture_bytes -= item.image.bytes;
        vkFreeDescriptorSets(device,scenery_pool,1,&item.image.descriptor);
        vkDestroyImageView(device,item.image.view,nullptr);
        vkDestroyImage(device,item.image.handle,nullptr);
        if (item.image.page == kNoTexturePage) vkFreeMemory(device,item.image.memory,nullptr);
        else {
            auto& page = scenery_pages[item.image.page];
            page.occupied.erase(item.image.page_offset);
            if (page.occupied.empty()) {
                vkFreeMemory(device,page.memory,nullptr);
                page = {};
            }
        }
        scenery_descriptors[item.slot] = {};
        scenery_free.push_back(item.slot);
    }
}

void VulkanViewport::State::release_scenery() {
    scenery_queue.clear();
    free_retired_scenery(true);
    for (const auto& page : scenery_pages) vkFreeMemory(device,page.memory,nullptr);
    vkDestroyDescriptorPool(device,scenery_pool,nullptr);
}

// The caller holds scenery_mutex.
void VulkanViewport::State::make_scenery_image(Image& image, VkExtent2D size, std::uint32_t levels) {
    auto create = info<VkImageCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO);
    create.imageType = VK_IMAGE_TYPE_2D;
    create.format = VK_FORMAT_R8G8B8A8_UNORM;
    create.extent = {size.width,size.height,1};
    create.mipLevels = levels;
    create.arrayLayers = 1;
    create.samples = VK_SAMPLE_COUNT_1_BIT;
    create.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT|VK_IMAGE_USAGE_SAMPLED_BIT;
    check(vkCreateImage(device,&create,nullptr,&image.handle),"Create distant texture");
    VkMemoryRequirements needs{};
    vkGetImageMemoryRequirements(device,image.handle,&needs);
    const auto type = memory_type(needs.memoryTypeBits,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    auto allocation = info<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
    allocation.memoryTypeIndex = type;
    if (needs.size > kTexturePageBytes/2) {
        allocation.allocationSize = needs.size;
        check(vkAllocateMemory(device,&allocation,nullptr,&image.memory),"Allocate distant texture");
        check(vkBindImageMemory(device,image.handle,image.memory,0),"Bind distant texture");
    } else {
        auto at = scenery_pages.size();
        VkDeviceSize offset = 0;
        for (std::size_t i = 0; i < scenery_pages.size(); ++i) {
            const auto& page = scenery_pages[i];
            if (!page.memory) {
                if (at == scenery_pages.size()) at = i;
                continue;
            }
            const auto room = page.type == type ? page.first_fit(needs.size,needs.alignment) : std::nullopt;
            if (!room) continue;
            at = i;
            offset = *room;
            break;
        }
        if (at == scenery_pages.size()) scenery_pages.emplace_back();
        auto& page = scenery_pages[at];
        if (!page.memory) {
            allocation.allocationSize = kTexturePageBytes;
            check(vkAllocateMemory(device,&allocation,nullptr,&page.memory),"Allocate distant texture page");
            page.type = type;
        }
        page.occupied.emplace(offset,needs.size);
        image.page = at;
        image.page_offset = offset;
        check(vkBindImageMemory(device,image.handle,page.memory,offset),"Bind distant texture to its page");
    }
    image.bytes = needs.size;
    image.mods_levels = levels;
    image.view = make_view(image.handle,VK_FORMAT_R8G8B8A8_UNORM,VK_IMAGE_ASPECT_COLOR_BIT);
}

namespace {
// Half the size on each side that still can be halved; the average of four texels.
format::DdsImage halved(const format::DdsImage& from) {
    format::DdsImage out;
    out.width = std::max(1u,from.width/2);
    out.height = std::max(1u,from.height/2);
    out.row_stride = std::size_t{out.width}*4;
    out.rgba.resize(out.row_stride*out.height);
    for (std::uint32_t y = 0; y < out.height; ++y)
        for (std::uint32_t x = 0; x < out.width; ++x) {
            const std::uint32_t x0 = std::min(x*2,from.width-1), x1 = std::min(x*2+1,from.width-1);
            const std::uint32_t y0 = std::min(y*2,from.height-1), y1 = std::min(y*2+1,from.height-1);
            for (std::size_t c = 0; c < 4; ++c) {
                const auto at = [&](std::uint32_t px, std::uint32_t py) {
                    return static_cast<unsigned>(from.rgba[(std::size_t{py}*from.width+px)*4+c]); };
                out.rgba[(std::size_t{y}*out.width+x)*4+c] =
                    static_cast<std::uint8_t>((at(x0,y0)+at(x1,y0)+at(x0,y1)+at(x1,y1)+2)/4);
            }
        }
    return out;
}
std::uint64_t picture_key(const format::DdsImage& image) {
    std::uint64_t key = 1469598103934665603ull^(std::uint64_t{image.width}<<32|image.height);
    std::size_t i = 0;
    for (; i+8 <= image.rgba.size(); i += 8) {
        std::uint64_t word;
        std::memcpy(&word,image.rgba.data()+i,8);
        key = (key^word)*1099511628211ull;
        key ^= key>>29;
    }
    for (; i < image.rgba.size(); ++i) key = (key^image.rgba[i])*1099511628211ull;
    return key;
}
}  // namespace

std::shared_ptr<VulkanScenery> VulkanViewport::State::prepare_scenery(const SceneryModel& model) {
    if (model.vertices.empty() || model.indices.empty()) return nullptr;
    auto out = std::make_shared<VulkanScenery>(*this);
    std::vector<std::vector<format::DdsImage>> fresh;  // levels of the pictures nobody had
    std::vector<std::shared_ptr<SceneryTexture>> owners;
    std::vector<std::uint64_t> keys;
    for (std::size_t i = 0; i < model.pictures.size(); ++i)
        keys.push_back(picture_key(*model.pictures[i]) ^ (model.mipmapped[i] ? (std::uint64_t{1} << 63) : 0));
    std::vector<bool> known(keys.size());
    {
        const SceneryGuard lock(scenery_mutex);
        out->textures.resize(keys.size());
        for (std::size_t i = 0; i < keys.size(); ++i) {
            const auto found = scenery_textures.find(keys[i]);
            if (found != scenery_textures.end()) out->textures[i] = found->second.lock();
            known[i] = out->textures[i] != nullptr;
        }
    }
    std::map<std::uint64_t,std::size_t> mine;  // equal pictures of this same district
    for (std::size_t i = 0; i < keys.size(); ++i) {
        if (known[i] || !mine.emplace(keys[i],i).second) continue;
        std::vector<format::DdsImage> levels;
        const auto& full = *model.pictures[i];
        if (std::max(full.width,full.height) > 32) levels.push_back(halved(full));
        else levels.push_back(full);
        while (model.mipmapped[i] && std::max(levels.back().width,levels.back().height) > 1)
            levels.push_back(halved(levels.back()));
        auto texture = std::make_shared<SceneryTexture>(*this);
        texture->key = keys[i];
        texture->size = {levels.front().width,levels.front().height};
        fresh.push_back(std::move(levels));
        owners.push_back(texture);
        out->textures[i] = std::move(texture);
    }
    for (std::size_t i = 0; i < keys.size(); ++i)
        if (!out->textures[i]) out->textures[i] = out->textures[mine.at(keys[i])];

    const auto vertex_bytes = model.vertices.size()*sizeof(Vertex), position_bytes = model.vertices.size()*sizeof(std::array<float,3>);
    out->positions = vertex_bytes;
    out->indices = vertex_bytes+position_bytes;
    out->bytes = out->indices+model.indices.size()*sizeof(std::uint32_t);
    out->vertex_count = static_cast<std::uint32_t>(model.vertices.size());
    out->solid = static_cast<std::uint32_t>(model.solid);
    VkDeviceSize staged = out->bytes;
    for (std::size_t i = 0; i < fresh.size(); ++i)
        for (const auto& level : fresh[i]) {
            owners[i]->levels.push_back(staged);
            staged += level.rgba.size();
        }
    auto staging = std::make_shared<SceneryStaging>(*this);
    make_buffer(staging->buffer,staged,VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    auto* to = static_cast<std::uint8_t*>(staging->buffer.mapped);
    std::memcpy(to,model.vertices.data(),vertex_bytes);
    auto* bare = to+out->positions;
    for (std::size_t i = 0; i < model.vertices.size(); ++i)
        std::memcpy(bare+i*sizeof(std::array<float,3>),&model.vertices[i],sizeof(std::array<float,3>));
    std::memcpy(to+out->indices,model.indices.data(),model.indices.size()*sizeof(std::uint32_t));
    for (std::size_t i = 0; i < fresh.size(); ++i)
        for (std::size_t k = 0; k < fresh[i].size(); ++k)
            std::memcpy(to+owners[i]->levels[k],fresh[i][k].rgba.data(),fresh[i][k].rgba.size());
    out->from = staging;

    auto create = info<VkBufferCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO);
    create.size = out->bytes;
    create.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT|VK_BUFFER_USAGE_INDEX_BUFFER_BIT|VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    const bool traced = scenery_rays;
    if (traced) create.usage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT|
                                VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;
    check(vkCreateBuffer(device,&create,nullptr,&out->buffer.handle),"Create distant district buffer");
    VkMemoryRequirements needs{};
    vkGetBufferMemoryRequirements(device,out->buffer.handle,&needs);
    auto address = info<VkMemoryAllocateFlagsInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO);
    address.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
    auto allocation = info<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
    allocation.pNext = traced ? &address : nullptr;
    allocation.allocationSize = needs.size;
    allocation.memoryTypeIndex = memory_type(needs.memoryTypeBits,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    check(vkAllocateMemory(device,&allocation,nullptr,&out->buffer.memory),"Allocate distant district buffer");
    check(vkBindBufferMemory(device,out->buffer.handle,out->buffer.memory,0),"Bind distant district buffer");
    out->buffer.size = needs.size;

    // Do not hold the frame's retirement lock throughout a whole district's
    // image allocations. Only one picture needs to be published at a time.
    {
        const SceneryGuard lock(scenery_mutex);
        if (!scenery_pool) {
            const VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,kSceneryTextures};
            auto pool = info<VkDescriptorPoolCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO);
            pool.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
            pool.maxSets = kSceneryTextures;
            pool.poolSizeCount = 1;
            pool.pPoolSizes = &size;
            check(vkCreateDescriptorPool(device,&pool,nullptr,&scenery_pool),"Create distant texture pool");
            scenery_descriptors.resize(kSceneryTextures);
            for (std::uint32_t i = kSceneryTextures; i-- > 0;) scenery_free.push_back(i);
        }
    }
    for (std::size_t i = 0; i < owners.size(); ++i) {
        const SceneryGuard lock(scenery_mutex);
        auto& texture = *owners[i];
        if (scenery_free.empty()) throw std::runtime_error("Too many distant textures");
        texture.slot = scenery_free.back();
        scenery_free.pop_back();
        make_scenery_image(texture.image,texture.size,static_cast<std::uint32_t>(fresh[i].size()));
        scenery_texture_bytes += texture.image.bytes;
        texture.from = staging;
        auto sets = info<VkDescriptorSetAllocateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO);
        sets.descriptorPool = scenery_pool;
        sets.descriptorSetCount = 1;
        sets.pSetLayouts = &texture_layout;
        check(vkAllocateDescriptorSets(device,&sets,&texture.image.descriptor),"Allocate distant texture descriptor");
        const VkDescriptorImageInfo sampled{mods_sampler,texture.image.view,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        auto write = info<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
        write.dstSet = texture.image.descriptor;
        write.descriptorCount = 1;
        write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        write.pImageInfo = &sampled;
        vkUpdateDescriptorSets(device,1,&write,0,nullptr);
        scenery_descriptors[texture.slot] = {texture.image.descriptor,texture.image.view};
        scenery_textures[texture.key] = owners[i];
    }
    return out;
}

// At the start of a frame's commands.
void VulkanViewport::State::record_scenery_uploads() {
    // Blocks invalidated before their first draw no longer need a transfer.
    // A shared texture retains its own staging reference until its last user.
    while (!scenery_queue.empty() && scenery_queue.front().use_count() == 1)
        scenery_queue.erase(scenery_queue.begin());
    if (scenery_queue.empty()) return;
    auto& item = *scenery_queue.front();
    // Near geometry and HUD uploads already ran. In interactive mode bound
    // the remaining work by bytes and image count. A single large image can
    // exceed the budget, but we always finish its mip chain in one transition.
    constexpr VkDeviceSize budget = 2u << 20;
    const auto remaining = item.bytes - item.copied;
    const auto chunk = item.paced ? std::min(remaining,budget) : remaining;
    if (chunk) {
        const VkBufferCopy part{item.copied,item.copied,chunk};
        vkCmdCopyBuffer(command,item.from->buffer.handle,item.buffer.handle,1,&part);
        item.copied += chunk;
    }
    VkDeviceSize used = chunk;
    bool complete = item.copied == item.bytes;
    std::vector<SceneryTexture*> pictures;
    if (complete) {
        for (const auto& texture : item.textures) {
            if (!texture->from || std::find(pictures.begin(),pictures.end(),texture.get()) != pictures.end()) continue;
            if (item.paced && used && (pictures.size() >= 32 || used + texture->image.bytes > budget)) {
                complete = false;
                break;
            }
            used += texture->image.bytes;
            pictures.push_back(texture.get());
        }
    }
    std::vector<VkImageMemoryBarrier> turns;
    for (const auto* picture : pictures) {
        turns.push_back(texture_transition(picture->image.handle,VK_IMAGE_LAYOUT_UNDEFINED,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                           0,VK_ACCESS_TRANSFER_WRITE_BIT));
        turns.back().subresourceRange.levelCount = VK_REMAINING_MIP_LEVELS;
    }
    if (!turns.empty())
        vkCmdPipelineBarrier(command,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,nullptr,0,nullptr,
                             static_cast<std::uint32_t>(turns.size()),turns.data());
    for (auto* picture : pictures) {
        std::vector<VkBufferImageCopy> levels;
        for (std::uint32_t k = 0; k < picture->levels.size(); ++k) {
            VkBufferImageCopy one{};
            one.bufferOffset = picture->levels[k];
            one.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT,k,0,1};
            one.imageExtent = {std::max(1u,picture->size.width>>k),std::max(1u,picture->size.height>>k),1};
            levels.push_back(one);
        }
        vkCmdCopyBufferToImage(command,picture->from->buffer.handle,picture->image.handle,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                               static_cast<std::uint32_t>(levels.size()),levels.data());
    }
    for (auto& turn : turns) {
        turn = texture_transition(turn.image,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                  VK_ACCESS_TRANSFER_WRITE_BIT,VK_ACCESS_SHADER_READ_BIT);
        turn.subresourceRange.levelCount = VK_REMAINING_MIP_LEVELS;
    }
    auto written = info<VkMemoryBarrier>(VK_STRUCTURE_TYPE_MEMORY_BARRIER);
    written.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    written.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT;
    vkCmdPipelineBarrier(command,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,0,1,&written,0,nullptr,
                         static_cast<std::uint32_t>(turns.size()),turns.data());
    // The last reference to the staging memory retires it: freed after this frame.
    for (auto* picture : pictures) {
        scenery_fresh.push_back(picture->slot);
        picture->from.reset();
        picture->levels.clear();
    }
    if (complete) {
        item.from.reset();
        item.resident = true;
        scenery_queue.erase(scenery_queue.begin());
    }
}

std::shared_ptr<Scenery> VulkanViewport::prepare_scenery(const SceneryModel& model) { return state_->prepare_scenery(model); }
void VulkanViewport::upload_scenery(const std::shared_ptr<Scenery>& item, bool paced) {
    auto mesh = std::dynamic_pointer_cast<VulkanScenery>(item);
    if (!mesh || mesh->queued) return;
    mesh->paced = paced;
    mesh->queued = true;
    state_->scenery_queue.push_back(mesh);
}
std::uint32_t VulkanViewport::scenery_texture(const Scenery& item, std::size_t picture) const {
    return kSceneryPicture|static_cast<const VulkanScenery&>(item).textures.at(picture)->slot;
}
std::size_t VulkanViewport::scenery_bytes(const Scenery& item) const {
    const auto& mesh = static_cast<const VulkanScenery&>(item);
    return static_cast<std::size_t>(mesh.bytes+mesh.accel_storage.size);
}
std::size_t VulkanViewport::scenery_picture_bytes() const {
    const SceneryGuard lock(state_->scenery_mutex);
    return static_cast<std::size_t>(state_->scenery_texture_bytes);
}
bool VulkanViewport::scenery_resident(const Scenery& item) const { return static_cast<const VulkanScenery&>(item).resident; }

// Members of Enhanced: one frame of the remastered picture.

    struct View {
        VkRect2D window, area;  // in the window, and at the render size
        Matrix camera, sky;
        std::size_t region = 0;
        unsigned shows=0x7f; // script visibility per camera
        int slot = -1;         // of `own`
        bool spoiled = false;  // laid over by a later camera, and no slot left
        const Past* before = nullptr;  // the same camera, one frame ago
    };
    std::vector<View> views;
    std::vector<VkImageView> old_views;  // of the last frame; the fence has passed
    std::uint32_t solid_draws = 0, moving_draws = 0;
    // all three caches are per viewport or per invocation.
    // Static entries follow the Enhanced::revision contract in render/frame.h.
    struct FrameCpuCache {
        bool enabled = [] {
            const auto* flag = std::getenv("OPENUSM_TEST_CPU_CACHE");
            return flag && flag[0]=='1' && !flag[1];
        }();
        const std::vector<Draw>* owner = nullptr;
        std::uint64_t revision = 0;
        std::uint32_t count = 0;
        std::size_t textures = 0;
        std::size_t frames = 0, solids = 0, previous = 0;
        std::size_t draw_bytes = 0, previous_bytes = 0, calls_saved = 0;
    } frame_cpu_cache;
    // NATIVE, diagnostic output only. File/console flushes can
    // block the rendering thread. Keep the measured run free of those
    // writes without changing the timestamps or the cache's own behavior.
    struct FrameTimingReport {
        using Totals = std::map<std::string,double>;
        struct Counters {
            std::size_t frames, solids, bytes, previous, previous_bytes, saved;
        };
        const bool delayed = std::getenv("OPENUSM_TEST_PROFILE") != nullptr;
        std::vector<Totals> samples;
        std::vector<Counters> counters;
        static void print_gpu(const Totals& sums) {
            std::printf("VULKAN_GPU_MS");
            for (const auto& value : sums) std::printf(" %s=%.2f",value.first.c_str(),value.second/120.0);
            std::printf("\n");
        }
        static void print_cpu(const Counters& values) {
            std::printf("TEST_CPU_CACHE frames=%zu solid_hits=%zu draw_bytes=%zu equal_lists=%zu previous_bytes=%zu saved_queries=%zu\n",
                        values.frames,values.solids,values.bytes,values.previous,values.previous_bytes,values.saved);
        }
        void gpu(Totals& sums) {
            if (delayed && samples.size()<128u) samples.emplace_back().swap(sums);
            else { print_gpu(sums); std::fflush(stdout); }
        }
        void cpu(const FrameCpuCache& current) {
            const Counters values{current.frames,current.solids,current.draw_bytes,current.previous,
                                  current.previous_bytes,current.calls_saved};
            if (delayed && counters.size()<128u) counters.push_back(values);
            else print_cpu(values);
        }
        ~FrameTimingReport() {
            for (const auto& sample : samples) print_gpu(sample);
            for (const auto& values : counters) print_cpu(values);
            if (!samples.empty() || !counters.empty()) std::fflush(stdout);
        }
    } frame_timing_report;

    static Matrix inverse(const Matrix& m) {
        std::array<double,16> a{}, r{};
        for (std::size_t i = 0; i < 16; ++i) a[i] = static_cast<double>(m[i]);
        const auto minor3 = [&](std::size_t row, std::size_t col) {
            std::array<double,9> t{};
            std::size_t n = 0;
            for (std::size_t c = 0; c < 4; ++c) for (std::size_t k = 0; k < 4; ++k)
                if (c != col && k != row) t[n++] = a[c*4+k];
            return t[0]*(t[4]*t[8]-t[5]*t[7])-t[3]*(t[1]*t[8]-t[2]*t[7])+t[6]*(t[1]*t[5]-t[2]*t[4]);
        };
        double det = 0;
        for (std::size_t c = 0; c < 4; ++c) det += (c%2 ? -1 : 1)*a[c*4]*minor3(0,c);
        if (std::abs(det) < 1e-30) return {1,0,0,0,0,1,0,0,0,0,1,0,0,0,0,1};
        for (std::size_t c = 0; c < 4; ++c) for (std::size_t k = 0; k < 4; ++k)
            r[k*4+c] = ((c+k)%2 ? -1 : 1)*minor3(k,c)/det;
        Matrix out{};
        for (std::size_t i = 0; i < 16; ++i) out[i] = static_cast<float>(r[i]);
        return out;
    }
    void stamp(const char* name) {
        if (stamp_names.size() >= kGpuStampCount) return;
        vkCmdWriteTimestamp(s.command,VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,stamps,static_cast<std::uint32_t>(stamp_names.size()));
        stamp_names.push_back(name);
    }
    double read_stamps(bool measure) {
        static const bool report = std::getenv("OPENUSM_GPU_TIMES") != nullptr;
        const auto count = stamp_names.size();
        double elapsed = 0;
        if (count > 1 && (measure || report)) {
            std::array<std::uint64_t,kGpuStampCount> ticks{};
            if (vkGetQueryPoolResults(s.device,stamps,0,static_cast<std::uint32_t>(count),
                                      count*sizeof(ticks[0]),ticks.data(),sizeof(ticks[0]),
                                      VK_QUERY_RESULT_64_BIT) == VK_SUCCESS && ticks[count-1] >= ticks[0]) {
                elapsed = static_cast<double>(ticks[count-1]-ticks[0])*tick_ms;
                if (report) {
                    for (std::size_t i = 1; i < count; ++i)
                        stamp_sum[stamp_names[i]] += static_cast<double>(ticks[i]-ticks[i-1])*tick_ms;
                    stamp_sum["~total"] += elapsed;
                    if (++stamp_frames == 120) {
                        frame_timing_report.gpu(stamp_sum);
                        stamp_sum.clear();
                        stamp_frames = 0;
                    }
                }
            }
        }
        stamp_names.clear();
        vkCmdResetQueryPool(s.command,stamps,0,kGpuStampCount);
        return elapsed;
    }

    // ---- geometry -----------------------------------------------------------
    void copy_geometry(const Frame& f, bool all) {
        const auto world = f.vertex_count*sizeof(Vertex), extra = f.effects.size()*sizeof(Vertex);
        const VkBufferUsageFlags traced = rays ? static_cast<VkBufferUsageFlags>(
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR) : 0u;
        const auto old = gpu_vertices.handle, old_indices = gpu_indices.handle;
        gpu_buffer(gpu_vertices,world+extra,VK_BUFFER_USAGE_VERTEX_BUFFER_BIT|VK_BUFFER_USAGE_STORAGE_BUFFER_BIT|
                   VK_BUFFER_USAGE_TRANSFER_DST_BIT|traced);
        gpu_buffer(gpu_indices,s.scene_index_bytes,VK_BUFFER_USAGE_INDEX_BUFFER_BIT|VK_BUFFER_USAGE_STORAGE_BUFFER_BIT|
                   VK_BUFFER_USAGE_TRANSFER_DST_BIT|traced);
        gpu_buffer(before,(f.vertex_count+f.effects.size())*sizeof(last[0]),VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,true);
        all = all || scene_changed || gpu_vertices.handle != old || last.size() != f.vertex_count;
        std::vector<VkBufferCopy> parts;
        auto* past = static_cast<std::array<float,3>*>(before.mapped);
        const auto place = [&](std::size_t i) { return std::array<float,3>{f.vertices[i].x,f.vertices[i].y,f.vertices[i].z}; };
        if (all) {
            if (world) parts.push_back({0,0,world});
            last.resize(f.vertex_count);
            for (std::size_t i = 0; i < f.vertex_count; ++i) last[i] = place(i);
            if (f.vertex_count) std::memcpy(past,last.data(),last.size()*sizeof(last[0]));
            accel_revision = ~std::uint64_t{0};
        } else {
            // Where everything that moves was a frame ago, then where it is.
            // When the lists match, both memcpy passes cover exactly the
            // same bytes with the same source, before the first write to last.
            const bool identical = frame_cpu_cache.enabled && last_moving.size() == f.dynamic_vertices.size() &&
                std::equal(last_moving.begin(),last_moving.end(),f.dynamic_vertices.begin(),
                    [](const VertexRange& a,const VertexRange& b) { return a.first == b.first && a.count == b.count; });
            if (identical) ++frame_cpu_cache.previous;
            if (frame_cpu_cache.enabled) parts.reserve(f.dynamic_vertices.size()+1);
            for (const std::vector<VertexRange>* list : {static_cast<const std::vector<VertexRange>*>(&last_moving),&f.dynamic_vertices}) {
                if (identical && list == &last_moving) continue;
                for (const auto& range : *list)
                    if (range.count && range.first+range.count <= last.size()) {
                        std::memcpy(past+range.first,last.data()+range.first,range.count*sizeof(last[0]));
                        if (identical) frame_cpu_cache.previous_bytes += range.count*sizeof(last[0]);
                    }
            }
            for (const auto& range : f.dynamic_vertices) {
                if (!range.count) continue;
                parts.push_back({range.first*sizeof(Vertex),range.first*sizeof(Vertex),range.count*sizeof(Vertex)});
                for (std::size_t i = range.first; i < range.first+range.count; ++i) last[i] = place(i);
            }
        }
        last_moving = f.dynamic_vertices;
        for (std::size_t i = 0; i < f.effects.size(); ++i)
            past[f.vertex_count+i] = {f.effects[i].x,f.effects[i].y,f.effects[i].z};
        for (const auto& [first, was] : f.enhanced.effects_before)
            for (std::size_t i = 0; i < was.size() && first+i < f.effects.size(); ++i) past[f.vertex_count+first+i] = was[i];
        if (extra) parts.push_back({world,world,extra});
        if (!parts.empty())
            vkCmdCopyBuffer(s.command,s.vertices.handle,gpu_vertices.handle,static_cast<std::uint32_t>(parts.size()),parts.data());
        if ((scene_changed || gpu_indices.handle != old_indices) && s.scene_index_bytes) {
            const VkBufferCopy whole{0,0,s.scene_index_bytes};
            vkCmdCopyBuffer(s.command,s.indices.handle,gpu_indices.handle,1,&whole);
            accel_revision = ~std::uint64_t{0};
        }
        scene_changed = false;
        memory_barrier(VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_TRANSFER_WRITE_BIT,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,VK_ACCESS_MEMORY_READ_BIT);
    }
    DrawInfo describe(const Draw& d) const {
        DrawInfo out{};
        out.tint = d.tint;
        for (std::size_t i = 0; i < 3; ++i) {
            out.light_direction[i] = d.light_direction[i];
            out.light_color[i] = d.light_color[i];
        }
        out.texgen = d.texgen;
        const auto slot = [&](std::uint32_t t) {
            if (t & kSceneryPicture) return (t&~kSceneryPicture) < scenery_limit ? texture_limit+(t&~kSceneryPicture) : 0u;
            return t < s.textures.size() && t < texture_limit ? t : 0u; };
        out.diffuse = slot(d.diffuse);
        out.secondary = slot(d.secondary);
        out.tertiary = slot(d.tertiary);
        out.flags = d.flags;
        out.first = d.first;
        out.surface = static_cast<std::uint32_t>(d.surface);
        out.additive = d.pass == Pass::Additive || d.pass == Pass::AdditiveDecal;
        out.extrusion = d.extrusion;
        out.spares[0] = d.scroll[0];
        out.spares[1] = d.scroll[1];
        out.spare = d.indexed ? 0u : d.surface == Surface::Metal ? 2u : 1u;  // sprites; webs
        return out;
    }
    void describe_draws(const Frame& f) {
        solid_draws = f.enhanced.solid ? static_cast<std::uint32_t>(f.enhanced.solid->size()) : 0u;
        moving_draws = static_cast<std::uint32_t>(f.enhanced.moving.size());
        const auto bytes = (solid_draws+moving_draws+f.draws.size()+1)*sizeof(DrawInfo);
        // Check capacity before gpu_buffer may release and recycle old storage.
        // Textures and scenes invalidate this prefix via State::set_scene.
        const bool reuse = frame_cpu_cache.enabled && solid_draws && f.enhanced.revision &&
            draw_data.handle && draw_data.size >= bytes && !textures_changed &&
            frame_cpu_cache.owner == f.enhanced.solid && frame_cpu_cache.revision == f.enhanced.revision &&
            frame_cpu_cache.count == solid_draws && frame_cpu_cache.textures == s.textures.size();
        gpu_buffer(draw_data,bytes,VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,true);
        auto* out = static_cast<DrawInfo*>(draw_data.mapped);
        if (reuse) {
            out += solid_draws;
            ++frame_cpu_cache.solids;
            frame_cpu_cache.draw_bytes += static_cast<std::size_t>(solid_draws)*sizeof(DrawInfo);
        } else if (f.enhanced.solid) {
            for (const auto& d : *f.enhanced.solid) *out++ = describe(d);
        }
        if (frame_cpu_cache.enabled) {
            frame_cpu_cache.owner = f.enhanced.solid;
            frame_cpu_cache.revision = f.enhanced.revision;
            frame_cpu_cache.count = solid_draws;
            frame_cpu_cache.textures = s.textures.size();
            ++frame_cpu_cache.frames;
            if (frame_cpu_cache.frames%120 == 0) frame_timing_report.cpu(frame_cpu_cache);
        }
        for (const auto& d : f.enhanced.moving) *out++ = describe(d);
        for (const auto& d : f.draws) *out++ = describe(d);
    }

    // ---- textures -----------------------------------------------------------
    static std::uint32_t detail_multiplier(VkExtent2D size) {
        return std::max(size.width,size.height) <= 1024 && size.width > 4 && size.height > 4 ? 2 : 1;
    }
    void enlarge() {
        std::vector<Image*> waiting;
        std::vector<VkExtent2D> sizes;
        // New textures are immediately usable through their original views.
        // Spread sharpening, allocations and mip builds across frames.
        constexpr std::uint64_t kPixelsPerFrame = 2u*1024u*1024u;
        constexpr std::size_t kTexturesPerFrame = 16;
        std::uint64_t pixels = 0;
        for (std::size_t i = 0; i < s.textures.size() && waiting.size() < kTexturesPerFrame; ++i) {
            auto& texture = s.textures[i];
            if (!texture.handle || enlarged.count(texture.handle) || i >= s.texture_sizes.size() || !s.texture_sizes[i].width) continue;
            if (std::any_of(waiting.begin(),waiting.end(),[&](const auto* queued) { return queued->handle == texture.handle; })) continue;
            const auto texture_size = s.texture_sizes[i];
            const auto times = detail_multiplier(texture_size);
            const auto cost = static_cast<std::uint64_t>(texture_size.width)*texture_size.height*times*times;
            if (!waiting.empty() && pixels+cost > kPixelsPerFrame) continue;
            pixels += cost;
            waiting.push_back(&texture);
            sizes.push_back(texture_size);
        }
        if (waiting.empty()) return;
        memory_barrier(VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT|VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_TRANSFER_WRITE_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_ACCESS_SHADER_READ_BIT);
        vkCmdBindPipeline(s.command,VK_PIPELINE_BIND_POINT_COMPUTE,detail_pipe);
        std::vector<VkExtent2D> grown(waiting.size());
        std::vector<std::uint32_t> mips(waiting.size());
        for (std::size_t i = 0; i < waiting.size(); ++i) {
            const auto times = detail_multiplier(sizes[i]);
            grown[i] = {sizes[i].width*times,sizes[i].height*times};
            mips[i] = 1;
            // Sharpening must preserve the source material's mip policy.
            if (waiting[i]->mods_levels > 1)
                for (auto side = std::max(grown[i].width,grown[i].height); side > 1; side /= 2) ++mips[i];
            auto& big = sharp[waiting[i]->handle];
            image(big,grown[i],VK_FORMAT_R8G8B8A8_UNORM,VK_IMAGE_USAGE_SAMPLED_BIT|VK_IMAGE_USAGE_STORAGE_BIT|
                  VK_IMAGE_USAGE_TRANSFER_SRC_BIT|VK_IMAGE_USAGE_TRANSFER_DST_BIT,VK_IMAGE_ASPECT_COLOR_BIT,mips[i],1,true);
            const auto top = view(big.handle,VK_FORMAT_R8G8B8A8_UNORM,VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1);
            old_views.push_back(top);
            turn(big.handle,Use::None,Use::Storage,false);
            const VkDescriptorImageInfo from{exact,waiting[i]->view,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            const VkDescriptorImageInfo to{VK_NULL_HANDLE,top,VK_IMAGE_LAYOUT_GENERAL};
            VkWriteDescriptorSet writes[]{info<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET),
                                          info<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET)};
            writes[0].descriptorCount = writes[1].descriptorCount = 1;
            writes[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            writes[0].pImageInfo = &from;
            writes[1].dstBinding = 1;
            writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            writes[1].pImageInfo = &to;
            vkCmdPushDescriptorSetKHR(s.command,VK_PIPELINE_BIND_POINT_COMPUTE,detail_pipes,0,2,writes);
            vkCmdDispatch(s.command,(grown[i].width+7)/8,(grown[i].height+7)/8,1);
        }
        for (std::size_t i = 0; i < waiting.size(); ++i) {
            const auto handle = sharp[waiting[i]->handle].handle;
            if (mips[i] == 1) {
                turn(handle,Use::Storage,Use::Sample,false);
                enlarged.insert(waiting[i]->handle);
                continue;
            }
            turn(handle,Use::Storage,Use::CopyFrom,false);
            blit_mips(handle,grown[i],mips[i],1);
            turn(handle,Use::CopyFrom,Use::Sample,false,0,mips[i]);
            enlarged.insert(waiting[i]->handle);
        }
        textures_changed = true;
    }
    // Mip zero is ready to copy from; so is every other one afterwards.
    void blit_mips(VkImage handle, VkExtent2D extent, std::uint32_t mips, std::uint32_t layers,
                   std::uint32_t first_layer = 0, VkCommandBuffer into = VK_NULL_HANDLE) {
        const bool trace_cube = !into && s.frame_timing_probe.enabled && handle == cube.handle;
        for (std::uint32_t m = 1; m < mips; ++m) {
            turn(handle,Use::None,Use::CopyTo,false,m,1,first_layer,layers,into);
            if (trace_cube) s.frame_timing_probe.maps("cube_mip_to_dst");
            VkImageBlit part{};
            part.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT,m-1,first_layer,layers};
            part.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT,m,first_layer,layers};
            const auto side = [&](std::uint32_t n, std::uint32_t k) { return static_cast<std::int32_t>(std::max(1u,n>>k)); };
            part.srcOffsets[1] = {side(extent.width,m-1),side(extent.height,m-1),1};
            part.dstOffsets[1] = {side(extent.width,m),side(extent.height,m),1};
            vkCmdBlitImage(into ? into : s.command,handle,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,handle,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1,&part,
                           VK_FILTER_LINEAR);
            if (trace_cube) s.frame_timing_probe.maps("cube_vkCmdBlitImage");
            turn(handle,Use::CopyTo,Use::CopyFrom,false,m,1,first_layer,layers,into);
            if (trace_cube) s.frame_timing_probe.maps("cube_mip_to_src");
        }
    }

    // ---- what the rays hit --------------------------------------------------
    void build_accel(Accel& accel, const std::vector<Draw>& draws, std::size_t vertices_total, bool fast_trace, std::uint32_t& count) {
        std::vector<VkAccelerationStructureGeometryKHR> shapes;
        std::vector<VkAccelerationStructureBuildRangeInfoKHR> ranges;
        std::vector<std::uint32_t> counts;
        // The two buffers are fixed throughout this build. A driver
        // query per shape returns the same device address every time.
        VkDeviceAddress vertex_address{}, index_address{};
        if (frame_cpu_cache.enabled && !draws.empty()) {
            ranges.reserve(draws.size());
            counts.reserve(draws.size());
            vertex_address = address(gpu_vertices);
            index_address = address(gpu_indices);
            frame_cpu_cache.calls_saved += (draws.size()-1)*2;
        }
        shapes.reserve(draws.size());
        for (const auto& d : draws) {  // one geometry per draw: its index names the draw
            auto shape = info<VkAccelerationStructureGeometryKHR>(VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR);
            shape.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
            auto& t = shape.geometry.triangles;
            t = info<VkAccelerationStructureGeometryTrianglesDataKHR>(VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR);
            t.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
            t.vertexData.deviceAddress = frame_cpu_cache.enabled ? vertex_address : address(gpu_vertices);
            t.vertexStride = sizeof(Vertex);
            t.maxVertex = static_cast<std::uint32_t>(vertices_total ? vertices_total-1 : 0);
            t.indexType = VK_INDEX_TYPE_UINT32;
            t.indexData.deviceAddress = frame_cpu_cache.enabled ? index_address : address(gpu_indices);
            if (!(d.flags & AlphaTest)) shape.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
            shapes.push_back(shape);
            counts.push_back(d.count/3);
            if (!d.indexed) {  // tubes: their corners follow one another
                auto& bare = shapes.back().geometry.triangles;
                bare.indexType = VK_INDEX_TYPE_NONE_KHR;
                bare.indexData.deviceAddress = 0;
                bare.maxVertex = d.first+d.count-1;
                ranges.push_back({d.count/3,0,d.first,0});
                continue;
            }
            ranges.push_back({d.count/3,d.first*4u,0,0});
        }
        count = static_cast<std::uint32_t>(shapes.size());
        if (!count) return;
        build(accel,VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,shapes,counts,ranges,fast_trace);
    }
    void build(Accel& accel, VkAccelerationStructureTypeKHR type, const std::vector<VkAccelerationStructureGeometryKHR>& shapes,
               const std::vector<std::uint32_t>& counts, const std::vector<VkAccelerationStructureBuildRangeInfoKHR>& ranges,
               bool fast_trace) {
        auto order = info<VkAccelerationStructureBuildGeometryInfoKHR>(VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR);
        order.type = type;
        order.flags = fast_trace ? VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR
                                 : VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR;
        order.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
        order.geometryCount = static_cast<std::uint32_t>(shapes.size());
        order.pGeometries = shapes.data();
        auto needs = info<VkAccelerationStructureBuildSizesInfoKHR>(VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR);
        vkGetAccelerationStructureBuildSizesKHR(s.device,VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,&order,counts.data(),&needs);
        if (!accel.handle || accel.storage.size < needs.accelerationStructureSize) {
            drop(accel);
            gpu_buffer(accel.storage,needs.accelerationStructureSize,VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR);
            auto create = info<VkAccelerationStructureCreateInfoKHR>(VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR);
            create.buffer = accel.storage.handle;
            create.size = accel.storage.size/256*256;
            create.type = type;
            check(vkCreateAccelerationStructureKHR(s.device,&create,nullptr,&accel.handle),"Create ray structure");
            auto where = info<VkAccelerationStructureDeviceAddressInfoKHR>(VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR);
            where.accelerationStructure = accel.handle;
            accel.address = vkGetAccelerationStructureDeviceAddressKHR(s.device,&where);
            sets_changed = true;
        }
        // An earlier build of this frame may still use a smaller scratch: each has its own.
        auto& room = type == VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR ? scratch_top : fast_trace ? scratch : scratch_moving;
        gpu_buffer(room,needs.buildScratchSize+scratch_align,VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
        order.dstAccelerationStructure = accel.handle;
        order.scratchData.deviceAddress = (address(room)+scratch_align-1)/scratch_align*scratch_align;
        const auto* list = ranges.data();
        vkCmdBuildAccelerationStructuresKHR(s.command,1,&order,&list);
    }
    Buffer scratch_moving, scratch_top, scratch_scenery;
    // The sun shadows of a distant district: built once, one district a frame.
    void build_scenery(const Frame& f) {
        const auto waiting = std::find_if(f.scenery.begin(),f.scenery.end(),[](const auto* item) {
            const auto* mesh = static_cast<const VulkanScenery*>(item);
            return mesh->solid >= 3 && !mesh->accel; });
        if (waiting == f.scenery.end()) return;
        auto& item = *static_cast<VulkanScenery*>(*waiting);
        auto shape = info<VkAccelerationStructureGeometryKHR>(VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR);
        shape.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
        shape.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
        auto& t = shape.geometry.triangles;
        t = info<VkAccelerationStructureGeometryTrianglesDataKHR>(VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR);
        t.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
        t.vertexData.deviceAddress = address(item.buffer)+item.positions;
        t.vertexStride = sizeof(std::array<float,3>);
        t.maxVertex = item.vertex_count-1;
        t.indexType = VK_INDEX_TYPE_UINT32;
        t.indexData.deviceAddress = address(item.buffer)+item.indices;
        const std::uint32_t triangles = item.solid/3;
        auto order = info<VkAccelerationStructureBuildGeometryInfoKHR>(VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR);
        order.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
        order.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
        order.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
        order.geometryCount = 1;
        order.pGeometries = &shape;
        auto needs = info<VkAccelerationStructureBuildSizesInfoKHR>(VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR);
        vkGetAccelerationStructureBuildSizesKHR(s.device,VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,&order,&triangles,&needs);
        gpu_buffer(item.accel_storage,needs.accelerationStructureSize,VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR);
        auto create = info<VkAccelerationStructureCreateInfoKHR>(VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR);
        create.buffer = item.accel_storage.handle;
        create.size = needs.accelerationStructureSize;
        create.type = order.type;
        check(vkCreateAccelerationStructureKHR(s.device,&create,nullptr,&item.accel),"Create distant ray structure");
        auto where = info<VkAccelerationStructureDeviceAddressInfoKHR>(VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR);
        where.accelerationStructure = item.accel;
        item.accel_address = vkGetAccelerationStructureDeviceAddressKHR(s.device,&where);
        gpu_buffer(scratch_scenery,needs.buildScratchSize+scratch_align,VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
        order.dstAccelerationStructure = item.accel;
        order.scratchData.deviceAddress = (address(scratch_scenery)+scratch_align-1)/scratch_align*scratch_align;
        const VkAccelerationStructureBuildRangeInfoKHR range{triangles,0,0,0};
        const auto* list = &range;
        vkCmdBuildAccelerationStructuresKHR(s.command,1,&order,&list);
    }
    void build_world(const Frame& f) {
        build_scenery(f);
        s.frame_timing_probe.world("build_world_scenery");
        if (accel_revision != f.enhanced.revision) {
            static const std::vector<Draw> nothing;
            build_accel(solid_accel,f.enhanced.solid ? *f.enhanced.solid : nothing,f.vertex_count,true,solid_count);
            accel_revision = f.enhanced.revision;
            s.frame_timing_probe.world("build_world_solid");
        }
        std::uint32_t moving = 0;
        build_accel(moving_accel,f.enhanced.moving,f.vertex_count,false,moving);
        s.frame_timing_probe.world("build_world_moving");
        constexpr auto building = VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
        memory_barrier(building,VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR,building,VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR);
        gpu_buffer(instances,(2+f.scenery.size())*sizeof(VkAccelerationStructureInstanceKHR),
                   VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR,true);
        std::vector<VkAccelerationStructureInstanceKHR> placed;
        // Rays that want the material of what they meet only see mask 1, the
        // scene. The distant districts, mask 2, just stand in the sun's way.
        const auto put = [&](VkDeviceAddress accel, std::uint32_t first_draw, std::uint32_t mask) {
            VkAccelerationStructureInstanceKHR one{};
            for (int i = 0; i < 3; ++i) one.transform.matrix[i][i] = 1;
            one.instanceCustomIndex = first_draw&0xffffffu;
            one.mask = mask&0xffu;
            one.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
            one.accelerationStructureReference = accel;
            placed.push_back(one);
        };
        if (solid_count) put(solid_accel.address,0,1);
        if (moving) put(moving_accel.address,solid_draws,1);
        for (const auto* raw : f.scenery) { const auto* item = static_cast<const VulkanScenery*>(raw); if (item->accel) put(item->accel_address,0,2); }
        if (!placed.empty()) std::memcpy(instances.mapped,placed.data(),placed.size()*sizeof(placed.front()));
        auto shape = info<VkAccelerationStructureGeometryKHR>(VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR);
        shape.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
        shape.geometry.instances = info<VkAccelerationStructureGeometryInstancesDataKHR>(
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR);
        shape.geometry.instances.data.deviceAddress = address(instances);
        const auto number = static_cast<std::uint32_t>(placed.size());
        build(top_accel,VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR,{shape},{number},{{number,0,0,0}},false);
        memory_barrier(building,VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR,VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                       VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR);
    }

    // ---- constants and descriptors ------------------------------------------
    std::array<Matrix,2> sun_cameras(const openusm::render::Enhanced& e) const {
        const auto dot3 = [](const std::array<float,3>& a, const std::array<float,3>& b) { return a[0]*b[0]+a[1]*b[1]+a[2]*b[2]; };
        const auto cross3 = [](const std::array<float,3>& a, const std::array<float,3>& b) {
            return std::array<float,3>{a[1]*b[2]-a[2]*b[1],a[2]*b[0]-a[0]*b[2],a[0]*b[1]-a[1]*b[0]}; };
        const auto unit = [&](std::array<float,3> a) {
            const float l = std::sqrt(std::max(dot3(a,a),1e-12f));
            return std::array<float,3>{a[0]/l,a[1]/l,a[2]/l}; };
        const auto z = unit(e.sun);
        const auto x = unit(cross3(std::abs(z[1]) > 0.95f ? std::array<float,3>{1,0,0} : std::array<float,3>{0,1,0},z));
        const auto y = cross3(z,x);
        std::array<Matrix,2> out{};
        for (std::size_t k = 0; k < 2; ++k) {
            const float reach = k ? 130.0f : 26.0f, texel = 2*reach/static_cast<float>(kSunMap);
            const float cx = std::floor(dot3(x,e.eye)/texel)*texel, cy = std::floor(dot3(y,e.eye)/texel)*texel;
            for (std::size_t i = 0; i < 3; ++i) {
                out[k][i*4] = x[i]/reach;
                out[k][i*4+1] = y[i]/reach;
                out[k][i*4+2] = z[i]/800.0f;
            }
            out[k][12] = -cx/reach;
            out[k][13] = -cy/reach;
            out[k][14] = 0.5f-dot3(z,e.eye)/800.0f;
            out[k][15] = 1;
        }
        return out;
    }
    // The far map covers whole blocks and changes little: one frame in four.
    std::array<Matrix,2> sun_view{};
    std::array<float,3> sun_seen{};
    std::uint64_t sun_revision = ~std::uint64_t{0};
    unsigned sun_wait = 0;
    bool sun_far_due = true;
    std::array<float,4> jitter{};
    // The parts of the screen a lamp may light: the box around its reach, seen by this camera.
    static void mark_tiles(SceneData& d, const PointLight& light, std::size_t number) {
        std::array<float,3> middle = light.place;
        float radius = light.reach+0.5f;
        if (light.edge > 0.72f) {  // the ball through the lamp and the rim of its cone
            radius = light.reach/(2*light.edge*light.edge);
            for (std::size_t i = 0; i < 3; ++i) middle[i] += light.axis[i]*radius;
            radius += 0.5f;
        }
        float low[2]{1,1}, high[2]{-1,-1};
        for (unsigned corner = 0; corner < 8; ++corner) {
            std::array<float,3> p = middle;
            for (std::size_t i = 0; i < 3; ++i) p[i] += (corner>>i&1u) ? radius : -radius;
            const auto at = [&](std::size_t c) { return p[0]*d.camera[c]+p[1]*d.camera[4+c]+p[2]*d.camera[8+c]+d.camera[12+c]; };
            const float w = at(3);
            if (w < 0.05f) { low[0] = low[1] = -1; high[0] = high[1] = 1; break; }
            for (std::size_t i = 0; i < 2; ++i) {
                low[i] = std::min(low[i],at(i)/w);
                high[i] = std::max(high[i],at(i)/w);
            }
        }
        if (light.glow > 0) {  // the glare spreads a little past the lens
            const auto at = [&](std::size_t c) {
                float sum = d.camera[12+c];
                for (std::size_t i = 0; i < 3; ++i) sum += (light.place[i]+light.axis[i]*light.lens)*d.camera[i*4+c];
                return sum;
            };
            if (const float w = at(3); w > 0.05f)
                for (std::size_t i = 0; i < 2; ++i) {
                    low[i] = std::min(low[i],at(i)/w-0.22f);
                    high[i] = std::max(high[i],at(i)/w+0.22f);
                }
        }
        if (low[0] > 1 || low[1] > 1 || high[0] < -1 || high[1] < -1) return;
        const auto cell = [](float v, float n) { return static_cast<std::size_t>(std::clamp((v*0.5f+0.5f)*n,0.0f,n-1)); };
        for (auto y = cell(-high[1],9); y <= cell(-low[1],9); ++y)
            for (auto x = cell(low[0],16); x <= cell(high[0],16); ++x)
                d.light_tiles[y*16+x][number/32] |= 1u<<(number%32);
    }
    void constants(const Frame& f) {
        const auto& e = f.enhanced;
        gpu_buffer(scene_data,uniform_step*kViews,VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,true);
        const auto radical = [](unsigned i, unsigned base) {
            float r = 0, part = 1;
            for (; i; i /= base) { part /= static_cast<float>(base); r += part*static_cast<float>(i%base); }
            return r;
        };
        const unsigned phase = frame_number%16+1;
        jitter = {(radical(phase,2)-0.5f)*2/static_cast<float>(size.width),(radical(phase,3)-0.5f)*2/static_cast<float>(size.height),
                  jitter[0],jitter[1]};
        const auto four = [](const std::array<float,3>& v, float w) { return std::array<float,4>{v[0],v[1],v[2],w}; };
        const auto maps = sun_cameras(e);
        sun_far_due = !sun_wait || !history_valid || sun_revision != e.revision ||
                      std::abs(sun_seen[0]-e.sun[0])+std::abs(sun_seen[1]-e.sun[1])+std::abs(sun_seen[2]-e.sun[2]) > 0.004f;
        sun_view[0] = maps[0];
        if (sun_far_due) {
            sun_view[1] = maps[1];
            sun_revision = e.revision;
            sun_seen = e.sun;
        }
        sun_wait = rays && e.level > 1 ? 0 : (sun_far_due ? 3 : sun_wait-1);
        for (std::size_t i = 0; i < views.size(); ++i) {
            auto data = std::make_unique<SceneData>();
            auto& d = *data;
            d.camera = views[i].camera;
            d.inverse_camera = inverse(d.camera);
            d.previous = views[i].before ? views[i].before->camera : d.camera;
            d.eye = four(e.eye,e.seconds);
            if (views[i].region) {  // a comic panel has its own camera: where all its rays meet
                const auto& m = d.inverse_camera;
                if (std::abs(m[11]) > 1e-9f) d.eye = {m[8]/m[11],m[9]/m[11],m[10]/m[11],e.seconds};
            }
            d.sun = four(e.sun,e.sun_radius);
            d.sun_color = four(e.sun_color,e.exposure);
            d.sky_color = four(e.sky_color,e.wetness);
            d.ground_color = four(e.ground_color,e.night);
            d.haze = four(e.haze,e.haze_density);
            const auto extent = [](VkExtent2D v) { return std::array<float,4>{static_cast<float>(v.width),static_cast<float>(v.height),
                1.0f/static_cast<float>(v.width),1.0f/static_cast<float>(v.height)}; };
            d.size = extent(size);
            d.full = extent(full);
            d.jitter = jitter;
            d.view_right = f.view_right;
            d.view_up = f.view_up;
            d.rim = e.rim;
            d.fog_color = rgba(f.fog.colour);
            d.fog_range = {f.fog.end,1.0f/std::max(f.fog.end-f.fog.start,1e-3f),0,0};
            d.fog_range[3]=render_stages::on(render_stages::Distance) && !views[i].region && std::any_of(f.draws.begin(),f.draws.end(),[](const auto& item){return item.background;})?1.0f:0.0f; // same-frame far paint
            d.fog_range[2]=static_cast<float>(render_stages::mask()); // spare component in Remaster only
            const auto count = std::min(e.lights.size(),kLights);
            d.mode = {static_cast<float>(e.level),static_cast<float>(frame_number%4096),history_valid && views[i].before ? 1.0f : 0.0f,static_cast<float>(count)};
            d.more = {rays && e.level > 1 ? 1.0f : 0.0f,e.interior ? 1.0f : 0.0f,0,0};
            for (std::size_t k = 0; k < count; ++k)
                d.lights[k] = {e.lights[k].place[0],e.lights[k].place[1],e.lights[k].place[2],e.lights[k].reach,
                               e.lights[k].color[0],e.lights[k].color[1],e.lights[k].color[2],e.lights[k].mist,
                               e.lights[k].axis[0],e.lights[k].axis[1],e.lights[k].axis[2],e.lights[k].edge,
                               e.lights[k].lens,e.lights[k].beam,e.lights[k].glow,0};
            d.light_tiles = {};
            for (std::size_t k = 0; k < count; ++k) mark_tiles(d,e.lights[k],k);
            d.lamp_far = {e.lamp_far[0],e.lamp_far[1],f.pen[0],f.pen[1]};
            d.lod_steps = f.lod_steps;
            if (f.building_light.size() == d.building_light.size())
                std::copy(f.building_light.begin(),f.building_light.end(),d.building_light.begin());
            d.cascades = sun_view;
            std::memcpy(static_cast<std::uint8_t*>(scene_data.mapped)+i*uniform_step,&d,sizeof(d));
        }
    }
    void describe_world(bool traced) {
        std::vector<VkWriteDescriptorSet> writes;
        const auto add = [&](std::uint32_t binding, VkDescriptorType type) -> VkWriteDescriptorSet& {
            writes.push_back(info<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET));
            writes.back().dstSet = world_set;
            writes.back().dstBinding = binding;
            writes.back().descriptorCount = 1;
            writes.back().descriptorType = type;
            return writes.back();
        };
        const VkDescriptorBufferInfo buffers[]{{draw_data.handle,0,VK_WHOLE_SIZE},{scene_data.handle,0,sizeof(SceneData)},
                                               {gpu_vertices.handle,0,VK_WHOLE_SIZE},{gpu_indices.handle,0,VK_WHOLE_SIZE}};
        const VkDescriptorImageInfo sky_picture{smooth,cube.view,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        auto tops = info<VkWriteDescriptorSetAccelerationStructureKHR>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR);
        std::vector<VkDescriptorImageInfo> pictures;
        if (sets_changed) {
            for (std::uint32_t i = 0; i < 4; ++i)
                add(i,i == 1 ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER).pBufferInfo = &buffers[i];
            add(5,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER).pImageInfo = &sky_picture;
            if (traced && top_accel.handle) {
                tops.accelerationStructureCount = 1;
                tops.pAccelerationStructures = &top_accel.handle;
                add(4,VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR).pNext = &tops;
            }
        }
        if (textures_changed) {
            const auto shown = [&](const Image& texture) -> VkImageView {
                if (!texture.handle) return VK_NULL_HANDLE;
                const auto found = sharp.find(texture.handle);
                return found != sharp.end() && enlarged.count(texture.handle) ? found->second.view : texture.view;
            };
            const auto white = shown(s.textures.front());
            for (std::size_t i = 0; i < std::min<std::size_t>(s.textures.size(),texture_limit); ++i) {
                const auto picture = shown(s.textures[i]);
                pictures.push_back({detail,picture ? picture : white,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL});
            }
            auto& write = add(6,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER);
            write.descriptorCount = static_cast<std::uint32_t>(pictures.size());
            write.pImageInfo = pictures.data();
        }
        std::vector<VkDescriptorImageInfo> distant;
        distant.reserve(s.scenery_fresh.size());
        for (const auto fresh : s.scenery_fresh) {
            const auto picture = fresh < scenery_limit ? s.scenery_descriptors[fresh].second : VK_NULL_HANDLE;
            if (!picture) continue;
            distant.push_back({detail,picture,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL});
            auto& write = add(6,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER);
            write.dstArrayElement = texture_limit+fresh;
            write.pImageInfo = &distant.back();
        }
        s.scenery_fresh.clear();
        if (!writes.empty()) vkUpdateDescriptorSets(s.device,static_cast<std::uint32_t>(writes.size()),writes.data(),0,nullptr);
        sets_changed = textures_changed = false;
    }
    void use_world(std::size_t index) {
        const auto offset = static_cast<std::uint32_t>(index*uniform_step);
        vkCmdBindDescriptorSets(s.command,VK_PIPELINE_BIND_POINT_GRAPHICS,layout,0,1,&world_set,1,&offset);
    }

    // ---- passes -------------------------------------------------------------
    struct Attachment { VkImageView view; bool clear; std::array<float,4> color{}; };
    void begin(const std::vector<Attachment>& colors, VkImageView depth_view, bool depth_clear, bool depth_write, VkRect2D area) {
        std::vector<VkRenderingAttachmentInfoKHR> list;
        for (const auto& c : colors) {
            auto one = info<VkRenderingAttachmentInfoKHR>(VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR);
            one.imageView = c.view;
            one.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            one.loadOp = c.clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
            one.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            std::copy(c.color.begin(),c.color.end(),one.clearValue.color.float32);
            list.push_back(one);
        }
        auto deep = info<VkRenderingAttachmentInfoKHR>(VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR);
        deep.imageView = depth_view;
        deep.imageLayout = depth_write ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
        deep.loadOp = depth_clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        deep.storeOp = depth_write ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_NONE_KHR;
        auto start = info<VkRenderingInfoKHR>(VK_STRUCTURE_TYPE_RENDERING_INFO_KHR);
        start.renderArea = area;
        start.layerCount = 1;
        start.colorAttachmentCount = static_cast<std::uint32_t>(list.size());
        start.pColorAttachments = list.data();
        start.pDepthAttachment = depth_view ? &deep : nullptr;
        vkCmdBeginRenderingKHR(s.command,&start);
        vkCmdSetScissor(s.command,0,1,&area);
    }
    void window(VkExtent2D extent, float x = 0) {
        const VkViewport v{x,0,static_cast<float>(extent.width),static_cast<float>(extent.height),0,1};
        vkCmdSetViewport(s.command,0,1,&v);
    }
    void bind_mesh() {
        const VkBuffer buffers[]{gpu_vertices.handle,before.handle};
        const VkDeviceSize offsets[]{0,0};
        vkCmdBindVertexBuffers(s.command,0,2,buffers,offsets);
        vkCmdBindIndexBuffer(s.command,gpu_indices.handle,0,VK_INDEX_TYPE_UINT32);
        bound_scenery = 0;
    }
    const Frame* drawn_frame = nullptr;
    std::uint32_t bound_scenery = 0;  // Draw::scenery of the bound buffers
    void bind_scenery(std::uint32_t which) {
        if (!which) return bind_mesh();
        const auto& item = *static_cast<VulkanScenery*>(drawn_frame->scenery.at(which-1));
        const VkBuffer buffers[]{item.buffer.handle,item.buffer.handle};
        const VkDeviceSize offsets[]{0,item.positions};
        vkCmdBindVertexBuffers(s.command,0,2,buffers,offsets);
        vkCmdBindIndexBuffer(s.command,item.buffer.handle,item.indices,VK_INDEX_TYPE_UINT32);
        bound_scenery = which;
    }
    void push(const Matrix& camera, bool jittered) {
        PassData data{camera,jittered ? std::array<float,4>{jitter[0],jitter[1],1,0} : std::array<float,4>{}};
        vkCmdPushConstants(s.command,layout,VK_SHADER_STAGE_VERTEX_BIT|VK_SHADER_STAGE_FRAGMENT_BIT,0,sizeof(data),&data);
    }
    void draw_item(const Draw& d, std::uint32_t number) {
        if (d.scenery != bound_scenery) bind_scenery(d.scenery);
        if (d.indexed) vkCmdDrawIndexed(s.command,d.count,1,d.first,0,number);
        else vkCmdDraw(s.command,d.count,1,d.first,number);
    }
    // The retail depth rules (see draw() in vulkan_viewport.cpp).
    void bias(const Draw& d, const Matrix& matrix, bool jittered) {
        const bool layered = d.pass == Pass::Decal || d.pass == Pass::OpaqueDecal || d.pass == Pass::OpaqueFrontDecal ||
                             d.pass == Pass::AdditiveDecal;
        const float retail = d.depth_bias != 0 ? 1e-5f*d.depth_bias : 0.0f;
        if (!layered) vkCmdSetDepthBias(s.command,0,0,0);
        else if (retail != 0) vkCmdSetDepthBias(s.command,0,0,retail);
        else vkCmdSetDepthBias(s.command,8.0f*d.depth_layer,0,0.1f*d.depth_layer);
        if (retail != 0) {
            Matrix moved = matrix;
            for (std::size_t row = 0; row < 4; ++row) moved[row*4+2] += retail*matrix[row*4+3];
            push(moved,jittered);
            plain_matrix = false;
        } else if (!plain_matrix) {
            push(matrix,jittered);
            plain_matrix = true;
        }
    }
    bool plain_matrix = false;
    static bool over_light(const Draw& d) {  // drawn on the lit picture
        if (d.pass == Pass::Subtractive) return true;
        return d.surface != Surface::Water && (d.pass == Pass::Translucent || d.pass == Pass::Additive ||
               d.pass == Pass::AdditiveDecal || d.pass == Pass::CharacterBlend);
    }
    static bool hidden(const Draw& d, const View& view) {
        // exactly the same channel selection as draw_world().
        const bool dome=d.pass==Pass::Sky || d.pass==Pass::SkyOverlay;
        const auto bit=dome ? 0x40u : d.cast_list && d.cast_list<=5u ? (1u<<(d.cast_list-1u)) : 0x20u;
        if (!(view.shows&bit)) return true;
        return (d.camera_region && d.camera_region != view.region) || d.surface == Surface::Skip ||
               d.pass == Pass::Overlay || d.pass == Pass::Marker || !d.count ||
               d.pass == Pass::DecalMark || d.pass == Pass::DecalHole;
    }
#include "distance_blend.inl" // far paint storage
    void draw_materials(const Frame& f, const View& view, std::size_t index) {
        far_color_ready=false; // never sample a previous view
        turn(paint,Use::Color);
        turn(normal,Use::Color);
        turn(motion,Use::Color);
        turn(depth,Use::Depth);
        const auto back = rgba(f.camera_regions.empty() ? f.background : f.world_background);
        std::array<float,4> flat_sky{};
        for (std::size_t i = 0; i < 3; ++i) flat_sky[i] = std::pow(back[i],2.2f);
        // The sky dome ends at the horizon. Use the outdoor haze in the
        // gaps before the water and far districts instead of the ambient grey.
        if ((view.shows & 0xe0u) == 0x60u && !f.enhanced.interior)
            for (std::size_t i = 0; i < 3; ++i) flat_sky[i] = f.enhanced.haze[i];
        begin({{paint.image.view,true,flat_sky},{normal.image.view,true,{0,1,0,9}},{motion.image.view,true}},depth.image.view,true,true,view.area);
        window(size);
        bind_mesh();
        use_world(index);
        const auto first = solid_draws+moving_draws;
        VkPipeline bound{};
        const auto one = [&](std::size_t i, const Matrix& matrix, VkPipeline pipe, bool biased) {
            if (pipe != bound) vkCmdBindPipeline(s.command,VK_PIPELINE_BIND_POINT_GRAPHICS,pipe);
            bound = pipe;
            const auto& d = f.draws[i];
            if (biased || d.depth_bias != 0 || !plain_matrix) bias(d,matrix,true);
            draw_item(d,first+static_cast<std::uint32_t>(i));
        };
        plain_matrix = false;
        for (std::size_t i = 0; i < f.draws.size(); ++i) {
            const auto& d = f.draws[i];
            if (hidden(d,view) || d.background || (d.pass != Pass::Sky && d.pass != Pass::SkyOverlay)) continue;
            one(i,view.sky,sky[d.pass == Pass::SkyOverlay],false);
        }
        plain_matrix = false;
        bool far_city = false;
        // N05: a comic picture has the far city of its own camera.
        const auto& far_camera = view.region ? f.camera_regions[view.region-1].background : f.background_camera;
        for (std::size_t i = 0; i < f.draws.size(); ++i) {
            if (!f.draws[i].background || f.draws[i].camera_region != view.region) continue;
            one(i,far_camera,solid[0],false);
            far_city = true;
        }
        if (far_city) {
            if (!view.region) store_far_color(view); // sample before incoming geometry
            VkClearAttachment clear{};
            clear.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
            const VkClearRect rect{view.area,0,1};
            vkCmdClearAttachments(s.command,1,&clear,1,&rect);
        }
        plain_matrix = false;
        for (std::size_t i = 0; i < f.draws.size(); ++i) {
            const auto& d = f.draws[i];
            if (hidden(d,view) || d.background || over_light(d)) continue;
            switch (d.pass) {
            case Pass::Sky: case Pass::SkyOverlay: break;
            case Pass::Character: case Pass::OpaqueFront: one(i,view.camera,solid[1],false); break;
            case Pass::Outline: one(i,view.camera,solid[2],false); break;
            case Pass::OpaqueDecal: one(i,view.camera,flat[0],true); break;
            case Pass::OpaqueFrontDecal: one(i,view.camera,flat[1],true); break;
            case Pass::Decal: one(i,view.camera,stain,true); break;
            default: one(i,view.camera,solid[0],false); break;
            }
        }
        vkCmdEndRenderingKHR(s.command);
    }
    void draw_films(const Frame& f, const View& view, std::size_t index) {
        turn(lit,Use::Color);
        begin({{lit.image.view,false}},depth.image.view,false,false,view.area);
        window(size);
        bind_mesh();
        use_world(index);
        vkCmdBindPipeline(s.command,VK_PIPELINE_BIND_POINT_GRAPHICS,film[0]);
        pictures({{depth.image.view,true}});
        plain_matrix = false;
        VkPipeline bound{};
        const auto first = solid_draws+moving_draws;
        for (std::size_t i = 0; i < f.draws.size(); ++i) {
            const auto& d = f.draws[i];
            if (hidden(d,view) || d.background || !over_light(d)) continue;
            std::size_t pipeline = 1;
            switch (d.pass) {
            case Pass::Translucent: pipeline = 0; break;
            case Pass::CharacterBlend: pipeline = 2; break;
            case Pass::Subtractive: pipeline = 3; break;
            default: break;
            }
            const auto pipe = film[pipeline];
            if (pipe != bound) vkCmdBindPipeline(s.command,VK_PIPELINE_BIND_POINT_GRAPHICS,pipe);
            bound = pipe;
            bias(d,view.camera,true);
            draw_item(d,first+static_cast<std::uint32_t>(i));
        }
        vkCmdEndRenderingKHR(s.command);
    }
    void draw_sun_maps(const Frame& f) {
        turn(sun_maps,Use::Depth);
        const VkRect2D area{{0,0},{kSunMap*2,kSunMap}};
        begin({},sun_maps.image.view,false,true,area);
        bind_mesh();
        use_world(0);
        vkCmdBindPipeline(s.command,VK_PIPELINE_BIND_POINT_GRAPHICS,sun_pipe);
        vkCmdSetDepthBias(s.command,-2.0f,0,-2.5f);
        const auto& cameras = sun_view;
        for (std::uint32_t k = 0; k < (sun_far_due ? 2u : 1u); ++k) {
            const VkRect2D half{{static_cast<std::int32_t>(k*kSunMap),0},{kSunMap,kSunMap}};
            VkClearAttachment empty{};
            empty.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
            const VkClearRect all{half,0,1};
            vkCmdClearAttachments(s.command,1,&empty,1,&all);
            vkCmdSetScissor(s.command,0,1,&half);
            window({kSunMap,kSunMap},static_cast<float>(k*kSunMap));
            push(cameras[k],false);
            std::uint32_t number = 0;
            if (f.enhanced.solid) for (const auto& d : *f.enhanced.solid) draw_item(d,number++);
            for (const auto& d : f.enhanced.moving) draw_item(d,number++);
        }
        vkCmdEndRenderingKHR(s.command);
    }
    void release_cube_copies() {
        if (!cube_copies[0]) return;
        vkFreeCommandBuffers(s.device,s.commands,static_cast<std::uint32_t>(cube_copies.size()),cube_copies.data());
        cube_copies.fill(VK_NULL_HANDLE);
    }
    // vkCmdBlitImage can block command recording for several frames during
    // district streaming. These copies only refer to the permanent sky cube.
    // The primary waits on its frame fence before reusing the recordings.
    // The next pass always binds its viewport, mesh, descriptors and pipeline.
    void prepare_cube_copies() {
        auto alloc = info<VkCommandBufferAllocateInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO);
        alloc.commandPool = s.commands;
        alloc.level = VK_COMMAND_BUFFER_LEVEL_SECONDARY;
        alloc.commandBufferCount = static_cast<std::uint32_t>(cube_copies.size());
        if (vkAllocateCommandBuffers(s.device,&alloc,cube_copies.data()) != VK_SUCCESS) {
            cube_copies.fill(VK_NULL_HANDLE);
            return;
        }
        auto inherit = info<VkCommandBufferInheritanceInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO);
        auto begin = info<VkCommandBufferBeginInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO);
        begin.pInheritanceInfo = &inherit;
        for (std::uint32_t i = 0; i < cube_copies.size(); ++i) {
            const auto cmd = cube_copies[i];
            if (vkBeginCommandBuffer(cmd,&begin) != VK_SUCCESS) { release_cube_copies(); return; }
            blit_mips(cube.handle,{kCube,kCube},cube_mips,i == 6 ? 6 : 1,i == 6 ? 0 : i,cmd);
            if (vkEndCommandBuffer(cmd) != VK_SUCCESS) { release_cube_copies(); return; }
        }
        if (s.frame_timing_probe.enabled) std::printf("TEST_CUBE_COPIES faces=6 mips=%u\n",cube_mips);
    }

    void draw_cube(const Frame& f) {
        // One face a frame: the sky barely moves. All six when it changed.
        const std::uint32_t begin_face = cube_ready ? cube_next : 0, end_face = cube_ready ? cube_next+1 : 6;
        const auto faces = end_face-begin_face;
        // Untouched faces and all their mip levels stay sampleable. On first
        // use or invalidation, the range is still the complete cube.
        turn(cube.handle,cube_ready ? Use::Sample : Use::None,Use::Color,false,0,1,begin_face,faces);
        s.frame_timing_probe.maps("cube_to_color");
        static constexpr float axes[6][3][3]{{{0,0,-1},{0,-1,0},{1,0,0}},{{0,0,1},{0,-1,0},{-1,0,0}},{{1,0,0},{0,0,1},{0,1,0}},
                                             {{1,0,0},{0,0,-1},{0,-1,0}},{{1,0,0},{0,-1,0},{0,0,1}},{{-1,0,0},{0,-1,0},{0,0,-1}}};
        const auto& eye = f.enhanced.eye;
        for (auto face = begin_face; face < end_face; ++face) {
            Matrix m{};
            const auto& a = axes[face];
            for (std::size_t i = 0; i < 3; ++i) {
                m[i*4] = a[0][i];
                m[i*4+1] = -a[1][i];
                m[i*4+2] = 0.5f*a[2][i];
                m[i*4+3] = a[2][i];
            }
            for (std::size_t row = 0; row < 4; ++row)
                m[12+row] = -(m[row]*eye[0]+m[4+row]*eye[1]+m[8+row]*eye[2]);
            const VkRect2D area{{0,0},{kCube,kCube}};
            begin({{cube_faces[face],true,{f.enhanced.haze[0],f.enhanced.haze[1],f.enhanced.haze[2],1}}},VK_NULL_HANDLE,false,false,area);
            s.frame_timing_probe.maps("cube_begin");
            window({kCube,kCube});
            bind_mesh();
            use_world(0);
            push(m,false);
            s.frame_timing_probe.maps("cube_setup");
            VkPipeline bound{};
            for (std::size_t i = 0; i < f.draws.size(); ++i) {
                const auto& d = f.draws[i];
                if (d.background || !d.count || d.camera_region > 1 || (d.pass != Pass::Sky && d.pass != Pass::SkyOverlay)) continue;
                const auto pipe = cube_sky[d.pass == Pass::SkyOverlay];
                if (pipe != bound) {
                    s.frame_timing_probe.maps("cube_draw");
                    vkCmdBindPipeline(s.command,VK_PIPELINE_BIND_POINT_GRAPHICS,pipe);
                    s.frame_timing_probe.maps("cube_vkCmdBindPipeline");
                }
                bound = pipe;
                draw_item(d,solid_draws+moving_draws+static_cast<std::uint32_t>(i));
            }
            s.frame_timing_probe.maps("cube_draw");
            vkCmdEndRenderingKHR(s.command);
            s.frame_timing_probe.maps("cube_end");
        }
        turn(cube.handle,Use::Color,Use::CopyFrom,false,0,1,begin_face,faces);
        s.frame_timing_probe.maps("cube_to_src");
        if (const auto cmd = cube_copies[faces == 6 ? 6 : begin_face]) {
            vkCmdExecuteCommands(s.command,1,&cmd);
            s.frame_timing_probe.maps("cube_copies");
        } else {
            blit_mips(cube.handle,{kCube,kCube},cube_mips,faces,begin_face);
        }
        turn(cube.handle,Use::CopyFrom,Use::Sample,false,0,cube_mips,begin_face,faces);
        s.frame_timing_probe.maps("cube_to_sample");
        cube_next = (cube_next+1)%6;
        cube_ready = true;
    }
    void pictures(const std::vector<std::pair<VkImageView,bool>>& inputs) {  // second: it is a depth buffer
        std::array<VkDescriptorImageInfo,5> infos{};
        std::array<VkWriteDescriptorSet,5> writes{};
        for (std::size_t i = 0; i < inputs.size(); ++i) {
            infos[i] = {inputs[i].second ? exact : smooth,inputs[i].first,inputs[i].second ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
                                                                                         : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            writes[i] = info<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
            writes[i].dstBinding = static_cast<std::uint32_t>(i);
            writes[i].descriptorCount = 1;
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            writes[i].pImageInfo = &infos[i];
        }
        vkCmdPushDescriptorSetKHR(s.command,VK_PIPELINE_BIND_POINT_GRAPHICS,layout,1,static_cast<std::uint32_t>(inputs.size()),writes.data());
    }
    void screen(Target& out, VkPipeline pipe, const std::vector<Target*>& inputs, VkRect2D area, std::size_t index,
                std::array<float,4> value = {}) {
        for (auto* input : inputs) turn(*input,Use::Sample);
        turn(out,Use::Color);
        begin({{out.image.view,false}},VK_NULL_HANDLE,false,false,area);
        window(out.size);
        vkCmdBindPipeline(s.command,VK_PIPELINE_BIND_POINT_GRAPHICS,pipe);
        use_world(index);
        std::vector<std::pair<VkImageView,bool>> list;
        for (const auto* input : inputs) list.emplace_back(input->image.view,input->is_depth);
        pictures(list);
        const Screen data{value,{},{},{}};
        vkCmdPushConstants(s.command,layout,VK_SHADER_STAGE_VERTEX_BIT|VK_SHADER_STAGE_FRAGMENT_BIT,0,sizeof(data),&data);
        vkCmdDraw(s.command,3,1,0,0);
        vkCmdEndRenderingKHR(s.command);
    }
    static VkRect2D shrink(VkRect2D r, VkExtent2D from, VkExtent2D to) {
        const auto x0 = static_cast<std::uint32_t>(r.offset.x)*to.width/from.width, y0 = static_cast<std::uint32_t>(r.offset.y)*to.height/from.height;
        const auto x1 = std::min(to.width,((static_cast<std::uint32_t>(r.offset.x)+r.extent.width)*to.width+from.width-1)/from.width);
        const auto y1 = std::min(to.height,((static_cast<std::uint32_t>(r.offset.y)+r.extent.height)*to.height+from.height-1)/from.height);
        return {{static_cast<std::int32_t>(x0),static_cast<std::int32_t>(y0)},{std::max(1u,x1-x0),std::max(1u,y1-y0)}};
    }
    static VkRect2D whole(const Target& t) { return {{0,0},t.size}; }

    // Everything before the swapchain pass. False: nothing to show, use the retail path.
#include "frame_budget.inl" // optional automatic resolution
    bool draw(const Frame& f, bool all_vertices) {
        for (auto old : old_views) vkDestroyImageView(s.device,old,nullptr);
        old_views.clear();
        if (s.textures.empty() || s.textures.size() > texture_limit || !s.scene_index_bytes) return false;
        const auto& e = f.enhanced;
        drawn_frame = &f;
        double* captured=nullptr;
        if (g_cost_parts) {
            const auto slot=g_cost_parts->find("enhanced_gpu_ms");
            if (slot!=g_cost_parts->end()) captured=&slot->second;
        }
        const auto gpu_ms = read_stamps(e.automatic_scale || captured);
        if (captured) *captured=gpu_ms;
        s.frame_timing_probe.other("read_stamps");
        resize(frame_budget.scale(e,gpu_ms),e);
        s.frame_timing_probe.other("resize");
        views.clear();
        const auto add = [&](VkRect2D rect, const Matrix& camera, const Matrix& dome, std::size_t region) {
            if (views.size() < kViews) views.push_back({rect,shrink(rect,full,size),camera,dome,region});
        };
        if (f.camera_regions.empty()) add({{0,0},full},f.camera,f.sky,0);
        for (std::size_t i = 0; i < f.camera_regions.size(); ++i) {
            const auto& r = f.camera_regions[i];
            if (r.x >= full.width || r.y >= full.height || !r.width || !r.height) continue;
            const char hold = i < hold_state.size() ? hold_state[i] : char{0};
            if (hold == 2) continue;  // N05: its picture is already kept
            if (hold == 1) {          // the whole lens: it may slide into sight later
                const auto low = [](float v, std::uint32_t limit) {
                    return static_cast<std::int32_t>(std::clamp(v,0.0f,static_cast<float>(limit)));
                };
                const VkOffset2D from{low(r.box[0],full.width),low(r.box[1],full.height)};
                const VkExtent2D span{static_cast<std::uint32_t>(low(r.box[2]+1,full.width)-from.x),
                                      static_cast<std::uint32_t>(low(r.box[3]+1,full.height)-from.y)};
                if (span.width && span.height) add({from,span},r.camera,r.sky,i+1);
                continue;
            }
            add({{static_cast<std::int32_t>(r.x),static_cast<std::int32_t>(r.y)},
                 {std::min(r.width,full.width-r.x),std::min(r.height,full.height-r.y)}},r.camera,r.sky,i+1);
        }
        if (views.empty()) return false;
        if (f.paged()) for (auto& v : views) if (v.region) v.shows=f.camera_regions[v.region-1].shows; // copy masks
        for (std::size_t i = 0, used = 0; i < views.size(); ++i) {
            const auto& a = views[i].window;
            const auto wide = [](const VkRect2D& r) { return r.offset.x+static_cast<std::int32_t>(r.extent.width); };
            const auto tall = [](const VkRect2D& r) { return r.offset.y+static_cast<std::int32_t>(r.extent.height); };
            const bool covered = std::any_of(views.begin()+static_cast<std::ptrdiff_t>(i)+1,views.end(),[&](const View& other) {
                const auto& b = other.window;
                return a.offset.x < wide(b) && b.offset.x < wide(a) && a.offset.y < tall(b) && b.offset.y < tall(a);
            });
            if (!covered) continue;
            if (used == own.size()) { views[i].spoiled = true; continue; }
            for (auto& t : own[used])
                if (!t.image.handle || t.size.width != full.width || t.size.height != full.height) target(t,full,kLight);
            views[i].slot = static_cast<int>(used++);
        }
        bool same = old_regions.size() == f.camera_regions.size() && old_level == e.level;
        for (std::size_t i = 0; same && i < old_regions.size(); ++i) {
            const auto& old = old_regions[i];
            const auto& region = f.camera_regions[i];
            // A panel can change layers while keeping the same rectangle.
            same = old.x == region.x && old.y == region.y && old.width == region.width && old.height == region.height &&
                   old.shows == region.shows && old.hold == region.hold;
        }
        float jump = 0;
        for (std::size_t i = 0; i < 3; ++i) jump = std::max(jump,std::abs(old_eye[i]-e.eye[i]));
        if (!same || jump > 6) { history_valid = false; if (jump > 200) cube_ready = false; old_cameras.clear(); }
        old_eye = e.eye;
        for (auto& v : views)
            for (const auto& past : old_cameras) if (past.region == v.region) v.before = &past;
        const bool traced = rays && e.level > 1;
        stamp("begin");
        s.frame_timing_probe.other("prepare_views");
        copy_geometry(f,all_vertices);
        enlarge();
        s.frame_timing_probe.mark(s.frame_timing_probe.sample.geometry);
        describe_draws(f);
        s.frame_timing_probe.mark(s.frame_timing_probe.sample.draws);
        if (s.frame_timing_probe.enabled) {
            s.frame_timing_probe.sample.solid = solid_draws;
            s.frame_timing_probe.sample.moving = moving_draws;
        }
        constants(f);
        stamp("copy");
        s.frame_timing_probe.world("constants");
        if (traced) {
            build_world(f);
            s.frame_timing_probe.world("build_world_tlas");
        }
        describe_world(traced);
        s.frame_timing_probe.world("describe_world");
        stamp("structures");
        s.frame_timing_probe.world("stamp_structures");
        draw_cube(f);
        if (!traced) {
            draw_sun_maps(f);
            s.frame_timing_probe.maps("sun_maps");
        }
        draw_rain_cover(f);
        s.frame_timing_probe.maps("rain_cover");
        stamp("maps");
        s.frame_timing_probe.maps("stamp_maps");
        const auto light_kind = static_cast<std::size_t>(traced);
        auto& result = history[1-newest];
        auto& past = history[newest];
        for (std::size_t i = 0; i < views.size(); ++i) {
            const auto& view = views[i];
            s.frame_timing_probe.other("view_setup");
            draw_materials(f,view,i);
            s.frame_timing_probe.mark(s.frame_timing_probe.sample.materials);
            stamp("materials");
            screen(seen,ray_pipe[light_kind],{&normal,&depth,&sun_maps},view.area,i);
            stamp("rays");
            s.frame_timing_probe.other("rays");
            if (e.shadow_blur) {
                screen(seen_blur,blur_pipe,{&seen,&normal,&depth},view.area,i,{1,0,0,0});
                screen(seen,blur_pipe,{&seen_blur,&normal,&depth},view.area,i,{0,1,0,0});
            }
            stamp("blur");
            s.frame_timing_probe.other("blur");
            screen(lit,light_pipe[light_kind],{&paint,&normal,&depth,&seen,far_color_ready?&far_color_target:&paint},view.area,i); // fifth slot
            stamp("light");
            s.frame_timing_probe.other("light");
            const bool cast_only = !(view.shows&0x60u);
            if (!cast_only && e.volumetric_fog) {  // a body cut out over the page has no air around it
                screen(fog,fog_pipe[light_kind],{&depth},shrink(view.area,size,fog.size),i);
                screen(lit,add_pipe,{&fog},view.area,i);
            }
            stamp("fog");
            s.frame_timing_probe.other("fog");
            turn(depth,Use::Sample);
            draw_films(f,view,i);
            stamp("effects");
            s.frame_timing_probe.other("effects");
            // Clamp the coverage test to this camera's own depth clear.
            std::array<float,4> covered{};
            if (panel_needs_coverage(view.shows)) {
                const auto& a=view.area;
                const float x=static_cast<float>(a.offset.x), y=static_cast<float>(a.offset.y);
                covered={x,y,x+static_cast<float>(a.extent.width),y+static_cast<float>(a.extent.height)};
            }
            auto& earlier = view.before && view.before->slot >= 0 ? own[static_cast<std::size_t>(view.before->slot)][newest] : past;
            screen(result,temporal_pipe,{&lit,&motion,&depth,&earlier},view.window,i,covered);
            if (view.slot >= 0)
                screen(own[static_cast<std::size_t>(view.slot)][1-newest],temporal_pipe,{&lit,&motion,&depth,&earlier},view.window,i,covered);
            stamp("upscale");
            s.frame_timing_probe.other("upscale");
            draw_rain(f,view,i);
            stamp("rain");
            s.frame_timing_probe.other("rain");
        }
        newest = 1-newest;
        for (std::size_t i = 0; i < bloom_levels; ++i) {
            auto& from = i ? bloom[i-1] : result;
            screen(bloom[i],bloom_pipe,{&from},whole(bloom[i]),0,{1.0f/static_cast<float>(from.size.width),
                   1.0f/static_cast<float>(from.size.height),i ? 1.0f : 0.0f,1.0f/std::max(e.exposure,0.05f)});
        }
        for (std::size_t i = bloom_levels; i-- > 1;)
            screen(bloom[i-1],bloom_add_pipe,{&bloom[i]},whole(bloom[i-1]),0,{1.0f/static_cast<float>(bloom[i].size.width),
                   1.0f/static_cast<float>(bloom[i].size.height),2,0});
        turn(result,Use::Sample);
        for (const auto& view : views) if (view.slot >= 0) turn(own[static_cast<std::size_t>(view.slot)][newest],Use::Sample);
        turn(bloom[0],Use::Sample);
        turn(rain,Use::Sample);
        stamp("bloom");
        s.frame_timing_probe.other("bloom");
        for (auto& view : views) view.before = nullptr;
        old_cameras.clear();
        for (const auto& view : views) old_cameras.push_back({view.region,view.camera,view.slot});
        old_regions = f.camera_regions;
        old_level = e.level;
        history_valid = true;
        ++frame_number;
        return true;
    }
    std::array<float,3> old_eye{};
    // Inside the swapchain pass.
    static constexpr float kPaperNits = 200, kPeakNits = 900;
    // The whole finished frame, from its wide image to the HDR10 screen.
    void to_hdr_screen(VkImageView from, VkImageView screen_view) {
        const VkRect2D area{{0,0},s.surface_extent};
        begin({{screen_view,false}},VK_NULL_HANDLE,false,false,area);
        const auto place = s.fitted();
        if (s.scaled) {
            const VkClearAttachment black{VK_IMAGE_ASPECT_COLOR_BIT,0,{}};
            const VkClearRect all{area,0,1};
            vkCmdClearAttachments(s.command,1,&black,1,&all);
        }
        const VkViewport screen{static_cast<float>(place.offset.x),static_cast<float>(place.offset.y),
                                static_cast<float>(place.extent.width),static_cast<float>(place.extent.height),0,1};
        vkCmdSetViewport(s.command,0,1,&screen);
        vkCmdBindPipeline(s.command,VK_PIPELINE_BIND_POINT_GRAPHICS,hdr_pipe);
        pictures({{from,false}});
        Screen data{};
        data.a = {kPaperNits,s.hdr_test ? 1.0f : 0.0f,0,0};
        vkCmdPushConstants(s.command,layout,VK_SHADER_STAGE_VERTEX_BIT|VK_SHADER_STAGE_FRAGMENT_BIT,0,sizeof(data),&data);
        vkCmdDraw(s.command,3,1,0,0);
        vkCmdEndRenderingKHR(s.command);
    }
    void present(std::size_t region=0,bool covered_only=false) { // optional single panel
        window(full);
        vkCmdBindPipeline(s.command,VK_PIPELINE_BIND_POINT_GRAPHICS,final_pipe);
        Screen data{};
        if (s.hdr) data.a = {1,kPeakNits/kPaperNits,0,0};
        data.a[3] = covered_only ? 1.0f : 0.0f;
        for (std::size_t i = 0; i < views.size(); ++i) {
            if (region && views[i].region!=region) continue; // one scissor
            vkCmdSetScissor(s.command,0,1,&views[i].window);
            use_world(i);
            const auto& view = views[i];
            const auto& finished = view.slot >= 0 ? own[static_cast<std::size_t>(view.slot)][newest] : history[newest];
            const bool raining = rain_in_view(view);
            data.a[2] = raining ? 1.0f : 0.0f;
            const auto& drops = raining ? rain_target(view) : finished;
            pictures({{finished.image.view,false},{bloom[0].image.view,false},{drops.image.view,false}});
            vkCmdPushConstants(s.command,layout,VK_SHADER_STAGE_VERTEX_BIT|VK_SHADER_STAGE_FRAGMENT_BIT,0,sizeof(data),&data);
            vkCmdDraw(s.command,3,1,0,0);
        }
    }

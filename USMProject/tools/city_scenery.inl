// The city past the resident districts ("DISTANCIA DE DIBUJADO"). Included by
// asset_viewer_win32.cpp after the district loader. NATIVE: retail keeps eight
// districts and draws none of their meshes past 167 m (world/draw_reach.h).
//
// A distant district is only a picture: a worker reads its pack as the streamer
// does, throws away what is not drawn, joins the sections with the same material
// and leaves the result for the card. It never enters CityWalk::sectors, so
// collision, scripts, traffic and people go on with the retail districts.

struct CityScenery {
    // Sections that stop being drawn at the same distance.
    struct Tier {
        float limit = 0;  // metres, before the option's scale
        Bounds bounds = empty_bounds();
        float opacity = 0;
    };
    std::shared_ptr<openusm::render::Scenery> mesh;
    std::vector<Batch> batches;            // their texture numbers count in the district's own pictures
    std::vector<std::size_t> batch_tier;
    std::vector<Bounds> batch_bounds;      // per batch, for frustum culling in draw_scenery
    std::vector<Tier> tiers;
    Bounds bounds = empty_bounds();
    std::map<std::uint32_t,bool> pieces;   // what scripts can show or hide here, as it was drawn
    int variant = 0;
    std::size_t triangles = 0;
};

// Which section can be joined with which: everything a draw depends on.
std::string scenery_material(const Batch& batch, std::size_t tier) {
    std::string key;
    const auto add = [&](const auto& value) { key.append(reinterpret_cast<const char*>(&value),sizeof(value)); };
    const auto slot = [&](const std::optional<std::size_t>& at) { add(at ? *at+1 : std::size_t{0}); };
    add(tier);
    slot(batch.texture_index);
    for (const auto& at : batch.time_textures) slot(at);
    for (const auto& at : batch.window_textures) slot(at);
    for (const auto* frames : {&batch.diffuse_frames,&batch.window_frames}) {
        add(frames->size());
        for (const auto at : *frames) add(at);
    }
    if (batch.time_colors) for (const auto colour : *batch.time_colors) add(colour);
    const std::array<bool,8> marks{batch.has_uv,batch.time_colors.has_value(),batch.translucent,batch.additive,batch.cutout,
                                   batch.front_faces_only,batch.surface.clamp_u,batch.surface.clamp_v};
    for (const bool mark : marks) add(mark);
    add(batch.surface.two_sided);
    add(batch.surface.scroll);
    add(batch.surface.sort_offset);
    add(batch.depth_layer);
    add(batch.depth_bias);
    key += batch.shader_name+'|'+batch.material_name+'|'+batch.diffuse_name;
    return key;
}

// One district for the card. Null when nothing of it is drawn this far.
struct CitySceneryJob {
    std::size_t district = 0;
    std::shared_ptr<const CitySectorAssets> assets;
    std::wstring path;
    std::string name;
    int variant = 0;
    TextureMode texture_mode = TextureMode::kNone;
    float nearest_limit = 0;  // sections seen from less than this are left out
    std::map<std::uint32_t,bool> shown;  // CityWalk::map_shown and map_moved
    std::set<std::uint32_t> moved;
#ifdef OPENUSM_HAS_VULKAN
    openusm::render::Viewport* viewport = nullptr;
#endif
    CityScenery result;
    std::exception_ptr error;
    double disk_ms = 0, decode_ms = 0, join_ms = 0;
    std::atomic<bool> finished{false}, cancelled{false};
    PTP_WORK work = nullptr;

    void run() {
        // The frame, the streamer and the sound come first.
        const auto priority = GetThreadPriority(GetCurrentThread());
        SetThreadPriority(GetCurrentThread(),THREAD_PRIORITY_BELOW_NORMAL);
        try {
            result.variant = variant;
            auto started = std::chrono::steady_clock::now();
            if (!cancelled.load(std::memory_order_relaxed)) {
                const auto pack = read_pack_image(path);
                disk_ms = ms_since(started);
                started = std::chrono::steady_clock::now();
                const auto sector = decode_city_sector(pack,*assets,name,variant,texture_mode,false);
                decode_ms = ms_since(started);
                started = std::chrono::steady_clock::now();
                if (!cancelled.load(std::memory_order_relaxed)) join(sector.scene);
                join_ms = ms_since(started);
            }
        } catch (...) {
            error = std::current_exception();
        }
        SetThreadPriority(GetCurrentThread(),priority == THREAD_PRIORITY_ERROR_RETURN ? THREAD_PRIORITY_NORMAL : priority);
        finished.store(true,std::memory_order_release);
    }
    ~CitySceneryJob() {
        if (!work) return;
        WaitForThreadpoolWorkCallbacks(work,TRUE);
        CloseThreadpoolWork(work);
    }
    static void CALLBACK callback(PTP_CALLBACK_INSTANCE,void* context,PTP_WORK) {
        static_cast<CitySceneryJob*>(context)->run();
    }

    // The limits are rounded up to a few: each one splits every material.
    static constexpr std::array<float,5> kTiers{30,60,100,200,100000};
    void join(const Scene& scene) {
        struct Group { Batch state; std::size_t tier = 0; bool solid = false; std::vector<std::uint32_t> indices;
                       Bounds bounds = empty_bounds(); };
        std::map<std::string,std::size_t> known;
        std::vector<Group> groups;
        for (const auto& batch : scene.batches) {
            if (cancelled.load(std::memory_order_relaxed)) return;
            if (!batch.count || batch.broken) continue;
            if (batch.shader_name == "uscolorvol" || batch.shader_name == "us_decal3d") continue;
            bool drawn = batch.visible;
            if (batch.piece) {
                if (const auto found = shown.find(batch.piece); found != shown.end()) drawn = found->second;
                if (moved.count(batch.piece)) drawn = false;
                result.pieces[batch.piece] = drawn;
            }
            const float limit = openusm::world::draw_reach::scenery_limit(batch.reach);
            if (!drawn || limit < nearest_limit) continue;
            const auto tier = static_cast<std::size_t>(std::find_if(kTiers.begin(),kTiers.end()-1,
                [&](float one) { return limit <= one; })-kTiers.begin());
            // [perf] Round 14/15: split merged groups by 128 m spatial
            // cell so draw_scenery can frustum cull per batch.
            // Material-only groups spanned the whole district: at
            // draw_far 2 that submitted up to 6665 draws a frame
            // (measured). The cell comes from the batch's real vertex
            // bounds: batch.reach.centre is the mesh-local sphere
            // centre (near the origin for every batch), which put
            // everything in cell (0,0) and split nothing (round 14
            // measured identical batch counts, e.g. IJ draws=228).
            Bounds here = empty_bounds();
            for (std::size_t vi = batch.first; vi < batch.first+batch.count; ++vi)
                grow(here,scene.vertices[scene.indices[vi]]);
            // OPENUSM_SCENERY_CELL=0 disables the split (A/B; round 15).
            static const float cell_size = [] {
                const char* e = std::getenv("OPENUSM_SCENERY_CELL");
                if (e && e[0] == '0') return 0.0f;
                return 128.0f;
            }();
            const auto cell_key = cell_size > 0
                ? scenery_material(batch,tier) +
                    std::to_string(static_cast<int>(std::floor((here[0]+here[3])*0.5f/cell_size))) + "," +
                    std::to_string(static_cast<int>(std::floor((here[2]+here[5])*0.5f/cell_size)))
                : scenery_material(batch,tier);
            const auto [at,fresh] = known.emplace(cell_key,groups.size());
            if (fresh) {
                groups.push_back({batch,tier,false,{}});
                auto& state = groups.back().state;
                state.reach = {};
                state.piece = 0;
                state.shadow_receiver = false;
                state.part = district;
                state.visible = true;
                state.damage_frames.clear();
                groups.back().solid = !batch.translucent && !batch.additive && !batch.depth_layer && !batch.cutout &&
                                      batch.count%3 == 0 && limit >= 100;
            }
            auto& list = groups[at->second].indices;
            list.insert(list.end(),scene.indices.begin()+static_cast<std::ptrdiff_t>(batch.first),
                        scene.indices.begin()+static_cast<std::ptrdiff_t>(batch.first+batch.count));
        }
        if (groups.empty()) return;
        std::stable_sort(groups.begin(),groups.end(),[](const Group& a, const Group& b) { return a.solid && !b.solid; });

        // Only the pictures and the vertices still in use.
        ModsRows rows;  // MODS: a replaced texture is replaced here too
        const auto mods_held = openusm::mods::snapshot();
        std::vector<std::optional<std::size_t>> picture_of(scene.textures.size());
        std::vector<const openusm::format::DdsImage*> pictures;
#ifdef OPENUSM_HAS_VULKAN
        const auto building_mips = scene_material_mipmaps(scene);
        std::vector<bool> mipmapped;
#endif
        const auto use = [&](std::optional<std::size_t>& slot) {
            if (!slot) return;
            if (*slot >= scene.textures.size() || !scene.textures[*slot].has_pixels()) { slot.reset(); return; }
            auto& to = picture_of[*slot];
            if (!to) {
                to = pictures.size();
                pictures.push_back(rows.pixels(scene.textures[*slot]));
#ifdef OPENUSM_HAS_VULKAN
                mipmapped.push_back(building_mips[*slot]);
#endif
            }
            slot = to;
        };
        const auto use_all = [&](std::vector<std::size_t>& frames) {
            std::vector<std::size_t> kept;
            for (const auto frame : frames) {
                std::optional<std::size_t> slot = frame;
                use(slot);
                if (slot) kept.push_back(*slot);
            }
            frames = std::move(kept);
        };
        constexpr auto kNone = ~std::uint32_t{0};
        std::vector<std::uint32_t> vertex_of(scene.vertices.size(),kNone);
        std::vector<Vertex> vertices;
        std::vector<std::uint32_t> indices;
        std::size_t solid = 0;
        std::array<std::optional<std::size_t>,kTiers.size()> tier_at{};
        for (auto& group : groups) {
            if (cancelled.load(std::memory_order_relaxed)) return;
            auto& state = group.state;
            use(state.texture_index);
            for (auto& slot : state.time_textures) use(slot);
            for (auto& slot : state.window_textures) use(slot);
            use_all(state.diffuse_frames);
            use_all(state.window_frames);
            state.override_slot.reset();
            state.override_source.clear();
            if (!tier_at[group.tier]) {
                tier_at[group.tier] = result.tiers.size();
                result.tiers.push_back({kTiers[group.tier],empty_bounds(),0});
            }
            auto& tier = result.tiers[*tier_at[group.tier]];
            state.first = indices.size();
            state.count = group.indices.size();
            for (const auto from : group.indices) {
                auto& to = vertex_of[from];
                if (to == kNone) {
                    to = static_cast<std::uint32_t>(vertices.size());
                    vertices.push_back(scene.vertices[from]);
                }
                grow(tier.bounds,vertices[to]);
                grow(group.bounds,vertices[to]);
                indices.push_back(to);
            }
            if (group.solid) solid = indices.size();
            result.batch_bounds.push_back(group.bounds);
            result.batches.push_back(std::move(state));
            result.batch_tier.push_back(*tier_at[group.tier]);
        }
        for (const auto& tier : result.tiers)
            for (std::size_t axis = 0; axis < 3; ++axis) {
                result.bounds[axis] = std::min(result.bounds[axis],tier.bounds[axis]);
                result.bounds[axis+3] = std::max(result.bounds[axis+3],tier.bounds[axis+3]);
            }
        result.triangles = indices.size()/3;
#ifdef OPENUSM_HAS_VULKAN
        if (viewport) result.mesh = viewport->prepare_scenery({std::move(vertices),std::move(indices),solid,
                                                               std::move(pictures),std::move(mipmapped)});
#endif
    }
};

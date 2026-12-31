    // "DISTANCIA DE DIBUJADO" (inside struct App): which distant districts
    // (city_scenery.inl) are on the card and how much of each one is drawn.
    struct SceneryBlock {
        CityScenery data;
        // The draws of its sections for one hour and one set of options.
        std::vector<openusm::render::Draw> draws;
        std::vector<std::uint64_t> made_for;
        float away = 0;        // flat metres from the eye to the district
        float nearest_limit = 0;  // promote a distant shell as the player approaches
        float shown() const {  // of the buildings, 0..1
            float most = 0;
            for (const auto& tier : data.tiers) if (tier.limit > 1000) most = tier.opacity;
            return most;
        }
    };
    std::map<std::size_t,SceneryBlock> scenery;
    std::unique_ptr<CitySceneryJob> scenery_job;
    struct SceneryOf {  // what the blocks were made with
        const void* assets = nullptr;
        const void* mods = nullptr;
        TextureMode texture_mode = TextureMode::kNone;
        std::size_t level = 0;
        bool operator==(const SceneryOf& o) const {
            return assets == o.assets && mods == o.mods && texture_mode == o.texture_mode && level == o.level;
        }
    };
    SceneryOf scenery_of;
    std::vector<float> scenery_home;       // by district: how much of it is drawn in detail
    std::vector<std::size_t> scenery_near; // the blocks of this frame, nearest first
    std::chrono::steady_clock::time_point scenery_time{};
    Vec scenery_eye{};
    std::size_t scenery_total = 0, scenery_drawn = 0, scenery_loads = 0;
    bool scenery_reported = false;
    bool scenery_level0_reported = false; // [diag] one SCENERY_DISABLED line per level-0 stretch
    bool scenery_busy = false;  // the picture is still changing

    std::size_t configured_draw_far_level(unsigned fallback = openusm::world::draw_reach::kDrawFarDefault) const {
        const auto max_level = static_cast<unsigned>(openusm::world::draw_reach::kDrawFar.size()-1);
        return std::min(options.draw_far.value_or(fallback),max_level);
    }
    std::size_t draw_far_level() const {
#ifdef OPENUSM_HAS_VULKAN
        if (!city || !render_view) return 0;
        // A tool that measures or compares the retail picture gets the retail distances.
        return configured_draw_far_level(options.hidden ? 0u : openusm::world::draw_reach::kDrawFarDefault);
#else
        return 0;
#endif
    }
    const openusm::world::draw_reach::DrawFar& draw_far() const {
        return openusm::world::draw_reach::kDrawFar[draw_far_level()];
    }
    void release_scenery() {
        if (scenery_job) scenery_job->cancelled.store(true,std::memory_order_relaxed);
        scenery_job.reset();
        scenery.clear();
        scenery_near.clear();
        scenery_home.clear();
        scenery_total = 0;
        scenery_level0_reported = false;
    }

    // Rows T and U are not city: the ship (UF, with a light volume seen through
    // nothing) and the castle (UN) of some scenes stand past the island, VERIFIED
    // by going there; TG, under the sea, is taken for the same (INFERENCE). They
    // are drawn when the game puts the hero there, never as a distant view.
    static bool stage_set(const std::string& name) { return name.size() == 2 && name[0] >= 'T'; }
    // A bridge or a building on a seam can belong to multiple districts.
    // Keep its stand-in until the last of those districts has faded in.
    float drawn_in_detail(const CityWalk::FarHomes& homes) const {
        if (homes.front() >= scenery_home.size()) return 0;
        float covered = 1;
        for (const auto home : homes) {
            if (home >= scenery_home.size()) break;
            covered = std::min(covered,scenery_home[home]);
        }
        return covered;
    }

#ifdef OPENUSM_HAS_VULKAN
    // Once a frame, before its draws: takes the finished district, drops the far
    // ones, asks for the next and moves the opacities. `eye` is the camera.
    void advance_scenery(const Vec& eye, bool outdoors) {
        auto& walk = *city;
        scenery_near.clear();
        scenery_home.assign(walk.districts.size(),0);
        for (const auto& [district,sector] : walk.sectors) if (district < scenery_home.size()) scenery_home[district] = 1;
        const SceneryOf now_of{walk.sector_assets.get(),openusm::mods::snapshot().get(),options.texture_mode,draw_far_level()};
        if (!(now_of == scenery_of)) {
            if (scenery_job) scenery_job->cancelled.store(true,std::memory_order_relaxed);
            // The worker still reads the assets it was given; its result is for nobody.
            scenery.clear();
            scenery_reported = false;
            scenery_busy = true;
            if (scenery_job && !scenery_job->finished.load(std::memory_order_acquire)) return;
            scenery_job.reset();
            scenery_of = now_of;
        }
        const auto now = std::chrono::steady_clock::now();
        const float elapsed = std::min(0.1f,std::chrono::duration<float>(now-std::exchange(scenery_time,now)).count());
        const auto& far_level = draw_far();
        scenery_busy = false;
        // [diag] Level 0 ("ORIGINAL", 167 m detail, 0 MB) never queues
        // scenery shells: say so once per stretch instead of silently
        // showing LOD boxes for every distant district.
        if (!scenery_of.level) {
            if (!scenery_level0_reported) {
                scenery_level0_reported = true;
                std::printf("SCENERY_DISABLED level=0 detail_m=%.0f megabytes=0\n",static_cast<double>(far_level.detail));
            }
            return;
        }
        scenery_level0_reported = false;
        if (!walk.sector_assets) return;

        const auto pieces_changed = [&](const CityScenery& data) {
            return std::any_of(data.pieces.begin(),data.pieces.end(),[&](const auto& piece) {
                if (walk.map_moved.count(piece.first)) return piece.second;
                const auto found = walk.map_shown.find(piece.first);
                return found != walk.map_shown.end() && found->second != piece.second;
            });
        };
        // Never submit distant work ahead of the hero's next playable sector,
        // including the frames spent uploading its textures after CPU decode.
        const bool background = streams_in_background();
        const bool near_busy = walk.stream_job.job || (background && !walk.streamer.settled());
        const auto away = [&](std::size_t i) {
            return openusm::world::district_streaming_distance(walk.districts[i],{eye[0],walk.districts[i].center[1],eye[2]});
        };
        // Finished scenery can keep drawing in these states. Only playable sector
        // streaming may promote jobs while a cutscene is up. Pause keeps its frozen frame.
        const bool suspend_far = paused_for_streaming() || walk.igc;
        if (!suspend_far && !near_busy && scenery_job && scenery_job->finished.load(std::memory_order_acquire)) {
            auto job = std::move(scenery_job);
            const auto at = job->district;
            if (job->error) {
                try { std::rethrow_exception(job->error); }
                catch (const std::exception& error) { std::printf("SCENERY_FAILED name=%s %s\n",walk.districts[at].name.c_str(),error.what()); }
            }
            const bool wanted = !job->cancelled.load(std::memory_order_relaxed) && away(at) <= far_level.detail &&
                                !walk.sectors.count(at) && walk.district_variant(at) == job->variant;
            if (wanted && job->result.mesh && !render_view->scenery_resident(*job->result.mesh)) {
                // Leave the old shell (or the skyline) visible throughout the
                // transfer, then promote the finished replacement atomically.
                render_view->upload_scenery(job->result.mesh,background);
                scenery_job = std::move(job);
            } else if (!wanted) {
                std::printf("SCENERY_LOAD_SKIP name=%s away=%.0f detail=%.0f resident=%d variant_ok=%d cancelled=%d\n",
                            walk.districts[at].name.c_str(),static_cast<double>(away(at)),
                            static_cast<double>(far_level.detail),
                            walk.sectors.count(at)?1:0,
                            walk.district_variant(at)==job->variant?1:0,
                            job->cancelled.load(std::memory_order_relaxed)?1:0);
            } else if (wanted) {
                auto& block = scenery[at];
                const auto opacity = block.shown();
                block = {};
                block.data = std::move(job->result);
                block.nearest_limit = job->nearest_limit;
                for (auto& tier : block.data.tiers) tier.opacity = opacity;
                ++scenery_loads;
                std::printf("SCENERY_LOAD_DONE name=%s variant=%d draws=%zu triangles=%zu bytes=%zu disk_ms=%.1f decode_ms=%.1f join_ms=%.1f textures_mb=%.1f\n",
                            walk.districts[at].name.c_str(),job->variant,block.data.batches.size(),block.data.triangles,
                            block.data.mesh ? render_view->scenery_bytes(*block.data.mesh) : 0,job->disk_ms,
                            job->decode_ms,job->join_ms,static_cast<double>(render_view->scenery_picture_bytes())/1048576);
                if (options.hidden)
                    std::printf("SCENERY name=%s draws=%zu triangles=%zu bytes=%zu disk_ms=%.1f decode_ms=%.1f join_ms=%.1f textures_mb=%.1f\n",
                                walk.districts[at].name.c_str(),block.data.batches.size(),block.data.triangles,
                                block.data.mesh ? render_view->scenery_bytes(*block.data.mesh) : 0,job->disk_ms,
                                job->decode_ms,job->join_ms,static_cast<double>(render_view->scenery_picture_bytes())/1048576);
            }
        }

        const bool cut = std::hypot(eye[0]-scenery_eye[0],eye[1]-scenery_eye[1],eye[2]-scenery_eye[2]) > 8;
        scenery_eye = eye;
        const auto chosen_mb = options.remaster_edition ? options.resources[resource_settings::SceneryMb] : 0u;
        const std::size_t budget = (chosen_mb ? chosen_mb : far_level.megabytes)<<20;
        const auto used = [&] { return scenery_total+render_view->scenery_picture_bytes(); };
        const float step = cut ? 1 : openusm::world::draw_reach::kOpacityStep*60*elapsed;
        scenery_total = 0;
        for (auto it = scenery.begin(); it != scenery.end();) {
            auto& block = it->second;
            block.away = away(it->first);
            // Dropped well past the distance it came at: a street corner loads nothing twice.
            if (block.away > far_level.detail*1.15f+50) {
                it = scenery.erase(it);
                continue;
            }
            if (block.data.mesh) scenery_total += render_view->scenery_bytes(*block.data.mesh);
            const bool resident = walk.sectors.count(it->first) != 0;
            const bool ready = block.data.mesh != nullptr;
            for (auto& tier : block.data.tiers) {
                const auto& b = tier.bounds;
                const float x = std::max({b[0]-eye[0],0.0f,eye[0]-b[3]}), z = std::max({b[2]-eye[2],0.0f,eye[2]-b[5]});
                const bool seen = ready && block.away <= far_level.detail*1.1f+20 && std::hypot(x,z) <= tier.limit*far_level.scale;
                // Behind a resident district it keeps the opacity to take its place at once.
                const float before = tier.opacity;
                tier.opacity = resident ? (ready ? 1.0f : 0.0f) : std::clamp(tier.opacity+(seen ? step : -step),0.0f,1.0f);
                scenery_busy = scenery_busy || tier.opacity != before;
            }
            if (ready && !resident) {
                scenery_home[it->first] = block.shown();
                scenery_near.push_back(it->first);
            }
            ++it;
        }
        std::sort(scenery_near.begin(),scenery_near.end(),[&](std::size_t a, std::size_t b) {
            return scenery.at(a).away < scenery.at(b).away; });

        // Use the existing skyline until a district has all of its buffers.
        // Never read the eight full-detail districts a second time. Queue at
        // most one distant transfer, including after a camera cut.
        scenery_busy = scenery_busy || scenery_job != nullptr;
        if (suspend_far || scenery_job || !outdoors || near_busy) return;
        const auto in_view = [&](const auto& district) {
            // Conservative horizontal frustum, expanded to prefetch around a
            // turn. OBB half axes include tall buildings when looking down.
            const float dx = district.center[0]-eye[0], dy = district.center[1]-eye[1], dz = district.center[2]-eye[2];
            const float depth = dx*view._13+dy*view._23+dz*view._33;
            const float side = dx*view._11+dy*view._21+dz*view._31;
            float margin = 100.0f;
            for (const auto& axis : district.half_axes)
                margin += std::abs(axis[0]*view._13+axis[1]*view._23+axis[2]*view._33)
                         +std::abs(axis[0]*view._11+axis[1]*view._21+axis[2]*view._31)*projection._11;
            return std::abs(side)*projection._11 <= depth+margin;
        };
        // Only distant silhouettes are needed outside the middle ring. Drop
        // small batches before joining vertices and resolving their textures.
        // Each promotion happens before the next tier can become visible.
        const auto nearest_limit = [&](float metres) {
            const float tier_distance = std::max(100.0f,metres-100.0f)/far_level.scale;
            // A tier contains all meshes up to its upper limit. Keep the
            // entire tier when it enters range, including its smallest meshes.
            float cutoff = 100.0f/far_level.scale;
            for (const float limit : CitySceneryJob::kTiers) {
                if (limit >= tier_distance) break;
                cutoff = std::max(cutoff,limit);
            }
            return cutoff;
        };
        std::optional<std::size_t> next;
        float best = FLT_MAX;
        for (std::size_t i = 0; i < walk.districts.size() && i < walk.district_packs.size(); ++i) {
            if (walk.district_packs[i].empty() || (walk.district_flags[i]&0x22u) || (i < walk.district_locks.size() && walk.district_locks.locked(i))) continue;
            if (stage_set(walk.districts[i].name) || walk.sectors.count(i)) continue;
            const float metres = away(i);
            if (metres > far_level.detail || metres >= best) continue;
            // The inner ring loads in every direction. Farther away keep the
            // native LOD behind us, with a margin for rotating the camera.
            if (metres > 350 && !in_view(walk.districts[i])) continue;
            if (const auto known = scenery.find(i); known != scenery.end() && known->second.data.variant == walk.district_variant(i) &&
                known->second.nearest_limit <= nearest_limit(metres) && !pieces_changed(known->second.data)) continue;
            best = metres;
            next = i;
        }
        if (!next) {
            if (!std::exchange(scenery_reported,true)) {
                for (std::size_t i = 0; i < walk.district_locks.size() && i < walk.districts.size(); ++i)
                    if (walk.district_locks.locked(i) && !(walk.district_flags[i]&0x22u) && away(i) <= far_level.detail)
                        std::printf("SCENERY_LOCKED name=%s\n",walk.districts[i].name.c_str());
                std::printf("SCENERY_READY level=%zu districts=%zu mesh_mb=%.1f textures_mb=%.1f\n",scenery_of.level,scenery.size(),
                            static_cast<double>(scenery_total)/1048576,static_cast<double>(render_view->scenery_picture_bytes())/1048576);
            }
            return;
        }
        if (used() > budget) {
            // Full: only a nearer district takes the place of the farthest one.
            auto farthest = scenery.end();
            for (auto it = scenery.begin(); it != scenery.end(); ++it)
                if (farthest == scenery.end() || it->second.away > farthest->second.away) farthest = it;
            if (farthest == scenery.end() || farthest->second.away < best+100) return;
            // The draw list and stand-in coverage were assembled before the
            // budget check. Invalidate both now, except for a playable sector.
            const auto district = farthest->first;
            scenery_near.erase(std::remove(scenery_near.begin(),scenery_near.end(),district),scenery_near.end());
            if (!walk.sectors.count(district)) scenery_home[district] = 0;
            scenery.erase(farthest);
            return;
        }
        scenery_job = std::make_unique<CitySceneryJob>();
        auto& job = *scenery_job;
        job.district = *next;
        std::printf("SCENERY_LOAD_BEGIN name=%s away=%.0f detail=%.0f\n",
                    walk.districts[*next].name.c_str(),static_cast<double>(best),
                    static_cast<double>(far_level.detail));
        job.assets = walk.sector_assets;
        job.variant = walk.district_variant(*next);
        job.path = walk.district_pack(*next,job.variant);
        job.name = walk.districts[*next].name;
        job.texture_mode = options.texture_mode;
        // Nothing nearer than this is ever drawn from here.
        job.nearest_limit = nearest_limit(best);
        job.shown = walk.map_shown;
        job.moved = walk.map_moved;
        job.viewport = render_view.get();
        scenery_busy = true;
        // [diag] The Linux shim threadpool is a no-op stub
        // (CreateThreadpoolWork returns nullptr), so a background job
        // could never run here: the old reset-and-retry re-chose the
        // same district every frame (554 begins, 0 completions,
        // measured round 13) and distant shells never loaded on Linux
        // at any draw-far level. Fall back to the synchronous run the
        // city streamer already uses (start_city_streaming), reached
        // only on a frame where the near streamer is idle, and let
        // the pickup above promote it on a later frame.
        job.work = background ? CreateThreadpoolWork(&CitySceneryJob::callback,&job,nullptr) : nullptr;
        if (job.work) SubmitThreadpoolWork(job.work);
        else {
            std::printf("SCENERY_LOAD_SYNC name=%s away=%.0f\n",
                        job.name.c_str(),static_cast<double>(best));
            job.run();
        }
    }

    // Puts the blocks of this frame in its lists. `make(batch,pass,slot)` is
    // render_vulkan's own batch_draw with the block's textures.
    template<class Make>
    void draw_scenery(openusm::render::Frame& frame, const std::array<std::array<float,4>,5>* planes, const std::vector<std::uint64_t>& state,
                      const Make& make, std::vector<openusm::render::Draw>& decals,
                      std::vector<std::pair<float,openusm::render::Draw>>& translucent) {
        using namespace openusm::render;
        scenery_drawn = 0;
        for (const auto district : scenery_near) {
            auto& block = scenery.at(district);
            auto& data = block.data;
            frame.scenery.push_back(data.mesh.get());
            const auto number = static_cast<std::uint32_t>(frame.scenery.size());
            if (block.shown() <= 0 || (planes && box_outside(data.bounds,*planes))) continue;
            const auto light_mode = drawn_level();
            if (block.made_for != state) {
                block.made_for = state;
                block.draws.clear();
                const auto slot = [&](const std::optional<std::size_t>& index) {
                    return index ? render_view->scenery_texture(*data.mesh,*index) : 0u; };
                for (const auto& batch : data.batches) {
                    const bool culled = batch.front_faces_only || !batch.surface.two_sided;
                    const auto pass = batch.translucent ? (batch.depth_layer ? (batch.additive ? Pass::AdditiveDecal : Pass::Decal)
                                                                             : batch.additive ? Pass::Additive : Pass::Translucent)
                                    : batch.depth_layer ? (culled ? Pass::OpaqueFrontDecal : Pass::OpaqueDecal)
                                                        : culled ? Pass::OpaqueFront : Pass::Opaque;
                    // An opaque section keeps the flags batch_draw gives the opaque ones.
                    auto draw = make(batch,batch.translucent ? pass : Pass::Opaque,slot);
                    draw.pass = pass;
                    draw.tint[3] = 1;
                    draw.surface = light_mode ? light_surface(batch) : Surface::Plain;
                    block.draws.push_back(draw);
                }
            }
            std::array<bool,CitySceneryJob::kTiers.size()> outside{};
            for (std::size_t i = 0; i < data.tiers.size(); ++i) {
                const auto& tier = data.tiers[i];
                outside[i] = tier.opacity <= 0 || (planes && box_outside(tier.bounds,*planes));
            }
            for (std::size_t i = 0; i < block.draws.size(); ++i) {
                const auto& batch = data.batches[i];
                if (outside[data.batch_tier[i]]) continue;
                // [perf] Round 14: per-batch frustum cull (spatial cells
                // from join()). Block/tier tests alone submitted every
                // batch of every shown district every frame.
                if (planes && i < data.batch_bounds.size() && box_outside(data.batch_bounds[i],*planes)) continue;
                auto draw = block.draws[i];
                if (batch.additive && !draw.diffuse) continue;
                const float opacity = data.tiers[data.batch_tier[i]].opacity;
                if (opacity < 1) draw.flags |= distance_dither(1-opacity,false);
                if (batch.surface.scrolls()) draw.scroll = scroll_offset(batch.surface.scroll,material_time);
                draw.scenery = number;
                ++scenery_drawn;
                if (batch.translucent) {
                    const auto& b = data.tiers[data.batch_tier[i]].bounds;
                    const Vec at{(b[0]+b[3])*0.5f,(b[1]+b[4])*0.5f,(b[2]+b[5])*0.5f};
                    translucent.emplace_back(translucent_key(at[0]*view._13+at[1]*view._23+at[2]*view._33+view._43,0.0f,batch.surface.sort_offset),draw);
                } else if (batch.depth_layer) decals.push_back(draw);
                else frame.draws.push_back(draw);
            }
        }
    }
#endif

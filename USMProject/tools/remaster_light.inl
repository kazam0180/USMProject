// Members of App: what the remastered picture (vulkan_enhanced.inl) needs to know
// about a frame. NATIVE: only light and materials; nothing here moves the game.

    static constexpr unsigned kPictureLevels = 4;  // original, high, ultra, ray tracing
    std::uint64_t light_scene = 0;                 // counts the scenes handed to the renderer
    std::uint64_t light_known = ~std::uint64_t{0}, light_signature = 0, light_revision = 0;
    std::vector<openusm::render::Surface> light_surfaces;             // by batch
    std::vector<std::pair<std::uint32_t,std::uint32_t>> light_first;  // first index -> batch
    std::vector<std::size_t> light_body;  // first solid batch per part, for traffic visibility
    std::vector<openusm::render::Draw> light_solid;
    std::vector<openusm::render::PointLight> light_lamps;

    // The hour the picture shows. The game keeps its own (options.city_time): the
    // renderer borrows that field while it assembles a frame and gives it back.
    struct LightClock { std::size_t from = 0, to = 0; float blend = 0; bool own = false; float turn = 0; };
    LightClock light_clock;
    LightClock light_hour() const {
        const auto retail = options.city_time;
        LightClock out{retail,retail,0,false,0};
        const bool story = !city || city->campaign || city->interior_return || (city->igc && city->igc->camera);
        if (!picture_level() || !options.picture_time || story) return out;
        out.own = true;
        static constexpr std::array<std::size_t,6> fixed{0,0,0,3,1,2};
        if (options.picture_time != 1) {
            out.from = out.to = fixed[std::min<std::size_t>(options.picture_time,5)];
            out.turn = -1;
            return out;
        }
        // One turn is 24 minutes: day, sunset, night and dawn.
        struct Step { float until; std::size_t from, to; };
        static constexpr std::array<Step,8> steps{{{0.44f,0,0},{0.50f,0,3},{0.56f,3,3},{0.62f,3,1},{0.88f,1,1},{0.93f,1,3},{0.96f,3,3},{1.0f,3,0}}};
        static const char* const held = std::getenv("OPENUSM_TURN");  // captures: 0..1, a moment of the cycle
        const float turn = held ? std::clamp(static_cast<float>(std::atof(held)),0.0f,0.9999f)
                                : static_cast<float>((GetTickCount64()+picture_time_shift)%1440000)/1440000.0f;
        float since = 0;
        for (const auto& step : steps) {
            if (turn < step.until) {
                out.from = step.from;
                out.to = step.to;
                out.blend = step.from == step.to ? 0 : (turn-since)/(step.until-since);
                break;
            }
            since = step.until;
        }
        out.turn = turn;
        return out;
    }
    std::uint64_t picture_time_shift = 120000-GetTickCount64()%1440000;  // a session starts in the morning
    // Windows and walls change one building at a time while an hour gives way to the next.
    std::size_t light_phase(const Batch& batch, std::size_t phase) const {
        if (!light_clock.own || light_clock.from == light_clock.to) return phase;
        const auto pick = static_cast<float>((batch.part*2654435761u>>7)&1023u)/1023.0f;
        return light_clock.blend*1.1f-0.05f > pick ? light_clock.to : light_clock.from;
    }
    struct LightHourGuard {  // puts the game's own hour back, whatever way the frame ends
        std::size_t& hour;
        std::size_t kept;
        bool* rain;
        bool rained;
        ~LightHourGuard() {
            hour = kept;
            if (rain) *rain = rained;
        }
    };
    // Comic pages are drawn by the original path (light_frame): while one is up
    // nothing may be left out for the remaster to draw.
    bool page_shown = false;
    unsigned drawn_level() const {
        return page_shown && !render_stages::on(render_stages::Panels) ? 0u : picture_level();
    }
    unsigned picture_level() const {
        if (!options.remaster_edition || !render_view || !render_view->enhanced_available()) return 0;
        const unsigned best = render_view->rays_available() ? 3 : 1;
        return std::min(options.picture,best);
    }
    float picture_scale() const {
        if (options.picture_scale) return static_cast<float>(std::clamp(options.picture_scale,50u,100u))/100.0f;
        // Automatic: as many pixels as a mid-range card lights in a 60 Hz frame.
        const float window_pixels = std::max(1.0f,static_cast<float>(width)*static_cast<float>(height));
        const auto target = options.resources[resource_settings::AutoHeight];
        if (target && height) return std::clamp(static_cast<float>(target)/static_cast<float>(height),0.5f,1.0f);
        const float budget = picture_level() > 1 ? 1.55e6f : 1.8e6f;
        return std::clamp(std::sqrt(budget/window_pixels),0.5f,1.0f);
    }

    static bool light_has(std::string_view text, std::initializer_list<std::string_view> words) {
        return std::any_of(words.begin(),words.end(),[&](std::string_view w) { return text.find(w) != std::string::npos; });
    }
    // Fountains, ponds and puddles: the water drawings of the city. By texture,
    // because "water" and "fountain" also name towers, basins, floors and signs.
    static std::optional<openusm::render::Surface> light_water(std::string_view name) {
        if (light_has(name,{"nat_waterfall2","waterpud"})) return openusm::render::Surface::Water;  // level sheets
        if (light_has(name,{"nat_waterfall","ig_waterfall","je_waterfall"})) return openusm::render::Surface::Fall;
        return std::nullopt;
    }
    // What a batch is made of, from the retail shader and the names of its material.
    openusm::render::Surface light_surface(const Batch& batch) const { return classify_surface(scene,batch); }
    static openusm::render::Surface classify_surface(const Scene& scene,const Batch& batch) {
        using openusm::render::Surface;
        std::string name;
        name.reserve(batch.diffuse_name.size()+1+batch.material_name.size());
        name.append(batch.diffuse_name).append("|").append(batch.material_name);
        for (auto& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (batch.person) {
            std::string pack;
            if (const auto slot = batch.diffuse_slot(); slot && *slot < scene.textures.size())
                for (const auto c : scene.textures[*slot].source.pack) pack += static_cast<char>(c < 128 ? std::tolower(static_cast<int>(c)) : '?');
            const auto at = pack.find_last_of("\\/");
            if (at != std::string::npos) pack.erase(0,at+1);
            // Carnage is red: the symbiote's black skin would eat his paint.
            if (light_has(pack,{"carnage"}) || light_has(name,{"carnage"})) return Surface::Person;
            return light_has(pack,{"venom","carnage","symb"}) || light_has(name,{"venom","carnage","symb"}) ? Surface::Symbiote : Surface::Person;
        }
        if (const auto water = light_water(std::string_view{name}.substr(0,batch.diffuse_name.size()))) return *water;
        if (batch.additive) return Surface::Glow;
        if (batch.shader_name.find("ocean") != std::string::npos) return Surface::Water;
        if (batch.shader_name == "usstreet" || batch.shader_name == "usfloor" ||
            light_has(name,{"street","road","sidewalk","asphalt","pavement","crosswalk","curb","roof","ground"})) return Surface::Ground;
        if (light_has(name,{"tree","leaf","leaves","bush","ivy","hedge","foliage","grass"})) return Surface::Foliage;
        // Vehicles: every texture of theirs is a "vcl_" one.
        if (light_has(name,{"vcl_","mod_car_","checkercab"})) {
            if (light_has(name,{"tire","interior","_int|","bottum","bottom","engine","wreck","damage","broken"}) ||
                (name.size() > 4 && name.compare(name.size()-4,4,"_int") == 0)) return Surface::CarMatte;
            return light_has(name,{"glass","window"}) ? Surface::CarGlass : Surface::CarPaint;
        }
        if (light_has(name,{"metal","steel","chrome","car_","taxi","truck","vehicle","hydrant","pipe","fire_escape"})) return Surface::Metal;
        return Surface::Plain;
    }
    // Spatial hash of mutable light centres, in 16 m cells. Hash collisions
    // only add candidates: the original geometric test still decides, and
    // the smallest matching index wins even when several cells overlap.
    struct LightGrid {
        static constexpr unsigned side = 32;
        std::array<std::vector<std::size_t>,side*side> buckets;
        static int cell(float v) {
            return std::isfinite(v) ? static_cast<int>(std::floor(std::clamp(v/16,-1e7f,1e7f))) : 0;
        }
        static std::size_t slot(int x, int z) {
            return (static_cast<unsigned>(z)%side)*side+static_cast<unsigned>(x)%side;
        }
        static std::size_t bucket(float x, float z) { return slot(cell(x),cell(z)); }
        void move(std::size_t index, std::size_t from, std::size_t to) {
            if (from == to) return;
            auto& old = buckets[from];
            old.erase(std::find(old.begin(),old.end(),index));
            buckets[to].push_back(index);
        }
        template<class Match>
        std::size_t first(float x, float z, float radius, std::size_t best, const Match& match) const {
            const auto x0 = cell(x-radius), x1 = cell(x+radius);
            const auto z0 = cell(z-radius), z1 = cell(z+radius);
            for (int iz = z0; iz <= z1; ++iz)
                for (int ix = x0; ix <= x1; ++ix)
                    for (const auto index : buckets[slot(ix,iz)])
                        if (index < best && match(index)) best = index;
            return best;
        }
    };
    // Street lamps: the posts the retail districts hold (material
    // "obj_streetlamp"). The light hangs from the top of each one.
    std::vector<Vec> light_street;
    std::map<std::string,std::size_t> light_posts;  // their shaders, for the report
    static void light_find_lamps(const Scene& scene, std::vector<Vec>& light_street,
                                 std::map<std::string,std::size_t>& light_posts, bool trace) {
        light_street.clear();
        light_posts.clear();
        struct Post { float x, z, low, high; std::size_t corners; };
        std::vector<Post> posts;
        LightGrid grid;
        std::vector<const Batch*> lamp_batches;
        const auto of_lamp = [](const Batch& batch) {
            const auto is = [](const std::string& name) { return name.find("obj_streetlamp") != std::string::npos; };
            return is(batch.material_name) || is(batch.diffuse_name);
        };
        const auto each = [&](const Batch& batch, auto&& use) {
            for (std::size_t i = batch.first; i < batch.first+batch.count && i < scene.indices.size(); ++i)
                use(scene.vertices[scene.indices[i]]);
        };
        const auto post_at = [&](float x, float z) {
            return grid.first(x,z,4,posts.size(),[&](std::size_t i) {
                return std::abs(posts[i].x-x) < 4 && std::abs(posts[i].z-z) < 4;
            });
        };
        for (const auto& batch : scene.batches) {
            if (!of_lamp(batch) || (!scene.parts.empty() && !scene.parts[batch.part].static_vertices)) continue;
            lamp_batches.push_back(&batch);
            if (trace) ++light_posts[batch.shader_name];
            each(batch,[&](const Vertex& v) {
                const auto index = post_at(v.x,v.z);
                if (index == posts.size()) {
                    grid.buckets[LightGrid::bucket(v.x,v.z)].push_back(index);
                    posts.push_back({v.x,v.z,v.y,v.y,1});
                    return;
                }
                auto& post = posts[index];
                const auto old = LightGrid::bucket(post.x,post.z);
                ++post.corners;
                post.x += (v.x-post.x)/static_cast<float>(post.corners);
                post.z += (v.z-post.z)/static_cast<float>(post.corners);
                grid.move(index,old,LightGrid::bucket(post.x,post.z));
                post.low = std::min(post.low,v.y);
                post.high = std::max(post.high,v.y);
            });
        }
        std::vector<std::array<float,4>> heads(posts.size());
        for (const auto* batch : lamp_batches) {
            each(*batch,[&](const Vertex& v) {
                const auto index = post_at(v.x,v.z);
                if (index == posts.size() || v.y < posts[index].high-0.7f) return;
                auto& head = heads[index];
                head[0] += v.x;
                head[1] += v.y;
                head[2] += v.z;
                head[3] += 1;
            });
        }
        for (std::size_t i = 0; i < posts.size(); ++i)
            if (heads[i][3] > 0)  // some districts keep the lamp apart from its pole
                light_street.push_back({heads[i][0]/heads[i][3],heads[i][1]/heads[i][3]-0.35f,heads[i][2]/heads[i][3]});
    }
    static void prepare_city_lights(const Scene& source, CityLightIndex& out, bool trace) {
        out.surfaces.reserve(source.batches.size()+1024);
        for (const auto& batch : source.batches) out.surfaces.push_back(classify_surface(source,batch));
        beam_index_scene(source,out.lamps,out.surfaces,trace);
        light_find_lamps(source,out.street,out.posts,trace);
    }
    void light_index_scene() {
        const CostSpan light_cost("light_index");
        if (light_known == light_scene && light_surfaces.size() == scene.batches.size()) return;
        light_known = light_scene;
        // The scene builder appends the actor and traffic batches after the
        // worker's static prefix. Lights only use static vertices. Classify
        // the appended batches here, with the final texture bindings.
        auto indexed = std::move(prepared_lights);
        if (indexed && (!city || indexed->surfaces.size() > scene.batches.size())) indexed.reset();
        if (indexed) {
            light_surfaces = std::move(indexed->surfaces);
            beam_lamps = std::move(indexed->lamps);
            light_street = std::move(indexed->street);
            light_posts = std::move(indexed->posts);
            if (g_trace_assets) std::printf("CITY_LIGHT_INDEX static=%zu total=%zu\n",light_surfaces.size(),scene.batches.size());
        } else light_surfaces.clear();
        light_first.clear();
        light_body.assign(scene.parts.size(),scene.batches.size());
        light_surfaces.reserve(scene.batches.size());
        light_first.reserve(scene.batches.size());
        std::map<std::string,std::size_t> shaders;
        for (std::size_t i = 0; i < scene.batches.size(); ++i) {
            const auto& batch = scene.batches[i];
            if (i >= light_surfaces.size()) light_surfaces.push_back(light_surface(batch));
            if (batch.count) light_first.emplace_back(static_cast<std::uint32_t>(batch.first),static_cast<std::uint32_t>(i));
            if (batch.count && batch.part < light_body.size() && !batch.additive && !batch.translucent &&
                !batch.damage_of && light_body[batch.part] == scene.batches.size()) light_body[batch.part] = i;
            if (g_trace_assets && city) shaders[batch.shader_name.empty() ? "-" : batch.shader_name] += batch.count/3;
        }
        if (!std::is_sorted(light_first.begin(),light_first.end())) std::sort(light_first.begin(),light_first.end());
        if (!indexed) beam_index_scene(scene,beam_lamps,light_surfaces,g_trace_assets);
        light_signature = 0;
        if (city) {
            if (g_trace_assets || options.hidden) {
                std::printf("REMASTER_LIGHT batches=%zu",scene.batches.size());
                for (const auto& [name, triangles] : shaders) std::printf(" %s=%zu",name.c_str(),triangles);
                std::printf("\n");
            }
            if (!indexed) light_find_lamps(scene,light_street,light_posts,g_trace_assets);
            // S04 can build the opening arena synchronously without a streamed
            // lighting index. Keep just the district prefix for the tank, cast
            // and phase changes. Both lamp passes ignore dynamic vertices.
            if (!indexed && !city->chapter_lights && city->campaign && city->campaign->chapter &&
                std::string_view(city->campaign->chapter->script) == "s04_rhino_beatdown" &&
                city->static_mark.live == &scene && city_static_kept(*city)) {
                const auto count = city->static_mark.sizes[4];
                if (count && count <= light_surfaces.size() &&
                    std::none_of(scene.batches.begin()+static_cast<std::ptrdiff_t>(count),scene.batches.end(),
                                 [&](const Batch& b) { return b.part >= scene.parts.size() || scene.parts[b.part].static_vertices; })) {
                    auto saved = std::make_unique<CityLightIndex>();
                    saved->surfaces.assign(light_surfaces.begin(),light_surfaces.begin()+static_cast<std::ptrdiff_t>(count));
                    saved->lamps = beam_lamps;
                    saved->street = light_street;
                    saved->posts = light_posts;
                    city->chapter_lights = std::move(saved);
                    if (g_trace_assets || std::getenv("OPENUSM_TEST_CPU_TRACE"))
                        std::printf("S04_LIGHT_PREFIX static=%zu total=%zu lamps=%zu street=%zu\n",
                                    count,scene.batches.size(),beam_lamps.size(),light_street.size());
                }
            }
            if (static bool said = false; !said && std::getenv("OPENUSM_MATERIALS")) {  // what glows, blends or is water
                said = true;
                std::map<std::string,std::array<float,5>> kinds;
                for (const auto& batch : scene.batches) {
                    if (!batch.count || !(batch.additive || batch.translucent || batch.shader_name.find("ocean") != std::string::npos)) continue;
                    const auto& v = scene.vertices[scene.indices[batch.first]];
                    auto& kind = kinds[batch.shader_name+(batch.additive ? " additive " : " blended ")+batch.material_name+" | "+batch.diffuse_name];
                    kind = {kind[0]+static_cast<float>(batch.count/3),kind[1]+1,v.x,v.y,v.z};
                }
                for (const auto& [name, kind] : kinds)
                    std::printf("REMASTER_MATERIAL %s triangles=%.0f batches=%.0f at=%.1f,%.1f,%.1f\n",name.c_str(),static_cast<double>(kind[0]),
                                static_cast<double>(kind[1]),static_cast<double>(kind[2]),static_cast<double>(kind[3]),static_cast<double>(kind[4]));
            }
            if (!g_trace_assets) return;
            std::printf("REMASTER_LAMPS streetlamps=%zu",light_street.size());
            for (const auto& [name, count] : light_posts) std::printf(" %s=%zu",name.c_str(),count);
            std::printf("\n");
        }
    }
    // The surfaces rays and shadow maps see.
    bool light_blocks(const Batch& batch, std::size_t index) const {
        using openusm::render::Surface;
        if (!batch.count || batch.count%3 || !visible(batch) || batch.translucent || batch.additive || batch.depth_layer) return false;
        if (batch.shader_name == "us_decal3d" || batch.shader_name == "uscolorvol" || batch.shader_name == "uslod") return false;
        if (light_surfaces[index] == Surface::Water) return false;
        for (const auto& sky : city->sky_parts) if (sky && *sky == batch.part) return false;
        return !(city->lod_part && index >= city->lod_first_batch && index < city->lod_first_batch+city->lod_batches.size());
    }
    // Retail paints the hour on every surface. The new light brings most of
    // that colour itself, so only part of the paint stays.
    static std::array<float,4> light_tint(std::uint32_t tint) {
        std::array<float,4> out{static_cast<float>((tint>>16)&255u)/255,static_cast<float>((tint>>8)&255u)/255,
                                static_cast<float>(tint&255u)/255,1};
        const float grey = 0.3f*out[0]+0.5f*out[1]+0.2f*out[2];
        for (std::size_t i = 0; i < 3; ++i) out[i] = grey+(out[i]-grey)*0.35f;
        return out;
    }
    openusm::render::Draw light_draw(const Batch& batch, std::size_t index, std::size_t phase) const {
        using namespace openusm::render;
        const auto slot = [&](const std::optional<std::size_t>& at) {
            return at && *at < scene.textures.size() && scene.textures[*at].has_pixels() ? static_cast<std::uint32_t>(*at+1) : 0u; };
        Draw draw{static_cast<std::uint32_t>(batch.first),static_cast<std::uint32_t>(batch.count)};
        draw.diffuse = batch.has_uv ? slot(batch.diffuse_slot(phase)) : 0u;
        draw.secondary = draw.diffuse && !batch.person ? slot(batch.window_slot(phase,0)) : 0u;
        draw.tint = batch.time_colors ? light_tint(static_cast<std::uint32_t>((*batch.time_colors)[phase])) : std::array<float,4>{1,1,1,1};
        draw.flags = (draw.diffuse ? Textured : 0u) | (draw.diffuse && !batch.person ? VertexTint : 0u) | (draw.secondary ? WindowMap : 0u) |
                     (draw.diffuse && (batch.cutout || (batch.person && batch.person->blend)) ? AlphaTest : 0u);
        draw.surface = light_surfaces[index];
        // The same marks as on screen: what a mirror shows is drawn by them too.
        if (draw.diffuse && city->light_ramp_slot && openusm::world::city_gradients::uses_ramps(batch.shader_name))
            draw.flags |= BuildingLight | (batch.shader_name == "usbuildingglass" ? WindowUv : 0u);
        if (draw.diffuse && batch.person && batch.person->ready()) {
            const auto& material = *batch.person;
            draw.secondary = material.sphere_index ? slot(material.sphere_index) : draw.diffuse;
            draw.flags |= Character | (material.ink ? Ink : 0u) | (material.highlight ? Highlight : 0u);
            const auto lighting = person_lighting(material,batch.part);
            draw.tint = lighting.tint;
            if (lighting.active) {
                draw.flags |= LevelLight;
                std::copy_n(lighting.direction.begin(),3,draw.light_direction.begin());
                std::copy_n(lighting.direct.begin(),3,draw.light_color.begin());
            }
        }
        return draw;
    }
    void light_gather(openusm::render::Enhanced& out) {
        const auto phase = options.city_time;
        // While windows change, what mirrors show is brought up to date in steps.
        std::uint64_t signature = 1469598103934665603ull^phase^(static_cast<std::uint64_t>(light_clock.blend*24)<<8);
        for (std::size_t i = 0; i < scene.parts.size(); ++i)
            if (scene.parts[i].static_vertices) signature = (signature^(i*2+(scene.parts[i].visible ? 1 : 0)))*1099511628211ull;
        const bool renew = signature != light_signature;
        if (renew) light_solid.clear();
        const auto add = [](std::vector<openusm::render::Draw>& list, const openusm::render::Draw& draw) {
            if (!list.empty()) {  // neighbours of one material are one surface
                auto& last = list.back();
                if (last.first+last.count == draw.first && last.diffuse == draw.diffuse && last.secondary == draw.secondary &&
                    last.flags == draw.flags && last.tint == draw.tint && last.surface == draw.surface &&
                    last.light_direction == draw.light_direction && last.light_color == draw.light_color) { last.count += draw.count; return; }
            }
            list.push_back(draw);
        };
        for (std::size_t i = 0; i < scene.batches.size(); ++i) {
            const auto& batch = scene.batches[i];
            const bool still = !scene.parts.empty() && scene.parts[batch.part].static_vertices;
            if ((still && !renew) || !light_blocks(batch,i)) continue;
            add(still ? light_solid : out.moving,light_draw(batch,i,light_phase(batch,phase)));
        }
        if (renew) {
            light_signature = signature;
            ++light_revision;
        }
        out.solid = &light_solid;
        out.revision = light_revision;
    }
    // Lamps near the camera: the game's own light entities.
    void light_nearby(openusm::render::Enhanced& out, const Vec& eye, float strength,
                      std::optional<std::size_t> room) {
        light_lamps.clear();
        if (strength <= 0) return;
        std::vector<std::pair<float,openusm::render::PointLight>> found;
        for (const auto& [index, sector] : city->sectors) {
            if (room && index!=*room) continue; // walls keep outdoor lamps out.
            for (const auto& light : sector.lights) {
                if (light.type != openusm::format::PcLightType::Point || !(light.cutoff_range > 0.5f) || light.cutoff_range > 200) continue;
                const Vec to{light.position[0]-eye[0],light.position[1]-eye[1],light.position[2]-eye[2]};
                const float away = std::sqrt(dot(to,to))-light.cutoff_range;
                if (away > 90) continue;
                openusm::render::PointLight lamp;
                lamp.place = {light.position[0],light.position[1],light.position[2]};
                lamp.reach = std::min(light.cutoff_range,30.0f);
                for (std::size_t i = 0; i < 3; ++i) lamp.color[i] = std::pow(std::clamp(light.color[i],0.0f,1.0f),2.2f)*strength;
                found.emplace_back(away,lamp);
            }
        }
        if (!out.interior)
            for (const auto& at : light_street) {
                const Vec to{at[0]-eye[0],at[1]-eye[1],at[2]-eye[2]};
                const float away = std::sqrt(dot(to,to));
                if (away > 107) continue;
                found.emplace_back(away-17,openusm::render::PointLight{{at[0],at[1],at[2]},17,
                    {1.00f*strength*1.9f,0.62f*strength*1.9f,0.29f*strength*1.9f},1});
            }
        if (static bool said = false; !said && std::getenv("OPENUSM_SHOT")) {  // captures: the closest lamps
            said = true;
            auto close = light_street;
            const auto away = [&](const Vec& at) { const Vec to{at[0]-eye[0],at[1]-eye[1],at[2]-eye[2]}; return dot(to,to); };
            std::sort(close.begin(),close.end(),[&](const Vec& a, const Vec& b) { return away(a) < away(b); });
            for (std::size_t i = 0; i < std::min<std::size_t>(close.size(),12); ++i)
                std::printf("REMASTER_LAMP %.1f %.1f %.1f away=%.1f\n",static_cast<double>(close[i][0]),static_cast<double>(close[i][1]),
                            static_cast<double>(close[i][2]),std::sqrt(static_cast<double>(away(close[i]))));
            std::printf("REMASTER_LAMP_EYE %.1f %.1f %.1f\n",static_cast<double>(eye[0]),static_cast<double>(eye[1]),static_cast<double>(eye[2]));
        }
        std::sort(found.begin(),found.end(),[](const auto& a, const auto& b) { return a.first < b.first; });
        // They fade out before the list ends, so none of them pops in.
        const float last = found.size() > 40 ? found[40].first : 90.0f;
        if (found.size() > 40) found.resize(40);
        for (auto& [away, lamp] : found) {
            const float left = std::clamp((last-away)/std::max(last*0.25f,4.0f),0.0f,1.0f);
            for (auto& c : lamp.color) c *= left;
            if (left > 0) out.lights.push_back(lamp);
        }
    }
    // After the frame is assembled, before it is drawn.
    template<class Regions>
    void light_frame(openusm::render::Frame& frame, std::size_t shadow_first, std::size_t shadow_last,
                     const Regions& regions) {
        using openusm::render::Pass;
        using openusm::render::Surface;
        const auto level = picture_level();
        if (!level || !city || !options.shaders || !textured || wire || frame.draws.empty()) return;
        // Comic pages are laid out by the original path, which draws the bodies in this same light.
        const bool page = frame.paged() && !render_stages::on(render_stages::Panels);
        auto& out = frame.enhanced;
        if (!page) {
            light_index_scene();
            // The menu uses the Remaster's raster lighting. Reserve costly
            // ray structures for gameplay and cinematics.
            out.level = remaster_world ? 1u : level;
        }
        out.rim = body_rim(kRimRemaster);
        out.scale = picture_scale();
        out.volumetric_fog = options.resources[resource_settings::VolumetricFog] != 0;
        out.shadow_blur = options.resources[resource_settings::ShadowBlur] != 0;
        out.full_bloom = options.resources[resource_settings::FullBloom] != 0;
        out.automatic_scale = !options.picture_scale && render_stages::on(render_stages::Budget) &&
            !render_stages::FixedIgcFrame::current &&
            (!options.hidden || options.frontend_benchmark || options.play_probe_benchmark);
        const auto eye = camera_eye();
        out.eye = {eye[0],eye[1],eye[2]};
        out.seconds = static_cast<float>(GetTickCount64()%3600000)*0.001f;
        // hidden fixed-step IGC only. Keep animated materials in phase across captures.
        if (options.hidden && render_stages::FixedIgcFrame::current)
            out.seconds = static_cast<float>(render_stages::FixedIgcFrame::current->index)/30.0f;
        out.interior = city->interior_return.has_value();
        struct Hour { std::array<float,3> sun, sky, ground, haze; float density, exposure, wet, night, radius; };
        static constexpr std::array<Hour,4> hours{{
            {{2.55f,2.20f,1.68f},{0.46f,0.57f,0.80f},{0.40f,0.35f,0.30f},{0.45f,0.62f,0.88f},0.00035f,0.95f,0,0,0.007f},
            {{0.48f,0.62f,1.05f},{0.38f,0.46f,0.78f},{0.28f,0.24f,0.24f},{0.035f,0.050f,0.120f},0.0010f,1.45f,0,1,0.012f},
            {{0.42f,0.45f,0.50f},{0.72f,0.80f,0.92f},{0.34f,0.34f,0.36f},{0.24f,0.28f,0.34f},0.0015f,1.0f,1,0.35f,0.05f},
            {{2.30f,1.38f,0.80f},{0.98f,0.82f,0.96f},{0.60f,0.46f,0.40f},{0.74f,0.48f,0.38f},0.0007f,1.05f,0,0.25f,0.008f}}};
        auto hour = hours[std::min<std::size_t>(options.city_time,3)];
        if (light_clock.own && light_clock.blend > 0) {
            const auto& next = hours[light_clock.to];
            const auto mix = [t = light_clock.blend](float a, float b) { return a+(b-a)*t; };
            for (std::size_t i = 0; i < 3; ++i) {
                hour.sun[i] = mix(hour.sun[i],next.sun[i]);
                hour.sky[i] = mix(hour.sky[i],next.sky[i]);
                hour.ground[i] = mix(hour.ground[i],next.ground[i]);
                hour.haze[i] = mix(hour.haze[i],next.haze[i]);
            }
            hour.density = mix(hour.density,next.density);
            hour.exposure = mix(hour.exposure,next.exposure);
            hour.wet = mix(hour.wet,next.wet);
            hour.night = mix(hour.night,next.night);
            hour.radius = mix(hour.radius,next.radius);
        }
        out.sun_color = hour.sun;
        out.sky_color = hour.sky;
        out.ground_color = hour.ground;
        out.haze = hour.haze;
        out.haze_density = openusm::world::atmosphere::remaster_haze_density(
            hour.density, static_cast<int>(options.draw_distance));
        out.exposure = hour.exposure;
        out.wetness = hour.wet;
        out.night = hour.night;
        out.sun_radius = hour.radius;
        if (const auto travels = shadow_light()) {  // where the retail shadows fall
            const float l = std::sqrt(std::max(dot(*travels,*travels),1e-9f));
            out.sun = {-(*travels)[0]/l,-(*travels)[1]/l,-(*travels)[2]/l};
        }
        if (light_clock.own) {
            // The sun crosses the sky; at night the moon takes its place, high.
            const float retail_side = std::atan2(out.sun[0],out.sun[2]);
            float side = retail_side, rise = std::asin(std::clamp(out.sun[1],-1.0f,1.0f));
            if (light_clock.turn >= 0) {
                const float t = light_clock.turn;
                const float day = t < 0.60f ? (t+0.10f)/0.70f : t > 0.90f ? (t-0.90f)/0.70f : -1.0f;  // 0 dawn .. 1 dusk
                if (day >= 0) {
                    side = retail_side+(day-0.45f)*2.4f;
                    rise = 0.13f+0.95f*std::sin(std::clamp(day,0.0f,1.0f)*3.14159265f);
                } else rise = 0.80f;
            } else if (light_clock.from == 3) { side += 0.5f; rise = 0.24f; }
            else if (light_clock.from == 1) rise = 0.80f;
            out.sun = {std::sin(side)*std::cos(rise),std::sin(rise),std::cos(side)*std::cos(rise)};
        }
        // a forced district may interleave an exterior establishing
        // shot with a room. Test the *current* camera, not the player or the
        // forced list alone. All live views must agree before changing the
        // common direct-light slot. Never turn a directional into a point.
        const openusm::format::PcSceneLight* room_key=nullptr;
        std::size_t room_index=0;
        if (render_stages::on(render_stages::Lamps) && city->igc && !regions.empty()) {
            for (const auto sector_id : city->cut_regions) {
                if (sector_id>=city->districts.size() || !(city->district_flags[sector_id]&0x22u)) continue;
                const auto sector=city->sectors.find(sector_id);
                if (sector==city->sectors.end()) continue;
                const auto& district=city->districts[sector_id];
                const auto inside=[&](const auto& shot_view) {
                    const auto& p=shot_view.camera.position;
                    return !shot_view.hold && district.contains({p[0],p[1],p[2]});
                };
                if (!std::all_of(regions.begin(),regions.end(),inside)) continue;
                for (const auto& source : sector->second.lights) {
                    if (source.type!=openusm::format::PcLightType::Directional ||
                        !(dot(source.axis,source.axis)>1e-8f)) continue;
                    const auto lit=[&](const auto& shot_view) { return source.influence(shot_view.camera.position)>0; };
                    if (!std::all_of(regions.begin(),regions.end(),lit)) continue;
                    room_index=sector_id;
                    room_key=&source;
                    out.interior=true;
                    break;
                }
                if (room_key) break;
            }
        }
        if (out.interior) {
            out.sun = {0.35f,0.85f,0.39f};
            out.sun_color = {0.42f,0.39f,0.34f};
            out.sky_color = {0.46f,0.46f,0.48f};
            out.ground_color = {0.30f,0.28f,0.26f};
            out.haze = {0.10f,0.10f,0.11f};
            out.haze_density = 0.0025f;
            out.exposure = 1;
            out.wetness = 0;
            out.night = 0.6f;
        }
        if (room_key) {
            const auto axis=room_key->axis;
            const float len=std::sqrt(dot(axis,axis));
            for (std::size_t k=0; k<3; ++k) {
                out.sun[k]=axis[k]/len;
                out.sun_color[k]=room_key->color[k];
                out.sky_color[k]=out.ground_color[k]=room_key->ambient[k];
            }
            if (std::getenv("OPENUSM_GPU_TIMES")) {
                static unsigned room_reports=0;
                if (room_reports++<12) std::printf("TEST_ROOM district=%s source=%08X directional=1 cameras=%zu\n",
                    city->districts[room_index].name.c_str(),room_key->name_hash,regions.size());
            }
        }
        if (page) return;
        const float lamps_on = out.interior ? 0.8f : hour.night > 0.05f ? 0.3f+1.2f*hour.night : 0.0f;
        light_nearby(out,room_key ? regions.front().camera.position : eye,lamps_on,
                     room_key ? std::optional<std::size_t>{room_index} : std::nullopt);
        beam_nearby(out,eye,lamps_on,frame.camera_regions.empty());
        rain_frame(out);
        light_gather(out);
        const auto batch_of = [&](const openusm::render::Draw& draw) -> std::optional<std::size_t> {
            if (!draw.indexed) return std::nullopt;
            auto at = std::upper_bound(light_first.begin(),light_first.end(),std::pair{draw.first,~0u});
            if (at == light_first.begin()) return std::nullopt;
            return std::prev(at)->second;
        };
        for (std::size_t i = 0; i < frame.draws.size(); ++i) {
            auto& draw = frame.draws[i];
            if (draw.scenery || (draw.surface == Surface::Far && !draw.background)) continue;  // marked where they are made
            if (i >= shadow_first && i < shadow_last) draw.surface = Surface::Skip;
            else if (!draw.indexed && draw.surface == Surface::Metal) continue;  // webs, marked where they are made
            else if (draw.background) draw.surface = Surface::Far;
            else if (draw.pass == Pass::Sky || draw.pass == Pass::SkyOverlay) draw.surface = Surface::Sky;
            else if (const auto batch = batch_of(draw)) draw.surface = light_surfaces[*batch];
            // Water painted on the ground takes the place of what is under it.
            if (draw.surface == Surface::Water && (draw.pass == Pass::Decal || draw.pass == Pass::AdditiveDecal)) draw.pass = Pass::OpaqueDecal;
            if (draw.surface == Surface::Fall && draw.pass == Pass::Decal) draw.pass = Pass::Translucent;  // small jets kept as a decal
        }
    }
    // OPENUSM_HERO="district" or "x y z": captures start there. Tests only.
    void picture_place() {
        static const char* const text = std::getenv("OPENUSM_HERO");
        if (!text || !options.hidden || !city || city->campaign) return;
        auto& walk = *city;
        Vec at{};
        const bool point = std::sscanf(text,"%f %f %f",&at[0],&at[1],&at[2]) == 3;
        for (std::size_t i = 0; i < walk.districts.size(); ++i) {
            if (walk.district_packs[i].empty() || (walk.district_flags[i]&0x22u)) continue;
            const Vec inside{at[0],walk.districts[i].center[1],at[2]};
            if (point ? !walk.districts[i].contains(inside) : walk.districts[i].name != text) continue;
            if (!point) at = walk.districts[i].center;
            walk.active_district = i;
            break;
        }
        walk.hero.body = {};
        walk.hero.body.position = at;
        apply_scene(stream_city(walk,options.texture_mode));
        if (const auto floor = openusm::world::ground_height(walk.collision(),{at[0],point ? at[1]+1 : 400.0f,at[2]},-50)) at[1] = *floor;
        walk.hero.body.position = at;
        std::printf("REMASTER_HERO district=%s at=%.1f,%.1f,%.1f\n",walk.districts[walk.active_district].name.c_str(),
                    static_cast<double>(at[0]),static_cast<double>(at[1]),static_cast<double>(at[2]));
    }

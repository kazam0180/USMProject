// Members of App (asset_viewer_win32.cpp) that show the game's own state
// through the remastered painter. Included inside the class, so the viewer
// itself only carries short hooks. Visual layer: no function here changes
// missions, saves or physics; menu keys reach the same actions as before.

    using RmImage = openusm::format::DdsImage;
    std::unique_ptr<openusm::remaster::Painter> remaster_painter, remaster_small;
    RemasterSink remaster_sink;
    RmImage remaster_base, remaster_frame, remaster_map, remaster_marks;
    std::array<float,2> remaster_spread{};
    std::vector<openusm::remaster::MiniPin> remaster_pins, remaster_pins_drawn;  // remaster_map.inl
    std::wstring remaster_hud_key, remaster_front_key;
    bool remaster_map_dirty = false;
    std::vector<openusm::remaster::Zone> remaster_zones;
    std::map<std::string,RmImage> remaster_pictures;  // gallery pictures by panel quad
    openusm::remaster::Painter::Skyline menu_skyline;
    std::string menu_skyline_key;
    std::size_t remaster_group = 0;                   // options category
    bool remaster_map_shown = false;
    // The menu world: a free-roam city loaded behind the title and main menu.
    bool remaster_world = false, remaster_world_loading = false, remaster_world_failed = false;

    // Options > Interfaces (remaster_interfaces.h): each one is the new or the
    // retail one by itself.
    using Part = openusm::remaster::Part;
    using Interfaces = openusm::remaster::Interfaces;
    Interfaces interfaces() const { return options.remaster_ui ? options.interfaces : Interfaces{0,0}; }  // --retail-ui: none
    bool ui_new([[maybe_unused]] Part part) const {
#ifdef OPENUSM_HAS_VULKAN
        return options.remaster_edition && options.remaster_ui && render_view && options.interfaces.on(part);
#else
        return false;
#endif
    }
    bool ui_any() const {
        for (std::size_t i = 0; i < openusm::remaster::kParts.size(); ++i) if (ui_new(static_cast<Part>(i))) return true;
        return false;
    }
    bool ui_hud() const {
        return ui_new(Part::Hero) || ui_new(Part::Boss) || ui_new(Part::Minimap) || ui_new(Part::Messages) || ui_new(Part::Markers) ||
               ui_new(Part::Subtitles);
    }
    // The interface a menu page belongs to.
    Part ui_page() const {
        const auto& front = *frontend;
        if (front.page == FrontPage::Loading) return Part::Loading;
        if (front.page == FrontPage::Unlockables) return Part::Gallery;
        if (!front.in_game || front.page != FrontPage::Pause) return Part::Menus;
        using openusm::world::pause::Menu;
        auto active = front.pause_menu.active();
        if (active == Menu::Transition) {
            const auto pages = front.pause_menu.pages();
            active = pages.root ? Menu::Root : pages.page;
        }
        return active == Menu::Unlockables && front.unlock ? Part::Gallery : Part::Pause;
    }
    // Is what the screen shows now drawn by the new interface? In the game, any
    // of its widgets; the retail ones are drawn on the same HUD.
    bool remaster() const {
        if (front_overlay()) return ui_new(ui_page());
        return city && city->zoom_map.active() ? ui_new(Part::Map) : ui_hud();
    }
    openusm::remaster::Painter& remaster_paint() {
        if (!remaster_painter) {
            remaster_painter = std::make_unique<openusm::remaster::Painter>();
            remaster_small = std::make_unique<openusm::remaster::Painter>();
            std::printf("REMASTER_UI fonts=%s\n",remaster_painter->font_report().c_str());
        }
        remaster_painter->set_prompt_layout(prompt_layout);
        remaster_small->set_prompt_layout(prompt_layout);
        return *remaster_painter;
    }
    // Pixels per retail layout unit of the widgets kept from the retail HUD.
    std::optional<HudCanvas> remaster_hud_canvas, remaster_map_canvas, remaster_mark_canvas;
    bool remaster_canvas_used = false;
    // The HUD canvas is kept between frames: it is almost always empty.
    HudCanvas& remaster_canvas() {
        const float scale = remaster_hud_scale();
        if (!remaster_hud_canvas || remaster_hud_canvas->scale() != scale) {
            remaster_hud_canvas.reset();
            remaster_hud_canvas.emplace(HudCanvas::width,scale);
        } else if (remaster_canvas_used) {
            auto& pixels = remaster_hud_canvas->pixels();
            std::fill(pixels.rgba.begin(),pixels.rgba.end(),std::uint8_t{0});
        }
        remaster_canvas_used = false;
        remaster_hud_canvas->sink = nullptr;
        return *remaster_hud_canvas;
    }
    // A kept canvas with only its rows [top, bottom) (layout units) cleared.
    static HudCanvas& remaster_strip(std::optional<HudCanvas>& canvas, float scale, float top, float bottom,
                                     const HudClip* minimap_crop = nullptr) {
        if (!canvas || canvas->scale() != scale) {
            canvas.reset();
            canvas.emplace(HudCanvas::width,scale);
            return *canvas;
        }
        auto& pixels = canvas->pixels();
        if (minimap_crop && MinimapBaseCache::clear(pixels,*minimap_crop,scale)) return *canvas;
        const auto row = [&](float y) { return std::min<std::size_t>(pixels.height,static_cast<std::size_t>(std::max(0.0f,y*scale))); };
        std::fill(pixels.rgba.begin()+static_cast<std::ptrdiff_t>(row(top)*pixels.row_stride),
                  pixels.rgba.begin()+static_cast<std::ptrdiff_t>(row(bottom)*pixels.row_stride),std::uint8_t{0});
        return *canvas;
    }
    float remaster_hud_scale() const { return std::clamp(static_cast<float>(height)/HudCanvas::height,1.0f,2.0f); }
    // The overlay's share of the window for the menus.
    std::array<float,2> front_display_size() const {
        if (remaster()) return {static_cast<float>(width),static_cast<float>(height)};
        return fit_display(static_cast<float>(front_canvas_width())/HudCanvas::height);
    }

    // ----- pictures ---------------------------------------------------------
    // Straight-alpha `src` over `dst` at (x, y).
    static void remaster_blend(RmImage& dst, const RmImage& src, int x, int y,
                               const std::uint8_t* exposure = nullptr) {
        const int x0 = std::max(0,-x), y0 = std::max(0,-y);
        const int x1 = std::min(static_cast<int>(src.width),static_cast<int>(dst.width)-x);
        const int y1 = std::min(static_cast<int>(src.height),static_cast<int>(dst.height)-y);
        for (int row = y0; row < y1; ++row) {
            const auto* s = src.rgba.data()+static_cast<std::size_t>(row)*src.row_stride+static_cast<std::size_t>(x0)*4;
            auto* d = dst.rgba.data()+static_cast<std::size_t>(row+y)*dst.row_stride+static_cast<std::size_t>(x0+x)*4;
            for (int column = x0; column < x1; ++column, s += 4, d += 4) {
                const unsigned sa = s[3];
                if (!sa) continue;
                if (exposure && sa == 255) {
                    for (int c=0;c<3;++c) d[c] = exposure[s[c]];
                    d[3] = 255;
                    continue;
                }
                if (sa == 255 || !d[3]) { std::memcpy(d,s,4); continue; }
                const unsigned keep = d[3]*(255-sa)/255, a = sa+keep;
                for (int c = 0; c < 3; ++c) d[c] = static_cast<std::uint8_t>((s[c]*sa+d[c]*keep)/a);
                d[3] = static_cast<std::uint8_t>(a);
            }
        }
    }
    // Reuse the actual cropped map as its comparison image. No fresh zeroed
    // vectors or second full copy of both layers every time a pin moves.
    static bool remaster_crop_into(RmImage& out, const RmImage& image, float left, float top, float right, float bottom) {
        const auto x0 = static_cast<std::size_t>(std::clamp(left,0.0f,static_cast<float>(image.width)));
        const auto y0 = static_cast<std::size_t>(std::clamp(top,0.0f,static_cast<float>(image.height)));
        const auto x1 = static_cast<std::size_t>(std::clamp(std::ceil(right),0.0f,static_cast<float>(image.width)));
        const auto y1 = static_cast<std::size_t>(std::clamp(std::ceil(bottom),0.0f,static_cast<float>(image.height)));
        if (x0 >= x1 || y0 >= y1) {
            const bool changed = !out.rgba.empty();
            out = {};
            return changed;
        }
        bool changed = out.width != x1-x0 || out.height != y1-y0;
        out.width = static_cast<std::uint32_t>(x1-x0);
        out.height = static_cast<std::uint32_t>(y1-y0);
        out.row_stride = (x1-x0)*4;
        out.rgba.resize(out.row_stride*(y1-y0));
        for (auto row = y0; row < y1; ++row) {
            auto* dst = out.rgba.data()+(row-y0)*out.row_stride;
            const auto* src = image.rgba.data()+row*image.row_stride+x0*4;
            if (!changed && !std::memcmp(dst,src,out.row_stride)) continue;
            changed = true;
            std::memcpy(dst,src,out.row_stride);
        }
        return changed;
    }
    static RmImage remaster_crop(const RmImage& image, float left, float top, float right, float bottom) {
        RmImage out;
        remaster_crop_into(out,image,left,top,right,bottom);
        return out;
    }
    static RmImage remaster_trim(const RmImage& image) {
        std::size_t x0 = image.width, y0 = image.height, x1 = 0, y1 = 0;
        for (std::size_t y = 0; y < image.height; ++y)
            for (std::size_t x = 0; x < image.width; ++x)
                if (image.rgba[y*image.row_stride+x*4+3]) {
                    x0 = std::min(x0,x); x1 = std::max(x1,x+1);
                    y0 = std::min(y0,y); y1 = std::max(y1,y+1);
                }
        return remaster_crop(image,static_cast<float>(x0),static_cast<float>(y0),static_cast<float>(x1),static_cast<float>(y1));
    }
    // One retail panel quad as a picture, `scale` pixels per layout unit.
    RmImage remaster_quad(const HudPanel& source, std::string_view name, float scale) {
        const auto rect = unlock_quad_rect(source,name);
        if (!rect) return {};
        HudCanvas canvas(HudCanvas::width,scale);
        canvas.set_ui_art(ui_art);
        canvas.draw(source,name,canvas.full_bounds());
        return remaster_crop(canvas.finish(),rect->left*scale,rect->top*scale,rect->right*scale,rect->bottom*scale);
    }
    const RmImage* remaster_picture(const HudPanel& source, const std::string& name, float scale) {
        const auto key = source.art_id+"/"+name+"@"+std::to_string(static_cast<int>(scale*10));
        auto found = remaster_pictures.find(key);
        if (name == "mm_bkg_city" && (found == remaster_pictures.end() || menu_skyline_key != key)) {
            menu_skyline = {};
            menu_skyline_key = key;
        }
        if (found == remaster_pictures.end()) found = remaster_pictures.emplace(key,remaster_quad(source,name,scale)).first;
        return found->second.rgba.empty() ? nullptr : &found->second;
    }
    // The sketches carry a "INFORMATIONAL TEXT GOES HERE" strip the developers
    // left in the art: those pictures are cut below it.
    const RmImage* remaster_sketch(const std::string& name, float scale) {
        const auto& source = frontend->unlock->concept_images;
        const auto key = "sketch/"+source.art_id+"/"+name+"@"+std::to_string(static_cast<int>(scale*10));
        auto found = remaster_pictures.find(key);
        if (found == remaster_pictures.end()) {
            auto image = remaster_quad(source,name,scale);
            if (image.width > 40 && image.height > 40) {
                const auto* p = image.rgba.data()+(image.height*3u/100)*image.row_stride+(image.width*98u/100)*4u;
                const auto w = static_cast<float>(image.width), h = static_cast<float>(image.height);
                if (p[0] > 180 && p[1] > 180 && p[2] < p[1]-8) image = remaster_crop(image,0,h*0.108f,w,h);
            }
            found = remaster_pictures.emplace(key,std::move(image)).first;
        }
        return found->second.rgba.empty() ? nullptr : &found->second;
    }
    // The character of a health bar, as its viewer model's file.
    static const char* remaster_character(std::string_view gauge) {
        static constexpr std::pair<std::string_view,const char*> files[]{{"hero_peter","peter_parker_viewer"},
            {"hero_spiderman","ultimate_spiderman_vwr"},{"hero_venom","venom_viewer"},{"boss_venom","venom_viewer"},
            {"boss_shocker","shocker"},{"boss_rhino","rhino"},{"boss_beetle","beetle_viewer"},{"boss_goblin","green_goblin"},
            {"boss_sable","sable"},{"boss_wolverine","wolverine"},{"boss_electro_suit","electro_suit"},
            {"boss_electro_nosuit","electro_nosuit"},{"boss_carnage","carnage"},{"tp_spiderman","ultimate_spiderman_vwr"},{"tp_sable","sable"}};
        for (const auto& [name,file] : files) if (gauge.find(name) != std::string_view::npos) return file;
        return nullptr;
    }
    // The head of a viewer model, turned towards its bar.
    // Models differ in head size and pose: how much closer to look, how far
    // below the crown and how far aside, from where, and which part of the
    // body is the bust (metres around the head; 0 = all), by eye.
    struct HeadLook { std::string_view file; float zoom, drop, side, yaw, bust; };
    RmImage remaster_head(const char* file, bool boss, const HeadLook* wanted = nullptr,
                          const CityFighter* wearer = nullptr) const {
        UnlockModel bust;
        if (wearer) {
            // Use the model already in the world, including replaced meshes and
            // textures. The city keeps its idle pose separately from the model.
            bust.scene = wearer->model;
            bust.scene.animation = wearer->clips[static_cast<std::size_t>(CityMotion::Idle)];
        } else {
            bust = *load_unlock_model(std::filesystem::absolute(options.city_root).lexically_normal(),file,options.texture_mode);
        }
        const auto& body = bust.scene;
        std::vector<std::array<float,3>> points = body.bind_positions;
        std::array<float,3> head{0,-1e9f,0};
        const float metre = 1/std::max(static_cast<float>(body.scale),1e-4f);
        if (body.animation && body.animation->frames && !body.parts.empty()) {
            const auto& part = body.parts.front();
            for (std::size_t i = 0; i < part.vertex_count && i < body.animation->positions.size() && part.first_vertex+i < points.size(); ++i)
                points[part.first_vertex+i] = body.animation->positions[i];
            if (!body.animation->head.empty()) head = body.animation->head.front();
        }
        if (head[1] < -1e8f) {  // no head bone: the highest point of the body
            for (const auto& p : points) if (p[1] > head[1]) head = p;
            head[1] -= 0.13f*metre;
        }
        float crown = head[1]+0.10f*metre;
        for (const auto& p : points)
            if (std::hypot(p[0]-head[0],p[2]-head[2]) < 0.13f*metre && p[1] < head[1]+0.45f*metre) crown = std::max(crown,p[1]);
        openusm::render::ModelViewCamera shot;
        static constexpr HeadLook looks[]{{"peter_parker_viewer",2.0f,0.02f,0,-0.25f,0.30f},{"peter_hooded_viewer",2.25f,0.22f,0,-0.15f,0.30f},{"ultimate_spiderman_vwr",1.6f,0,0,0.5f,0},{"venom_viewer",1.12f,-0.18f,0,0.25f,0.31f},
            {"shocker",1.5f,0,0,0.5f,0},{"rhino",0.28f,0.1f,0,0.5f,0},{"beetle_viewer",1.5f,-0.12f,0,0.4f,0.36f},{"green_goblin",0.85f,-0.25f,0,0.5f,0.36f},
            {"sable",1.5f,0,0,0.5f,0},{"wolverine",1.4f,0,0,0.5f,0},{"electro_suit",1.6f,0,0,0.5f,0},{"electro_nosuit",1.6f,0,0,0.5f,0},{"carnage",0.9f,0,0,0.5f,0}};
        HeadLook look{{},1,0,0,0.5f,0};
        for (const auto& known : looks) if (known.file == file) look = known;
        // The playable Venom crouches much closer to the camera than his
        // gallery rig. Include the emblem below his jaw in the HUD crop.
        if (wearer && wearer->venom) look = {"venom_viewer",0.49f,-0.32f,-0.12f,0.25f,0.0f};
        if (wanted) look = *wanted;
        const float half = (crown-head[1])*1.5f/look.zoom;
        crown -= look.drop*half;
        shot.fov_y = 0.42f;
        shot.yaw = boss ? look.yaw : -look.yaw;
        shot.target = {head[0]+std::cos(shot.yaw)*look.side*half,crown-half*0.95f,head[2]+std::sin(shot.yaw)*look.side*half};
        shot.distance = half/std::tan(shot.fov_y*0.5f);
        if (look.bust > 0) {
            auto& indices = bust.scene.indices;
            // Around the head as the camera sees it: what stands further behind
            // (Venom's hump, the Goblin's wings) goes, the chest stays.
            const float most = look.bust*metre, cs = std::cos(shot.yaw), sn = std::sin(shot.yaw);
            const bool reaching = look.file.rfind("peter_",0) == 0;
            const auto away = [&](std::uint32_t i) {
                if (i >= points.size()) return true;
                const float x = points[i][0]-head[0], y = points[i][1]-head[1], z = points[i][2]-head[2];
                const float aside = std::fabs(cs*x+sn*z), front = -sn*x+cs*z;
                if (y < -1.25f*most) return true;
                if (reaching && front > 0.16f*metre && y < -0.12f*metre) return true;  // his arms, held out in front
                if (y < -0.10f*metre) return aside > most*1.7f || front < -most;
                return std::hypot(aside,y-0.05f*metre) > most || front < -most*0.55f;
            };
            for (std::size_t i = 0; i+2 < indices.size(); i += 3)
                if (away(indices[i]) || away(indices[i+1]) || away(indices[i+2])) indices[i+1] = indices[i+2] = indices[i];
        }
        auto image = render_unlock_model(bust,0,448,448,&shot);
        // The model view is darker than the drawn retail icons.
        static const auto lift = [] {
            std::array<std::uint8_t,256> table{};
            for (std::size_t i = 0; i < table.size(); ++i)
                table[i] = static_cast<std::uint8_t>(std::lround(255*std::pow(static_cast<float>(i)/255,0.74f)));
            return table;
        }();
        for (std::size_t i = 0; i < image.rgba.size(); ++i) if (i%4 != 3) image.rgba[i] = lift[image.rgba[i]];
        return image;
    }
    // The portrait of a health bar: the 3D head, else the retail icon.
    const RmImage* remaster_portrait(const HudPanel& gauge, bool boss) {
        if (const auto* icon=mods_portrait(gauge)) return icon; // MODS: gauge overrides before cached heads
        const auto* file = remaster_character(gauge.art_id);
        // All six Spider-Man suits share one gauge. A saved selection can
        // differ from the model during a scripted swap or a deferred equip.
        // Keep allies and bosses on their own viewer models.
        const CityFighter* wearer = nullptr;
        if (file && !boss && city && &gauge == &city->hero_gauge) {
            if (city->hooded) file = "peter_hooded_viewer";
            if (!city->hero.model.vertices.empty()) {
                const auto mesh = city->hero.model.mesh_hash;
                const auto* suit = costume_bank(mesh);
                if (mesh == openusm::retail_hash("peter_hooded")) file = "peter_hooded_viewer";
                else if (mesh == openusm::retail_hash("peter_parker")) file = "peter_parker_viewer";
                else if (suit && suit->base_hash == kClassicSpiderMan) file = "ultimate_spiderman_vwr";
                // Preserve the original portrait for stock classic and story
                // models. Use the equipped geometry for alternate outfits and
                // texture/model mods, even when the replacement kept its ID.
                const auto materials = openusm::mods::snapshot();
                const bool alternate = mesh != kClassicSpiderMan && mesh != kVenom && (suit || !city->peter_gauge);
                if (alternate || materials->textures || !materials->packs.empty()) wearer = &city->hero;
            }
        }
        auto key = std::string(boss ? "boss/" : "hero/")+(file ? std::string(file) : gauge.art_id);
        if (wearer) key += "/" + std::to_string(wearer->model.mesh_hash);
        auto found = remaster_pictures.find(key);
        if (found == remaster_pictures.end()) {
            const auto started = GetTickCount64();
            RmImage image;
            if (file) try {
                image = remaster_trim(remaster_head(file,boss,nullptr,wearer));
            } catch (const std::exception& error) {
                std::printf("REMASTER_PORTRAIT %s unavailable: %s\n",file,error.what());
            }
            if (image.rgba.empty()) {
                HudCanvas canvas(HudCanvas::width,3.0f);
                canvas.set_ui_art(ui_art);
                for (const auto& item : gauge.quads)
                    if (item.name.size() >= 5 && item.name.compare(item.name.size()-5,5,"_icon") == 0) canvas.draw(gauge,item.name);
                image = remaster_trim(canvas.finish());
            }
            std::printf("REMASTER_PORTRAIT %s gauge=%s %ux%u ms=%llu\n",key.c_str(),gauge.art_id.c_str(),image.width,image.height,
                        static_cast<unsigned long long>(GetTickCount64()-started));
            found = remaster_pictures.emplace(key,std::move(image)).first;
        }
        return found->second.rgba.empty() ? nullptr : &found->second;
    }

    const RmImage* remaster_chase_portrait(std::size_t panel_index) {
        // Keep the unrevealed quarry in CHASE_METER_QUESTION anonymous.
        static constexpr std::array<const char*,openusm::world::ChaseMeter::kPanels.size()> gauges{
            "hg_boss_rhino", "hg_boss_beetle", "hg_boss_goblin", "hg_boss_electro_nosuit",
            "hg_boss_sable", "hg_boss_venom", nullptr};
        if (panel_index >= gauges.size() || !gauges[panel_index]) return nullptr;
        const auto& current = city->boss_gauge;
        if (current.art_id == gauges[panel_index]) return remaster_portrait(current,true);
        HudPanel quarry;
        quarry.art_id = gauges[panel_index];
        return remaster_portrait(quarry,true);
    }

    // ----- HUD --------------------------------------------------------------
    static openusm::remaster::Theme remaster_boss_theme(std::string_view entity) {
        std::string key;
        for (const char c : entity) key += static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        return key == "VENOM" ? openusm::remaster::Theme::Venom : key == "CARNAGE" ? openusm::remaster::Theme::Carnage :
               openusm::remaster::Theme::Rival;
    }
    bool remaster_controller() const {
        return pad_prompts();
    }
    RemasterSink* remaster_begin_hud(std::uint64_t now) {
        remaster_paint();
        auto& walk = *city;
        auto& sink = remaster_sink;
        sink.start(now);
        sink.venom = walk.venom;
        const bool pad = remaster_controller();
        sink.buttons.clear();
        for (const auto& control : button_controls())
            sink.buttons.emplace_back(openusm::remaster::latin(control.token),
                pad ? openusm::remaster::latin(control.pad) : remaster_key_label(action_key(control.action)));
        sink.gamepad = pad;
        if (pad) {
            sink.buttons.emplace_back(L"~stick_left",L"LS");
            sink.buttons.emplace_back(L"~stick_right",L"RS");
            sink.buttons.emplace_back(L"~click_left_stick",L"L3");
            sink.buttons.emplace_back(L"~click_right_stick",L"R3");
            sink.buttons.emplace_back(L"~l1",L"LB");
            sink.buttons.emplace_back(L"~r1",L"RB");
        } else sink.buttons.emplace_back(L"~move",openusm::remaster::latin(move_keys()));
        sink.accept = pad ? L"A" : L"Enter";
        const bool bar = ui_new(Part::Hero);
        sink.hero_portrait = bar ? remaster_portrait(walk.hero_gauge,false) : nullptr;
        sink.boss_portrait = walk.boss_gauge.quads.empty() || !ui_new(Part::Boss) ? nullptr : remaster_portrait(walk.boss_gauge,true);
        sink.third_portrait = nullptr;
        if (const auto ally = third_party_bar(); ally && bar) sink.third_portrait = remaster_portrait(walk.campaign->third_gauges[ally->first],false);
        sink.boss_theme = openusm::remaster::Theme::Venom;
        if (walk.campaign)
            if (const auto* gauge = openusm::world::campaign_boss_gauge(walk.campaign->chapter->script))
                sink.boss_theme = remaster_boss_theme(gauge->actor);
        remaster_map_shown = false;
        return &sink;
    }
    // The retail map drawn on its own canvas, then cut to its window.
    unsigned compared_minimaps = 0;
    std::size_t remaster_minimap(std::optional<float> slide) {
        const CostSpan mm_cost("minimap");
        if (slide) return 0;
        const auto& walk = *city;
        const auto* hole = walk.minimap_frame.find("map_frame_map_placeholder");
        if (!hole || hole->sections.empty()) return 0;
        const float scale = std::clamp(static_cast<float>(height)/HudCanvas::height*1.1f,1.0f,3.0f);
        const auto& v = hole->sections.front().vertices;
        // Both private canvases are read only inside this padded aperture.
        constexpr float past = 9;
        const HudClip minimap_crop{v[0].x-past,v[0].y-past,v[3].x+past,v[3].y+past};
        auto* minimap_cache = MinimapBaseCache::enabled() && !walk.interior_return ? &city->minimap_base_cache : nullptr;
        const auto* minimap_window = minimap_cache ? &minimap_crop : nullptr;
        auto& canvas = remaster_strip(remaster_map_canvas,scale,v[0].y-40,v[3].y+41,minimap_window);
        auto& marks = remaster_strip(remaster_mark_canvas,scale,v[0].y-40,v[3].y+41,minimap_window);
        canvas.set_ui_art(ui_art);
        marks.set_ui_art(ui_art);
        canvas.over = &marks;
        std::vector<HudCanvas::MapMark> told;
        canvas.map_marks = &told;
        const auto tiles = draw_hud_minimap(canvas,walk,yaw,pitch,std::nullopt,minimap_cache,ui_art.map_art_generation);
        canvas.map_marks = nullptr;
        remaster_pins = remaster_mini_pins(told,{v[0].x,v[0].y,v[3].x,v[3].y});
        remaster_map_dirty |= remaster_crop_into(remaster_map,canvas.finish(),v[0].x*scale,v[0].y*scale,v[3].x*scale,v[3].y*scale);
        remaster_map_dirty |= remaster_crop_into(remaster_marks,marks.finish(),minimap_crop.left*scale,minimap_crop.top*scale,
                                                  minimap_crop.right*scale,minimap_crop.bottom*scale);
        static const bool verify = std::getenv("USMPROJECT_VERIFY_MINIMAP") != nullptr;
        if ((verify || (options.interfaces_test && compared_minimaps < 3)) && minimap_cache && tiles) {
            HudCanvas reference(HudCanvas::width,scale), reference_marks(HudCanvas::width,scale);
            reference.set_ui_art(ui_art);
            reference_marks.set_ui_art(ui_art);
            reference.over = &reference_marks;
            std::vector<HudCanvas::MapMark> original;
            reference.map_marks = &original;
            const auto sampled = draw_hud_minimap(reference,walk,yaw,pitch);
            const auto base = remaster_crop(reference.finish(),v[0].x*scale,v[0].y*scale,v[3].x*scale,v[3].y*scale);
            const auto icons = remaster_crop(reference_marks.finish(),minimap_crop.left*scale,minimap_crop.top*scale,
                                              minimap_crop.right*scale,minimap_crop.bottom*scale);
            if (sampled != tiles || base.rgba != remaster_map.rgba || icons.rgba != remaster_marks.rgba ||
                !(remaster_pins == remaster_mini_pins(original,{v[0].x,v[0].y,v[3].x,v[3].y})))
                fail("Minimap cache changed the rendered map or pins");
            std::printf("MINIMAP_MATCH pass=%u tiles=%zu\n",++compared_minimaps,tiles);
        }
        remaster_spread = {past/(v[3].x-v[0].x),past/(v[3].y-v[0].y)};
        remaster_map_shown = !remaster_map.rgba.empty();
        return tiles;
    }
    // Where the retail minimap starts, for the new texts beside it: a share of
    // the window for the cards, the painter's 1920x1080 for the words.
    void remaster_beside_map() {
        const auto* hole = city->minimap_frame.find("map_frame_map_placeholder");
        if (!hole || hole->sections.empty()) return;
        const float from = (hole->sections.front().vertices[0].x-14)/HudCanvas::width-0.5f, wide = hud_display_size()[0];
        const auto w = static_cast<float>(std::max(1u,width)), h = static_cast<float>(std::max(1u,height));
        remaster_sink.retail_map = 0.5f+from*wide/w;
        remaster_sink.view.retail_map = 960+from*wide/std::min(w/1920,h/1080);
    }
    struct RemasterKey {
        std::wstring s;
        RemasterKey& add(const std::wstring& t) { s += t; s += L'\x1f'; return *this; }
        template<class N, class = std::enable_if_t<std::is_arithmetic_v<N>>>
        RemasterKey& add(N n) { return add(std::to_wstring(n)); }
        RemasterKey& add(const void* p) { return add(reinterpret_cast<std::uintptr_t>(p)); }
        RemasterKey& add(const std::vector<openusm::remaster::Hint>& hints) {
            for (const auto& h : hints) add(h.key).add(h.label);
            return *this;
        }
        RemasterKey& add(const std::vector<openusm::remaster::Row>& rows) {
            for (const auto& r : rows)
                add(r.label).add(r.value).add(r.level).add(r.keys[0]).add(r.keys[1]).add(r.keys[2]).add(static_cast<int>(r.enabled));
            return *this;
        }
    };
    void remaster_present_hud(HudCanvas& canvas, int black) {
        namespace rm = openusm::remaster;
        auto& page_view = remaster_sink.view;
        remaster_fade = static_cast<float>(black)/255;
        static bool was_black = false;  // one line each time the script hides or shows the picture
        if (was_black != (black == 255)) {
            was_black = black == 255;
            std::printf("REMASTER_FADE black=%d dialog=%d waiting=%d texts=%d\n",was_black,page_view.dialog.has_value(),
                        script_state() && script_state()->dialog,city->vitals_hud.has_value());
        }
        // The words over the game: repainted only when one of them changes.
        RemasterKey key;
        page_view.room_for_boss |= page_view.boss.has_value();
        key.add(static_cast<int>(page_view.room_for_boss)).add(page_view.retail_above).add(page_view.retail_map);
        if (page_view.objective) key.add(page_view.objective->title).add(page_view.objective->body).add(page_view.objective->extra);
        key.add(L"|");
        if (page_view.chase) key.add(L"chase");
        else if (page_view.track) key.add(page_view.track->hero).add(page_view.track->rival);
        key.add(page_view.subtitle).add(page_view.timer).add(page_view.score).add(page_view.alert).add(width).add(height);
        key.add(static_cast<int>(prompt_layout));
        if (key.s != remaster_hud_key || !remaster_hud_up) {
            const CostSpan paint_cost("hud_words");
            // Painter::hud(..., false) omits the chase. Do not allocate,
            // clear, convert and upload a window full of transparent pixels.
            hud_without_overlay = !page_view.objective && (page_view.chase || !page_view.track) &&
                page_view.subtitle.empty() && page_view.timer.empty() &&
                page_view.score.empty() && page_view.alert < 0;
            if (hud_without_overlay) {
                overlay_fit = OverlayFit::Window;
            } else {
                auto& paint = remaster_paint();
                paint.begin(width,height);
                auto words = page_view;
                words.hero.reset();
                words.boss.reset();
                words.third.reset();
                paint.hud(words,false);
                upload_overlay(paint.finish());
            }
            remaster_hud_key = key.s;
            remaster_hud_up = true;
        }
        // The retail widgets that keep their comic look (words, medals...).
        cards[kWidgetCard].want = !canvas.idle();
        if (cards[kWidgetCard].want) {
            remaster_canvas_used = true;
            const auto size = fit_display(static_cast<float>(HudCanvas::width)/HudCanvas::height);
            remaster_place_card(kWidgetCard,canvas.finish(),(static_cast<float>(width)-size[0])/2,(static_cast<float>(height)-size[1])/2,size[0],size[1]);
        }
        using P = rm::Painter;
        // Only the top strip changes as the chase progresses. Keep the full
        // overlay cached, including the objective, timer and subtitles.
        auto& meter = cards[kChaseCard];
        meter.want = page_view.chase.has_value();
        if (const auto& chase = page_view.chase) {
            RemasterKey own;
            own.add(chase->progress).add(chase->reveal).add(static_cast<int>(chase->hero))
               .add(chase->hero_portrait).add(chase->target_portrait).add(chase->unknown_quarry).add(width).add(height);
            if (meter.key != own.s) {
                meter.key = own.s;
                rm::Hud strip;
                strip.chase = chase;
                // The reveal starts above the layout, visible on taller screens.
                static_cast<void>(remaster_draw_card(kChaseCard,{620,-96,700,224},
                                                     [&](P& p) { p.hud(strip); }));
            }
        }
        for (const auto which : {kHeroCard,kBossCard,kThirdCard}) {
            const bool boss = which == kBossCard;
            const auto& bar = boss ? page_view.boss : which == kThirdCard ? page_view.third : page_view.hero;
            auto& card = cards[which];
            card.want = bar.has_value();
            if (!bar) continue;
            RemasterKey own;
            own.add(std::lround(bar->value*1000)).add(std::lround(bar->recent*400)).add(bar->pulse).add(bar->length).add(static_cast<int>(bar->theme))
               .add(bar->portrait).add(width).add(height);
            if (own.s == card.key) continue;
            card.key = own.s;
            static_cast<void>(remaster_draw_card(which,{boss ? 1920-P::kBarWidth : 0.0f,0,P::kBarWidth,P::kBarHeight},
                                                 [&](P& p) { p.health(*bar,boss); }));
            if (which == kThirdCard) card.share[1] += P::kBarHeight*0.9f/1080;  // under the hero's
        }
        auto& map = cards[kMapCard];
        map.want = remaster_map_shown;
        const auto size_key = std::to_wstring(width)+L"x"+std::to_wstring(height);
        if (remaster_map_shown && (map.key != size_key || remaster_map_dirty || !(remaster_pins == remaster_pins_drawn))) {
            map.key = size_key;
            remaster_map_dirty = false;
            remaster_pins_drawn = remaster_pins;
            static_cast<void>(remaster_draw_card(kMapCard,{P::kMapX,P::kMapY,P::kMapWidth,P::kMapHeight},
                                                 [&](P& p) { p.minimap(remaster_map,remaster_marks,remaster_spread,remaster_pins); }));
        }
        remaster_live(page_view.tip);
        // An answered box waits one more step for its script: it is already gone here.
        const auto* script = script_state();
        const bool answered = !city->death && script && script->dialog &&
            script->dialog->answer.has_value();
        remaster_ask(answered ? std::nullopt : page_view.dialog);
    }

    // ----- menus --------------------------------------------------------------
    static std::wstring remaster_key_label(const std::string& retail) {
        auto t = openusm::remaster::latin(retail);
        for (auto& c : t) c = static_cast<wchar_t>(std::towupper(static_cast<wint_t>(c)));
        static constexpr std::pair<std::wstring_view,const wchar_t*> exact[]{{L"UP ARROW",L"\u2191"},{L"DOWN ARROW",L"\u2193"},
            {L"LEFT ARROW",L"\u2190"},{L"RIGHT ARROW",L"\u2192"},{L"UP",L"\u2191"},{L"DOWN",L"\u2193"},{L"LEFT",L"\u2190"},{L"RIGHT",L"\u2192"},
            {L"SPACE",L"Espacio"},{L"SPACEBAR",L"Espacio"},{L"SPACE BAR",L"Espacio"},{L"LEFT SHIFT",L"May\u00fas"},{L"RIGHT SHIFT",L"May\u00fas der."},
            {L"LEFT CONTROL",L"Ctrl"},{L"LEFT CTRL",L"Ctrl"},{L"RIGHT CONTROL",L"Ctrl der."},{L"RIGHT CTRL",L"Ctrl der."},{L"LEFT ALT",L"Alt"},
            {L"RIGHT ALT",L"Alt Gr"},{L"ESCAPE",L"Esc"},{L"ENTER",L"Enter"},{L"RETURN",L"Enter"},{L"TAB",L"Tab"},{L"PAGE UP",L"RePág"},
            {L"PAGE DOWN",L"AvPág"},{L"BACKSPACE",L"Retroceso"},{L"LEFT MOUSE BUTTON",L"Ratón I"},{L"RIGHT MOUSE BUTTON",L"Ratón D"},
            {L"MIDDLE MOUSE BUTTON",L"Ratón C"},{L"MOUSE BUTTON 1",L"Ratón I"},{L"MOUSE BUTTON 2",L"Ratón D"},{L"MOUSE BUTTON 3",L"Ratón C"},
            {L"LEFT CLICK",L"Ratón I"},{L"RIGHT CLICK",L"Ratón D"},
            {L"MIDDLE CLICK",L"Ratón C"},{L"LSHIFT",L"Mayús"},{L"RSHIFT",L"Mayús der."},{L"LCTRL",L"Ctrl"},{L"RCTRL",L"Ctrl der."},
            {L"LALT",L"Alt"},{L"RALT",L"Alt Gr"},{L"CAPSL",L"Bloq May"},{L"PGUP",L"RePág"},{L"PGDN",L"AvPág"},{L"PGDOWN",L"AvPág"},
            {L"HOME",L"Inicio"},{L"END",L"Fin"},{L"INSERT",L"Insert"},{L"DELETE",L"Supr"},{L"DEL",L"Supr"},{L"PAUSE",L"Pausa"},
            {L"KPENTER",L"Num Enter"},{L"AXIS LX-",L"LS \u2190"},{L"AXIS LX+",L"LS \u2192"},{L"AXIS LY-",L"LS \u2191"},
            {L"AXIS LY+",L"LS \u2193"},{L"AXIS RX-",L"RS \u2190"},{L"AXIS RX+",L"RS \u2192"},{L"AXIS RY-",L"RS \u2191"},
            {L"AXIS RY+",L"RS \u2193"},{L"MOUSE1",L"Ratón I"},{L"MOUSE2",L"Ratón D"},{L"MOUSE3",L"Ratón C"}};
        for (const auto& [from,to] : exact) if (t == from) return to;
        if (t == L"-" || t == L"NONE" || t == L"--") return {};
        const auto swap = [&](std::wstring_view from, std::wstring_view to) {
            if (const auto at = t.find(from); at != std::wstring::npos) t.replace(at,from.size(),to);
        };
        if (t.size() == 3 && t[0] == L'K' && t[1] == L'P') return std::wstring(L"Num ")+t[2];
        swap(L"NUMPAD",L"Num");
        swap(L"NUM PAD",L"Num");
        swap(L"GAMEPAD",L"Btn");
        swap(L"JOYSTICK",L"Btn");
        swap(L"BUTTON",L"Btn");
        return t.size() > 1 && t.find(L' ') == std::wstring::npos && t[0] != L'F' ? openusm::remaster::sentence(t) : t;
    }
    std::vector<openusm::remaster::Hint> remaster_hints(std::initializer_list<std::pair<const wchar_t*,const wchar_t*>> items) const {
        const bool pad = remaster_controller();
        std::vector<openusm::remaster::Hint> out;
        for (const auto& [key,label] : items) {
            std::wstring k = key;
            if (!pad) {
                if (k == L"A") k = L"Enter";
                else if (k == L"B") k = L"Esc";
                else if (k == L"LS") k = L"\u2190\u2192";
            }
            out.push_back({k,label});
        }
        return out;
    }
    std::wstring remaster_text(unsigned id) const { return openusm::remaster::sentence(openusm::remaster::latin(pause_string(*frontend,id))); }
    // A proper name: "DAILY BUGLE" -> "Daily Bugle".
    std::wstring remaster_name(unsigned id) const {
        auto t = remaster_text(id);
        static constexpr std::array<std::wstring_view,10> small{L"de",L"del",L"la",L"el",L"los",L"las",L"y",L"en",L"a",L"of"};
        for (std::size_t at = 0; at < t.size();) {
            const auto end = std::min(t.find_first_of(L" (",at),t.size());
            const auto word = std::wstring_view(t).substr(at,end-at);
            if (at < end && (!at || std::find(small.begin(),small.end(),word) == small.end()))
                t[at] = static_cast<wchar_t>(std::towupper(static_cast<wint_t>(t[at])));
            at = end+1;
        }
        return t;
    }
    // The chapter's Spanish retail name (texts 389..407).
    std::wstring remaster_chapter(std::string_view script) const {
        static constexpr std::string_view order[]{"s01","s02","v01","v02","s03","s04","s05","v03","s06","s07","s08","v07","v08","s10",
                                                  "s11","v09","v10","v12","s13"};
        for (std::size_t i = 0; i < std::size(order); ++i)
            if (script.size() >= 3 && script.substr(0,3) == order[i]) return remaster_text(389+static_cast<unsigned>(i));
        return {};
    }
    static std::wstring remaster_date(const openusm::world::save::Essentials& e) {
        static constexpr std::array months{L"ene",L"feb",L"mar",L"abr",L"may",L"jun",L"jul",L"ago",L"sep",L"oct",L"nov",L"dic"};
        const auto* month = months[static_cast<std::size_t>(std::clamp<int>(e.date.month,1,12)-1)];
        wchar_t text[64];
        std::swprintf(text,std::size(text),L"%d %ls %d",static_cast<int>(e.date.day),month,static_cast<int>(e.date.year));
        return text;
    }
    openusm::remaster::Slot remaster_slot(std::size_t index) const {
        const auto& front = *frontend;
        const auto& profile = front.profiles[index];
        openusm::remaster::Slot slot;
        slot.used = !profile.name.empty();
        if (!slot.used) {
            slot.name = L"Archivo de guardado vac\u00edo";
            return slot;
        }
        slot.name = openusm::remaster::latin(profile.name);
        slot.detail = profile.campaign_script.empty() ? remaster_text(389) : profile.campaign_script == "credits" ?
            std::wstring(L"Historia completada") : remaster_chapter(profile.campaign_script);
        if (front.slot_essentials[index] && front.slot_essentials[index]->date.year) {
            const auto& e = *front.slot_essentials[index];
            wchar_t played[32];
            std::swprintf(played,std::size(played),L"   %d:%02d h",static_cast<int>(e.play_seconds/3600),static_cast<int>(e.play_seconds/60%60));
            slot.date = remaster_date(e)+played;
        }
        return slot;
    }

    // Options categories: each one is a share of a retail viewer page.
    struct RemasterGroup { const wchar_t* label; openusm::remaster::Sign sign; FrontPage page; FrontAction open; };
    static constexpr std::array<RemasterGroup,7> kRemasterGroups{{
        {L"Sonido",openusm::remaster::Sign::Sound,FrontPage::Audio,FrontAction::Audio},
        {L"Mando",openusm::remaster::Sign::Pad,FrontPage::Controls,FrontAction::Controls},
        {L"Controles",openusm::remaster::Sign::Keys,FrontPage::Controls,FrontAction::Controls},
        {L"Imagen",openusm::remaster::Sign::Picture,FrontPage::Graphics,FrontAction::Graphics},
        {L"Pantalla",openusm::remaster::Sign::Display,FrontPage::Graphics,FrontAction::Graphics},
        {L"Interfaces",openusm::remaster::Sign::Interface,FrontPage::Interfaces,FrontAction::Interfaces},
        {L"Juego",openusm::remaster::Sign::Goal,FrontPage::Game,FrontAction::Game}}};
    static constexpr std::size_t kInterfacesGroup = 5;
    static std::size_t remaster_group_of(FrontAction action) {
        switch (action) {
        case FrontAction::Sound: case FrontAction::Music: return 0;
        case FrontAction::Vibration: case FrontAction::InvertX: case FrontAction::InvertY: return 1;
        case FrontAction::Binding: case FrontAction::ControlsDefault: case FrontAction::ControlsUSMProject:
        case FrontAction::MouseSensitivity: return 2;
        case FrontAction::Msaa: case FrontAction::Vsync: case FrontAction::FpsLimit: case FrontAction::ShowFps:
        case FrontAction::Resolution: case FrontAction::WindowMode: case FrontAction::ResourceDisplay: return 4;
        case FrontAction::RemasterUi: case FrontAction::InterfacePart: case FrontAction::InterfacesDefault:
        case FrontAction::Subtitles: case FrontAction::EnemyMarks: return kInterfacesGroup;
        case FrontAction::Language: case FrontAction::UnlockAll: case FrontAction::SwingLimit: return 6;
        default: return 3;
        }
    }
    std::vector<FrontRow> front_rows() const {
        auto rows = retail_front_rows();
        if (!remaster()) return rows;
        const auto page = frontend->page;
        if (page == FrontPage::Options) {
            rows.clear();
            for (std::size_t i = 0; i < kRemasterGroups.size(); ++i) rows.push_back({"",kRemasterGroups[i].open,i});
        } else if (page == FrontPage::Audio || page == FrontPage::Controls || page == FrontPage::Graphics || page == FrontPage::Game ||
                   page == FrontPage::Interfaces) {
            rows.erase(std::remove_if(rows.begin(),rows.end(),[&](const FrontRow& row) {
                return row.action == FrontAction::Back || remaster_group_of(row.action) != remaster_group; }),rows.end());
        } else if (page == FrontPage::NewProfile || page == FrontPage::Load || page == FrontPage::Missions || page == FrontPage::FreeRoam ||
                   page == FrontPage::Language || page == FrontPage::Resolution) {
            rows.erase(std::remove_if(rows.begin(),rows.end(),[](const FrontRow& row) { return row.action == FrontAction::Back; }),rows.end());
        }
        return rows;
    }
    static std::wstring remaster_action_name(std::size_t action, bool venom) {
        static constexpr const wchar_t* names[]{L"Avanzar",L"Retroceder",L"Girar a la izquierda",L"Girar a la derecha",L"Saltar",
            L"Pegarse a la pared",L"Pu\u00f1etazo",L"Patada",L"Balanceo",L"Atar con telara\u00f1as",L"C\u00e1mara arriba",L"C\u00e1mara abajo",
            L"C\u00e1mara a la izquierda",L"C\u00e1mara a la derecha",L"Centrar c\u00e1mara",L"Pausa",L"Mapa",L"Captura de pantalla"};
        if (venom && action == 8) return L"Tent\u00e1culos";
        if (venom && action == 9) return L"Devorar";
        return action < std::size(names) ? names[action] : L"";
    }
    openusm::remaster::Row remaster_row(const FrontRow& row, int id) const {
        using Kind = openusm::remaster::Row::Kind;
        openusm::remaster::Row out;
        out.id = id;
        out.enabled = row.enabled;
        auto text = openusm::remaster::latin(openusm::ui::tr_menu(row.label));
        // The viewer's labels are "NAME   VALUE".
        if (const auto at = text.find(L"   "); at != std::wstring::npos) {
            out.value = openusm::remaster::sentence(text.substr(text.find_first_not_of(L' ',at)));
            text.resize(at);
            out.kind = Kind::Value;
        }
        out.label = openusm::remaster::sentence(text);
        switch (row.action) {
        case FrontAction::Sound: case FrontAction::Music: {
            const auto volume = row.action == FrontAction::Sound ? frontend->sound : frontend->music;
            out.kind = Kind::Slider;
            out.level = static_cast<float>(volume)/10;
            out.value = std::to_wstring(volume*10);
            break;
        }
        case FrontAction::MouseSensitivity:
            out.kind = Kind::Slider;
            out.level = static_cast<float>(options.mouse_sensitivity)/100;
            out.value = std::to_wstring(options.mouse_sensitivity);
            break;
        case FrontAction::Binding:
            out.kind = Kind::Keys;
            out.label = remaster_action_name(row.value,city && city->venom && !remaster_world);
            for (std::size_t c = 0; c < 3; ++c)
                out.keys[c] = remaster_key_label(binding_label(bindings.slot(static_cast<openusm::world::input::Action>(row.value),c)));
            break;
        case FrontAction::ControlsDefault: out.label = L"Valores por defecto"; break;
        case FrontAction::ControlsUSMProject: out.label = L"Teclas de USMProject"; break;
        case FrontAction::PickResolution: case FrontAction::PickLanguage:
            if (out.kind == Kind::Value) out.value = row.action == FrontAction::PickLanguage ? L"Elegido" : L"Activa";
            break;
        case FrontAction::Edition:  // it starts the game again: no arrows
            out.label = options.remaster_edition ? L"Volver a la versi\u00f3n original" : L"Pasar al Remaster";
            out.kind = Kind::Command;
            out.value.clear();
            break;
        case FrontAction::WindowMode:
            out.label = L"Ventana";
            out.value = borderless_window() ? L"Pantalla completa" : L"Con marco";
            out.kind = Kind::Value;
            break;
        default: break;
        }
        return out;
    }
    std::wstring remaster_help(const FrontRow& row) const {
        switch (row.action) {
        case FrontAction::Sound: return L"Voces, golpes, coches y *ruidos de la ciudad*.";
        case FrontAction::Music: return L"La m\u00fasica de la ciudad y de las misiones. *Se oye al moverla*.";
        case FrontAction::Vibration: return L"El mando *vibra* con los golpes y las ca\u00eddas.";
        case FrontAction::InvertX: return L"Al mover el joystick a la *derecha*, la c\u00e1mara gira a la *izquierda*.";
        case FrontAction::InvertY: return L"Al mover el joystick hacia *arriba*, la c\u00e1mara mira hacia *abajo*.";
        case FrontAction::Binding: return L"Elige la columna con \u2190 \u2192 y luego la tecla. Si ya est\u00e1 en uso, *cambia de acci\u00f3n*.";
        case FrontAction::ControlsDefault: return L"Vuelve a las teclas y a la sensibilidad *del juego original*. No borra tu partida.";
        case FrontAction::MouseSensitivity: return L"Cu\u00e1nto gira la c\u00e1mara al mover el *mouse*. De f\u00e1brica: *50*.";
        case FrontAction::ControlsUSMProject: return L"Teclas pensadas para *teclado y rat\u00f3n*.";
        case FrontAction::ResourceDisplay:
        case FrontAction::ResourceImage:
            return openusm::remaster::sentence(openusm::remaster::latin(
                openusm::ui::tr_menu(resource_settings::controls[row.value].help)));
        case FrontAction::Picture: return L"Luz, sombras, reflejos y materiales *nuevos*. *Original*: la imagen del juego de 2005.";
        case FrontAction::PictureHdr: return L"Brillos m\u00e1s intensos en monitores *HDR*. Primero activa HDR en *Windows*.";
        case FrontAction::PictureTime: return L"Solo cambia la *imagen* del modo libre. Las misiones conservan *su hora*.";
        case FrontAction::PictureScale: return L"Dibuja menos puntos y *reconstruye* la imagen: *m\u00e1s FPS* con casi la misma nitidez.";
        case FrontAction::Preset: return L"Ajusta *sombras, contornos, efectos y MSAA* a la vez.";
        case FrontAction::Shadows: return L"*Originales*: simples, de edificios y siluetas de los personajes.";
        case FrontAction::Outlines: return L"El *trazo de c\u00f3mic* de los personajes y a qu\u00e9 distancia se dibuja.";
        case FrontAction::Reach: return L"Hasta d\u00f3nde se ven edificios, calles y objetos *con todo su detalle*. M\u00e1s lejos exige m\u00e1s a la tarjeta gr\u00e1fica.";
        case FrontAction::DrawDistance: return L"La *niebla* del original, que tapa lo lejano: cuanto m\u00e1s alto, *m\u00e1s lejos*. De f\u00e1brica: *No*.";
        case FrontAction::Effects: return L"Cu\u00e1nta *lluvia* y cu\u00e1ntas salpicaduras se ven.";
        case FrontAction::Shaders: return L"Materiales, ventanas y *color seg\u00fan la hora* del d\u00eda.";
        case FrontAction::Lighting: return L"Las *luces del nivel* sobre los personajes.";
        case FrontAction::Msaa: return L"*Suaviza los bordes*. M\u00e1s muestras exigen m\u00e1s a la tarjeta gr\u00e1fica.";
        case FrontAction::Vsync: return L"Sincroniza con el monitor y *evita cortes* en la imagen.";
        case FrontAction::FpsLimit: return L"Un l\u00edmite da un *ritmo estable* y gasta menos energ\u00eda.";
        case FrontAction::Subtitles: return L"El *texto de los di\u00e1logos* en el juego, las escenas y los v\u00eddeos.";
        case FrontAction::ShowFps: return L"Muestra los *FPS* en la esquina superior derecha.";
        case FrontAction::Resolution: return L"De *800x600 a 4K*. M\u00e1s resoluci\u00f3n se ve *m\u00e1s n\u00edtida* y exige m\u00e1s a la tarjeta gr\u00e1fica.";
        case FrontAction::WindowMode: return L"*Pantalla completa* ocupa todo el monitor, con cualquier resoluci\u00f3n.";
        case FrontAction::RemasterUi: return L"*Todas* las pantallas de una vez. Abajo puedes elegirlas *una por una*, y mezclarlas.";
        case FrontAction::InterfacesDefault: return L"Vuelve a poner *todas las interfaces nuevas*, con los subt\u00edtulos y los indicadores de enemigos.";
        case FrontAction::EnemyMarks: return L"La vida y el aviso de telara\u00f1a *sobre cada enemigo*, con los dibujos del juego.";
        case FrontAction::HdText: return L"Solo para la interfaz original: texto a la *resoluci\u00f3n de tu pantalla*.";
        case FrontAction::Language: return L"El idioma de los men\u00fas, los avisos y los subt\u00edtulos. En una partida ya abierta, los textos de la ciudad cambian *al volver a entrar*.";
        case FrontAction::UnlockAll: return L"Abre *personajes, trajes, portadas, lugares, ilustraciones y misiones*. No toca tu partida: con *No* vuelve a verse tu avance.";
        case FrontAction::SwingLimit: return L"Limita la velocidad horizontal al balancearte. *Original* conserva la velocidad de tu partida sin añadir un límite.";
        default: return {};
        }
    }

    openusm::remaster::Options remaster_options_view() const {
        namespace rm = openusm::remaster;
        const auto& front = *frontend;
        rm::Options page_view;
        page_view.title = L"Opciones";
        page_view.choosing_category = front.page == FrontPage::Options;
        page_view.category = page_view.choosing_category ? std::min(front.selected,kRemasterGroups.size()-1) : remaster_group;
        for (const auto& group : kRemasterGroups) page_view.categories.push_back({group.label,group.sign});
        const auto& group = kRemasterGroups[page_view.category];
        page_view.heading = group.label;
        if (city && city->venom && !remaster_world) page_view.theme = rm::Theme::Venom;
        page_view.sign = group.sign;
        // While a category is only highlighted, its rows show as a preview.
        std::vector<FrontRow> rows;
        if (page_view.choosing_category) {
            for (auto& row : retail_front_rows(group.page))
                if (row.action != FrontAction::Back && remaster_group_of(row.action) == page_view.category) rows.push_back(std::move(row));
        } else {
            rows = front_rows();
            page_view.selected = front.selected;
            page_view.first = front.first;
        }
        for (std::size_t i = 0; i < rows.size(); ++i) page_view.rows.push_back(remaster_row(rows[i],static_cast<int>(i)));
        page_view.visible = kRemasterRows;
        page_view.column_titles = {L"Tecla 1",L"Tecla 2",L"Tecla 3"};
        const bool pad = remaster_controller();
        if (!page_view.choosing_category && front.selected < rows.size()) {
            const auto& row = page_view.rows[front.selected];
            page_view.help_title = row.label;
            const auto& chosen = rows[front.selected];
            page_view.help = chosen.action == FrontAction::InterfacePart ? openusm::remaster::kParts[chosen.value].help : remaster_help(chosen);
            const std::wstring accept = pad ? L"A" : L"Enter";
            page_view.action = row.kind == rm::Row::Kind::Command || row.kind == rm::Row::Kind::Keys ?
                (row.kind == rm::Row::Kind::Keys ? L"Presiona ["+accept+L"] para cambiar" : L"Presiona ["+accept+L"] para seguir") :
                std::wstring(L"Usa [\u2190] [\u2192] para cambiar");
            if (row.kind == rm::Row::Kind::Keys) page_view.column = static_cast<int>(front.binding_column);
            page_view.hints = remaster_hints({{L"A",L"Aceptar"},{L"B",L"Volver"}});
            page_view.hints.insert(page_view.hints.begin(),{pad ? L"LB" : L"Q",{}});
            page_view.hints.insert(page_view.hints.begin()+1,{pad ? L"RB" : L"E",L"Secci\u00f3n"});
        } else page_view.hints = remaster_hints({{L"A",L"Aceptar"},{L"B",L"Volver"}});
        const auto& notice = !front.binding_notice.empty() ? front.binding_notice : front.notice;
        page_view.notice = rm::sentence(rm::latin(openusm::ui::tr_menu(notice)));
        if (front.binding_notice == controls_label("HARDCODED")) page_view.notice = L"Esa tecla est\u00e1 reservada. Elige otra.";
        return page_view;
    }
    static constexpr std::size_t kRemasterRows = 9;

    static void remaster_key_of(RemasterKey& key, const openusm::remaster::Menu& v) {
        key.add(L"menu").add(v.title).add(v.selected).add(v.rows).add(static_cast<int>(v.theme)).add(v.status).add(v.status_extra)
           .add(v.prompt).add(v.notice).add(v.hints);
        if (v.card) key.add(v.card->title).add(v.card->body);
    }
    // Draws and uploads only when `key` or the window changed.
    template<class Draw>
    void remaster_show(RemasterKey key, const Draw& draw) {
        key.add(width).add(height).add(static_cast<int>(prompt_layout));
        if (key.s == remaster_front_key) return;
        // record actual menu compositions on cache misses only.
        using BenchClock = std::chrono::steady_clock;
        const auto started = bench_series ? BenchClock::now() : BenchClock::time_point{};
        auto& paint = remaster_paint();
        paint.begin(width,height);
        draw(paint);
        remaster_page_zones = paint.zones();
        const auto& pixels = paint.finish();
        const auto composed = bench_series ? BenchClock::now() : BenchClock::time_point{};
        upload_overlay(pixels);
        if (bench_series) {
            const auto sent = BenchClock::now();
            bench_series->compose.push_back(std::chrono::duration<double,std::milli>(composed-started).count());
            bench_series->upload.push_back(std::chrono::duration<double,std::milli>(sent-composed).count());
        }
        remaster_front_key = std::move(key.s);
    }
    // The retail animated skyline while no city is behind the menu.
    void remaster_backdrop(openusm::remaster::Painter& paint) {
        if (city && !menu_settle.active) return;
        const float scale = menu_city_enabled() ? 2.25f : 1.0f;
        if (const auto* skyline = remaster_picture(frontend->panel,"mm_bkg_city",scale)) paint.menu_skyline(*skyline,menu_skyline);
        else paint.tint(0xff0b1330u);
    }

    void refresh_remaster_front(ULONGLONG now) {
        if (wipe_keeps_overlay()) {
            // The old page is already on the GPU. Rasterize the static
            // skyline during the cover, independently of the first layout
            // and full-size overlay upload. Use the regular image cache and
            // keep the visible page, hot zones and transition clock intact.
            if (!frontend->in_game && !city && !menu_city_enabled() &&
                (frontend->page == FrontPage::Main || frontend->page == FrontPage::Title) &&
                width >= 16 && height >= 16 &&
                (menu_skyline.width != width || menu_skyline.height != height)) {
                if (const auto* skyline = remaster_picture(frontend->panel,"mm_bkg_city",1.0f)) {
                    auto& paint = remaster_paint();
                    paint.begin(width,height);
                    paint.menu_skyline(*skyline,menu_skyline);
                    if (std::getenv("OPENUSM_TEST_CPU_TRACE"))
                        std::printf("TEST_SKYLINE_PREPARED width=%u height=%u\n",menu_skyline.width,menu_skyline.height);
                }
            }
            front_canvas_tick = now;
            return;
        }
        remaster_asked.reset();
        remaster_front_page(now);
        remaster_ask(remaster_asked);
        remaster_zones = remaster_asked ? remaster_ask_zones : remaster_page_zones;
    }
    // Draws the page; a question over it goes to `remaster_asked`.
    void remaster_front_page(ULONGLONG now) {
        namespace rm = openusm::remaster;
        auto& front = *frontend;
        RemasterKey key;
        key.add(static_cast<int>(front.page)).add(static_cast<int>(front.in_game)).add(static_cast<int>(city && !menu_settle.active));
        front_canvas_tick = now;
        front.dirty = false;
        if (front.in_game && front.page == FrontPage::Pause) { remaster_pause(std::move(key),now); return; }
        switch (front.page) {
        case FrontPage::Legal:
            remaster_show(key.add(L"legal"),[&](rm::Painter& p) { p.legal(rm::latin(front.legal)); });
            return;
        case FrontPage::Loading: remaster_loading(std::move(key),now); return;
        case FrontPage::Unlockables:
            if (front.unlock) remaster_gallery(std::move(key),now);
            return;
        case FrontPage::Credits: {
            std::vector<rm::CreditLine> lines;
            for (std::size_t i = 0; i < front.credits.size(); ++i) {
                const float y = front.credit_scroll.line_top(i)*2.25f;
                if (y < -80 || y > 1160) continue;
                const auto& line = front.credits[i];
                lines.push_back({rm::latin(line.text),y+30,std::clamp(line.scale,0.7f,1.3f),line.scale > 1.05f});
            }
            const auto hints = remaster_hints({{L"B",L"Volver"}});
            remaster_show(key.add(now),[&](rm::Painter& p) { remaster_backdrop(p); p.credits(lines,hints); });
            return;
        }
        case FrontPage::Options: case FrontPage::Audio: case FrontPage::Controls: case FrontPage::Graphics: case FrontPage::Game:
        case FrontPage::Interfaces: {
            const auto page_view = remaster_options_view();
            key.add(page_view.heading).add(page_view.category).add(static_cast<int>(page_view.choosing_category)).add(page_view.rows).add(page_view.selected)
               .add(page_view.first).add(page_view.column).add(page_view.help).add(page_view.notice).add(page_view.hints).add(static_cast<int>(front.binding_capture));
            if (front.binding_capture) {
                const auto& row = page_view.rows[front.selected];
                const auto& old = row.keys[front.binding_column];
                remaster_asked = rm::Dialog{L"Cambiar tecla",(openusm::world::input::pad_action(static_cast<openusm::world::input::Action>(front_rows()[front.selected].value)) ? L"Pulsa la tecla o el bot\u00f3n nuevo para *" : L"Pulsa la tecla nueva para *")+row.label+(old.empty() ? std::wstring(L"*.") : L"*. Ahora es *"+old+L"*."),
                              L"Esperando una tecla",{},true,rm::Sign::Keys};
            }
            remaster_show(std::move(key),[&](rm::Painter& p) {
                remaster_backdrop(p);
                p.options(page_view);
            });
            return;
        }
        case FrontPage::Load: case FrontPage::NewProfile: {
            if (front.page == FrontPage::NewProfile && front.target_slot) {
                rm::Letters page_view;
                page_view.title = L"CREAR NUEVO PERFIL";
                page_view.name = rm::latin(front.profile_name);
                page_view.cursor = std::min<std::size_t>(front.profile_letter,7);
                page_view.notice = rm::sentence(rm::latin(openusm::ui::tr_menu(front.notice)));
                page_view.hints = remaster_hints({{L"\u2191\u2193",L"Letra"},{L"\u2190\u2192",L"Mover"},{L"A",L"Crear"},{L"B",L"Volver"}});
                remaster_show(key.add(page_view.name).add(page_view.cursor).add(page_view.notice).add(page_view.hints),[&](rm::Painter& p) {
                    remaster_backdrop(p);
                    p.letters(page_view);
                });
                return;
            }
            const bool load = front.page == FrontPage::Load;
            rm::Saves page_view;
            page_view.title = load ? L"Cargar partida" : L"Crear nuevo perfil";
            page_view.heading = load ? L"Elige una partida" : L"Elige un espacio vac\u00edo";
            for (std::size_t i = 0; i < front.profiles.size(); ++i) page_view.slots.push_back(remaster_slot(i));
            page_view.selected = front.selected;
            page_view.help_title = page_view.title;
            page_view.help = load ? L"Sigue la historia *donde la dejaste*." : L"El perfil guarda tu avance, *las fichas y los trajes*.";
            const auto ok = remaster_controller() ? std::wstring(L"A") : std::wstring(L"Enter");
            if (page_view.selected < page_view.slots.size() && page_view.slots[page_view.selected].used == load)
                page_view.action = L"Presiona ["+ok+(load ? L"] para cargar" : L"] para seguir");
            page_view.hints = remaster_hints({{L"A",L"Aceptar"},{L"B",L"Volver"}});
            remaster_show_saves(std::move(key),page_view,std::nullopt);
            return;
        }
        default: break;
        }
        rm::Menu page_view;
        page_view.small_title = L"ULTIMATE";
        page_view.title = L"SPIDER-MAN";
        page_view.wordmark = true;
        if (front.page == FrontPage::Title) {
            page_view.prompt = remaster_controller() ? L"PULSA START" : L"PULSA ENTER";
            remaster_key_of(key,page_view);
            remaster_show(std::move(key),[&](rm::Painter& p) { remaster_backdrop(p); p.title(page_view); });
            return;
        }
        page_view.selected = front.selected;
        page_view.notice = rm::sentence(rm::latin(openusm::ui::tr_menu(front.notice)));
        page_view.hints = remaster_hints({{L"A",L"Aceptar"},{L"B",L"Volver"}});
        const bool leaving = front.page == FrontPage::Exit;
        const auto rows = leaving ? retail_front_rows(FrontPage::Main) : front_rows();
        const auto visible = kRemasterRows;
        const auto last = rows.size() > visible ? rows.size()-visible : 0;
        // A pointer highlight must never move the rows under a stationary
        // cursor. Only explicit navigation advances the list window.
        const auto first = leaving ? last : std::min(front.first,last);
        for (std::size_t i = first; i < std::min(rows.size(),first+visible); ++i)
            page_view.rows.push_back(remaster_row(rows[i],static_cast<int>(i)));
        page_view.selected = leaving ? rows.size()-1-first :
            front.selected >= first ? front.selected-first : page_view.rows.size();
        if (front.page == FrontPage::Missions || front.page == FrontPage::FreeRoam || front.page == FrontPage::Language || front.page == FrontPage::Resolution) {
            page_view.wordmark = false;
            page_view.title = front.page == FrontPage::Missions ? L"MISIONES" : front.page == FrontPage::Language ? L"IDIOMA" :
                              front.page == FrontPage::Resolution ? L"RESOLUCI\u00d3N" : L"MODO LIBRE";
        } else if (const auto latest = front.latest_profile()) {
            const auto slot = remaster_slot(*latest);
            page_view.status = slot.name;
            page_view.status_extra = slot.detail+(slot.date.empty() ? std::wstring{} : L" \u00b7 "+remaster_date(*front.slot_essentials[*latest]));
        }
        remaster_key_of(key,page_view);
        if (leaving)
            remaster_asked = rm::Dialog{L"Salir",L"\u00bfSeguro que quieres *salir del juego*?",L"S\u00ed",L"No",front.selected == 0,rm::Sign::Exit};
        else key.add(front.selected);
        remaster_show(std::move(key),[&](rm::Painter& p) {
            remaster_backdrop(p);
            // NATIVE. A clean plate for the local launcher, drawn from the player's own packs.
            p.menu(page_view);
        });
    }

    void remaster_show_saves(RemasterKey key, const openusm::remaster::Saves& page_view, const std::optional<openusm::remaster::Dialog>& ask) {
        key.add(page_view.title).add(page_view.selected).add(page_view.action).add(page_view.hints);
        for (const auto& slot : page_view.slots) key.add(slot.name).add(slot.detail).add(slot.date);
        remaster_asked = ask;
        remaster_show(std::move(key),[&](openusm::remaster::Painter& p) {
            remaster_backdrop(p);
            p.saves(page_view);
        });
    }

    // The comic title page stays; it is drawn at the window's resolution.
    void remaster_loading(RemasterKey key, ULONGLONG now) {
        namespace rm = openusm::remaster;
        auto& front = *frontend;
        const auto seconds = static_cast<float>(now-front.entered)*0.001f;
        const auto script = front.launch == FrontLaunch::Workout ? std::string("s02") :
                            front.launch == FrontLaunch::Campaign ? front.launch_script : std::string{};
        const auto name = remaster_chapter(script);
        // MODS: prefer the mission's cover, then the global loading image.
        const auto mod_data=openusm::mods::snapshot();
        const auto mod_script=front.launch==FrontLaunch::Workout ? std::string("s02_workout") : script;
        const auto mod_pack=front.title_tag.empty() ? std::string{} : "ts_"+openusm::mods::lower(front.title_tag);
        const auto* mod_cover=mod_script.empty()?nullptr:mod_data->image("ui",openusm::retail_hash("loading_"+mod_script),mod_pack);
        if (!mod_cover) mod_cover=mod_data->image("ui",openusm::retail_hash("loading"),mod_pack);
        key.add(L"loading").add(name).add(front.title_panel ? 1 : 0).add(width).add(height)
           .add(rm::latin(front.title_tag)).add(mod_data.get()).add(mod_cover);
        if (key.s != remaster_front_key || remaster_base.width != width || remaster_base.height != height) {
            auto& paint = remaster_paint();
            paint.begin(width,height);
            // MODS: the normal panel path still resolves its individual quads.
            if (options.hidden && !mod_data->library.entries.empty())
                std::printf("MODS_LOADING art=%d script=%s private_font=%d tables=%zu\n",
                    mod_cover!=nullptr,mod_script.c_str(),mod_data->remaster_font!=nullptr,mod_data->tables.size());
            if (mod_cover) {
                paint.tint(0xff0b1330u);
                paint.backdrop(*mod_cover,0);
            } else if (front.title_panel) {
                HudCanvas canvas(HudCanvas::width,std::clamp(static_cast<float>(height)/HudCanvas::height,1.0f,3.0f));
                canvas.set_ui_art(ui_art);
                canvas.set_detailed_art_sampling(true);
                for (const auto& quad : front.title_panel->quads) canvas.draw(*front.title_panel,quad.name);
                const auto& page = canvas.finish();
                paint.backdrop(page,0xc0050810u);
                paint.backdrop(page,0,true);
            } else {
                paint.tint(0xff0b1330u);
            }
            remaster_base = paint.finish();
            remaster_front_key = key.s;
        }
        const auto drawn_key = remaster_front_key;
        const auto at = remaster_small->begin_area(width,height,0,840,1920,240);
        remaster_small->loading(L"Cargando",name,seconds);
        const auto& patch = remaster_small->finish();
        remaster_frame = remaster_base;
        remaster_blend(remaster_frame,patch,at[0],at[1]);
        upload_overlay(remaster_frame);
        remaster_front_key = drawn_key;
    }

    // ----- pause ----------------------------------------------------------------
    // SaveLoadMenu uses sparse link positions. The two visible answers
    // follow the pause menu layout (No on the left, Yes on the right).
    static constexpr int kSaveYes = 0, kSaveSingle = 1, kSaveNo = 2;

    bool remaster_focus_save_answer(int zone) {
        const auto& menu = frontend->save_menu;
        const auto buttons = menu.buttons();
        if (zone != 0 && zone != 1) return false;
        if (buttons[kSaveSingle]) return zone == 0 && menu.focused_button() == kSaveSingle;
        if (!buttons[kSaveYes] || !buttons[kSaveNo]) return false;
        const int target = zone == 0 ? kSaveNo : kSaveYes;
        if (menu.focused_button() != target) front_key(VK_DOWN);
        return menu.focused_button() == target;
    }

    void remaster_pause(RemasterKey key, ULONGLONG now) {
        namespace rm = openusm::remaster;
        using openusm::world::pause::Menu;
        auto& front = *frontend;
        const auto context = pause_context();
        const auto& menu = front.pause_menu;
        const auto pages = menu.pages();
        const auto active = menu.active();
        const auto page = active == Menu::Transition ? (pages.root ? Menu::Root : pages.page) : active;
        key.add(static_cast<int>(page));
        switch (page) {
        case Menu::Unlockables:
            if (front.unlock) { remaster_gallery(std::move(key),now); return; }
            break;
        case Menu::Status:
        case Menu::MessageLog: {
            const auto page_view = remaster_goals_view(page == Menu::MessageLog);
            key.add(page_view.current).add(page_view.tab).add(page_view.hints);
            for (const auto& goal : page_view.goals) key.add(goal.value);
            for (const auto& message : page_view.messages) key.add(message);
            remaster_show(std::move(key),[&](rm::Painter& p) { p.goals(page_view); });
            return;
        }
        case Menu::SaveLoad: {
            const auto& hookup = front.save_menu;
            const bool save = menu.save_mode();
            rm::Saves page_view;
            page_view.title = save ? L"Guardar partida" : L"Cargar partida";
            page_view.heading = save ? L"Elige un espacio" : L"Elige una partida";
            for (std::size_t i = 0; i < front.profiles.size(); ++i) page_view.slots.push_back(remaster_slot(i));
            page_view.selected = front.save_menu_open ? static_cast<std::size_t>(std::max(0,hookup.cursor())) : 0;
            page_view.help_title = page_view.title;
            const bool used = page_view.selected < page_view.slots.size() && page_view.slots[page_view.selected].used;
            const std::wstring ok = remaster_controller() ? L"A" : L"Enter";
            if (save) {
                page_view.help = used ? L"Se guarda tu avance en la historia, *las fichas y los trajes*. Esto *reemplaza* lo que hab\u00eda en este espacio." :
                                   L"Se guarda tu avance en la historia, *las fichas y los trajes*.";
                page_view.action = L"Presiona ["+ok+L"] para guardar";
            } else {
                page_view.help = used ? L"Se perder\u00e1n los progresos que *no hayas guardado*." : L"Este espacio *no tiene* ninguna partida.";
                if (used) page_view.action = L"Presiona ["+ok+L"] para cargar";
            }
            page_view.hints = remaster_hints({{L"A",L"Aceptar"},{L"B",L"Volver"}});
            std::optional<rm::Dialog> ask;
            if (front.save_menu_open && hookup.dialog_visible()) {
                ask.emplace();
                ask->title = page_view.title;
                ask->sign = rm::Sign::Save;
                if (const auto message = hookup.message_text()) ask->body = remaster_sink.text(pause_string(front,message));
                const auto buttons = hookup.buttons();
                if (buttons[kSaveNo] && buttons[kSaveYes]) {
                    ask->left = remaster_text(buttons[kSaveNo]);
                    ask->right = remaster_text(buttons[kSaveYes]);
                    ask->left_selected = hookup.focused_button() == kSaveNo;
                } else {
                    ask->left = buttons[kSaveSingle] ? remaster_text(buttons[kSaveSingle]) : L"Un momento\u2026";
                    ask->left_selected = true;
                }
            }
            remaster_show_saves(std::move(key),page_view,ask);
            return;
        }
        case Menu::Root: {
            rm::Menu page_view;
            page_view.title = L"JUEGO EN PAUSA";
            page_view.theme = context.hero == 2 ? rm::Theme::Venom : rm::Theme::Spider;
            const auto texts = menu.root_texts(context);
            page_view.selected = texts.size();
            for (std::size_t i = 0; i < texts.size(); ++i) {
                if (!texts[i].visible) continue;
                rm::Row row;
                row.label = i==8 && (context.story_ready || context.story_distance_remaining)
                    ? remaster_sink.text(pause_story_text(front,context)) :
                    remaster_text(texts[i].label);
                row.enabled = texts[i].color != pause_ui::kDisabled;
                row.id = static_cast<int>(i);
                if (static_cast<int>(i) == menu.selected()) page_view.selected = page_view.rows.size();
                page_view.rows.push_back(std::move(row));
            }
            if (context.photo_available) {
                rm::Row row;
                row.label = openusm::ui::tr(L"MODO FOTO");
                row.enabled = true;
                row.id = pause_ui::kPhotoSlot;
                if (menu.selected() == row.id) page_view.selected = page_view.rows.size();
                page_view.rows.push_back(std::move(row));
            }
            if (context.can_recover()) {
                rm::Row row;
                row.label = remaster_sink.text(front.recovery_label);
                row.enabled = true;
                row.id = pause_ui::kRootSlots-1;
                if (menu.selected() == row.id) page_view.selected = page_view.rows.size();
                page_view.rows.push_back(std::move(row));
            }
            const auto script = city->campaign ? std::string(city->campaign->chapter->script) : std::string{};
            if (!script.empty() && !remaster_sink.last_objective.empty()) {
                const auto name = remaster_chapter(script);
                page_view.card = rm::Note{name.empty() ? std::wstring(L"Objetivo") : name,remaster_sink.last_objective,{},rm::Sign::Goal};
            }
            page_view.hints = remaster_hints({{L"A",L"Aceptar"},{L"B",L"Seguir jugando"}});
            remaster_key_of(key,page_view);
            std::optional<rm::Dialog> ask;
            if (menu.dialog_visible()) {
                ask.emplace();
                const bool other_hero = menu.selected() == 8;
                ask->title = other_hero ? std::wstring(L"Cambiar de h\u00e9roe") : remaster_text(context.in_mission ? 265u : 266u);
                ask->body = remaster_sink.text(pause_string(front,menu.dialog_body()));
                ask->sign = other_hero ? rm::Sign::Suit : rm::Sign::Exit;
                if (menu.dialog_buttons_visible()) {
                    ask->left = remaster_text(pause_ui::kNoWay);
                    ask->right = remaster_text(pause_ui::kOkay);
                    ask->left_selected = !menu.dialog_okay();
                }
            }
            remaster_asked = std::move(ask);
            remaster_show(std::move(key),[&](rm::Painter& p) { p.menu(page_view); });
            return;
        }
        default: break;
        }
        // Pages without a remastered design keep the retail drawing.
        remaster_show(key.add(now),[&](rm::Painter& p) {
            HudCanvas canvas(front_canvas_width(),std::clamp(static_cast<float>(height)/HudCanvas::height,1.0f,3.0f));
            canvas.set_ui_art(ui_art);
            canvas.set_layout_stretch(true);
            draw_pause_menu(canvas,front,context);
            const auto size = fit_display(static_cast<float>(front_canvas_width())/HudCanvas::height);
            p.picture(canvas.finish(),(static_cast<float>(width)-size[0])/2,(static_cast<float>(height)-size[1])/2,size[0],size[1]);
        });
    }

    openusm::remaster::Goals remaster_goals_view(bool messages) {
        namespace rm = openusm::remaster;
        auto& front = *frontend;
        rm::Goals page_view;
        if (!remaster_controller()) page_view.previous_key = L"Q", page_view.next_key = L"E";
        page_view.tabs = {L"Objetivos",L"Mensajes"};
        page_view.tab = messages ? 1 : 0;
        page_view.current_title = L"OBJETIVO ACTUAL";
        for (const auto c : remaster_sink.last_objective) if (c != L'*') page_view.current += c;
        // The same flags the collection screens read from the save.
        unlock_ui::UnlockState state;
        const auto* profile = front.active_profile ? &front.profiles[*front.active_profile] : nullptr;
        const auto gv = profile ? front.profile_game_vars(*profile) :
            openusm::world::progression::new_game_vars(front.game_variables.initial_data).bytes();
        state.read_from_gv_block(gv);
        if (!profile || profile->game_vars.empty()) unlock_ui::init_new_game(state);
        unlock_ui::handle_unlockables(state,unlock_ui::progress_from_gv_block(gv),0);
        const auto add = [&](const wchar_t* label, std::size_t got, std::size_t all) {
            const auto left = all-std::min(got,all);
            page_view.goals.push_back({label,left ? L"Quedan "+std::to_wstring(left) : std::wstring(L"Completo"),
                                  std::to_wstring(got)+L" / "+std::to_wstring(all),static_cast<float>(got)/static_cast<float>(all)});
        };
        add(L"Portadas de c\u00f3mic",state.unlocked(3),unlock_ui::kCoverCount);
        add(L"Lugares descubiertos",state.unlocked(2),unlock_ui::kLandmarkCount);
        add(L"Personajes conocidos",state.unlocked(0),unlock_ui::kCharacterCount);
        add(L"Trajes",state.unlocked(4),unlock_ui::kCostumeCount);
        if (page_view.current.empty()) add(L"Ilustraciones",state.unlocked(1),unlock_ui::kConceptCount);
        page_view.side_title = messages ? L"OBJETIVO ACTUAL" : L"MENSAJES";
        if (messages) {
            page_view.goals.clear();
            if (page_view.current.empty()) page_view.current = L"Ahora mismo no hay ninguno.";
        }
        page_view.messages = remaster_sink.log;
        if (page_view.messages.empty()) page_view.messages.push_back(L"Todav\u00eda no hay mensajes.");
        page_view.hints = remaster_hints({{L"B",L"Volver"}});
        return page_view;
    }

    // ----- collection -------------------------------------------------------------
    static constexpr std::array<unlock_ui::UnlockScreen,6> kRemasterTabs /* collector */{unlock_ui::UnlockScreen::Characters,unlock_ui::UnlockScreen::Costumes,
        unlock_ui::UnlockScreen::Covers,unlock_ui::UnlockScreen::Landmarks,unlock_ui::UnlockScreen::ConceptArt,unlock_ui::UnlockScreen::LimitedEdition}; // extras
    static std::size_t remaster_columns(unlock_ui::UnlockScreen screen,std::size_t count) {
        if (screen==unlock_ui::UnlockScreen::LimitedEdition) return 1; // a single list
        if (screen==unlock_ui::UnlockScreen::Costumes) return count>12 ? 5 : 4;
        return screen == unlock_ui::UnlockScreen::Characters ? 5 : screen == unlock_ui::UnlockScreen::Covers ? 11 : 3;
    }
    struct WornCostumes {
        std::size_t spider, venom;
        bool has(std::size_t index) const { return index == spider || index == venom; }
    };
    // NATIVE: a mod overrides only its hero's slot. The empty Venom entry
    // restores his base model and is never marked equipped by the mod store.
    static WornCostumes remaster_worn(std::size_t stock, const std::vector<ModsOutfit>& outfits) {
        const auto none = unlock_ui::kCostumeCount+outfits.size();
        WornCostumes worn{stock < unlock_ui::kCostumeCount ? stock : none,none};
        for (std::size_t i = 0; i < outfits.size(); ++i) {
            const auto& entry = outfits[i];
            const auto index = unlock_ui::kCostumeCount+i;
            if (entry.hero == "venom") {
                if (entry.equipped || (entry.id.empty() && worn.venom == none)) worn.venom = index;
            } else if (entry.equipped && entry.hero == "spiderman") worn.spider = index;
        }
        return worn;
    }
#include "remaster_suit_portraits.inl"
    // One immutable selection owns all objects referenced by the rasterizer.
    // Resolve stock overrides on the UI thread while the bundle is current.
    // Custom costumes already pin both their pose and their texture bundle.
    using GalleryClock = std::chrono::steady_clock;
    struct GalleryStage {
        // Anchor to the model's GetTickCount64 domain once, then derive pose
        // times from the presentation deadlines without quantizing each turn.
        const ULONGLONG epoch_tick = GetTickCount64();
        const GalleryClock::time_point epoch = GalleryClock::now();
        ULONGLONG pose_tick(GalleryClock::time_point when) const {
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(when-epoch).count();
            return epoch_tick+static_cast<ULONGLONG>(ms);
        }

        std::shared_ptr<const UnlockModel> model;
        std::shared_ptr<const openusm::mods::Bundle> materials;
        std::vector<const HudImage*> pixels;
        RmImage base;

        std::optional<UnlockablesUi::SuitView> suit;
        GalleryStage(std::shared_ptr<const UnlockModel> selected, RmImage page, ModsRows& rows, const UnlockablesUi& ui)
            : model(std::move(selected)), base(std::move(page)) {
            if (ui.screen == unlock_ui::UnlockScreen::Costumes) suit = ui.suit_view;
            if (!model->materials) {
                materials = openusm::mods::snapshot();
                for (const auto& tx : model->scene.textures)
                    pixels.push_back(tx.has_pixels() ? rows.pixels(tx) : nullptr);
            }
        }
        void draw(RmImage& frame, ULONGLONG tick) const {
            const float k = std::min(static_cast<float>(base.width)/1920,static_cast<float>(base.height)/1080);
            // Recenter the turntable in the narrower panel without changing its projection.
            const int x = static_cast<int>((static_cast<float>(base.width)-1920*k)/2+(suit ? -60*k : 0));
            const int y = static_cast<int>((static_cast<float>(base.height)-1080*k)/2+100*k);
            const auto w = static_cast<unsigned>((suit ? 880 : 1286)*k), h = static_cast<unsigned>(904*k);
            const float seconds = tick > model->opened ? static_cast<float>(tick-model->opened)*0.001f : 0.0f;
            std::optional<float> yaw;
            if (suit == UnlockablesUi::SuitView::Back) yaw = 3.14159265f;
            if (suit == UnlockablesUi::SuitView::Front) yaw = 0.0f;
            const auto picture = render_unlock_model(*model,seconds,w,h,nullptr,&pixels,yaw);
            frame = base;
            remaster_blend(frame,picture,x,y,suit ? suit_exposure().data() : nullptr);
        }
    };
    std::shared_ptr<const GalleryStage> gallery_stage;

    // One job at a time, no queued poses. While it runs, keep presenting
    // the last complete frame. Only application shutdown joins a callback.
    struct GalleryWorker {
        PTP_WORK work = nullptr;
        std::atomic<bool> idle{true};
        std::shared_ptr<const GalleryStage> task;
        std::weak_ptr<const GalleryStage> selection;
        ULONGLONG tick = 0;
        RmImage result;

        ~GalleryWorker() {
            if (work) {
                WaitForThreadpoolWorkCallbacks(work,TRUE);
                CloseThreadpoolWork(work);
            }
        }
        static void CALLBACK run(PTP_CALLBACK_INSTANCE, void* context, PTP_WORK) noexcept {
            auto& job = *static_cast<GalleryWorker*>(context);
            try { job.task->draw(job.result,job.tick); }
            catch (...) { job.result = {}; }
            job.task.reset();
            job.idle.store(true,std::memory_order_release);
        }
        bool ready() const { return idle.load(std::memory_order_acquire); }
        void submit(const std::shared_ptr<const GalleryStage>& stage, ULONGLONG at) {
            if (!work) work = CreateThreadpoolWork(run,this,nullptr);
            if (!work) return; // No pool available. Keep the synchronous path.
            task = stage;
            selection = stage;
            tick = at;
            idle.store(false,std::memory_order_relaxed);
            SubmitThreadpoolWork(work);
        }
    } gallery_worker;

    bool gallery_ready() const {
        return gallery_stage && gallery_worker.ready() && GalleryClock::now() >= gallery_due;
    }

    void remaster_gallery(RemasterKey key, ULONGLONG) {
        namespace rm = openusm::remaster;
        using unlock_ui::UnlockScreen;
        auto& front = *frontend;
        auto& ui = *front.unlock;
        rm::Gallery page_view;
        if (!remaster_controller()) page_view.previous_key = L"Q", page_view.next_key = L"E";
        page_view.tabs = {L"Personajes",L"Trajes",L"Portadas",L"Lugares",L"Ilustraciones",L"Extras"}; // collector
        const auto screen = ui.screen == UnlockScreen::ConceptImages ? UnlockScreen::ConceptArt : ui.screen;
        const auto tab = std::find(kRemasterTabs.begin(),kRemasterTabs.end(),screen);
        page_view.tab = tab == kRemasterTabs.end() ? 0 : static_cast<std::size_t>(tab-kRemasterTabs.begin());
        page_view.columns = remaster_columns(screen,ui.costume_wheel.at.count);
        page_view.notice = rm::sentence(rm::latin(openusm::ui::tr_menu(ui.notice)));
        page_view.hints = remaster_hints({{L"B",L"Volver"}});
        const auto locked_name = remaster_text(unlock_ui::kTextLocked);
        const auto count = [&](std::size_t selected, std::size_t all) { return std::to_wstring(selected+1)+L" / "+std::to_wstring(all); };
        const UnlockModel* model = nullptr;
        switch (ui.screen) {
        case UnlockScreen::Characters: {
            page_view.selected = ui.char_wheel.at.selected;
            for (std::size_t i = 0; i < unlock_ui::kCharacterCount; ++i) {
                const bool open = unlock_ui::character_unlocked(ui.state,i);
                page_view.tiles.push_back({open ? remaster_picture(ui.chars,std::string("u_char_main_icon|")+unlock_ui::kCharacterIcons[i],2) : nullptr,!open});
            }
            const bool open = !page_view.tiles[page_view.selected].locked;
            page_view.name = open ? remaster_name(unlock_ui::kTextFirstCharacter+static_cast<unsigned>(page_view.selected)) : locked_name;
            page_view.big_locked = !open;
            const auto& note = kCharacterNotes[page_view.selected];
            if (open) page_view.facts = {{L"Identidad",note.identity},{L"Grupo",note.group}};
            page_view.info = open ? note.text : L"Se abre la primera vez que te cruzas con este personaje. Avanza en la historia.";
            page_view.counter = count(page_view.selected,unlock_ui::kCharacterCount);
            if (open) model = ui.model.get();
            break;
        }
        case UnlockScreen::Costumes: {
            using Style = rm::Tile::Style;
            using Goal = unlock_ui::CostumeGoal;
            constexpr Style palette[] = {Style::Arachnoman,Style::Peter,Style::Hood,Style::Classic,Style::Black,Style::Wrestling};
            static_assert(std::size(palette) == unlock_ui::kCostumeCount);
            page_view.form = rm::Gallery::Form::Suits;
            page_view.rows = ui.costume_wheel.at.count>15 ? 4 : 3;
            page_view.selected = ui.costume_wheel.at.selected;
            // The applied library, not pending manager edits, drives the suit grid.
            auto& summary = page_view.suit_mods;
            summary.safe_mode = options.no_mods;
            const auto live = openusm::mods::snapshot();
            for (const auto& entry : live->library.entries) {
                const auto& m = entry.mod;
                if (m.mode != "add" && (m.character.empty() || (m.type != "skin" && m.type != "model"))) continue;
                if (entry.broken()) ++summary.errors;
                else if (!entry.active()) ++summary.disabled;
                else if (m.mode == "add") ++summary.enabled;
                else ++summary.replacements;
            }
            const auto worn = remaster_worn(options.hero_costume,ui.outfits);
            const auto* extra = ui.outfit(page_view.selected);
            const bool venom = extra && extra->hero == "venom";
            page_view.theme = venom ? rm::Theme::Venom : rm::Theme::Spider;
            const auto active = venom ? worn.venom : worn.spider;
            const auto name = [&](std::size_t index) {
                if (const auto* outfit = ui.outfit(index)) {
                    if (!outfit->id.empty()) return rm::latin(outfit->name);
                    return openusm::ui::tr(outfit->emblem ? L"Venom con emblema" : L"Venom original");
                }
                if (index == 3) return openusm::ui::tr(L"Traje clásico");
                if (index == 1) return remaster_name(unlock_ui::kTextFirstCostume+1);
                return remaster_text(unlock_ui::kTextFirstCostume+static_cast<unsigned>(index));
            };
            // Save slots and mod indices never move. Only resolve images for
            // visible rows and the two heroes' active costumes.
            page_view.tiles.resize(ui.costume_wheel.at.count);
            const auto first = page_view.first_row()*page_view.columns;
            for (std::size_t i = 0; i < page_view.tiles.size(); ++i) {
                auto& tile = page_view.tiles[i];
                const bool stock = i < unlock_ui::kCostumeCount;
                tile.locked = stock && !ui.state.costume(i) && !(i == 3 && worn.spider == i);
                tile.equipped = !tile.locked && worn.has(i);
                if (!tile.equipped && (i < first || i >= first+page_view.rows*page_view.columns)) continue;
                tile.label = tile.locked ? locked_name : name(i);
                if (tile.locked) continue;
                tile.image = remaster_suit_portrait(i);
                if (stock) {
                    tile.style = palette[i];
                    if (!tile.image) tile.image = remaster_picture(ui.costumes,std::string("u_cost_main_icon|")+unlock_ui::kCostumeIcons[i],2);
                } else {
                    auto& variant = ui.outfits[i-unlock_ui::kCostumeCount];
                    tile.mod = !variant.id.empty();
                    if (variant.id.empty() && variant.hero == "venom")
                        tile.style = variant.emblem ? Style::Emblem : Style::Venom;
                    if (!tile.image) {
                        mods_make_thumbnail(ui,variant);
                        tile.image = variant.icon();
                    }
                }
            }
            if (active < page_view.tiles.size() && page_view.tiles[active].equipped) {
                page_view.worn_index = active;
                page_view.worn_name = page_view.tiles[active].label;
            }
            const auto& tile = page_view.tiles[page_view.selected];
            page_view.counter = count(page_view.selected,page_view.tiles.size());
            page_view.big_locked = tile.locked;
            page_view.name = tile.label;
            if (tile.locked) {
                const auto label = [](Goal goal) {
                    switch (goal) {
                    case Goal::Story: return L"Completa la historia";
                    case Goal::Events: return L"Eventos de ciudad";
                    case Goal::Tokens: return L"Fichas recogidas";
                    case Goal::CombatTours: return L"Recorridos de combate";
                    case Goal::Races: return L"Carreras de acrobacias";
                    case Goal::TorchRace: return L"Carrera 3 de Johnny Storm";
                    }
                    return L"";
                };
                for (const auto& g : unlock_ui::costume_requirements(page_view.selected,ui.suit_progress)) {
                    const auto value = g.met() ? g.target : g.value > 0 ? g.value : 0.0f;
                    page_view.requirements.push_back({label(g.kind),static_cast<int>(value),static_cast<int>(g.target)});
                }
            } else {
                page_view.badge = tile.equipped ? L"EQUIPADO" : L"DISPONIBLE";
                if (!tile.equipped && (front.in_game || options.remaster_edition))
                    page_view.wear = {remaster_controller() ? L"A" : L"Enter",L"Equipar"};
                model = ui.model.get();
                if (!model) page_view.big = tile.image;
                if (model) {
                    using View = UnlockablesUi::SuitView;
                    page_view.turn = {remaster_controller() ? L"X" : L"R",ui.suit_view == View::Spin ? L"Ver espalda" :
                                      ui.suit_view == View::Back ? L"Ver frente" : L"Giro automático"};
                }
            }
            break;
        }
        case UnlockScreen::LimitedEdition: { // audio & video collection
            page_view.rows=4;
            page_view.selected=ui.bonus_wheel.at.selected;
            page_view.big=openusm::mods::snapshot()->image("ui",openusm::retail_hash("collector"),""); // MODS: optional gallery poster
            for (const auto& item : kCollectorBonus) page_view.track_names.push_back(rm::latin(item.label));
            page_view.name=rm::latin(kCollectorBonus[page_view.selected].label);
            page_view.counter=count(page_view.selected,page_view.track_names.size());
            page_view.badge=L"EDICI\u00d3N COLECCIONISTA";
            page_view.info=L"Stan Lee, biograf\u00edas, trucos, G4 y el tr\u00e1iler de X-Men. Si falta el video se reproduce el audio de PC.";
            page_view.hints=remaster_hints({{L"A",ui.bonus==page_view.selected?L"Detener":L"Reproducir"},{L"B",L"Volver"}});
            break;
        }
        case UnlockScreen::Covers: {
            page_view.form = rm::Gallery::Form::Covers;
            page_view.rows = 6;
            page_view.selected = ui.cover_wheel.at.selected;
            for (std::size_t i = 0; i < unlock_ui::kCoverCount; ++i) {
                const bool open = ui.state.cover(i);
                page_view.tiles.push_back({open ? remaster_picture(ui.covers,std::string("u_cov_main_cover|")+unlock_ui::kCoverFiles[i],1) : nullptr,!open});
            }
            const bool open = !page_view.tiles[page_view.selected].locked;
            page_view.big_locked = !open;
            if (open) page_view.big = remaster_picture(ui.covers,std::string("u_cov_main_cover|")+unlock_ui::kCoverFiles[page_view.selected],2.5f);
            page_view.name = open ? L"Portada "+std::to_wstring(page_view.selected+1) : locked_name;
            page_view.counter = count(page_view.selected,unlock_ui::kCoverCount);
            break;
        }
        case UnlockScreen::Landmarks: {
            page_view.form = rm::Gallery::Form::Wide;
            page_view.rows = 5;
            page_view.selected = ui.landmark_wheel.at.selected;
            const auto quad = [](std::size_t i) { return std::string("u_land_main_window_detail_01|u_i_full_")+unlock_ui::kLandmarkFiles[i]; };
            for (std::size_t i = 0; i < unlock_ui::kLandmarkCount; ++i) {
                const bool open = ui.state.landmark_on(i);
                page_view.tiles.push_back({open ? remaster_picture(ui.landmarks,quad(i),1) : nullptr,!open});
            }
            const bool open = !page_view.tiles[page_view.selected].locked;
            page_view.big_locked = !open;
            if (open) page_view.big = remaster_picture(ui.landmarks,quad(page_view.selected),2.25f);
            page_view.name = open ? remaster_name(unlock_ui::kTextFirstLandmark+static_cast<unsigned>(page_view.selected)) : locked_name;
            page_view.counter = count(page_view.selected,unlock_ui::kLandmarkCount);
            break;
        }
        case UnlockScreen::ConceptArt: {
            page_view.form = rm::Gallery::Form::Wide;
            page_view.rows = 5;
            page_view.selected = ui.concept_wheel.at.selected;
            const auto quad = [](std::size_t i) {
                char name[80];
                std::snprintf(name,sizeof(name),"u_conartA_main_window_detail_01|u_i_conarta_full_%02zu",i+1);
                return std::string(name);
            };
            for (std::size_t i = 0; i < unlock_ui::kConceptCount; ++i) {
                const bool open = ui.state.concept_on(i);
                page_view.tiles.push_back({open ? remaster_picture(ui.concept_art,quad(i),1) : nullptr,!open});
            }
            const bool open = !page_view.tiles[page_view.selected].locked;
            page_view.big_locked = !open;
            if (open) page_view.big = remaster_picture(ui.concept_art,quad(page_view.selected),2.25f);
            page_view.name = open ? remaster_text(unlock_ui::kTextFirstMission+static_cast<unsigned>(page_view.selected)) : locked_name;
            page_view.counter = count(page_view.selected,unlock_ui::kConceptCount);
            if (open) page_view.hints = remaster_hints({{L"A",L"Ver bocetos"},{L"B",L"Volver"}});
            break;
        }
        case UnlockScreen::ConceptImages: {
            page_view.form = rm::Gallery::Form::Wide;
            page_view.rows = 5;
            page_view.selected = ui.concept_image;
            const auto quad = [&](std::size_t i) { return "u_conartb_main_window_detail_03|"+ui.concept_textures[i]; };
            for (std::size_t i = 0; i < ui.concept_textures.size(); ++i)
                page_view.tiles.push_back({remaster_sketch(quad(i),1),false});
            if (page_view.selected < ui.concept_textures.size()) page_view.big = remaster_sketch(quad(page_view.selected),2.25f);
            page_view.name = remaster_text(unlock_ui::kTextFirstMission+static_cast<unsigned>(ui.concept_mission));
            page_view.info = L"Bocetos del equipo del juego.";
            page_view.counter = count(page_view.selected,std::max<std::size_t>(1,ui.concept_textures.size()));
            break;
        }
        default: break;
        }
        key.add(static_cast<int>(ui.screen)).add(page_view.previous_key).add(page_view.selected).add(page_view.name).add(page_view.notice).add(page_view.hints).add(width).add(height)
           .add(model ? 1 : 0);
        key.add(page_view.badge).add(page_view.worn_name).add(page_view.worn_index).add(page_view.wear.key).add(page_view.turn.label);
        if (ui.screen == UnlockScreen::Costumes) {
            const auto& summary = page_view.suit_mods;
            key.add(summary.enabled).add(summary.disabled).add(summary.errors).add(summary.replacements).add(summary.safe_mode);
        }
        for (const auto& goal : page_view.requirements) key.add(goal.value).add(goal.target);
        for (const auto& item : page_view.tiles) {
            key.add(static_cast<int>(item.locked)).add(static_cast<int>(item.equipped));
            if (ui.screen == UnlockScreen::Costumes) key.add(item.image).add(item.label).add(item.mod);
        }
        const bool fresh = key.s != remaster_front_key ||
            (model && (!gallery_stage || gallery_stage->model.get() != model));
        if (fresh) {
            auto& paint = remaster_paint();
            paint.begin(width,height);
            paint.gallery(page_view);
            remaster_page_zones = paint.zones();
            gallery_stage.reset();
            if (model)
                gallery_stage = std::make_shared<GalleryStage>(ui.model,paint.finish(),mods_rows,ui);
            else remaster_frame = paint.finish();
        } else if (!gallery_ready()) return;
        if (model) {
            // Never present an empty first frame or a result for an old
            // selection, size, or mod set. No UI or GPU calls on the worker.
            const bool available = gallery_worker.ready();
            if (!fresh && available && gallery_worker.selection.lock() == gallery_stage &&
                !gallery_worker.result.rgba.empty())
                std::swap(remaster_frame,gallery_worker.result);
            else
                gallery_stage->draw(remaster_frame,gallery_stage->pose_tick(GalleryClock::now()));
            // Keep the 30 Hz phase independent of the host presentation rate.
            // Skip missed slots rather than replaying them after a stall.
            constexpr auto period = std::chrono::nanoseconds(1000000000/30);
            const auto shown = GalleryClock::now();
            if (fresh) gallery_due = shown;
            const auto slots = 1+(shown-gallery_due)/period;
            gallery_due += std::chrono::duration_cast<GalleryClock::duration>(period*slots);
            if (available) gallery_worker.submit(gallery_stage,gallery_stage->pose_tick(gallery_due));
        }
        ++gallery_uploads;
        upload_overlay(remaster_frame);
        remaster_front_key = std::move(key.s);
    }
    GalleryClock::time_point gallery_due{};
    std::size_t gallery_uploads = 0;

    // ----- input ---------------------------------------------------------------------
    // Keys of the remastered layouts. nullopt leaves the key to the viewer.
    std::optional<bool> remaster_front_input(WPARAM key) {
        using openusm::world::pause::Button;
        using openusm::world::pause::Menu;
        using unlock_ui::UnlockScreen;
        if (wipe.then) return true;  // the shadow is carrying an action out
        if (!remaster()) return std::nullopt;
        auto& front = *frontend;
        const bool previous = key == 'Q', next = key == 'E';
        if (front.page == FrontPage::Exit && (key == VK_LEFT || key == VK_RIGHT)) return front_key(key == VK_LEFT ? VK_UP : VK_DOWN);
        if (front.page == FrontPage::Options && key == VK_RIGHT) return front_key(VK_RETURN);
        if (front.page == FrontPage::Pause && front.pause_menu.active() == Menu::SaveLoad &&
            front.save_menu_open && front.save_menu.dialog_visible() && (key == VK_LEFT || key == VK_RIGHT)) {
            remaster_focus_save_answer(key == VK_LEFT ? 0 : 1);
            return true;
        }
        if (!front.binding_capture && (previous || next) &&
            (front.page == FrontPage::Audio || front.page == FrontPage::Controls || front.page == FrontPage::Graphics || front.page == FrontPage::Game ||
             front.page == FrontPage::Interfaces)) {
            const auto n = kRemasterGroups.size();
            remaster_open_group((remaster_group+(next ? 1 : n-1))%n);
            return true;
        }
        if (front.in_game && front.page == FrontPage::Pause && (previous || next) &&
            (front.pause_menu.active() == Menu::Status || front.pause_menu.active() == Menu::MessageLog)) {
            front.pause_menu.start_transition(front.pause_menu.active() == Menu::Status ? 7 : 3);
            front.dirty = true;
            return true;
        }
        if (!unlock_shown())
            return std::nullopt;
        auto& ui = *front.unlock;
        // The sketches still display the gallery tabs, with Concept Art active.
        if (ui.screen == UnlockScreen::Costumes && key == 'R' && ui.model) {
            using View = UnlockablesUi::SuitView;
            ui.suit_view = ui.suit_view == View::Spin ? View::Back :
                           ui.suit_view == View::Back ? View::Front : View::Spin;
            unlock_sound(unlock_ui::kSoundScroll);
            front.dirty = true;
            return true;
        }
        if ((previous || next) && ui.screen == UnlockScreen::ConceptImages) ui.screen = UnlockScreen::ConceptArt;
        if (ui.screen == UnlockScreen::ConceptImages) {
            const auto count = ui.concept_textures.size();
            const std::size_t step = key == VK_UP || key == VK_DOWN ? 3 : 1;
            if ((key == VK_LEFT || key == VK_UP) && ui.concept_image >= step) ui.concept_image -= step;
            else if ((key == VK_RIGHT || key == VK_DOWN) && ui.concept_image+step < count) ui.concept_image += step;
            else return std::nullopt;
            front.dirty = true;
            unlock_sound(unlock_ui::kSoundScroll);
            return true;
        }
        if (ui.screen == UnlockScreen::Root) ui.screen = UnlockScreen::Characters;
        if (previous || next) {
            const auto at = static_cast<std::size_t>(std::find(kRemasterTabs.begin(),kRemasterTabs.end(),ui.screen)-kRemasterTabs.begin());
            ui.screen = kRemasterTabs[(at+(next ? 1 : kRemasterTabs.size()-1))%kRemasterTabs.size()];
        } else if (key == VK_LEFT || key == VK_RIGHT || key == VK_UP || key == VK_DOWN) {
            auto& at = ui.wheel().at;
            const auto step = key == VK_UP || key == VK_DOWN ? remaster_columns(ui.screen,at.count) : 1;
            const bool back = key == VK_LEFT || key == VK_UP;
            if (back ? at.selected < step : at.selected+step >= at.count) {
                if (back || at.selected+1 >= at.count || step == 1) return true;
                at.selected = at.count-1;
            } else at.selected = back ? at.selected-step : at.selected+step;
        } else if (key == VK_ESCAPE || key == VK_BACK) {
            ui.screen = UnlockScreen::Root;  // the retail root's back leaves the screens
            return std::nullopt;
        } else return std::nullopt;
        ui.notice.clear();
        unlock_sound(unlock_ui::kSoundScroll);
        unlock_sync_model();
        front.dirty = true;
        return true;
    }
    void remaster_open_group(std::size_t group) {
        remaster_group = group;
        front_show(kRemasterGroups[group].page);
        audio.play("ALIASED_SOUND_FE_MM_LRSCROLL",1,0,1,AudioLayer::Interface);
    }
    // The mouse on a slider's track: the value goes where the pointer is, and
    // follows it until the button is up.
    std::optional<std::size_t> remaster_drag;
    void remaster_slide(float x) {
        auto& front = *frontend;
        const auto rows = front_rows();
        const auto track = std::find_if(remaster_zones.begin(),remaster_zones.end(),[&](const auto& z) {
            return z.id == openusm::remaster::kSliderZone+static_cast<int>(*remaster_drag); });
        if (track == remaster_zones.end() || *remaster_drag >= rows.size()) return;
        using P = openusm::remaster::Painter;
        const float at = std::clamp(((x-track->left)/(track->right-track->left)*(P::kTrack+2*P::kTrackPast)-P::kTrackPast)/P::kTrack,0.0f,1.0f);
        const auto set = [&](unsigned& value, float most) {
            const auto now = static_cast<unsigned>(std::lround(at*most));
            front.dirty |= now != value;
            value = now;
        };
        switch (rows[*remaster_drag].action) {
        case FrontAction::MouseSensitivity: set(options.mouse_sensitivity,100); break;
        case FrontAction::Sound: set(front.sound,10); break;
        case FrontAction::Music: set(front.music,10); break;
        default: return;
        }
        audio.set_gains(static_cast<float>(front.sound)/10,static_cast<float>(front.music)/10);
    }
    void remaster_let_go() {
        if (std::exchange(remaster_drag,std::nullopt)) save_graphics_settings();
    }
    bool remaster_mouse(int x, int y, bool click) {
        using openusm::world::pause::Menu;
        auto& front = *frontend;
        if (front.binding_capture || wipe.then) return true;
        const auto fx = static_cast<float>(x), fy = static_cast<float>(y);
        if (remaster_drag && !click) {
            remaster_slide(fx);
            return true;
        }
        const auto hit = std::find_if(remaster_zones.rbegin(),remaster_zones.rend(),[&](const auto& z) {
            return fx >= z.left && fx < z.right && fy >= z.top && fy < z.bottom; });
        if (front.page == FrontPage::Title || front.page == FrontPage::Legal || front.page == FrontPage::Intro) {
            if (click) front_key(VK_RETURN);
            return true;
        }
        if (hit == remaster_zones.rend()) return true;
        int id = hit->id;
        if (id == openusm::remaster::kPreviousTabZone || id == openusm::remaster::kNextTabZone) {
            if (click) front_key(id == openusm::remaster::kPreviousTabZone ? 'Q' : 'E');
            return true;
        }
        if (front.page == FrontPage::Unlockables || (front.in_game && front.page == FrontPage::Pause)) {
            if (!click) return true;
            const auto active = front.page == FrontPage::Unlockables ? Menu::Unlockables : front.pause_menu.active();
            if (active == Menu::Unlockables && front.unlock) {
                auto& ui = *front.unlock;
                if (id == openusm::remaster::kWearSuitZone || id == openusm::remaster::kTurnSuitZone) {
                    if (ui.screen == unlock_ui::UnlockScreen::Costumes)
                        front_key(id == openusm::remaster::kWearSuitZone ? VK_RETURN : 'R');
                    return true;
                }
                if (id == openusm::remaster::kWornSuitZone) {
                    if (ui.screen != unlock_ui::UnlockScreen::Costumes) return true;
                    const auto* outfit = ui.outfit(ui.costume_wheel.at.selected);
                    const auto worn = remaster_worn(options.hero_costume,ui.outfits);
                    id = static_cast<int>(outfit && outfit->hero == "venom" ? worn.venom : worn.spider);
                    if (id == static_cast<int>(ui.costume_wheel.at.selected)) return true;
                }
                if (id >= 1000 && id < 1000+static_cast<int>(kRemasterTabs.size())) ui.screen = kRemasterTabs[static_cast<std::size_t>(id-1000)];
                else if (ui.screen == unlock_ui::UnlockScreen::ConceptImages) {
                    if (static_cast<std::size_t>(id) >= ui.concept_textures.size()) return true;
                    ui.concept_image = static_cast<std::size_t>(id);
                }
                else if (static_cast<std::size_t>(id) >= ui.wheel().at.count) return true;
                else if (ui.wheel().at.selected == static_cast<std::size_t>(id)) { front_key(VK_RETURN); return true; }
                else ui.wheel().at.selected = static_cast<std::size_t>(id);
                ui.notice.clear();
                unlock_sound(unlock_ui::kSoundScroll);
                unlock_sync_model();
                front.dirty = true;
            } else if ((active == Menu::Status || active == Menu::MessageLog) && id >= 1000) {
                if ((id == 1000) != (active == Menu::Status)) front_key('E');
            } else if (active == Menu::SaveLoad && front.save_menu_open) {
                auto& slots = front.save_menu;
                // A second click can arrive before the next frame replaces the slot hit boxes.
                if (slots.dialog_visible() != remaster_asked.has_value()) return true;
                if (slots.dialog_visible()) {
                    if (remaster_asked->right.empty() != (slots.buttons()[kSaveSingle] != 0)) return true;
                    if (!remaster_focus_save_answer(id)) return true;
                } else {
                    for (int i = 0; i < 3 && slots.cursor() != id; ++i) front_key(VK_DOWN);
                    if (slots.cursor() != id) return true;
                }
                front_key(VK_RETURN);
            } else if (active == Menu::Root) {
                if (front.pause_menu.dialog()) {
                    if ((id == 1) != front.pause_menu.dialog_okay()) front_key(VK_RIGHT);
                    front_key(VK_RETURN);
                } else {
                    for (int i = 0; i <= pause_ui::kRootSlots && front.pause_menu.selected() != id; ++i) front_key(VK_DOWN);
                    if (front.pause_menu.selected() == id) front_key(VK_RETURN);
                }
            }
            return true;
        }
        if (id >= openusm::remaster::kSliderZone) {
            id -= openusm::remaster::kSliderZone;
            if (click && front.page != FrontPage::Options) {
                front.selected = static_cast<std::size_t>(id);
                front.dirty = true;
                remaster_drag = front.selected;
                SetCapture(window);
                remaster_slide(fx);
                audio.play("ALIASED_SOUND_FE_MM_LRSCROLL",1,0,1,AudioLayer::Interface);
                return true;
            }
        }
        if (id >= 2000) {
            const auto group = static_cast<std::size_t>(id-2000);
            if (click) remaster_open_group(group);
            else if (front.page == FrontPage::Options && front.selected != group) {
                front.selected = group;  // its rows show beside it
                front.dirty = true;
                audio.play("ALIASED_SOUND_FE_MM_UDSCROLL",1,0,1,AudioLayer::Interface);
            }
            return true;
        }
        // A row of the highlighted category: into it, on that row.
        if (front.page == FrontPage::Options) {
            if (!click) return true;
            remaster_open_group(std::min(front.selected,kRemasterGroups.size()-1));
        }
        if (!click && static_cast<std::size_t>(id) == front.selected) return true;
        const auto rows = front_rows();
        if (static_cast<std::size_t>(id) >= rows.size() || front.target_slot) return true;
        if (front.selected != static_cast<std::size_t>(id)) {
            front.selected = static_cast<std::size_t>(id);
            front.dirty = true;
            if (!click) audio.play("ALIASED_SOUND_FE_MM_UDSCROLL",1,0,1,AudioLayer::Interface);
        }
        if (click && !remaster_side_click(rows[static_cast<std::size_t>(id)],id,(fx-hit->left)/(hit->right-hit->left))) front_key(VK_RETURN);
        return true;
    }
    // The arrows at the sides of a value and the bar of a slider, `at` along the
    // row (Painter::options draws them there).
    bool remaster_side_click(const FrontRow& row, int id, float at) {
        using Kind = openusm::remaster::Row::Kind;
        const auto shown = remaster_row(row,id);
        if (!row.enabled || !front_adjusts(row.action)) return false;
        constexpr float wide = 776, middle = (wide-190)/wide, edge = (wide-190-165)/wide;
        if (shown.kind == Kind::Value) {
            if (at < edge) return false;
            front_key(at < middle ? VK_LEFT : VK_RIGHT);
            return true;
        }
        if (shown.kind != Kind::Slider) return false;
        constexpr float start = (wide-400)/wide, length = 280/wide;
        if (at < start-0.03f) return true;
        const float wanted = std::clamp((at-start)/length,0.0f,1.0f);
        float now = shown.level;
        for (int i = 0; i < 40; ++i) {  // a step at a time, to the nearest one
            const auto one = front_rows().at(static_cast<std::size_t>(id));
            front_action(one,wanted > now ? 1 : -1,true);
            const float next = remaster_row(front_rows().at(static_cast<std::size_t>(id)),id).level;
            if (std::abs(next-wanted) >= std::abs(now-wanted)) {
                if (next != now) front_action(one,wanted > now ? -1 : 1,true);
                break;
            }
            now = next;
        }
        audio.play("ALIASED_SOUND_FE_MM_LRSCROLL",1,0,1,AudioLayer::Interface);
        return true;
    }

    // ----- the city behind the menus ----------------------------------------------------
    ULONGLONG remaster_world_next = 0;
    struct MenuSettle {
        unsigned fall = 360, idle = 24, batches = 0;
        ULONGLONG started = 0, reset_at = 0;
        double longest_ms = 0;
        StreamCost stream_before{};
        bool active = false;
    } menu_settle;
    bool remaster_world_page() const {
        const auto page = frontend->page;
        return (page != FrontPage::Loading || wipe_covering()) && page != FrontPage::Legal && page != FrontPage::Intro;
    }
    // Loads a free-roam city in the background and stands the hero in it: the
    // game runs (traffic, people, the hero's idle) without taking any input.
    void remaster_poll_world() {
        if (!frontend) return;
        auto& front = *frontend;
        if (front.in_game) return;
        if (!menu_city_enabled()) {
            if ((remaster_world || remaster_world_loading) && remaster_release_world()) {
                remaster_front_key.clear();
                front.dirty = true;
            }
            return;
        }
        if (remaster_world_failed || !ui_new(Part::Menus)) return;
        if (!city && !pending_city) {
            if (front.page == FrontPage::Loading || !remaster_world_page()) return;
            const auto launch = std::exchange(front.launch,FrontLaunch::FreeSpiderMan);
            const auto profile = std::exchange(front.active_profile,std::nullopt);
            begin_front_city_load(true,true);
            front.launch = launch;
            front.active_profile = profile;
            remaster_world_loading = true;
            return;
        }
        if (!remaster_world_loading || !remaster_world_page()) return;
        // Keep the previous menu image interactive during landing. A submenu
        // or a real launch can suspend or discard the incomplete preview.
        if (front.page != FrontPage::Title && front.page != FrontPage::Main) return;
        if (wipes_on() && (wipe.step == WipeStep::Cover || wipe.step == WipeStep::Reveal)) return;
        try {
            if (!menu_settle.active) {
                if (!pending_city || !pending_city->ready.load(std::memory_order_acquire) ||
                    !front_city_textures_ready(*pending_city)) return;
                auto load = std::move(pending_city);
                if (load->error) std::rethrow_exception(load->error);
                menu_settle.started = GetTickCount64();
                menu_settle.stream_before = g_stream_cost;
                city = std::move(load->result->second);
                apply_scene(std::move(load->result->first));
                options.city_time = load->options.city_time;
                box = false;
                keep_menu_music = true;
                reset_city();
                keep_menu_music = false;
                audio.play("FE_MUSIC_MAINMENU",1,0,1,AudioLayer::Music,true);
                menu_settle.active = true;
                menu_settle.reset_at = GetTickCount64();
                return;
            }
            // Keep exactly the same fixed simulation steps and no input.
            // GetTickCount64 has insufficient resolution for this budget.
            const auto start = std::chrono::steady_clock::now();
            const XINPUT_GAMEPAD idle{};
            remaster_world = true;
            for (unsigned i = 0; i < 12 && menu_settle.idle; ++i) {
                if (menu_settle.fall && !city->hero.body.grounded) --menu_settle.fall;
                else { menu_settle.fall = 0; --menu_settle.idle; }
                update_city(&idle);
                if (ms_since(start) >= 2.0) break;
            }
            ++menu_settle.batches;
            menu_settle.longest_ms = std::max(menu_settle.longest_ms,ms_since(start));
            if (menu_settle.idle) {
                remaster_world = false;
                return;
            }
            remaster_world_loading = false;
            menu_settle.active = false;
            remaster_world_next = 0;
            menu_skyline = {};
            city->menu_preview.reset();  // no stale predictions after the menu settles
            remaster_front_key.clear();
            front.dirty = true;
#ifdef OPENUSM_HAS_VULKAN
            render_view->invalidate_frozen_world();
#endif
            if (bench_series) {
                const auto landed = GetTickCount64();
                std::printf("TEST_MENU_WORLD frame=%zu missions=%d selected=%zu apply_reset_ms=%llu ticks_ms=%llu "
                            "loads=%zu disk_ms=%.3f decode_ms=%.3f\n",bench_series->frame.size(),
                            front.page == FrontPage::Missions ? 1 : 0,front.selected,
                            static_cast<unsigned long long>(menu_settle.reset_at-menu_settle.started),static_cast<unsigned long long>(landed-menu_settle.reset_at),
                            static_cast<std::size_t>(g_stream_cost.loads-menu_settle.stream_before.loads),
                            g_stream_cost.disk-menu_settle.stream_before.disk,g_stream_cost.decode-menu_settle.stream_before.decode);
            }
            std::printf("REMASTER_WORLD ready grounded=%d settle_ms=%llu\n",city->hero.body.grounded ? 1 : 0,
                        static_cast<unsigned long long>(GetTickCount64()-menu_settle.started));
            std::printf("REMASTER_SETTLE batches=%u longest_ms=%.3f\n",menu_settle.batches,menu_settle.longest_ms);
            menu_settle = {};
        } catch (const std::exception& error) {
            menu_settle = {};
            remaster_world_loading = remaster_world = keep_menu_music = false;
            city.reset();
            scene = {};
            remaster_world_failed = true;
            std::fprintf(stderr,"REMASTER_WORLD unavailable: %s\n",error.what());
        }
    }
    // Before a real launch: drops the menu world. False while its load runs.
    bool remaster_release_world() {
        const bool discard_preview = !menu_city_enabled() && (remaster_world || remaster_world_loading);
        if (remaster_world_loading) {
            if (pending_city && !pending_city->ready.load(std::memory_order_acquire)) return false;
            pending_city.reset();
            remaster_world_loading = false;
        }
        // Texts of the game that was running.
        remaster_sink.last_objective.clear();
        remaster_sink.log.clear();
        remaster_forget_tips();
        if (remaster_world || menu_settle.active) {
            menu_settle = {};
            remaster_world = false;
            city.reset();
            scene = {};
#ifdef OPENUSM_HAS_VULKAN
            vulkan_scene_dirty = true;
#endif
        }
#ifdef OPENUSM_HAS_VULKAN
        if (discard_preview && render_view) {
            release_scenery();
            if (!options.opengl) static_cast<openusm::render::VulkanViewport*>(render_view.get())->release_game_scene(); // [linux-port] Vulkan-only
        }
#endif
        return true;
    }
    void remaster_step_world() {
        update_city();
        if (city) city->hero.health = city->hero.max_health;
    }
    // In front of the hero, low, with him right of the menu; it drifts slowly.
    void remaster_camera(Vec& eye, Vec& direction, Vec& up, float& fov) const {
        const auto& hero = city->hero;
        const float t = static_cast<float>(GetTickCount64()%600000)*0.001f;
        const float angle = hero.facing+0.42f+0.10f*std::sin(t*6.2831853f/40), reach = 3.1f;
        const Vec out{std::sin(angle),0,std::cos(angle)};
        Vec target = hero.body.position;
        target[1] += 0.78f+0.05f*std::sin(t*6.2831853f/27);
        eye = {target[0]+out[0]*reach,target[1]-0.30f,target[2]+out[2]*reach};
        // Aim beside him: the camera's right is (-out.z, 0, out.x) seen from the eye.
        constexpr float side = 0.95f;
        direction = {target[0]+out[2]*side-eye[0],target[1]+0.12f-eye[1],target[2]-out[0]*side-eye[2]};
        up = {0,1,0};
        fov = 0.72f;
    }
    std::vector<FrontRow> interface_rows() const {
        const auto shown = interfaces();
        const auto yes = [&](bool on) { return frontend->text(on ? 238 : 239); };
        std::vector<FrontRow> rows{{std::string("TODAS LAS INTERFACES   ")+(shown.all() ? "NUEVAS" : shown.any() ? "PERSONALIZADO" : "ORIGINALES"),
                                    FrontAction::RemasterUi}};
        for (std::size_t i = 0; i < openusm::remaster::kParts.size(); ++i)
            rows.push_back({std::string(openusm::remaster::kParts[i].name)+"   "+(shown.on(static_cast<Part>(i)) ? "NUEVA" : "ORIGINAL"),
                            FrontAction::InterfacePart,i});
        rows.push_back({"SUBT" "\xCD" "TULOS   "+yes(options.subtitles),FrontAction::Subtitles});
        rows.push_back({"INDICADORES DE ENEMIGOS   "+yes(options.enemy_marks),FrontAction::EnemyMarks});
        rows.push_back({"VALORES DE F" "\xC1" "BRICA",FrontAction::InterfacesDefault});
        rows.push_back({"VOLVER",FrontAction::Back});
        return rows;
    }
    // A row of Options > Interfaces; `direction` 0 is Enter. It shows at once,
    // and the page stays open on the same row in either of its two looks.
    void interfaces_change(const FrontRow& row, int direction) {
        auto next = interfaces();
        if (row.action == FrontAction::InterfacesDefault) {
            next = {};
            options.subtitles = options.enemy_marks = true;
        } else if (row.action == FrontAction::InterfacePart) {
            const auto part = static_cast<Part>(row.value);
            next.set(part,!next.on(part));
        } else {  // from a mix: left the original ones, right or Enter the new ones
            const bool all_new = next.all() ? false : !next.any() || direction >= 0;
            next.bits = all_new ? Interfaces::kAll : 0;
        }
        options.interfaces = next;
        options.remaster_ui = true;
        // What the parts now retail had on screen.
        if (!ui_new(Part::Menus) && (remaster_world || remaster_world_loading)) static_cast<void>(remaster_release_world());
        if (!ui_new(Part::Messages)) remaster_forget_tips();
        remaster_front_key.clear();
        remaster_hud_key.clear();
        hud_state.reset();
        auto& front = *frontend;
        if (front.page != FrontPage::Interfaces) return;
        remaster_group = kInterfacesGroup;
        front_select([&](const FrontRow& one) { return one.action == row.action && one.value == row.value; });
        std::printf("INTERFACES new=%03x of %03x\n",options.interfaces.bits,Interfaces::kAll);
    }

    // --frontend-test --remaster-ui: walks the remastered menus and checks that
    // the same actions are reached. With --capture it leaves one picture each.
    void verify_remaster(const std::wstring& capture_file) {
        const auto frame = [&](std::wstring_view suffix) {
            auto target = std::filesystem::path(capture_file);
            if (!target.empty()) target.replace_filename(target.stem().wstring()+L"-"+std::wstring(suffix)+target.extension().wstring());
            if (!render(target.wstring())) fail("Could not present a remastered frame");
        };
        const auto expect = [](bool ok, const char* what) { if (!ok) fail(std::string("Remastered interface: ")+what); };
        // OPENUSM_HEADS=file:zoom:drop:side:yaw:bust;... tries framings, five a row.
        if (const auto* tries = std::getenv("OPENUSM_HEADS"); tries && *tries && !capture_file.empty()) {
            std::vector<RmImage> shots;
            std::stringstream list(tries);
            for (std::string one; std::getline(list,one,';');) {
                std::replace(one.begin(),one.end(),':',' ');
                std::stringstream words(one);
                std::string file;
                HeadLook look{};
                words >> file >> look.zoom >> look.drop >> look.side >> look.yaw >> look.bust;
                shots.push_back(remaster_head(file.c_str(),false,&look));
            }
            RmImage sheet;
            sheet.width = 5*448;
            sheet.height = static_cast<std::uint32_t>((shots.size()+4)/5*448);
            sheet.row_stride = sheet.width*4u;
            sheet.rgba.assign(sheet.row_stride*sheet.height,60);
            for (std::size_t i = 0; i < shots.size(); ++i)
                remaster_blend(sheet,shots[i],static_cast<int>(i%5*448),static_cast<int>(i/5*448));
            for (std::size_t i = 0; i < sheet.rgba.size(); i += 4) std::swap(sheet.rgba[i],sheet.rgba[i+2]);
            const D3DLOCKED_RECT pixels{static_cast<INT>(sheet.row_stride),sheet.rgba.data()};
            write_bmp(capture_file,sheet.width,sheet.height,pixels);
            return;
        }
        // Every bar's portrait, side by side.
        RmImage heads;
        heads.width = 7*448;
        heads.height = 2*448;
        heads.row_stride = heads.width*4u;
        heads.rgba.assign(heads.row_stride*heads.height,60);
        int slot = 0;
        for (const auto* gauge : {"hero_peter","hero_spiderman","hero_venom","boss_venom","boss_shocker","boss_rhino","boss_beetle",
                                  "boss_goblin","boss_sable","boss_wolverine","boss_electro_suit","boss_electro_nosuit","boss_carnage"}) {
            HudPanel empty;
            empty.art_id = gauge;
            const auto* head = remaster_portrait(empty,gauge[0] == 'b');
            expect(head != nullptr,"a health bar has no portrait");
            if (head) remaster_blend(heads,*head,slot%7*448,slot/7*448);
            ++slot;
        }
        if (!capture_file.empty()) {
            auto target = std::filesystem::path(capture_file);
            target.replace_filename(target.stem().wstring()+L"-portraits"+target.extension().wstring());
            for (std::size_t i = 0; i < heads.rgba.size(); i += 4) std::swap(heads.rgba[i],heads.rgba[i+2]);
            const D3DLOCKED_RECT pixels{static_cast<INT>(heads.row_stride),heads.rgba.data()};
            write_bmp(target.wstring(),heads.width,heads.height,pixels);
        }
        if (!set_display_size(kDisplay1080Width,kDisplay1080Height)) fail("Could not size the remastered test window");
        front_show(FrontPage::Legal);
        frame(L"legal");
        front_show(FrontPage::Title);
        frame(L"title");
        if (menu_city_enabled()) {
            const auto deadline = GetTickCount64()+60000;
            while (!remaster_world && !remaster_world_failed && GetTickCount64() < deadline) {
                render({});
                Sleep(5);
            }
            expect(remaster_world && pause_over_world() && !frontend->in_game,"the city did not appear behind the title");
            frame(L"title-city");
            const auto started = std::chrono::steady_clock::now();
            for (int i = 0; i < 60; ++i) render({});
            std::printf("REMASTER_TIME title_city_ms=%.2f\n",
                        std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-started).count()/60);
        }
        front_key(VK_RETURN);
        expect(frontend->page == FrontPage::Main,"start did not open the main menu");
        frame(L"main");
        const auto keyboard_key=remaster_front_key;
        for (const auto layout : {PromptLayout::Xbox,PromptLayout::PlayStation,PromptLayout::Nintendo}) {
            show_prompts(layout);
            const auto previous=remaster_front_key;
            frame(layout==PromptLayout::Xbox ? L"main-xbox" :
                  layout==PromptLayout::PlayStation ? L"main-ps" : L"main-nintendo");
            expect(previous!=remaster_front_key,"changing controller did not refresh menu icons");
        }
        show_prompts(PromptLayout::Keyboard);
        frame(L"main-keyboard");
        expect(!pad_prompts() && !keyboard_key.empty(),"keyboard prompt mode did not return");
        std::puts("CONTROLLER_PROMPTS_TEST xbox=1 playstation=1 nintendo=1 keyboard=1");
        const auto pick = [&](FrontAction action) {
            const auto rows = front_rows();
            const auto row = std::find_if(rows.begin(),rows.end(),[&](const auto& r) { return r.action == action; });
            expect(row != rows.end(),"a menu action is missing");
            frontend->selected = static_cast<std::size_t>(row-rows.begin());
            frontend->dirty = true;
        };
        pick(FrontAction::Exit);
        front_key(VK_RETURN);
        front_key(VK_RIGHT);
        expect(frontend->page == FrontPage::Exit && frontend->selected == 1,"the exit question did not move to NO");
        frame(L"exit");
        front_key(VK_RETURN);
        expect(frontend->page == FrontPage::Main,"NO did not return to the menu");
        pick(FrontAction::NewProfile);
        front_key(VK_RETURN);
        frame(L"new-profile");
        frontend->target_slot = 0;
        frontend->profile_name = "JUGADOR1";
        frontend->profile_letter = 3;
        frontend->dirty = true;
        frame(L"new-name");
        front_key(VK_ESCAPE);
        front_key(VK_ESCAPE);
        pick(FrontAction::Load);
        front_key(VK_RETURN);
        frame(L"load");
        front_key(VK_ESCAPE);
        pick(FrontAction::Credits);
        front_key(VK_RETURN);
        frontend->credit_scroll.advance(-420);
        frame(L"credits");
        front_key(VK_RETURN);
        const auto walk_options = [&](std::wstring prefix) {
            expect(frontend->page == FrontPage::Options && front_rows().size() == kRemasterGroups.size(),"the options do not list their categories");
            frame(prefix+L"options");
            front_key(VK_RETURN);
            expect(frontend->page == FrontPage::Audio,"the first category is not sound");
            const auto sound = frontend->sound;
            front_key(VK_LEFT);
            expect(frontend->sound+1 == sound,"the volume did not move");
            front_key(VK_RIGHT);
            std::size_t rows = 0;
            for (std::size_t i = 0; i < kRemasterGroups.size(); ++i) {
                expect(remaster_group == i && frontend->page == kRemasterGroups[i].page && !front_rows().empty(),"a category is wrong or empty");
                rows += front_rows().size();
                if (i == 1) verify_camera_inversion();
                if (i == 2) verify_mouse_slider(prefix,frame);
                if (frontend->page == FrontPage::Game) verify_swing_limit(prefix,frame);
                if (i == 3) { front_key(VK_DOWN); front_key(VK_DOWN); }
                frame(prefix+L"options-"+std::to_wstring(i));
                if (i == 0 || i == 3) {
                    // The mouse on the sides of a value and along a slider.
                    const auto press = [&](FrontAction action, float at) {
                        front_select([&](const FrontRow& one) { return one.action == action; });
                        render({});  // the list may have to move to show it
                        const auto shown = front_rows();
                        const auto row = std::find_if(shown.begin(),shown.end(),[&](const auto& one) { return one.action == action; });
                        expect(row != shown.end(),"a row to click is missing");
                        const auto zone = std::find_if(remaster_zones.begin(),remaster_zones.end(),[&](const auto& one) { return one.id == static_cast<int>(row-shown.begin()); });
                        expect(zone != remaster_zones.end(),"a row to click is not on screen");
                        const auto spot = *zone;
                        remaster_mouse(static_cast<int>(spot.left+(spot.right-spot.left)*at),static_cast<int>((spot.top+spot.bottom)/2),true);
                        SendMessageW(window,WM_LBUTTONUP,0,0);
                    };
                    if (i == 0) {
                        const auto before_click = frontend->sound;
                        press(FrontAction::Sound,(776-400+280*0.3f)/776);
                        expect(frontend->sound == 3,"the slider did not follow the mouse");
                        while (frontend->sound < before_click) front_key(VK_RIGHT);
                    } else {
                        const auto shown_time = [&] {
                            const auto shown = front_rows();
                            const auto row = std::find_if(shown.begin(),shown.end(),[](const auto& one) { return one.action == FrontAction::PictureTime; });
                            return row == shown.end() ? std::wstring{} : remaster_row(*row,0).value;
                        };
                        if (picture_level()) {
                            const auto hour = shown_time();
                            press(FrontAction::PictureTime,0.95f);
                            const auto next_hour = shown_time();
                            expect(!hour.empty() && next_hour != hour,"the right side of a value did not go to the next");
                            press(FrontAction::PictureTime,0.57f);
                            expect(shown_time() == hour,"the left side of a value did not go to the one before");
                        } else {
                            // The remastered UI can be paired with the original lighting.
                            const auto rows_now = front_rows();
                            expect(std::any_of(rows_now.begin(),rows_now.end(),[](const auto& row) {
                                return row.action == FrontAction::PictureTime && !row.enabled;
                            }),"time of day must be disabled with original lighting");
                        }
                        const auto far_level = std::exchange(options.draw_far,1u);
                        press(FrontAction::Reach,0.95f);
                        expect(options.draw_far == 2u,"the draw distance did not follow the mouse");
                        front_key(VK_LEFT);
                        expect(options.draw_far == 1u,"the draw distance did not follow the keys");
                        options.draw_far.reset();
                        frame(prefix+L"options-draw-far");
                        options.draw_far = far_level;
                    }
                }
                if (i == 2) {
                    for (int k = 0; k < 6; ++k) front_key(VK_DOWN);
                    front_key(VK_RETURN);
                    expect(frontend->binding_capture,"the key change did not wait for a key");
                    frame(prefix+L"options-key");
                    front_gamepad(XINPUT_GAMEPAD_START);
                    expect(!frontend->binding_capture && frontend->page == FrontPage::Controls,"cancelling the key change left the page");
                    for (int k = 0; k < 9; ++k) front_key(VK_DOWN);
                    frame(prefix+L"options-keys-end");
                }
                if (i+1 < kRemasterGroups.size()) front_key('E');
            }
            // Every retail row is reachable from some category.
            std::size_t retail = 0;
            for (const auto page : {FrontPage::Audio,FrontPage::Controls,FrontPage::Graphics,FrontPage::Interfaces,FrontPage::Game})
                for (const auto& row : retail_front_rows(page)) retail += row.action != FrontAction::Back;
            expect(rows == retail,"a retail option is not in any category");
            front_key(VK_ESCAPE);
            expect(frontend->page == FrontPage::Options && frontend->selected+1 == kRemasterGroups.size(),"back did not return to the category");
            std::printf("REMASTER_OPTIONS_TEST categories=%zu rows=%zu\n",kRemasterGroups.size(),rows);
        };
        pick(FrontAction::Options);
        front_key(VK_RETURN);
        walk_options(L"");
        front_key(VK_ESCAPE);
        expect(frontend->page == FrontPage::Main,"options did not return to the menu");
        options.unlock_all = true;
        front_show(FrontPage::Missions);
        refresh_front_overlay(GetTickCount64());
        const auto last_row = static_cast<int>(kRemasterRows-1);
        const auto hit = std::find_if(remaster_zones.begin(),remaster_zones.end(),
                                     [&](const auto& zone) { return zone.id == last_row; });
        expect(hit != remaster_zones.end(),"the mission list has no last visible row");
        const int hover_x = static_cast<int>((hit->left+hit->right)*0.5f);
        const int hover_y = static_cast<int>((hit->top+hit->bottom)*0.5f);
        for (int i = 0; i < 8; ++i) {
            front_mouse(hover_x,hover_y,false);
            refresh_front_overlay(GetTickCount64());
            expect(frontend->selected == kRemasterRows-1 && frontend->first == 0,
                   "hover moved the mission list under a stationary mouse");
        }
        front_key(VK_DOWN);
        expect(frontend->selected == kRemasterRows && frontend->first == 1,
               "keyboard navigation did not scroll the mission list");
        for (int i = 0; i < 3; ++i) front_wheel(-WHEEL_DELTA/4);
        expect(frontend->selected == kRemasterRows,"a fractional wheel event moved the mission list");
        front_wheel(-WHEEL_DELTA/4);
        expect(frontend->selected == kRemasterRows+1,"one wheel notch did not move one row");
        std::puts("MISSION_HOVER_TEST stable=1 keyboard_scroll=1 precision_wheel=1");
        front_show(FrontPage::Main);
        // The unlockables of the main menu, as saved and with everything open.
        for (const bool all : {false,true}) {
            options.unlock_all = all;
            pick(FrontAction::Unlockables);
            front_key(VK_RETURN);
            expect(frontend->page == FrontPage::Unlockables && unlock_shown(),"the unlockables did not open from the menu");
            const auto got = frontend->unlock->state.unlocked(0)+frontend->unlock->state.unlocked(3);
            expect(!all || got == unlock_ui::kCharacterCount+unlock_ui::kCoverCount,"something stayed locked");
            frame(all ? L"main-gallery-all" : L"main-gallery");
            front_gamepad(XINPUT_GAMEPAD_LEFT_SHOULDER);
            expect(frontend->unlock->screen == kRemasterTabs.back(),"LB did not wrap to Extras");
            front_gamepad(XINPUT_GAMEPAD_RIGHT_SHOULDER);
            expect(frontend->unlock->screen == kRemasterTabs.front(),"RB did not wrap to Characters");
            for (int i = 0; i < 4; ++i) { front_key('E'); if (all) frame(L"main-gallery-"+std::to_wstring(i+1)); }
            front_key(VK_ESCAPE);
            expect(frontend->page == FrontPage::Main,"the unlockables did not return to the menu");
        }
        options.unlock_all = false;
        const auto spoken = options.language;
        for (std::size_t i = 0; i < kLanguageNames.size(); ++i) {
            choose_language(static_cast<openusm::world::GameLanguage>(i));
            frame(L"main-language-"+std::to_wstring(i));
            pick(FrontAction::Options);
            front_key(VK_RETURN);
            frame(L"options-language-"+std::to_wstring(i));
            front_key(VK_ESCAPE);
        }
        choose_language(spoken);
        verify_notices(frame);
        frontend->launch_script = "s01_fathers_pride";
        front_launch(std::nullopt,FrontLaunch::Campaign);
        frame(L"loading");
        for (int i = 0; i < 4000 && !frontend->in_game; ++i) { render({}); Sleep(5); }
        expect(city && city->campaign && frontend->in_game && !remaster_world,"the mission did not start");
        skip_cut = true;
        render({});
        front_pause();
        settle_pause();
        frame(L"pause");
        using openusm::world::pause::Menu;
        const auto open = [&](int target, const wchar_t* name) {
            frontend->pause_menu.start_transition(target);
            settle_pause();
            frame(name);
            front_key(VK_ESCAPE);
            settle_pause();
            expect(frontend->pause_menu.active() == Menu::Root,"a pause page did not return");
        };
        front_key(VK_RETURN);
        settle_pause();
        expect(frontend->pause_menu.active() == Menu::Status,"the goals did not open");
        frame(L"pause-goals");
        front_key(VK_ESCAPE);
        settle_pause();
        open(4,L"pause-save");
        open(5,L"pause-load");
        open(7,L"pause-messages");
        for (int i = 0; i < 10 && frontend->pause_menu.selected() != 7; ++i) front_key(VK_DOWN);
        auto mission = pause_context();
        mission.in_mission = true;  // S01 cannot be saved, so it leaves without the question
        frontend->pause_menu.input(openusm::world::pause::Button::Cross,mission);
        for (int i = 0; i < 10; ++i) frontend->pause_menu.update(1.0f/30.0f,pause_context());
        expect(frontend->pause_menu.dialog(),"leaving the mission did not ask");
        frame(L"pause-exit");
        front_key(VK_ESCAPE);
        for (int i = 0; i < 10; ++i) frontend->pause_menu.update(1.0f/30.0f,pause_context());
        for (int i = 0; i < 10 && frontend->pause_menu.selected() != 3; ++i) front_key(VK_DOWN);
        front_key(VK_RETURN);
        walk_options(L"pause-");
        front_key(VK_ESCAPE);
        settle_pause();
        expect(frontend->page == FrontPage::Pause && frontend->pause_menu.active() == Menu::Root,"options did not return to the pause");
        openusm::world::pause::Context free_roam;
        free_roam.hero = 1;
        for (int i = 0; i < 10 && frontend->pause_menu.selected() != 5; ++i) front_key(VK_DOWN);
        frontend->pause_menu.input(openusm::world::pause::Button::Cross,free_roam);
        pause_drain();
        expect(frontend->unlock && frontend->pause_menu.active() == Menu::Unlockables,"the collection did not open");
        auto& ui = *frontend->unlock;
        expect(ui.screen == unlock_ui::UnlockScreen::Characters,"the collection did not open on the characters");
        for (auto& flag : ui.state.chars) flag = 1;
        for (auto& flag : ui.state.costumes) flag = 1;
        for (auto& flag : ui.state.landmark) flag = 1;
        for (auto& flag : ui.state.concept_art) flag = 1;
        for (std::size_t i = 0; i < ui.state.covers.size(); ++i) ui.state.covers[i] = i%4 == 3 ? 0.0f : 1.0f;
        for (int i = 0; i < 7; ++i) front_key(VK_DOWN);
        for (int i = 0; i < 3; ++i) front_key(VK_RIGHT);
        expect(ui.char_wheel.at.selected == 38 && ui.model,"the grid did not reach the chosen character");
        frame(L"gallery-characters");
        {
            CityGamepad pad;
            pad.sample({});
            XINPUT_GAMEPAD state{};
            state.wButtons = XINPUT_GAMEPAD_RIGHT_SHOULDER;
            front_gamepad(pad.sample(state).physical_pressed | XINPUT_GAMEPAD_DPAD_DOWN);
            expect(ui.screen == unlock_ui::UnlockScreen::Costumes,"a direction swallowed RB");
            front_gamepad(pad.sample(state).physical_pressed);
            expect(ui.screen == unlock_ui::UnlockScreen::Costumes,"held RB repeated");
            state.wButtons = XINPUT_GAMEPAD_LEFT_SHOULDER;
            front_gamepad(pad.sample(state).physical_pressed | XINPUT_GAMEPAD_DPAD_LEFT);
            expect(ui.screen == unlock_ui::UnlockScreen::Characters && ui.char_wheel.at.selected == 38,
                   "LB lost the selected character");
            const auto click_tab = [&](int id) {
                const auto& zones = remaster_zones;
                const auto tab = std::find_if(zones.begin(),zones.end(),[&](const auto& zone) { return zone.id == id; });
                expect(tab != zones.end(),"tab button has no hit box");
                front_mouse(static_cast<int>((tab->left+tab->right)/2),static_cast<int>((tab->top+tab->bottom)/2),true);
            };
            click_tab(openusm::remaster::kNextTabZone);
            expect(ui.screen == unlock_ui::UnlockScreen::Costumes,"next tab button did not open suits");
            click_tab(openusm::remaster::kPreviousTabZone);
            expect(ui.screen == unlock_ui::UnlockScreen::Characters,"previous tab button did not open characters");
        }
        ui.costume_wheel.at.selected = 0; // exercise a fixed route regardless of the equipped suit
        const wchar_t* names[]{L"gallery-costumes",L"gallery-covers",L"gallery-landmarks",L"gallery-concept"};
        for (const auto* name : names) {
            front_key('E');
            front_key(VK_RIGHT);
            if (std::wstring_view(name) == L"gallery-costumes") {
                front_key(VK_DOWN);
                const bool large=ui.costume_wheel.at.count>12;
                expect(ui.costume_wheel.at.selected == (large ? 6u : 5u),"the costume grid skipped a column");
                if (large) front_key(VK_LEFT);
                front_key(VK_LEFT);
                expect(ui.costume_wheel.at.selected == 4,"the costume grid moved wrong");
                // Test switching on the same tile, moving the cursor, then
                // returning to the tab without changing settings or save data.
                const auto original = options.hero_costume;
                const auto active = remaster_worn(original,ui.outfits);
                if (active.spider < unlock_ui::kCostumeCount) {
                    options.hero_costume = 4;
                    frontend->dirty = true;
                    frame(L"gallery-costumes-worn");
                    front_key(VK_LEFT);
                    front_key('Q');
                    front_key('E');
                    expect(ui.screen == unlock_ui::UnlockScreen::Costumes && ui.costume_wheel.at.selected == 3 &&
                           remaster_worn(options.hero_costume,ui.outfits).spider == 4,"lost worn suit on tab change");
                    frame(L"gallery-costumes-return");
                    options.hero_costume = original;
                    front_key(VK_RIGHT);
                }
                // A mod on either hero leaves the other hero's choice intact.
                std::vector<ModsOutfit> variants{{"test","Test","spiderman",true,{}},{"","Venom","venom",false,{}},
                                                {"test2","Test2","venom",false,{}}};
                const auto first_mod = unlock_ui::kCostumeCount;
                const auto mod_spider = remaster_worn(3,variants);
                expect(mod_spider.spider == first_mod && mod_spider.venom == first_mod+1,"wrong base Venom marker");
                variants[0].equipped = false;
                variants[2].equipped = true;
                const auto mod_venom = remaster_worn(3,variants);
                expect(mod_venom.spider == 3 && mod_venom.venom == first_mod+2,"wrong added costume marker");
            }
            frame(name);
        }
        front_key(VK_RETURN);
        expect(ui.screen == unlock_ui::UnlockScreen::ConceptImages,"the sketches did not open");
        front_key(VK_RIGHT);
        frame(L"gallery-sketches");
        front_gamepad(XINPUT_GAMEPAD_RIGHT_SHOULDER);
        expect(ui.screen == unlock_ui::UnlockScreen::LimitedEdition,"RB did not leave sketches for Extras");
        front_gamepad(XINPUT_GAMEPAD_LEFT_SHOULDER);
        expect(ui.screen == unlock_ui::UnlockScreen::ConceptArt,"LB did not return to Concept Art");
        front_key(VK_RETURN);
        expect(ui.screen == unlock_ui::UnlockScreen::ConceptImages,"the sketches did not reopen");
        std::puts("REMASTER_GALLERY_TEST shoulders=1 held=1 wrap=1 sketches=1 mouse=1");
        front_key(VK_ESCAPE);
        expect(ui.screen == unlock_ui::UnlockScreen::ConceptArt,"the sketches did not close");
        front_key(VK_ESCAPE);
        settle_pause();
        expect(frontend->pause_menu.active() == Menu::Root,"the collection did not return to the pause");
        pause_choose(FrontAction::Resume);
        expect(frontend->page != FrontPage::Pause,"the game did not resume");
        const auto play = [&](int frames) { for (int i = 0; i < frames || (i < 900 && city_fade()); ++i) { render({}); Sleep(5); } };
        play(20);
        frame(L"hud-s01-play");
        // HUD samples: hit trail, boss bar, texts and dialogs.
        auto& walk = *city;
        const auto hud = [&](const wchar_t* name) { hud_state.reset(); frame(name); };
        walk.hero.health = 82;
        hud(L"hud-hit");
        front_pause();
        settle_pause();
        pause_choose(FrontAction::ToMain);
        expect(!city && frontend->page == FrontPage::Main,"the mission did not return to the menu");
        front_launch(std::nullopt,FrontLaunch::FreeSpiderMan);
        for (int i = 0; i < 6000 && !frontend->in_game; ++i) { render({}); Sleep(5); }
        expect(city && city->roam && frontend->in_game,"free roam did not start");
        play(120);
        hud(L"hud-city");
        expect(remaster_map_shown,"the minimap is missing");
        front_pause();
        settle_pause();
        expect(pause_context().can_recover(),"no recovery in free roam");
        verify_photo_mode(capture_file);
        front_key(VK_UP);
        expect(frontend->pause_menu.selected() == pause_ui::kRootSlots-1,"Daily Bugle row skipped");
        frame(L"recovery-spider");
        front_key(VK_RETURN);
        const auto roof = openusm::world::vitals::respawn_point(false,2);
        expect(!front_overlay() && city->hero.body.position == Vec{roof.x,roof.y,roof.z},"recovery missed Daily Bugle");
        play(60);
        auto& script = *city->roam->state;
        const auto text = script.mission_text;
        script.mission_text = "Persigue a Johnny Storm por toda la ciudad";
        city->hero.health = city->hero.max_health/2;
        hud(L"hud-objective");
        // The wheel: the camera moves along its line and comes back.
        const auto reach = [&] {
            const auto& at = city->hero.body.position;
            const auto eye = camera_eye();
            return std::hypot(eye[0]-at[0],eye[1]-at[1],eye[2]-at[2]);
        };
        const auto settle_zoom = [&](float to) { chase_zoom = to; for (int i = 0; i < 90; ++i) { render({}); Sleep(5); } return reach(); };
        const float middle = settle_zoom(1), near_by = settle_zoom(0.55f);
        frame(L"zoom-near");
        const float far_off = settle_zoom(2.4f);
        frame(L"zoom-far");
        std::printf("REMASTER_ZOOM near=%.2f game=%.2f far=%.2f\n",static_cast<double>(near_by),static_cast<double>(middle),static_cast<double>(far_off));
        expect(near_by < middle*0.85f && far_off > middle*1.2f,"the wheel does not move the camera");
        settle_zoom(1);
        // Acknowledgments and questions both wait for a response.
        script.mission_text = text;
        script.dialog.reset();
        play(5);
        tips_test = true;
        script.dialog = ViewerMissionState::Dialog{"STREET SMARTS","Mant\xE9n pulsado ~square para golpear y encadena tres golpes para lanzar a tu rival.",false,0,{}};
        play(80);
        expect(script.dialog && !script.dialog->answer && cards[kAskCard].shown >= 1 && !cards[kTipCard].want,
               "the confirmation became a timed hint");
        frame(L"hud-confirm");
        SendMessageW(window,WM_KEYDOWN,VK_RETURN,1);
        play(2);
        expect(!script.dialog || script.dialog->answer,"Enter did not close the confirmation");
        script.dialog.reset();
        remaster_push_tip({L"Street Smarts",L"Press the jump button.",openusm::remaster::Sign::Info},true);
        play(80);
        expect(cards[kTipCard].shown >= 1 && !cards[kAskCard].want,"the passive hint did not come up");
        frame(L"hud-tip");
        script.dialog = ViewerMissionState::Dialog{"CARRERA","\xBFQuieres correr contra Johnny Storm?",true,0,{}};
        play(60);
        expect(cards[kAskCard].shown >= 1 && !cards[kTipCard].want,"the question did not come up");
        frame(L"hud-question");
        script.dialog.reset();
        remaster_forget_tips();
        play(60);
        expect(cards[kAskCard].shown <= 0,"the question did not leave");
        tips_test = false;
        // One shadow into the pause, and the other hero.
        wipe_test = true;
        // The hidden run skips wipes during play. Present the world once
        // with wipes on, so wipe_update sees that the previous pause ended.
        render({});
        front_pause();
        int sweeps = 0;
        for (int i = 0; i < 240; ++i) {
            const auto before = wipe.step;
            render({});
            sweeps += before != WipeStep::Cover && wipe.step == WipeStep::Cover;
            Sleep(6);
        }
        std::printf("REMASTER_PAUSE sweeps=%d\n",sweeps);
        expect(sweeps == 1,"the pause does not open with one sweep");
        wipe_test = false;
        settle_pause();
        for (int i = 0; i < 10 && frontend->pause_menu.selected() != 8; ++i) front_key(VK_DOWN);
        front_key(VK_RETURN);
        for (int i = 0; i < 10; ++i) frontend->pause_menu.update(1.0f/30.0f,pause_context());
        frame(L"pause-hero");
        const bool was_venom = city->venom;
        front_key(VK_RETURN);
        settle_pause();
        // The city script's toggle_hero(): fade, the other hero's city, fade.
        for (int i = 0; i < 6000 && !(frontend->in_game && city && city->venom != was_venom); ++i) { render({}); Sleep(5); }
        expect(city && frontend->in_game && city->venom != was_venom,"the hero did not change");
        play(40);
        std::printf("REMASTER_HERO venom=%d\n",city->venom ? 1 : 0);
        frame(L"hud-other-hero");
        for (const bool on : {false,true}) {
            options.remaster_ui = on;
            hud_state.reset();
            const auto started = std::chrono::steady_clock::now();
            for (int i = 0; i < 90; ++i) render({});
            const auto hud_started = std::chrono::steady_clock::now();
            for (int i = 0; i < 40; ++i) {
                hud_state.reset();
                yaw += 0.01f;
                prepare_s01_hud();
            }
            const auto stopped = std::chrono::steady_clock::now();
            std::printf("REMASTER_TIME remaster=%d gameplay_ms=%.2f hud_redraw_ms=%.2f\n",on ? 1 : 0,
                std::chrono::duration<double,std::milli>(hud_started-started).count()/90,
                std::chrono::duration<double,std::milli>(stopped-hud_started).count()/40);
        }
        std::puts("REMASTER_TEST menus=1 options=2 pause=1 collection=1 hud=1");
    }

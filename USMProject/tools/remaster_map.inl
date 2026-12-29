// Members of App: the city map (M) of the remastered interface. The game's
// ZoomMap keeps flying the camera over the real city and says what may be shown;
// this file shows it: own icons, a legend of filters, a clock of the hour.
// Every piece is painted once and kept by the GPU (Viewport::Stamp): a
// frame only moves them, and a panel repaints alone when what it says changes.

    using RmPin = openusm::remaster::Pin;
    struct RemasterMap {
        enum : std::size_t { kPage, kFilters, kClock, kPlace, kHeight, kTip, kCompass, kRing, kHints, kPins = 12 };
        struct Panel {
            std::wstring key;
            std::array<float,4> share{};  // middle x, y and size, in shares of the window
            std::vector<openusm::remaster::Zone> zones;
        };
        std::array<Panel,9> panels;
        std::array<unsigned,16> pin_pixels{};  // the size each icon was last painted at
        std::unique_ptr<openusm::remaster::Painter> paint;
        std::array<bool,openusm::world::zoom_map::kFilterCount> on{true,true,true,true,true,true,true,true,true,true};
        std::array<float,openusm::world::zoom_map::kFilterCount> seen{};
        bool started = false, focus = false, by_keys = false;
        std::size_t selected = 0;
        struct Start {
            openusm::world::zoom_map::Destination destination;
            float x, y;
        };
        std::vector<Start> starts;
        float hit_radius = 0;
        float shown = 0, repeat = 0, unused = 0;  // unused: seconds the mouse has been still
        double hours_left = 0;                    // milliseconds of the cycle still to pass
        int level = 0;                            // a level asked on the rail
        std::array<float,2> mouse{-1,-1};
        std::optional<std::array<float,2>> held_mouse;  // captures
        std::chrono::steady_clock::time_point at{}, pose_at{};
        openusm::world::zoom_map::Pose pose;
        bool probed = false;
    } rmap;

    void remaster_map_open() {
        rmap.started = rmap.focus = rmap.by_keys = false;
        rmap.shown = rmap.repeat = 0;
        rmap.unused = 100;
        rmap.selected = 0;
        rmap.starts.clear();
        rmap.level = 0;
        rmap.hours_left = 0;
        rmap.at = {};
        rmap.seen.fill(0);
    }
    // The map's camera moves 30 times a second; the picture follows it smoothly.
    openusm::world::zoom_map::Pose remaster_map_pose(const openusm::world::zoom_map::Pose& pose) {
        if (!ui_new(Part::Map) || options.hidden) return pose;
        const auto now = std::chrono::steady_clock::now();
        const float dt = std::chrono::duration<float>(now-rmap.pose_at).count();
        rmap.pose_at = now;
        if (dt > 0.3f) return rmap.pose = pose;
        const float k = 1-std::exp(-20*dt);
        for (std::size_t i = 0; i < 3; ++i) {
            rmap.pose.eye[i] += (pose.eye[i]-rmap.pose.eye[i])*k;
            rmap.pose.look[i] += (pose.look[i]-rmap.pose.look[i])*k;
        }
        rmap.pose.up = pose.up;
        return rmap.pose;
    }

    // ----- what it shows ----------------------------------------------------
    static RmPin remaster_map_pin(openusm::world::zoom_map::Icon icon) {
        using I = openusm::world::zoom_map::Icon;
        switch (icon) {
        case I::Hero: return RmPin::Hero;
        case I::Venom: return RmPin::Venom;
        case I::Citizen: return RmPin::Citizen;
        case I::Enemy: return RmPin::Enemy;
        case I::MissionStart: return RmPin::Mission;
        case I::MissionWaypoint: return RmPin::Goal;
        case I::RaceStart: return RmPin::Race;
        case I::RaceWaypoint: return RmPin::RaceGoal;
        case I::StormStart: return RmPin::Storm;
        case I::StormWaypoint: return RmPin::StormGoal;
        case I::Hospital: return RmPin::Hospital;
        case I::Boss: return RmPin::Boss;
        case I::Combat: return RmPin::Combat;
        case I::CombatWaypoint: return RmPin::CombatGoal;
        case I::MedalIndicator: break;
        }
        return RmPin::Dot;
    }
    std::wstring remaster_map_label(openusm::world::zoom_map::Filter filter) const {
        for (const auto& row : city->zoom_map.rows())
            if (row.filter == filter)
                if (const auto found = city->map_texts.find(row.text); found != city->map_texts.end() && !found->second.empty()) {
                    auto text = openusm::remaster::sentence(openusm::remaster::latin(found->second));
                    if (const auto name = text.find(L"johnny"); name != text.npos) text[name] = L'J';
                    if (const auto name = text.find(L" storm"); name != text.npos) text[name+1] = L'S';
                    return text;
                }
        // Kinds on the map that this legend does not list.
        static constexpr std::array names{L"Todos",L"Spider-Man",L"Ciudadano",L"Enemigo",L"Misi\u00f3n",L"Carrera",L"Carrera de Johnny Storm",
                                          L"Jefe",L"Hospital",L"Combate"};
        return names[static_cast<std::size_t>(filter)];
    }
    // get_neighborhood's four names (0x937010) at a point of the ground.
    std::wstring remaster_map_place(float x, float z) const {
        static constexpr std::array names{L"Queens",L"Uptown",L"Midtown",L"Downtown"};
        const auto& walk = *city;
        for (std::size_t i = 0; i < walk.districts.size() && i < walk.district_sin_ids.size(); ++i) {
            const auto name = static_cast<std::size_t>(openusm::world::vitals::neighborhood_of_district(walk.district_sin_ids[i]));
            if (name >= names.size() || (walk.district_flags[i]&0x22u)) continue;
            float dx = 0, dz = 0;
            for (const auto& axis : walk.districts[i].half_axes) { dx += std::abs(axis[0]); dz += std::abs(axis[2]); }
            if (std::abs(x-walk.districts[i].center[0]) <= dx && std::abs(z-walk.districts[i].center[2]) <= dz) return names[name];
        }
        return L"Nueva York";
    }
    // Where the line through a window pixel meets the streets.
    std::optional<std::array<float,2>> remaster_map_ground(float x, float y) const {
        const float nx = (2*x/static_cast<float>(std::max(1u,width))-1)/projection._11;
        const float ny = (1-2*y/static_cast<float>(std::max(1u,height)))/projection._22;
        const auto eye = camera_eye();
        const Vec way{view._11*nx+view._12*ny+view._13,view._21*nx+view._22*ny+view._23,view._31*nx+view._32*ny+view._33};
        if (way[1] > -0.05f) return std::nullopt;
        const float reach = (5-eye[1])/way[1];
        return std::array<float,2>{eye[0]+way[0]*reach,eye[2]+way[2]*reach};
    }
    bool remaster_map_story() const {
        return city->campaign || city->interior_return || (city->igc && city->igc->camera);
    }
    // The hour of the picture on a 24 hour clock: a turn of the cycle starts at 6:54.
    static constexpr float kMapDawn = 6.9f;
    float remaster_map_hour() const {
        const auto clock = light_hour();
        if (clock.own && clock.turn >= 0) return std::fmod(kMapDawn+24*clock.turn,24.0f);
        static constexpr std::array<float,4> hours{13,23.5f,15.5f,19.4f};  // day, night, rain, sunset
        return hours[std::min<std::size_t>(clock.to,3)];
    }
    void remaster_map_mode(unsigned mode) {
        if (!picture_level() || remaster_map_story() || mode < 1 || mode > 5) return;
        if (mode == 1 && options.picture_time != 1) {  // the cycle goes on from the hour on screen
            constexpr std::uint64_t whole = 1440000;
            const float turn = std::fmod(remaster_map_hour()-kMapDawn+24,24.0f)/24;
            picture_time_shift = static_cast<std::uint64_t>(turn*static_cast<float>(whole))+whole-GetTickCount64()%whole;
        }
        options.picture_time = mode;
        save_graphics_settings();  // as FrontAction::PictureTime does
        if (frontend) frontend->dirty = true;
        play_map_sound(openusm::world::zoom_map::kZoomSound);
    }
    void remaster_map_advance() {
        if (!picture_level() || remaster_map_story()) return;
        if (options.picture_time != 1) remaster_map_mode(1);
        rmap.hours_left = std::min(rmap.hours_left+60000.0,240000.0);  // one hour of the 24 minutes
    }
    void remaster_map_toggle(std::size_t row) {
        const auto& rows = city->zoom_map.rows();
        if (row == 1 || row >= rows.size()) return;  // the hero always shows
        auto& flag = rmap.on[static_cast<std::size_t>(rows[row].filter)];
        flag = !flag;
        if (!row) for (std::size_t i = 2; i < rows.size(); ++i) rmap.on[static_cast<std::size_t>(rows[i].filter)] = flag;
        play_map_sound(openusm::world::zoom_map::kZoomSound);
    }

    // ----- input ------------------------------------------------------------
    bool remaster_map_track(float x, float y) {
        const RemasterMap::Start* closest = nullptr;
        float best = rmap.hit_radius;
        for (const auto& start : rmap.starts) {
            const float away = std::hypot(start.x-x,start.y-y);
            if (away < best) closest = &start, best = away;
        }
        if (!closest || !city->zoom_map.toggle_destination(closest->destination)) return false;
        play_map_sound("FE_MM_ACCEPT");
        return true;
    }
    // One frame of the map's buttons before ZoomMap sees them. The legend is
    // ours; the camera, its levels and its limits stay the game's.
    void remaster_map_input(openusm::world::zoom_map::Input& input, const CityPadInput& pad, float seconds) {
        const auto& map = city->zoom_map;
        const auto press = [&](WORD button) { return (pad.physical_pressed & button) != 0; };
        input.close |= press(XINPUT_GAMEPAD_B);
        if (!rmap.focus && press(XINPUT_GAMEPAD_RIGHT_THUMB))
            remaster_map_track(static_cast<float>(width)*0.5f,static_cast<float>(height)*0.5f);
        if (press(XINPUT_GAMEPAD_RIGHT_SHOULDER)) remaster_map_advance();
        if (press(XINPUT_GAMEPAD_LEFT_SHOULDER)) remaster_map_mode(options.picture_time%5+1);
        if (std::exchange(input.legend,false)) {
            rmap.focus = !rmap.focus;
            play_map_sound(openusm::world::zoom_map::kZoomSound);
        }
        if (std::abs(input.pan_x)+std::abs(input.pan_y) > 0.2f) rmap.by_keys = true;
        if (rmap.focus) {
            const auto count = std::max<std::size_t>(1,map.rows().size());
            if (std::abs(input.pan_y) < 0.25f) rmap.repeat = 0;
            else if ((rmap.repeat -= seconds) <= 0) {
                rmap.selected = (rmap.selected+(input.pan_y < 0 ? 1 : count-1))%count;
                rmap.repeat = 0.2f;
            }
            if (std::exchange(input.zoom_in,false)) remaster_map_toggle(rmap.selected);
            input.pan_x = input.pan_y = 0;
        }
        if (rmap.level && map.open()) {
            if (rmap.level < map.level()) input.zoom_in = true;
            else if (rmap.level > map.level()) input.zoom_out = true;
            else rmap.level = 0;
        }
    }
    bool remaster_map_key(WPARAM key, bool again) {
        if (!ui_new(Part::Map) || !city || !city->zoom_map.open()) return false;
        auto& input = city->zoom_input;
        if (key == 'T') { if (!again || rmap.hours_left < 30000) remaster_map_advance(); }
        else if (key == 'R') { if (!again) remaster_map_mode(options.picture_time%5+1); }
        else if (key == VK_RETURN && !rmap.focus) {
            if (!again) remaster_map_track(static_cast<float>(width)*0.5f,static_cast<float>(height)*0.5f);
        }
        else if (key == VK_ADD || key == VK_OEM_PLUS) input.zoom_in |= !again && !rmap.focus;
        else if (key == VK_SUBTRACT || key == VK_OEM_MINUS) input.zoom_out |= !again && !rmap.focus;
        else return false;
        return true;
    }
    int remaster_map_zone(float x, float y) const {
        for (const auto which : {RemasterMap::kFilters,RemasterMap::kClock,RemasterMap::kPage})
            for (const auto& z : rmap.panels[which].zones)
                if (x >= z.left && x < z.right && y >= z.top && y < z.bottom) return z.id;
        return 0;
    }
    // True when a button of the map took the click; else it drags the city.
    bool remaster_map_click(int x, int y) {
        using P = openusm::remaster::Painter;
        const int id = remaster_map_zone(static_cast<float>(x),static_cast<float>(y));
        const bool legend = id >= P::kMapZoneFilter && id < P::kMapZoneMode;
        if (legend) remaster_map_toggle(static_cast<std::size_t>(id-P::kMapZoneFilter));
        else if (id == P::kMapZoneAdvance) remaster_map_advance();
        else if (id > P::kMapZoneMode && id <= P::kMapZoneMode+5) remaster_map_mode(static_cast<unsigned>(id-P::kMapZoneMode));
        else if (id == P::kMapZoneIn) city->zoom_input.zoom_in = true;
        else if (id == P::kMapZoneOut) city->zoom_input.zoom_out = true;
        else if (id > P::kMapZoneLevel && id <= P::kMapZoneLevel+4) rmap.level = id-P::kMapZoneLevel;
        else if (id || !remaster_map_track(static_cast<float>(x),static_cast<float>(y))) return false;
        if (!legend) rmap.focus = false;
        return true;
    }
    // Captures: OPENUSM_MAP="level [mouse x y (shares)] [east north (metres)] [legend 0/1]".
    void remaster_map_probe() {
        static const char* const asked = std::getenv("OPENUSM_MAP");
        auto& walk = *city;
        if (!asked || rmap.probed || presented < 10 || walk.zoom_map.active() || !zoom_map_allowed()) return;
        if (walk.roam && walk.roam->state->screen.opacity()) return;
        int level = 1, legend = 0;
        std::array<float,4> at{-1,-1,0,0};
        static_cast<void>(std::sscanf(asked,"%d %f %f %f %f %d",&level,&at[0],&at[1],&at[2],&at[3],&legend));
        open_zoom_map();
        rmap.probed = true;
        const auto run = [&](openusm::world::zoom_map::Input input, int frames) {
            for (int i = 0; i < frames; ++i) {
                walk.zoom_map.step(input,openusm::world::zoom_map::kFrame*1.01f,{-1,0,0},{0,0,-1});
                input = {};
            }
        };
        run({},150);
        for (int i = 1; i < level; ++i) {
            openusm::world::zoom_map::Input out;
            out.zoom_out = true;
            run(out,150);
        }
        openusm::world::zoom_map::Input drag;
        drag.drag_x = at[2]/static_cast<float>(std::max(1,level));
        drag.drag_y = at[3]/static_cast<float>(std::max(1,level));
        run(drag,4);
        rmap.focus = legend != 0;
        if (at[0] >= 0) rmap.held_mouse = {at[0],at[1]};
        std::printf("REMASTER_MAP level=%d height=%.1f at=%.1f,%.1f\n",walk.zoom_map.level(),static_cast<double>(walk.zoom_map.height()),
                    static_cast<double>(walk.zoom_map.pose().eye[0]),static_cast<double>(walk.zoom_map.pose().eye[2]));
    }

    // ----- the picture ------------------------------------------------------
    template<class Draw>
    void remaster_map_panel(std::size_t which, const std::array<float,4>& area, RemasterKey key, const Draw& draw) {
        auto& kept = rmap.panels[which];
        key.add(width).add(height);
        key.add(static_cast<int>(prompt_layout));
        rmap.paint->set_prompt_layout(prompt_layout);
        if (kept.key == key.s) return;
        kept.key = key.s;
        auto& paint = *rmap.paint;
        const auto at = paint.begin_area(width,height,area[0],area[1],area[2],area[3]);
        draw(paint);
        kept.zones = paint.zones();
        for (auto& z : kept.zones) {
            z.left += static_cast<float>(at[0]); z.right += static_cast<float>(at[0]);
            z.top += static_cast<float>(at[1]); z.bottom += static_cast<float>(at[1]);
        }
        const auto& image = paint.finish();
        const auto w = static_cast<float>(image.width), h = static_cast<float>(image.height);
        const auto ww = static_cast<float>(std::max(1u,width)), wh = static_cast<float>(std::max(1u,height));
        kept.share = {(static_cast<float>(at[0])+w/2)/ww,(static_cast<float>(at[1])+h/2)/wh,w/ww,h/wh};
        render_view->set_stamp(which,image);
    }
    // The page under it all depends on the window alone. It is the one large
    // picture here, so it is painted when the city starts, not when M is pressed.
    void remaster_map_page() {
#ifdef OPENUSM_HAS_VULKAN
        auto& kept = rmap.panels[RemasterMap::kPage];
        const auto size = std::to_wstring(width)+L"x"+std::to_wstring(height);
        if (kept.key == size) return;
        kept.key = size;
        if (!rmap.paint) rmap.paint = std::make_unique<openusm::remaster::Painter>();
        openusm::remaster::Map page;
        page.title = L"Mapa de Nueva York";
        rmap.paint->begin(width,height);
        rmap.paint->map(page);
        kept.zones = rmap.paint->zones();
        kept.share = {0.5f,0.5f,1,1};
        render_view->set_stamp(RemasterMap::kPage,rmap.paint->finish());
#endif
    }
    void remaster_map_frame() {
#ifdef OPENUSM_HAS_VULKAN
        namespace zm = openusm::world::zoom_map;
        namespace rm = openusm::remaster;
        using P = rm::Painter;
        auto& walk = *city;
        const auto& map = walk.zoom_map;
        const bool still = options.hidden;
        const auto now = std::chrono::steady_clock::now();
        const float dt = rmap.at.time_since_epoch().count() ? std::clamp(std::chrono::duration<float>(now-rmap.at).count(),0.0f,0.1f) : 0.0f;
        rmap.at = now;
        if (!rmap.started) {  // the HUD, its words and its cards, leaves in the same frame
            rmap.started = true;
            for (std::size_t i = 0; i <= kTipCard; ++i) render_view->set_card_pose(i,{});
            RmImage blank;
            blank.width = blank.height = 16;
            blank.row_stride = 64;
            blank.rgba.assign(16*64,0);
            upload_overlay(blank);
            remaster_hud_key.clear();
        }
        rmap.shown = std::clamp(rmap.shown+(map.open() ? dt/0.42f : -dt/0.24f),0.0f,1.0f);
        if (still) rmap.shown = map.open() ? 1.0f : 0.0f;
        if (rmap.hours_left > 0) {  // the hours run past instead of jumping
            const double pass = still ? rmap.hours_left : std::min(rmap.hours_left,static_cast<double>(dt)*150000);
            rmap.hours_left -= pass;
            picture_time_shift += static_cast<std::uint64_t>(std::llround(pass));
        }
        if (rmap.shown <= 0) return;

        const float ww = static_cast<float>(std::max(1u,width)), wh = static_cast<float>(std::max(1u,height));
        const float scale = std::min(ww/1920,wh/1080), left = (ww-1920*scale)/2, top = (wh-1080*scale)/2;
        const bool pad = remaster_controller();
        // The mouse, while it is what points; else the middle of the window.
        rmap.unused += dt;
        if (rmap.held_mouse) {
            rmap.mouse = {(*rmap.held_mouse)[0]*ww,(*rmap.held_mouse)[1]*wh};
            rmap.unused = 0;
        } else if (POINT cursor{}; !still && GetForegroundWindow() == window && GetCursorPos(&cursor) && ScreenToClient(window,&cursor)) {
            cursor = drawn_point(cursor.x,cursor.y);
            const std::array<float,2> mouse{static_cast<float>(cursor.x),static_cast<float>(cursor.y)};
            if (std::abs(mouse[0]-rmap.mouse[0])+std::abs(mouse[1]-rmap.mouse[1]) > 2) {
                if (rmap.mouse[0] >= 0) rmap.unused = 0, rmap.by_keys = false;
                rmap.mouse = mouse;
            }
        }
        const bool inside = rmap.mouse[0] >= 0 && rmap.mouse[1] >= 0 && rmap.mouse[0] < ww && rmap.mouse[1] < wh;
        const bool by_mouse = inside && !rmap.by_keys && !pad && rmap.unused < 6;
        const int zone = inside && !rmap.by_keys ? remaster_map_zone(rmap.mouse[0],rmap.mouse[1]) : 0;
        const auto aim = by_mouse ? rmap.mouse : std::array<float,2>{ww/2,wh/2};

        rm::Map page;
        page.legend = L"Leyenda";
        page.focus = rmap.focus;
        page.selected = rmap.selected;
        page.over = zone >= P::kMapZoneFilter && zone < P::kMapZoneMode ? zone-P::kMapZoneFilter : -1;
        const bool clock = picture_level() > 0;
        namespace in = openusm::world::input;
        const auto key = [&](in::Action action) { return remaster_key_label(binding_label(bindings.slot(action,0))); };
        const bool story = remaster_map_story();
        if (pad) {
            page.hints = {{L"LS",rmap.focus ? L"Elegir" : L"Mover"},{L"A",rmap.focus ? L"Mostrar" : L"Acercar"}};
            if (!rmap.focus) page.hints.push_back({L"RT",L"Alejar"});
            page.hints.push_back({L"X",rmap.focus ? L"Volver al mapa" : L"Leyenda"});
            if (clock && !story) {
                page.hints.push_back({L"RB",L"Adelantar hora"});
                page.hints.push_back({L"LB",L"Momento del d\u00eda"});
            }
            page.hints.push_back({L"B",L"Cerrar"});
        } else {
            if (rmap.focus) page.hints = {{L"\u2191\u2193",L"Elegir"},{key(in::Action::Jump),L"Mostrar"}};
            else page.hints = {{L"Clic y mover",L"Mover"},{L"Rueda",L"Zoom"}};
            page.hints.push_back({key(in::Action::Punch),rmap.focus ? L"Volver al mapa" : L"Leyenda"});
            if (clock && !story) {
                page.hints.push_back({L"T",L"Adelantar hora"});
                page.hints.push_back({L"R",L"Momento del d\u00eda"});
            }
            page.hints.push_back({key(in::Action::BackButton),L"Cerrar"});
        }

        // The icons, as window pixels.
        struct Mark { zm::Icon icon; float x, y, away; Vec position; };
        std::vector<Mark> marks;
        std::array<int,zm::kFilterCount> count{};
        const auto& hero = walk.hero.body.position;
        const auto pixel = [&](const Vec& at) -> std::optional<std::array<float,2>> {
            const auto point = hud_layout_point(at);
            if (!point) return std::nullopt;
            return std::array<float,2>{(*point)[0]*ww/HudCanvas::width,(*point)[1]*wh/HudCanvas::height};
        };
        zoom_map_icons([&](zm::Icon icon, const Vec& at) {
            ++count[static_cast<std::size_t>(zm::icon_filter(icon))];
            if (const auto p = pixel(at); p && (*p)[0] > -80 && (*p)[1] > -80 && (*p)[0] < ww+80 && (*p)[1] < wh+80)
                marks.push_back({icon,(*p)[0],(*p)[1],std::hypot(at[0]-hero[0],at[2]-hero[2]),at});
        });
        for (std::size_t i = 0; i < rmap.on.size(); ++i) {
            const float want = rmap.on[i] ? 1.0f : 0.0f;
            rmap.seen[i] = still ? want : rmap.seen[i]+(want-rmap.seen[i])*std::min(1.0f,dt*14);
        }
        for (const auto& row : map.rows()) {
            const auto filter = static_cast<std::size_t>(row.filter);
            const bool own = row.filter == zm::Filter::Hero, all = row.filter == zm::Filter::All;
            page.filters.push_back({remaster_map_label(row.filter),row.icon ? std::optional<RmPin>(remaster_map_pin(*row.icon)) : std::nullopt,
                                    own || all ? -1 : count[filter],own || rmap.on[filter],own});
        }
        // Icons sink under the panels instead of lying on them.
        std::vector<std::array<float,4>> covers{P::map_filters_area(page),{P::kMapRailX-46,320,92,600},
                                               {-4000,998,9920,2000},{0,0,560,190}};
        if (clock) covers.push_back(P::kMapClock);
        const auto open_sky = [&](float x, float y) {
            const float lx = (x-left)/scale, ly = (y-top)/scale;
            float out = 1;
            for (const auto& c : covers) {
                const float dx = std::max({c[0]-lx,lx-c[0]-c[2],0.0f}), dy = std::max({c[1]-ly,ly-c[1]-c[3],0.0f});
                out = std::min(out,std::clamp((std::hypot(dx,dy)-10)/24,0.0f,1.0f));
            }
            return out;
        };
        const float high = std::clamp((map.height()-500)/1500,0.0f,1.0f), size = (72-30*high)*scale;
        const Mark* near_ = nullptr;
        rmap.starts.clear();
        rmap.hit_radius = size*0.55f;
        if (map.open() && map.shows_starts() && walk.roam)
            for (const auto& mark : marks) {
                const zm::Destination d{mark.icon,mark.position};
                if (d.minimap_type() && rmap.on[static_cast<std::size_t>(zm::icon_filter(mark.icon))] &&
                    open_sky(mark.x,mark.y) > 0.5f)
                    rmap.starts.push_back({d,mark.x,mark.y});
            }
        float best = rmap.hit_radius;
        if (!zone)
            for (const auto& mark : marks) {
                const float away = std::hypot(mark.x-aim[0],mark.y-aim[1]);
                if (away < best && rmap.on[static_cast<std::size_t>(zm::icon_filter(mark.icon))] && open_sky(mark.x,mark.y) > 0.5f) best = away, near_ = &mark;
            }
        const auto hero_at = pixel(hero);

        // ----- panels -----
        const float in_ = rmap.shown, late = 1-in_, ease = 1-late*late*late;
        remaster_map_page();
        remaster_map_panel(RemasterMap::kHints,P::kMapHints,RemasterKey{}.add(page.hints),[&](P& p) { p.map_hints(page); });
        {
            RemasterKey k;
            k.add(static_cast<int>(page.focus)).add(page.focus ? page.selected : 0).add(page.over);
            for (const auto& f : page.filters) k.add(f.label).add(f.count).add(static_cast<int>(f.on));
            remaster_map_panel(RemasterMap::kFilters,P::map_filters_area(page),k,[&](P& p) { p.map_filters(page); });
        }
        if (clock) {
            auto& c = page.clock;
            c.locked = story;
            c.hour = std::round(remaster_map_hour()*12)/12;  // five minutes a step
            if (c.hour >= 24) c.hour -= 24;
            static constexpr std::array<int,4> of_game{2,4,5,3};
            c.mode = light_hour().own ? static_cast<int>(options.picture_time) : story ? of_game[std::min<std::size_t>(options.city_time,3)] : 0;
            c.phase = c.mode == 5 ? L"Lluvia" : c.hour < 5 || c.hour >= 21.3f ? L"Noche" : c.hour < 7 ? L"Amanecer" : c.hour < 12 ? L"Ma\u00f1ana" :
                      c.hour < 18.2f ? L"Tarde" : L"Atardecer";
            c.note = L"La historia decide la hora";
            c.advance_key = pad ? L"RB" : L"T";
            c.over = zone >= P::kMapZoneMode && zone <= P::kMapZoneAdvance ? zone : 0;
            RemasterKey k;
            k.add(std::lround(c.hour*60)).add(c.mode).add(static_cast<int>(c.locked)).add(c.over).add(c.advance_key).add(c.phase);
            remaster_map_panel(RemasterMap::kClock,P::kMapClock,k,[&](P& p) { p.map_clock(page); });
        } else rmap.panels[RemasterMap::kClock] = {};
        {
            const bool looks = (by_mouse && !zone) || (rmap.by_keys && !rmap.focus);
            const auto ground = looks ? remaster_map_ground(aim[0],aim[1]) : std::nullopt;
            page.place_label = !ground ? L"Tu posici\u00f3n" : by_mouse ? L"Bajo el cursor" : L"En el centro";
            page.place = ground ? remaster_map_place((*ground)[0],(*ground)[1]) : remaster_map_place(hero[0],hero[2]);
            RemasterKey k;
            k.add(page.place_label).add(page.place);
            remaster_map_panel(RemasterMap::kPlace,P::kMapPlace,k,[&](P& p) { p.map_place(page); });
        }
        {
            const auto text = std::to_wstring(std::lround(map.height()/10)*10)+L" m";
            remaster_map_panel(RemasterMap::kHeight,P::kMapHeightMark,RemasterKey{}.add(text),[&](P& p) { p.map_height(text); });
            remaster_map_panel(RemasterMap::kCompass,{0,0,100,100},RemasterKey{},[](P& p) { p.map_compass(44); });
        }
        if (near_) {
            page.tip = remaster_map_label(zm::icon_filter(near_->icon));
            page.tip_note = std::to_wstring(std::lround(near_->away))+L" m";
            const zm::Destination d{near_->icon,near_->position};
            if (walk.roam && map.shows_starts() && d.minimap_type()) {
                page.tip_note += pad ? L"   RS  " : by_mouse ? L"   " : L"   Enter  ";
                page.tip_note += openusm::ui::tr(map.tracking(d) ? L"Quitar destino" :
                    by_mouse ? L"Clic para marcar" : L"Marcar destino");
            }
        } else if (hero_at && !zone && (by_mouse || rmap.by_keys) && std::hypot((*hero_at)[0]-aim[0],(*hero_at)[1]-aim[1]) < size*0.55f) {
            page.tip = walk.venom ? L"Venom" : L"Spider-Man";
            page.tip_note = remaster_map_place(hero[0],hero[2]);
        }
        if (!page.tip.empty()) {
            const auto wide = rmap.paint->map_tip_size(page);
            remaster_map_panel(RemasterMap::kTip,{0,0,wide[0],wide[1]},RemasterKey{}.add(page.tip).add(page.tip_note),[&](P& p) { p.map_tip(page); });
        }

        // ----- places -----
        std::vector<openusm::render::Viewport::Stamp> out;
        const auto put_panel = [&](std::size_t which, float dx, float dy) {
            const auto& s = rmap.panels[which].share;
            out.push_back({which,s[0]+dx*(1-ease),s[1]+dy*(1-ease),s[2],s[3],0,std::min(1.0f,in_*1.4f)});
        };
        const auto put = [&](std::size_t which, float x, float y, float w, float h, float angle, float alpha) {
            out.push_back({which,x/ww,y/wh,w/ww,h/wh,angle,alpha});
        };
        const auto put_pin = [&](RmPin pin, float x, float y, float pixels, float angle, float alpha) {
            if (alpha <= 0.01f) return;
            // Painted near the size it shows at: steps of an eighth.
            const auto slot = static_cast<std::size_t>(pin);
            const float base = 72*scale, step = base/8;
            const auto want = static_cast<unsigned>(std::lround(std::ceil(std::min(pixels,base*1.25f)/step-0.01f)*step));
            if (rmap.pin_pixels[slot] != want) {
                rmap.pin_pixels[slot] = want;
                render_view->set_stamp(RemasterMap::kPins+slot,rmap.paint->pin(pin,want));
            }
            put(RemasterMap::kPins+slot,x,y,pixels,pixels,angle,alpha);
        };
        put_panel(RemasterMap::kPage,0,0);
        const float beat = still ? 0.35f : static_cast<float>(GetTickCount64()%2200)/2200;
        for (const auto& mark : marks) {
            if (&mark == near_) continue;
            const bool main = mark.icon == zm::Icon::MissionStart || mark.icon == zm::Icon::MissionWaypoint || mark.icon == zm::Icon::Boss;
            const float alive = main ? 1.14f+0.06f*std::sin(beat*6.2831853f*2) : 1.0f;
            const float seen = rmap.seen[static_cast<std::size_t>(zm::icon_filter(mark.icon))]*open_sky(mark.x,mark.y);
            put_pin(remaster_map_pin(mark.icon),mark.x,mark.y,size*alive*(0.6f+0.4f*ease)*(0.7f+0.3f*seen),0,seen*in_);
        }
        const auto ring_pixels = static_cast<unsigned>(std::lround(120*scale));
        if (auto& ring = rmap.panels[RemasterMap::kRing]; ring.key != std::to_wstring(ring_pixels)) {
            ring.key = std::to_wstring(ring_pixels);
            render_view->set_stamp(RemasterMap::kRing,rmap.paint->pin_ring(ring_pixels));
        }
        for (const auto& start : rmap.starts)
            if (map.tracking(start.destination))
                put(RemasterMap::kRing,start.x,start.y,size*1.45f,size*1.45f,0,in_);
        if (hero_at) {
            // Its arrow turns with him; past the edge it stays there and points at him.
            float x = (*hero_at)[0], y = (*hero_at)[1], angle = 0;
            const float side = 70*scale, foot = wh-top-130*scale;
            const bool away = x < side || y < side || x > ww-side || y > foot;
            if (away) {
                const float fx = x, fy = y;
                x = std::clamp(x,side,ww-side);
                y = std::clamp(y,side,foot);
                angle = std::atan2(fx-x,y-fy);
            } else if (const auto ahead = pixel({hero[0]+30*std::sin(walk.hero.facing),hero[1],hero[2]+30*std::cos(walk.hero.facing)}))
                angle = std::atan2((*ahead)[0]-x,y-(*ahead)[1]);
            const float seen = away ? 1.0f : open_sky(x,y), own = size*1.12f;
            put(RemasterMap::kRing,x,y,own*(0.8f+1.3f*beat),own*(0.8f+1.3f*beat),0,(1-beat)*0.8f*seen*in_);
            put_pin(walk.venom ? RmPin::Venom : RmPin::Hero,x,y,own,angle,seen*in_);
        }
        if (near_) {
            put(RemasterMap::kRing,near_->x,near_->y,size*1.7f,size*1.7f,0,0.9f*in_);
            put_pin(remaster_map_pin(near_->icon),near_->x,near_->y,size*1.25f,0,in_);
        } else if (rmap.by_keys && !rmap.focus) put(RemasterMap::kRing,aim[0],aim[1],30*scale,30*scale,0,0.8f*in_);
        put_panel(RemasterMap::kHints,0,0.03f);
        put_panel(RemasterMap::kFilters,-0.05f,0);
        if (clock) put_panel(RemasterMap::kClock,0.05f,0);
        put_panel(RemasterMap::kPlace,-0.04f,0);
        const auto spot = [&](std::size_t which, float lx, float ly, float angle) {
            const auto& s = rmap.panels[which].share;
            out.push_back({which,(left+lx*scale)/ww,(top+ly*scale)/wh,s[2],s[3],angle,in_});
        };
        // North is -z: Uptown lies that way.
        spot(RemasterMap::kCompass,P::kMapRailX,372,std::atan2(-view._31,-view._32));
        spot(RemasterMap::kHeight,P::kMapRailX-P::kMapHeightMark[2]/2-8,P::kMapRailTop+(P::kMapRailFoot-P::kMapRailTop)*high,0);
        if (!page.tip.empty()) {
            const auto& s = rmap.panels[RemasterMap::kTip].share;
            const float tx = near_ ? near_->x : (*hero_at)[0], ty = near_ ? near_->y : (*hero_at)[1];
            const float hw = s[2]*ww/2, hh = s[3]*wh/2;
            put(RemasterMap::kTip,std::clamp(tx,hw+4,ww-hw-4),std::max(hh+4,ty-size*0.72f-hh),hw*2,hh*2,0,in_);
        }
        render_view->place_stamps(std::move(out));
#endif
    }

    // ----- the minimap --------------------------------------------------------
    // Its markers with the map's icons; `area` is the retail map's window.
    std::vector<openusm::remaster::MiniPin> remaster_mini_pins(const std::vector<HudCanvas::MapMark>& marks, const HudClip& area) const {
        namespace zm = openusm::world::zoom_map;
        const auto& walk = *city;
        std::vector<openusm::remaster::MiniPin> out;
        for (const auto& mark : marks) {
            openusm::remaster::MiniPin pin;
            pin.x = (mark.x-area.left)/(area.right-area.left);
            pin.y = (mark.y-area.top)/(area.bottom-area.top);
            pin.foot = (mark.foot-area.top)/(area.bottom-area.top);
            pin.color = map_tint(mark.type)&0xffffffu;
            pin.ring = mark.ring;
            pin.ring_alpha = mark.ring_alpha;
            if (!mark.type) {  // the hero: the map turns with the camera, the arrow with him
                const float turn = yaw-walk.hero.facing;
                pin.pin = walk.venom ? RmPin::Venom : RmPin::Hero;
                pin.angle = std::round(std::atan2(std::sin(turn),-std::cos(turn))*30)/30;
            } else if (mark.type == 15 || mark.type == 16) pin.pin = RmPin::Event;
            else if (const auto icon = zm::dot_icon(mark.type)) pin.pin = remaster_map_pin(*icon);
            out.push_back(pin);
        }
        return out;
    }

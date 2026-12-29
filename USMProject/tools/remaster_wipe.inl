// Members of App: the black shadow that sweeps to the left between screens.
// Cover: it enters from the right. Hold: black, until what comes next is ready.
// Reveal: its other edge leaves to the left. Only the picture waits: the menus
// change at once and the old overlay stays up until the shadow covers it.

    enum class WipeStep { None, Cover, Hold, Reveal };
    using WipeClock = std::chrono::steady_clock;
    struct Wipe {
        WipeStep step = WipeStep::None;
        WipeClock::time_point at{};
        float cover = 0.17f, reveal = 0.26f;  // seconds
        bool heavy = false, loaded = false;   // loaded: waits for the game that was loading
        int frames = 0;                       // presented while black
        std::function<void()> then;           // runs once everything is black
    } wipe;
    int wipe_screen = 0;  // the screen the overlay shows
    bool wipe_test = false;

    bool wipes_on() const { return ui_new(Part::Loading) && frontend && (!options.hidden || wipe_test); }
    bool wipe_covering() const { return wipe.step == WipeStep::Cover; }
    void wipe_start(bool heavy, std::function<void()> then = {}) {
        wipe.step = WipeStep::Cover;
        wipe.at = WipeClock::now();
        wipe.heavy = heavy;
        wipe.loaded = false;
        wipe.cover = heavy ? 0.42f : 0.17f;
        wipe.reveal = heavy ? 0.80f : 0.26f;
        wipe.then = std::move(then);
    }
    // Straight to black: what the films leave behind.
    void wipe_black() {
        wipe_start(true);
        wipe.step = WipeStep::Hold;
        wipe.frames = 0;
        wipe.reveal = 0.95f;
#ifdef OPENUSM_HAS_VULKAN
        if (render_view) render_view->set_wipe({1,1,0});
#endif
    }
    // Which picture a menu state is; states of one screen change without a wipe.
    int remaster_screen() const {
        if (!front_overlay()) return 0;
        const auto& front = *frontend;
        switch (front.page) {
        case FrontPage::Legal: case FrontPage::Intro: return 1;
        case FrontPage::Title: return 2;
        case FrontPage::Main: case FrontPage::Exit: return 3;
        case FrontPage::NewProfile: return front.target_slot ? 5 : 4;
        case FrontPage::Load: return 6;
        case FrontPage::Options: case FrontPage::Audio: case FrontPage::Controls: case FrontPage::Graphics: case FrontPage::Game:
        case FrontPage::Interfaces: return 7;
        case FrontPage::Unlockables: return 12;
        case FrontPage::Missions: return 8;
        case FrontPage::Language: case FrontPage::Resolution: return 7;
        case FrontPage::FreeRoam: return 9;
        case FrontPage::Credits: return 10;
        case FrontPage::Loading: return 11;
        case FrontPage::Photo: case FrontPage::Pause: break;
        }
        using openusm::world::pause::Menu;
        auto active = front.pause_menu.active();
        if (active == Menu::Transition) {  // the retail splash between two pages shows the one it leaves or opens
            const auto pages = front.pause_menu.pages();
            active = pages.root ? Menu::Root : pages.page;
        }
        if (active == Menu::MessageLog) return 20+static_cast<int>(Menu::Status);
        if (active == Menu::Unlockables && front.unlock) return 40+(front.unlock->screen == unlock_ui::UnlockScreen::Root ? 0 : 1);
        return 20+static_cast<int>(active);
    }
    // True while the overlay must keep the screen that is being covered.
    bool wipe_keeps_overlay() {
        const int now = remaster_screen();
        if (!wipes_on()) { wipe_screen = now; return false; }
        if (now == wipe_screen) return false;
        if (wipe.step == WipeStep::Cover) return true;
        if (wipe_screen == 1) wipe_black();
        if ((wipe.step == WipeStep::None || wipe.step == WipeStep::Reveal) && now != 1) {
            wipe_start(now == 11);
            return true;
        }
        wipe_screen = now;
        return false;
    }
    bool wipe_ready() const {
        if (wipe.frames < 2) return false;
        const auto waited = std::chrono::duration<float>(WipeClock::now()-wipe.at).count();
        const auto& front = *frontend;
        if (waited > 40) return true;  // never leave the player in the dark
        if (wipe.loaded && front.page == FrontPage::Loading) return false;
        if (front_overlay() && wipe_screen != remaster_screen()) return false;
        // Preview loading only advances on these two pages. A submenu
        // opened during startup must not wait for a suspended preview.
        if (!front.in_game && (front.page == FrontPage::Main || front.page == FrontPage::Title) &&
            menu_city_enabled() && !remaster_world_failed && ui_new(Part::Menus)) return remaster_world;
        return true;
    }
    // One line per step: how long the last one took and where the hero is.
    // OPENUSM_FLOOR: which surfaces lie under the hero, drawn or not.
    void floor_report() {
        static const bool wanted = std::getenv("OPENUSM_FLOOR") != nullptr;
        static int frames = 0;
        if (!wanted || !city || ++frames%400) return;
        const auto at = city->hero.body.position;
        std::printf("REMASTER_FLOOR hero=%.1f,%.1f,%.1f batches=%zu\n",static_cast<double>(at[0]),static_cast<double>(at[1]),
                    static_cast<double>(at[2]),scene.batches.size());
        for (const auto& batch : scene.batches) {
            bool under = false;
            float level = 0;
            for (std::size_t i = batch.first; !under && i+2 < batch.first+batch.count && i+2 < scene.indices.size(); i += 3) {
                const auto& a = scene.vertices[scene.indices[i]];
                const auto& b = scene.vertices[scene.indices[i+1]];
                const auto& c = scene.vertices[scene.indices[i+2]];
                const auto side = [&](const Vertex& p, const Vertex& q) { return (q.x-p.x)*(at[2]-p.z)-(q.z-p.z)*(at[0]-p.x); };
                const float ab = side(a,b), bc = side(b,c), ca = side(c,a);
                level = (a.y+b.y+c.y)/3;
                under = ((ab > 0 && bc > 0 && ca > 0) || (ab < 0 && bc < 0 && ca < 0)) && level > at[1]-8 && level < at[1]+1;
            }
            if (under)
                std::printf("REMASTER_FLOOR y=%.2f shader=%s material=%s diffuse=%s texture=%d batch=%d part=%zu shown=%d translucent=%d\n",
                            static_cast<double>(level),batch.shader_name.c_str(),batch.material_name.c_str(),batch.diffuse_name.c_str(),
                            batch.texture_index ? static_cast<int>(*batch.texture_index) : -1,batch.visible,batch.part,
                            scene.parts.empty() || scene.parts[batch.part].visible,batch.translucent);
        }
        std::fflush(stdout);
    }
    void wipe_trace() {
        static WipeStep last = WipeStep::None;
        static WipeClock::time_point since = WipeClock::now();
        if (wipe.step == last) return;
        const auto now = WipeClock::now();
        constexpr const char* names[]{"none","cover","hold","reveal"};
        const Vec at = city ? city->hero.body.position : Vec{};
        std::printf("REMASTER_WIPE %s -> %s after_ms=%lld frames=%d page=%d in_game=%d hero=%.1f,%.1f,%.1f\n",
            names[static_cast<int>(last)],names[static_cast<int>(wipe.step)],
            static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(now-since).count()),
            wipe.frames,static_cast<int>(frontend->page),frontend->in_game,
            static_cast<double>(at[0]),static_cast<double>(at[1]),static_cast<double>(at[2]));
        std::fflush(stdout);
        last = wipe.step;
        since = now;
    }
    // Once per presented frame, before anything is drawn.
    void wipe_update() {
#ifdef OPENUSM_HAS_VULKAN
        if (!render_view) return;
        if (!wipes_on()) {
            wipe.step = WipeStep::None;
            render_view->set_wipe({});
            return;
        }
        if (!front_overlay()) wipe_screen = 0;
        const auto now = WipeClock::now();
        auto elapsed = std::chrono::duration<float>(now-wipe.at).count();
        if (wipe.step == WipeStep::Cover && elapsed >= wipe.cover) {
            wipe.step = WipeStep::Hold;
            wipe.at = now;
            wipe.frames = 0;
            if (auto then = std::exchange(wipe.then,nullptr)) then();
            remaster_front_key.clear();
            frontend->dirty = true;
        } else if (wipe.step == WipeStep::Hold) {
            if (wipe_ready()) {
                wipe.step = WipeStep::Reveal;
                wipe.at = now;
                elapsed = 0;
            } else ++wipe.frames;
        }
        if (wipe.step == WipeStep::Reveal && elapsed >= wipe.reveal) wipe.step = WipeStep::None;
        wipe_trace();
        floor_report();
        openusm::render::Viewport::Wipe picture;
        const auto smooth = [](float t) { t = std::clamp(t,0.0f,1.0f); return t*t*(3-2*t); };
        switch (wipe.step) {
        case WipeStep::None: break;
        case WipeStep::Cover: picture = {1,smooth(elapsed/wipe.cover),0}; break;
        case WipeStep::Hold: picture = {1,1,0}; break;
        case WipeStep::Reveal: picture = {2,smooth(elapsed/wipe.reveal),0}; break;
        }
        picture.seconds = static_cast<float>(GetTickCount64()%100000)*0.001f;
        render_view->set_wipe(picture);
#endif
    }
    // Runs `action` under the shadow. False: do it now (no wipes, or already black).
    bool wipe_defer(std::function<void()> action) {
        if (!wipes_on() || wipe.step == WipeStep::Hold) return false;
        if (wipe.then) return true;  // one is on its way
        wipe_start(true,std::move(action));
        return true;
    }

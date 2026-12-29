// NATIVE: diagnostic-only runs. No profile edits, desktop focus changes or
// extra simulation steps. The existing wander driver supplies 120 inputs/s.
    void test_wander_frame(std::size_t step_count) {
#ifdef OPENUSM_HAS_VULKAN
        if (!options.hidden || !render_view || step_count%6u) return;
        static const bool enabled=std::getenv("OPENUSM_TEST_SOAK")!=nullptr;
        if (!enabled) return;
        if (!city->background_streaming) fail("Endurance test needs --background-streaming");
        if (step_count==6u) soak_start_ms=GetTickCount64();
        // The benchmark clock tells render_vulkan not to advance the city
        // again. Same protocol as the traversal probe.
        bench_probe_start=std::chrono::steady_clock::now();
        const bool shown=render({});
        bench_probe_start.reset();
        // Resize and acquire timeouts can skip a presentation during normal play.
        // Record each skip and fail on a sustained loss of rendering.
        if (shown) {
            ++soak_presented;
            soak_miss_streak = 0;
        } else {
            ++soak_missed;
            if (++soak_miss_streak == 30) fail("Endurance test missed 30 consecutive presentations");
        }
        const auto deadline=soak_start_ms+step_count/6u*50u;
        const auto completed=GetTickCount64();
        if (deadline>completed) Sleep(static_cast<DWORD>(deadline-completed));
        if (step_count%3600u==0 || step_count==6u || step_count==static_cast<std::size_t>(options.city_wander)*120u) {
            std::printf("TEST_WANDER frames=%zu missed=%zu ticks=%zu elapsed_ms=%llu background=%d\n",
                soak_presented,soak_missed,step_count,static_cast<unsigned long long>(GetTickCount64()-soak_start_ms),
                static_cast<int>(city->background_streaming));
            std::fflush(stdout);
        }
#else
        (void)step_count;
#endif
    }
    ULONGLONG soak_start_ms=0;
    std::size_t soak_presented = 0, soak_missed = 0;
    unsigned soak_miss_streak = 0;
#ifdef OPENUSM_HAS_VULKAN
    // Exercise the WM_ACTIVATEAPP path only on this process's hidden HWND.
    // Deliberately do not send key strokes to other desktop applications.
    std::array<unsigned,3> display_test_steps{};
    void test_display_frame() {
        if (!options.hidden || !frontend) return;
        static const bool enabled=std::getenv("OPENUSM_TEST_DISPLAY")!=nullptr;
        if (!enabled) return;
        std::size_t which=0;
        if (frontend->page==FrontPage::Loading) which=0;
        else if (frontend->page==FrontPage::Intro && startup_movie.is_open()) which=1;
        else if (frontend->page==FrontPage::Pause) which=2;
        else return;
        auto& phase=display_test_steps[which];
        if (phase>=2) return;
        const bool popup=phase==0;
        ++phase;
        SendMessageW(window,WM_ACTIVATEAPP,FALSE,0);
        const bool resized=set_display_size(popup ? 960 : 1280,popup ? 540 : 720,popup);
        SendMessageW(window,WM_ACTIVATEAPP,TRUE,0);
        const char* stage_name=which==0 ? "load" : which==1 ? "video" : "pause";
        std::printf("TEST_DISPLAY stage=%s change=%u size=%ux%u borderless=%d resized=%d visible=%d\n",
                    stage_name,phase,width,height,static_cast<int>(borderless_window()),static_cast<int>(resized),
                    static_cast<int>(IsWindowVisible(window)));
        if (!resized || borderless_window()!=popup || IsWindowVisible(window)) fail("Display test transition failed");
    }
#endif

#ifdef OPENUSM_HAS_VULKAN
    // NATIVE: repeat two catalogue entries from the hidden frontend benchmark.
    // Flushed stage boundaries and a quiet window let an external observer
    // sample process-private bytes after unloading, including retained GPU caches.
    void test_repeat_missions() {
        if (!options.hidden || !frontend || !std::getenv("OPENUSM_TEST_REPEAT")) return;
        auto& menu=*frontend;
        const auto ready_by=[&](bool playing) {
            const auto until=GetTickCount64()+45000u;
            while (GetTickCount64()<until) {
                if (playing ? (menu.in_game && city && city->campaign) :
                              (!menu.in_game && !city && menu.page==FrontPage::Main)) return;
                render({});
                Sleep(2);
            }
            fail("Mission test transition timed out");
        };
        ready_by(false);
        for (int cycle=1;cycle<=20;++cycle) {
            const std::string requested=cycle%2 ? "s03_rhino_rampage_enc" : "v03_throw_down";
            menu.launch_script=requested;
            front_launch(std::nullopt,FrontLaunch::Campaign,false);
            ready_by(true);
            if (!city->campaign->chapter || requested!=city->campaign->chapter->script)
                fail("Mission test loaded a different chapter");
            unsigned shown=0;
            for (int pass=0;pass<100 && shown<12;++pass) {
                if (render({})) ++shown;
                else Sleep(2);
            }
            if (shown!=12) fail("Mission test frames not presented");
            std::printf("TEST_REPEAT enter=%d script=%s frames=%u\n",cycle,requested.c_str(),shown);
            std::fflush(stdout);
            Sleep(250);
            front_action({{},FrontAction::ToMain});
            ready_by(false);
            if (!render({})) fail("Test return to main menu not presented");
            std::printf("TEST_REPEAT exit=%d menu=1 city=0\n",cycle);
            std::fflush(stdout);
            Sleep(500);
        }
    }
#endif

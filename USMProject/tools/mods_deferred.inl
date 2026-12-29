// NATIVE. The active bundle is visible to the streaming worker. A model
// reload must therefore wait for the whole job, not just the GPU submission.
    std::optional<openusm::mods::Library> mods_wait;
    bool mods_wait_venom=false;
    bool mods_unsafe_frame() const {
        const auto* running=script_state();
        return mission_movie || (running && running->cut_load) || (city && (city->igc || city->stream_job.job)) ||
               (frontend && frontend->page==FrontPage::Loading);
    }
    void mods_flush() {
        if (!mods_wait || mods_open || mods_unsafe_frame()) return;
        if (city && city->venom==mods_wait_venom) {
            mods.draft=std::move(*mods_wait);
            mods_wait.reset();
            mods_apply(true);
            if (options.hidden) std::puts("MODS_F6 deferred=applied");
        } else {
            mods_wait.reset();
            mods.restore();
        }
    }
    // Use the real unbound F6 shortcut on a natural frame of the requested
    // kind. This probe never creates a swing, job, or cinematic.
    // NATIVE: record twelve consecutive presentations at 60 Hz while
    // attached. The regular wander controller owns movement and the clock.
    void test_swing_sequence(std::size_t tick,const std::wstring& capture) {
#ifdef OPENUSM_HAS_VULKAN
        if (!options.hidden || !render_view || tick%2u || capture.empty()) return;
        static const bool requested=std::getenv("OPENUSM_TEST_SWING")!=nullptr;
        static unsigned taken=0;
        if (!requested || taken>=12u) return;
        if (!city->hero.body.swing.attached) { taken=0; return; }
        auto file=std::filesystem::path(capture);
        file.replace_filename(file.stem().wstring()+L"-swing-"+std::to_wstring(taken)+file.extension().wstring());
        bench_probe_start=std::chrono::steady_clock::now();
        const bool shown=render(file.wstring());
        bench_probe_start.reset();
        if (!shown) fail("Missing swing frame");
        std::printf("TEST_SWING frame=%u tick=%zu mask=%u\n",taken,tick,render_stages::mask());
        ++taken;
#else
        (void)tick;
        (void)capture;
#endif
    }
    bool mods_probe_sent=false, mods_probe_done=false;
    std::size_t mods_probe_vertices=0;
    void mods_probe_reload() {
        if (!options.hidden || !city || mods_probe_done) return;
        static const char* mode=std::getenv("OPENUSM_TEST_F6");
        if (!mode) return;
        const std::string_view kind(mode);
        const auto& p=city->hero;
        const bool busy=mods_unsafe_frame();
        const bool eligible=(kind=="swing" && p.body.swing.attached && !busy) ||
            (kind=="stream" && city->stream_job.job && !city->igc && !mission_movie) ||
            (kind=="cut" && city->igc);
        if (!mods_probe_sent && !eligible) return;
        if (!mods_probe_sent) {
            for (auto& e : mods.draft.entries) {
                e.requested=e.mod.id=="example.modelo_huesos";
                e.equipped=e.requested;
            }
            mods_probe_vertices=p.model.vertices.size();
        }
        const auto pos=p.body.position;
        const auto velocity=p.body.momentum;
        const auto vy=p.body.vertical_speed;
        const auto attached=p.body.swing.attached;
        const auto hp=p.health;
        if (!mods_probe_sent) {
            const auto old=openusm::mods::snapshot();
            if (!mods_shortcut(VK_F6)) fail("F6 already bound");
            if (busy && (old!=openusm::mods::snapshot() || !mods_wait)) fail("F6 published an unsafe bundle");
            std::printf("MODS_F6 requested=%s delayed=%d vertices=%zu\n",mode,busy,mods_probe_vertices);
            mods_probe_sent=true;
        }
        if (busy) return;
        mods_flush();
        const bool same=pos==p.body.position && velocity==p.body.momentum && vy==p.body.vertical_speed &&
            attached==p.body.swing.attached && hp==p.health;
        std::printf("MODS_F6 result=%s same=%d vertices=%zu attached=%d\n",mode,same,p.model.vertices.size(),attached);
        if (!same || p.model.vertices.size()==mods_probe_vertices || mods_wait) fail("F6 did not safely replace the active hero");
        mods_probe_done=true;
    }

// Members of App: the small pictures over the game (health bars, minimap, tip,
// question, FPS). Each one is painted once and kept by the GPU; from then on
// only its pose changes, so a box on screen costs nothing per frame. A dialog waits for Enter.

    enum : std::size_t { kChaseCard, kMapCard, kHeroCard, kBossCard, kThirdCard, kWidgetCard, kTipCard, kAskCard, kFpsCard };
#ifdef OPENUSM_HAS_VULKAN
    static_assert(kFpsCard+1 == openusm::render::VulkanViewport::kCards);
    static_assert(kTipCard == openusm::render::VulkanViewport::kUnderFade);
#endif
    struct RemasterCard {
        std::unique_ptr<openusm::remaster::Painter> paint;
        std::array<float,4> share{};  // x, y, w, h of the window
        std::wstring key;             // what it shows
        bool want = false;
        float shown = 0;              // 0 away .. 1 in place
    };
    std::array<RemasterCard,kFpsCard+1> cards;
    bool remaster_hud_up = false;     // the overlay is the HUD's, not a menu's
    float remaster_fade = 0, remaster_tip_lift = 0;
    std::chrono::steady_clock::time_point cards_at{};
    std::optional<openusm::remaster::Dialog> remaster_asked;
    std::vector<openusm::remaster::Zone> remaster_page_zones, remaster_ask_zones;
    // NATIVE: the longest a tip stays, and for how long the same words are the
    // same notice after it left (a script may raise its box again and again).
    static constexpr float kTipSeconds = 10, kTipSame = 5;
    // `held`: a box of the retail game: alone it stays all of kTipSeconds, any
    // other one `read`, what it takes to read it. `age` is its time on screen.
    struct WaitingTip { openusm::remaster::Tip tip; float read = 0; bool held = false; float age = 0; bool closed = false; };
    std::vector<WaitingTip> remaster_tips;  // the first one is on screen
    PromptLayout tip_layout=PromptLayout::Keyboard;
    std::wstring remaster_live_tip;         // the text a script is showing now
    std::wstring remaster_gone_tip;         // the last one that left, and when
    float tips_clock = 0, remaster_gone_at = 0;  // seconds of play: no pause, no cut scene
    // A cut scene, a movie, or the black before and after them. Not a comic
    // page over the game: the hero plays on under it (over_play) and may need
    // the words, as in S01's dodge.
    bool remaster_cinema() const { return city && (cut_holds() || mission_movie || mission_screen_covered()); }
    void remaster_drop_tip() {
        remaster_gone_tip = remaster_tips.front().tip.body;
        remaster_gone_at = tips_clock;
        remaster_tips.erase(remaster_tips.begin());
        cards[kTipCard].key.clear();
    }

    template<class Draw>
    std::array<int,2> remaster_draw_card(std::size_t which, const std::array<float,4>& area, const Draw& draw) {
        const CostSpan paint_cost(which == kMapCard ? "hud_map" : which == kChaseCard ? "hud_chase" : "hud_card");
        auto& card = cards[which];
        if (!card.paint) card.paint = std::make_unique<openusm::remaster::Painter>();
        card.paint->set_prompt_layout(prompt_layout);
        const auto at = card.paint->begin_area(width,height,area[0],area[1],area[2],area[3]);
        draw(*card.paint);
        remaster_place_card(which,card.paint->finish(),static_cast<float>(at[0]),static_cast<float>(at[1]),0,0);
        return at;
    }
    // Sizes of 0: one window pixel per pixel of the picture.
    void remaster_place_card(std::size_t which, const RmImage& image, float x, float y, float w, float h) {
        const auto ww = static_cast<float>(std::max(1u,width)), wh = static_cast<float>(std::max(1u,height));
        cards[which].share = {x/ww,y/wh,(w > 0 ? w : static_cast<float>(image.width))/ww,(h > 0 ? h : static_cast<float>(image.height))/wh};
#ifdef OPENUSM_HAS_VULKAN
        if (render_view) render_view->set_card(which,image);
#endif
    }
    void remaster_ask(const std::optional<openusm::remaster::Dialog>& ask) {
        auto& card = cards[kAskCard];
        card.want = ask.has_value();
        if (!ask) return;
        RemasterKey key;
        key.add(ask->title).add(ask->body).add(ask->left).add(ask->right);
        const auto question = key.s;
        key.add(static_cast<int>(ask->left_selected)).add(width).add(height);
        key.add(static_cast<int>(prompt_layout));
        if (key.s == card.key) return;
        if (card.key.compare(0,question.size(),question) != 0) card.shown = std::min(card.shown,0.35f);  // another question: it pops again
        card.key = key.s;
        remaster_paint();
        if (!card.paint) card.paint = std::make_unique<openusm::remaster::Painter>();
        const auto at = remaster_draw_card(kAskCard,card.paint->area(*ask),[&](openusm::remaster::Painter& p) { p.dialog(*ask); });
        remaster_ask_zones = card.paint->zones();
        for (auto& z : remaster_ask_zones) {
            z.left += static_cast<float>(at[0]); z.right += static_cast<float>(at[0]);
            z.top += static_cast<float>(at[1]); z.bottom += static_cast<float>(at[1]);
        }
    }
    // The retail lines are broken by hand for its own box: one flowing text,
    // with a new line only after a finished sentence.
    static std::wstring remaster_flow(const std::wstring& text, bool one_line) {
        std::wstring out;
        bool gap = false, line = false;
        for (const auto c : text) {
            if (c == L'\n' || c == L'\r' || c == L' ' || c == L'\t') {
                gap = true;
                line |= c == L'\n';
                continue;
            }
            if (gap && !out.empty())
                out += line && !one_line && std::wstring_view(L".!?:").find(out.back()) != std::wstring_view::npos ? L'\n' : L' ';
            gap = line = false;
            out += c;
        }
        return out;
    }
    void remaster_push_tip(openusm::remaster::Tip tip, bool held = false) {
        tip.title = remaster_flow(tip.title,true);
        tip.body = remaster_flow(tip.body,false);
        if (tip.body.empty()) return;
        const float read = std::clamp(2.8f+0.055f*static_cast<float>(tip.body.size()),4.5f,kTipSeconds);
        for (const auto& waiting : remaster_tips) if (waiting.tip.body == tip.body) return;
        if (tip.body == remaster_gone_tip && tips_clock-remaster_gone_at < kTipSame) {
            remaster_gone_at = tips_clock;
            return;
        }
        tip.key = remaster_controller() ? L"\u2193" : L"Enter";
        remaster_tips.push_back({std::move(tip),read,held});
        if (remaster_tips.size() > 5) remaster_tips.erase(remaster_tips.begin()+1);
    }
    // Enter, or down on the cross of the pad: the tip has been read.
    bool remaster_close_tip() {
        if (!ui_new(Part::Messages) || !cards[kTipCard].want || remaster_tips.empty() || cards[kTipCard].shown < 0.5f) return false;
        remaster_tips.front().closed = true;
        audio.play("ALIASED_SOUND_FE_MM_ACCEPT",1,0,1,AudioLayer::Interface);
        return true;
    }
    // The text box a script holds on screen. Many go as soon as the hero moves:
    // what was said stays for as long as it takes to read it.
    void remaster_live(const std::optional<openusm::remaster::Tip>& tip) {
        if (!tip && remaster_cinema()) return;  // the cut hides it: it is no new one afterwards
        const auto body = tip ? remaster_flow(tip->body,false) : std::wstring{};
        if (body == remaster_live_tip) return;
        remaster_live_tip = body;
        if (tip) remaster_push_tip(*tip);
    }
    void remaster_forget_tips() {
        remaster_tips.clear();
        remaster_live_tip.clear();
        remaster_gone_tip.clear();
    }
    bool tips_test = false;
    // Once per presented frame: moves the cards.
    void cards_update() {
#ifdef OPENUSM_HAS_VULKAN
        if (!render_view) return;
        const auto now = std::chrono::steady_clock::now();
        const float dt = std::clamp(std::chrono::duration<float>(now-cards_at).count(),0.0f,0.1f);
        cards_at = now;
        if (!ui_any()) {
            for (std::size_t i = 0; i < cards.size(); ++i) {
                cards[i].want = false;
                cards[i].shown = 0;
                render_view->set_card_pose(i,{});
            }
            render_view->set_fade(0);
            return;
        }
        const bool still = options.hidden && !tips_test;  // pictures for tests: everything in place
        if (options.show_fps) {
            std::vector<std::wstring> lines;
            std::wstring key;
            for (const auto& row : fps_lines()) {
                lines.emplace_back(row.begin(),row.end());
                key+=lines.back()+L"\n";
            }
            key+=std::to_wstring(width)+L"x"+std::to_wstring(height);
            if (key != cards[kFpsCard].key) {
                cards[kFpsCard].key = key;
                static_cast<void>(remaster_draw_card(kFpsCard,{1500,4,416,108},[&](openusm::remaster::Painter& p) { p.fps(lines); }));
            }
        }
        cards[kFpsCard].want = options.show_fps && remaster();  // retail pages write their own
        // The tip on screen reads its time away; the next one waits for it to leave.
        // Its time only runs while it is seen: not in a menu, not in a cut.
        auto& tip = cards[kTipCard];
        const bool cinema = remaster_cinema(), playing = remaster_hud_up && !cinema && !front_overlay();
        if (playing) tips_clock += dt;
        if (cinema) {
            tip.want = false;
            tip.shown = 0;
            // One that was read already does not come back after the cut.
            if (!remaster_tips.empty() && (remaster_tips.front().age >= remaster_tips.front().read ||
                                           remaster_tips.front().age > kTipSeconds-2)) remaster_drop_tip();
        } else if (remaster_hud_up && !cards[kAskCard].want && !remaster_tips.empty()) {
            auto& first = remaster_tips.front();
            first.tip.key=pad_prompts() ? L"\u2193" : L"Enter";
            const auto key = first.tip.title+L"\x1f"+first.tip.body+L"\x1f"+std::to_wstring(width)+L"x"+std::to_wstring(height);
            if ((key != tip.key && (tip.shown <= 0 || still)) ||
                (key == tip.key && tip_layout!=prompt_layout)) {
                tip_layout=prompt_layout;
                tip.key = key;
                if (!tip.paint) tip.paint = std::make_unique<openusm::remaster::Painter>();
                static_cast<void>(remaster_draw_card(kTipCard,tip.paint->area(first.tip),[&](openusm::remaster::Painter& p) { p.tip(first.tip); }));
            }
            const float stays = first.held && remaster_tips.size() == 1 ? kTipSeconds : first.read;
            tip.want = key == tip.key && !first.closed && first.age < stays;
            if (tip.want) first.age += playing ? dt : 0;
            else if (key == tip.key && tip.shown <= 0) remaster_drop_tip();
        } else tip.want = false;
        const bool talking = !remaster_sink.view.subtitle.empty() || remaster_sink.retail_subtitle;
        remaster_tip_lift += ((talking ? 0.105f : 0.0f)-remaster_tip_lift)*std::min(1.0f,still ? 1.0f : dt*10);
        for (std::size_t i = 0; i < cards.size(); ++i) {
            auto& card = cards[i];
            const float in = i == kAskCard ? 0.26f : i == kTipCard ? 0.34f : 0.20f, out = i == kTipCard ? 0.30f : 0.17f;
            // ChaseMeter already supplies its own entrance and exit.
            if (i == kChaseCard) card.shown = card.want ? 1.0f : 0.0f;
            else card.shown = std::clamp(card.shown+(still ? (card.want ? 1.0f : -1.0f) : card.want ? dt/in : -dt/out),0.0f,1.0f);
            openusm::render::Viewport::CardPose pose;
            const bool of_hud = i <= kTipCard;
            if (card.shown > 0 && !(of_hud && !remaster_hud_up)) {
                const float left = 1-card.shown, ease = 1-left*left*left;
                float grow = 1;
                pose.x = card.share[0]; pose.y = card.share[1]; pose.w = card.share[2]; pose.h = card.share[3];
                pose.alpha = std::min(1.0f,card.shown*1.5f);
                if (i == kAskCard) {
                    // Past its size and back, like a page slapped on the table.
                    grow = card.want ? 1-0.22f*left*left+0.045f*std::sin(3.14159f*card.shown) : 0.94f+0.06f*card.shown;
                    pose.dim = 0.60f;
                } else if (i == kTipCard) {
                    pose.y += (1-ease)*0.075f-remaster_tip_lift;
                    if (remaster_sink.retail_map > 0) pose.x = std::max(0.005f,std::min(pose.x,remaster_sink.retail_map-pose.w-0.005f));
                    grow = 0.94f+0.06f*ease;
                } else if (i == kHeroCard || i == kThirdCard) pose.x -= (1-ease)*0.05f;
                else if (i == kBossCard) pose.x += (1-ease)*0.05f;
                pose.x += pose.w*(1-grow)*0.5f;
                pose.y += pose.h*(1-grow)*0.5f;
                pose.w *= grow;
                pose.h *= grow;
            }
            render_view->set_card_pose(i,pose);
        }
        render_view->set_fade(remaster_hud_up ? remaster_fade : 0);
#endif
    }

    struct PhotoPose {
        CityMotion motion;
        const char* name;
    };
    static constexpr std::array photo_presets{
        PhotoPose{CityMotion::Idle,"REPOSO"},
        PhotoPose{CityMotion::Run,"CARRERA"},
        PhotoPose{CityMotion::Air,"SALTO"},
        PhotoPose{CityMotion::Punch2,"GOLPE"},
        PhotoPose{CityMotion::Swing,"BALANCEO"},
        PhotoPose{CityMotion::WebShot,"TELARA\xD1" "A"},
        PhotoPose{CityMotion::GrabMiss,"AGARRE"},
        PhotoPose{CityMotion::BigTakeoff,"SALTO POTENTE"}
    };

    struct PhotoMode {
        std::vector<PhotoPose> poses;
        std::size_t pose = 0;
        float frame = 0.5f;
        float yaw = 0, pitch = 0.16f, distance = 4, angle = 0;
        Vec offset{};
        bool hide_ui = false, capture = false;
        ULONGLONG tick = 0, notice_until = 0;
        bool saved = false;
    } photo;

    bool photo_active() const { return frontend && frontend->page == FrontPage::Photo; }

    bool can_open_photo() const {
#ifdef OPENUSM_HAS_VULKAN
        return render_view && city && city->hero.health > 0 && !city->igc && !mission_movie &&
               !city->death && !city->credits && !city->zoom_map.active() && !mission_screen_covered() &&
               city->hero.part < scene.parts.size() && scene.parts[city->hero.part].visible;
#else
        return false;
#endif
    }

    void reset_photo() {
        photo.pose = 0;
        photo.frame = 0.5f;
        photo.yaw = city->hero.facing + 0.35f;
        photo.pitch = 0.16f;
        photo.distance = city->venom ? 5.1f : 4.0f;
        photo.angle = 0;
        photo.offset = {};
        frontend->dirty = true;
    }

    void open_photo() {
        if (!can_open_photo()) return;
        photo = {};
        const auto& hero = city->hero;
        const auto count = scene.parts[hero.part].vertex_count;
        for (const auto& preset : photo_presets) {
            if ((hero.venom && (preset.motion == CityMotion::WebShot || preset.motion == CityMotion::Swing)) ||
                (!hero.venom && (preset.motion == CityMotion::GrabMiss || preset.motion == CityMotion::BigTakeoff)))
                continue;
            const auto& clip = hero.clips[static_cast<std::size_t>(preset.motion)];
            if (count && clip.frames && clip.positions.size() == clip.frames*count) photo.poses.push_back(preset);
        }
        reset_photo();
        front_show(FrontPage::Photo);
        release_play_cursor();
    }

    void close_photo() {
        photo = {};
        front_show(FrontPage::Pause);
#ifdef OPENUSM_HAS_VULKAN
        render_view->invalidate_frozen_world();
#endif
    }

    void photo_zoom(float change) {
        photo.distance = std::clamp(photo.distance*std::exp(change),1.15f,16.0f);
    }

    void photo_change_pose(int step) {
        const int count = static_cast<int>(photo.poses.size())+1;
        photo.pose = static_cast<std::size_t>((static_cast<int>(photo.pose)+step+count)%count);
        photo.frame = 0.5f;
        frontend->dirty = true;
    }

    void photo_key(WPARAM key) {
        switch (key) {
        case VK_ESCAPE: case VK_BACK: case VK_PAUSE: close_photo(); return;
        case VK_RETURN: case VK_SPACE: photo.capture = true; break;
        case VK_PRIOR: photo_change_pose(-1); break;
        case VK_NEXT: photo_change_pose(1); break;
        case 'Q': photo.frame = std::max(0.0f,photo.frame-0.05f); break;
        case 'E': photo.frame = std::min(1.0f,photo.frame+0.05f); break;
        case 'H': photo.hide_ui = !photo.hide_ui; break;
        case VK_HOME: reset_photo(); break;
        case VK_ADD: case VK_OEM_PLUS: photo_zoom(-0.16f); break;
        case VK_SUBTRACT: case VK_OEM_MINUS: photo_zoom(0.16f); break;
        default: return;
        }
        frontend->dirty = true;
    }

    void photo_gamepad(WORD pressed, unsigned triggers) {
        if (pressed & (XINPUT_GAMEPAD_B | XINPUT_GAMEPAD_START)) { close_photo(); return; }
        if (pressed & XINPUT_GAMEPAD_A) photo_key(VK_RETURN);
        if (pressed & XINPUT_GAMEPAD_X) photo_key('H');
        if (pressed & XINPUT_GAMEPAD_Y) photo_key(VK_HOME);
        if (pressed & XINPUT_GAMEPAD_LEFT_SHOULDER) photo_key(VK_PRIOR);
        if (pressed & XINPUT_GAMEPAD_RIGHT_SHOULDER) photo_key(VK_NEXT);
        if (pressed & XINPUT_GAMEPAD_DPAD_LEFT) photo_key('Q');
        if (pressed & XINPUT_GAMEPAD_DPAD_RIGHT) photo_key('E');
        if (pressed & XINPUT_GAMEPAD_DPAD_UP) photo_zoom(-0.16f);
        if (pressed & XINPUT_GAMEPAD_DPAD_DOWN) photo_zoom(0.16f);
        if (triggers & 1u) photo.angle -= 0.26f;
        if (triggers & 2u) photo.angle += 0.26f;
    }

    void photo_poll(const CityPadInput& pad, bool focused, ULONGLONG now) {
        const float dt = photo.tick ? std::min(static_cast<float>(now-photo.tick)*0.001f,0.05f) : 0.0f;
        photo.tick = now;
        if (photo.notice_until && now >= photo.notice_until) {
            photo.notice_until = 0;
            frontend->dirty = true;
        }
        if (!focused) return;
        const auto held = [](int key) { return (GetAsyncKeyState(key) & 0x8000) != 0 ? 1.0f : 0.0f; };
        photo.yaw += (held(VK_LEFT)-held(VK_RIGHT)-pad.look[0])*dt*1.65f;
        photo.pitch = std::clamp(photo.pitch+(held(VK_UP)-held(VK_DOWN)+pad.look[1])*dt*1.4f,-1.25f,1.25f);
        photo.offset[0] = std::clamp(photo.offset[0]+(held('D')-held('A')+pad.movement[0])*dt*2,-4.0f,4.0f);
        photo.offset[1] = std::clamp(photo.offset[1]+(held('W')-held('S')+pad.movement[1])*dt*2,-3.0f,3.0f);
        photo.angle += (held('C')-held('Z'))*dt*1.4f;
        photo_gamepad(pad.physical_pressed,pad.triggers_pressed);
    }

    void photo_camera(Vec& eye, Vec& direction, Vec& up, float& fov) const {
        const auto& hero = city->hero;
        Vec target = hero.body.position;
        target[1] += hero.venom ? 1.35f : 1.03f;
        const Vec right{-std::cos(photo.yaw),0,std::sin(photo.yaw)};
        for (std::size_t i = 0; i < 3; ++i) target[i] += right[i]*photo.offset[0];
        target[1] += photo.offset[1];
        const float horizontal = photo.distance*std::cos(photo.pitch);
        const Vec desired{target[0]+horizontal*std::sin(photo.yaw),target[1]+photo.distance*std::sin(photo.pitch),
                          target[2]+horizontal*std::cos(photo.yaw)};
        eye = city_camera_position(target,desired);
        for (std::size_t i = 0; i < 3; ++i) direction[i] = target[i]-eye[i];
        if (dot(direction,direction) < 1e-6f)
            for (std::size_t i = 0; i < 3; ++i) direction[i] = target[i]-desired[i];
        up = {0,1,0};
        fov = 0.72f;
    }

    // Replace only the vertices submitted this frame. The actor, camera rig,
    // animation clocks and save state keep their gameplay values.
    struct PhotoMesh {
        Scene& scene;
        std::size_t first = 0;
        std::vector<Vertex> original;
        explicit PhotoMesh(Scene& source) : scene(source) {}
        PhotoMesh(const PhotoMesh&) = delete;
        ~PhotoMesh() {
            if (!original.empty()) std::copy(original.begin(),original.end(),scene.vertices.data()+first);
        }
    };

    void photo_pose_mesh(PhotoMesh& undo) {
        if (!photo_active() || (!photo.pose && photo.angle == 0)) return;
        const auto& hero = city->hero;
        if (hero.part >= scene.parts.size()) return;
        const auto& part = scene.parts[hero.part];
        if (!part.visible || part.first_vertex+part.vertex_count > scene.vertices.size()) return;
        const auto* clip = photo.pose ? &hero.clips[static_cast<std::size_t>(photo.poses[photo.pose-1].motion)] : nullptr;
        if (clip && (!clip->frames || clip->positions.size() != clip->frames*part.vertex_count)) return;
        const auto start = scene.vertices.data()+part.first_vertex;
        undo.first = part.first_vertex;
        undo.original.assign(start,start+part.vertex_count);
        const Vec up = hero.presented_up, forward = hero.presented_forward;
        const Vec right = unit(cross(up,forward));
        const auto origin = city_actor_origin(hero,up);
        const float sine = std::sin(photo.angle), cosine = std::cos(photo.angle);
        const auto world_vector = [&](const Vec& v) {
            const float x = v[0]*cosine+v[2]*sine;
            const float z = v[2]*cosine-v[0]*sine;
            return Vec{x*right[0]+v[1]*up[0]+z*forward[0],
                       x*right[1]+v[1]*up[1]+z*forward[1],x*right[2]+v[1]*up[2]+z*forward[2]};
        };
        const auto local_vector = [&](const Vec& v) { return Vec{dot(v,right),dot(v,up),dot(v,forward)}; };
        const float cursor = clip ? photo.frame*static_cast<float>(clip->frames-1) : 0.0f;
        const auto a = static_cast<std::size_t>(cursor);
        const auto b = clip ? std::min(a+1,clip->frames-1) : 0;
        for (std::size_t i = 0; i < part.vertex_count; ++i) {
            auto& v = scene.vertices[part.first_vertex+i];
            Vec position{v.x-origin[0],v.y-origin[1],v.z-origin[2]};
            auto local = local_vector(position);
            auto normal = local_vector(v.normal);
            if (clip) {
                const auto ai = a*part.vertex_count+i, bi = b*part.vertex_count+i;
                const float mix = cursor-static_cast<float>(a);
                for (std::size_t k = 0; k < 3; ++k) {
                    local[k] = clip->positions[ai][k]+(clip->positions[bi][k]-clip->positions[ai][k])*mix;
                    if (clip->normals.size() == clip->positions.size())
                        normal[k] = clip->normals[ai][k]+(clip->normals[bi][k]-clip->normals[ai][k])*mix;
                }
            }
            position = world_vector(local);
            v.x = position[0]+origin[0];
            v.y = position[1]+origin[1];
            v.z = position[2]+origin[2];
            v.normal = unit(world_vector(normal));
        }
    }

    void photo_overlay(ULONGLONG now) {
        const bool pad = pad_prompts();
        const char* framing = pad ? "RS ORBITA   LS ENCUADRE   ARR/ABA ZOOM   LT/RT GIRAR" :
                                   "FLECHAS ORBITA   WASD ENCUADRE   RUEDA ZOOM   Z/C GIRAR";
        const char* pose_controls = pad ? "LB/RB POSE   IZQ/DER FOTOGRAMA   Y REINICIAR" :
                                         "RE PAG/AV PAG POSE   Q/E FOTOGRAMA   INICIO REINICIAR";
        const char* pose_name = photo.pose ? photo.poses[photo.pose-1].name : "POSE ACTUAL";
        const char* notice = photo.notice_until ? (photo.saved ? "FOTO GUARDADA" : "ERROR AL GUARDAR") : "";
#if OPENUSM_REMASTER
        if (ui_new(Part::Pause)) {
            namespace rm = openusm::remaster;
            const auto translated = [](const char* value) { return rm::latin(openusm::ui::tr_menu(value)); };
            rm::PhotoHud v;
            v.theme = city->venom ? rm::Theme::Venom : rm::Theme::Spider;
            v.title = translated("MODO FOTO");
            v.pose = translated(pose_name);
            if (photo.pose) v.position = photo.frame;
            v.status = translated(notice);
            v.failed = photo.notice_until && !photo.saved;
            v.framing = translated(framing);
            v.pose_controls = translated(pose_controls);
            v.actions = {{pad ? L"A" : L"Enter",translated("CAPTURAR")},
                         {pad ? L"X" : L"H",translated("OCULTAR")},
                         {pad ? L"B" : L"Esc",translated("VOLVER")}};
            RemasterKey key;
            key.add(L"photo").add(v.title).add(v.pose).add(photo.pose)
               .add(static_cast<int>(std::lround(photo.frame*100)))
               .add(v.status).add(v.framing).add(v.pose_controls).add(static_cast<int>(v.theme));
            remaster_show(std::move(key),[&](rm::Painter& paint) { paint.photo_hud(v); });
            overlay_fit = OverlayFit::Window;
            front_canvas_tick = now;
            frontend->dirty = false;
            return;
        }
#endif
        const auto canvas_width = front_canvas_width();
        HudCanvas canvas(canvas_width,hud_scale());
        canvas.set_layout_stretch(true);
        const auto panel_quad = [&](float x, float y, float w, float h, std::uint32_t color) {
            canvas.quad({{{x,y,0,0,color},{x,y+h,0,0,color},{x+w,y,0,0,color},{x+w,y+h,0,0,color}}},nullptr);
        };
        const auto label = [&](const char* text, float x, float y, float scale = 0.72f) {
            frontend_label(canvas,*frontend,text,x,y,0xfff4f4f4,scale,1,16);
        };
        panel_quad(14,365,612,100,0xe0111825);
        panel_quad(14,365,612,2,city->venom ? 0xffad89e0u : 0xffef6052u);
        label("MODO FOTO",27,384,0.96f);
        label(pose_name,174,384);
        const auto percent = std::to_string(static_cast<int>(std::lround(photo.frame*100)))+"%";
        if (photo.pose) label(percent.c_str(),348,384);
        if (*notice) label(notice,428,384);
        label(framing,27,408);
        label(pose_controls,27,429);
        label(pad ? "A CAPTURAR   X OCULTAR   B VOLVER" :
                    "ENTER CAPTURAR   H OCULTAR   ESC VOLVER",27,450);
        upload_overlay(canvas.finish());
        overlay_fit = OverlayFit::Window;
        front_canvas_tick = now;
        frontend->dirty = false;
    }

    void photo_notice(bool saved) {
        photo.saved = saved;
        photo.notice_until = GetTickCount64()+3500;
        frontend->dirty = true;
    }

    void verify_photo_mode(const std::wstring& capture_file) {
        if (!options.hidden || !std::getenv("USMPROJECT_TEST_PHOTO")) return;
        settle_pause();
        const int initial_slot = frontend->pause_menu.selected();
        for (int i = 0; i <= pause_ui::kRootSlots && frontend->pause_menu.selected() != pause_ui::kPhotoSlot; ++i)
            front_key(VK_DOWN);
        if (frontend->pause_menu.selected() != pause_ui::kPhotoSlot) fail("Photo Mode row unavailable");
        front_gamepad(XINPUT_GAMEPAD_A);
        if (!photo_active() || photo.poses.empty()) fail("Photo Mode did not open or has no poses");
        const auto body_position = city->hero.body.position;
        const auto motion = city->hero.motion;
        const auto hero_time = city->hero.time;
        const auto first = scene.parts[city->hero.part].first_vertex;
        const auto before = scene.vertices[first];
        front_gamepad(XINPUT_GAMEPAD_RIGHT_SHOULDER);
        front_gamepad(XINPUT_GAMEPAD_DPAD_RIGHT);
        if (photo.pose != 1 || photo.frame <= 0.5f) fail("Photo pose or frame control did not work");
        {
            PhotoMesh restore(scene);
            photo_pose_mesh(restore);
            const bool moved = !std::equal(restore.original.begin(),restore.original.end(),scene.vertices.data()+first,
                [](const Vertex& a, const Vertex& b) { return a.x == b.x && a.y == b.y && a.z == b.z; });
            if (!moved)
                fail("Photo preset did not move the hero mesh");
        }
        if (scene.vertices[first].x != before.x) fail("Photo preset leaked into gameplay geometry");
        photo.yaw += 0.45f;
        photo_zoom(-0.2f);
        const auto dotted = capture_file.rfind(L'.');
        const auto suffix = city->venom ? L"-venom-photo-ui.bmp" : L"-photo-ui.bmp";
        if (!capture_file.empty() && !render(capture_file.substr(0,dotted)+suffix))
            fail("Photo controls did not render");
        front_gamepad(XINPUT_GAMEPAD_A);
        for (int i = 0; i < 20 && photo.capture; ++i) render({});
        if (photo.capture || !photo.saved || !front_overlay()) fail("Photo PNG did not save");
        front_gamepad(XINPUT_GAMEPAD_B);
        if (photo_active() || frontend->page != FrontPage::Pause || city->hero.body.position != body_position ||
            city->hero.motion != motion || city->hero.time != hero_time)
            fail("Photo Mode changed the paused gameplay state");
        for (int i = 0; i <= pause_ui::kRootSlots && frontend->pause_menu.selected() != initial_slot; ++i)
            front_key(VK_DOWN);
        std::printf("PHOTO_MODE_TEST hero=%s poses=ok png=ok resume=ok\n",city->venom ? "Venom" : "Spider-Man");
    }

    void save_photo(UINT photo_width, UINT photo_height, std::vector<std::uint8_t>& bgra) {
        photo.capture = false;
        std::filesystem::path pending;
        try {
            if (frontend->storage.empty() || !photo_width || !photo_height ||
                bgra.size() != std::uint64_t{photo_width}*photo_height*4 || bgra.size() > UINT_MAX)
                fail("Photo storage or pixels unavailable");
            const auto folder = frontend->storage/"Photos";
            std::filesystem::create_directories(folder);
            SYSTEMTIME now{};
            GetLocalTime(&now);
            wchar_t name[96]{};
            std::swprintf(name,std::size(name),L"USMProject-%04u%02u%02u-%02u%02u%02u-%03u-%lu.png",
                now.wYear,now.wMonth,now.wDay,now.wHour,now.wMinute,now.wSecond,now.wMilliseconds,GetCurrentProcessId());
#ifdef OPENUSM_LINUX_PORT
            std::string narrow_name; // [linux-port]
            for (const wchar_t* q = name; *q; ++q) narrow_name.push_back(static_cast<char>(*q));
            const auto file = folder/narrow_name;
            pending = file;
            pending += ".tmp";
#else
            const auto file = folder/name;
            pending = file;
            pending += L".tmp";
#endif
#ifdef OPENUSM_LINUX_PORT
            { // [linux-port] PNG codec replaces WIC (stubbed on Linux)
                for (std::size_t i = 3; i < bgra.size(); i += 4) bgra[i] = 255;
                std::vector<std::uint8_t> png;
                // bgra is BGRA order; the codec writes RGBA: swap R/B first.
                std::vector<std::uint8_t> rgba(bgra.size());
                for (std::size_t i = 0; i + 3 < bgra.size(); i += 4) {
                    rgba[i] = bgra[i+2]; rgba[i+1] = bgra[i+1]; rgba[i+2] = bgra[i]; rgba[i+3] = bgra[i+3];
                }
                if (!openusm::port::encode_png_rgba(photo_width,photo_height,rgba.data(),rgba.size(),png))
                    fail("PNG encode failed");
                std::ofstream out(pending,std::ios::binary|std::ios::trunc);
                if (!out) fail("Open photo file");
                out.write(reinterpret_cast<const char*>(png.data()),static_cast<std::streamsize>(png.size()));
                if (!out) fail("Write photo");
            }
#else
            {
                struct Apartment {
                    HRESULT result = CoInitializeEx(nullptr,COINIT_APARTMENTTHREADED);
                    ~Apartment() { if (SUCCEEDED(result)) CoUninitialize(); }
                } apartment;
                if (apartment.result != RPC_E_CHANGED_MODE) require_hr(apartment.result,"Initialize photo encoder");
                Com<IWICImagingFactory> factory;
                Com<IWICStream> stream;
                Com<IWICBitmapEncoder> encoder;
                Com<IWICBitmapFrameEncode> frame;
                require_hr(CoCreateInstance(CLSID_WICImagingFactory,nullptr,CLSCTX_INPROC_SERVER,IID_IWICImagingFactory,
                    reinterpret_cast<void**>(factory.put())),"Create photo encoder");
                require_hr(factory->CreateStream(stream.put()),"Create photo stream");
                require_hr(stream->InitializeFromFilename(pending.c_str(),GENERIC_WRITE),"Open photo file");
                require_hr(factory->CreateEncoder(GUID_ContainerFormatPng,nullptr,encoder.put()),"Create PNG encoder");
                require_hr(encoder->Initialize(stream.get(),WICBitmapEncoderNoCache),"Initialize PNG");
                require_hr(encoder->CreateNewFrame(frame.put(),nullptr),"Create PNG frame");
                require_hr(frame->Initialize(nullptr),"Initialize PNG frame");
                require_hr(frame->SetSize(photo_width,photo_height),"Set PNG size");
                auto format = GUID_WICPixelFormat32bppBGRA;
                require_hr(frame->SetPixelFormat(&format),"Set PNG format");
                if (!IsEqualGUID(format,GUID_WICPixelFormat32bppBGRA)) fail("Unsupported PNG pixel format");
                for (std::size_t i = 3; i < bgra.size(); i += 4) bgra[i] = 255;
                require_hr(frame->WritePixels(photo_height,photo_width*4,static_cast<UINT>(bgra.size()),bgra.data()),"Write photo");
                require_hr(frame->Commit(),"Finish PNG frame");
                require_hr(encoder->Commit(),"Finish PNG");
            }
#endif
#ifdef OPENUSM_LINUX_PORT
            { std::error_code ec; std::filesystem::rename(pending,file,ec); if (ec) fail("Could not save photo"); } // [linux-port]
#else
            if (!MoveFileExW(pending.c_str(),file.c_str(),0)) fail("Could not save photo");
#endif
            std::printf("PHOTO_SAVED %ux%u %s\n",width,height,utf8(file.wstring()).c_str());
            photo_notice(true);
        } catch (const std::exception& error) {
#ifdef OPENUSM_LINUX_PORT
            if (!pending.empty()) { std::error_code ec; std::filesystem::remove(pending,ec); } // [linux-port]
#else
            if (!pending.empty()) DeleteFileW(pending.c_str());
#endif
            std::fprintf(stderr,"USMProject photo: %s\n",error.what());
            photo_notice(false);
        }
    }

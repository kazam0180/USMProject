// NATIVE: included inside App. Menus publish only between frames.
    openusm::mods::Runtime mods;
    mutable ModsRows mods_rows;
    ModsCatalog mods_catalog;
    std::unique_ptr<ModsCatalogScan> mods_catalog_scan;
    void mods_catalog_start() {
        if (mods_catalog.complete || mods_catalog_scan || mods.draft.entries.empty() || options.no_mods) return;
        // Synchronous fixture tests inspect all warnings without rendering
        // a frame. Animated entry tests use the same path as the game.
        if (options.hidden && !mods_slides) { mods_catalog.collect(mods.game); return; }
        auto scan=std::make_unique<ModsCatalogScan>();
        scan->root=mods.game;
        scan->work=CreateThreadpoolWork(&ModsCatalogScan::callback,scan.get(),nullptr);
        if (!scan->work) return;  // optional warnings remain unknown
        mods_catalog_scan=std::move(scan);
        SubmitThreadpoolWork(mods_catalog_scan->work);
    }
    void mods_catalog_poll() {
        if (!mods_catalog_scan || !mods_catalog_scan->finished.load(std::memory_order_acquire)) return;
        mods_catalog=std::move(mods_catalog_scan->result);
        mods_catalog_scan.reset();
        if (!mods_open || !mods_catalog.complete) return;
        // Revalidate the current draft, never the one from scan start.
        mods.draft.resolve([&](const auto& c){return mods_catalog.known(c);});
        frontend->dirty=true;
    }
    bool mods_open=false, mods_conflicts=false;
    std::size_t mods_selected=0, mods_filter=0, mods_detail=0, mods_tool=0;
    // Remaster has two rows of actions below the list. The red highlight
    // belongs to only one of them; the list keeps the mod being edited.
    static constexpr std::size_t kModsColumns=6;
    bool mods_on_tools=false;
    std::array<int,2> mods_pointer{{-1,-1}};
    bool mods_ui_art=false; // an applied mod replaces interface images: compose them at the display's size
    std::map<unsigned,std::string> mods_original_text;
    std::array<HudFont,5> mods_original_fonts{};
    void mods_refresh() {
        namespace mod=openusm::mods;
        mods_rows.tables.clear();
        const auto data=mod::snapshot();
        mods_ui_art=std::any_of(data->library.entries.begin(),data->library.entries.end(),[](const auto& e) {
            return e.applied() && std::any_of(e.mod.changes.begin(),e.mod.changes.end(),[](const auto& c){return c.kind=="ui";});
        });
        if (frontend) {
            auto& front=*frontend;
            if (mods_original_text.empty()) {
                mods_original_text=front.localized;
                mods_original_fonts=front.fonts;
            }
            front.localized=mods_original_text;
            const auto lang=mod::lower(openusm::world::game_language_name(options.language));
            for (const auto& p : data->texts) if (p.first==lang || p.first==lang.substr(0,2) ||
                (lang=="spanish" && p.first=="es") || (lang=="german" && p.first=="de"))
                for (const auto& item : p.second) front.localized[item.first]=item.second;
            front.fonts=mods_original_fonts;
            front.fonts[1]=mods_font(front.fonts[1],"i_upupandaway");
            front.fonts[3]=mods_font(front.fonts[3],"i_button_icons");
            front.fonts[4]=mods_font(front.fonts[4],"damnnoisykids");
            front.message_box.fonts=front.fonts;
            front.dirty=true;
            remaster_front_key.clear();
            remaster_hud_key.clear();
            // A freshly generated portrait can reuse the previous image's
            // address. Invalidate the health cards as well as the chase HUD.
            for (auto& card : cards) card.key.clear();
            remaster_pictures.clear();
            if (front.unlock) {
                mods_outfits(*front.unlock);
                if (front.unlock->screen==unlock_ui::UnlockScreen::Costumes) unlock_sync_model();
            }
            if (city) {
                city->map_fonts=front.fonts;
                city->combo_fonts=front.fonts;
                city->subtitle_font=front.fonts[1];
                if (city->vitals_hud) city->vitals_hud->fonts=front.fonts;
                if (city->campaign) city->campaign->navigation.tutorial.fonts=front.fonts;
            }
        }
        hud_state.reset();
#ifdef OPENUSM_HAS_VULKAN
        if (render_view && (!scene.textures.empty() || !effect_images.empty())) vulkan_scene_dirty=true;
#endif
        if (device_ready) {
            std::vector<Com<IDirect3DTexture9>> fresh;
            for (const auto& tex : scene.textures)
                fresh.push_back(tex.has_pixels()?upload_image(*mods_rows.pixels(tex)):Com<IDirect3DTexture9>{});
            std::vector<Com<IDirect3DTexture9>> mod_sprites;
            for (const auto& tex : effect_images) mod_sprites.push_back(upload_image(*mods_rows.pixels(tex)));
            textures.swap(fresh);
            effect_textures.swap(mod_sprites);
        }
    }
#include "mods_deferred.inl"
    void mods_model_refresh(const openusm::mods::Bundle& prior,unsigned suit=0) {
        const auto current_mods=openusm::mods::snapshot();
        if (!suit && prior.packs.empty() && current_mods->packs.empty()) return;
        if (!city && !frontend && !options.pack.empty() && options.row && options.mesh) {
            auto next=load_scene(options);
            apply_scene(std::move(next),std::nullopt,true);
            return;
        }
        if (!city || city->igc || city->stream_job.job || city->hero.model.parts.empty()) return;
        auto& player=city->hero;
        const auto file=std::filesystem::path(player.model.parts.front().pack).filename();
        const auto key=openusm::mods::pack_key(file.u8string());
        if (!suit && ((!prior.packs.count(key) && !current_mods->packs.count(key)) ||
            (key!="ultimate_spiderman" && key!="venom" && key!="venom_spider"))) return;
        const auto game_pack=read_pack_image((mods.game/"GAME.PCPACK").wstring());
        auto fresh=load_city_fighter(mods.game,game_pack,options.texture_mode,player.venom,player.mission_combat,false,
            suit==2 || (!suit && key=="venom_spider") ? L"VENOM_SPIDER.PCPACK" : L"");
        // Preserve the player controller, mission VM, camera, health and audio.
        const auto swap_appearance=[&] {
            std::swap(player.model,fresh.model);
            std::swap(player.clips,fresh.clips);
            std::swap(player.als,fresh.als);
            std::swap(player.als_next,fresh.als_next);
            std::swap(player.face_offsets,fresh.face_offsets);
            std::swap(player.origin_y,fresh.origin_y);
        };
        swap_appearance();
        try { apply_scene(stream_city(*city,options.texture_mode)); }
        catch (...) { swap_appearance(); throw; }
    }
    bool mods_apply(bool models) {
        mods_catalog_poll();
        if (models && city && mods_unsafe_frame()) {
            mods_wait=mods.draft;
            mods_wait_venom=city->venom;
            mods.message="Modelo pendiente hasta que termine la carga o la escena";
            if (frontend) { frontend->notice=mods.message; frontend->dirty=true; mods_sound("toggle"); }
            return false;
        }
        mods_wait.reset();
        const auto previous_mods=openusm::mods::snapshot();
        bool success=mods.apply(models);
        if (success) {
            try {
                if (models) mods_model_refresh(*previous_mods);
                mods_refresh();
                const auto current_mods=openusm::mods::snapshot();
                if (current_mods->music!=previous_mods->music) audio.refresh_music();
            } catch (const std::exception& ex) {
                mods.rollback(previous_mods);
                success=false;
                mods.message=std::string("No se pudo actualizar la escena: ")+ex.what();
            }
            mods.draft.resolve([&](const auto& c){return mods_catalog.known(c);});
            unsigned total=0, outfits=0;
            for (const auto& e : mods.draft.entries) {
                if (!e.requested) continue;
                if (e.broken()) { success=false; continue; }
                ++total;
                if (e.mod.mode=="add") ++outfits;
                for (const auto& c : e.mod.changes) {
                    const auto known=mods_catalog.known(c);
                    if ((known && !*known) || ((c.kind=="music" || c.kind=="sound") && audio.ready() && !audio.has_track(c.hash))) {
                        success=false;
                        mods.message="Destino no encontrado: "+c.target;
                    }
                }
            }
            if (success && mods.draft.notices.empty()) {
                mods.message="Aplicado. Mods activos: "+std::to_string(total);
                if (outfits) mods.message+=". Elegí las variantes en Trajes.";
            }
        }
        if (frontend) {
            frontend->dirty=true;
            frontend->notice=openusm::mods::to_latin(mods.message);
            mods_sound(success?"accept":"error");
        }
        std::printf("MODS %s\n",mods.message.c_str());
        return success;
    }
    bool mods_shortcut(WPARAM key) {
        if (options.no_mods || (frontend && frontend->binding_capture)) return false;
        if (key==VK_F5 || key==VK_F6) {
            namespace input=openusm::world::input;
            for (std::size_t i=0; i<input::kActionCount; ++i)
                if (bindings.bound(static_cast<input::Action>(i),1,key==VK_F5 ? 0x3f : 0x40)) return false;
            mods_apply(key==VK_F6);
            if (mods_open && !remaster()) {
                mods_ui.pictures.clear();
                mods_notice(mods_phrase(mods.message));
            }
            return true;
        }
        return false;
    }
    void mods_enter() {
        if (!frontend || options.no_mods) return;
        if (frontend->unlock) mods_stop_bonus(*frontend->unlock);
        mods.restore();
        mods.message.clear();
        mods_sound("accept");
        mods.draft=openusm::mods::discover(mods.folder,ui_any()?"remaster":"original",mods.draft.state());
        if (!mods.draft.entries.empty()) {
            mods_catalog_start();
            mods.draft.resolve([&](const auto& c){return mods_catalog.known(c);});
        }
        mods_selected=mods_filter=mods_detail=mods_tool=0;
        mods_conflicts=false;
        mods_open=true;
        mods_on_tools=remaster() && mods.draft.entries.empty();
        mods_pointer={-1,-1};
        frontend->dirty=true;
        if (!remaster()) mods_retail_enter();
    }
    std::vector<std::size_t> mods_list() const {
        static const char* types[]={"","skin","model","texture","font","music"};
        std::vector<std::size_t> ids;
        for (std::size_t i=0;i<mods.draft.entries.size();++i) {
            const auto& e=mods.draft.entries[i];
            if (mods_conflicts && std::none_of(e.findings.begin(),e.findings.end(),
                [](const auto& f){return f.level==openusm::mods::Level::conflict;})) continue;
            if (mods_filter==6) {
                if (std::find(types+1,types+6,e.mod.type)!=types+6) continue;
            } else if (mods_filter && e.mod.type!=types[mods_filter]) continue;
            ids.push_back(i);
        }
        return ids;
    }
    void mods_export() {
        try {
            const auto& chosen=city ? city->hero.model : scene;
            std::set<std::uint32_t> written;
            for (const auto& tex : chosen.textures) if (tex.has_pixels() && !tex.source.pack.empty()) {
                const auto& table=mods_rows.index(tex.source.pack);
                const auto row=table.ids.find(tex.source.row);
                if (row==table.ids.end() || !written.insert(row->second).second) continue;
                openusm::mods::export_image(mods.folder,row->second,*tex.image);
            }
            mods.message=written.empty()?"Elegí un personaje en la ciudad":"PNG exportados: "+std::to_string(written.size());
        } catch (const std::exception& e) { mods.message=e.what(); }
    }
    // Keyboard and gamepad both enter here. Horizontal edges wrap in the
    // same row. A vertical edge returns to the selected mod, if there is one.
    void mods_move_focus(WPARAM key,std::size_t count) {
        const bool horizontal=key==VK_LEFT || key==VK_RIGHT;
        const bool down=key==VK_DOWN;
        if (!count) mods_on_tools=true;
        if (!mods_on_tools) {
            if (horizontal) {
                mods_on_tools=true;
                mods_tool=key==VK_LEFT?kModsColumns-1:0;
            } else if (down?mods_selected+1<count:mods_selected>0) {
                if (down) ++mods_selected;
                else --mods_selected;
                mods_detail=0;
            } else {
                mods_on_tools=true;
                mods_tool=mods_tool%kModsColumns+(down?0:kModsColumns);
            }
        } else if (horizontal) {
            const auto column=mods_tool%kModsColumns;
            const auto step=key==VK_LEFT?kModsColumns-1:1;
            mods_tool=mods_tool-column+(column+step)%kModsColumns;
        } else if (count && (mods_tool>=kModsColumns)==down) {
            mods_on_tools=false;
        } else {
            mods_tool=mods_tool%kModsColumns+(mods_tool<kModsColumns?kModsColumns:0);
        }
    }
    bool mods_key(WPARAM key) {
        if (!mods_open) {
            if (key=='M' && (frontend->page==FrontPage::Main || frontend->page==FrontPage::Pause) && !options.no_mods) {
                mods_enter();
                return true;
            }
            return false;
        }
        if (!remaster() && !mods_ui.running) {
            mods_ui.device=ModsDevice::Keys;
            return mods_retail_key(key);
        }
        auto& lib=mods.draft;
        auto ids=mods_list();
        auto n=ids.size();
        if (mods_selected>=n) mods_selected=0;
        frontend->dirty=true;
        if (key==VK_ESCAPE || key==VK_BACK) {
            mods_open=false;
            mods_sound("back");
            mods.restore();
            remaster_front_key.clear();
            return true;
        }
        if (key==VK_UP || key==VK_DOWN || key==VK_LEFT || key==VK_RIGHT || key==VK_TAB || key==VK_NEXT || key==VK_PRIOR || key=='C') mods_sound("move");
        if (key==VK_UP || key==VK_DOWN || key==VK_LEFT || key==VK_RIGHT) mods_move_focus(key,n);
        else if (key==VK_PRIOR && mods_detail) --mods_detail;
        else if (key==VK_NEXT) ++mods_detail;
        else if (key==VK_TAB) { mods_filter=(mods_filter+1)%7; mods_selected=mods_detail=0; }
        else if (key=='C') { mods_conflicts=!mods_conflicts; mods_selected=mods_filter=mods_detail=0; }
        else if (key=='R') mods_apply(true);
        else if (key=='D') { for (auto& e : lib.entries) e.requested=false; lib.resolve(); mods.message="R para aplicar"; mods_sound("toggle"); }
        else if (key=='N') mods.create(mods_pad_isolated()?mods_pad_temp:std::filesystem::path{}); // MODS: isolated destination
        else if (key=='E') { lib.editing=!lib.editing; mods.message="R para aplicar"; mods_sound("toggle"); }
        else if (key=='X' && (!options.hidden || mods_pad_isolated())) mods_export(); // MODS: isolated export
        else if (key=='O' && mods_pad_isolated()) mods_pad_folder=true; // MODS: never launch Explorer in tests
        else if (key=='O' && !options.hidden) {
            std::error_code ec;
            std::filesystem::create_directories(mods.folder,ec);
            if (!ec) ShellExecuteW(window,L"open",wide(mods.folder.u8string()).c_str(),nullptr,nullptr,SW_SHOWNORMAL); // [linux-port] wide path
        } else if (key==VK_RETURN) {
            static constexpr WPARAM commands[]={VK_SPACE,'U','J',VK_TAB,'C','R','O','D','N','E','X',VK_NEXT};
            static_assert(std::size(commands)==2*kModsColumns);
            return mods_key(mods_on_tools?commands[mods_tool]:VK_SPACE);
        } else if (n && (key==VK_SPACE || key=='U' || key=='J')) {
            const auto idx=ids[mods_selected];
            const auto selected_dir=lib.entries[idx].dir;
            if (key==VK_SPACE) lib.entries[idx].requested=!lib.entries[idx].requested;
            else lib.move(idx,key=='U' ? -1 : 1);
            lib.resolve([&](const auto& c){return mods_catalog.known(c);});
            ids=mods_list();
            for (std::size_t i=0;i<ids.size();++i) if (lib.entries[ids[i]].dir==selected_dir) mods_selected=i;
            mods_detail=0;
            const bool invalid=std::any_of(lib.entries.begin(),lib.entries.end(),[](const auto& e){return e.requested && e.broken();});
            mods.message=invalid?"Revisá los errores del mod":"R para aplicar";
            mods_sound(invalid?"error":"toggle");
        }
        return true;
    }
    bool mods_mouse(int x,int y,bool click) {
        if (!mods_open) return false;
        if (!remaster()) return mods_retail_mouse(x,y,click);
        if (!click && mods_pointer==std::array<int,2>{x,y}) return true;
        mods_pointer={x,y};
        const auto size=front_display_size();
        if (size[0]<=0 || size[1]<=0) return true;
        const float sx=(static_cast<float>(x)-(static_cast<float>(width)-size[0])*0.5f)*640/size[0];
        const float sy=(static_cast<float>(y)-(static_cast<float>(height)-size[1])*0.5f)*480/size[1];
        if (sx>=16 && sx<624 && sy>=371 && sy<431) {
            const auto button=static_cast<std::size_t>((sx-16)*6/608)+kModsColumns*static_cast<std::size_t>((sy-371)/30);
            if (button>=2*kModsColumns) return true;
            if (!click && (!mods_on_tools || button!=mods_tool)) mods_sound("move");
            mods_on_tools=true;
            mods_tool=button;
            if (click) mods_key(VK_RETURN);
        } else if (sy>=68 && sy<338 && sx>=16 && sx<294) {
            const auto row=mods_selected/9*9+static_cast<std::size_t>((sy-68)/30);
            if (row<mods_list().size()) {
                if (!click && (mods_on_tools || mods_selected!=row)) mods_sound("move");
                mods_on_tools=false;
                if (mods_selected!=row) mods_detail=0;
                mods_selected=row;
                if (click) mods_key(VK_SPACE);
            }
        } else if (click && sy<48 && sx>520) mods_key(VK_ESCAPE);
        frontend->dirty=true;
        return true;
    }
    // Localize the message only when painting it. Runtime diagnostics and
    // the mod author's strings remain intact for logs and reloads.
    std::string mods_grid_notice() const {
        const auto& message=mods.message;
        if (message=="R para aplicar") return "R    "+mods_say("APLICAR LOS CAMBIOS");
        if (message.rfind("Creado ",0)==0) return mods_say("CREADO")+" "+openusm::mods::to_latin(message.substr(7));
        if (message.rfind("Ya existe ",0)==0) {
            static constexpr const char* exists[]={"ALREADY EXISTS","EXISTE DÉJÀ","BEREITS VORHANDEN","YA EXISTE","ESISTE GIÀ"};
            return openusm::mods::to_latin(exists[static_cast<std::size_t>(options.language)])+" "+message.substr(10);
        }
        if (message.rfind("No se pudo actualizar la escena: ",0)==0)
            return mods_say("NO SE APLICÓ NADA")+"  "+mods_phrase(message.substr(message.find(": ")+2));
        auto notice=mods_phrase(message);
        if (message.find(". Elegí las variantes en Trajes.")!=std::string::npos)
            notice+=". "+mods_say("TAMBIÉN SE ELIGE EN DESBLOQUEABLES, TRAJES.");
        return notice;
    }
    void mods_draw(ULONGLONG now) {
        if (!remaster()) { mods_draw_retail(now); return; }
        namespace mod=openusm::mods;
        auto& front=*frontend;
        auto* painter=&remaster_paint();
        painter->begin(width,height);
        remaster_backdrop(*painter);
        const std::uint32_t accent=0xffc52940u;
        const auto rect=[&](float x,float y,float w,float h,std::uint32_t color,const HudImage* img=nullptr) {
            if (img) {
                const float dx=static_cast<float>(width)/640,dy=static_cast<float>(height)/480;
                painter->picture(*img,x*dx+(dx-dy)*w*0.5f,y*dy,w*dy,h*dy);
            } else painter->mods_rect(x,y,w,h,color,color==accent);
        };
        const auto label=[&](std::string text,float x,float y,unsigned limit,float scale=0.65f,
                             std::uint32_t color=0xfff8f6eeu) {
            for (auto& c : text) if (c=='\n' || c=='\r' || c=='~') c=' ';
            painter->mods_label(openusm::remaster::latin(text),x,y,static_cast<float>(limit),scale,color);
        };
        const std::uint32_t cyan=0xff58d6ffu, selected=accent;
        rect(0,0,640,480,0xff0c1328u);
        rect(16,62,608,2,cyan);
        label(mods_conflicts?mods_say("CONFLICTOS"):"MODS",18,14,176,1.2f);
        const auto ids=mods_list();
        if (mods_selected>=ids.size()) mods_selected=0;
        label(mods_say(mods_filter_name(mods_filter))+"   "+std::to_string(ids.empty()?0:mods_selected+1)+" / "+std::to_string(ids.size()),
              204,21,148,0.75f,cyan);
        label(mods_say("MODO EDICIÓN")+"   "+mods_say(mods.draft.editing?"SÍ":"NO"),366,22,148,0.57f,cyan);
        label(mods_say("ESC")+" / B   "+mods_say("VOLVER"),522,21,102);
        if (ids.empty()) {
            mods_on_tools=true;
            label(mods_say(mods_conflicts?"NINGÚN MOD ACTIVO CAMBIA LO MISMO QUE OTRO":"NO HAY MODS DE ESTE TIPO"),24,87,260);
        }
        const auto start=mods_selected/9*9;
        for (std::size_t i=start;i<std::min(ids.size(),start+9);++i) {
            const auto& e=mods.draft.entries[ids[i]];
            const auto y=68.0f+30.0f*static_cast<float>(i-start);
            rect(16,y,278,28,i!=mods_selected?0xcd19243au:mods_on_tools?0xff314c6du:selected);
            if (mods_on_tools && i==mods_selected) rect(16,y,3,28,cyan);
            label(mod::to_latin(e.mod.name),22,y+7,179,0.67f);
            label(mods_say(mods_status(e)),210,y+8,78,0.51f,e.broken()||mods_clashes(e)?0xffffce72u:0xffdcf4ffu);
        }
        rect(305,68,319,268,0xcf10182cu);
        const auto data=mod::snapshot();
        if (!ids.empty()) {
            const auto& e=mods.draft.entries[ids[mods_selected]];
            const auto& m=e.mod;
            auto pic=data->previews.find(m.id);
            if (pic!=data->previews.end()) rect(550,77,64,64,0xffffffffu,pic->second.get());
            label(mod::to_latin(m.name),315,80,224,0.88f);
            label(mods_say(mods_kind(m.type))+mod::to_latin("  "+m.version+"  /  "+m.author),315,107,222,0.65f,cyan);
            label(m.id,315,126,224,0.56f);
            std::vector<std::string> lines;
            // mods_say, mods_finding and painter labels all use Latin-1.
            const auto wrap=[&](const std::string& line) {
                for (std::size_t offset=0;offset<line.size() && lines.size()<4096;offset+=46)
                    lines.push_back(line.substr(offset,46));
            };
            wrap(mod::to_latin(m.describe(mods_language())));
            for (const auto& issue : e.findings) wrap(mods_finding(e,issue));
            if (m.mode=="add") wrap(mods_say(e.equipped?"TRAJE EQUIPADO":"TAMBIÉN SE ELIGE EN DESBLOQUEABLES, TRAJES."));
            for (const auto& c : m.changes) {
                wrap(mods_say(mods_kind(c.kind))+mod::to_latin("  "+c.target+(c.pack.empty()?"":" ["+c.pack+"]")));
                wrap("    "+mod::to_latin(c.file));
                if (c.kind=="model") wrap(mods_say("UN MODELO CON OTRA FORMA PUEDE PERDER LOS GESTOS DE LA CARA."));
            }
            if (mods_detail*9>=lines.size()) mods_detail=0;
            for (auto i=mods_detail*9;i<std::min(lines.size(),mods_detail*9+9);++i)
                label(lines[i],315,151.0f+18*static_cast<float>(i%9),298,0.59f);
            if (lines.size()>9) label(mods_say("LEER MÁS")+"  "+std::to_string(mods_detail+1)+" / "+std::to_string((lines.size()+8)/9),
                315,315,300,0.57f,cyan);
        }
        label(mods_grid_notice(),19,345,603,0.62f,cyan);
        static constexpr const char* tools[]={"ACTIVAR","SUBIR EN LA LISTA","BAJAR EN LA LISTA","MOSTRAR","CONFLICTOS","APLICAR",
                                              "ABRIR LA CARPETA","APAGAR TODOS","CREAR UN MOD NUEVO","MODO EDICIÓN","EXPORTAR TEXTURAS","LEER MÁS"};
        static_assert(std::size(tools)==2*kModsColumns);
        for (std::size_t i=0;i<std::size(tools);++i) {
            const float x=16.0f+static_cast<float>(i%kModsColumns)*608.0f/6.0f,y=371.0f+30.0f*static_cast<float>(i/kModsColumns);
            rect(x,y,99,28,mods_on_tools && i==mods_tool?selected:0xff24334bu);
            const bool turn_off=i==0 && !ids.empty() && mods.draft.entries[ids[mods_selected]].requested;
            label(mods_say(turn_off?"APAGAR":tools[i]),x+5,y+6,90,0.6f);
        }
        static constexpr const char* keys[]={"LEFT / RIGHT   ACTIONS","GAUCHE / DROITE   ACTIONS","LINKS / RECHTS   AKTIONEN",
                                             "IZQ / DER   ACCIONES","SINISTRA / DESTRA   AZIONI"};
#if OPENUSM_REMASTER
        if (pad_prompts()) painter->mods_prompts(mods_on_tools);
        else
#endif
        if (mods_on_tools) label(mods_say("FLECHAS   CAMBIAR     ENTER / A   ACEPTAR     ESC / B   VOLVER"),19,448,605,0.61f);
        else label(mod::to_latin(keys[static_cast<std::size_t>(options.language)])+"      "+
                   mods_say("ENTER / A   ACEPTAR     ESC / B   VOLVER"),19,448,605,0.61f);
        upload_overlay(painter->finish());
        front.dirty=false;
        front_canvas_tick=now;
    }
#include "mods_retail_menu.inl"
#include "mods_reload_test.inl"
#include "mods_outfit_test.inl"
#include "mods_thumbnail_test.inl"
#include "mods_pad_export_test.inl" // MODS: hidden A2/A7 test
#include "mods_retail_test.inl" // MODS: hidden tour of the Original's pages
    // Walk the actual Main > Mods row and its shortcut with the supplied
    // --mods-dir. Keep animation on even in hidden runs, including the
    // first frame which draws both the outgoing menu and the incoming page.
    void verify_original_mods_entry(const std::wstring& capture) {
        if (remaster() || !options.hidden || options.no_mods)
            fail("Original Mods entry test requires --retail-ui --hidden and mods enabled");
        options.show_fps=true;
        options.hd_text=true;
        front_show(FrontPage::Main);
        const auto rows=front_rows();
        const auto item=std::find_if(rows.begin(),rows.end(),[](const auto& row){return row.action==FrontAction::Mods;});
        if (item==rows.end()) fail("No Mods row on the main menu");
        const auto index=static_cast<std::size_t>(item-rows.begin());
        for (std::size_t i=0;i<rows.size() && frontend->selected!=index;++i) front_key(VK_DOWN);
        if (frontend->selected!=index) fail("Could not select the Mods row");
        const auto frame=[&](const std::wstring& file) {
            frontend->dirty=true;
            if (!render(file)) fail("Could not present the Original Mods frame");
        };
        frame({});
        mods_slides=true;
        const auto before=openusm::mods::snapshot();
        for (const WPARAM key : {WPARAM(VK_RETURN),WPARAM('M')}) {
            front_key(key);
            if (!mods_open || !mods_sliding()) fail("Original Mods did not start opening");
            for (int step=0;step<90 && mods_sliding();++step) {
                mods_ui.tick=0;
                frame({});
                mods_ui.slide.update(1.0f/30.0f,pause_context());
            }
            if (mods_sliding() || !mods_open || mods_ui.page!=ModsView::List)
                fail("Original Mods list did not open");
            frame(key==VK_RETURN ? capture : std::wstring{});
            if (mods_ui.hot.empty()) fail("Original Mods list is not interactive");
            front_key(VK_ESCAPE);
            frame({});
            if (mods_open || frontend->page!=FrontPage::Main || frontend->selected!=index)
                fail("Original Mods did not return to the main menu");
        }
        if (before!=openusm::mods::snapshot()) fail("Opening Mods changed active content");
        mods_slides=false;
        std::printf("ORIGINAL_MODS_ENTRY entries=%zu row=1 shortcut=1 animation=1 return=1\n",mods.draft.entries.size());
    }
    void verify_mods(const std::wstring& capture) {
        if (std::getenv("OPENUSM_TEST_SUITS")) { verify_suits(capture); return; }
        if (std::getenv("OPENUSM_TEST_THUMBNAILS")) { mods_test_thumbnails(capture); return; }
        if (std::getenv("OPENUSM_TEST_OUTFITS")) { mods_test_outfits(capture); return; }
        if (!frontend) { verify_mods_reload(capture); return; }
        namespace mod=openusm::mods;
        namespace fs=std::filesystem;
        if (!options.hidden || !frontend) fail("Mods test requires a hidden menu");
        if (std::getenv("OPENUSM_TEST_ORIGINAL_MODS_ENTRY")) { verify_original_mods_entry(capture); return; }
        const auto temp=fs::temp_directory_path()/("mods-test-"+std::to_string(GetCurrentProcessId())+"-"+std::to_string(GetTickCount64()));
        if (!fs::create_directory(temp)) fail("Mods test requires a new temporary directory");
        const auto source=mods.folder;
        for (const auto& e : mods.draft.entries) {
            if (e.mod.id.rfind("example.",0)!=0 || !mod::valid_id(e.mod.id) || e.broken()) continue;
            const auto dir=temp/e.mod.id;
            if (!fs::create_directory(dir)) fail("Duplicate test mod");
            const auto copy=[&](const std::string& file,std::size_t max_bytes) {
                const auto path=mod::checked_file(e.dir,file,max_bytes);
                auto dest=dir/fs::u8path(file);
                fs::create_directories(dest.parent_path());
                if (!fs::exists(dest)) fs::copy_file(path,dest);
            };
            copy("mod.json",262144);
            for (const auto& c : e.mod.changes) {
                copy(c.file,mod::file_limit(c.kind));
                if (c.kind=="font") copy("glyphs.txt",262144);
            }
            if (fs::exists(e.dir/"preview.png")) copy("preview.png",4u<<20);
        }
        mods.folder=temp;
        if (const auto* probe=std::getenv("OPENUSM_TEST_PAD_EXPORT"); probe && std::string_view(probe)=="1") { // MODS: hidden A2/A7
            mods_test_pad_export(capture);
            mods.folder=source;
            return;
        }
        if (std::getenv("OPENUSM_TEST_MODS_MENU")) {
            mods_test_menu(capture);
            mods.folder=source;
            return;
        }
        front_show(FrontPage::Main);
        mods_enter();
        if (mods.draft.entries.size()!=12) fail("Expected twelve example mods in --mods-dir");
        for (auto& e : mods.draft.entries) e.requested=true;
        mods_apply(true);
        const auto pick=[&](const std::string& wanted) {
            for (auto& e : mods.draft.entries) if (e.mod.mode=="add") e.equipped=e.mod.id==wanted;
            if (!mods_apply(true)) fail("Could not equip test outfit");
        };
        const auto shirt_id=openusm::retail_hash("US_BODY_HIGH");
        if (mod::snapshot()->image("texture",shirt_id,"ultimate_spiderman") || mod::snapshot()->packs.size()!=1)
            fail("Unequipped characters changed a retail slot");
        pick("example.modelo_huesos");
        if (mod::snapshot()->packs.size()!=3 || mod::snapshot()->image("texture",shirt_id,"ultimate_spiderman"))
            fail("Character model did not occupy its own slot");
        pick("example.skin");
        auto data=mod::snapshot();
        unsigned active=0, conflicts=0;
        for (const auto& e : data->library.entries) {
            active+=e.active()?1u:0u;
            for (const auto& issue : e.findings) {
                if (issue.level==mod::Level::error) fail(e.mod.id+": "+issue.message);
                if (issue.level==mod::Level::conflict) ++conflicts;
            }
        }
        if (!audio.play("ALIASED_SOUND_FE_MM_ACCEPT",1,0,1,AudioLayer::Interface) ||
            !data->image("ui",openusm::retail_hash("collector"),"")) fail("Missing sound or bonus poster");
        const auto sky=openusm::retail_hash("nat_sky_day");
        const auto* first=data->image("texture",sky,"city_arena");
        const auto* shirt=data->image("texture",openusm::retail_hash("US_BODY_HIGH"),"ultimate_spiderman");
        if (active!=12 || data->music.size()!=1 || data->sounds.size()!=1 || conflicts<2 || !first || !shirt || !data->image("ui",openusm::retail_hash("I_HG_SPIDERMAN_ICON"),"") ||
            data->packs.size()!=1 || frontend->text(296)!="SEGUIR JUGANDO" ||
            frontend->fonts[1].atlas->rgba==mods_original_fonts[1].atlas->rgba) fail("Missing example replacements");
        const auto frame=[&](const wchar_t* tag) {
            auto out=fs::path(capture);
            if (!out.empty()) out.replace_filename(out.stem().wstring()+tag+out.extension().wstring());
            frontend->dirty=true;
            if (!render(out.wstring())) fail("Mods frame not presented");
        };
        frame(L"");
        mods_key('C');
        frame(L"-conflict");
        std::reverse(mods.draft.entries.begin(),mods.draft.entries.end());
        mods_apply(true);
        const auto flipped=mod::snapshot();
        const auto* second=flipped->image("texture",sky,"city_arena");
        if (!second || first->rgba==second->rgba) fail("Priority did not change");
        mods_open=false;
        unlock_open();
        auto& gallery=*frontend->unlock;
        if (gallery.costume_wheel.at.count!=unlock_ui::kCostumeCount+4 || gallery.root_wheel.at.count!=7 ||
            gallery.state.unlocked(5)!=unlock_ui::kPlatinumCount) fail("Extra entries missing");
        const auto snapshot_page=[&](){
            if (remaster()) remaster_gallery(RemasterKey{},GetTickCount64());
            else {
                HudCanvas canvas(640,hud_scale());
                draw_unlockables(canvas,*frontend);
                upload_overlay(canvas.finish());
            }

        };
        gallery.screen=unlock_ui::UnlockScreen::Costumes;
        for (std::size_t i=unlock_ui::kCostumeCount;i<gallery.costume_wheel.at.count;++i) {
            gallery.costume_wheel.at.selected=i;
            unlock_sync_model();
            snapshot_page();
        }
        gallery.screen=unlock_ui::UnlockScreen::LimitedEdition;
        unlock_sync_model();
        snapshot_page();
        for (std::size_t i=0;i<std::size(kCollectorBonus);++i) {
            mods_bonus(gallery,i);
            if (!gallery.bonus) fail("Bonus missing");
            if (collector.opening()) {
                for (int step=0;step<9000 && collector.opening();++step) {
                    Sleep(10);
                    if (!collector.tick(audio)) fail("Disc playback failed");
                }
                if (!collector.picture.width) fail("Disc frame missing");
                upload_overlay(collector.picture);
            }
            if (!audio.playing(AudioLayer::Collector)) fail("No audio on the collector slot");
            mods_stop_bonus(gallery);
        }
        std::printf("MODS_EXTRAS costumes=%zu bonus=%zu flags=%zu\n",gallery.costume_wheel.at.count,std::size(kCollectorBonus),gallery.state.unlocked(5));
        if (remaster()) {
            frontend->launch=FrontLaunch::Workout;
            remaster_front_key.clear();
            remaster_loading(RemasterKey{},GetTickCount64());
        }
        mods_open=true;
        const auto broken=temp/"example.skin"/"sample.png";
        std::ofstream(broken,std::ios::binary|std::ios::trunc)<<"broken";
        if (mods_apply(false) || mod::snapshot()!=flipped) fail("Reload did not retain the previous snapshot");
        mods.folder=source;
        std::printf("MODS_TEST active=%u conflicts=%u models=2 text=1 font=1 order=1 rollback=1 remaster=%d\n",
                    active,conflicts,remaster()?1:0);
    }

    // NATIVE: an explicit gauge icon wins over a generated head in Remaster.
    const HudImage* mods_portrait(const HudPanel& gauge) const {
        const auto data=openusm::mods::snapshot();
        if (data->images.empty()) return nullptr;
        for (const auto& item : gauge.quads) {
            if (item.name.size()<5 || item.name.compare(item.name.size()-5,5,"_icon")!=0) continue;
            for (const auto& part : item.sections) if (!part.texture.empty()) {
                const auto hash=openusm::retail_hash(part.texture);
                const auto* icon=data->image("ui",hash,gauge.art_id);
                if (!icon) icon=data->image("texture",hash,gauge.art_id);
                // The portrait classifier samples the third row.
                if (icon && icon->height>=3) return icon;
            }
        }
        return nullptr;
    }

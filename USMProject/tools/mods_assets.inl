// NATIVE: included after read_pack_rows. Both paths retain the logical retail name.
std::optional<Payload> mods_payload(const std::wstring& path,std::size_t ordinal,std::uint8_t type) {
    const auto image=openusm::mods::pack_bytes(path);
    if (!image) return {};
    const auto dir=openusm::format::parse_pcpack_directory(image->data(),image->size());
    if (dir) for (const auto& row : dir->tl_entries) if (row.vector_index==ordinal && row.tl_type==type) {
        const auto view=openusm::format::pcpack_payload_view(image->data(),image->size(),row);
        if (!view || !view->size) break;
        return Payload{{view->data,view->data+view->size},row.name_hash};
    }
    return {};
}
auto mods_pack(const std::wstring& path) -> decltype(openusm::fs::read_file(utf8(path))) {
    if (const auto image=openusm::mods::pack_bytes(path)) return std::vector<std::uint8_t>(*image);
    return openusm::fs::read_file(utf8(path));
}
// Only the presentation thread consults this index. A worker's upload-ahead
// remains a retail texture. Replaced images never alias a Vulkan retail key.
struct ModsRows {
    struct Table {
        std::string name;
        std::map<std::size_t,std::uint32_t> ids;
    };
    std::map<std::wstring,Table> tables;
    const Table& index(const std::wstring& path) {
        auto it=tables.try_emplace(path);
        auto& table=it.first->second;
        if (it.second) {
            table.name=openusm::mods::pack_key(std::filesystem::path(path).filename().u8string());
            const auto read=[&](const auto& dir) {
                if (dir) for (const auto& row : dir->tl_entries) if (row.tl_type==1)
                    table.ids.emplace(row.vector_index,row.name_hash);
            };
            if (const auto pack=openusm::mods::pack_bytes(path))
                read(openusm::format::parse_pcpack_directory(pack->data(),pack->size()));
            else {
                std::ifstream source(utf8(path),std::ios::binary|std::ios::ate); // [linux-port] native path
                read(read_pack_rows(source));
            }
        }
        return table;
    }
    const openusm::mods::Image* pixels(const SceneTexture& texture) {
        const auto& source=texture.source;
        const auto data=openusm::mods::snapshot();
        if (data->textures && !source.pack.empty()) {
            const auto& rows=index(source.pack);
            const auto i=rows.ids.find(source.row);
            if (i!=rows.ids.end()) if (const auto* img=data->image("texture",i->second,rows.name)) return img;
        }
        return texture.image.get();
    }
};

// NATIVE: one pass over the directory prefixes for mod target warnings.
// No negative answer without a successful, complete catalog.
struct ModsCatalog {
    std::set<std::string> names;
    std::map<std::uint32_t,std::set<std::string>> textures;
    bool complete=false;
    void collect(const std::filesystem::path& root,const std::atomic<bool>* cancelled=nullptr) {
        if (complete || !names.empty()) return;
        std::error_code ec;
        bool good=true;
        for (std::filesystem::directory_iterator it(root,ec),end; !ec && it!=end; it.increment(ec)) {
            if (cancelled && cancelled->load(std::memory_order_relaxed)) return;
            const auto& p=it->path();
            if (openusm::mods::lower(p.extension().u8string())!=".pcpack") continue;
            const auto key=openusm::mods::pack_key(p.filename().u8string());
            std::ifstream file(p,std::ios::binary|std::ios::ate);
            const auto rows=read_pack_rows(file);
            if (!rows) { good=false; continue; }
            names.insert(key);
            for (const auto& row : rows->tl_entries) if (row.tl_type==1 && row.payload_size) textures[row.name_hash].insert(key);
        }
        complete=good && !ec && !textures.empty();
        std::printf("MODS_CATALOG packs=%zu textures=%zu complete=%d\n",names.size(),textures.size(),complete?1:0);
    }
    std::optional<bool> known(const openusm::mods::Change& c) const {
        if (c.kind=="ui" && (openusm::mods::lower(c.target)=="loading" || openusm::mods::lower(c.target).rfind("loading_",0)==0)) return true;
        if (c.kind=="sound" || c.kind=="music") return {}; // WBKs have their own index
        if (c.kind=="ui" && openusm::mods::lower(c.target)=="collector") return true;
        if (!complete) return {};
        if (!c.pack.empty() && !names.count(c.pack)) return false;
        if (c.kind=="pack") return true;
        if (c.kind!="texture" && c.kind!="ui") return {};
        const auto it=textures.find(c.hash);
        return it!=textures.end() && (c.pack.empty() || it->second.count(c.pack)!=0);
    }
};

// A game directory can contain hundreds of packs. Keep directory reads
// off the window thread. Only the main thread accesses the live library.
struct ModsCatalogScan {
    std::filesystem::path root;
    ModsCatalog result;
    std::atomic<bool> finished{false}, cancelled{false};
    PTP_WORK work=nullptr;
    ~ModsCatalogScan() {
        if (!work) return;
        cancelled.store(true,std::memory_order_relaxed);
        WaitForThreadpoolWorkCallbacks(work,TRUE);
        CloseThreadpoolWork(work);
    }
    static void CALLBACK callback(PTP_CALLBACK_INSTANCE,void* context,PTP_WORK) {
        auto& scan=*static_cast<ModsCatalogScan*>(context);
        try { scan.result.collect(scan.root,&scan.cancelled); }
        catch (const std::exception& error) {
            scan.result.complete=false;
            std::fprintf(stderr,"MODS_CATALOG unavailable: %s\n",error.what());
        }
        scan.finished.store(true,std::memory_order_release);
    }
};

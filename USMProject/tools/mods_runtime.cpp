// NATIVE: detached from the retail installation. No plugin execution.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wincodec.h>
#include "mods_runtime.h"
#include "../../port/linux/png_codec.h" // [linux-port] replaces WIC below
#include "mods/mod_model.h"
#include "mods_private_font.h"
#include "core/file_system.h"
#include <exception>
#include "format/pcpack_directory.h"
#include "core/retail_string_hash.h"
#include <algorithm>
#include <atomic>
#include <array>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <stdexcept>

namespace openusm::mods {
namespace fs=std::filesystem;
namespace {
std::shared_ptr<const Bundle> current=std::make_shared<const Bundle>();
thread_local std::shared_ptr<const Bundle> gallery_view;
constexpr std::size_t capacity=384u*1024*1024;
#include "mods_glb_runtime.inl" // NATIVE: private GLB images
template<class T> struct Handle {
    T* ptr=nullptr;
    Handle()=default;
    Handle(const Handle&)=delete;
    Handle& operator=(const Handle&)=delete;
    ~Handle() { if (ptr) ptr->Release(); }
    T* operator->() const { return ptr; }
};
void ok(HRESULT result) {
    if (FAILED(result)) throw std::runtime_error("Error de lectura o escritura PNG");
}
struct Imaging {
    struct Apartment {
        HRESULT status=CoInitializeEx(nullptr,COINIT_APARTMENTTHREADED);
        ~Apartment() { if (SUCCEEDED(status)) CoUninitialize(); }
    } apartment;
    Handle<IWICImagingFactory> factory;
    Imaging() {
        ok(CoCreateInstance(CLSID_WICImagingFactory,nullptr,CLSCTX_INPROC_SERVER,
                            IID_IWICImagingFactory,reinterpret_cast<void**>(&factory.ptr)));
    }
};
std::string key(const Entry& e,const Change& c) { return e.mod.id+"/"+c.file; }
void dimensions(unsigned w,unsigned h,std::size_t budget) {
    if (!w || !h || w>8192 || h>8192 || std::uint64_t{w}*h*4>budget)
        throw std::runtime_error("Dimensiones o memoria excedidas (8192, 384 MiB)");
}
void load_text(Bundle& b,const Change& change,const std::string& data) {
    const auto doc=parse_json(data,change.file);
    if (doc.type!=Json::object) throw std::runtime_error("Texto: se esperaba objeto");
    for (const auto& kv : doc.fields) {
        unsigned id=0;
        const auto end=kv.first.data()+kv.first.size();
        const auto n=std::from_chars(kv.first.data(),end,id);
        if (n.ec!=std::errc{} || n.ptr!=end || kv.second.type!=Json::string ||
            kv.second.value.size()>1024 || kv.second.value.find('\0')!=std::string::npos)
            throw std::runtime_error("Texto: se esperaba número y texto corto");
        b.texts[lower(change.target)][id]=to_latin(kv.second.value);
    }
}
std::string model_pack(const Change& c) {
    auto pack=c.pack;
    if (pack.empty()) {
        pack=lower(c.target);
        while (!pack.empty() && pack.back()>='0' && pack.back()<='9') pack.pop_back();
    }
    return pack;
}
void patch_model(Bundle& bundle,const fs::path& game,const Change& c,const Model& model,
                 const std::string& pack,std::map<std::string,std::shared_ptr<const Bytes>>& patched) {
    const auto load=[&](std::string name) {
        if (!safe_relative(name) || name.find_first_of("/\\")!=std::string::npos ||
            game.empty()) throw std::runtime_error("Se necesita un pack donante");
        for (char& ch : name) if (ch>='a' && ch<='z') ch=static_cast<char>(ch-'a'+'A');
        const auto path=game/fs::u8path(name+".PCPACK");
        if (fs::file_size(path)>capacity-bundle.bytes) throw std::runtime_error("Pack demasiado grande");
        auto result=openusm::fs::read_file(path.u8string());
        if (!result) throw std::runtime_error("No se pudo abrir "+name);
        return std::move(*result);
    };
    install_glb_materials(bundle,pack,c.hash,model);
    const auto base=patched.find(pack);
    auto copy=base==patched.end()?load(pack):*base->second;
    patch_mesh(copy,c.hash,model,model.joint_names.empty()?Bytes{}:load("game"));
    if (copy.size()>capacity-bundle.bytes) throw std::runtime_error("Límite de memoria GLB");
    bundle.bytes+=copy.size();
    patched[pack]=std::make_shared<const Bytes>(std::move(copy));
}
} // namespace
std::string to_latin(const std::string& utf8) {
    if (utf8.empty()) return {};
    const auto n=MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,utf8.data(),static_cast<int>(utf8.size()),nullptr,0);
    if (n<1) return utf8;
    std::wstring wide(static_cast<std::size_t>(n),L' ');
    MultiByteToWideChar(CP_UTF8,0,utf8.data(),static_cast<int>(utf8.size()),wide.data(),n);
    std::string out(wide.size(),' ');
    const auto len=WideCharToMultiByte(1252,0,wide.data(),n,out.data(),n,"?",nullptr);
    out.resize(static_cast<std::size_t>(len));
    return out;
}
Image decode_image(const std::string& data,bool dds,std::size_t budget) {
    const auto* bytes=reinterpret_cast<const std::uint8_t*>(data.data());
    if (dds) {
        if (data.size()<128 || data.compare(0,4,"DDS ")!=0) throw std::runtime_error("Cabecera DDS inválida");
        std::uint32_t w{},h{};
        std::memcpy(&h,bytes+12,4);
        std::memcpy(&w,bytes+16,4);
        dimensions(w,h,budget);
        auto decoded=format::decode_dds_image(bytes,data.size());
        if (!decoded) throw std::runtime_error("DDS inválido");
        return std::move(*decoded);
    }
    if (data.size()<33 || data.size()>64u*1024*1024 || data.compare(0,8,"\x89PNG\r\n\x1a\n")!=0 ||
        data.compare(12,4,"IHDR")!=0) throw std::runtime_error("Cabecera PNG inválida");
    const auto big=[&](unsigned i){
        return (std::uint32_t{bytes[i]}<<24)|(std::uint32_t{bytes[i+1]}<<16)|
            (std::uint32_t{bytes[i+2]}<<8)|bytes[i+3];
    };
    dimensions(big(16),big(20),budget);
    // WIC decodes partial files and can successfully return a blank image.
    // Require an intact PNG container before offering any bytes to the decoder.
    static const auto crc_table=[] {
        std::array<std::uint32_t,256> lut{};
        for (unsigned i=0; i<256; ++i) {
            auto v=i;
            for (int bit=0; bit<8; ++bit) v=(v>>1)^((v&1u)?0xedb88320u:0u);
            lut[i]=v;
        }
        return lut;
    }();
    std::size_t pos=8;
    bool image_data=false,ended=false;
    while (data.size()-pos>=12) {
        const auto length=big(static_cast<unsigned>(pos));
        if (length>data.size()-pos-12) throw std::runtime_error("PNG incompleto");
        const auto type=std::string_view(data).substr(pos+4,4);
        if ((pos==8 && length!=13) || (pos>8 && type=="IHDR")) throw std::runtime_error("IHDR inválido");
        auto crc=0xffffffffu;
        for (auto i=pos+4; i<pos+length+8; ++i) crc=crc_table[(crc^bytes[i])&255u]^(crc>>8);
        if (~crc!=big(static_cast<unsigned>(pos+length+8))) throw std::runtime_error("PNG dañado (CRC)");
        pos+=length+12;
        if (type=="IDAT" && length) image_data=true;
        if (type=="IEND") { ended=!length; break; }
    }
    if (!image_data || !ended || pos!=data.size()) throw std::runtime_error("PNG sin terminar");

#ifdef OPENUSM_LINUX_PORT
    // [linux-port] PNG via port/linux/png_codec.cpp instead of WIC.
    std::uint32_t w=0,h=0;
    std::vector<std::uint8_t> rgba;
    if (!openusm::port::decode_png(reinterpret_cast<const std::uint8_t*>(data.data()),data.size(),w,h,rgba))
        throw std::runtime_error("PNG dañado (decodificación)");
    if (w!=big(16) || h!=big(20)) throw std::runtime_error("Se requiere un solo PNG");
    return Image{w,h,w*4,Bytes(rgba.begin(),rgba.end())};
#else // [linux-port] upstream WIC path
    Bytes buffer(data.begin(),data.end());
    Imaging wic;
    Handle<IWICStream> stream;
    Handle<IWICBitmapDecoder> decoder;
    Handle<IWICBitmapFrameDecode> frame;
    Handle<IWICFormatConverter> converted;
    ok(wic.factory->CreateStream(&stream.ptr));
    // WIC takes a mutable pointer even for read-only in-memory streams.
    ok(stream->InitializeFromMemory(buffer.data(),static_cast<DWORD>(buffer.size())));
    ok(wic.factory->CreateDecoder(GUID_ContainerFormatPng,&GUID_VendorMicrosoft,&decoder.ptr));
    ok(decoder->Initialize(stream.ptr,WICDecodeMetadataCacheOnDemand));
    UINT count=0,w=0,h=0;
    ok(decoder->GetFrameCount(&count));
    ok(decoder->GetFrame(0,&frame.ptr));
    ok(frame->GetSize(&w,&h));
    if (count!=1 || w!=big(16) || h!=big(20)) throw std::runtime_error("Se requiere un solo PNG");
    ok(wic.factory->CreateFormatConverter(&converted.ptr));
    ok(converted->Initialize(frame.ptr,GUID_WICPixelFormat32bppRGBA,WICBitmapDitherTypeNone,
                              nullptr,0,WICBitmapPaletteTypeCustom));
    Image img{w,h,w*4,Bytes(std::size_t{w}*h*4)};
    ok(converted->CopyPixels(nullptr,w*4,static_cast<UINT>(img.rgba.size()),img.rgba.data()));
    return img;
#endif
}
void export_image(const fs::path& root,std::uint32_t id,const Image& image) {
    const auto dir=root/"_exportado";
    fs::create_directories(dir);
    if (fs::canonical(root)!=fs::absolute(root).lexically_normal() ||
        fs::canonical(dir)!=fs::absolute(dir).lexically_normal()) throw std::runtime_error("Directorio de exportación inseguro");
    char leaf[24]{};
    std::snprintf(leaf,sizeof leaf,"0x%08X.png",static_cast<unsigned>(id));
    const auto file=dir/leaf;
    if (fs::exists(fs::symlink_status(file))) throw std::runtime_error("Ya existe "+std::string(leaf));
    dimensions(image.width,image.height,capacity);
    if (image.row_stride!=image.width*4u || image.rgba.size()!=image.row_stride*image.height)
        throw std::runtime_error("Imagen incompleta");
#ifdef OPENUSM_LINUX_PORT
    // [linux-port] PNG via port/linux/png_codec.cpp instead of WIC.
    std::vector<std::uint8_t> png;
    if (!openusm::port::encode_png_rgba(image.width,image.height,image.rgba.data(),image.rgba.size(),png))
        throw std::runtime_error("Imagen incompleta");
    std::ofstream out(file,std::ios::binary|std::ios::trunc);
    out.write(reinterpret_cast<const char*>(png.data()),static_cast<std::streamsize>(png.size()));
    if (!out) throw std::runtime_error("Error de lectura o escritura PNG");
#else // [linux-port] upstream WIC path
    Imaging wic;
    Handle<IWICStream> stream;
    Handle<IWICBitmapEncoder> encoder;
    Handle<IWICBitmapFrameEncode> frame;
    ok(wic.factory->CreateStream(&stream.ptr));
    ok(stream->InitializeFromFilename(file.c_str(),GENERIC_WRITE));
    ok(wic.factory->CreateEncoder(GUID_ContainerFormatPng,&GUID_VendorMicrosoft,&encoder.ptr));
    ok(encoder->Initialize(stream.ptr,WICBitmapEncoderNoCache));
    ok(encoder->CreateNewFrame(&frame.ptr,nullptr));
    ok(frame->Initialize(nullptr));
    ok(frame->SetSize(image.width,image.height));
    auto pf=GUID_WICPixelFormat32bppBGRA;
    ok(frame->SetPixelFormat(&pf));
    if (!IsEqualGUID(pf,GUID_WICPixelFormat32bppBGRA)) throw std::runtime_error("Formato de salida PNG inválido");
    auto pixels=image.rgba;
    for (std::size_t i=0; i<pixels.size(); i+=4) std::swap(pixels[i],pixels[i+2]);
    ok(frame->WritePixels(image.height,static_cast<UINT>(image.row_stride),static_cast<UINT>(pixels.size()),pixels.data()));
    ok(frame->Commit());
    ok(encoder->Commit());
#endif
}
std::shared_ptr<const Bundle> snapshot() {
    return gallery_view ? gallery_view : std::atomic_load(&current);
}
CostumeScope::CostumeScope(const fs::path& game,const std::string& hero,const std::string& id)
    : previous(gallery_view) {
    const auto live=snapshot();
    auto view=std::make_shared<Bundle>();
    view->library=live->library;
    view->images=live->images; // immutable decoded pixels include unequipped suits
    view->textures=live->textures;
    view->packs=live->packs;
    view->glb=live->glb;
    view->bytes=live->bytes;
    std::set<std::string> rebuild;
    bool found=id.empty();
    for (auto& e:view->library.entries) {
        if (!e.active() || e.mod.mode!="add" || e.mod.character!=hero) continue;
        const bool selected=e.mod.id==id;
        found|=selected;
        for (const auto& change:e.mod.changes) {
            if (change.kind!="model" && change.kind!="pack") continue;
            if (selected) own_mesh=true;
            if (selected!=e.equipped) rebuild.insert(change.kind=="model"?model_pack(change):change.pack);
        }
        e.equipped=selected;
    }
    if (!found) throw std::runtime_error("Costume is no longer active");
    // Remove the equipped mesh when browsing a different suit. Rebuild only
    // affected packs, replaying the same resolved order as normal activation.
    for (const auto& pack:rebuild) {
        if (const auto it=view->packs.find(pack);it!=view->packs.end()) {
            view->bytes-=std::min(view->bytes,it->second->size());
            view->packs.erase(it);
        }
        if (const auto it=view->glb.find(pack);it!=view->glb.end()) {
            for (const auto& pair:it->second) view->bytes-=std::min(view->bytes,pair.second->bytes);
            view->glb.erase(it);
        }
    }
    if (!rebuild.empty()) for (const auto& e:view->library.entries) {
        if (!e.applied()) continue;
        for (const auto& c:e.mod.changes) {
            if (c.kind!="model" && c.kind!="pack") continue;
            const auto pack=c.kind=="model"?model_pack(c):c.pack;
            if (!rebuild.count(pack)) continue;
            const auto file=checked_file(e.dir,c.file,file_limit(c.kind));
            const auto stamp=live->stamps.find(key(e,c));
            if (stamp==live->stamps.end() || stamp->second!=std::make_pair(fs::last_write_time(file),fs::file_size(file)))
                throw std::runtime_error("Model changed on disk. Reload the mod with F6.");
            const auto data=read_data(e.dir,c.file,file_limit(c.kind));
            if (c.kind=="model") {
                patch_model(*view,game,c,parse_glb(data),pack,view->packs);
            } else {
                if (data.size()>capacity-view->bytes ||
                    !format::parse_pcpack_directory(reinterpret_cast<const std::uint8_t*>(data.data()),data.size()))
                    throw std::runtime_error("Invalid costume pack");
                view->glb.erase(pack);
                view->packs[pack]=std::make_shared<const Bytes>(data.begin(),data.end());
                view->bytes+=data.size();
            }
        }
    }
    gallery_view=std::move(view);
}
CostumeScope::~CostumeScope() { gallery_view=std::move(previous); }
std::shared_ptr<const Bytes> pack_bytes(const std::wstring& path) {
    auto b=snapshot();
    if (b->packs.empty()) return {};
    const auto i=b->packs.find(pack_key(fs::path(path).filename().u8string()));
    return i==b->packs.end() ? nullptr : i->second;
}
const Image* Bundle::image(const std::string& kind,std::uint32_t hash,const std::string& pack) const {
    if (images.empty()) return nullptr;
    const Entry* e=nullptr;
    const auto* c=library.lookup(kind,hash,pack,&e);
    if (!c) return nullptr;
    const auto found=images.find(key(*e,*c));
    return found!=images.end() ? found->second.get() : nullptr;
}

namespace {
// Standard MessageBox buttons follow the Windows language. Use explicit
// actions here so the startup prompt is in English on every installation.
INT_PTR CALLBACK recovery_proc(HWND box,UINT msg,WPARAM wp,LPARAM) {
    if (msg==WM_INITDIALOG) {
        const auto add=[&](int id,LPCWSTR type,LPCWSTR text,DWORD style,RECT r) {
            MapDialogRect(box,&r);
            const auto control=CreateWindowExW(0,type,text,WS_CHILD|WS_VISIBLE|style,
                r.left,r.top,r.right-r.left,r.bottom-r.top,box,
                reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),GetModuleHandleW(nullptr),nullptr);
            if (control) SendMessageW(control,WM_SETFONT,static_cast<WPARAM>(SendMessageW(box,WM_GETFONT,0,0)),TRUE);
            return control;
        };
        const auto body=add(100,L"STATIC",
            L"USMProject closed unexpectedly while mods were enabled.\n\n"
            L"Choose how to start this session. Your mod settings will not change.",
            SS_LEFT,{12,10,267,58});
        const auto safe=add(IDYES,L"BUTTON",L"Start without mods",WS_TABSTOP|BS_DEFPUSHBUTTON,{52,64,157,82});
        const auto normal=add(IDNO,L"BUTTON",L"Start with mods",WS_TABSTOP|BS_PUSHBUTTON,{162,64,267,82});
        if (!body || !safe || !normal) {
            EndDialog(box,IDYES);
            return TRUE;
        }
        SendMessageW(box,DM_SETDEFID,IDYES,0);
        SetFocus(safe);
        return FALSE;
    }
    if (msg==WM_COMMAND && (LOWORD(wp)==IDYES || LOWORD(wp)==IDNO)) {
        EndDialog(box,LOWORD(wp));
        return TRUE;
    }
    return FALSE;
}

bool start_without_mods() {
    // A standard dialog template followed by its variable-length fields.
    // Child controls are created in WM_INITDIALOG using dialog units.
    struct Template {
        DLGTEMPLATE window;
        WORD menu,window_class;
        WCHAR title[std::size(L"USMProject")];
        WORD point_size;
        WCHAR font[9];
    };
    alignas(DWORD) static const Template resources={
        {WS_POPUP|WS_CAPTION|DS_MODALFRAME|DS_CENTER|DS_SETFONT,0,0,0,0,279,93},
        0,0,L"USMProject",9,L"Segoe UI"
    };
    // A failed prompt must not immediately reload possibly broken mods.
    return DialogBoxIndirectParamW(GetModuleHandleW(nullptr),&resources.window,nullptr,recovery_proc,0)!=IDNO;
}
} // namespace

Runtime::~Runtime() {
    if (marked && !std::uncaught_exceptions()) {
        try { mark_running(storage,false,hidden); } catch (...) {}
    }
}
void Runtime::start(const fs::path& root,const std::string& mode,bool invisible,bool safe) {
    hidden=invisible;
    disabled=safe;
    edition=mode;
    wchar_t path[32768]{};
    const auto n=GetModuleFileNameW(nullptr,path,32768);
    if (!n || n>=32768) { disabled=true; return; }
    folder=root.empty() ? fs::path(path).parent_path()/"mods" : fs::absolute(root).lexically_normal();
    const auto len=GetEnvironmentVariableW(L"LOCALAPPDATA",path,32768);
    if (len && len<32768) storage=profile_directory(fs::path(path));
    if (disabled) return;
    bool recover=previous_crash(storage);
    if (recover && !hidden) {
        // The next normal exit consumes the previous sentinel even when the
        // user chose a one-time safe session. Leave enabled/order untouched.
        marked=true;
        recover=start_without_mods();
    }
    State state;
    try { state=load_state(storage); }
    catch (const std::exception& e) { message=e.what(); }
    draft=discover(folder,edition,state,recover);
    apply(true,false);
}
void Runtime::restore() { draft=snapshot()->library; }
bool Runtime::apply(bool models,bool rescan) {
    if (disabled) { message="Mods desactivados con --no-mods"; return false; }
    try {
        const auto old=snapshot();
        if (rescan) {
            auto next=discover(folder,edition,draft.state());
            // A partially saved manifest has no valid id. Match the directory
            // too, so an editor's failed save cannot silently unload a skin.
            for (const auto& e : next.entries) if (e.broken() && e.mod.id.empty()) {
                for (const auto& prior : old->library.entries) if (prior.active() && e.dir==prior.dir)
                    throw std::runtime_error(prior.mod.name+": "+e.findings.front().message);
            }
            draft=std::move(next);
        }
        else draft.resolve();
        auto b=std::make_shared<Bundle>();
        auto& lib=b->library;
        lib=draft;
        std::map<std::string,std::shared_ptr<const Bytes>> patched;
        bool any=false;
        for (auto& e : lib.entries) {
            const auto prior=std::find_if(old->library.entries.begin(),old->library.entries.end(),
                [&](const Entry& item){return item.mod.id==e.mod.id && item.active();});
            if (prior!=old->library.entries.end() && e.requested && e.broken())
                throw std::runtime_error(e.mod.name+": "+e.findings.front().message);
            if (!e.active()) continue;
            bool missing=false;
            for (const auto& name : e.mod.requires_ids)
                for (const auto& dep : lib.entries)
                    if (dep.mod.id==name && !dep.active()) missing=true;
            if (missing) { e.issue(Level::error,"Requisito sin cargar"); continue; }
            const auto before=patched;
            const auto prior_music=b->music;
            const auto prior_sounds=b->sounds;
            const auto prior_glb=b->glb;
            const auto prior_font=b->remaster_font;
            const auto bytes_before=b->bytes;
            try {
                for (const auto& c : e.mod.changes) {
                    const auto id=key(e,c);
                    const auto file=checked_file(e.dir,c.file,file_limit(c.kind));
                    const auto stamp=std::make_pair(fs::last_write_time(file),fs::file_size(file));
                    b->stamps[id]=stamp;
                    if (stamp.second>capacity-b->bytes) throw std::runtime_error("Memoria insuficiente para "+c.file);
                    const auto ext=lower(file.extension().u8string());
                    if (c.kind=="texture" || c.kind=="ui" || (c.kind=="font" && ext==".png")) {
                        if (c.kind=="font")
                            b->tables[id]=read_data(e.dir,fs::u8path(c.file).replace_extension(".txt").generic_u8string(),262144);
                        if (c.kind=="texture") b->textures=true;
                        if (b->images.count(id)) continue;
                        auto reused=old->images.find(id);
                        if (reused!=old->images.end() && old->stamps.at(id)==stamp && rescan && draft.editing &&
                            prior!=old->library.entries.end() && prior->dir==e.dir)
                            b->images[id]=reused->second;
                        else b->images[id]=std::make_shared<Image>(decode_image(read_data(e.dir,c.file,file_limit(c.kind)),
                            ext==".dds",capacity-b->bytes));
                        if (b->images.at(id)->rgba.size()>capacity-b->bytes) throw std::runtime_error("Límite de memoria");
                        b->bytes+=b->images.at(id)->rgba.size();
                    } else {
                        auto data=read_data(e.dir,c.file,file_limit(c.kind));
                        b->bytes+=data.size();
                        if (c.kind=="font") {
                            if (capacity-b->bytes<4u*1024*1024) throw std::runtime_error("Límite de memoria de fuentes");
                            auto bitmap=std::make_shared<Image>();
                            const auto face=std::make_shared<const std::string>(std::move(data));
                            bake_font(face,*bitmap,b->tables[id]);
                            b->bytes+=bitmap->rgba.size();
                            b->images[id]=std::move(bitmap);
                            if (e.applied() && (lower(c.target)=="remaster" || lower(c.target)=="i_upupandaway")) b->remaster_font=face;
                        } else if (c.kind=="sound") {
                            if (e.applied()) b->sounds[c.hash].emplace_back(c.pack,std::make_shared<format::WavePcm>(read_music(data)));
                        } else if (c.kind=="music") {
                            if (e.applied()) b->music[c.hash]=std::make_shared<format::WavePcm>(read_music(data));
                        } else if (c.kind=="text") {
                            Bundle check;
                            load_text(check,c,data);
                            b->tables[id]=std::move(data);
                        } else if (c.kind=="pack") {
                            if (!e.applied()) continue;
                            const auto parsed=format::parse_pcpack_directory(reinterpret_cast<const std::uint8_t*>(data.data()),data.size());
                            if (!parsed) throw std::runtime_error("Directorio PCPACK inválido: "+c.file);
                            b->glb.erase(c.pack); // Full pack supersedes earlier mesh overrides.
                            patched[c.pack]=std::make_shared<Bytes>(data.begin(),data.end());
                        } else if (c.kind=="model") {
                            const auto model=parse_glb(data);
                            if (!e.applied()) {
                                for (const auto& png:model.png) (void)decode_image(png,false,capacity-b->bytes);
                                continue;
                            }
                            const auto pack=model_pack(c);
                            const auto active=old->packs.find(pack);
                            if (!models && active!=old->packs.end() && prior!=old->library.entries.end()) {
                                if (patched[pack]!=active->second) {
                                    keep_glb_pack(*b,*old,pack,active->second->size());
                                    patched[pack]=active->second;
                                }
                                continue;
                            }
                            patch_model(*b,game,c,model,pack,patched);
                        } else {
                            throw std::runtime_error("Formato pendiente: "+c.file);
                        }
                    }
                }
                any=true;
            } catch (const std::exception& ex) {
                patched=before;
                b->glb=prior_glb;
                b->remaster_font=prior_font;
                b->music=prior_music;
                b->sounds=prior_sounds;
                for (const auto& c : e.mod.changes) { b->images.erase(key(e,c)); b->tables.erase(key(e,c)); }
                b->bytes=bytes_before;
                if (prior!=old->library.entries.end()) throw std::runtime_error(e.mod.name+": "+ex.what());
                e.fixed.push_back({Level::error,ex.what()});
                e.issue(Level::error,ex.what());
            }
        }
        const auto requested_outfits=lib.state().worn;
        lib.resolve();
        b->packs=std::move(patched);
        for (const auto& e : lib.entries) {
            if (b->bytes<capacity && b->previews.size()<64 && valid_id(e.mod.id)) {
                try {
                    const auto preview=checked_file(e.dir,"preview.png",4u*1024*1024);
                    const auto stamp=std::make_pair(fs::last_write_time(preview),fs::file_size(preview));
                    const auto tag=std::string("preview:")+e.dir.u8string();
                    b->stamps[tag]=stamp;
                    if (old->stamps.count(tag) && old->stamps.at(tag)==stamp && old->previews.count(e.mod.id)) {
                        const auto img=old->previews.at(e.mod.id);
                        if (img->rgba.size()<=capacity-b->bytes) {
                            b->bytes+=img->rgba.size();
                            b->previews[e.mod.id]=img;
                        }
                    } else {
                    const auto p=read_data(e.dir,"preview.png",4u*1024*1024);
                    auto image=std::make_shared<Image>(decode_image(p,false,std::min<std::size_t>(4u*1024*1024,capacity-b->bytes)));
                    b->bytes+=image->rgba.size();
                    b->previews[e.mod.id]=std::move(image);
                    }
                } catch (const std::exception&) {}
            }
            if (e.applied()) for (const auto& c : e.mod.changes) {

                if (c.kind=="text") load_text(*b,c,b->tables.at(key(e,c)));
            }
        }
        if (rescan) for (const auto& e : lib.entries) if (e.broken() && std::find(requested_outfits.begin(),requested_outfits.end(),e.mod.id)!=requested_outfits.end()) throw std::runtime_error(e.mod.name+": "+e.findings.front().message);
        if (rescan) save_state(storage,lib.state(),hidden);
        if (!hidden && (any || marked)) {
            mark_running(storage,any,hidden);
            marked=any;
        }
        draft=lib;
        message="Cambios aplicados";
        for (const auto& e : lib.entries) if (e.requested && e.broken()) { message=e.mod.name+": "+e.findings.front().message; break; }
        if (!lib.notices.empty()) message=lib.notices.front();
        std::atomic_store(&current,std::shared_ptr<const Bundle>(std::move(b)));
        signature=changed_at=0;
        return true;
    } catch (const std::exception& e) {
        if (rescan) restore();
        message=std::string("Se conserva la versión anterior. ")+e.what();
        return false;
    }
}
void Runtime::rollback(std::shared_ptr<const Bundle> prior) {
    std::atomic_store(&current,prior);
    draft=prior->library;
    try { save_state(storage,draft.state(),hidden); } catch (const std::exception& ex) { message=ex.what(); }
}
bool Runtime::changed(unsigned long long now) {
    if (disabled || !draft.editing || now<poll_at) return false;
    poll_at=now+350;
    std::size_t hash=1;
    auto watch=[&](const fs::path& p){
        std::error_code ec;
        const auto time=fs::last_write_time(p,ec);
        hash=hash*131u+(ec?0u:static_cast<std::size_t>(time.time_since_epoch().count()));
    };
    watch(folder);
    for (const auto& e : draft.entries) {
        watch(e.dir/"mod.json");
        watch(e.dir/"preview.png");
        if (e.requested) for (const auto& c : e.mod.changes) {
            const auto path=e.dir/fs::u8path(c.file);
            watch(path);
            if (c.kind=="font") watch(fs::path(path).replace_extension(".txt"));
        }
    }
    if (signature!=hash) {
        if (signature) changed_at=now;
        signature=hash;
    } else if (changed_at && now-changed_at>=600) {
        changed_at=0;
        return true;
    }
    return false;
}
void Runtime::create(const fs::path& test_folder) {
    if (disabled) return;
    try {
        // MODS: permit hidden creation only for the fresh library supplied by --mods-test.
        if (hidden && (test_folder.empty() || test_folder!=folder ||
            folder.filename().wstring().rfind(L"mods-test-",0)!=0 ||
            !fs::equivalent(folder.parent_path(),fs::temp_directory_path()))) return;
        fs::create_directories(folder);
        if (fs::canonical(folder)!=fs::absolute(folder).lexically_normal()) throw std::runtime_error("Ruta insegura");
        for (int i=1; i<=999; ++i) {
            const auto name="mi_mod_"+std::to_string(i);
            if (!fs::create_directory(folder/name)) continue;
            std::ofstream f(folder/name/"mod.json",std::ios::binary);
            f.exceptions(std::ios::badbit|std::ios::failbit);
            f<<"{\n  \"format\": 1,\n  \"id\": \"local."<<name<<"\",\n  \"name\": \""<<name
                <<"\",\n  \"author\": \"Autor\",\n  \"version\": \"1.0\",\n  \"type\": \"texture\",\n"
                <<"  \"description\": \"Mi primer mod\",\n  \"changes\": []\n}\n";
            f.close();
            draft=discover(folder,edition,draft.state());
            message="Creado "+name;
            return;
        }
    } catch (const std::exception& ex) { message=ex.what(); }
}
} // namespace openusm::mods

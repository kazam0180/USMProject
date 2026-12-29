// NATIVE: optional decoder for locally owned collector movies. Only a bounded
// ISO extent is exposed to the demuxer. The game controls the audio separately.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#include <windows.h>
#include <shlobj.h>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include "collector_video.h"
#include "collector_iso.h"
#include "format/dds_image.h"

namespace openusm::collector {
namespace {
// libVLC 3 C ABI. No link or startup dependency when VLC is absent.
using Open = int (*)(void*,void**,std::uint64_t*);
using Read = std::ptrdiff_t (*)(void*,unsigned char*,std::size_t);
using Seek = int (*)(void*,std::uint64_t);
using Close = void (*)(void*);
using LockPixels = void* (*)(void*,void**);
using UnlockPixels = void (*)(void*,void*,void* const*);
using Present = void (*)(void*,void*);
template<class Function>
bool bind_api(HMODULE module,const char* symbol,Function& target) {
    const auto address=GetProcAddress(module,symbol);
    static_assert(sizeof(target)==sizeof(address));
    std::memcpy(&target,&address,sizeof(target));
    return address!=nullptr;
}

struct Input {
    std::filesystem::path path;
    std::uint64_t begin=0, length=0;
};
struct Stream {
    HANDLE file=INVALID_HANDLE_VALUE;
    std::uint64_t begin=0, length=0, position=0;
    ~Stream() { if (file!=INVALID_HANDLE_VALUE) CloseHandle(file); }
    static int seek(void* opaque,std::uint64_t at) {
        auto& stream=*static_cast<Stream*>(opaque);
        if (at>stream.length) return -1;
        LARGE_INTEGER offset{};
        offset.QuadPart=static_cast<LONGLONG>(stream.begin+at);
        if (!SetFilePointerEx(stream.file,offset,nullptr,FILE_BEGIN)) return -1;
        stream.position=at;
        return 0;
    }
    static int open(void* opaque,void** data,std::uint64_t* size) {
        const auto& input=*static_cast<const Input*>(opaque);
        std::unique_ptr<Stream> stream(new(std::nothrow) Stream);
        if (!stream) return -1;
        const std::wstring wide_path(input.path.u8string().begin(),input.path.u8string().end()); // [linux-port] narrowed path -> wide for shim
        stream->file=CreateFileW(wide_path.c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,
                                 FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,nullptr);
        LARGE_INTEGER bytes{};
        if (stream->file==INVALID_HANDLE_VALUE || !GetFileSizeEx(stream->file,&bytes) || bytes.QuadPart<=0) return -1;
        const auto extent=static_cast<std::uint64_t>(bytes.QuadPart);
        if (!input.length || input.begin>=extent || input.length>extent-input.begin) return -1;
        stream->begin=input.begin;
        stream->length=input.length;
        if (seek(stream.get(),0)!=0) return -1;
        *size=stream->length;
        *data=stream.release();
        return 0;
    }
    static std::ptrdiff_t read(void* opaque,unsigned char* dst,std::size_t requested) {
        auto& stream=*static_cast<Stream*>(opaque);
        const auto amount=std::min<std::uint64_t>(stream.length-stream.position,std::min<std::size_t>(requested,1u<<20));
        if (!amount) return 0;
        DWORD n=0;
        if (!ReadFile(stream.file,dst,static_cast<DWORD>(amount),&n,nullptr) || !n) return -1;
        stream.position+=n;
        return static_cast<std::ptrdiff_t>(n);
    }
    static void close(void* opaque) { delete static_cast<Stream*>(opaque); }
};
} // namespace

struct Player::Impl {
    HMODULE module=nullptr;
    void* instance=nullptr;
    void* player=nullptr;
    const char* (*version)()=nullptr;
    void* (*create)(int,const char* const*)=nullptr;
    void (*release)(void*)=nullptr;
    void* (*media_new)(void*,Open,Read,Seek,Close,void*)=nullptr;
    void (*media_release)(void*)=nullptr;
    void* (*player_new)(void*)=nullptr;
    void (*player_release)(void*)=nullptr;
    int (*play)(void*)=nullptr;
    void (*halt)(void*)=nullptr;
    void (*callbacks)(void*,LockPixels,UnlockPixels,Present,void*)=nullptr;
    void (*set_format)(void*,const char*,unsigned,unsigned,unsigned)=nullptr;
    Input input;
    // 4:3 active area centered on a 16:9 canvas. Pitches and scanline
    // counts are multiples of 32. VLC writes BGRX on little-endian Windows.
    static constexpr unsigned width=1024,height=576,active=768,pitch=active*4;
    alignas(32) std::uint8_t pixels[height*pitch]{};
    SRWLOCK guard=SRWLOCK_INIT;
    format::DdsImage image;
    bool ready=false;
    ~Impl() {
        if (player) { halt(player); player_release(player); }
        if (instance) release(instance);
        if (module) FreeLibrary(module);
    }
    bool load() {
        wchar_t dir[MAX_PATH]{};
        if (FAILED(SHGetFolderPathW(nullptr,CSIDL_PROGRAM_FILES,nullptr,SHGFP_TYPE_CURRENT,dir))) return false;
        const auto path=std::filesystem::path(dir)/L"VideoLAN"/L"VLC"/L"libvlc.dll";
        module=LoadLibraryExW(std::wstring(path.u8string().begin(),path.u8string().end()).c_str(),nullptr,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32); // [linux-port] wide path
        return module && bind_api(module,"libvlc_get_version",version) && !std::strncmp(version(),"3.",2) &&
            bind_api(module,"libvlc_new",create) && bind_api(module,"libvlc_release",release) &&
            bind_api(module,"libvlc_media_new_callbacks",media_new) && bind_api(module,"libvlc_media_release",media_release) &&
            bind_api(module,"libvlc_media_player_new_from_media",player_new) &&
            bind_api(module,"libvlc_media_player_release",player_release) &&
            bind_api(module,"libvlc_media_player_play",play) && bind_api(module,"libvlc_media_player_stop",halt) &&
            bind_api(module,"libvlc_video_set_callbacks",callbacks) && bind_api(module,"libvlc_video_set_format",set_format);
    }
    static void* lock(void* opaque,void** planes) {
        auto& self=*static_cast<Impl*>(opaque);
        AcquireSRWLockExclusive(&self.guard);
        planes[0]=self.pixels;
        return self.pixels;
    }
    static void unlock(void* opaque,void*,void* const*) {
        ReleaseSRWLockExclusive(&static_cast<Impl*>(opaque)->guard);
    }
    static void display(void* opaque,void*) {
        auto& self=*static_cast<Impl*>(opaque);
        AcquireSRWLockExclusive(&self.guard);
        for (unsigned y=0;y<height;++y) {
            const auto* src=self.pixels+y*pitch;
            auto* dst=self.image.rgba.data()+y*width*4+2*(width-active);
            for (unsigned x=0;x<pitch;x+=4) {
                dst[x]=src[x+2]; dst[x+1]=src[x+1]; dst[x+2]=src[x];
            }
        }
        self.ready=true;
        ReleaseSRWLockExclusive(&self.guard);
    }
    bool begin() {
        if (!load()) return false;
        const char* options[]={"--ignore-config","--no-media-library","--quiet","--no-audio",
            "--no-osd","--no-video-title-show","--avcodec-hw=none","--no-sub-autodetect-file"};
        instance=create(static_cast<int>(sizeof(options)/sizeof(options[0])),options);
        if (!instance) return false;
        auto* media=media_new(instance,Stream::open,Stream::read,Stream::seek,Stream::close,&input);
        if (!media) return false;
        player=player_new(media);
        media_release(media);
        if (!player) return false;
        image.width=width;
        image.height=height;
        image.row_stride=width*4;
        image.rgba.resize(image.row_stride*height);
        for (std::size_t i=3;i<image.rgba.size();i+=4) image.rgba[i]=255;
        callbacks(player,lock,unlock,display,this);
        set_format(player,"RV32",active,height,pitch);
        return play(player)==0;
    }
};

Player::Player()=default;
Player::~Player()=default;
void Player::stop() { p.reset(); }
bool Player::start(const std::filesystem::path& iso,std::string_view tag) {
    stop();
    try {
        if (tag.substr(0,6)=="G4_PRT") tag="G4";
        const auto movie=lookup(iso,tag);
        if (!movie || !movie->length) return false;
        auto next=std::make_unique<Impl>();
        next->input={iso,movie->offset,movie->length};
        if (!next->begin()) return false;
        p=std::move(next);
        return true;
    } catch (const std::exception&) { return false; }
}
bool Player::frame(format::DdsImage& out) {
    if (!p) return false;
    // Allocate before entering the protected region. On failure the caller
    // can continue showing its previous image.
    AcquireSRWLockShared(&p->guard);
    const bool available=p->ready;
    ReleaseSRWLockShared(&p->guard);
    if (!available) return false;
    out.rgba.resize(Impl::width*Impl::height*4);
    out.width=Impl::width;
    out.height=Impl::height;
    out.row_stride=Impl::width*4;
    AcquireSRWLockShared(&p->guard);
    std::memcpy(out.rgba.data(),p->image.rgba.data(),out.rgba.size());
    ReleaseSRWLockShared(&p->guard);
    return true;
}
} // namespace openusm::collector

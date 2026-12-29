#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#ifdef OPENUSM_LINUX_PORT
#include <objbase.h> // [linux-port] COM decls the shim windows.h does not pull in
#endif
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include "player_music.h"
#include "session_report.h"

namespace {
template<class T> struct Ref {
    T* ptr=nullptr;
    ~Ref(){ if(ptr) ptr->Release(); }
    T* operator->() const {return ptr;}
};
// Windows N/KN without the Media Feature Pack must still be able to boot.
struct Module {
    HMODULE dll;
    explicit Module(const wchar_t* name):dll(LoadLibraryExW(name,nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32)){}
    ~Module(){if(dll) FreeLibrary(dll);}
    template<class F> F get(const char* name) const {
        const auto address=dll ? GetProcAddress(dll,name) : nullptr;
        F result=nullptr;
        static_assert(sizeof(result)==sizeof(address));
        std::memcpy(&result,&address,sizeof(result));
        return result;
    }
};
struct DecodeSession {
    Module platform{L"mfplat.dll"}, readers{L"mfreadwrite.dll"};
    decltype(&MFStartup) init=platform.get<decltype(init)>("MFStartup");
    decltype(&MFShutdown) stop=platform.get<decltype(stop)>("MFShutdown");
    decltype(&MFCreateMediaType) type=platform.get<decltype(type)>("MFCreateMediaType");
    decltype(&MFCreateSourceReaderFromURL) read=readers.get<decltype(read)>("MFCreateSourceReaderFromURL");
    bool com=SUCCEEDED(CoInitializeEx(nullptr,COINIT_MULTITHREADED));
    bool ready=com && stop && init && type && read && SUCCEEDED(init(MF_VERSION,MFSTARTUP_LITE));
    ~DecodeSession(){if(ready) stop(); if(com) CoUninitialize();}
};
}

PlayerMusic::Clip PlayerMusic::decode(const Path& file) {
    DecodeSession session;
    if (!session.ready) return {};
    Ref<IMFSourceReader> reader;
    Ref<IMFMediaType> format,out;
    constexpr DWORD stream=static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM);
    constexpr DWORD all=static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS);
#ifdef OPENUSM_LINUX_PORT
    std::wstring wide_file; // [linux-port] MFCreateSourceReaderFromURL takes a wide path there too
    for (char c : file.string()) wide_file.push_back(static_cast<wchar_t>(c));
    const wchar_t* file_name = wide_file.c_str();
#else
    const auto* file_name = file.c_str();
#endif
    if (FAILED(session.read(file_name,nullptr,&reader.ptr)) ||
        FAILED(reader->SetStreamSelection(all,FALSE)) || FAILED(reader->SetStreamSelection(stream,TRUE)) ||
        FAILED(session.type(&format.ptr)) || FAILED(format->SetGUID(MF_MT_MAJOR_TYPE,MFMediaType_Audio)) ||
        FAILED(format->SetGUID(MF_MT_SUBTYPE,MFAudioFormat_PCM)) ||
        FAILED(reader->SetCurrentMediaType(stream,nullptr,format.ptr)) ||
        FAILED(reader->GetCurrentMediaType(stream,&out.ptr))) return {};
    UINT32 channels=0,rate=0,bits=0;
    if (FAILED(out->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS,&channels)) ||
        FAILED(out->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND,&rate)) ||
        FAILED(out->GetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE,&bits)) ||
        bits!=16 || (channels!=1 && channels!=2) || rate<8000 || rate>96000) return {};
    auto pcm=std::make_shared<openusm::format::WavePcm>();
    pcm->channels=channels;
    pcm->rate=rate;
    constexpr std::size_t max_samples=64u*1024*1024;
    unsigned idle=0;
    for (;;) {
        DWORD flags=0;
        Ref<IMFSample> sample;
        if (FAILED(reader->ReadSample(stream,0,nullptr,&flags,nullptr,&sample.ptr)) ||
            (flags&(MF_SOURCE_READERF_ERROR|MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED))) return {};
        if (sample.ptr) {
            Ref<IMFMediaBuffer> buffer;
            DWORD bytes=0;
            if (FAILED(sample->ConvertToContiguousBuffer(&buffer.ptr)) ||
                FAILED(buffer->GetCurrentLength(&bytes)) || bytes%(2*channels) ||
                bytes/2>max_samples-pcm->samples.size()) return {};
            const auto old=pcm->samples.size();
            pcm->samples.resize(old+bytes/2);
            BYTE* data=nullptr;
            DWORD actual=0;
            if (FAILED(buffer->Lock(&data,nullptr,&actual))) return {};
            if (actual==bytes && bytes) std::memcpy(pcm->samples.data()+old,data,bytes);
            buffer->Unlock();
            if (actual!=bytes) return {};
            if (bytes) idle=0;
        }
        if (flags&MF_SOURCE_READERF_ENDOFSTREAM) break;
        if (++idle>64) return {};
    }
    if (pcm->samples.empty()) return {};
    return pcm;
}

void PlayerMusic::scan(const Path& root) noexcept {
    if(root.empty()) return;
    for(auto mode:{FreeRoam,Combat}) {
        try {
            auto& bag=bags[mode];
            const auto folder=root/"CustomMusic"/(mode==FreeRoam?"FreeRoam":"Combat");
            std::error_code ec;
            std::filesystem::create_directories(folder,ec);
            if(ec) continue;
            for (const auto& entry:std::filesystem::directory_iterator(folder)) {
                if(bag.files.size()>=2048)break;
#ifdef OPENUSM_LINUX_PORT
                if (entry.path().extension().string()!=".mp3" || // [linux-port]
#else
                if (_wcsicmp(entry.path().extension().c_str(),L".mp3")!=0 ||
#endif
                    !entry.is_regular_file(ec) || entry.is_symlink(ec) || entry.file_size(ec)>128u*1024*1024 || ec) continue;
                bag.files.push_back(entry.path());
            }
            bag.next=bag.files.size();
        } catch(...) {} // Optional music must not block starting the game.
    }
    usm_report::line("Custom music: FreeRoam=%zu Combat=%zu",bags[FreeRoam].files.size(),bags[Combat].files.size());
}

// Use a dedicated COM thread, including on MinGW builds without std::thread.
struct PlayerMusic::Job {
    Path file;
    Clip result;
    HANDLE thread=nullptr;
    static DWORD WINAPI run(void* arg) noexcept {
        auto& job=*static_cast<Job*>(arg);
        try {job.result=decode(job.file);} catch(...) {}
        return 0;
    }
    explicit Job(const Path& path):file(path) {thread=CreateThread(nullptr,0,run,this,0,nullptr);}
    ~Job(){if(thread){WaitForSingleObject(thread,INFINITE); CloseHandle(thread);}}
};
PlayerMusic::PlayerMusic()=default;
PlayerMusic::~PlayerMusic()=default;

void PlayerMusic::start(Mode mode) {
    auto& bag=bags[mode];
    if(bag.files.empty())return;
    if(bag.next>=bag.files.size()){
        std::shuffle(bag.files.begin(),bag.files.end(),random);
        if(bag.files.size()>1 && bag.files.front()==bag.last) std::swap(bag.files[0],bag.files[1]);
        bag.next=0;
    }
    requested=bag.files[bag.next++];
    loading=mode;
    try {
        pending=std::make_unique<Job>(requested);
        if (!pending->thread) {
            pending.reset();
            bag.files.clear();
            usm_report::line("Failed to start MP3 decoder");
        }
    }
    catch(...) { bag.files.clear(); }
}

void PlayerMusic::reset(GameAudio& audio) {
    if (playing!=Off) audio.stop(AudioLayer::Playlist);
    selected=playing=Off;
    cooldown=0;
    fading=false;
}
void PlayerMusic::update(GameAudio& audio,bool roam,bool fighting,bool scene,float seconds) {
    if (scene) {reset(audio);return;}
    cooldown=fighting?6.0f:std::max(0.0f,cooldown-seconds);
    selected=cooldown>0 ? (bags[Combat].files.empty()?Off:Combat):
        (roam && !bags[FreeRoam].files.empty()?FreeRoam:Off);
    if (playing!=Off && !audio.playing(AudioLayer::Playlist)) {playing=Off;fading=false;}
    if (playing!=Off && playing!=selected && !fading) {
        audio.fade(AudioLayer::Playlist,0.35f);
        fading=true;
    }
    if (pending) {
        if (playing!=Off || WaitForSingleObject(pending->thread,0)!=WAIT_OBJECT_0) return;
        auto pcm=std::move(pending->result);
        pending.reset();
        if(!pcm) {
            auto& bag=bags[loading];
            bag.files.erase(std::remove(bag.files.begin(),bag.files.end(),requested),bag.files.end());
            bag.next=bag.files.size();
            usm_report::line("Skipped undecodable MP3 in %s",loading==Combat?"Combat":"FreeRoam");
            return;
        }
        if(loading==selected && audio.play_playlist(std::move(pcm))){
            playing=selected;
            bags[selected].last=requested;
            usm_report::line("Playing custom music: %s",playing==Combat?"Combat":"FreeRoam");
        }
    }
    if(selected!=Off && (playing!=selected || fading) && !pending)start(selected);
}

bool PlayerMusic::test(GameAudio& audio) {
    for (auto mode : {FreeRoam, Combat, FreeRoam}) {
        const auto until=GetTickCount64()+15000;
        do {
            update(audio,true,mode==Combat,false,0.1f);
            if (playing==mode && !fading && audio.playing(AudioLayer::Playlist)) break;
            if (GetTickCount64()>until) return false;
            Sleep(10);
        }while(true);
        std::printf("PLAYLIST_TEST %s duration=%.3f\n",mode==Combat?"Combat":"FreeRoam",
            static_cast<double>(audio.duration(AudioLayer::Playlist)));
    }
    reset(audio);
    return !audio.playing(AudioLayer::Playlist);
}

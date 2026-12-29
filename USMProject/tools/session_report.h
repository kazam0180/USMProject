// A small, local text report. Never record command lines, user paths or memory contents.
#pragma once
#include <windows.h>
#include <cstdio>
#include <filesystem>
#include <cstdarg>
#include <cstdint>
#include <algorithm>

namespace usm_report {
inline HANDLE output=INVALID_HANDLE_VALUE;
inline LPTOP_LEVEL_EXCEPTION_FILTER previous_filter=nullptr;
inline unsigned long long started=0;
inline bool enabled() { return output!=INVALID_HANDLE_VALUE; }
inline void line(const char* format,...) noexcept {
    if (!enabled()) return;
    char text[640]{};
    const int prefix=std::snprintf(text,sizeof(text),"+%llums ",GetTickCount64()-started);
    if (prefix<=0 || prefix>=630) return;
    va_list args;
    va_start(args,format);
    const auto result=std::vsnprintf(text+prefix,sizeof(text)-static_cast<std::size_t>(prefix)-2,format,args);
    va_end(args);
    if (result<0) return;
    const auto n=std::min(static_cast<std::size_t>(prefix)+static_cast<std::size_t>(result),sizeof(text)-3);
    text[n]='\r'; text[n+1]='\n';
    DWORD done=0;
    WriteFile(output,text,static_cast<DWORD>(n+2),&done,nullptr);
}
// Best effort only. Do not attempt to resume or override Windows Error Reporting.
inline LONG WINAPI fault(EXCEPTION_POINTERS* exception) noexcept {
    if (exception && exception->ExceptionRecord) {
        const auto& data=*exception->ExceptionRecord;
        MEMORY_BASIC_INFORMATION mem{};
        char path[MAX_PATH]{};
        if (VirtualQuery(data.ExceptionAddress,&mem,sizeof(mem)) && mem.Type==MEM_IMAGE &&
            GetModuleFileNameA(static_cast<HMODULE>(mem.AllocationBase),path,MAX_PATH)<MAX_PATH && path[0]) {
            const char* leaf=path;
            for (auto c=path;*c;++c) if (*c=='\\' || *c=='/') leaf=c+1;
            line("Exception 0x%08lX module=%s offset=0x%llX thread=%lu",data.ExceptionCode,leaf,
                 static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(data.ExceptionAddress)-
                     reinterpret_cast<std::uintptr_t>(mem.AllocationBase)),GetCurrentThreadId());
        } else line("Exception 0x%08lX thread=%lu",data.ExceptionCode,GetCurrentThreadId());
        if (data.ExceptionCode==EXCEPTION_ACCESS_VIOLATION && data.NumberParameters)
            line("Invalid memory %s",data.ExceptionInformation[0]==0?"read":data.ExceptionInformation[0]==1?"write":"execute");
    }
    return previous_filter ? previous_filter(exception) : EXCEPTION_CONTINUE_SEARCH;
}
inline std::filesystem::path home() {
    wchar_t path[32768]{};
    const auto size=GetModuleFileNameW(nullptr,path,32768);
    if (!size || size>=32768) return {};
#ifdef OPENUSM_LINUX_PORT
    std::string narrow_path; // [linux-port] filesystem::path spells wchar_t only on Windows
    for (DWORD i = 0; i < size; ++i) narrow_path.push_back(static_cast<char>(path[i]));
    auto dir=std::filesystem::path(narrow_path).parent_path();
    return dir.filename()=="windows" && dir.parent_path().filename()=="build" ?
        dir.parent_path().parent_path() : dir;
#else
    auto dir=std::filesystem::path(path).parent_path();
    return dir.filename()==L"windows" && dir.parent_path().filename()==L"build" ?
        dir.parent_path().parent_path() : dir;
#endif
}
inline void begin(bool remaster,bool vulkan,unsigned workers) noexcept {
    try {
        auto root=home();
        if (root.empty()) return;
#ifdef OPENUSM_LINUX_PORT
        root/="Diagnostics"; // [linux-port]
        std::filesystem::create_directories(root);
        const auto path=root/("USMProject-"+std::to_string(GetCurrentProcessId())+".txt");
        std::wstring wide_path; // [linux-port] CreateFileW takes the shim's wide strings
        for (char c : path.string()) wide_path.push_back(static_cast<wchar_t>(c));
        output=CreateFileW(wide_path.c_str(),GENERIC_WRITE,FILE_SHARE_READ,nullptr,CREATE_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr);
#else
        root/=L"Diagnostics";
        std::filesystem::create_directories(root);
        const auto path=root/(L"USMProject-"+std::to_wstring(GetCurrentProcessId())+L".txt");
        output=CreateFileW(path.c_str(),GENERIC_WRITE,FILE_SHARE_READ,nullptr,CREATE_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr);
#endif
        if (!enabled()) return;
        started=GetTickCount64();
        previous_filter=SetUnhandledExceptionFilter(fault);
        SYSTEMTIME time{}; GetSystemTime(&time);
        line("USMProject %s %04u-%02u-%02uT%02u:%02u:%02uZ pid=%lu",USMPROJECT_VERSION,
             time.wYear,time.wMonth,time.wDay,time.wHour,time.wMinute,time.wSecond,GetCurrentProcessId());
        MEMORYSTATUSEX ram{}; ram.dwLength=sizeof(ram); GlobalMemoryStatusEx(&ram);
        SYSTEM_INFO cpu{}; GetNativeSystemInfo(&cpu);
        line("Edition=%s renderer=%s logical CPUs=%lu workers=%u RAM MiB total=%llu available=%llu",
             remaster?"Remaster":"Original",vulkan?"Vulkan":"D3D9",cpu.dwNumberOfProcessors,workers,
             ram.ullTotalPhys>>20,ram.ullAvailPhys>>20);
    } catch (...) {} // Read-only installations can still play.
}
inline ULONGLONG last_frame=0,worst=0;
inline unsigned over50=0;
inline void frame_time() noexcept {
    const auto now=GetTickCount64();
    if (last_frame) {
        worst=std::max(worst,now-last_frame);
        if (now-last_frame>50) ++over50;
    }
    last_frame=now;
}
inline void frames(unsigned fps,unsigned width,unsigned height,bool venom,bool paused) noexcept {
    if (!enabled()) return;
    static ULONGLONG last=0;
    const auto now=GetTickCount64();
    if (last && now-last<15000) return;
    last=now;
    line("Frame sample fps=%u resolution=%ux%u hero=%s menu=%d longest_gap_ms=%llu gaps_over_50ms=%u",
         fps,width,height,venom?"Venom":"Spider-Man",paused,worst,over50);
    worst=0;
    over50=0;
}
inline int finish(int code) noexcept {
    if (enabled()) {
        line("Engine exit=%d",code);
        SetUnhandledExceptionFilter(previous_filter);
        CloseHandle(output);
        output=INVALID_HANDLE_VALUE;
    }
    return code;
}
} // namespace usm_report

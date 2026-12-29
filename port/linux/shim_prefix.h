/* Linux-port prefix, included before every TU (-include).
   Order matters:
   1. glibc + libstdc++ headers first, while _WIN32 is still undefined, so
      libstdc++ filesystem keeps its POSIX (char) path format and glibc
      typedefs (ssize_t/time_t/uintptr_t/...) win over the MinGW copies.
   2. Then the MinGW keyword/_WIN32 macros the copied MinGW headers need.
   MSVC CRT aliases are declared here and implemented in winshim.cpp. */
#include <sys/types.h>
#include <stdint.h>
#include <stddef.h>
#include <wctype.h>
#include <wchar.h>
#include <filesystem>
#include <fstream>
#define _SSIZE_T_DEFINED 1
#define _TIME_T_DEFINED 1
#define _UINTPTR_T_DEFINED 1
#define _INTPTR_T_DEFINED 1
#define _PTRDIFF_T_DEFINED 1
#define _WCTYPE_T_DEFINED 1
#define __cdecl
#define __stdcall
#define __fastcall
#define __thiscall
#define __vectorcall
#define __declspec(x)
#define _WIN32 1
#define _WIN64 1
#define __MINGW64__ 1
#define __MINGW32__ 1
extern "C" {
int _wcsicmp(const wchar_t*, const wchar_t*);
int _wcsnicmp(const wchar_t*, const wchar_t*, size_t);
int _stricmp(const char*, const char*);
int _strnicmp(const char*, const char*, size_t);
wchar_t* _wgetenv(const wchar_t* name); // [linux-port] implemented in winshim.cpp
}

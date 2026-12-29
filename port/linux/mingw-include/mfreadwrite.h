#pragma once
// [linux-port] Declaration stubs; see mfidl.h. MF never loads on Linux.
#include <windows.h>
#include <mfidl.h>

#define MF_SOURCE_READER_ALL_STREAMS (static_cast<DWORD>(-1))
#define MF_SOURCE_READER_FIRST_AUDIO_STREAM (static_cast<DWORD>(-2))
#define MF_SOURCE_READERF_ERROR 0x00000001u
#define MF_SOURCE_READERF_ENDOFSTREAM 0x00000002u
#define MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED 0x00000010u

HRESULT MFCreateSourceReaderFromURL(LPCWSTR pwszURL, IMFAttributes* pAttributes, IMFSourceReader** ppSourceReader);

#pragma once
// [linux-port] Declaration stubs for Media Foundation interfaces. Port only:
// player_music.cpp loads MF dynamics and fails soft without it, so these
// declarations exist purely so the translation unit compiles on Linux.
#include <windows.h>

struct IMFMediaBuffer {
    virtual ~IMFMediaBuffer() = default;
    virtual ULONG Release() = 0;
    virtual HRESULT Lock(BYTE** ppbBuffer, BYTE** ppbMaxLength, DWORD* pcbCurrentLength) = 0;
    virtual HRESULT Unlock() = 0;
    virtual HRESULT GetCurrentLength(DWORD* pcbCurrentLength) = 0;
};
struct IMFSample {
    virtual ~IMFSample() = default;
    virtual ULONG Release() = 0;
    virtual HRESULT ConvertToContiguousBuffer(IMFMediaBuffer** ppBuffer) = 0;
};
struct IMFMediaType {
    virtual ~IMFMediaType() = default;
    virtual ULONG Release() = 0;
    virtual HRESULT SetGUID(REFGUID guidKey, REFGUID value) = 0;
    virtual HRESULT GetUINT32(REFGUID guidKey, UINT32* punValue) = 0;
};
struct IMFAttributes {
    virtual ~IMFAttributes() = default;
    virtual ULONG Release() = 0;
};
struct IMFSourceReader {
    virtual ~IMFSourceReader() = default;
    virtual ULONG Release() = 0;
    virtual HRESULT SetStreamSelection(DWORD dwStreamIndex, BOOL bSelected) = 0;
    virtual HRESULT SetCurrentMediaType(DWORD dwStreamIndex, IMFAttributes* pMediaTypeAttributes, IMFMediaType* pMediaType) = 0;
    virtual HRESULT GetCurrentMediaType(DWORD dwStreamIndex, IMFMediaType** ppMediaType) = 0;
    virtual HRESULT ReadSample(DWORD dwStreamIndex, DWORD dwControlFlags, DWORD* pdwActualStreamIndex,
                               DWORD* pdwStreamFlags, LONGLONG* pllTimestamp, IMFSample** ppSample) = 0;
};

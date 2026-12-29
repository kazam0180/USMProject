#pragma once
// [linux-port] Declaration stubs; see mfidl.h. MF never loads on Linux.
#include <windows.h>
#include <mfidl.h>

#define MF_VERSION 0x20070
#define MFSTARTUP_LITE 0x00000001u

HRESULT MFStartup(UINT32 Version, DWORD dwFlags);
HRESULT MFShutdown();
HRESULT MFCreateMediaType(IMFMediaType** ppMFType);

// GUID values are never reached on Linux (MFStartup stays null); zeroed
// placeholders keep the declarations honest about being stubs.
static const GUID MF_MT_MAJOR_TYPE = {};
static const GUID MF_MT_SUBTYPE = {};
static const GUID MF_MT_AUDIO_NUM_CHANNELS = {};
static const GUID MF_MT_AUDIO_SAMPLES_PER_SECOND = {};
static const GUID MF_MT_AUDIO_BITS_PER_SAMPLE = {};
static const GUID MFMediaType_Audio = {};
static const GUID MFAudioFormat_PCM = {};

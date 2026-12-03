#pragma once

// Shared by PassView.exe and PassViewCamera.dll. Include <initguid.h> first in exactly
// one translation unit per module to define the GUID.
#include <guiddef.h>

// {30004212-21C8-47BF-8B3F-6CBE8670F009}: PassView's own CLSID, distinct from stock
// Softcam so both can coexist.
DEFINE_GUID(CLSID_PassViewCamera, 0x30004212, 0x21c8, 0x47bf, 0x8b, 0x3f, 0x6c, 0xbe, 0x86, 0x70, 0xf0, 0x09);

#define PASSVIEW_CAMERA_CLSID_STRING L"{30004212-21C8-47BF-8B3F-6CBE8670F009}"
#define PASSVIEW_CAMERA_DEFAULT_NAME L"PassView Camera"
#define PASSVIEW_CAMERA_DLL_NAME L"PassViewCamera.dll"

// PassView always sends this format; the filter advertises it even before PassView runs.
#define PASSVIEW_CAMERA_WIDTH 1920
#define PASSVIEW_CAMERA_HEIGHT 1080

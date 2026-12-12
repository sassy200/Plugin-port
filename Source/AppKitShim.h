#pragma once
#include <CoreGraphics/CoreGraphics.h>

#ifdef __cplusplus
extern "C" {
#endif

// Uses void* so pure C++ files (PluginEditor.cpp) compile without Objective-C headers
void* CreateDesktopPluginHostView(CGRect frame, void** outNSViewPtr);
void DestroyDesktopPluginHostView(void* hostView);

// App-Extension-safe document picker for Standalone & AUv3 on iPadOS
typedef void (*ZipPickerCallback)(const char* localFilePath, void* userData);
void PresentiOSZipDocumentPicker(void* nativeViewHandle, ZipPickerCallback callback, void* userData);

#ifdef __cplusplus
}
#endif

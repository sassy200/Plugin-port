#pragma once
#include <CoreGraphics/CoreGraphics.h>

#ifdef __cplusplus
extern "C" {
#endif

// Uses void* so pure C++ files (PluginEditor.cpp) compile without Objective-C headers
void* CreateDesktopPluginHostView(CGRect frame, void** outNSViewPtr);
void DestroyDesktopPluginHostView(void* hostView);

#ifdef __cplusplus
}
#endif

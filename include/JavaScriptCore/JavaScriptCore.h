// The JavaScriptCore C API on Vex: JavaScript.h, and on Apple systems the CoreFoundation bridge.
#ifndef VEX_JAVASCRIPTCORE_H
#define VEX_JAVASCRIPTCORE_H

#include <JavaScriptCore/JavaScript.h>

#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#ifdef __cplusplus
extern "C" {
#endif
JSStringRef JSStringCreateWithCFString(CFStringRef string);
CFStringRef JSStringCopyCFString(CFAllocatorRef allocator, JSStringRef string);
#ifdef __cplusplus
}
#endif
#endif

#endif

/* The little of CoreFoundation the plug-in uses (no iOS SDK here). */
#ifndef CF_H
#define CF_H
#include <stdint.h>
typedef const void *CFTypeRef, *CFAllocatorRef, *CFStringRef, *CFNumberRef, *CFBooleanRef, *CFDictionaryRef, *CFArrayRef;
typedef void *CFMutableDictionaryRef, *CFMutableArrayRef;
typedef signed long CFIndex;
typedef unsigned char Boolean;
typedef unsigned long CFTypeID;
extern const struct { CFIndex v; void *p[5]; } kCFTypeDictionaryKeyCallBacks;
extern const struct { CFIndex v; void *p[4]; } kCFTypeDictionaryValueCallBacks, kCFTypeArrayCallBacks;
extern const CFBooleanRef kCFBooleanTrue, kCFBooleanFalse;
extern const CFAllocatorRef kCFAllocatorSystemDefault;
enum { kCFNumberIntType = 9, kCFNumberFloatType = 12, kCFNumberDoubleType = 13 };
#define kCFStringEncodingUTF8 0x08000100u
CFTypeRef CFRetain(CFTypeRef);
void CFRelease(CFTypeRef);
Boolean CFEqual(CFTypeRef, CFTypeRef);
CFTypeID CFGetTypeID(CFTypeRef), CFNumberGetTypeID(void);
CFNumberRef CFNumberCreate(CFAllocatorRef, CFIndex type, const void *);
Boolean CFNumberGetValue(CFNumberRef, CFIndex type, void *);
CFMutableDictionaryRef CFDictionaryCreateMutable(CFAllocatorRef, CFIndex, const void *, const void *);
void CFDictionarySetValue(CFMutableDictionaryRef, const void *, const void *);
const void *CFDictionaryGetValue(CFDictionaryRef, const void *);
CFArrayRef CFArrayCreate(CFAllocatorRef, const void **, CFIndex, const void *);
CFMutableArrayRef CFArrayCreateMutable(CFAllocatorRef, CFIndex, const void *);
void CFArrayAppendValue(CFMutableArrayRef, const void *);
CFIndex CFArrayGetCount(CFArrayRef);
const void *CFArrayGetValueAtIndex(CFArrayRef, CFIndex);
Boolean CFStringGetCString(CFStringRef, char *, CFIndex, uint32_t);
#endif

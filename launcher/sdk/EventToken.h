/* EventToken.h shim for building WebView2 with MinGW-w64.
 * The official WebView2.h includes "EventToken.h", which ships with the
 * Windows SDK but not with MinGW. This is the ABI-exact definition of the
 * one struct it provides (matches the Windows SDK and the WebView2 loader
 * binary interface: a 64-bit opaque token passed by value). */
#ifndef __EventToken_h_SHIM__
#define __EventToken_h_SHIM__

typedef struct EventRegistrationToken
{
    __int64 value;
} EventRegistrationToken;

#endif /* __EventToken_h_SHIM__ */

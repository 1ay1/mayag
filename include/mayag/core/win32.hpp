#pragma once
#include "target.hpp"
// mayag/core/win32.hpp — the ONE way mayag's headers include <windows.h>.
//
// mayag is header-only, so whatever <windows.h> defines lands in every
// translation unit of every program that uses mayag. Left alone it defines,
// among a few thousand other things:
//
//   min / max           breaks std::min, std::max, numeric_limits<T>::max()
//   near / far          16-bit memory-model keywords, defined to NOTHING, so
//                       `bool near = ...` or `bool near(float, float)` stops
//                       compiling (hit in hand's input code and in mayag's
//                       own colour and SDF headers)
//   small / hyper       rpcndr.h's `char` / `__int64` (Tier::small, Key::hyper)
//
// So every include goes through here: lean, NOMINMAX, and the empty
// keyword macros removed again afterwards. Nothing in the Windows SDK
// headers needs them once those headers have been parsed.
//
// (IN / OUT / OPTIONAL, the SAL-era empty annotations, are NOT removed:
// every COM header parsed after this one -- ole2.h, rpcnsip.h, d3d11.h --
// still spells its parameters with them. The font engine's line-break
// class is LineBreak::IN_ instead.)

#if MAYAG_OS_WINDOWS
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN 1
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX 1
#  endif
#  include <windows.h>
// rpcndr.h (every COM header -- d3d11, dwrite -- includes it) has `#define
// small char` and `#define hyper __int64`: Tier::small became Tier::char and
// Key::hyper Key::__int64. Include it now, once, with the rpc.h it needs
// (WIN32_LEAN_AND_MEAN leaves that out) and while the SDK's own IN / OUT /
// near / far still stand; it is include-guarded, so the COM headers parsed
// later do not define them again. Both are taken back below -- after the
// COM base headers that still spell types with them (wtypesbase.h's
// `hyper *pData`), included here once so they are parsed while it stands.
#  include <rpc.h>
#  include <rpcndr.h>
#  include <ole2.h>
#  undef small
#  undef hyper
#  undef near
#  undef far
// ...but the SDK spells them through FAR / NEAR (minwindef.h: `#define FAR
// far`), in every COM header parsed after this one: combaseapi.h, objbase.h,
// ole2.h, oleauto.h (`LPMALLOC FAR * ppMalloc`). With `far` gone, FAR
// expanded to an unknown identifier and every MSVC build that reached a COM
// header (d3d11, dxgi, dwrite_2, dwmapi) stopped with 495 x "missing ','
// before '*'". The uppercase names expand to what `far` did: nothing.
#  undef FAR
#  undef NEAR
#  define FAR
#  define NEAR
#endif

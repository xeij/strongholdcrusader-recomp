// Functions Stronghold Crusader and its Miles DLL import that the other ports
// do not: the older KERNEL32 memory and file calls, GDI32's device caps, the
// file dialogs (always cancelled), Winsock 1 by ordinal (no network),
// DirectPlay (not available) and Bink's Miles and DirectDraw helpers.
#include <ctime>

#include "win32.h"

namespace scimitar::imports {
using namespace scimitar::win32;

// GlobalAlloc's handles are the memory itself (sh2_misc.cpp).
W32(kernel32, GlobalLock) { ret(c, arg(c, 0), 1); }
W32(kernel32, GlobalUnlock) { ret(c, 1, 1); }
W32(kernel32, GlobalHandle) { ret(c, arg(c, 0), 1); }

// The short form of a path is the path (the folders' names are plain ASCII).
W32(kernel32, GetShortPathNameW) {
    const std::u16string s = gwstr(arg(c, 0));
    const uint32_t cap = arg(c, 2);
    if (s.size() + 1 > cap) return ret(c, (uint32_t)s.size() + 1, 3);
    put_wstr(arg(c, 1), cap, s);
    ret(c, (uint32_t)s.size(), 3);
}

W32(kernel32, FileTimeToDosDateTime) {
    // (filetime, date, time): UTC, two-second steps from 1980.
    const uint32_t ft = arg(c, 0);
    const uint64_t t = (uint64_t)rd(ft + 4) << 32 | rd(ft);
    const time_t s = (time_t)(t / 10000000) - 11644473600ll;
    tm u{};
    gmtime_r(&s, &u);
    if (u.tm_year < 80) return ret(c, 0, 3);
    wr16(arg(c, 1), (uint16_t)((u.tm_year - 80) << 9 | (u.tm_mon + 1) << 5 | u.tm_mday));
    wr16(arg(c, 2), (uint16_t)(u.tm_hour << 11 | u.tm_min << 5 | u.tm_sec / 2));
    ret(c, 1, 3);
}

// A 32-bit desktop.
W32(gdi32, GetDeviceCaps) {
    uint32_t r = 0;
    switch (arg(c, 1)) {
    case 12: r = 32; break;            // BITSPIXEL
    case 14: r = 1; break;             // PLANES
    case 24: r = 0xffffffffu; break;   // NUMCOLORS
    case 88: case 90: r = 96; break;   // LOGPIXELSX, LOGPIXELSY
    default: trace("GetDeviceCaps(%u)", arg(c, 1)); break;
    }
    ret(c, r, 2);
}

W32(comdlg32, GetOpenFileNameA) { trace("GetOpenFileNameA: cancelled"); ret(c, 0, 1); }
W32(comdlg32, GetSaveFileNameA) { trace("GetSaveFileNameA: cancelled"); ret(c, 0, 1); }

// WSOCK32 by ordinal.
W32(wsock32, ord52) { ret(c, 0, 1); }            // gethostbyname
W32(wsock32, ord57) { ret(c, 0xffffffffu, 2); }  // gethostname
W32(wsock32, ord115) { ret(c, 10091, 2); }       // WSAStartup: WSASYSNOTREADY
W32(wsock32, ord116) { ret(c, 0xffffffffu, 0); } // WSACleanup

// DirectPlayCreate(guid, out, outer)
W32(dplayx, ord1) {
    if (arg(c, 1)) wr(arg(c, 1), 0);
    ret(c, 0x80040154u, 3);
}

// Bink's sound opener for Miles is only handed to BinkSetSoundSystem; videos
// play through their own host output.
W32(binkw32, _BinkOpenMiles_4) { ret(c, 0x10060, 1); }
// The surfaces are 5-6-5 (ddraw.mm): BINKSURFACE565.
W32(binkw32, _BinkDDSurfaceType_4) { ret(c, 10, 1); }

}  // namespace scimitar::imports

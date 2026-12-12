// Functions Stronghold 2's modules (and the MSVC 2010 runtime DLLs it ships
// with) import that the other ports do not. KERNEL32: pointer encoding, heap
// queries, the lstr* string functions, Global* memory, memory status,
// interlocked singly linked lists, and wide twins whose strings do not
// matter. SHELL32's CommandLineToArgvW and SHFOLDER's SHGetFolderPathW. The
// wide USER32 functions MSVC's Unicode layer loader looks up, with no dialogs.
#include <strings.h>

#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "com.h"
#include "win32.h"

namespace scimitar::imports {
using namespace scimitar::win32;

void imp_kernel32_CreateSemaphoreA(Context& c);
void imp_kernel32_GetStartupInfoA(Context& c);
void imp_kernel32_GetVersionExA(Context& c);
void imp_shell32_SHGetFolderPathW(Context& c);

// No pointer mangling: the runtime only needs DecodePointer to undo EncodePointer.
W32(kernel32, EncodePointer) { ret(c, arg(c, 0), 1); }
W32(kernel32, DecodePointer) { ret(c, arg(c, 0), 1); }

W32(kernel32, IsProcessorFeaturePresent) {
    // PF_COMPARE_EXCHANGE_DOUBLE 2, PF_MMX 3, PF_XMMI 6, PF_XMMI64 10, PF_SSE3 13
    const uint32_t f = arg(c, 0);
    ret(c, f == 2 || f == 3 || f == 6 || f == 10 || f == 13, 1);
}
W32(kernel32, DisableThreadLibraryCalls) { ret(c, 1, 1); }
W32(kernel32, IsBadReadPtr) { ret(c, 0, 2); }
W32(kernel32, IsBadWritePtr) { ret(c, 0, 2); }
W32(kernel32, IsBadCodePtr) { ret(c, 0, 1); }
W32(kernel32, IsDBCSLeadByte) { ret(c, 0, 1); }  // code page 1252: no lead bytes

// ---- heaps (kernel32_sync.cpp's are one guest heap) ----
W32(kernel32, HeapSetInformation) { ret(c, 1, 4); }
W32(kernel32, HeapQueryInformation) { ret(c, 0, 5); }
W32(kernel32, HeapValidate) { ret(c, 1, 3); }
W32(kernel32, HeapCompact) { ret(c, 0, 2); }
W32(kernel32, HeapWalk) {
    set_last_error(259);  // ERROR_NO_MORE_ITEMS
    ret(c, 0, 2);
}

// GlobalAlloc(flags, size): fixed memory only (GMEM_ZEROINIT 0x40 zeroes it).
W32(kernel32, GlobalAlloc) {
    const uint32_t size = arg(c, 1) ? arg(c, 1) : 1;
    const uint32_t p = galloc(size, 8);
    if (p && (arg(c, 0) & 0x40)) std::memset(gptr(p), 0, size);
    ret(c, p, 2);
}
W32(kernel32, GlobalFree) {
    if (arg(c, 0)) gfree(arg(c, 0));
    ret(c, 0, 1);
}

// 2 GB of memory, most of it free (the game sizes caches by it).
W32(kernel32, GlobalMemoryStatus) {
    const uint32_t m = arg(c, 0);
    const uint32_t v[8] = {32, 25, 0x80000000u, 0x60000000u, 0xffffffffu, 0xc0000000u, 0x7ffe0000u, 0x60000000u};
    std::memcpy(gptr(m), v, sizeof v);
    ret(c, 0, 1);
}
W32(kernel32, GlobalMemoryStatusEx) {
    const uint32_t m = arg(c, 0);
    std::memset(gptr(m + 4), 0, 60);
    wr(m + 4, 25);
    const uint64_t v[7] = {8ull << 30, 6ull << 30, 16ull << 30, 14ull << 30, 0x7ffe0000ull, 0x60000000ull, 0};
    std::memcpy(gptr(m + 8), v, sizeof v);
    ret(c, 1, 1);
}

// ---- strings ----
W32(kernel32, lstrlenA) { ret(c, arg(c, 0) ? (uint32_t)gstr(arg(c, 0)).size() : 0, 1); }
W32(kernel32, lstrlenW) { ret(c, arg(c, 0) ? (uint32_t)gwstr(arg(c, 0)).size() : 0, 1); }
W32(kernel32, lstrcpyA) {
    const std::string s = gstr(arg(c, 1));
    std::memcpy(gptr(arg(c, 0)), s.c_str(), s.size() + 1);
    ret(c, arg(c, 0), 2);
}
W32(kernel32, lstrcatA) {
    const std::string s = gstr(arg(c, 0)) + gstr(arg(c, 1));
    std::memcpy(gptr(arg(c, 0)), s.c_str(), s.size() + 1);
    ret(c, arg(c, 0), 2);
}
W32(kernel32, lstrcmpA) {
    const int r = std::strcmp(gstr(arg(c, 0)).c_str(), gstr(arg(c, 1)).c_str());
    ret(c, (uint32_t)(r < 0 ? -1 : r > 0), 2);
}
W32(kernel32, lstrcmpiA) {
    const int r = strcasecmp(gstr(arg(c, 0)).c_str(), gstr(arg(c, 1)).c_str());
    ret(c, (uint32_t)(r < 0 ? -1 : r > 0), 2);
}

// ---- the process and the system ----
W32(kernel32, GetCommandLineW) {
    static uint32_t line = [] {
        const std::u16string w = utf16(process().command_line);
        const uint32_t p = galloc(2 * ((uint32_t)w.size() + 1), 4);
        put_wstr(p, (uint32_t)w.size() + 1, w);
        return p;
    }();
    ret(c, line, 0);
}
W32(kernel32, GetStartupInfoW) { imp_kernel32_GetStartupInfoA(c); }  // the same fields, no strings
W32(kernel32, GetVersionExW) {
    // OSVERSIONINFOW: the A layout with a 256-byte (128 wide) service pack name.
    const uint32_t v = arg(c, 0), size = rd(v);
    std::memset(gptr(v + 4), 0, size - 4);
    wr(v + 4, 5), wr(v + 8, 1), wr(v + 12, 2600), wr(v + 16, 2);
    put_wstr(v + 20, 128, u"Service Pack 3");
    if (size >= 284) wr16(v + 276, 3);
    ret(c, 1, 1);
}
W32(kernel32, GetThreadLocale) { ret(c, 0x409, 0); }
W32(kernel32, GetUserGeoID) { ret(c, 244, 1); }  // the United States
W32(kernel32, GetLogicalDrives) { ret(c, 1u << 2, 0); }  // C:
W32(kernel32, GetDriveTypeW) { ret(c, 3, 1); }  // DRIVE_FIXED
W32(kernel32, GetSystemDirectoryA) {
    const std::string s = "C:\\WINDOWS\\system32";
    ret(c, arg(c, 1) > s.size() ? put_str(arg(c, 0), arg(c, 1), s) : (uint32_t)s.size() + 1, 2);
}
W32(kernel32, GetWindowsDirectoryA) {
    const std::string s = "C:\\WINDOWS";
    ret(c, arg(c, 1) > s.size() ? put_str(arg(c, 0), arg(c, 1), s) : (uint32_t)s.size() + 1, 2);
}
W32(kernel32, GetEnvironmentVariableA) {
    set_last_error(203);  // ERROR_ENVVAR_NOT_FOUND: the game's environment is empty
    ret(c, 0, 3);
}
W32(kernel32, ExpandEnvironmentStringsA) {
    const std::string s = gstr(arg(c, 0));
    if (arg(c, 2) > s.size()) put_str(arg(c, 1), arg(c, 2), s);
    ret(c, (uint32_t)s.size() + 1, 3);
}
W32(kernel32, SetEnvironmentVariableW) { ret(c, 1, 2); }
// GetProfileString(section, key, default, buf, cap): win.ini is empty.
W32(kernel32, GetProfileStringA) {
    const std::string d = gstr(arg(c, 2));
    ret(c, arg(c, 4) ? put_str(arg(c, 3), arg(c, 4), d) : 0, 5);
}
W32(kernel32, SetFileAttributesW) { ret(c, 1, 2); }
W32(kernel32, GetThreadPriority) { ret(c, 0, 1); }  // THREAD_PRIORITY_NORMAL
W32(kernel32, GetThreadTimes) {
    for (int k = 1; k <= 4; k++) std::memset(gptr(arg(c, k)), 0, 8);
    ret(c, 1, 5);
}
W32(kernel32, OutputDebugStringW) {
    if (std::getenv("SCIMITAR_LOG")) std::fprintf(stderr, "debug: %s", utf8(gwstr(arg(c, 0))).c_str());
    ret(c, 0, 1);
}
W32(kernel32, CreateSemaphoreW) {
    // Named semaphores are not shared between processes here: the name is dropped.
    const uint32_t a0 = arg(c, 0), a1 = arg(c, 1), a2 = arg(c, 2);
    const uint32_t esp = c.esp;
    c.esp -= 32;
    wr(c.esp + 4, a0), wr(c.esp + 8, a1), wr(c.esp + 12, a2), wr(c.esp + 16, 0);
    imp_kernel32_CreateSemaphoreA(c);
    c.esp = esp;
    ret(c, c.eax, 4);
}

// ---- interlocked singly linked lists: SLIST_HEADER {next, depth:16, sequence:16} ----
namespace {
std::mutex g_slist;
}
W32(kernel32, InitializeSListHead) {
    wr(arg(c, 0), 0), wr(arg(c, 0) + 4, 0);
    ret(c, 0, 1);
}
W32(kernel32, InterlockedPushEntrySList) {
    std::lock_guard<std::mutex> l(g_slist);
    const uint32_t h = arg(c, 0), e = arg(c, 1), first = rd(h);
    wr(e, first), wr(h, e);
    wr16(h + 4, rd16(h + 4) + 1), wr16(h + 6, rd16(h + 6) + 1);
    ret(c, first, 2);
}
W32(kernel32, InterlockedPopEntrySList) {
    std::lock_guard<std::mutex> l(g_slist);
    const uint32_t h = arg(c, 0), first = rd(h);
    if (first) wr(h, rd(first)), wr16(h + 4, rd16(h + 4) - 1), wr16(h + 6, rd16(h + 6) + 1);
    ret(c, first, 1);
}
W32(kernel32, InterlockedFlushSList) {
    std::lock_guard<std::mutex> l(g_slist);
    const uint32_t h = arg(c, 0), first = rd(h);
    wr(h, 0), wr16(h + 4, 0);
    ret(c, first, 1);
}
W32(kernel32, QueryDepthSList) {
    std::lock_guard<std::mutex> l(g_slist);
    ret(c, rd16(arg(c, 0) + 4), 1);
}

// ---- local atoms (the MinGW runtime of FreeType keeps a shared pointer in one) ----
namespace {
std::mutex g_atoms_lock;
std::vector<std::string> g_atoms;  // atom 0xc000 + k

uint32_t find_atom(const std::string& name) {
    for (size_t k = 0; k < g_atoms.size(); k++)
        if (strcasecmp(g_atoms[k].c_str(), name.c_str()) == 0) return 0xc000 + (uint32_t)k;
    return 0;
}
}  // namespace
// Integer atoms ("#123" or a value below 0xc000 passed as the name) are not
// supported: nothing here uses them.
W32(kernel32, AddAtomA) {
    std::lock_guard<std::mutex> l(g_atoms_lock);
    const std::string name = gstr(arg(c, 0));
    uint32_t a = find_atom(name);
    if (!a) g_atoms.push_back(name), a = 0xc000 + (uint32_t)g_atoms.size() - 1;
    ret(c, a, 1);
}
W32(kernel32, FindAtomA) {
    std::lock_guard<std::mutex> l(g_atoms_lock);
    const uint32_t a = find_atom(gstr(arg(c, 0)));
    if (!a) set_last_error(2);  // ERROR_FILE_NOT_FOUND
    ret(c, a, 1);
}
W32(kernel32, GetAtomNameA) {
    std::lock_guard<std::mutex> l(g_atoms_lock);
    const uint32_t a = arg(c, 0) & 0xffff;
    if (a < 0xc000 || a - 0xc000 >= g_atoms.size()) {
        set_last_error(6);  // ERROR_INVALID_HANDLE
        return ret(c, 0, 3);
    }
    ret(c, put_str(arg(c, 1), arg(c, 2), g_atoms[a - 0xc000]), 3);
}

// ---- ADVAPI32 ----
void imp_advapi32_RegOpenKeyExA(Context& c);
// RegOpenKeyA(key, subkey, out): RegOpenKeyExA with full access.
W32(advapi32, RegOpenKeyA) {
    const uint32_t key = arg(c, 0), sub = arg(c, 1), out = arg(c, 2), esp = c.esp;
    c.esp = (c.esp - 32) & ~15u;
    wr(c.esp + 4, key), wr(c.esp + 8, sub), wr(c.esp + 12, 0), wr(c.esp + 16, 0xf003f), wr(c.esp + 20, out);
    imp_advapi32_RegOpenKeyExA(c);
    c.esp = esp;
    ret(c, c.eax, 3);
}
// Security descriptors are accepted and ignored (one user, no ACLs).
W32(advapi32, InitializeSecurityDescriptor) { ret(c, 1, 2); }
W32(advapi32, SetSecurityDescriptorDacl) { ret(c, 1, 4); }

// ---- D3D9: the shader validator D3DX asks for after compiling ----
// Every shader is valid: the Direct3D layer reports what it cannot translate.
namespace {
template <int N> void ok_n(Context& c) { ret(c, 0, N); }
}  // namespace
W32(d3d9, Direct3DShaderValidatorCreate9) {
    static const uint32_t vt = com::make_vtable(
        "IDirect3DShaderValidator9", {{"QueryInterface", com::QueryInterface}, {"AddRef", com::AddRef},
                                      {"Release", com::Release}, {"Begin", ok_n<4>}, {"Instruction", ok_n<5>},
                                      {"End", ok_n<1>}});
    ret(c, com::create(vt, new com::Native), 0);
}

// ---- GDI32 ----
// No memory DCs: D3DX's ID3DXFont, which draws glyphs with GDI, fails to be
// created (Stronghold 2 uses one for debug text only).
W32(gdi32, CreateCompatibleDC) {
    trace("CreateCompatibleDC: no GDI drawing");
    ret(c, 0, 1);
}

// ---- SHELL32, SHFOLDER ----

// CommandLineToArgvW(line, &argc): one LocalAlloc block (LocalFree frees it)
// of argc pointers, then the strings. Windows' rules: spaces separate
// arguments outside quotes; 2n backslashes before a quote give n and the
// quote counts, 2n+1 give n and a literal quote.
W32(shell32, CommandLineToArgvW) {
    const std::u16string line = gwstr(arg(c, 0));
    std::vector<std::u16string> args;
    std::u16string cur;
    bool quoted = false, any = false;
    for (size_t k = 0; k < line.size(); k++) {
        const char16_t ch = line[k];
        if (ch == u'\\') {
            size_t n = 0;
            while (k < line.size() && line[k] == u'\\') n++, k++;
            if (k < line.size() && line[k] == u'"') {
                cur.append(n / 2, u'\\');
                if (n % 2) cur += u'"';
                else quoted = !quoted;
            } else {
                cur.append(n, u'\\');
                k--;
            }
            any = true;
        } else if (ch == u'"') {
            quoted = !quoted, any = true;
        } else if ((ch == u' ' || ch == u'\t') && !quoted) {
            if (any) args.push_back(cur), cur.clear(), any = false;
        } else {
            cur += ch, any = true;
        }
    }
    if (any) args.push_back(cur);
    uint32_t size = 4 * (uint32_t)args.size();
    for (const auto& a : args) size += 2 * ((uint32_t)a.size() + 1);
    const uint32_t block = galloc(size ? size : 4, 4);
    uint32_t text = block + 4 * (uint32_t)args.size();
    for (size_t k = 0; k < args.size(); k++) {
        wr(block + 4 * (uint32_t)k, text);
        put_wstr(text, (uint32_t)args[k].size() + 1, args[k]);
        text += 2 * ((uint32_t)args[k].size() + 1);
    }
    if (arg(c, 1)) wr(arg(c, 1), (uint32_t)args.size());
    ret(c, block, 2);
}

W32(shfolder, SHGetFolderPathW) { imp_shell32_SHGetFolderPathW(c); }

}  // namespace scimitar::imports

// ---- USER32 and SHELL32 wide functions that MSVC's Unicode layer loader
// (in the executable and dragonfly.dll) finds by walking export tables ----
namespace scimitar::imports {
void imp_user32_GetWindowLongA(Context& c);
void imp_user32_SetWindowLongA(Context& c);
void imp_user32_MessageBoxW(Context& c);
void imp_user32_wsprintfW(Context& c);
void imp_kernel32_GetTempPathW(Context& c);
void imp_kernel32_CreateMutexA(Context& c);
void imp_kernel32_FindResourceA(Context& c);

W32(user32, GetWindowLongW) { imp_user32_GetWindowLongA(c); }
W32(user32, SetWindowLongW) { imp_user32_SetWindowLongA(c); }
W32(user32, EnableWindow) { ret(c, 0, 2); }  // it was enabled
W32(user32, SendMessageW) {
    trace("SendMessageW(%08x, %04x, %08x, %08x): ignored", arg(c, 0), arg(c, 1), arg(c, 2), arg(c, 3));
    ret(c, 0, 4);
}
// CharLowerW(string or character): lower-cases in place (ASCII and Latin-1).
W32(user32, CharLowerW) {
    auto lower = [](uint16_t ch) -> uint16_t {
        return (ch >= 'A' && ch <= 'Z') || (ch >= 0xc0 && ch <= 0xde && ch != 0xd7) ? ch + 0x20 : ch;
    };
    const uint32_t p = arg(c, 0);
    if (p < 0x10000) return ret(c, lower((uint16_t)p), 1);
    for (uint32_t a = p; rd16(a); a += 2) wr16(a, lower(rd16(a)));
    ret(c, p, 1);
}
// Resource dialogs are not provided: the port starts the game without its
// settings dialog (a settings file with the dialog off).
W32(user32, DialogBoxParamW) {
    std::fprintf(stderr, "win32: DialogBoxParamW(dialog %u): dialogs are not provided\n", arg(c, 1));
    ret(c, 0xffffffffu, 5);
}
W32(user32, CreateDialogIndirectParamW) {
    std::fprintf(stderr, "win32: CreateDialogIndirectParamW: dialogs are not provided\n");
    ret(c, 0, 5);
}
// Web pages and documents are not opened (the game offers its website).
W32(shell32, ShellExecuteW) {
    std::fprintf(stderr, "win32: ShellExecuteW(%s): not opened\n", utf8(gwstr(arg(c, 2))).c_str());
    ret(c, 2, 6);  // ERROR_FILE_NOT_FOUND
}
W32(shell32, ShellExecuteExW) { ret(c, 0, 1); }
// Named the same way as CreateMutexA's (one process: the names only matter within it).
W32(kernel32, CreateMutexW) {
    const uint32_t a0 = arg(c, 0), a1 = arg(c, 1), name = arg(c, 2);
    const uint32_t esp = c.esp;
    uint32_t text = 0;
    if (name) {
        const std::string n = utf8(gwstr(name));
        c.esp = (c.esp - (uint32_t)n.size() - 64) & ~15u;
        text = c.esp + 32;
        std::memcpy(gptr(text), n.c_str(), n.size() + 1);
    } else {
        c.esp = (c.esp - 32) & ~15u;
    }
    wr(c.esp + 4, a0), wr(c.esp + 8, a1), wr(c.esp + 12, text);
    imp_kernel32_CreateMutexA(c);
    c.esp = esp;
    ret(c, c.eax, 3);
}
// Resources by number (FindResourceA's), the only form the game uses.
W32(kernel32, FindResourceW) { imp_kernel32_FindResourceA(c); }
}  // namespace scimitar::imports

// MSVC's Unicode layer loader tells Windows NT from 9x by this ntdll export.
namespace scimitar::imports {
W32(ntdll, LdrUnloadDll) { ret(c, 0, 1); }  // STATUS_SUCCESS (FreeLibrary does nothing either)
}  // namespace scimitar::imports

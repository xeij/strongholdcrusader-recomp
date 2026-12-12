// Stronghold Crusader HD, the Windows release recompiled: what the Windows
// loader would do for Stronghold Crusader.exe and its Miles DLL, natively.
// Loads the prelinked image (tools/prelink.py) into guest memory, fills its
// import address table with the Windows layer, registers the DLL for
// LoadLibrary and GetProcAddress, runs its DllMain, then the executable's entry
// point.
//
//   shc [GAME_FOLDER] [game options...]
//
// The game folder defaults to $SHC_GAME, else the one the build used; the
// prelinked image to $SHC_IMAGE, else the build's.
#include <CoreFoundation/CoreFoundation.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#include "scimitar/guest_heap.h"
#include "scimitar/image_loader.h"
#include "scimitar/runtime.h"
#include "win32.h"

namespace prelinked {
struct Export {
    const char* name;
    uint32_t addr;
};
struct Module {
    const char* name;
    const char* file;
    uint32_t base, size, entry;
    bool at_start;
    const Export* exports;
    unsigned count;
    const char* const* deps;  // null-terminated
};
}  // namespace prelinked
#include "modules.inc"

using namespace scimitar;
using namespace prelinked;

namespace {

std::string env_or(const char* name, const char* fallback) {
    const char* v = std::getenv(name);
    return v && *v ? v : fallback;
}

bool is_dir(const std::string& p) {
    struct stat st;
    return ::stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

// The merged image's header page lists every module's sections and does not
// fit; the executable's own (its CRT reads it through __ImageBase) goes back.
void restore_exe_headers(GuestMemory& mem, const std::string& exe, uint32_t base) {
    std::ifstream f(exe, std::ios::binary);
    std::vector<char> page(0x1000);
    if (!f.read(page.data(), (std::streamsize)page.size())) fatal("cannot read %s", exe.c_str());
    std::memcpy(mem.ptr(base), page.data(), page.size());
}

struct Start {
    GuestMemory* mem;
    uint32_t entry, exe_base;
};
Start g_start;

void* guest_main(void*) {
    // 16 MB of guest stack (the executable asks for less).
    constexpr uint32_t kStack = 16u << 20;
    const uint32_t stack = heap::alloc(*g_start.mem, kStack, 16);
    Context c;
    c.esp = stack + kStack - 64;
    c.fpu.cw = 0x027f;  // as Windows starts a thread: 53-bit precision
    win32::attach_thread(c, stack + kStack, stack);
    // The DLLs the executable imports, each after the ones it imports, as
    // the Windows loader runs them.
    for (unsigned k = 0; k < kModuleCount; k++)
        if (kModules[k].at_start && kModules[k].base != g_start.exe_base &&
            !win32::load_guest_module(c, kModules[k].name))
            fatal("%s failed to initialize", kModules[k].name);
    call_guest(c, g_start.entry, {});
    std::fprintf(stderr, "shc: the entry point returned\n");
    std::exit(0);
}

}  // namespace

int main(int argc, char** argv) {
    // The compact guest layout: the heap at 0x08000000, so the game's memory
    // stays in the low 2 GB as on 32-bit Windows. The prelinked modules end
    // below it.
    setenv("SCIMITAR_COMPACT_GUEST", "1", 1);
    // A strategy game's pointer: the mouse stays free and the game's cursors
    // are the Mac's (the shared layer otherwise captures it, as a first-person
    // game wants).
    setenv("SCIMITAR_NO_MOUSE_CAPTURE", "1", 0);
    std::string game = env_or("SHC_GAME", SHC_DEFAULT_GAME);
    int first_option = 1;
    if (argc > 1 && is_dir(argv[1])) game = argv[1], first_option = 2;
    char real[4096];
    if (realpath(game.c_str(), real)) game = real;
    const std::string exe = game + "/Stronghold Crusader.exe";
    const std::string merged = env_or("SHC_IMAGE", SHC_DEFAULT_IMAGE);
    if (access(exe.c_str(), R_OK) != 0 || access(merged.c_str(), R_OK) != 0) {
        std::fprintf(stderr, "shc: need %s and the prelinked image %s (pass the game folder, or set SHC_GAME "
                             "and SHC_IMAGE)\n", exe.c_str(), merged.c_str());
        return 2;
    }

    static GuestMemory mem;
    LoadedImage image = load_image(mem, merged);
    for (unsigned k = 0; k < kModuleCount; k++)
        if (kModules[k].base + kModules[k].size > heap::base()) fatal("%s overlaps the guest heap", kModules[k].name);
    restore_exe_headers(mem, exe, image.image->image_base());
    std::vector<std::string> args{exe};
    for (int k = first_option; k < argc; k++) args.push_back(argv[k]);
    win32::load_process(mem, *image.image, exe, args, "shc");
    for (unsigned k = 0; k < kModuleCount; k++) {
        const Module& m = kModules[k];
        if (m.base == image.image->image_base()) continue;
        win32::GuestModule g{m.name, m.file, m.base, m.entry, {}, {}};
        for (unsigned e = 0; e < m.count; e++) g.exports[m.exports[e].name] = m.exports[e].addr;
        for (const char* const* d = m.deps; *d; d++) g.deps.push_back(*d);
        win32::add_guest_module(std::move(g));
    }
    if (chdir(win32::process().host_dir.c_str()) != 0) fatal("cannot enter %s", win32::process().host_dir.c_str());

    // The guest main thread runs on a host thread of its own with a large
    // stack for the translated frames; the host main thread runs the run loop
    // for the AppKit work USER32 sends it. ExitProcess ends the process.
    g_start = {&mem, image.image->entry(), image.image->image_base()};
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 512u << 20);
    pthread_t thread;
    pthread_create(&thread, &attr, guest_main, nullptr);
    for (;;) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 1.0, false);
}

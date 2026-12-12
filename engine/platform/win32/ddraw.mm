// DirectDraw 1 (ddraw!DirectDrawCreate, IDirectDraw, IDirectDrawSurface) for
// games that draw their picture themselves: 16-bit (5-6-5) surfaces in guest
// memory, software blits, and a primary surface shown through the window's
// Metal layer.
//
// The desktop is 32-bit, so a game that wants 16-bit surfaces asks for a full
// screen mode. SetDisplayMode gives the window's client area (and
// GetSystemMetrics) that size; the layer scales the picture to the window.
//
// Flip and blits to the primary surface present: the picture is converted to
// 32 bits and handed to a present queue, at most 60 times a second. The game
// waits for its turn there as it would for the vertical blank, but never for
// the GPU; a picture that comes while one is on its way replaces it.
//
// SCIMITAR_SCREENSHOT=dir, SCIMITAR_SCREENSHOT_EVERY=N (default 300): every
// Nth presented picture as a PPM.
#import <Cocoa/Cocoa.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>

#include <sys/stat.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

#include "com.h"
#include "win32.h"
#include "win32_window.h"

namespace scimitar::win32::ddraw {

using namespace scimitar::win32::com;

constexpr uint32_t DD_OK = 0, DDERR_INVALIDPARAMS = 0x80070057u, DDERR_UNSUPPORTED = 0x80004001u,
                   DDERR_NOTFOUND = 0x887600ffu, DDERR_INVALIDRECT = 0x88760096u, DDERR_INVALIDPIXELFORMAT = 0x88760091u;
// DDSURFACEDESC: 108 bytes.
constexpr uint32_t kDescSize = 0x6c, kHeight = 0x08, kWidth = 0x0c, kPitch = 0x10, kBackBuffers = 0x14,
                   kRefresh = 0x18, kData = 0x24, kFormat = 0x48, kCaps = 0x68;
constexpr uint32_t DDSD_CAPS = 1, DDSD_HEIGHT = 2, DDSD_WIDTH = 4, DDSD_PITCH = 8, DDSD_BACKBUFFERCOUNT = 0x20,
                   DDSD_REFRESHRATE = 0x40000, DDSD_PIXELFORMAT = 0x1000;
constexpr uint32_t DDSCAPS_BACKBUFFER = 4, DDSCAPS_PRIMARY = 0x200;

struct Surface : Native {
    static constexpr uint32_t kKind = 0x44445331;  // "DDS1"
    uint32_t width = 0, height = 0, pitch = 0, data = 0, caps = 0;
    uint32_t hwnd = 0;
    uint32_t back = 0;  // the primary's back buffer (a guest object), 0 if none
    bool has_key = false;
    uint16_t key = 0;
    Surface() { kind = kKind; }
    ~Surface() override {
        if (data) gfree(data);
    }
};

struct DirectDraw : Native {
    uint32_t hwnd = 0;
    uint32_t width = 0, height = 0;  // the display mode, 0: the desktop's
};

uint32_t g_vt_dd = 0, g_vt_surface = 0;

// ---- presenting ----

struct Presenter {
    std::mutex lock;
    std::vector<uint16_t> picture;  // 5-6-5, the newest
    uint32_t w = 0, h = 0;
    bool busy = false, fresh = false;
    dispatch_queue_t queue = dispatch_queue_create("ddraw.present", DISPATCH_QUEUE_SERIAL);
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    id<MTLCommandQueue> commands = [device newCommandQueue];
    CAMetalLayer* layer = nil;
    uint64_t frames = 0;
};
Presenter& presenter() {
    static Presenter p;
    return p;
}

// 5-6-5 to opaque BGRA.
void to_bgra(const uint16_t* __restrict src, uint32_t* __restrict dst, size_t n) {
    for (size_t k = 0; k < n; k++) {
        const uint32_t v = src[k], r = v >> 11, g = v >> 5 & 63, b = v & 31;
        dst[k] = 0xff000000u | (r << 3 | r >> 2) << 16 | (g << 2 | g >> 4) << 8 | (b << 3 | b >> 2);
    }
}

void write_ppm(const char* path, const std::vector<uint16_t>& px, uint32_t w, uint32_t h) {
    FILE* f = std::fopen(path, "wb");
    if (!f) return;
    std::fprintf(f, "P6\n%u %u\n255\n", w, h);
    std::vector<uint8_t> row(3 * (size_t)w);
    std::vector<uint32_t> bgra(w);
    for (uint32_t y = 0; y < h; y++) {
        to_bgra(px.data() + (size_t)y * w, bgra.data(), w);
        for (uint32_t x = 0; x < w; x++) {
            const uint32_t v = bgra[x];
            row[3 * x] = v >> 16, row[3 * x + 1] = v >> 8, row[3 * x + 2] = v;
        }
        std::fwrite(row.data(), 1, row.size(), f);
    }
    std::fclose(f);
}

// Shows the newest picture, then any that came meanwhile (present queue).
void show() {
    Presenter& p = presenter();
    static std::vector<uint16_t> picture;  // this queue's own
    for (;;) {
        @autoreleasepool {
            uint32_t w, h;
            CAMetalLayer* layer;
            {
                std::lock_guard<std::mutex> l(p.lock);
                if (!p.fresh) {
                    p.busy = false;
                    return;
                }
                p.fresh = false;
                w = p.w, h = p.h, layer = p.layer;
                picture.swap(p.picture);
            }
            if (!layer) continue;
            layer.drawableSize = CGSizeMake(w, h);
            id<CAMetalDrawable> drawable = [layer nextDrawable];
            if (!drawable) continue;  // hidden or minimized
            id<MTLBuffer> staging = [p.device newBufferWithLength:4 * (size_t)w * h options:MTLResourceStorageModeShared];
            to_bgra(picture.data(), (uint32_t*)staging.contents, (size_t)w * h);
            id<MTLCommandBuffer> cb = [p.commands commandBuffer];
            id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
            [blit copyFromBuffer:staging sourceOffset:0 sourceBytesPerRow:4 * (NSUInteger)w
                sourceBytesPerImage:4 * (NSUInteger)w * h sourceSize:MTLSizeMake(w, h, 1)
                          toTexture:drawable.texture destinationSlice:0 destinationLevel:0
                  destinationOrigin:MTLOriginMake(0, 0, 0)];
            [blit endEncoding];
            // The trace counts the pictures that reach the display (a dropped
            // one has no time).
            if (static const bool traced = std::getenv("SCIMITAR_TRACE_WIN32"); traced)
                [drawable addPresentedHandler:^(id<MTLDrawable> d) {
                    static std::atomic<uint32_t> shown{0}, dropped{0};
                    ++(d.presentedTime > 0 ? shown : dropped);
                    if ((shown + dropped) % 600 == 0)
                        trace("ddraw: %u pictures on the display, %u dropped (%ux%u)", shown.load(), dropped.load(), w, h);
                }];
            [cb presentDrawable:drawable];
            [cb commit];
        }
    }
}

void present(const Surface* s) {
    Presenter& p = presenter();
    using Clock = std::chrono::steady_clock;
    static Clock::time_point next = Clock::now();
    constexpr auto kFrame = std::chrono::nanoseconds(1000000000 / 60);
    const auto now = Clock::now();
    if (next > now) std::this_thread::sleep_until(next);
    next = std::max(next, now - kFrame) + kFrame;
    if (!p.layer) {
        __block CAMetalLayer* layer = nil;
        NSView* view = window_view(s->hwnd);
        dispatch_block_t setup = ^{
            if (![view.layer isKindOfClass:CAMetalLayer.class]) return;
            layer = (CAMetalLayer*)view.layer;
            layer.device = p.device;
            layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
            layer.framebufferOnly = NO;  // the picture is copied into the drawable
            layer.opaque = YES;
        };
        if ([NSThread isMainThread]) setup();
        else dispatch_sync(dispatch_get_main_queue(), setup);
        std::lock_guard<std::mutex> l(p.lock);
        p.layer = layer;
    }
    static const char* shots = std::getenv("SCIMITAR_SCREENSHOT");
    static const uint64_t every = std::getenv("SCIMITAR_SCREENSHOT_EVERY")
                                      ? std::max(1ull, std::strtoull(std::getenv("SCIMITAR_SCREENSHOT_EVERY"), nullptr, 10))
                                      : 300;
    const uint64_t frame = ++p.frames;
    bool start = false;
    {
        std::lock_guard<std::mutex> l(p.lock);
        p.w = s->width, p.h = s->height;
        p.picture.resize((size_t)p.w * p.h);
        for (uint32_t y = 0; y < p.h; y++)
            std::memcpy(p.picture.data() + (size_t)y * p.w, gptr(s->data + y * s->pitch), 2 * (size_t)p.w);
        if (shots && frame % every == 0) {
            ::mkdir(shots, 0755);
            char path[1024];
            std::snprintf(path, sizeof path, "%s/frame_%06llu.ppm", shots, (unsigned long long)frame);
            write_ppm(path, p.picture, p.w, p.h);
        }
        if (const std::string path = requested_picture(); !path.empty()) write_ppm(path.c_str(), p.picture, p.w, p.h);
        p.fresh = true;
        if (!p.busy) p.busy = start = true;
    }
    if (start) dispatch_async(p.queue, ^{ show(); });
    input_frame(frame);
}

// ---- surfaces ----

Surface* surf(Context& c, int i = 0) {
    Surface* s = as<Surface>(arg(c, i));
    if (!s) fatal("DirectDraw surface method on %08x", arg(c, i));
    return s;
}

uint32_t new_surface(uint32_t w, uint32_t h, uint32_t caps, uint32_t hwnd) {
    auto* s = new Surface;
    s->width = w, s->height = h, s->pitch = (2 * w + 7) & ~7u, s->caps = caps, s->hwnd = hwnd;
    s->data = galloc(s->pitch * h, 16);
    if (!s->data) fatal("no memory for a %ux%u surface", w, h);
    std::memset(gptr(s->data), 0, (size_t)s->pitch * h);
    return create(g_vt_surface, s);
}

void put_format(uint32_t p) {  // DDPIXELFORMAT: RGB 5-6-5
    std::memset(gptr(p), 0, 32);
    wr(p, 32), wr(p + 4, 0x40), wr(p + 12, 16), wr(p + 16, 0xf800), wr(p + 20, 0x07e0), wr(p + 24, 0x001f);
}

void put_desc(uint32_t d, const Surface* s) {
    std::memset(gptr(d + 4), 0, kDescSize - 4);
    wr(d + 4, DDSD_CAPS | DDSD_HEIGHT | DDSD_WIDTH | DDSD_PITCH | DDSD_PIXELFORMAT | (s->back ? DDSD_BACKBUFFERCOUNT : 0));
    wr(d + kHeight, s->height), wr(d + kWidth, s->width), wr(d + kPitch, s->pitch);
    if (s->back) wr(d + kBackBuffers, 1);
    put_format(d + kFormat);
    wr(d + kCaps, s->caps);
}

struct Rect {
    int l, t, r, b;
};
Rect rect_at(uint32_t p, const Surface* s) {
    if (!p) return {0, 0, (int)s->width, (int)s->height};
    return {(int)rd(p), (int)rd(p + 4), (int)rd(p + 8), (int)rd(p + 12)};
}
uint16_t* line(const Surface* s, int y) { return (uint16_t*)gptr(s->data + (uint32_t)y * s->pitch); }

// Copies `sr` of `src` to `dr` of `dst`, scaled when their sizes differ
// (nearest pixel), clipped to both surfaces.
void copy_rect(Surface* dst, Rect dr, const Surface* src, Rect sr, bool keyed) {
    const int dw = dr.r - dr.l, dh = dr.b - dr.t, sw = sr.r - sr.l, sh = sr.b - sr.t;
    if (dw <= 0 || dh <= 0 || sw <= 0 || sh <= 0) return;
    const bool same = dw == sw && dh == sh;
    for (int k = 0; k < dh; k++) {
        const int y = src == dst && sr.t < dr.t ? dh - 1 - k : k;  // overlapping: from the far end
        const int dy = dr.t + y, sy = sr.t + (same ? y : (int)((int64_t)y * sh / dh));
        if (dy < 0 || dy >= (int)dst->height || sy < 0 || sy >= (int)src->height) continue;
        uint16_t* d = line(dst, dy);
        const uint16_t* s = line(src, sy);
        if (same && !keyed) {
            const int skip = std::max({0, -dr.l, -sr.l});
            const int end = std::min({dw, (int)dst->width - dr.l, (int)src->width - sr.l});
            if (end > skip) std::memmove(d + dr.l + skip, s + sr.l + skip, 2 * (size_t)(end - skip));
            continue;
        }
        for (int x = 0; x < dw; x++) {
            const int dx = dr.l + x, sx = sr.l + (same ? x : (int)((int64_t)x * sw / dw));
            if (dx < 0 || dx >= (int)dst->width || sx < 0 || sx >= (int)src->width) continue;
            if (!keyed || s[sx] != src->key) d[dx] = s[sx];
        }
    }
}

void shown(const Surface* dst) {
    if (dst->caps & DDSCAPS_PRIMARY) present(dst);
}

// Blt(this, dest rect, source, source rect, flags, effects)
void sf_Blt(Context& c) {
    Surface* dst = surf(c);
    const uint32_t flags = arg(c, 4), fx = arg(c, 5);
    const Rect dr = rect_at(arg(c, 1), dst);
    if (flags & 0x400) {  // DDBLT_COLORFILL: DDBLTFX::dwFillColor
        const uint16_t v = fx ? (uint16_t)rd(fx + 80) : 0;
        for (int y = std::max(0, dr.t); y < std::min<int>(dr.b, dst->height); y++)
            for (int x = std::max(0, dr.l); x < std::min<int>(dr.r, dst->width); x++) line(dst, y)[x] = v;
    } else if (const Surface* src = as<Surface>(arg(c, 2))) {
        copy_rect(dst, dr, src, rect_at(arg(c, 3), src), (flags & 0x8000) && src->has_key);  // DDBLT_KEYSRC
    } else {
        trace("IDirectDrawSurface::Blt: flags %08x without a source", flags);
        return ret(c, DDERR_UNSUPPORTED, 6);
    }
    shown(dst);
    ret(c, DD_OK, 6);
}

// BltFast(this, x, y, source, source rect, flags)
void sf_BltFast(Context& c) {
    Surface* dst = surf(c);
    const Surface* src = surf(c, 3);
    const Rect sr = rect_at(arg(c, 4), src);
    const int x = (int)arg(c, 1), y = (int)arg(c, 2);
    if (sr.r <= sr.l || sr.b <= sr.t) return ret(c, DDERR_INVALIDRECT, 6);
    copy_rect(dst, {x, y, x + sr.r - sr.l, y + sr.b - sr.t}, src, sr, (arg(c, 5) & 1) && src->has_key);
    shown(dst);
    ret(c, DD_OK, 6);
}

// Flip(this, target override, flags): the two surfaces trade their memory.
void sf_Flip(Context& c) {
    Surface* s = surf(c);
    Surface* back = s->back ? as<Surface>(s->back) : nullptr;
    if (!back) return ret(c, DDERR_UNSUPPORTED, 3);
    std::swap(s->data, back->data);
    present(s);
    ret(c, DD_OK, 3);
}

void sf_GetAttachedSurface(Context& c) {
    Surface* s = surf(c);
    const uint32_t caps = rd(arg(c, 1)), out = arg(c, 2);
    Surface* back = (caps & DDSCAPS_BACKBUFFER) && s->back ? as<Surface>(s->back) : nullptr;
    if (!back) {
        wr(out, 0);
        return ret(c, DDERR_NOTFOUND, 3);
    }
    back->refs++;
    wr(out, s->back);
    ret(c, DD_OK, 3);
}

void sf_Release(Context& c) {
    Surface* s = surf(c);
    const uint32_t back = s->refs == 1 ? s->back : 0;
    if (Surface* b = back ? as<Surface>(back) : nullptr)
        if (--b->refs == 0) destroy(back);
    Release(c);
}

// Lock(this, rect, desc, flags, event)
void sf_Lock(Context& c) {
    Surface* s = surf(c);
    const uint32_t r = arg(c, 1), d = arg(c, 2);
    put_desc(d, s);
    wr(d + 4, rd(d + 4) | 0x800);  // DDSD_LPSURFACE
    wr(d + kData, s->data + (r ? rd(r + 4) * s->pitch + 2 * rd(r) : 0));
    ret(c, DD_OK, 5);
}
void sf_Unlock(Context& c) {
    shown(surf(c));
    ret(c, DD_OK, 2);
}
void sf_GetSurfaceDesc(Context& c) {
    put_desc(arg(c, 1), surf(c));
    ret(c, DD_OK, 2);
}
void sf_GetPixelFormat(Context& c) {
    put_format(arg(c, 1));
    ret(c, DD_OK, 2);
}
void sf_GetCaps(Context& c) {
    wr(arg(c, 1), surf(c)->caps);
    ret(c, DD_OK, 2);
}
void sf_SetColorKey(Context& c) {
    Surface* s = surf(c);
    if (arg(c, 1) & 8) {  // DDCKEY_SRCBLT
        s->has_key = arg(c, 2) != 0;
        if (s->has_key) s->key = (uint16_t)rd(arg(c, 2));
    }
    ret(c, DD_OK, 3);
}
void sf_IsLost(Context& c) { ret(c, DD_OK, 1); }  // surfaces are never lost
void sf_Restore(Context& c) { ret(c, DD_OK, 1); }
void sf_GetBltStatus(Context& c) { ret(c, DD_OK, 2); }
void sf_GetFlipStatus(Context& c) { ret(c, DD_OK, 2); }

// ---- IDirectDraw ----

DirectDraw* dd(Context& c) {
    DirectDraw* d = as<DirectDraw>(arg(c, 0));
    if (!d) fatal("IDirectDraw method on %08x", arg(c, 0));
    return d;
}

// CreateSurface(this, desc, out, outer): the primary (the display mode's size,
// with a back buffer if asked) or a surface of the size asked for, all 5-6-5.
void dd_CreateSurface(Context& c) {
    DirectDraw* d = dd(c);
    const uint32_t desc = arg(c, 1), out = arg(c, 2), flags = rd(desc + 4), caps = rd(desc + kCaps);
    uint32_t w = rd(desc + kWidth), h = rd(desc + kHeight);
    if ((flags & DDSD_PIXELFORMAT) && rd(desc + kFormat + 12) != 16) return ret(c, DDERR_INVALIDPIXELFORMAT, 4);
    if (caps & DDSCAPS_PRIMARY) {
        int cw, ch;
        window_size(d->hwnd, &cw, &ch);
        w = d->width ? d->width : (uint32_t)cw, h = d->height ? d->height : (uint32_t)ch;
    } else if ((flags & (DDSD_WIDTH | DDSD_HEIGHT)) != (DDSD_WIDTH | DDSD_HEIGHT) || !w || !h || w > 16384 || h > 16384) {
        return ret(c, DDERR_INVALIDPARAMS, 4);
    }
    const uint32_t s = new_surface(w, h, caps, d->hwnd);
    if ((caps & DDSCAPS_PRIMARY) && (flags & DDSD_BACKBUFFERCOUNT) && rd(desc + kBackBuffers))
        as<Surface>(s)->back = new_surface(w, h, (caps & ~DDSCAPS_PRIMARY) | DDSCAPS_BACKBUFFER, d->hwnd);
    trace("IDirectDraw::CreateSurface(%ux%u, caps %08x) = %08x", w, h, caps, s);
    wr(out, s);
    ret(c, DD_OK, 4);
}

// EnumDisplayModes(this, flags, desc, context, callback): the usual sizes that
// fit the display's own pixels, 16-bit.
void dd_EnumDisplayModes(Context& c) {
    static const uint16_t kModes[][2] = {
        {640, 480},   {800, 600},   {1024, 600},  {1024, 768},  {1280, 720},  {1280, 1024}, {1360, 768}, {1366, 768},
        {1440, 900},  {1600, 900},  {1600, 1200}, {1680, 1050}, {1920, 1080}, {1920, 1200}, {2560, 1440}, {2560, 1600}};
    const uint32_t context = arg(c, 3), callback = arg(c, 4);
    __block uint32_t mw = 1920, mh = 1200;
    dispatch_block_t ask = ^{
        if (NSScreen* s = NSScreen.mainScreen) {
            mw = (uint32_t)(s.frame.size.width * s.backingScaleFactor);
            mh = (uint32_t)(s.frame.size.height * s.backingScaleFactor);
        }
    };
    if ([NSThread isMainThread]) ask();
    else dispatch_sync(dispatch_get_main_queue(), ask);
    const uint32_t desc = galloc(kDescSize);
    for (const auto& m : kModes) {
        if (m[0] > mw || m[1] > mh) continue;
        std::memset(gptr(desc), 0, kDescSize);
        wr(desc, kDescSize);
        wr(desc + 4, DDSD_HEIGHT | DDSD_WIDTH | DDSD_PITCH | DDSD_PIXELFORMAT | DDSD_REFRESHRATE);
        wr(desc + kWidth, m[0]), wr(desc + kHeight, m[1]), wr(desc + kPitch, 2u * m[0]), wr(desc + kRefresh, 60);
        put_format(desc + kFormat);
        if (!call_guest(c, callback, {desc, context})) break;  // DDENUMRET_CANCEL
    }
    gfree(desc);
    ret(c, DD_OK, 5);
}

void dd_SetCooperativeLevel(Context& c) {
    DirectDraw* d = dd(c);
    if (arg(c, 1)) d->hwnd = arg(c, 1);
    trace("IDirectDraw::SetCooperativeLevel(%x, %x)", arg(c, 1), arg(c, 2));
    if (!(arg(c, 2) & 1)) d->width = d->height = 0, set_display_mode(0, 0);  // not DDSCL_FULLSCREEN: the desktop's
    ret(c, DD_OK, 3);
}

void dd_SetDisplayMode(Context& c) {
    DirectDraw* d = dd(c);
    const uint32_t w = arg(c, 1), h = arg(c, 2), bits = arg(c, 3);
    trace("IDirectDraw::SetDisplayMode(%ux%u, %u bits)", w, h, bits);
    if (bits != 16) return ret(c, DDERR_UNSUPPORTED, 4);
    d->width = w, d->height = h;
    set_display_mode((int)w, (int)h);
    window_resized(c, d->hwnd, (int)w, (int)h);
    ret(c, DD_OK, 4);
}

void dd_RestoreDisplayMode(Context& c) {
    DirectDraw* d = dd(c);
    d->width = d->height = 0;
    set_display_mode(0, 0);
    ret(c, DD_OK, 1);
}

void dd_GetCaps(Context& c) {
    for (int k = 1; k <= 2; k++)
        if (const uint32_t p = arg(c, k)) {
            const uint32_t size = rd(p);
            if (size < 12 || size > 0x200) return ret(c, DDERR_INVALIDPARAMS, 3);
            std::memset(gptr(p + 4), 0, size - 4);
            wr(p + 4, 0x40 | 0x200 | 0x400000 | 0x4000000);  // blits, stretched, colour keyed, colour filled
        }
    ret(c, DD_OK, 3);
}

void dd_GetDisplayMode(Context& c) {
    DirectDraw* d = dd(c);
    const uint32_t p = arg(c, 1);
    int w, h;
    window_size(d->hwnd, &w, &h);
    std::memset(gptr(p + 4), 0, kDescSize - 4);
    wr(p + 4, DDSD_HEIGHT | DDSD_WIDTH | DDSD_PITCH | DDSD_PIXELFORMAT | DDSD_REFRESHRATE);
    wr(p + kWidth, (uint32_t)w), wr(p + kHeight, (uint32_t)h), wr(p + kPitch, 2u * (uint32_t)w), wr(p + kRefresh, 60);
    put_format(p + kFormat);
    ret(c, DD_OK, 2);
}
void dd_FlipToGDISurface(Context& c) { ret(c, DD_OK, 1); }
void dd_WaitForVerticalBlank(Context& c) { ret(c, DD_OK, 3); }
void dd_Compact(Context& c) { ret(c, DD_OK, 1); }
void dd_Initialize(Context& c) { ret(c, 0x887600b7u /* DDERR_ALREADYINITIALIZED */, 2); }

void make_vtables() {
    if (g_vt_dd) return;
    g_vt_dd = make_vtable("IDirectDraw", {
        {"QueryInterface", nullptr}, {"AddRef", AddRef}, {"Release", Release}, {"Compact", dd_Compact},
        {"CreateClipper", nullptr}, {"CreatePalette", nullptr}, {"CreateSurface", dd_CreateSurface},
        {"DuplicateSurface", nullptr}, {"EnumDisplayModes", dd_EnumDisplayModes}, {"EnumSurfaces", nullptr},
        {"FlipToGDISurface", dd_FlipToGDISurface}, {"GetCaps", dd_GetCaps}, {"GetDisplayMode", dd_GetDisplayMode},
        {"GetFourCCCodes", nullptr}, {"GetGDISurface", nullptr}, {"GetMonitorFrequency", nullptr},
        {"GetScanLine", nullptr}, {"GetVerticalBlankStatus", nullptr}, {"Initialize", dd_Initialize},
        {"RestoreDisplayMode", dd_RestoreDisplayMode}, {"SetCooperativeLevel", dd_SetCooperativeLevel},
        {"SetDisplayMode", dd_SetDisplayMode}, {"WaitForVerticalBlank", dd_WaitForVerticalBlank}});
    g_vt_surface = make_vtable("IDirectDrawSurface", {
        {"QueryInterface", nullptr}, {"AddRef", AddRef}, {"Release", sf_Release}, {"AddAttachedSurface", nullptr},
        {"AddOverlayDirtyRect", nullptr}, {"Blt", sf_Blt}, {"BltBatch", nullptr}, {"BltFast", sf_BltFast},
        {"DeleteAttachedSurface", nullptr}, {"EnumAttachedSurfaces", nullptr}, {"EnumOverlayZOrders", nullptr},
        {"Flip", sf_Flip}, {"GetAttachedSurface", sf_GetAttachedSurface}, {"GetBltStatus", sf_GetBltStatus},
        {"GetCaps", sf_GetCaps}, {"GetClipper", nullptr}, {"GetColorKey", nullptr}, {"GetDC", nullptr},
        {"GetFlipStatus", sf_GetFlipStatus}, {"GetOverlayPosition", nullptr}, {"GetPalette", nullptr},
        {"GetPixelFormat", sf_GetPixelFormat}, {"GetSurfaceDesc", sf_GetSurfaceDesc}, {"Initialize", nullptr},
        {"IsLost", sf_IsLost}, {"Lock", sf_Lock}, {"ReleaseDC", nullptr}, {"Restore", sf_Restore},
        {"SetClipper", nullptr}, {"SetColorKey", sf_SetColorKey}, {"SetOverlayPosition", nullptr},
        {"SetPalette", nullptr}, {"Unlock", sf_Unlock}, {"UpdateOverlay", nullptr},
        {"UpdateOverlayDisplay", nullptr}, {"UpdateOverlayZOrder", nullptr}});
}

}  // namespace scimitar::win32::ddraw

namespace scimitar::imports {
using namespace scimitar::win32;

// DirectDrawCreate(driver guid, out, outer)
W32(ddraw, DirectDrawCreate) {
    ddraw::make_vtables();
    wr(arg(c, 1), com::create(ddraw::g_vt_dd, new ddraw::DirectDraw));
    trace("DirectDrawCreate");
    ret(c, 0, 3);
}

}  // namespace scimitar::imports

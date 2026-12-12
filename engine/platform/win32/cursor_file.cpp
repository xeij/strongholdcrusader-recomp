// Windows cursor files (cursor_file.h).
#include "cursor_file.h"

#include <algorithm>
#include <cstring>

namespace scimitar::win32 {

namespace {
uint32_t u16(const uint8_t* p) { return p[0] | p[1] << 8; }
uint32_t u32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

// The largest image of a .cur (or .ico) file.
bool parse_cur(const uint8_t* p, size_t n, CursorFrame* out) {
    if (n < 6 || u16(p) != 0 || (u16(p + 2) != 2 && u16(p + 2) != 1)) return false;
    const bool cur = u16(p + 2) == 2;
    const uint8_t* best = nullptr;
    int best_w = -1;
    for (uint32_t k = 0; k < u16(p + 4) && 6 + 16 * (size_t)(k + 1) <= n; k++) {
        const uint8_t* e = p + 6 + 16 * k;
        const int w = e[0] ? e[0] : 256;
        if (w > best_w) best = e, best_w = w;
    }
    if (!best) return false;
    const size_t size = u32(best + 8), off = u32(best + 12);
    if (off > n || size > n - off) return false;
    return parse_cursor_dib(p + off, size, cur ? (int)u16(best + 4) : 0, cur ? (int)u16(best + 6) : 0, out);
}
}  // namespace

bool parse_cursor_dib(const uint8_t* p, size_t n, int hx, int hy, CursorFrame* out) {
    if (n < 40 || u32(p) < 40 || u32(p) > n) return false;
    const int w = (int)u32(p + 4), h = (int)u32(p + 8) / 2, bpp = (int)u16(p + 14);
    if (w <= 0 || h <= 0 || w > 256 || h > 256 || u32(p + 16) != 0) return false;
    if (bpp != 1 && bpp != 4 && bpp != 8 && bpp != 24 && bpp != 32) return false;
    const size_t colors = bpp <= 8 ? (u32(p + 32) ? u32(p + 32) : 1u << bpp) : 0;
    if (colors > 256) return false;
    const size_t row = ((size_t)w * bpp + 31) / 32 * 4, mask_row = ((size_t)w + 31) / 32 * 4;
    const size_t pal = u32(p), xor_at = pal + 4 * colors, and_at = xor_at + row * h;
    if (and_at + mask_row * h > n) return false;
    out->w = w, out->h = h, out->hx = std::clamp(hx, 0, w - 1), out->hy = std::clamp(hy, 0, h - 1);
    out->rgba.assign(4 * (size_t)w * h, 0);
    bool alpha = false;  // 32-bit images: the alpha channel is used if any pixel sets it
    if (bpp == 32)
        for (size_t k = 0; k < (size_t)w * h; k++) alpha |= p[xor_at + 4 * k + 3] != 0;
    for (int y = 0; y < h; y++) {
        const uint8_t* src = p + xor_at + row * (h - 1 - y);
        const uint8_t* mask = p + and_at + mask_row * (h - 1 - y);
        for (int x = 0; x < w; x++) {
            uint8_t* d = out->rgba.data() + 4 * ((size_t)y * w + x);
            uint8_t bgr[4] = {0, 0, 0, 0};
            if (bpp <= 8) {
                const uint32_t v = bpp == 8 ? src[x] : bpp == 4 ? src[x / 2] >> (x & 1 ? 0 : 4) & 15 : src[x / 8] >> (7 - x % 8) & 1;
                if (v < colors) std::memcpy(bgr, p + pal + 4 * v, 3);
            } else {
                std::memcpy(bgr, src + x * (bpp / 8), bpp / 8);
            }
            const bool clear = mask[x / 8] >> (7 - x % 8) & 1;
            d[0] = bgr[2], d[1] = bgr[1], d[2] = bgr[0];
            // Masked pixels that are not black invert the screen; shown black.
            if (alpha) d[3] = bgr[3];
            else if (clear && (d[0] | d[1] | d[2])) d[0] = d[1] = d[2] = 0, d[3] = 255;
            else d[3] = clear ? 0 : 255;
        }
    }
    return true;
}

bool parse_cursor_file(const std::vector<uint8_t>& data, CursorImage* out) {
    const uint8_t* p = data.data();
    const size_t n = data.size();
    *out = {};
    if (n < 12 || std::memcmp(p, "RIFF", 4) != 0 || std::memcmp(p + 8, "ACON", 4) != 0) {
        CursorFrame f;
        if (!parse_cur(p, n, &f)) return false;
        out->frames.push_back(std::move(f));
        out->steps = {0}, out->jiffies = {1};
        return true;
    }
    uint32_t steps = 0, rate = 6;
    std::vector<uint32_t> rates, seq;
    // The chunks, with LIST "fram" opened in place.
    for (size_t at = 12; at + 8 <= n;) {
        const uint8_t* ck = p + at;
        const size_t size = std::min<size_t>(u32(ck + 4), n - at - 8);
        const uint8_t* body = ck + 8;
        if (!std::memcmp(ck, "LIST", 4) && size >= 4 && !std::memcmp(body, "fram", 4)) {
            at += 12;
            continue;
        }
        if (!std::memcmp(ck, "anih", 4) && size >= 36) {
            steps = u32(body + 8), rate = u32(body + 28);
            if (!(u32(body + 32) & 1)) return false;  // raw bitmaps instead of icons
        } else if (!std::memcmp(ck, "rate", 4)) {
            for (size_t k = 0; k + 4 <= size; k += 4) rates.push_back(u32(body + k));
        } else if (!std::memcmp(ck, "seq ", 4)) {
            for (size_t k = 0; k + 4 <= size; k += 4) seq.push_back(u32(body + k));
        } else if (!std::memcmp(ck, "icon", 4)) {
            CursorFrame f;
            if (!parse_cur(body, size, &f)) return false;
            out->frames.push_back(std::move(f));
        }
        at += 8 + size + (size & 1);
    }
    if (out->frames.empty()) return false;
    if (!steps || steps > 4096) steps = (uint32_t)(seq.empty() ? out->frames.size() : seq.size());
    for (uint32_t k = 0; k < steps; k++) {
        out->steps.push_back(std::min<uint32_t>(k < seq.size() ? seq[k] : k, (uint32_t)out->frames.size() - 1));
        out->jiffies.push_back(std::max(1u, k < rates.size() ? rates[k] : rate));
    }
    return true;
}

}  // namespace scimitar::win32

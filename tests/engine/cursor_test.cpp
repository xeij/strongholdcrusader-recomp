// The .cur/.ani decoder (engine/platform/win32/cursor_file.cpp) on cursors
// built here: a 1-bit and a 32-bit image, an animation, and damaged files.
#include <cstdio>
#include <cstdlib>
#include <string>

#include "cursor_file.h"

using namespace scimitar::win32;
using Bytes = std::vector<uint8_t>;

#define CHECK(x) \
    if (!(x)) { std::printf("cursor: line %d: %s\n", __LINE__, #x); std::exit(1); }

static void le(Bytes& b, uint32_t v, int n) {
    for (int k = 0; k < n; k++) b.push_back((uint8_t)(v >> 8 * k));
}
static void add(Bytes& b, const Bytes& more) { b.insert(b.end(), more.begin(), more.end()); }

// A w x h DIB of one colour depth: header at twice the height, then `rest`.
static Bytes dib(int w, int h, int bits, const Bytes& rest) {
    Bytes b;
    le(b, 40, 4), le(b, w, 4), le(b, 2 * h, 4), le(b, 1, 2), le(b, bits, 2);
    for (int k = 0; k < 6; k++) le(b, 0, 4);
    add(b, rest);
    return b;
}

static Bytes cur(int w, int h, int hx, int hy, const Bytes& image) {
    Bytes b;
    le(b, 0, 2), le(b, 2, 2), le(b, 1, 2);
    b.push_back((uint8_t)w), b.push_back((uint8_t)h), b.push_back(0), b.push_back(0);
    le(b, hx, 2), le(b, hy, 2), le(b, (uint32_t)image.size(), 4), le(b, 22, 4);
    add(b, image);
    return b;
}

static Bytes chunk(const char* id, const Bytes& body) {
    Bytes b(id, id + 4);
    le(b, (uint32_t)body.size(), 4);
    add(b, body);
    if (b.size() & 1) b.push_back(0);
    return b;
}

static uint32_t px(const CursorFrame& f, int x, int y) {
    const uint8_t* p = &f.rgba[4 * (size_t)(y * f.w + x)];
    return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
}

int main() {
    // 8x2, 1 bit: palette black and red (BGRA); rows are bottom up. The top row
    // is red, opaque in its left half; the bottom row is black and opaque.
    const Bytes mono = dib(8, 2, 1, {0, 0, 0, 0, 0, 0, 255, 0, /*colour*/ 0x00, 0, 0, 0, 0xff, 0, 0, 0,
                                     /*mask*/ 0x00, 0, 0, 0, 0x0f, 0, 0, 0});
    const Bytes file = cur(8, 2, 3, 1, mono);
    CursorImage c;
    CHECK(parse_cursor_file(file, &c));
    CHECK(c.frames.size() == 1);
    const CursorFrame& f = c.frames[0];
    CHECK(f.w == 8 && f.h == 2 && f.hx == 3 && f.hy == 1 && f.rgba.size() == 64);
    CHECK(px(f, 0, 0) == 0xff0000ff && px(f, 3, 0) == 0xff0000ff);
    CHECK((px(f, 1, 1) & 0xff) == 0xff && px(f, 1, 1) >> 8 == 0);

    // 1x1, 32 bits: the colour's own alpha.
    const Bytes argb = cur(1, 1, 0, 0, dib(1, 1, 32, {10, 20, 30, 128, 0, 0, 0, 0}));
    CursorImage a;
    CHECK(parse_cursor_file(argb, &a) && a.frames.size() == 1);
    CHECK(px(a.frames[0], 0, 0) == 0x1e140a80);

    // An animation of both, shown 0, 1, 0 for 5, 6 and 7 sixtieths.
    Bytes anih, rate, seq, icons = {'f', 'r', 'a', 'm'}, body = {'A', 'C', 'O', 'N'};
    for (uint32_t v : {36, 2, 3, 0, 0, 0, 0, 10, 3}) le(anih, v, 4);
    for (uint32_t v : {5, 6, 7}) le(rate, v, 4);
    for (uint32_t v : {0, 1, 0}) le(seq, v, 4);
    add(icons, chunk("icon", file)), add(icons, chunk("icon", argb));
    add(body, chunk("anih", anih)), add(body, chunk("rate", rate)), add(body, chunk("seq ", seq));
    add(body, chunk("LIST", icons));
    const Bytes ani = chunk("RIFF", body);
    CursorImage m;
    CHECK(parse_cursor_file(ani, &m));
    CHECK(m.frames.size() == 2 && m.steps == std::vector<uint32_t>({0, 1, 0}) &&
          m.jiffies == std::vector<uint32_t>({5, 6, 7}));

    // Cut short anywhere, a file is refused or read in part, never overrun.
    for (const Bytes& whole : {file, argb, ani})
        for (size_t n = 0; n < whole.size(); n++) {
            CursorImage x;
            parse_cursor_file(Bytes(whole.begin(), whole.begin() + (long)n), &x);
        }
    CursorImage none;
    CHECK(!parse_cursor_file({}, &none) && !parse_cursor_file(Bytes(64, 0x41), &none));
    std::printf("cursor: ok\n");
}

#pragma once
// Windows cursors decoded to straight-alpha RGBA: .cur and .ani files, and the
// RT_CURSOR resources of an executable.
#include <cstdint>
#include <vector>

namespace scimitar::win32 {

struct CursorFrame {
    int w = 0, h = 0, hx = 0, hy = 0;
    std::vector<uint8_t> rgba;
};
struct CursorImage {
    std::vector<CursorFrame> frames;
    std::vector<uint32_t> steps;   // the frame each step shows
    std::vector<uint32_t> jiffies; // how long, in 1/60 s
};

// A .cur or .ani file's bytes; false if it is neither or damaged.
bool parse_cursor_file(const std::vector<uint8_t>& data, CursorImage* out);
// A cursor's DIB (BITMAPINFOHEADER at twice the height, palette, colour rows, mask rows).
bool parse_cursor_dib(const uint8_t* p, size_t n, int hx, int hy, CursorFrame* out);

}  // namespace scimitar::win32

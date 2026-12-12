#pragma once
// The window and input state shared by USER32 (user32.mm), DirectInput and
// Direct3D: the game's window as a Cocoa view, and what the keyboard and mouse
// are doing (fed from Cocoa's events as PeekMessageA pumps them).
#include <cstdint>
#include <string>

#ifdef __OBJC__
@class NSView;
#else
typedef struct objc_object NSView;
#endif

namespace scimitar {
struct Context;
}

namespace scimitar::win32 {

NSView* window_view(uint32_t hwnd);  // the window's view (a CAMetalLayer's), or the first window's
void window_size(uint32_t hwnd, int* w, int* h);
// The window's size changed as Windows changes it for a full-screen device
// (CreateDevice, Reset): its rectangles follow, and the game gets WM_SIZE.
void window_resized(Context& c, uint32_t hwnd, int w, int h);
// The display mode a full-screen program set (DirectDraw's SetDisplayMode):
// what GetSystemMetrics reports as the screen; 0, 0 for the desktop's own.
void set_display_mode(int w, int h);
// Cmd-Q or the close button: WM_CLOSE to the game, then the process ends.
void request_quit();

// Input, from Cocoa events (Mac virtual key codes, NSEventType values).
void key_event(unsigned short mac_keycode, bool down);
void mouse_event(int ns_event_type, double dx, double dy);
void mouse_wheel(double dy);
// The cursor in the window's client coordinates (GetCursorPos; the window is
// the whole screen as the game sees it).
void cursor_position(int* x, int* y);
void set_cursor_position(int x, int y);
// The game's own cursor (Direct3D's SetCursorProperties, ShowCursor) as the
// Mac's while the pointer is over the window: rgba is w*h pixels, straight
// alpha, the hotspot at (hx, hy). Only seen when the mouse is not captured.
void set_game_cursor(const uint8_t* rgba, int w, int h, int hx, int hy);
void show_game_cursor(bool show);
// A key pressed or released as if typed in the window (scripted input):
// DirectInput's state, GetKeyboardState and WM_KEYDOWN/WM_KEYUP.
void window_key(unsigned short mac_keycode, bool down);
// Moves the cursor in the window, or presses a button there: msg is the
// window message (0x200 moved, 0x201/0x202 left, 0x204/0x205 right).
void window_mouse(int x, int y, uint32_t msg);
// The next presented picture goes to this PPM file ("" when none is asked for).
void request_picture(const char* path);
std::string requested_picture();
// The game pad (xinput.mm), in XInput's terms: false when none is connected
// (no controller and no SCIMITAR_PAD script).
struct PadState {
    uint16_t buttons = 0;  // XINPUT_GAMEPAD_* bits
    uint8_t lt = 0, rt = 0;
    int16_t lx = 0, ly = 0, rx = 0, ry = 0;
};
bool pad_state(PadState* out);

// Called once per presented frame: plays SCIMITAR_KEYS and SCIMITAR_PAD.
void input_frame(uint64_t frame);
uint64_t presented_frames();  // the last frame input_frame saw (the F6 overlay's frame rate)
void pad_frame(uint64_t frame);

// DirectInput's view: DIK scan codes (256 bytes, 0x80 = down), and the mouse's
// motion since the last read with its buttons.
void keyboard_state(uint8_t out[256]);
struct MouseState {
    int32_t dx, dy, dz;
    uint8_t buttons[4];
};
MouseState take_mouse_state();

}  // namespace scimitar::win32

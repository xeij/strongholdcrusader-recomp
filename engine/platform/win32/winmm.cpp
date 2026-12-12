// WINMM: the millisecond clock, multimedia timers and waveOut.
//
// timeSetEvent runs the game's callback on a guest thread of its own, as
// Windows does. waveOut plays 16- or 8-bit PCM through a host output unit: the
// buffers a program queues with waveOutWrite are read in order and marked done
// (WHDR_DONE) as they finish. With SCIMITAR_MUTE (or no output device) a clock
// consumes them at the same rate, silently. MIDI, the mixer, waveIn, aux and
// MCI report no devices.
#include <AudioUnit/AudioUnit.h>
#include <pthread.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "win32.h"

namespace scimitar::win32::winmm {

using Clock = std::chrono::steady_clock;
constexpr uint32_t MMSYSERR_BADDEVICEID = 2, MMSYSERR_INVALHANDLE = 5, MMSYSERR_NODRIVER = 6;

// ---- timers ----

struct Timer {
    uint32_t id = 0, delay = 1, proc = 0, user = 0, flags = 0;
    std::atomic<bool> dead{false};
};
std::mutex g_timers_lock;
std::map<uint32_t, std::shared_ptr<Timer>> g_timers;
uint32_t g_next_timer = 1;

void timer_thread(std::shared_ptr<Timer> t) {
    constexpr uint32_t kStack = 1u << 20;
    const uint32_t stack = galloc(kStack, 16);
    auto c = std::make_unique<Context>();
    c->esp = stack + kStack - 64;
    c->fpu.cw = 0x027f;
    attach_thread(*c, stack + kStack, stack);
    auto next = Clock::now();
    do {
        next += std::chrono::milliseconds(t->delay);
        const auto now = Clock::now();
        if (next < now - std::chrono::milliseconds(100)) next = now;  // stopped for a while: no burst
        std::this_thread::sleep_until(next);
        if (t->dead) break;
        if (t->flags & 0x30) signal_event(t->proc);  // TIME_CALLBACK_EVENT_SET / _PULSE
        else call_guest(*c, t->proc, {t->id, 0, t->user, 0, 0});
    } while ((t->flags & 1) && !t->dead);  // TIME_PERIODIC
    std::lock_guard<std::mutex> l(g_timers_lock);
    g_timers.erase(t->id);
    // The stack and TEB stay allocated: programs make a handful of timers.
}

// ---- waveOut ----

// WAVEHDR
constexpr uint32_t kHdrData = 0, kHdrLength = 4, kHdrFlags = 16;
constexpr uint32_t WHDR_DONE = 1, WHDR_PREPARED = 2, WHDR_INQUEUE = 16;

struct WaveOut : Object {
    uint32_t rate = 44100, channels = 2, bits = 16, block = 4;
    uint32_t callback = 0, instance = 0, flags = 0, handle = 0;
    std::mutex lock;
    std::deque<uint32_t> queue;  // WAVEHDRs, in guest memory
    uint32_t offset = 0;         // bytes read of the first
    uint64_t played = 0;         // bytes, for waveOutGetPosition
    float left = 1, right = 1;
    bool paused = false;
    std::atomic<bool> closed{false};
    AudioUnit unit = nullptr;
    std::thread clock;

    // Reads `frames` frames (into `out`, unless null: silence and advance).
    void pull(float* out, uint32_t frames) {
        if (out) std::memset(out, 0, sizeof(float) * 2 * frames);
        bool finished = false;
        {
            std::lock_guard<std::mutex> l(lock);
            if (paused) return;
            for (uint32_t k = 0; k < frames && !queue.empty();) {
                const uint32_t h = queue.front(), size = rd(h + kHdrLength);
                const uint32_t n = std::min(frames - k, offset < size ? (size - offset) / block : 0);
                if (out && n) {
                    const uint8_t* p = gptr(rd(h + kHdrData) + offset);
                    for (uint32_t i = 0; i < n; i++, p += block) {
                        float l, r;
                        if (bits == 16) {
                            int16_t v[2];
                            std::memcpy(v, p, channels > 1 ? 4 : 2);
                            l = v[0] / 32768.0f, r = channels > 1 ? v[1] / 32768.0f : l;
                        } else {
                            l = (p[0] - 128) / 128.0f, r = channels > 1 ? (p[1] - 128) / 128.0f : l;
                        }
                        out[2 * (k + i)] = l * left, out[2 * (k + i) + 1] = r * right;
                    }
                }
                k += n, offset += n * block, played += n * block;
                if (offset + block > size) {
                    finish(h);
                    queue.pop_front();
                    offset = 0, finished = true;
                }
            }
        }
        if (finished && (flags & 0x70000) == 0x50000) signal_event(callback);  // CALLBACK_EVENT
    }
    static void finish(uint32_t h) { wr(h + kHdrFlags, (rd(h + kHdrFlags) & ~WHDR_INQUEUE) | WHDR_DONE); }

    void reset() {
        std::lock_guard<std::mutex> l(lock);
        for (uint32_t h : queue) finish(h);
        queue.clear();
        offset = 0, played = 0;
    }
    void close() {
        if (closed.exchange(true)) return;
        if (unit) AudioOutputUnitStop(unit), AudioComponentInstanceDispose(unit), unit = nullptr;
        if (clock.joinable()) clock.join();
    }
    ~WaveOut() override { close(); }
};

OSStatus render(void* w, AudioUnitRenderActionFlags*, const AudioTimeStamp*, UInt32, UInt32 frames, AudioBufferList* io) {
    static_cast<WaveOut*>(w)->pull((float*)io->mBuffers[0].mData, frames);
    return noErr;
}

// The output unit at the wave's own rate (the unit converts), or the silent clock.
void start(WaveOut* w) {
    if (!std::getenv("SCIMITAR_MUTE")) {
        AudioComponentDescription desc{kAudioUnitType_Output, kAudioUnitSubType_DefaultOutput, kAudioUnitManufacturer_Apple, 0, 0};
        AudioComponent comp = AudioComponentFindNext(nullptr, &desc);
        AudioUnit unit = nullptr;
        if (comp && AudioComponentInstanceNew(comp, &unit) == noErr) {
            AudioStreamBasicDescription f{};
            f.mSampleRate = w->rate;
            f.mFormatID = kAudioFormatLinearPCM;
            f.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
            f.mChannelsPerFrame = 2, f.mBitsPerChannel = 32, f.mFramesPerPacket = 1;
            f.mBytesPerFrame = f.mBytesPerPacket = 8;
            AURenderCallbackStruct cb{render, w};
            if (AudioUnitSetProperty(unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &f, sizeof f) == noErr &&
                AudioUnitSetProperty(unit, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, &cb, sizeof cb) == noErr &&
                AudioUnitInitialize(unit) == noErr && AudioOutputUnitStart(unit) == noErr) {
                w->unit = unit;
                return;
            }
            AudioComponentInstanceDispose(unit);
        }
        std::fprintf(stderr, "%s: no sound output; waveOut plays silently\n", process().game_id.c_str());
    }
    w->clock = std::thread([w] {
        // SCIMITAR_AUDIO_DUMP=file: the silent output as raw stereo float.
        const char* path = std::getenv("SCIMITAR_AUDIO_DUMP");
        FILE* dump = path ? std::fopen(path, "wb") : nullptr;
        const uint32_t n = w->rate / 100;
        std::vector<float> samples(2 * (size_t)n);
        auto next = Clock::now();
        while (!w->closed) {
            next += std::chrono::milliseconds(10);
            std::this_thread::sleep_until(next);
            w->pull(dump ? samples.data() : nullptr, n);
            if (dump) std::fwrite(samples.data(), sizeof(float), samples.size(), dump);
        }
        if (dump) std::fclose(dump);
    });
}

}  // namespace scimitar::win32::winmm

namespace scimitar::imports {
using namespace scimitar::win32;
using namespace scimitar::win32::winmm;

void imp_kernel32_GetTickCount(Context& c);

W32(winmm, timeGetTime) { imp_kernel32_GetTickCount(c); }
W32(winmm, timeGetDevCaps) {
    const uint32_t p = arg(c, 0);
    if (!p || arg(c, 1) < 8) return ret(c, 97, 2);  // TIMERR_NOCANDO
    wr(p, 1), wr(p + 4, 1000000);
    ret(c, 0, 2);
}
W32(winmm, timeBeginPeriod) { ret(c, 0, 1); }
W32(winmm, timeEndPeriod) { ret(c, 0, 1); }

// timeSetEvent(delay, resolution, callback, user, flags)
W32(winmm, timeSetEvent) {
    auto t = std::make_shared<Timer>();
    t->delay = std::max(1u, arg(c, 0)), t->proc = arg(c, 2), t->user = arg(c, 3), t->flags = arg(c, 4);
    {
        std::lock_guard<std::mutex> l(g_timers_lock);
        t->id = g_next_timer++;
        g_timers[t->id] = t;
    }
    trace("timeSetEvent(%u ms, %08x, flags %x) = %u", t->delay, t->proc, t->flags, t->id);
    // Translated code needs a deep host stack (as CreateThread gives it).
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 256u << 20);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_t thread;
    auto* p = new std::shared_ptr<Timer>(t);
    const int err = pthread_create(&thread, &attr, [](void* q) -> void* {
        std::unique_ptr<std::shared_ptr<Timer>> timer(static_cast<std::shared_ptr<Timer>*>(q));
        timer_thread(*timer);
        return nullptr;
    }, p);
    pthread_attr_destroy(&attr);
    if (err) fatal("timeSetEvent: no thread");
    ret(c, t->id, 5);
}
W32(winmm, timeKillEvent) {
    std::lock_guard<std::mutex> l(g_timers_lock);
    auto it = g_timers.find(arg(c, 0));
    if (it == g_timers.end()) return ret(c, 97, 1);
    it->second->dead = true;
    ret(c, 0, 1);
}

// waveOutOpen(out, device, format, callback, instance, flags)
W32(winmm, waveOutOpen) {
    const uint32_t out = arg(c, 0), f = arg(c, 2), flags = arg(c, 5);
    const uint32_t tag = rd16(f), channels = rd16(f + 2), rate = rd(f + 4), bits = rd16(f + 14);
    trace("waveOutOpen(%u Hz, %u channels, %u bits, flags %x)", rate, channels, bits, flags);
    if (tag != 1 || (channels != 1 && channels != 2) || (bits != 8 && bits != 16) || rate < 4000 || rate > 200000)
        return ret(c, 32, 6);  // WAVERR_BADFORMAT
    if (flags & 1) return ret(c, 0, 6);  // WAVE_FORMAT_QUERY
    const uint32_t kind = flags & 0x70000;
    if (kind && kind != 0x50000) trace("waveOutOpen: callback kind %x is not called", kind);
    auto w = std::make_shared<WaveOut>();
    w->rate = rate, w->channels = channels, w->bits = bits, w->block = channels * bits / 8;
    w->callback = arg(c, 3), w->instance = arg(c, 4), w->flags = flags;
    w->handle = add_handle(w);
    start(w.get());
    if (out) wr(out, w->handle);
    ret(c, 0, 6);
}
W32(winmm, waveOutClose) {
    auto w = handle_as<WaveOut>(arg(c, 0));
    if (!w) return ret(c, MMSYSERR_INVALHANDLE, 1);
    {
        std::lock_guard<std::mutex> l(w->lock);
        if (!w->queue.empty()) return ret(c, 33, 1);  // WAVERR_STILLPLAYING
    }
    w->close();
    close_handle(arg(c, 0));
    ret(c, 0, 1);
}
W32(winmm, waveOutPrepareHeader) {
    wr(arg(c, 1) + kHdrFlags, (rd(arg(c, 1) + kHdrFlags) & ~WHDR_INQUEUE) | WHDR_PREPARED);
    ret(c, 0, 3);
}
W32(winmm, waveOutUnprepareHeader) {
    const uint32_t flags = rd(arg(c, 1) + kHdrFlags);
    if (flags & WHDR_INQUEUE) return ret(c, 33, 3);  // WAVERR_STILLPLAYING
    wr(arg(c, 1) + kHdrFlags, flags & ~WHDR_PREPARED);
    ret(c, 0, 3);
}
W32(winmm, waveOutWrite) {
    auto w = handle_as<WaveOut>(arg(c, 0));
    if (!w) return ret(c, MMSYSERR_INVALHANDLE, 3);
    const uint32_t h = arg(c, 1), flags = rd(h + kHdrFlags);
    if (!(flags & WHDR_PREPARED)) return ret(c, 34, 3);  // WAVERR_UNPREPARED
    if (flags & WHDR_INQUEUE) return ret(c, 33, 3);
    std::lock_guard<std::mutex> l(w->lock);
    wr(h + kHdrFlags, (flags & ~WHDR_DONE) | WHDR_INQUEUE);
    w->queue.push_back(h);
    ret(c, 0, 3);
}
W32(winmm, waveOutReset) {
    auto w = handle_as<WaveOut>(arg(c, 0));
    if (!w) return ret(c, MMSYSERR_INVALHANDLE, 1);
    w->reset();
    ret(c, 0, 1);
}
namespace {
void pause(Context& c, bool on) {
    auto w = handle_as<WaveOut>(arg(c, 0));
    if (!w) return ret(c, MMSYSERR_INVALHANDLE, 1);
    std::lock_guard<std::mutex> l(w->lock);
    w->paused = on;
    ret(c, 0, 1);
}
}  // namespace
W32(winmm, waveOutPause) { pause(c, true); }
W32(winmm, waveOutRestart) { pause(c, false); }
W32(winmm, waveOutSetVolume) {  // low word left, high word right
    auto w = handle_as<WaveOut>(arg(c, 0));
    if (!w) return ret(c, MMSYSERR_INVALHANDLE, 2);
    std::lock_guard<std::mutex> l(w->lock);
    w->left = (arg(c, 1) & 0xffff) / 65535.0f, w->right = (arg(c, 1) >> 16) / 65535.0f;
    ret(c, 0, 2);
}
W32(winmm, waveOutGetID) {
    wr(arg(c, 1), 0);
    ret(c, 0, 2);
}

// ---- no such devices ----
#define NO_DEVICE(name, result, nargs) \
    W32(winmm, name) { ret(c, result, nargs); }
NO_DEVICE(auxGetNumDevs, 0, 0)
NO_DEVICE(auxGetDevCapsA, MMSYSERR_BADDEVICEID, 3)
NO_DEVICE(auxGetVolume, MMSYSERR_BADDEVICEID, 2)
NO_DEVICE(auxSetVolume, MMSYSERR_BADDEVICEID, 2)
NO_DEVICE(mixerGetNumDevs, 0, 0)
NO_DEVICE(mixerOpen, MMSYSERR_BADDEVICEID, 5)
NO_DEVICE(mixerClose, MMSYSERR_INVALHANDLE, 1)
NO_DEVICE(mixerGetLineInfoA, MMSYSERR_NODRIVER, 3)
NO_DEVICE(mixerGetLineControlsA, MMSYSERR_NODRIVER, 3)
NO_DEVICE(mixerGetControlDetailsA, MMSYSERR_NODRIVER, 3)
NO_DEVICE(mixerSetControlDetails, MMSYSERR_NODRIVER, 3)
NO_DEVICE(midiOutOpen, MMSYSERR_BADDEVICEID, 5)
NO_DEVICE(midiOutClose, MMSYSERR_INVALHANDLE, 1)
NO_DEVICE(midiOutReset, MMSYSERR_INVALHANDLE, 1)
NO_DEVICE(midiOutShortMsg, MMSYSERR_INVALHANDLE, 2)
NO_DEVICE(midiOutLongMsg, MMSYSERR_INVALHANDLE, 3)
NO_DEVICE(midiOutPrepareHeader, MMSYSERR_INVALHANDLE, 3)
NO_DEVICE(midiOutUnprepareHeader, MMSYSERR_INVALHANDLE, 3)
NO_DEVICE(waveInOpen, MMSYSERR_BADDEVICEID, 6)
NO_DEVICE(waveInClose, MMSYSERR_INVALHANDLE, 1)
NO_DEVICE(waveInStart, MMSYSERR_INVALHANDLE, 1)
NO_DEVICE(waveInReset, MMSYSERR_INVALHANDLE, 1)
NO_DEVICE(waveInAddBuffer, MMSYSERR_INVALHANDLE, 3)
NO_DEVICE(waveInPrepareHeader, MMSYSERR_INVALHANDLE, 3)
NO_DEVICE(waveInUnprepareHeader, MMSYSERR_INVALHANDLE, 3)
NO_DEVICE(mciSendCommandA, 263, 4)  // MCIERR_INVALID_DEVICE_NAME
#undef NO_DEVICE

}  // namespace scimitar::imports

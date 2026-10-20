// Live audio output (M4.2, DECISIONS #57; ps2/iop/audio.h enable_live_output). Windows only:
// waveOut on the default device, winmm.dll loaded from System32 at run time (no import, nothing to
// ship). Installed by the runtime only without --deterministic, because it paces the run to the
// device (wall time). Elsewhere every function here is a no-op: the Linux binary is headless.
//
// kBuffers buffers of kBufferFrames 48 kHz stereo frames rotate through the device. emit() fills
// the current one; a full buffer is queued with waveOutWrite. When the next buffer is still
// queued (the device is that far behind), the emitting thread sleeps until the device returns
// it: at most kBuffers * kBufferFrames frames (~0.34 s) are ever ahead of the speaker.
#include "ps2/iop/audio.h"

#ifdef _WIN32
#include <cstring>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mmsystem.h>
#endif

namespace ps2::iop::audio {

#ifdef _WIN32
namespace {

constexpr u32 kBuffers = 8;
constexpr u32 kBufferFrames = 2048;
constexpr DWORD kStallMs = 2000;  // a device that returns nothing for this long is given up

using OpenFn = MMRESULT(WINAPI*)(LPHWAVEOUT, UINT, LPCWAVEFORMATEX, DWORD_PTR, DWORD_PTR, DWORD);
using HeaderFn = MMRESULT(WINAPI*)(HWAVEOUT, LPWAVEHDR, UINT);
using HandleFn = MMRESULT(WINAPI*)(HWAVEOUT);

struct Live {
    bool enabled = false;
    bool failed = false;  // open failed or the device stalled: no more live output this run
    HMODULE dll = nullptr;
    OpenFn open = nullptr;
    HeaderFn prepare = nullptr, unprepare = nullptr, write = nullptr;
    HandleFn reset = nullptr, close = nullptr;
    HWAVEOUT device = nullptr;
    WAVEHDR hdr[kBuffers] = {};
    s16 data[kBuffers][kBufferFrames * 2] = {};
    bool queued[kBuffers] = {};
    u32 current = 0;
    u32 fill = 0;  // frames in the current buffer
};
Live g_live;

template <typename F>
bool load(F& fn, const char* name) {
    const FARPROC p = GetProcAddress(g_live.dll, name);
    if (!p) return false;
    std::memcpy(&fn, &p, sizeof fn);
    return true;
}

bool open_device() {
    Live& l = g_live;
    l.dll = LoadLibraryExW(L"winmm.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!l.dll) return false;
    if (!load(l.open, "waveOutOpen") || !load(l.prepare, "waveOutPrepareHeader") ||
        !load(l.unprepare, "waveOutUnprepareHeader") || !load(l.write, "waveOutWrite") ||
        !load(l.reset, "waveOutReset") || !load(l.close, "waveOutClose"))
        return false;
    WAVEFORMATEX fmt = {};
    fmt.wFormatTag = WAVE_FORMAT_PCM;
    fmt.nChannels = 2;
    fmt.nSamplesPerSec = kOutRate;
    fmt.wBitsPerSample = 16;
    fmt.nBlockAlign = 4;
    fmt.nAvgBytesPerSec = kOutRate * 4;
    if (l.open(&l.device, WAVE_MAPPER, &fmt, 0, 0, CALLBACK_NULL) != MMSYSERR_NOERROR) {
        l.device = nullptr;
        return false;
    }
    for (u32 i = 0; i < kBuffers; ++i) {
        l.hdr[i].lpData = reinterpret_cast<LPSTR>(l.data[i]);
        l.hdr[i].dwBufferLength = kBufferFrames * 4;
    }
    return true;
}

/// Waits until buffer `i` is back from the device (or was never queued). False if it stalls.
bool reclaim(u32 i) {
    Live& l = g_live;
    if (!l.queued[i]) return true;
    const DWORD start = GetTickCount();
    while (!(l.hdr[i].dwFlags & WHDR_DONE)) {
        if (GetTickCount() - start > kStallMs) return false;
        Sleep(1);
    }
    l.unprepare(l.device, &l.hdr[i], sizeof(WAVEHDR));
    l.queued[i] = false;
    return true;
}

void submit() {
    Live& l = g_live;
    WAVEHDR& h = l.hdr[l.current];
    h.dwFlags = 0;
    h.dwBufferLength = l.fill * 4;
    if (l.prepare(l.device, &h, sizeof(WAVEHDR)) != MMSYSERR_NOERROR ||
        l.write(l.device, &h, sizeof(WAVEHDR)) != MMSYSERR_NOERROR) {
        l.failed = true;
        return;
    }
    l.queued[l.current] = true;
    l.current = (l.current + 1) % kBuffers;
    l.fill = 0;
}

}  // namespace

bool enable_live_output() {
    g_live.enabled = true;
    return true;
}

namespace detail {

void live_write(const Frame* frames, u32 n) {
    Live& l = g_live;
    if (!l.enabled || l.failed) return;
    if (!l.device && !open_device()) {
        l.failed = true;
        return;
    }
    for (u32 i = 0; i < n; ++i) {
        if (l.fill == 0 && !reclaim(l.current)) {
            l.failed = true;
            return;
        }
        l.data[l.current][2 * l.fill] = frames[i].l;
        l.data[l.current][2 * l.fill + 1] = frames[i].r;
        if (++l.fill == kBufferFrames) {
            submit();
            if (l.failed) return;
        }
    }
}

void live_close() {
    Live& l = g_live;
    if (!l.device) return;
    if (!l.failed && l.fill > 0) submit();
    // Let what is queued play out (bounded), then release the device.
    for (u32 i = 0; i < kBuffers && !l.failed; ++i)
        if (!reclaim(i)) break;
    l.reset(l.device);
    for (u32 i = 0; i < kBuffers; ++i)
        if (l.queued[i]) l.unprepare(l.device, &l.hdr[i], sizeof(WAVEHDR));
    l.close(l.device);
    l.device = nullptr;
}

}  // namespace detail

#else

bool enable_live_output() { return false; }

namespace detail {
void live_write(const Frame*, u32) {}
void live_close() {}
}  // namespace detail

#endif

}  // namespace ps2::iop::audio

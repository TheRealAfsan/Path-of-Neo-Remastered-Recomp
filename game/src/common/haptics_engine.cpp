// LOCAL (PON) agent/haptics: see haptics_engine.h. The DualSense paths follow the user's Shinobi port
// (ps2_dualsense*.cpp): USB = WASAPI shared mode, 4 float channels,
// the actuators on channels 3 and 4; Bluetooth = report 0x32 every 32 / 3000 s through our own HID handle (SDL keeps the
// pad and its input; it sends its own 0x31 reports for the light bar and the triggers).
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <initguid.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <functiondiscoverykeys_devpkey.h>
#include <setupapi.h>
#include <hidsdi.h>

#include "common/haptics_engine.h"
#include "common/haptics_reports.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "app/app.h"
#include "core/input.h"
#include "core/log.h"

#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "hid.lib")
#pragma comment(lib, "ole32.lib")

uint32_t pon_haptic_strength = 100;  // settings.toml haptic_strength (game_info.cpp), launcher Controls page

namespace hx {
namespace {

using Clock = std::chrono::steady_clock;
#ifdef PON_UWP  // UWP PORT: shortest pulse of a pad with spinning motors (Worker)
constexpr double kMotorMs = 150, kMotorHoldMs = 90;
#else
constexpr double kMotorMs = 0;
#endif
double Now() {
    static const auto t0 = Clock::now();
    return std::chrono::duration<double>(Clock::now() - t0).count();
}

bool Verbose() {
    static const bool on = [] {
        const char* v = std::getenv("PON_HAPTIC_LOG");
        if (v && *v) return v[0] != '0';
        return std::getenv("XBE_PERF") != nullptr;
    }();
    return on;
}

// a self test never opens the controller (NoRealPads in input.cpp keeps SDL off it already; this keeps the HID and the
// sound device off it too). PON_TEST_REALPAD=1 allows it, as in input.cpp.
bool DevicesAllowed() {
    static const bool ok = [] {
        const char* rp = std::getenv("PON_TEST_REALPAD");
        if (rp && rp[0] == '1') return true;
        if (app::Background()) return false;
        const char* np = std::getenv("PON_NO_REAL_PADS");
        if (np && np[0] == '1') return false;
        return !app::MakingPreviews();
    }();
    return ok;
}

struct Voice {
    Part p;
    double start;
    float gain;
    double phase = 0;
    uint32_t rng = 0x12345u;
    float lp = 0;
};

struct PortState {
    std::vector<Voice> voices;
    float rumble_low = 0, rumble_high = 0;  // the game's own rumble, 0..1 (HD path)
    double rumble_phase_low = 0, rumble_phase_high = 0;
    uint8_t rest_r2[11] = {0x05}, rest_l2[11] = {0x05}, kick_r2[11] = {0x05};
    double kick_until = 0;
    uint8_t sent_r2[11] = {}, sent_l2[11] = {};
    bool sent_valid = false;
    input::PadKind kind;
    std::atomic<int> output{int(Output::None)};
    uint16_t extra_sent[3] = {};
};

std::mutex g_mutex;
PortState g_ports[4];
std::atomic<bool> g_running{false};
std::atomic<bool> g_usb_active{false}, g_bt_active{false};
std::atomic<int> g_hd_port{-1};  // the port whose DualSense has the HD path open

// ---- the waveform ----
float VoiceSample(Voice& v, double t, double rate) {
    const double len = v.p.ms / 1000.0;
    if (t < 0.0 || t > len) return 0.0f;
    const double k = t / len;
    const double att = std::max(0.0005, v.p.attack_ms / 1000.0);
    double env = (t < att ? t / att : 1.0) * std::exp(-v.p.decay * k);
    env *= std::min(1.0, (len - t) / 0.003);  // no click at the end
    const double f = v.p.freq_end > 0.0f ? v.p.freq + (v.p.freq_end - v.p.freq) * k : v.p.freq;
    v.phase += 6.283185307179586 * f / rate;
    if (v.phase > 6.283185307179586) v.phase -= 6.283185307179586;
    float s = float(std::sin(v.phase));
    if (v.p.noise > 0.0f) {
        v.rng = v.rng * 1664525u + 1013904223u;
        const float white = float(int32_t(v.rng >> 8) - (1 << 23)) / float(1 << 23);
        const float a = float(1.0 - std::exp(-6.283185307179586 * 320.0 / rate));  // one pole at 320 Hz
        v.lp += a * (white - v.lp);
        s = s * (1.0f - v.p.noise) + std::clamp(v.lp * 2.5f, -1.0f, 1.0f) * v.p.noise;
    }
    return float(s * env) * v.gain;
}

// `frames` stereo frames (left, right) at `rate` starting at time t0. Caller holds g_mutex.
void RenderLocked(PortState& ps, double t0, double rate, unsigned frames, float* lr, size_t stride, size_t lch, size_t rch) {
    const float k = Strength();
    for (unsigned i = 0; i < frames; ++i) {
        const double t = t0 + i / rate;
        float l = 0, r = 0, busy = 0;
        for (Voice& v : ps.voices) {
            const float s = VoiceSample(v, t - v.start - v.p.delay_ms / 1000.0, rate);
            l += s * v.p.left;
            r += s * v.p.right;
            busy = std::max(busy, std::fabs(s));
        }
        // the game's own rumble as a low hum, ducked while a pattern plays
        if (ps.rumble_low > 0.0f || ps.rumble_high > 0.0f) {
            const float duck = busy > 0.15f ? 0.35f : 1.0f;
            ps.rumble_phase_low += 6.283185307179586 * 55.0 / rate;
            ps.rumble_phase_high += 6.283185307179586 * 170.0 / rate;
            const float lo = float(std::sin(ps.rumble_phase_low)) * ps.rumble_low * 0.55f * duck;
            const float hi = float(std::sin(ps.rumble_phase_high)) * ps.rumble_high * 0.35f * duck;
            l += lo + hi * 0.4f;
            r += lo * 0.6f + hi;
        }
        lr[i * stride + lch] += float(std::tanh(l * k));
        lr[i * stride + rch] += float(std::tanh(r * k));
    }
    if (ps.rumble_phase_low > 1e6) ps.rumble_phase_low = std::fmod(ps.rumble_phase_low, 6.283185307179586);
    if (ps.rumble_phase_high > 1e6) ps.rumble_phase_high = std::fmod(ps.rumble_phase_high, 6.283185307179586);
}

void DropFinishedLocked(PortState& ps, double t) {
    ps.voices.erase(std::remove_if(ps.voices.begin(), ps.voices.end(),
                                   [t](const Voice& v) { return t > v.start + (v.p.delay_ms + v.p.ms) / 1000.0 + 0.01; }),
                    ps.voices.end());
}

template <typename T> void Release(T*& p) {
    if (p) p->Release();
    p = nullptr;
}

// ---- USB: the controller's sound device, channels 3 and 4 ----
IMMDevice* FindControllerAudio(IMMDeviceEnumerator* e) {
    IMMDeviceCollection* list = nullptr;
    if (FAILED(e->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &list))) return nullptr;
    UINT count = 0;
    list->GetCount(&count);
    IMMDevice* found = nullptr;
    for (UINT i = 0; i < count && !found; ++i) {
        IMMDevice* d = nullptr;
        if (FAILED(list->Item(i, &d))) continue;
        IPropertyStore* props = nullptr;
        if (SUCCEEDED(d->OpenPropertyStore(STGM_READ, &props))) {
            PROPVARIANT name;
            PropVariantInit(&name);
            if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &name)) && name.vt == VT_LPWSTR) {
                std::wstring n = name.pwszVal;
                std::transform(n.begin(), n.end(), n.begin(), ::towlower);
                if (n.find(L"wireless controller") != std::wstring::npos || n.find(L"dualsense") != std::wstring::npos) found = d;
            }
            PropVariantClear(&name);
            props->Release();
        }
        if (found != d) d->Release();
    }
    list->Release();
    return found;
}

void UsbAudioThread() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IMMDeviceEnumerator* enumerator = nullptr;
    CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                     reinterpret_cast<void**>(&enumerator));
    double last_try = -10.0;
    bool told_channels = false;
    while (g_running.load(std::memory_order_acquire)) {
        const int port = g_hd_port.load();
        bool want = false;
        if (port >= 0) {
            std::lock_guard lock(g_mutex);
            const input::PadKind& k = g_ports[port].kind;
            want = k.real && k.family == 3 && !k.bluetooth;
        }
        if (!enumerator || !want || Now() - last_try < 3.0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            continue;
        }
        last_try = Now();
        IMMDevice* device = FindControllerAudio(enumerator);
        if (!device) continue;
        IAudioClient* client = nullptr;
        IAudioRenderClient* render = nullptr;
        WAVEFORMATEX* mix = nullptr;
        HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        bool ok = SUCCEEDED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&client))) &&
                  SUCCEEDED(client->GetMixFormat(&mix));
        WAVEFORMATEXTENSIBLE fmt{};
        if (ok) {
            fmt.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
            fmt.Format.nChannels = 4;
            fmt.Format.nSamplesPerSec = mix->nSamplesPerSec;
            fmt.Format.wBitsPerSample = 32;
            fmt.Format.nBlockAlign = 16;
            fmt.Format.nAvgBytesPerSec = fmt.Format.nSamplesPerSec * 16;
            fmt.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
            fmt.Samples.wValidBitsPerSample = 32;
            fmt.dwChannelMask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT | SPEAKER_BACK_LEFT | SPEAKER_BACK_RIGHT;
            fmt.SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
            if (mix->nChannels < 4 && !told_channels) {
                told_channels = true;
                LOGI("haptics: the controller's sound device has %u channels (HD haptics need 4: USB cable)", unsigned(mix->nChannels));
            }
            ok = mix->nChannels >= 4 &&
                 SUCCEEDED(client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                              AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                                                  AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                              100000 /* 10 ms */, 0, &fmt.Format, nullptr)) &&
                 SUCCEEDED(client->SetEventHandle(event)) &&
                 SUCCEEDED(client->GetService(__uuidof(IAudioRenderClient), reinterpret_cast<void**>(&render))) &&
                 SUCCEEDED(client->Start());
        }
        if (ok) {
            const double rate = double(fmt.Format.nSamplesPerSec);
            UINT32 buffer_frames = 0;
            client->GetBufferSize(&buffer_frames);
            LOGI("haptics: HD haptics on, USB (controller sound channels 3 and 4, %u Hz, %u frame buffer)",
                 unsigned(fmt.Format.nSamplesPerSec), unsigned(buffer_frames));
            g_usb_active.store(true);
            while (g_running.load(std::memory_order_acquire) && g_hd_port.load() == port) {
                if (WaitForSingleObject(event, 200) != WAIT_OBJECT_0) continue;
                UINT32 padding = 0;
                if (FAILED(client->GetCurrentPadding(&padding))) break;
                const UINT32 frames = buffer_frames - padding;
                if (!frames) continue;
                BYTE* out = nullptr;
                if (FAILED(render->GetBuffer(frames, &out))) break;
                float* s = reinterpret_cast<float*>(out);
                std::fill(s, s + frames * 4u, 0.0f);
                const double t0 = Now() + padding / rate;  // the first sample written now plays after what is queued
                {
                    std::lock_guard lock(g_mutex);
                    PortState& ps = g_ports[port];
                    DropFinishedLocked(ps, t0);
                    RenderLocked(ps, t0, rate, frames, s, 4, 2, 3);
                }
                render->ReleaseBuffer(frames, 0);
            }
            g_usb_active.store(false);
            client->Stop();
            LOGI("haptics: HD haptics off (USB)");
        }
        if (mix) CoTaskMemFree(mix);
        Release(render);
        Release(client);
        Release(device);
        CloseHandle(event);
    }
    Release(enumerator);
    CoUninitialize();
}

// ---- Bluetooth: our own HID handle, report 0x32 ----
struct Hid {
    HANDLE h = INVALID_HANDLE_VALUE;
    USHORT out_len = 0;
};
bool OpenBtPad(Hid& out) {
    GUID guid;
    HidD_GetHidGuid(&guid);
    HDEVINFO set = SetupDiGetClassDevsW(&guid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (set == INVALID_HANDLE_VALUE) return false;
    bool found = false;
    SP_DEVICE_INTERFACE_DATA iface{};
    iface.cbSize = sizeof(iface);
    for (DWORD i = 0; !found && SetupDiEnumDeviceInterfaces(set, nullptr, &guid, i, &iface); ++i) {
        DWORD need = 0;
        SetupDiGetDeviceInterfaceDetailW(set, &iface, nullptr, 0, &need, nullptr);
        std::vector<uint8_t> buf(need + sizeof(WCHAR));
        auto* detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(buf.data());
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (!SetupDiGetDeviceInterfaceDetailW(set, &iface, detail, need, nullptr, nullptr)) continue;
        HANDLE h = CreateFileW(detail->DevicePath, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                               FILE_FLAG_OVERLAPPED, nullptr);
        if (h == INVALID_HANDLE_VALUE) continue;
        HIDD_ATTRIBUTES a{};
        a.Size = sizeof(a);
        PHIDP_PREPARSED_DATA pp = nullptr;
        HIDP_CAPS caps{};
        const bool sony = HidD_GetAttributes(h, &a) && a.VendorID == 0x054C && (a.ProductID == 0x0CE6 || a.ProductID == 0x0DF2);
        if (sony && HidD_GetPreparsedData(h, &pp)) {
            HidP_GetCaps(pp, &caps);
            HidD_FreePreparsedData(pp);
            // the game controller collection; over Bluetooth its output reports are 78 bytes and more (USB: 48 / 64)
            if (caps.UsagePage == 0x01 && caps.Usage == 0x05 && caps.OutputReportByteLength >= 78) {
                out.h = h;
                out.out_len = caps.OutputReportByteLength;
                LOGI("haptics: %s over Bluetooth opened for HD haptics (output reports %u bytes)",
                     a.ProductID == 0x0DF2 ? "DualSense Edge" : "DualSense", unsigned(caps.OutputReportByteLength));
                found = true;
                continue;
            }
        }
        CloseHandle(h);
    }
    SetupDiDestroyDeviceInfoList(set);
    return found;
}
bool WriteHid(Hid& d, const uint8_t* report, size_t size) {
    std::vector<uint8_t> padded;
    if (d.out_len > size) {  // Windows wants the device's longest output report; the controller reads 0x32's 142
        padded.assign(d.out_len, 0);
        std::memcpy(padded.data(), report, size);
        report = padded.data();
        size = d.out_len;
    }
    OVERLAPPED ov{};
    ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    DWORD written = 0;
    BOOL ok = WriteFile(d.h, report, DWORD(size), &written, &ov);
    if (!ok && GetLastError() == ERROR_IO_PENDING) {
        if (WaitForSingleObject(ov.hEvent, 100) == WAIT_OBJECT_0) ok = GetOverlappedResult(d.h, &ov, &written, FALSE);
        else { CancelIo(d.h); ok = FALSE; }
    }
    CloseHandle(ov.hEvent);
    return ok != FALSE;
}

// ---- the worker: pad kinds, the Bluetooth stream, motors for other pads, trigger effects ----
void LogTrigger(int port, const char* what, const uint8_t* b, bool dry) {
    if (!Verbose()) return;
    char hex[64] = {};
    for (int i = 0; i < 11; i++) std::snprintf(hex + i * 3, 4, "%02X ", b[i]);
    LOGI("haptic: trigger port %d %s %s%s", port + 1, what, hex, dry ? "(dry run: not sent)" : "(sent)");
}

void Worker() {
    Hid bt;
    double next_bt = 0, last_kind = -10, last_bt_try = -10;
    uint8_t seq = 0, counter = 0;
    uint32_t bt_reports = 0, bt_fail = 0;
    while (g_running.load(std::memory_order_acquire)) {
        const double t = Now();
        if (t - last_kind > 0.5) {  // pads come and go
            last_kind = t;
            for (int p = 0; p < 4; p++) {
                const input::PadKind k = input::Kind(p);
                std::lock_guard lock(g_mutex);
                PortState& ps = g_ports[p];
                if (k.real != ps.kind.real || k.family != ps.kind.family || k.bluetooth != ps.kind.bluetooth || k.fake != ps.kind.fake)
                    ps.sent_valid = false;  // a new pad: send it the trigger effects again
                ps.kind = k;
            }
            int hd = -1;
            {
                std::lock_guard lock(g_mutex);
                for (int p = 0; p < 4 && hd < 0; p++)
                    if (g_ports[p].kind.real && g_ports[p].kind.family == 3 && DevicesAllowed()) hd = p;
            }
            if (hd != g_hd_port.load()) {
                if (bt.h != INVALID_HANDLE_VALUE) { CloseHandle(bt.h); bt.h = INVALID_HANDLE_VALUE; g_bt_active.store(false); }
                g_hd_port.store(hd);
            }
        }
        const int hd = g_hd_port.load();
        bool hd_bt = false;
        if (hd >= 0) {
            std::lock_guard lock(g_mutex);
            hd_bt = g_ports[hd].kind.bluetooth;
        }
        // Bluetooth stream
        if (hd >= 0 && hd_bt) {
            if (bt.h == INVALID_HANDLE_VALUE && t - last_bt_try > 3.0) {
                last_bt_try = t;
                if (OpenBtPad(bt)) { g_bt_active.store(true); next_bt = t; bt_fail = 0; }
            }
            if (bt.h != INVALID_HANDLE_VALUE) {
                const double period = hxr::kBtFrames / hxr::kBtRate;
                if (t - next_bt > 4 * period) next_bt = t;  // after a stall: no burst of old samples
                while (t >= next_bt) {
                    float lr[hxr::kBtFrames * 2] = {};
                    {
                        std::lock_guard lock(g_mutex);
                        PortState& ps = g_ports[hd];
                        DropFinishedLocked(ps, next_bt);
                        RenderLocked(ps, next_bt, hxr::kBtRate, hxr::kBtFrames, lr, 2, 0, 1);
                    }
                    uint8_t report[hxr::kBtHapticsSize];
                    hxr::BtHapticsReport(report, lr, seq, counter);
                    seq = uint8_t((seq + 1) & 15);
                    counter++;
                    if (!WriteHid(bt, report, sizeof report)) {
                        if (++bt_fail > 50) {
                            LOGI("haptics: Bluetooth haptics stream failed, back to rumble until the pad reconnects");
                            CloseHandle(bt.h);
                            bt.h = INVALID_HANDLE_VALUE;
                            g_bt_active.store(false);
                        }
                        break;
                    }
                    bt_fail = 0;
                    if (++bt_reports == 1) LOGI("haptics: HD haptics on, Bluetooth (report 0x32, 3 kHz)");
                    next_bt += period;
                }
            }
        }
        // outputs, motors and triggers per port
        for (int p = 0; p < 4; p++) {
            input::PadKind k;
            uint8_t r2[11], l2[11];
            bool send_trig = false;
            float low = 0, high = 0, trig = 0;
            Output o;
            {
                std::lock_guard lock(g_mutex);
                PortState& ps = g_ports[p];
                k = ps.kind;
                const bool hd_here = p == hd && ((k.bluetooth && g_bt_active.load()) || (!k.bluetooth && g_usb_active.load()));
                o = hd_here ? (k.bluetooth ? Output::Bluetooth : Output::UsbAudio)
                    : (k.fake ? Output::DryRun : k.real ? Output::Rumble : Output::None);
                ps.output.store(int(o));
                if (o == Output::DryRun || o == Output::Rumble) {
                    // envelope of the patterns: low parts on the big motor, the rest on the small one
                    for (const Voice& v : ps.voices) {
                        const double vt = t - v.start - v.p.delay_ms / 1000.0, len = v.p.ms / 1000.0;
#ifdef PON_UWP
                        // UWP PORT: spinning motors need about 50 ms to start, so the DualSense's 20..70 ms taps were hardly felt: a
                        // part runs at least kMotorMs, holds its level for kMotorHoldMs, then fades; at full strength
                        const double run = std::max(len, kMotorMs / 1000.0), hold = std::min(kMotorHoldMs / 1000.0, run * 0.6);
                        if (vt < 0 || vt > run) continue;
                        const double att = std::max(0.0005, v.p.attack_ms / 1000.0);
                        const double fade = vt < hold ? 1.0 : 1.0 - (vt - hold) / (run - hold);
                        const float e = v.gain * std::max(v.p.left, v.p.right) > 0.0f ? float((vt < att ? vt / att : 1.0) * fade) : 0.0f;
#else
                        if (vt < 0 || vt > len) continue;
                        const double att = std::max(0.0005, v.p.attack_ms / 1000.0);
                        const float e = float((vt < att ? vt / att : 1.0) * std::exp(-v.p.decay * vt / len)) * v.gain *
                                        std::max(v.p.left, v.p.right);
#endif
                        if (v.p.freq < 110.0f) low = std::max(low, e); else high = std::max(high, e);
                        trig = std::max(trig, e * v.p.trigger);
                    }
                    if (o == Output::DryRun) DropFinishedLocked(ps, k.family == 3 ? t : t - kMotorMs / 1000.0);
                }
                if (o == Output::Rumble) DropFinishedLocked(ps, t - kMotorMs / 1000.0);
                if (k.family == 3 && (k.real || k.fake)) {
                    const bool kick = t < ps.kick_until;
                    std::memcpy(r2, kick ? ps.kick_r2 : ps.rest_r2, 11);
                    std::memcpy(l2, ps.rest_l2, 11);
                    if (!ps.sent_valid || std::memcmp(r2, ps.sent_r2, 11) || std::memcmp(l2, ps.sent_l2, 11)) {
                        send_trig = true;
                        std::memcpy(ps.sent_r2, r2, 11);
                        std::memcpy(ps.sent_l2, l2, 11);
                        ps.sent_valid = true;
                    }
                }
            }
            if (send_trig) {
                if (k.real) {
                    uint8_t s[47];
                    hxr::EffectsTriggers(s, r2, l2);
                    const bool ok = input::SendPadEffect(p, s, sizeof s);
                    LogTrigger(p, "R2", r2, false);
                    if (!ok && Verbose()) LOGI("haptic: trigger effect refused by the pad on port %d", p + 1);
                } else {
                    LogTrigger(p, "R2", r2, true);
                }
            }
            if (o == Output::Rumble || (o == Output::DryRun && k.family != 3)) {
                const float s = Strength();
                const uint16_t lo = uint16_t(std::clamp(low * s, 0.0f, 1.0f) * 65535.0f);
                const uint16_t hi = uint16_t(std::clamp(high * s, 0.0f, 1.0f) * 65535.0f);
                const uint16_t tr = uint16_t(std::clamp(trig * s, 0.0f, 1.0f) * 65535.0f);
                PortState& ps = g_ports[p];
                auto q = [](uint16_t v) { return uint16_t(v >> 11); };  // only real changes go out
                const bool off = !lo && !hi && !tr && (ps.extra_sent[0] | ps.extra_sent[1] | ps.extra_sent[2]);  // UWP PORT: the last faint step to 0 goes out too
                if (off || q(lo) != q(ps.extra_sent[0]) || q(hi) != q(ps.extra_sent[1]) || q(tr) != q(ps.extra_sent[2])) {
                    ps.extra_sent[0] = lo; ps.extra_sent[1] = hi; ps.extra_sent[2] = tr;
                    input::SetExtraRumble(p, lo, hi, 0, tr);
                }
            } else if (g_ports[p].extra_sent[0] | g_ports[p].extra_sent[1] | g_ports[p].extra_sent[2]) {
                // the HD path took over (or the pad left): no motor value of ours may stay behind (SDL's rumble would also
                // switch the DualSense's audio haptics off)
                PortState& ps = g_ports[p];
                ps.extra_sent[0] = ps.extra_sent[1] = ps.extra_sent[2] = 0;
                input::SetExtraRumble(p, 0, 0, 0, 0);
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (bt.h != INVALID_HANDLE_VALUE) {
        float silent[hxr::kBtFrames * 2] = {};
        uint8_t report[hxr::kBtHapticsSize];
        hxr::BtHapticsReport(report, silent, seq, counter);
        WriteHid(bt, report, sizeof report);
        CloseHandle(bt.h);
    }
}

std::thread g_worker, g_usb;
struct Stopper {
    ~Stopper() {
        if (g_running.exchange(false)) {
            if (g_worker.joinable()) g_worker.join();
            if (g_usb.joinable()) g_usb.join();
        }
    }
} g_stopper;

}  // namespace

const char* OutputName(Output o) {
    switch (o) {
        case Output::DryRun: return "dry run (simulated pad)";
        case Output::UsbAudio: return "DualSense HD haptics (USB)";
        case Output::Bluetooth: return "DualSense HD haptics (Bluetooth)";
        case Output::Rumble: return "rumble motors";
        default: return "no controller";
    }
}

void Start() {
    static std::once_flag once;
    std::call_once(once, [] {
        g_running.store(true);
        g_worker = std::thread(Worker);
        g_usb = std::thread(UsbAudioThread);
        LOGI("haptics: engine started (strength %u%%, devices %s)", pon_haptic_strength,
             DevicesAllowed() ? "allowed" : "never opened (self test)");
    });
}

Output OutputOf(int port) {
    if (port < 0 || port >= 4) return Output::None;
    return Output(g_ports[port].output.load());
}

bool AdaptiveTriggers(int port) {
    if (port < 0 || port >= 4 || Strength() <= 0.0f) return false;
    std::lock_guard lock(g_mutex);
    const input::PadKind& k = g_ports[port].kind;
    return k.family == 3 && (k.real || k.fake);
}

float Strength() { return std::min<uint32_t>(pon_haptic_strength, 150) / 100.0f; }

int ScaledTrigger(int strength) {
    const float k = Strength();
    if (k <= 0.0f) return 0;
    return std::clamp(int(std::lround(strength * std::min(k, 1.0f) + (k > 1.0f ? (k - 1.0f) * 4.0f : 0.0f))), 1, 8);
}

void Play(int port, const Part* parts, int count, float gain) {
    if (port < 0 || port >= 4 || count <= 0 || Strength() <= 0.0f) return;
    Start();
    const double t = Now();
    std::lock_guard lock(g_mutex);
    PortState& ps = g_ports[port];
    if (ps.voices.size() > 48) ps.voices.erase(ps.voices.begin(), ps.voices.begin() + 16);  // a storm of hits: oldest go
    for (int i = 0; i < count; i++) {
        Voice v{parts[i], t, gain};
        v.rng = 0x9E3779B9u * uint32_t(i + 1) + uint32_t(ps.voices.size());
        ps.voices.push_back(v);
    }
}

void SetTriggers(int port, const uint8_t r2[11], const uint8_t l2[11], const char* why) {
    if (port < 0 || port >= 4) return;
    Start();
    std::lock_guard lock(g_mutex);
    PortState& ps = g_ports[port];
    if (!std::memcmp(ps.rest_r2, r2, 11) && !std::memcmp(ps.rest_l2, l2, 11)) return;
    std::memcpy(ps.rest_r2, r2, 11);
    std::memcpy(ps.rest_l2, l2, 11);
    if (Verbose()) LOGI("haptic: triggers port %d rest -> %s", port + 1, why ? why : "");
}

void KickR2(int port, const uint8_t r2[11], float ms) {
    if (port < 0 || port >= 4) return;
    std::lock_guard lock(g_mutex);
    PortState& ps = g_ports[port];
    std::memcpy(ps.kick_r2, r2, 11);
    ps.kick_until = Now() + ms / 1000.0;
}

void GameRumble(int port, uint16_t& left, uint16_t& right) {
    if (port < 0 || port >= 4) return;
    Start();
    const Output o = OutputOf(port);
    const bool hd = o == Output::UsbAudio || o == Output::Bluetooth;
    bool dry_ds = false;
    {
        std::lock_guard lock(g_mutex);
        PortState& ps = g_ports[port];
        dry_ds = o == Output::DryRun && ps.kind.family == 3;
        const float lo = hd || dry_ds ? left / 65535.0f : 0.0f, hi = hd || dry_ds ? right / 65535.0f : 0.0f;
        if (Verbose() && (std::fabs(lo - ps.rumble_low) > 0.01f || std::fabs(hi - ps.rumble_high) > 0.01f))
            LOGI("haptic: game rumble port %d left %u right %u -> %s", port + 1, unsigned(left), unsigned(right),
                 hd ? "HD hum (SDL gets 0)" : dry_ds ? "HD hum (dry run, SDL gets 0)" : "motors");
        ps.rumble_low = lo;
        ps.rumble_high = hi;
    }
    if (hd || dry_ds) left = right = 0;
}

Stats Measure(const Part* parts, int count, float gain) {
    Stats st{};
    const double rate = hxr::kBtRate;
    float end = 0;
    for (int i = 0; i < count; i++) end = std::max(end, parts[i].delay_ms + parts[i].ms);
    const unsigned frames = unsigned(end / 1000.0 * rate) + 1;
    std::vector<Voice> vs;
    for (int i = 0; i < count; i++) vs.push_back(Voice{parts[i], 0.0, gain});
    const float k = Strength();
    for (unsigned f = 0; f < frames; f++) {
        const double t = f / rate;
        float l = 0, r = 0;
        for (Voice& v : vs) {
            const float s = VoiceSample(v, t - v.p.delay_ms / 1000.0, rate);
            l += s * v.p.left;
            r += s * v.p.right;
        }
        l = float(std::tanh(l * k));
        r = float(std::tanh(r * k));
        st.peak_left = std::max(st.peak_left, std::fabs(l));
        st.peak_right = std::max(st.peak_right, std::fabs(r));
        st.energy += (l * l + r * r) / float(rate);
    }
    st.ms = end;
    return st;
}

}  // namespace hx

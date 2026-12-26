// Real laptop screen, pinned in space inside VITURE glasses.
// One GPU copy + one quad per refresh. No virtual display, no 3D scene.
#include "app.h"

#include <avrt.h>
#include <magnification.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <setupapi.h>
#include <share.h>
#include <wrl/client.h>

#include <algorithm>
#include <condition_variable>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;

// ---------------------------------------------------------------- utilities

static FILE* g_log = nullptr;
static void Log(const char* fmt, ...) {
    char buf[1024];
    va_list a;
    va_start(a, fmt);
    vsnprintf(buf, sizeof buf, fmt, a);
    va_end(a);
    printf("%s\n", buf);
    fflush(stdout);
    if (g_log) { fprintf(g_log, "%s\n", buf); fflush(g_log); }
}

static double g_qpcToSec = 0;
static double QpcSec(LONGLONG q) { return (double)q * g_qpcToSec; }
static double Now() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return QpcSec(t.QuadPart); }

struct PreciseTimer {
    HANDLE h = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    ~PreciseTimer() { if (h) CloseHandle(h); }
    void Sleep(double sec) {
        if (sec <= 0) return;
        LARGE_INTEGER due;
        due.QuadPart = -(LONGLONG)(sec * 1e7);
        if (h && SetWaitableTimer(h, &due, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(h, 100);
        else ::Sleep((DWORD)(sec * 1000));
    }
};

// --------------------------------------------------------------------- math
// OpenGL axes, same as the SDK: +X right, +Y up, -Z forward.

struct V3 { double x = 0, y = 0, z = 0; };
static V3 Add(const V3& a, const V3& b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
static V3 Sub(const V3& a, const V3& b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
static V3 Scale(const V3& a, double k) { return {a.x * k, a.y * k, a.z * k}; }
static double Len(const V3& a) { return std::sqrt(a.x * a.x + a.y * a.y + a.z * a.z); }
struct Quat { double w = 1, x = 0, y = 0, z = 0; };

static Quat Mul(const Quat& a, const Quat& b) {
    return {a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z,
            a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
            a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w};
}
static Quat Conj(const Quat& q) { return {q.w, -q.x, -q.y, -q.z}; }
static V3 Rotate(const Quat& q, const V3& v) {
    Quat r = Mul(Mul(q, {0, v.x, v.y, v.z}), Conj(q));
    return {r.x, r.y, r.z};
}
static bool Normalize(Quat& q) {
    double n = std::sqrt(q.w * q.w + q.x * q.x + q.y * q.y + q.z * q.z);
    if (!(n > 0.5 && n < 2.0)) return false;  // also rejects NaN
    q = {q.w / n, q.x / n, q.y / n, q.z / n};
    return true;
}
static Quat FromRotVec(const V3& r) {
    double a = std::sqrt(r.x * r.x + r.y * r.y + r.z * r.z);
    if (a < 1e-9) return {};
    double s = std::sin(a / 2) / a;
    return {std::cos(a / 2), r.x * s, r.y * s, r.z * s};
}
static V3 ToRotVec(Quat q) {
    if (q.w < 0) q = {-q.w, -q.x, -q.y, -q.z};
    double s = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z);
    if (s < 1e-9) return {0, 0, 0};
    double k = 2 * std::atan2(s, q.w) / s;
    return {q.x * k, q.y * k, q.z * k};
}
// Heading and pitch of the gaze, without roll, so the screen stays level.
// Where a new screen faces. By itself it is level with the room. When the user recenters it is straight for
// their eyes, tilt included: the glasses may sit a little crooked, or the user may be lying down.
static Quat LevelGaze(const Quat& q);
static Quat ScreenFacing(const Quat& head, bool byUser) { return byUser ? head : LevelGaze(head); }
static Quat LevelGaze(const Quat& q) {
    V3 f = Rotate(q, {0, 0, -1});
    double yaw = std::atan2(-f.x, -f.z);
    double pitch = std::asin(std::clamp(f.y, -1.0, 1.0));
    return Mul(FromRotVec({0, yaw, 0}), FromRotVec({pitch, 0, 0}));
}

// ------------------------------------------------------------- head tracking

struct Pose { Quat q; V3 p; };  // orientation; position in metres

struct HeadState {
    static constexpr double Ahead = 0.016;  // the glasses' own prediction is asked for this far ahead
    std::mutex m;
    Pose now, ahead;
    double t = 0;
    V3 lastRaw, fix;
    uint64_t count = 0;
    std::atomic<bool> stable{false};
    std::atomic<unsigned> jumps{0};

    void Reset() {
        std::lock_guard<std::mutex> l(m);
        count = 0;
        fix = {};
        stable = false;
    }
    // Head position can only move, never teleport. When the cameras lose or re-find their place,
    // the jump is absorbed, so the screen stays where it was.
    void Push(const Pose& cur, const Pose& next, double time, bool ok) {
        std::lock_guard<std::mutex> l(m);
        if (count) {
            V3 step = Sub(cur.p, lastRaw);
            bool jump = Len(step) > 0.05 + 3 * std::min(0.03, time - t);
            if (jump) jumps++;
            if (jump || !ok) fix = Sub(fix, step);
        }
        lastRaw = cur.p;
        now = {cur.q, Add(cur.p, fix)};
        ahead = {next.q, Add(ok ? next.p : cur.p, fix)};
        t = time;
        count++;
        stable = ok;
    }
    // Pose at displayTime. The glasses' prediction is stretched to the exact moment.
    bool Predict(double displayTime, bool predict, Pose& out, double& sampleTime) {
        std::lock_guard<std::mutex> l(m);
        if (!count) return false;
        out = now;
        sampleTime = t;
        if (!predict) return true;
        double k = std::clamp(displayTime - t, 0.0, 0.03) / Ahead;
        out.q = Mul(FromRotVec(Scale(ToRotVec(Mul(ahead.q, Conj(now.q))), k)), now.q);
        out.p = Add(now.p, Scale(Sub(ahead.p, now.p), k));
        return true;
    }
};
static HeadState g_head;

// Raw head motion of the last minute, saved on exit to tune the prediction.
struct MotionRow { double t; float cur[7], ahead[7]; int status; };
static std::vector<MotionRow> g_motion;
static size_t g_motionCount = 0;
static std::atomic<bool> g_run{true};
static Shared g_local;
Shared* g_sh = &g_local;

// Sleeps, but wakes up soon after the screen is switched off.
static void Nap(double sec) {
    for (double end = Now() + sec; g_run && Now() < end;) Sleep(50);
}

// VITURE SDK, loaded at run time so the program builds and starts without it.
struct Viture {
    using H = void*;
    HMODULE dll = nullptr;
    H h = nullptr;
    std::thread poll;
    bool tracking = false, other = false;  // other: VITURE glasses, but not Luma Ultra

    int (*isValid)(int) = nullptr;
    H (*create)(int) = nullptr;
    int (*deviceType)(H) = nullptr;
    int (*setDof)(H, int) = nullptr;
    int (*init)(H, const char*, const char*) = nullptr;
    int (*start)(H) = nullptr;
    int (*stop)(H) = nullptr;
    int (*shutdown)(H) = nullptr;
    void (*destroy)(H) = nullptr;
    int (*getPose)(H, float*, double, int*) = nullptr;
    int (*getMode)(H) = nullptr;
    int (*setMode)(H, int) = nullptr;
    int (*getDuty)(H) = nullptr;
    int (*setDuty)(H, int) = nullptr;
    int oldDuty = -1;
    bool sharp = false;

    static std::vector<int> FindPids() {
        std::vector<int> pids;
        HDEVINFO set = SetupDiGetClassDevsW(nullptr, L"USB", nullptr, DIGCF_PRESENT | DIGCF_ALLCLASSES);
        if (set == INVALID_HANDLE_VALUE) return pids;
        SP_DEVINFO_DATA d{sizeof d};
        for (DWORD i = 0; SetupDiEnumDeviceInfo(set, i, &d); i++) {
            wchar_t id[512] = {};
            if (!SetupDiGetDeviceInstanceIdW(set, &d, id, 511, nullptr)) continue;
            unsigned pid = 0;
            const wchar_t* p = wcsstr(id, L"VID_35CA&PID_");
            if (p && swscanf_s(p + 13, L"%4x", &pid) == 1 && std::find(pids.begin(), pids.end(), (int)pid) == pids.end())
                pids.push_back((int)pid);
        }
        SetupDiDestroyDeviceInfoList(set);
        return pids;
    }

    template <class F> bool Load(F& f, const char* name) {
        f = (F)(void*)GetProcAddress(dll, name);
        if (!f) Log("SDK: function %s is missing", name);
        return f != nullptr;
    }

    static std::wstring FindDll(const std::wstring& dir, int depth) {
        for (const wchar_t* n : {L"glasses.dll", L"libglasses.dll"}) {
            std::wstring p = dir + L"\\" + n;
            if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) return p;
        }
        if (depth == 0) return {};
        WIN32_FIND_DATAW fd;
        HANDLE f = FindFirstFileW((dir + L"\\*").c_str(), &fd);
        if (f == INVALID_HANDLE_VALUE) return {};
        std::wstring r;
        do {
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && fd.cFileName[0] != L'.')
                r = FindDll(dir + L"\\" + fd.cFileName, depth - 1);
        } while (r.empty() && FindNextFileW(f, &fd));
        FindClose(f);
        return r;
    }

    bool Open(const std::wstring& sdkDir, bool sixDof) {
        auto pids = FindPids();
        if (pids.empty()) { Log("Glasses: not found on USB"); return false; }
        std::wstring path = FindDll(sdkDir, 5);
        if (path.empty()) { Log("SDK: glasses.dll not found in the sdk folder"); return false; }
        dll = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!dll) { Log("SDK: cannot load %ls (error %lu)", path.c_str(), GetLastError()); return false; }
        bool ok = Load(isValid, "xr_device_provider_is_product_id_valid");
        ok &= Load(create, "xr_device_provider_create");
        ok &= Load(deviceType, "xr_device_provider_get_device_type");
        ok &= Load(setDof, "xr_device_provider_set_dof_type_carina");
        ok &= Load(init, "xr_device_provider_initialize");
        ok &= Load(start, "xr_device_provider_start");
        ok &= Load(stop, "xr_device_provider_stop");
        ok &= Load(shutdown, "xr_device_provider_shutdown");
        ok &= Load(destroy, "xr_device_provider_destroy");
        ok &= Load(getPose, "xr_device_provider_get_gl_pose_carina");
        ok &= Load(getMode, "xr_device_provider_get_display_mode");
        ok &= Load(setMode, "xr_device_provider_set_display_mode");
        ok &= Load(getDuty, "xr_device_provider_get_duty_cycle");
        ok &= Load(setDuty, "xr_device_provider_set_duty_cycle");
        if (!ok) return false;

        int pid = 0;
        for (int p : pids) if (isValid(p)) { pid = p; break; }
        if (!pid) { Log("SDK: does not know these glasses"); return false; }
        h = create(pid);
        if (!h) { Log("SDK: create failed for PID %04X", pid); return false; }
        if (deviceType(h) != 2) {
            Log("SDK: PID %04X is not a Luma Ultra; only Luma Ultra is supported here", pid);
            other = true;
            destroy(h); h = nullptr;
            return false;
        }
        int rc = setDof(h, sixDof ? 1 : 0);
        if (rc == 0) rc = init(h, nullptr, nullptr);
        if (rc != 0) {
            Log("SDK: initialize failed (%d). Is SpaceWalker running?", rc);
            destroy(h); h = nullptr;
            return false;
        }
        rc = start(h);
        if (rc != 0) {
            Log("SDK: start failed (%d)", rc);
            shutdown(h); destroy(h); h = nullptr;
            return false;
        }
        Log("Glasses: PID %04X, %s tracking started", pid, sixDof ? "6DoF" : "3DoF");
        tracking = true;
        return true;
    }

    // Asks the glasses for 1920x1200 at 120 Hz. True if the mode was changed.
    bool Set120() {
        const int k1200p120 = 0x44;
        int mode = getMode(h);
        if (mode == k1200p120) return false;
        int rc = setMode(h, k1200p120);
        Log("Glasses: display mode 0x%02X -> 0x%02X (%s)", mode, k1200p120, rc == 0 ? "ok" : "refused");
        return rc == 0;
    }

    // Pixels lit for a shorter part of each refresh: less smear when the head turns, dimmer picture.
    void SetSharp(bool on) {
        if (!tracking) return;
        if (oldDuty < 0) oldDuty = getDuty(h);
        int want = on ? 42 : 98, rc = setDuty(h, want);
        if (rc == 0) sharp = on;
        Log("Blur reduction %s: duty cycle %d%% (%s)", on ? "on" : "off", want, rc == 0 ? "ok" : "refused");
    }

    void StartPolling() {
        g_motion.resize(60000);
        poll = std::thread([this] {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
            PreciseTimer timer;
            while (g_run) {
                float p[7], a[7];
                int status = 1;
                double t = Now();
                if (getPose(h, p, 0.0, &status) == 0) {
                    if (getPose(h, a, HeadState::Ahead, nullptr) != 0) memcpy(a, p, sizeof a);
                    Pose cur{{p[3], p[4], p[5], p[6]}, {p[0], p[1], p[2]}}, next{{a[3], a[4], a[5], a[6]}, {a[0], a[1], a[2]}};
                    if (Normalize(cur.q) && Normalize(next.q) && std::isfinite(Len(cur.p)) && std::isfinite(Len(next.p))) {
                        g_head.Push(cur, next, t, status == 0);
                        MotionRow& row = g_motion[g_motionCount++ % g_motion.size()];
                        row.t = t;
                        row.status = status;
                        memcpy(row.cur, p, sizeof p);
                        memcpy(row.ahead, a, sizeof a);
                    }
                }
                timer.Sleep(0.001);
            }
        });
    }

    void Close() {
        if (poll.joinable()) poll.join();
        if (h && oldDuty > 0) setDuty(h, oldDuty);
        if (!h) return;
        Log("Glasses: letting go");  // each step is logged: this is where the library may hang
        stop(h);
        Log("Glasses: stopped");
        shutdown(h);
        Log("Glasses: shut down");
        destroy(h);
        Log("Glasses: released");
        h = nullptr;
    }
};

// ----------------------------------------------------------------- displays

struct Display {
    std::wstring gdi, name, path;
    bool IsGlasses() const {
        std::wstring n = name;
        for (auto& c : n) c = (wchar_t)towupper(c);
        return n.find(L"VITURE") != std::wstring::npos || path.find(L"#VIT") != std::wstring::npos;
    }
};

static std::vector<Display> ListDisplays() {
    std::vector<Display> out;
    UINT32 np = 0, nm = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &np, &nm)) return out;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(np);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(nm);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &np, paths.data(), &nm, modes.data(), nullptr)) return out;
    for (UINT32 i = 0; i < np; i++) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME s{};
        s.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof s, paths[i].sourceInfo.adapterId, paths[i].sourceInfo.id};
        DISPLAYCONFIG_TARGET_DEVICE_NAME t{};
        t.header = {DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME, sizeof t, paths[i].targetInfo.adapterId, paths[i].targetInfo.id};
        if (DisplayConfigGetDeviceInfo(&s.header) || DisplayConfigGetDeviceInfo(&t.header)) continue;
        out.push_back({s.viewGdiDeviceName, t.monitorFriendlyDeviceName, t.monitorDevicePath});
    }
    return out;
}

static DEVMODEW CurrentMode(const std::wstring& gdi) {
    DEVMODEW m{};
    m.dmSize = sizeof m;
    EnumDisplaySettingsW(gdi.c_str(), ENUM_CURRENT_SETTINGS, &m);
    return m;
}

// Temporary mode change: Windows itself restores the old mode when we exit.
// Picks hz if the screen has it. Otherwise the laptop goes above it (some panels only offer 60 and 144), the glasses below.
static void SetHz(const std::wstring& gdi, DWORD w, DWORD h, DWORD hz, bool above) {
    DEVMODEW cur = CurrentMode(gdi), best{};
    best.dmSize = sizeof best;
    DEVMODEW m{};
    m.dmSize = sizeof m;
    bool found = false;
    for (DWORD i = 0; EnumDisplaySettingsW(gdi.c_str(), i, &m); i++)
        if (m.dmPelsWidth == w && m.dmPelsHeight == h && (above || m.dmDisplayFrequency <= hz)) {
            auto rank = [&](DWORD f) { return f == hz ? 100000 : f > hz ? 50000 - (int)f : (int)f; };
            if (!found || rank(m.dmDisplayFrequency) > rank(best.dmDisplayFrequency)) { best = m; found = true; }
        }
    if (!found) { Log("%ls: no %lux%lu mode", gdi.c_str(), w, h); return; }
    if (cur.dmPelsWidth == w && cur.dmPelsHeight == h && cur.dmDisplayFrequency == best.dmDisplayFrequency) return;
    best.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY;
    LONG r = ChangeDisplaySettingsExW(gdi.c_str(), &best, nullptr, CDS_FULLSCREEN, nullptr);
    Log("%ls: %lux%lu @ %lu -> %lux%lu @ %lu Hz (%s)", gdi.c_str(), cur.dmPelsWidth, cur.dmPelsHeight,
        cur.dmDisplayFrequency, w, h, best.dmDisplayFrequency, r == DISP_CHANGE_SUCCESSFUL ? "ok" : "refused");
}

static bool FindOutput(IDXGIFactory1* f, const std::wstring& gdi, ComPtr<IDXGIAdapter1>& ad, ComPtr<IDXGIOutput5>& out) {
    ComPtr<IDXGIAdapter1> a;
    for (UINT i = 0; f->EnumAdapters1(i, a.ReleaseAndGetAddressOf()) == S_OK; i++) {
        ComPtr<IDXGIOutput> o;
        for (UINT j = 0; a->EnumOutputs(j, o.ReleaseAndGetAddressOf()) == S_OK; j++) {
            DXGI_OUTPUT_DESC d;
            o->GetDesc(&d);
            if (gdi == d.DeviceName && SUCCEEDED(o.As(&out))) { ad = a; return true; }
        }
    }
    return false;
}

// ---------------------------------------------------------------- rendering

static const char kShader[] = R"(
cbuffer C : register(b0) { float4 p[4]; };
Texture2D t : register(t0);
SamplerState s : register(s0);
struct V { float4 pos : SV_Position; float2 uv : TEXCOORD; };
V vs(uint i : SV_VertexID) { V o; o.pos = p[i]; o.uv = float2(i & 1, i >> 1); return o; }
float4 ps(V v) : SV_Target { return t.Sample(s, v.uv); }
)";

struct Clip { float x, y, z, w; };

struct View { double W, H, f; };  // output size and focal length in pixels

static View MakeView(double w, double h, double diagFovDeg) {
    return {w, h, std::sqrt(w * w + h * h) / 2 / std::tan(diagFovDeg * 3.14159265358979 / 360)};
}

// Point on the screen plane (1 unit in front of the anchor) to clip space.
// shift: where the anchor is relative to the head, in head axes, in screen distances.
static Clip Project(const View& v, const Quat& headToScreen, double x, double y, const V3& shift = {}) {
    V3 p = Add(Rotate(headToScreen, {x, y, -1}), shift);
    double w = -p.z;
    return {(float)(2 * v.f / v.W * p.x), (float)(2 * v.f / v.H * p.y), (float)(0.5 * w), (float)w};
}

// Newest laptop image as a texture on the GPU that draws for the glasses.
// Same GPU: one GPU copy inside the render loop.
// Different GPUs: a separate thread carries the image over, so head motion never waits for it.
struct Capture {
    ComPtr<IDXGIOutput5> output;
    ComPtr<ID3D11Device> capDev, upDev;  // GPU of the laptop screen; second device on the drawing GPU
    ComPtr<ID3D11DeviceContext> capCtx, upCtx;
    ComPtr<IDXGIOutputDuplication> dup;
    ID3D11Device* drawDev = nullptr;
    bool cross = false;
    std::thread worker;
    double retryAt = 0;
    HRESULT lastError = S_OK;
    std::atomic<unsigned> newFrames{0}, skipped{0};
    std::atomic<int> transferUs{0};

    // Same GPU
    ComPtr<ID3D11Texture2D> tex;
    // Different GPUs
    static constexpr int Slots = 4;
    ComPtr<ID3D11Texture2D> staging, up[Slots];
    ComPtr<ID3D11Query> done;
    ComPtr<ID3D11ShaderResourceView> slotSrv[Slots];
    int ready = -1, inUse = -1, prevUse = -1;

    // What to draw
    ComPtr<ID3D11ShaderResourceView> srv, curColor, curInvert;
    UINT w = 0, h = 0, texW = 0, texH = 0;
    bool curVisible = false;
    POINT curPos{};
    UINT curW = 0, curH = 0;

    // Written by the capturing side, guarded by m
    std::mutex m;
    struct Cursor {
        bool visible = false;
        POINT pos{};
        UINT w = 0, h = 0;
        std::vector<uint32_t> color, inv;
        unsigned version = 0;
    } cur;
    unsigned drawnCursor = 0;

    std::atomic<bool> run{true};
    bool ownCursor = false;  // the system cursor is hidden, so capture does not report it
    HCURSOR lastCursor = nullptr;
    POINT hot{};

    ~Capture() {
        run = false;
        if (worker.joinable()) worker.join();
    }

    bool Start(ID3D11Device* draw, IDXGIAdapter* drawAd, IDXGIAdapter* capAd, bool different) {
        drawDev = draw;
        cross = different;
        if (!cross) {
            capDev = draw;
            draw->GetImmediateContext(&capCtx);
            return true;
        }
        D3D_FEATURE_LEVEL lv = D3D_FEATURE_LEVEL_11_0;
        HRESULT a = D3D11CreateDevice(capAd, D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, &lv, 1, D3D11_SDK_VERSION, &capDev, nullptr, &capCtx);
        HRESULT b = D3D11CreateDevice(drawAd, D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, &lv, 1, D3D11_SDK_VERSION, &upDev, nullptr, &upCtx);
        if (FAILED(a) || FAILED(b)) { Log("Capture: devices failed 0x%08X 0x%08X", (unsigned)a, (unsigned)b); return false; }
        D3D11_QUERY_DESC qd{D3D11_QUERY_EVENT, 0};
        upDev->CreateQuery(&qd, &done);
        worker = std::thread([this] {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
            while (g_run && run) if (!Grab(100)) Sleep(20);
        });
        return true;
    }

    void Open() {
        if (dup || Now() < retryAt) return;
        retryAt = Now() + 0.25;
        DXGI_FORMAT fmt = DXGI_FORMAT_B8G8R8A8_UNORM;
        HRESULT hr = output->DuplicateOutput1(capDev.Get(), 0, 1, &fmt, &dup);
        if (FAILED(hr)) {
            if (hr != lastError) Log("Capture: DuplicateOutput failed 0x%08X, retrying", (unsigned)hr);
            lastError = hr;
            return;
        }
        lastError = S_OK;
        DXGI_OUTDUPL_DESC d;
        dup->GetDesc(&d);
        Log("Capture: %ux%u @ %.2f Hz", d.ModeDesc.Width, d.ModeDesc.Height,
            (double)d.ModeDesc.RefreshRate.Numerator / std::max(1u, d.ModeDesc.RefreshRate.Denominator));
    }

    void ReadCursorShape(UINT bytes) {
        std::vector<uint8_t> buf(bytes);
        DXGI_OUTDUPL_POINTER_SHAPE_INFO si;
        UINT need = 0;
        if (FAILED(dup->GetFramePointerShape(bytes, buf.data(), &need, &si))) return;
        bool mono = si.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME;
        UINT cw = si.Width, ch = mono ? si.Height / 2 : si.Height;
        if (!cw || !ch) return;
        std::vector<uint32_t> color(cw * ch, 0), inv(cw * ch, 0);  // premultiplied colour; bits to invert
        bool anyInv = false;
        for (UINT y = 0; y < ch; y++)
            for (UINT x = 0; x < cw; x++) {
                uint32_t& c = color[y * cw + x];
                uint32_t& v = inv[y * cw + x];
                if (mono) {
                    uint8_t bit = (uint8_t)(0x80 >> (x & 7));
                    bool a = buf[y * si.Pitch + x / 8] & bit;
                    bool o = buf[(y + ch) * si.Pitch + x / 8] & bit;
                    if (!a) c = o ? 0xFFFFFFFF : 0xFF000000;
                    else if (o) v = 0xFFFFFFFF;
                } else {
                    uint32_t p;
                    memcpy(&p, &buf[y * si.Pitch + x * 4], 4);
                    uint32_t al = p >> 24;
                    if (si.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR) {
                        if (!al) c = p | 0xFF000000; else v = p | 0xFF000000;
                    } else {
                        uint32_t r = ((p >> 16) & 255) * al / 255, g = ((p >> 8) & 255) * al / 255, b = (p & 255) * al / 255;
                        c = al << 24 | r << 16 | g << 8 | b;
                    }
                }
                anyInv |= (v & 0xFFFFFF) != 0;
            }
        if (!anyInv) inv.clear();
        std::lock_guard<std::mutex> l(m);
        cur.w = cw;
        cur.h = ch;
        cur.color = std::move(color);
        cur.inv = std::move(inv);
        cur.version++;
    }

    // The same cursor, taken from Windows directly.
    void ReadSystemCursor(POINT origin) {
        CURSORINFO ci{sizeof ci};
        if (!GetCursorInfo(&ci)) return;
        std::lock_guard<std::mutex> l(m);
        cur.visible = ci.flags == CURSOR_SHOWING && ci.hCursor;
        if (cur.visible && ci.hCursor != lastCursor) {
            ICONINFO ii{};
            if (!GetIconInfo(ci.hCursor, &ii)) return;
            BITMAP bm{};
            GetObjectW(ii.hbmMask, sizeof bm, &bm);
            const int cw = bm.bmWidth, full = bm.bmHeight, ch = ii.hbmColor ? full : full / 2;
            auto pixels = [&](HBITMAP b, int rows) {
                std::vector<uint32_t> p((size_t)cw * rows);
                BITMAPINFO bi{{sizeof(BITMAPINFOHEADER), cw, -rows, 1, 32, BI_RGB}};
                HDC dc = GetDC(nullptr);
                GetDIBits(dc, b, 0, rows, p.data(), &bi, DIB_RGB_COLORS);
                ReleaseDC(nullptr, dc);
                return p;
            };
            std::vector<uint32_t> mask = pixels(ii.hbmMask, full), px, color((size_t)cw * ch), inv((size_t)cw * ch);
            if (ii.hbmColor) px = pixels(ii.hbmColor, ch);
            bool alpha = false, anyInv = false;
            for (uint32_t p : px) alpha |= (p >> 24) != 0;
            for (size_t i = 0; i < color.size(); i++) {
                bool clear = mask[i] & 0xFFFFFF;
                uint32_t p = (px.empty() ? mask[i + color.size()] : px[i]) & 0xFFFFFF;
                if (alpha) {
                    uint32_t a = px[i] >> 24;
                    color[i] = a << 24 | (((p >> 16) & 255) * a / 255) << 16 | (((p >> 8) & 255) * a / 255) << 8 | (p & 255) * a / 255;
                } else if (!clear) color[i] = p | 0xFF000000;
                else if (p) { inv[i] = p | 0xFF000000; anyInv = true; }
            }
            if (!anyInv) inv.clear();
            hot = {(LONG)ii.xHotspot, (LONG)ii.yHotspot};
            DeleteObject(ii.hbmMask);
            if (ii.hbmColor) DeleteObject(ii.hbmColor);
            cur.w = cw;
            cur.h = ch;
            cur.color = std::move(color);
            cur.inv = std::move(inv);
            cur.version++;
            lastCursor = ci.hCursor;
        }
        cur.pos = {ci.ptScreenPos.x - origin.x - hot.x, ci.ptScreenPos.y - origin.y - hot.y};
    }

    void CopySameGpu(ID3D11Texture2D* src, const D3D11_TEXTURE2D_DESC& sd) {
        if (!tex || texW != sd.Width || texH != sd.Height) {
            D3D11_TEXTURE2D_DESC td{sd.Width, sd.Height, 1, 1, sd.Format, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE};
            tex.Reset();
            srv.Reset();
            if (FAILED(capDev->CreateTexture2D(&td, nullptr, &tex))) return;
            capDev->CreateShaderResourceView(tex.Get(), nullptr, &srv);
            w = texW = sd.Width;
            h = texH = sd.Height;
        }
        capCtx->CopyResource(tex.Get(), src);
    }

    bool MakeSlots(const D3D11_TEXTURE2D_DESC& sd) {
        std::lock_guard<std::mutex> l(m);
        ready = inUse = prevUse = -1;
        texW = texH = 0;
        D3D11_TEXTURE2D_DESC td{sd.Width, sd.Height, 1, 1, sd.Format, {1, 0}, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ};
        staging.Reset();
        if (FAILED(capDev->CreateTexture2D(&td, nullptr, &staging))) return false;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.CPUAccessFlags = 0;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        td.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
        for (int i = 0; i < Slots; i++) {
            up[i].Reset();
            slotSrv[i].Reset();
            ComPtr<IDXGIResource> res;
            ComPtr<ID3D11Texture2D> opened;
            HANDLE sh = nullptr;
            if (FAILED(upDev->CreateTexture2D(&td, nullptr, &up[i])) || FAILED(up[i].As(&res)) || FAILED(res->GetSharedHandle(&sh)) ||
                FAILED(drawDev->OpenSharedResource(sh, IID_PPV_ARGS(&opened))) ||
                FAILED(drawDev->CreateShaderResourceView(opened.Get(), nullptr, &slotSrv[i]))) {
                Log("Capture: shared texture failed");
                return false;
            }
        }
        texW = sd.Width;
        texH = sd.Height;
        return true;
    }

    void CopyToOtherGpu(double t0) {
        int slot = 0;
        {
            std::lock_guard<std::mutex> l(m);
            while (slot == ready || slot == inUse || slot == prevUse) slot++;
        }
        D3D11_MAPPED_SUBRESOURCE map;
        if (FAILED(capCtx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &map))) return;
        upCtx->UpdateSubresource(up[slot].Get(), 0, nullptr, map.pData, map.RowPitch, 0);
        capCtx->Unmap(staging.Get(), 0);
        upCtx->End(done.Get());
        upCtx->Flush();
        double limit = Now() + 0.1;
        while (upCtx->GetData(done.Get(), nullptr, 0, 0) == S_FALSE && Now() < limit) SwitchToThread();
        std::lock_guard<std::mutex> l(m);
        ready = slot;
        transferUs = (int)((Now() - t0) * 1e6);
    }

    // Takes the newest desktop image, waiting up to waitMs. False if capture is not available now.
    bool Grab(UINT waitMs) {
        Open();
        if (!dup) return false;
        DXGI_OUTDUPL_FRAME_INFO fi;
        ComPtr<IDXGIResource> res;
        HRESULT hr = dup->AcquireNextFrame(waitMs, &fi, &res);
        if (hr == DXGI_ERROR_WAIT_TIMEOUT) return true;
        if (FAILED(hr)) { dup.Reset(); return false; }  // mode change, UAC, lock screen: reopened later
        double t0 = Now();
        if (fi.LastMouseUpdateTime.QuadPart && !ownCursor) {
            std::lock_guard<std::mutex> l(m);
            cur.visible = fi.PointerPosition.Visible;
            cur.pos = fi.PointerPosition.Position;
        }
        if (fi.PointerShapeBufferSize && !ownCursor) ReadCursorShape(fi.PointerShapeBufferSize);
        bool image = fi.LastPresentTime.QuadPart || !texW, carry = false;
        if (image) {
            ComPtr<ID3D11Texture2D> src;
            res.As(&src);
            D3D11_TEXTURE2D_DESC sd;
            src->GetDesc(&sd);
            if (!cross) CopySameGpu(src.Get(), sd);
            else if ((texW == sd.Width && texH == sd.Height) || MakeSlots(sd)) {
                capCtx->CopyResource(staging.Get(), src.Get());
                carry = true;
            }
            newFrames++;
            if (fi.AccumulatedFrames > 1) skipped += fi.AccumulatedFrames - 1;
        }
        dup->ReleaseFrame();
        if (carry) CopyToOtherGpu(t0);
        return true;
    }

    ComPtr<ID3D11ShaderResourceView> MakeCursor(const std::vector<uint32_t>& px) {
        ComPtr<ID3D11ShaderResourceView> v;
        if (px.empty()) return v;
        D3D11_TEXTURE2D_DESC td{curW, curH, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1, 0}, D3D11_USAGE_IMMUTABLE, D3D11_BIND_SHADER_RESOURCE};
        D3D11_SUBRESOURCE_DATA sd{px.data(), curW * 4, 0};
        ComPtr<ID3D11Texture2D> t;
        if (SUCCEEDED(drawDev->CreateTexture2D(&td, &sd, &t))) drawDev->CreateShaderResourceView(t.Get(), nullptr, &v);
        return v;
    }

    // Render thread, once per frame. Never waits for the other GPU.
    void Update() {
        if (!cross) Grab(0);
        std::lock_guard<std::mutex> l(m);
        if (cross && ready >= 0) {
            prevUse = inUse;
            inUse = ready;
            srv = slotSrv[inUse];
            w = texW;
            h = texH;
        }
        curVisible = cur.visible;
        curPos = cur.pos;
        if (drawnCursor != cur.version) {
            drawnCursor = cur.version;
            curW = cur.w;
            curH = cur.h;
            curColor = MakeCursor(cur.color);
            curInvert = MakeCursor(cur.inv);
        }
    }
};

static bool SaveBmp(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11Texture2D* src, const wchar_t* file) {
    D3D11_TEXTURE2D_DESC d;
    src->GetDesc(&d);
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = 0;
    d.MiscFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> st;
    if (FAILED(dev->CreateTexture2D(&d, nullptr, &st))) return false;
    ctx->CopyResource(st.Get(), src);
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ctx->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m))) return false;
    FILE* f = nullptr;
    if (!_wfopen_s(&f, file, L"wb") && f) {
        BITMAPINFOHEADER ih{sizeof ih, (LONG)d.Width, -(LONG)d.Height, 1, 32, BI_RGB};
        BITMAPFILEHEADER fh{0x4D42, (DWORD)(sizeof fh + sizeof ih + d.Width * d.Height * 4), 0, 0, sizeof fh + sizeof ih};
        fwrite(&fh, sizeof fh, 1, f);
        fwrite(&ih, sizeof ih, 1, f);
        for (UINT y = 0; y < d.Height; y++) fwrite((char*)m.pData + y * m.RowPitch, 4, d.Width, f);
        fclose(f);
    }
    ctx->Unmap(st.Get(), 0);
    return f != nullptr;
}

// -------------------------------------------------------------------- tests

static int SelfTest() {
    int bad = 0;
    auto check = [&](const char* name, bool ok) { Log("%s  %s", ok ? "ok  " : "FAIL", name); bad += !ok; };
    View v = MakeView(1920, 1200, 52);
    auto px = [&](const Clip& c) { return (c.x / c.w + 1) * v.W / 2; };
    auto py = [&](const Clip& c) { return (1 - c.y / c.w) * v.H / 2; };
    double hw = 960 / v.f, hh = 540 / v.f;
    Clip tl = Project(v, {}, -hw, hh), br = Project(v, {}, hw, -hh);
    check("1920x1080 lands 1:1 in the middle of 1920x1200",
          std::fabs(px(tl)) < 0.01 && std::fabs(px(br) - 1920) < 0.01 && std::fabs(py(tl) - 60) < 0.01 && std::fabs(py(br) - 1140) < 0.01);
    Quat left = FromRotVec({0, 0.1, 0}), up = FromRotVec({0.1, 0, 0}), rollR = FromRotVec({0, 0, -0.1});
    check("head left moves the screen right", px(Project(v, Conj(left), 0, 0)) > 1100);
    check("head up moves the screen down", py(Project(v, Conj(up), 0, 0)) > 750);
    check("head tilted right rotates the screen left", py(Project(v, Conj(rollR), hw, 0)) < 550);
    Quat pose = Mul(Mul(left, up), rollR);
    Quat rel = Mul(Conj(pose), ScreenFacing(pose, true));
    Clip c = Project(v, rel, 0, 0);
    check("recenter puts the screen at the gaze", std::fabs(px(c) - 960) < 0.01 && std::fabs(py(c) - 600) < 0.01);
    Clip side = Project(v, rel, 0.3, 0);
    check("recenter removes the tilt", std::fabs(py(side) - 600) < 0.01 && std::fabs(Rotate(pose, {1, 0, 0}).y) > 0.05);
    V3 right = Rotate(ScreenFacing(pose, false), {1, 0, 0});
    check("a new screen starts level with the room", std::fabs(right.y) < 1e-9);
    auto turn = [](double a) { return Pose{FromRotVec({0, a, 0}), {a, 0, 0}}; };
    HeadState hs;
    hs.Push(turn(0.5), turn(0.516), 1.0, true);  // 1 rad/s and 1 m/s
    Pose out;
    double st;
    hs.Predict(1.012, true, out, st);
    check("prediction hits the display moment", std::fabs(ToRotVec(out.q).y - 0.512) < 1e-6 && std::fabs(out.p.x - 0.512) < 1e-6);
    hs.Predict(1.012, false, out, st);
    check("prediction can be turned off", std::fabs(out.p.x - 0.5) < 1e-9);
    HeadState js;
    auto at = [](double x) { return Pose{{}, {x, 0, 0}}; };
    js.Push(at(0), at(0), 0, true);
    js.Push(at(0.01), at(0.01), 0.01, true);
    js.Push(at(0.51), at(0.51), 0.02, true);  // tracking jumps half a metre
    js.Push(at(0.52), at(0.52), 0.03, true);
    js.Predict(0.03, true, out, st);
    check("a tracking jump does not move the screen", std::fabs(out.p.x - 0.02) < 1e-9);
    js.Push(at(0.55), at(0.55), 0.04, false);
    js.Predict(0.04, true, out, st);
    check("position holds while tracking is unstable", std::fabs(out.p.x - 0.02) < 1e-9);
    double D = 2;
    auto seen = [&](const V3& headPos, double x) { return px(Project(v, {}, x / D, 0, Scale(Sub({}, headPos), 1 / D))); };
    check("head moved right: the screen shifts left", seen({0.2, 0, 0}, 0) < 960 - 200);
    double wFar = seen({}, 0.5) - seen({}, -0.5), wNear = seen({0, 0, -1}, 0.5) - seen({0, 0, -1}, -0.5);
    check("leaning halfway in doubles the size", std::fabs(wNear / wFar - 2) < 1e-6);
    Log(bad ? "%d checks FAILED" : "All checks passed", bad);
    return bad;
}

// --------------------------------------------------------------------- main

static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_CLOSE) { g_run = false; return 0; }
    if (m == WM_SETCURSOR) { SetCursor(LoadCursorW(nullptr, IDC_ARROW)); return TRUE; }
    return DefWindowProcW(h, m, w, l);
}
enum { HK_RECENTER = 1, HK_BIGGER, HK_SMALLER, HK_LOCK, HK_PREDICT, HK_SHARP, HK_MOVE, HK_NEARER, HK_FARTHER, HK_DARK, HK_QUIT };

static struct Options {
    bool test = false, sim = false, otherGpu = false, sixDof = true, ui = false, hang = false, direct = false;
    DWORD parent = 0;
    double seconds = 0, shotAt = 1.5, fov = 52, panelDelay = 0.004;
    DWORD hz = 120;
    std::wstring shot, dir;
} g_opt;

static bool OnlyGlasses() {
    for (auto& d : ListDisplays()) if (!d.IsGlasses()) return false;
    return true;
}

// Really turns every screen except the glasses off, or back on. The change is never saved in Windows,
// so a restart or unplugging the glasses also brings the screens back.
static bool LaptopScreen(bool on, bool dry = false) {
    if (g_opt.test && !dry) { Log("Laptop screen: %s (test, nothing changed)", on ? "on" : "off"); return true; }
    if (on) {
        for (UINT32 how : {SDC_USE_DATABASE_CURRENT, SDC_TOPOLOGY_EXTEND, SDC_TOPOLOGY_INTERNAL}) {
            LONG e = SetDisplayConfig(0, nullptr, 0, nullptr, (dry ? SDC_VALIDATE : SDC_APPLY) | how);
            if (dry) { Log("Check: turn on, way 0x%X: %ld", how, e); continue; }
            for (int i = 0; i < 20 && OnlyGlasses(); i++) Sleep(100);
            if (!OnlyGlasses()) { Log("Laptop screen: on"); return true; }
        }
        if (!dry) Log("Laptop screen: could not be turned on");
        return dry;
    }
    UINT32 np = 0, nm = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &np, &nm)) return false;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(np);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(nm);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &np, paths.data(), &nm, modes.data(), nullptr)) return false;
    for (UINT32 i = 0; i < np; i++) {
        DISPLAYCONFIG_TARGET_DEVICE_NAME t{};
        t.header = {DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME, sizeof t, paths[i].targetInfo.adapterId, paths[i].targetInfo.id};
        if (DisplayConfigGetDeviceInfo(&t.header) || !Display{L"", t.monitorFriendlyDeviceName, t.monitorDevicePath}.IsGlasses()) continue;
        UINT32 s = paths[i].sourceInfo.modeInfoIdx;
        if (s < nm) modes[s].sourceMode.position = {0, 0};  // the only screen is the main one
        LONG e = SetDisplayConfig(1, &paths[i], nm, modes.data(), (dry ? SDC_VALIDATE : SDC_APPLY) | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES);
        if (dry) { Log("Check: turn off: %ld", e); return e == ERROR_SUCCESS; }
        for (int k = 0; k < 30 && !OnlyGlasses(); k++) Sleep(100);
        bool ok = e == ERROR_SUCCESS && OnlyGlasses();
        Log("Laptop screen: %s (%ld)", ok ? "off" : "could not be turned off", e);
        return ok;
    }
    return false;
}

struct Place { Pose p; bool set = false, byUser = false; };  // where the screen is pinned
static int ShowOn(Viture& vit, bool solo, Place& place);

// Runs the screen in the glasses until g_run// Runs the screen in the glasses until g_run is cleared. Always called on a fresh thread.
static int RunScreen() {
    const bool test = g_opt.test, sim = g_opt.sim, sixDof = g_opt.sixDof;
    const std::wstring& dir = g_opt.dir;
    g_head.Reset();
    g_motionCount = 0;
    g_sh->status.fps = g_sh->status.latencyMs = 0;
    g_sh->status.missed = 0;
    g_sh->status.tracking = g_sh->status.unstable = false;

    // 1. Glasses: tracking and 120 Hz mode.
    if (!test && Viture::FindPids().empty()) {
        g_sh->status.state = State::WaitGlasses;
        Log("Waiting for the glasses on USB-C");
        while (g_run && Viture::FindPids().empty()) Nap(0.5);
        if (!g_run) return 0;
        Nap(3);  // let Windows finish setting up the display
    }
    g_sh->status.state = State::Connecting;
    Viture vit;
    if (!test) {
        for (int i = 0; i < 15 && g_run && !vit.Open(dir + L"\\sdk", sixDof); i++) {
            if (i == 0) Log("The glasses are busy or not ready yet. Close SpaceWalker and Liquid. Trying again...");
            g_sh->status.state = vit.other ? State::OtherGlasses : State::Busy;
            Nap(2);
        }
    }
    g_sh->status.state = State::Connecting;
    g_sh->status.tracking = vit.tracking || sim;
    if (vit.tracking) {
        if (vit.Set120()) Nap(3);  // the display reconnects after a mode change
        vit.SetSharp(g_sh->set.sharp);
        vit.StartPolling();
    }
    struct Closer { Viture& v; ~Closer() {
        g_run = false;
        if (g_opt.hang) Sleep(INFINITE);
        v.Close();
    } } closer{vit};
    if (!test && !vit.tracking && !sim) Log("No head tracking: the screen will be fixed to the glasses");

    // 2. Show it. With the laptop screen off, the desktop lives on the glasses' own display and is taken from there.
    int rc = 0;
    bool solo = false;
    Place place;
    auto laptopBack = [&] {
        if (!solo) return;
        LaptopScreen(true);
        solo = false;
        g_sh->set.dark = g_sh->status.dark = false;
    };
    while (g_run) {
        rc = ShowOn(vit, solo, place);
        if (solo) {  // asked for it back, or something went wrong
            laptopBack();
            if (g_run) rc = 0;
        } else if (g_run && !rc && g_sh->set.dark) {
            g_sh->status.dark = true;
            solo = true;
            if (!LaptopScreen(false)) laptopBack();
        } else break;
    }
    g_run = false;
    if (vit.poll.joinable()) vit.poll.join();  // the glasses are released last, after the displays are put back
    FILE* mf = nullptr;
    if (g_motionCount && !_wfopen_s(&mf, (dir + L"\\motion.csv").c_str(), L"w") && mf) {
        fprintf(mf, "t,px,py,pz,w,x,y,z,apx,apy,apz,aw,ax,ay,az,status\n");
        for (size_t i = g_motionCount > g_motion.size() ? g_motionCount - g_motion.size() : 0; i < g_motionCount; i++) {
            const MotionRow& o = g_motion[i % g_motion.size()];
            fprintf(mf, "%.5f", o.t);
            for (float f : o.cur) fprintf(mf, ",%.7f", f);
            for (float f : o.ahead) fprintf(mf, ",%.7f", f);
            fprintf(mf, ",%d\n", o.status);
        }
        fclose(mf);
    }
    return rc;
}

// One stretch of showing: until the end, until the laptop screen should go on or off, or until an error.
static int ShowOn(Viture& vit, bool solo, Place& place) {
    const bool test = g_opt.test, sim = g_opt.sim, otherGpu = g_opt.otherGpu;
    const double seconds = g_opt.seconds, fov = g_opt.fov, panelDelay = g_opt.panelDelay;
    const DWORD hz = g_opt.hz;
    std::wstring& shot = g_opt.shot;
    auto fail = [](State s) { g_sh->status.state = s; return 1; };
    // 2. Displays.
    std::wstring srcGdi, dstGdi;
    for (int attempt = 0; attempt < 20 && g_run; attempt++) {
        srcGdi.clear();
        dstGdi.clear();
        for (auto& d : ListDisplays()) {
            if (d.IsGlasses()) dstGdi = d.gdi;
        }
        for (auto& d : ListDisplays()) {
            if (d.IsGlasses() || d.gdi == dstGdi) continue;
            MONITORINFOEXW mi{};
            mi.cbSize = sizeof mi;
            DEVMODEW m = CurrentMode(d.gdi);
            bool primary = m.dmPosition.x == 0 && m.dmPosition.y == 0;
            if (srcGdi.empty() || primary) srcGdi = d.gdi;
        }
        if (solo && !test) srcGdi = dstGdi;
        if (test || (!dstGdi.empty() && !srcGdi.empty())) break;
        if (attempt == 6 && !solo) {  // screens are mirrored or one is off: same as Win+P, Extend
            LONG e = SetDisplayConfig(0, nullptr, 0, nullptr, SDC_APPLY | SDC_TOPOLOGY_EXTEND);
            Log("Displays: switching to Extend (%s)", e == ERROR_SUCCESS ? "ok" : "refused");
        }
        Nap(0.5);
    }
    if (!g_run) return 0;
    if (test) dstGdi = srcGdi;
    if (dstGdi.empty()) { Log("Windows does not see the glasses as a display. Check the USB-C cable and port."); return fail(State::NoDisplay); }
    if (srcGdi.empty()) { Log("No separate laptop screen. Press Win+P and choose Extend."); return fail(State::NoLaptop); }

    // Put everything back when the screen is switched off: the program itself keeps running.
    struct Restore {
        std::wstring a, b;
        ~Restore() {
            for (auto* g : {&a, &b}) ChangeDisplaySettingsExW(g->c_str(), nullptr, nullptr, 0, nullptr);
            SetPriorityClass(GetCurrentProcess(), NORMAL_PRIORITY_CLASS);
            SetThreadExecutionState(ES_CONTINUOUS);
            for (int id = HK_RECENTER; id <= HK_QUIT; id++) UnregisterHotKey(nullptr, id);
        }
    } restore{srcGdi, dstGdi};

    if (!test) SetHz(dstGdi, 1920, 1200, hz, false);
    DEVMODEW sm = CurrentMode(srcGdi);
    if (srcGdi != dstGdi || test) SetHz(srcGdi, sm.dmPelsWidth, sm.dmPelsHeight, hz, true);
    Sleep(500);

    // 3. Device on the GPU that owns the glasses: head motion must not cross GPUs.
    ComPtr<IDXGIFactory2> factory;
    if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)))) return fail(State::Failed);
    ComPtr<IDXGIAdapter1> srcAd, dstAd;
    ComPtr<IDXGIOutput5> srcOut, dstOut;
    if (!FindOutput(factory.Get(), srcGdi, srcAd, srcOut) || !FindOutput(factory.Get(), dstGdi, dstAd, dstOut)) {
        Log("Cannot find the displays in DXGI");
        return fail(State::Failed);
    }
    DXGI_ADAPTER_DESC1 sa, da;
    srcAd->GetDesc1(&sa);
    dstAd->GetDesc1(&da);
    Log("Laptop screen: %ls on %ls", srcGdi.c_str(), sa.Description);
    Log("Output:        %ls on %ls", dstGdi.c_str(), da.Description);
    if (otherGpu) {
        ComPtr<IDXGIAdapter1> a;
        for (UINT i = 0; factory->EnumAdapters1(i, a.ReleaseAndGetAddressOf()) == S_OK; i++) {
            a->GetDesc1(&da);
            if (!(da.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) && memcmp(&sa.AdapterLuid, &da.AdapterLuid, sizeof(LUID))) { dstAd = a; break; }
        }
        dstAd->GetDesc1(&da);
        Log("Test: drawing on %ls", da.Description);
    }
    bool cross = memcmp(&sa.AdapterLuid, &da.AdapterLuid, sizeof(LUID)) != 0;
    if (cross) Log("The screens are on different GPUs: the laptop image is carried over by a separate thread");

    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    D3D_FEATURE_LEVEL want = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = D3D11CreateDevice(dstAd.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, &want, 1,
                                   D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    if (FAILED(hr)) { Log("D3D11CreateDevice failed 0x%08X", (unsigned)hr); return fail(State::Failed); }
    ComPtr<IDXGIDevice1> dxgiDev;
    dev.As(&dxgiDev);
    dxgiDev->SetGPUThreadPriority(7);

    // 4. Window and swap chain.
    DXGI_OUTPUT_DESC od;
    dstOut->GetDesc(&od);
    RECT r = od.DesktopCoordinates;
    if (test && !solo) r = {r.left + 60, r.top + 60, r.left + 60 + 960, r.top + 60 + 600};
    UINT W = r.right - r.left, H = r.bottom - r.top;
    WNDCLASSEXW wc{sizeof wc};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"VitureScreen";
    RegisterClassExW(&wc);
    HWND wnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_NOREDIRECTIONBITMAP | (solo ? WS_EX_LAYERED | WS_EX_TRANSPARENT : 0), wc.lpszClassName,
                               L"Viture screen", WS_POPUP, r.left, r.top, W, H, nullptr, nullptr, wc.hInstance, nullptr);
    struct CloseWindow { HWND h; ~CloseWindow() { DestroyWindow(h); } } closeWnd{wnd};
    // This window covers the desktop it shows: clicks go through it, and capture does not see it.
    if (solo && (!SetLayeredWindowAttributes(wnd, 0, 255, LWA_ALPHA) || !SetWindowDisplayAffinity(wnd, WDA_EXCLUDEFROMCAPTURE))) {
        Log("The window cannot be left out of capture (error %lu)", GetLastError());
        return 1;
    }
    // The real cursor would stay glued to the glasses; ours is drawn on the pinned screen instead.
    struct HideCursor {
        bool ready = false, hidden = false;
        void Set(bool hide) {
            if (ready && hide != hidden && MagShowSystemCursor(!hide)) hidden = hide;
        }
        ~HideCursor() {
            Set(false);
            if (ready) MagUninitialize();
        }
    } cursor;
    if (solo) cursor.ready = MagInitialize();
    ShowWindow(wnd, SW_SHOWNOACTIVATE);

    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width = W;
    sd.Height = H;
    sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 2;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    sd.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    ComPtr<IDXGISwapChain1> sc1;
    hr = factory->CreateSwapChainForHwnd(dev.Get(), wnd, &sd, nullptr, nullptr, &sc1);
    if (FAILED(hr)) { Log("CreateSwapChain failed 0x%08X", (unsigned)hr); return fail(State::Failed); }
    factory->MakeWindowAssociation(wnd, DXGI_MWA_NO_ALT_ENTER);
    ComPtr<IDXGISwapChain2> sc;
    sc1.As(&sc);
    sc->SetMaximumFrameLatency(1);
    HANDLE frameReady = sc->GetFrameLatencyWaitableObject();
    struct CloseOnExit { HANDLE h; ~CloseOnExit() { CloseHandle(h); } } closeReady{frameReady};
    ComPtr<ID3D11Texture2D> bb;
    ComPtr<ID3D11RenderTargetView> rtv;
    sc->GetBuffer(0, IID_PPV_ARGS(&bb));
    dev->CreateRenderTargetView(bb.Get(), nullptr, &rtv);

    // 5. Pipeline: one quad.
    ComPtr<ID3DBlob> vsb, psb, err;
    if (FAILED(D3DCompile(kShader, sizeof kShader - 1, nullptr, nullptr, nullptr, "vs", "vs_5_0", 0, 0, &vsb, &err)) ||
        FAILED(D3DCompile(kShader, sizeof kShader - 1, nullptr, nullptr, nullptr, "ps", "ps_5_0", 0, 0, &psb, &err))) {
        Log("Shader: %s", err ? (char*)err->GetBufferPointer() : "?");
        return fail(State::Failed);
    }
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs);
    dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps);
    ComPtr<ID3D11Buffer> cb;
    D3D11_BUFFER_DESC bd{sizeof(Clip) * 4, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE};
    dev->CreateBuffer(&bd, nullptr, &cb);
    ComPtr<ID3D11SamplerState> smp;
    D3D11_SAMPLER_DESC smd{D3D11_FILTER_ANISOTROPIC, D3D11_TEXTURE_ADDRESS_CLAMP, D3D11_TEXTURE_ADDRESS_CLAMP, D3D11_TEXTURE_ADDRESS_CLAMP};
    smd.MaxAnisotropy = 4;
    smd.MaxLOD = D3D11_FLOAT32_MAX;
    dev->CreateSamplerState(&smd, &smp);
    ComPtr<ID3D11RasterizerState> rs;
    D3D11_RASTERIZER_DESC rd{D3D11_FILL_SOLID, D3D11_CULL_NONE};
    rd.DepthClipEnable = TRUE;
    dev->CreateRasterizerState(&rd, &rs);
    auto makeBlend = [&](D3D11_BLEND s, D3D11_BLEND d) {
        D3D11_BLEND_DESC b{};
        b.RenderTarget[0] = {TRUE, s, d, D3D11_BLEND_OP_ADD, D3D11_BLEND_ONE, D3D11_BLEND_ZERO, D3D11_BLEND_OP_ADD, D3D11_COLOR_WRITE_ENABLE_ALL};
        ComPtr<ID3D11BlendState> o;
        dev->CreateBlendState(&b, &o);
        return o;
    };
    auto blendAlpha = makeBlend(D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA);
    auto blendInvert = makeBlend(D3D11_BLEND_INV_DEST_COLOR, D3D11_BLEND_INV_SRC_COLOR);

    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    ctx->VSSetShader(vs.Get(), nullptr, 0);
    ctx->PSSetShader(ps.Get(), nullptr, 0);
    ctx->VSSetConstantBuffers(0, 1, cb.GetAddressOf());
    ctx->PSSetSamplers(0, 1, smp.GetAddressOf());
    ctx->RSSetState(rs.Get());
    D3D11_VIEWPORT vp{0, 0, (float)W, (float)H, 0, 1};
    ctx->RSSetViewports(1, &vp);

    struct { int id; UINT key; const char* text; } keys[] = {
        {HK_RECENTER, 'R', "Ctrl+Alt+R  center the screen"},
        {HK_BIGGER, VK_OEM_PLUS, "Ctrl+Alt++  bigger"},
        {HK_SMALLER, VK_OEM_MINUS, "Ctrl+Alt+-  smaller"},
        {HK_LOCK, 'L', "Ctrl+Alt+L  pin in space / follow the head"},
        {HK_PREDICT, 'P', "Ctrl+Alt+P  motion prediction on/off"},
        {HK_SHARP, 'B', "Ctrl+Alt+B  less blur (dimmer) / brighter"},
        {HK_MOVE, 'M', "Ctrl+Alt+M  6DoF / 3DoF"},
        {HK_NEARER, VK_OEM_4, "Ctrl+Alt+[  screen nearer"},
        {HK_FARTHER, VK_OEM_6, "Ctrl+Alt+]  screen farther"},
        {HK_DARK, 'D', "Ctrl+Alt+D  laptop screen off/on"},
        {HK_QUIT, 'Q', "Ctrl+Alt+Q  quit"}};
    for (auto& k : keys)
        Log("%s%s", k.text, RegisterHotKey(nullptr, k.id, MOD_CONTROL | MOD_ALT, k.key) ? "" : "   (taken by another program)");

    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
    // Windows slows down background processes; this one is always in the background.
    PROCESS_POWER_THROTTLING_STATE full{PROCESS_POWER_THROTTLING_CURRENT_VERSION, PROCESS_POWER_THROTTLING_EXECUTION_SPEED | PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION, 0};
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &full, sizeof full);
    DWORD task = 0;
    AvSetMmThreadCharacteristicsW(L"Games", &task);
    SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED);

    Capture cap;
    cap.output = srcOut;
    cap.ownCursor = solo && cursor.ready;
    if (!cap.Start(dev.Get(), dstAd.Get(), srcAd.Get(), cross)) return fail(State::Failed);
    View view = MakeView(W, H, fov);
    PreciseTimer timer;
    Pose& anchor = place.p;
    bool &anchored = place.set, &byUser = place.byUser, broken = false;
    bool wasMove = g_sh->set.sixDof, wasLocked = g_sh->set.locked, wasSharp = g_sh->set.sharp;
    unsigned recentered = g_sh->set.recenter;
    g_sh->status.state = State::Running;

    double period = 1.0 / std::max<DWORD>(1, CurrentMode(dstGdi).dmDisplayFrequency);
    double lastVsync = 0, margin = 0.003;
    struct Sent { UINT id; double pose; } sent[64] = {};
    double begin = Now(), statAt = begin + 1, cpuSum = 0, latSum = 0;
    unsigned frames = 0, latN = 0, totalFrames = 0, totalNew = 0, totalMissed = 0, totalSkipped = 0, reports = 0;
    DXGI_FRAME_STATISTICS prev{};
    bool havePrev = false;
    UINT lastSync = 0, missed = 0;

    auto drawQuad = [&](ID3D11ShaderResourceView* t, const Quat& rel, const V3& sh, double x0, double y0, double x1, double y1) {
        Clip c[4] = {Project(view, rel, x0, y0, sh), Project(view, rel, x1, y0, sh), Project(view, rel, x0, y1, sh), Project(view, rel, x1, y1, sh)};
        D3D11_MAPPED_SUBRESOURCE m;
        if (FAILED(ctx->Map(cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return;
        memcpy(m.pData, c, sizeof c);
        ctx->Unmap(cb.Get(), 0);
        ctx->PSSetShaderResources(0, 1, &t);
        ctx->Draw(4, 0);
    };

    while (g_run && (g_sh->set.dark == solo)) {
        WaitForSingleObject(frameReady, 100);
        g_sh->status.beat++;

        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_HOTKEY) switch (msg.wParam) {
                case HK_RECENTER: g_sh->set.recenter++; break;
                case HK_BIGGER: g_sh->set.scale = std::min(kScaleMax, g_sh->set.scale * 1.1); break;
                case HK_SMALLER: g_sh->set.scale = std::max(kScaleMin, g_sh->set.scale / 1.1); break;
                case HK_LOCK: g_sh->set.locked = !g_sh->set.locked; break;
                case HK_PREDICT: g_sh->set.predict = !g_sh->set.predict; break;
                case HK_SHARP: g_sh->set.sharp = !g_sh->set.sharp; break;
                case HK_MOVE: g_sh->set.sixDof = !g_sh->set.sixDof; break;
                case HK_NEARER: g_sh->set.distance = std::max(kDistMin, g_sh->set.distance / 1.15); break;
                case HK_FARTHER: g_sh->set.distance = std::min(kDistMax, g_sh->set.distance * 1.15); break;
                case HK_DARK: g_sh->set.dark = !g_sh->set.dark; break;
                case HK_QUIT:
                    if (HWND ui = g_sh->ui) PostMessageW(ui, WM_APP_QUIT, 0, 0);
                    else g_run = false;
                    break;
            }
            DispatchMessageW(&msg);
        }

        const bool useMove = g_sh->set.sixDof, locked = g_sh->set.locked, sharp = g_sh->set.sharp;
        const double scale = g_sh->set.scale, distance = g_sh->set.distance;
        if (recentered != g_sh->set.recenter || useMove != wasMove || locked != wasLocked) {
            recentered = g_sh->set.recenter;
            wasMove = useMove;
            wasLocked = locked;
            anchored = false;
            byUser = true;
        }
        if (sharp != wasSharp) { vit.SetSharp(sharp); wasSharp = sharp; }

        // Wait until just before the refresh, so the head pose is as fresh as possible.
        double now = Now(), target = now + period;
        if (lastVsync > 0) {
            target = lastVsync + std::ceil((now + 0.001 - lastVsync) / period) * period;
            timer.Sleep(target - margin - now);
        }
        double t0 = Now();

        cap.Update();
        if (solo) {
            cursor.Set(cap.dup != nullptr);  // no capture (Windows is asking for permission): give the real cursor back
            if (cap.ownCursor) cap.ReadSystemCursor({od.DesktopCoordinates.left, od.DesktopCoordinates.top});
        }

        if (sim) {
            double t = Now();
            auto fake = [](double a) {
                return Pose{FromRotVec({0.05 * std::sin(a * 1.3), 0.2 * std::sin(a * 2), 0.03 * std::sin(a)}), {0.2 * std::sin(a * 1.7), 0, 0.3 * std::sin(a * 0.9)}};
            };
            g_head.Push(fake(t), fake(t + HeadState::Ahead), t, true);
        }
        Pose head;
        double poseTime = 0;
        Quat rel;
        V3 shift;
        if (g_head.Predict(target + period / 2 + panelDelay, g_sh->set.predict, head, poseTime)) {
            if (!anchored && g_head.stable) { anchor = {ScreenFacing(head.q, byUser), head.p}; anchored = true; }
            if (locked && anchored) {
                rel = Mul(Conj(head.q), anchor.q);
                if (useMove) shift = Scale(Rotate(Conj(head.q), Sub(anchor.p, head.p)), 1 / distance);
            }
        }

        if (anchored) {
            V3 look = Rotate(Conj(anchor.q), Rotate(head.q, {0, 0, -1}));
            g_sh->status.yaw = (float)std::atan2(-look.x, -look.z);
            g_sh->status.pitch = (float)std::asin(std::clamp(look.y, -1.0, 1.0));
        } else g_sh->status.yaw = g_sh->status.pitch = 0.0f;

        const float black[4] = {0, 0, 0, 1};
        ctx->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
        ctx->ClearRenderTargetView(rtv.Get(), black);
        if (cap.srv) {
            double u = scale / view.f * (test && !solo ? (double)W / cap.w : 1.0);  // plane units per laptop pixel
            double hw = cap.w * u / 2, hh = cap.h * u / 2;
            ctx->OMSetBlendState(nullptr, nullptr, ~0u);
            drawQuad(cap.srv.Get(), rel, shift, -hw, hh, hw, -hh);
            if (cap.curVisible) {
                double x0 = -hw + cap.curPos.x * u, y0 = hh - cap.curPos.y * u, x1 = x0 + cap.curW * u, y1 = y0 - cap.curH * u;
                if (cap.curColor) { ctx->OMSetBlendState(blendAlpha.Get(), nullptr, ~0u); drawQuad(cap.curColor.Get(), rel, shift, x0, y0, x1, y1); }
                if (cap.curInvert) { ctx->OMSetBlendState(blendInvert.Get(), nullptr, ~0u); drawQuad(cap.curInvert.Get(), rel, shift, x0, y0, x1, y1); }
            }
        }
        if (!shot.empty() && Now() - begin > g_opt.shotAt) {
            Log("Screenshot %s", SaveBmp(dev.Get(), ctx.Get(), bb.Get(), shot.c_str()) ? "saved" : "FAILED");
            shot.clear();
        }
        cpuSum += Now() - t0;
        hr = sc->Present(1, 0);
        if (FAILED(hr)) { Log("Present failed 0x%08X", (unsigned)hr); broken = true; break; }
        frames++;
        UINT id = 0;
        sc->GetLastPresentCount(&id);
        sent[id % 64] = {id, poseTime};

        // What really reached the display.
        DXGI_FRAME_STATISTICS fs;
        if (SUCCEEDED(sc->GetFrameStatistics(&fs)) && fs.SyncQPCTime.QuadPart) {
            lastVsync = QpcSec(fs.SyncQPCTime.QuadPart);
            if (fs.PresentCount != prev.PresentCount || !havePrev) {
                if (havePrev && fs.PresentRefreshCount > prev.PresentRefreshCount) {
                    UINT dr = fs.PresentRefreshCount - prev.PresentRefreshCount, dp = fs.PresentCount - prev.PresentCount;
                    if (dr > dp) missed += dr - dp;
                }
                if (fs.SyncRefreshCount != lastSync && fs.PresentRefreshCount == fs.SyncRefreshCount) {
                    auto& s = sent[fs.PresentCount % 64];
                    if (s.id == fs.PresentCount && s.pose > 0) { latSum += lastVsync - s.pose; latN++; }
                }
                lastSync = fs.SyncRefreshCount;
                prev = fs;
                havePrev = true;
            }
        } else havePrev = false;

        // Keep the mouse off the glasses' own desktop, it is hidden behind the picture.
        POINT cp;
        if (!test && !solo && GetCursorPos(&cp) && PtInRect(&r, cp)) {
            DXGI_OUTPUT_DESC so;
            srcOut->GetDesc(&so);
            RECT s = so.DesktopCoordinates;
            SetCursorPos(std::clamp(cp.x, s.left, s.right - 1), std::clamp(cp.y, s.top, s.bottom - 1));
        }

        now = Now();
        if (now >= statAt) {
            double dt = now - statAt + 1;
            Log("glasses %5.1f fps | laptop screen %5.1f new fps, %u skipped | missed %u | head-to-display %4.1f ms | CPU %.2f ms/frame | GPU-to-GPU %.1f ms%s",
                frames / dt, cap.newFrames / dt, cap.skipped.load(), missed, latN ? latSum / latN * 1000 : 0.0, frames ? cpuSum / frames * 1000 : 0.0, cap.transferUs / 1000.0,
                g_head.count && !g_head.stable ? " | TRACKING UNSTABLE" : "");
            if (solo) SetWindowPos(wnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            g_sh->status.fps = (float)(frames / dt);
            g_sh->status.missed = missed;
            g_sh->status.latencyMs = latN ? (float)(latSum / latN * 1000) : 0.0f;
            g_sh->status.unstable = g_head.count && !g_head.stable;
            if (unsigned j = g_head.jumps.exchange(0)) Log("Tracking: %u position jumps absorbed", j);
            if (reports++ > 0) { totalFrames += frames; totalNew += cap.newFrames; totalMissed += missed; totalSkipped += cap.skipped; }
            if (missed > 1 && reports > 1) margin = std::min(period * 0.8, margin + 0.0005);
            frames = latN = missed = 0;
            cap.newFrames = cap.skipped = 0;
            cpuSum = latSum = 0;
            statAt = now + 1;
        }
        if (seconds > 0 && now - begin > seconds) g_run = false;
    }
    if (reports > 1)
        Log("TOTAL over %u s: shown %u, new from laptop %u, skipped %u, missed %u, final margin %.1f ms", reports - 1, totalFrames, totalNew,
            totalSkipped, totalMissed, margin * 1000);
    return broken ? 1 : 0;
}

// ------------------------------------------------- switching on, off and again

static std::mutex g_ctl;
static std::condition_variable g_wake;
static bool g_on = false, g_quit = false, g_again = false, g_frozen = false;
static std::thread g_runner;

static void OpenLog(const wchar_t* mode) { g_log = _wfsopen((g_opt.dir + L"\\log.txt").c_str(), mode, _SH_DENYWR); }
static void CloseLog() {
    if (g_log) fclose(g_log);
    g_log = nullptr;
}
static std::wstring SharedName(DWORD pid) { return L"VitureScreen.Shared." + std::to_wstring(sizeof(Shared)) + L"." + std::to_wstring(pid); }

// Runs the glasses process until it ends by itself or is no longer wanted. Returns its exit code.
static DWORD RunEngine(std::unique_lock<std::mutex>& l) {
    g_sh->stop = false;
    g_sh->set.dark = g_sh->status.dark = false;
    g_again = g_frozen = false;
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring cmd = std::wstring(GetCommandLineW()) + L" --engine " + std::to_wstring(GetCurrentProcessId());
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) return 1;
    auto unwanted = [] { return !g_on || g_quit || g_again; };
    while (!unwanted() && WaitForSingleObject(pi.hProcess, 0) == WAIT_TIMEOUT) g_wake.wait_for(l, std::chrono::milliseconds(200), unwanted);
    g_sh->stop = true;
    l.unlock();
    bool hung = WaitForSingleObject(pi.hProcess, g_frozen ? 1000 : g_sh->status.dark ? 9000 : 4000) == WAIT_TIMEOUT;  // screens need time to come back
    if (hung) {
        TerminateProcess(pi.hProcess, 0);
        WaitForSingleObject(pi.hProcess, 2000);
        OpenLog(L"a");
        Log("The glasses process did not end in time and was closed");
        CloseLog();
    }
    if (g_sh->status.dark) {
        OpenLog(L"a");
        Log("The glasses process ended with the laptop screen off, turning it on");
        LaptopScreen(true);
        CloseLog();
    }
    g_sh->set.dark = g_sh->status.dark = false;
    DWORD rc = 1;
    GetExitCodeProcess(pi.hProcess, &rc);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    l.lock();
    return rc;
}

void ScreenInit() {
    g_runner = std::thread([] {
        std::unique_lock<std::mutex> l(g_ctl);
        while (!g_quit) {
            if (!g_on) {
                g_sh->status.state = State::Off;
                g_wake.wait(l, [] { return g_on || g_quit; });
                continue;
            }
            g_sh->status.state = State::Connecting;
            DWORD rc = RunEngine(l);
            if (!rc) continue;
            if (rc != 1 || g_sh->status.state == State::Running || g_sh->status.state == State::Connecting) g_sh->status.state = State::Failed;
            g_wake.wait_for(l, std::chrono::seconds(3), [] { return !g_on || g_quit; });  // then try again
        }
        g_sh->status.state = State::Off;
    });
}
void ScreenOn(bool on) {
    std::lock_guard<std::mutex> l(g_ctl);
    g_on = on;
    g_wake.notify_all();
}
bool ScreenIsOn() {
    std::lock_guard<std::mutex> l(g_ctl);
    return g_on;
}
void ScreenRestart(bool frozen) {
    std::lock_guard<std::mutex> l(g_ctl);
    g_again = true;
    g_frozen = frozen;
    g_wake.notify_all();
}
void ScreenShutdown() {
    {
        std::lock_guard<std::mutex> l(g_ctl);
        g_quit = true;
        g_on = false;
        g_wake.notify_all();
    }
    if (g_runner.joinable()) g_runner.join();
}
bool GlassesPlugged() { return g_opt.test || !Viture::FindPids().empty(); }

int wmain(int argc, wchar_t** argv) {
    LARGE_INTEGER fr;
    QueryPerformanceFrequency(&fr);
    g_qpcToSec = 1.0 / (double)fr.QuadPart;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    g_opt.dir = exe;
    g_opt.dir.resize(g_opt.dir.find_last_of(L'\\'));

    for (int i = 1; i < argc; i++) {
        std::wstring a = argv[i];
        auto val = [&] { return i + 1 < argc ? argv[++i] : L"0"; };
        if (a == L"--selftest") return SelfTest();
        else if (a == L"--test") g_opt.test = true;           // small window on the laptop screen, no glasses needed
        else if (a == L"--other-gpu") g_opt.otherGpu = true;  // test: draw on a GPU that does not own the laptop screen
        else if (a == L"--sim") g_opt.sim = true;             // fake head movement
        else if (a == L"--dark") g_sh->set.dark = true;      // test: laptop screen off from the start
        else if (a == L"--direct") g_opt.direct = true;           // glasses without the window
        else if (a == L"--laptop-on") return LaptopScreen(true) ? 0 : 1;  // by hand, if everything else failed
        else if (a == L"--check-displays") return LaptopScreen(false, true) && LaptopScreen(true, true) ? 0 : 1;  // changes nothing
        else if (a == L"--hang") g_opt.hang = true;           // test: get stuck on exit
        else if (a == L"--engine") g_opt.parent = (DWORD)_wtoi(val());
        else if (a == L"--ui") g_opt.ui = true;               // the window together with --test
        else if (a == L"--3dof") g_opt.sixDof = false;
        else if (a == L"--seconds") g_opt.seconds = _wtof(val());
        else if (a == L"--fov") g_opt.fov = std::clamp(_wtof(val()), 20.0, 120.0);
        else if (a == L"--hz") g_opt.hz = (DWORD)_wtoi(val());
        else if (a == L"--panel-ms") g_opt.panelDelay = _wtof(val()) / 1000;
        else if (a == L"--shot") g_opt.shot = val();
        else if (a == L"--shot-at") g_opt.shotAt = _wtof(val());
        else { Log("Unknown option %ls", a.c_str()); return 2; }
    }
    if (g_opt.parent) {
        HANDLE map = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, SharedName(g_opt.parent).c_str());
        void* mem = map ? MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Shared)) : nullptr;
        if (!mem) return 1;
        g_sh = (Shared*)mem;
        OpenLog(L"a");
        std::thread([] {
            HANDLE window = OpenProcess(SYNCHRONIZE, FALSE, g_opt.parent);
            while (!g_sh->stop && WaitForSingleObject(window, 30) == WAIT_TIMEOUT) {}
            g_run = false;
            if (g_sh->stop) return;  // the window process waits for us and steps in if we hang
            Sleep(9000);             // it is gone: nobody else will
            if (g_sh->status.dark) LaptopScreen(true);
            TerminateProcess(GetCurrentProcess(), 0);
        }).detach();
        int rc = 0;
        std::thread([&] { rc = RunScreen(); }).join();
        CloseLog();
        TerminateProcess(GetCurrentProcess(), rc);  // everything is put back; do not wait for the library's own threads
    }
    if ((g_opt.test && !g_opt.ui) || g_opt.direct) {
        g_log = _wfsopen((g_opt.dir + L"\\log.txt").c_str(), L"w", _SH_DENYWR);
        int rc = 0;
        std::thread([&] { rc = RunScreen(); }).join();
        return rc;
    }

    // Opening the program again just shows the window of the one already running.
    HANDLE once = CreateMutexW(nullptr, FALSE, g_opt.test ? L"VitureScreen.Once.Test" : L"VitureScreen.Once");
    if (once && WaitForSingleObject(once, 0) == WAIT_TIMEOUT) {
        AllowSetForegroundWindow(ASFW_ANY);
        if (HWND w = FindWindowW(L"VitureScreenUi", nullptr)) {
            PostMessageW(w, WM_APP_SHOW, 0, 0);
            return 0;
        }
        if (WaitForSingleObject(once, 8000) == WAIT_TIMEOUT) {  // no window: it is just closing
            MessageBoxW(nullptr, L"The previous copy is stuck. End Viture-Desktop-By-Arslan-95.exe in Task Manager (Ctrl+Shift+Esc), then open the app again.",
                        L"Viture Desktop By Arslan-95", MB_ICONWARNING);
            return 1;
        }
    }
    HANDLE map = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Shared), SharedName(GetCurrentProcessId()).c_str());
    void* mem = map ? MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Shared)) : nullptr;
    if (!mem) return 1;
    g_sh = new (mem) Shared;
    OpenLog(L"w");
    CloseLog();
    return RunUi(g_opt.dir.c_str());
}

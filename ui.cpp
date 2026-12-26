// The program window and the icon by the clock.
#include "app.h"

#include <d2d1_1.h>
#include <dwmapi.h>
#include <dwrite.h>
#include <shellapi.h>
#include <windowsx.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <map>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

constexpr float kW = 840, kH = 540, kPanelW = 320;

constexpr UINT32 cTop = 0x090E11, cBottom = 0x142024, cPanel = 0x10181B, cLine = 0x2A383C, cText = 0xF4F0E8, cDim = 0x9DABAA, cAccent = 0xFF7A45,
                 cAccentHot = 0xFF9264, cInk = 0x1B0D06, cField = 0x223034, cHot = 0x2E3F44, cGreen = 0x5FE3A1, cAmber = 0xFFC04D, cRed = 0xFF6B6B;

enum Id { None, Launch, Center, Dark, Gear, Quit, Dof, Mode, Size, Dist, Sharp, Predict, PanelClose, Author, MadeBy, Minimize, Close, PanelBack, IdEnd };

struct Item { Id id; D2D1_RECT_F r; };

HWND g_wnd;
HINSTANCE g_inst;
std::wstring g_ini;
float g_dpi = 96;
ComPtr<ID2D1Factory> g_d2d;
ComPtr<IDWriteFactory> g_dw;
ComPtr<ID2D1HwndRenderTarget> g_rt;
ComPtr<ID2D1SolidColorBrush> g_br;
ComPtr<ID2D1LinearGradientBrush> g_sky;
ComPtr<ID2D1RadialGradientBrush> g_glow;
ComPtr<ID2D1StrokeStyle> g_round;
std::map<int, ComPtr<IDWriteTextFormat>> g_fonts;
std::vector<Item> g_items;
Id g_hot = None, g_drag = None, g_focus = None;
bool g_keys = false;  // show the focus ring only when the keyboard is used
bool g_panel = false, g_moving = false, g_told = false, g_calm = false;
std::map<int, float> g_anim;
double g_clock = 0, g_dt = 0.016;  // seconds, for the animation
UINT g_taskbar;
NOTIFYICONDATAW g_tray{};

enum { T_REFRESH = 1, T_ANIM, T_SAVE, T_DEVICES };

// ------------------------------------------------------------------ drawing

D2D1_RECT_F R(float x, float y, float w, float h) { return {x, y, x + w, y + h}; }

ID2D1SolidColorBrush* Br(UINT32 c, float a = 1) {
    g_br->SetColor(D2D1::ColorF(c, a));
    return g_br.Get();
}
void Box(D2D1_RECT_F r, float rad, UINT32 c, float a = 1) { g_rt->FillRoundedRectangle({r, rad, rad}, Br(c, a)); }
void Frame(D2D1_RECT_F r, float rad, UINT32 c, float a = 1) {
    g_rt->DrawRoundedRectangle({{r.left + 0.5f, r.top + 0.5f, r.right - 0.5f, r.bottom - 0.5f}, rad, rad}, Br(c, a), 1);
}
void Line(D2D1_POINT_2F a, D2D1_POINT_2F b, UINT32 c, float alpha, float w = 1) { g_rt->DrawLine(a, b, Br(c, alpha), w, g_round.Get()); }

enum Align { Left, Mid, Right };
enum Face { Body, Strong, Display };
void Text(const std::wstring& s, D2D1_RECT_F r, float size, UINT32 c, Face face = Body, Align al = Left, float a = 1, bool wrap = false) {
    auto& f = g_fonts[(int)(size * 10) * 4 + face];
    if (!f) {
        g_dw->CreateTextFormat(face == Display ? L"Bahnschrift" : L"Segoe UI", nullptr, face == Body ? DWRITE_FONT_WEIGHT_NORMAL : DWRITE_FONT_WEIGHT_SEMI_BOLD,
                               DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"en", &f);
        if (!f) return;
    }
    f->SetTextAlignment(al == Left ? DWRITE_TEXT_ALIGNMENT_LEADING : al == Mid ? DWRITE_TEXT_ALIGNMENT_CENTER : DWRITE_TEXT_ALIGNMENT_TRAILING);
    f->SetParagraphAlignment(wrap ? DWRITE_PARAGRAPH_ALIGNMENT_NEAR : DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    f->SetWordWrapping(wrap ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);
    g_rt->DrawTextW(s.c_str(), (UINT32)s.size(), f.Get(), r, Br(c, a));
}
// Moves smoothly to the wanted value, at the same speed on any frame rate.
float Ease(int key, float want, float speed = 13) {
    auto it = g_anim.find(key);
    if (it == g_anim.end() || g_calm) return g_anim[key] = want;
    it->second += (want - it->second) * (1 - std::exp(-(float)g_dt * speed));
    if (std::fabs(want - it->second) < 0.003f) it->second = want;
    else g_moving = true;
    return it->second;
}
float Hover(Id id) { return Ease(100 + id, g_hot == id ? 1.0f : 0.0f, 18); }
void Hit(Id id, D2D1_RECT_F r, float rad = 10) {
    g_items.push_back({id, r});
    if (g_keys && g_focus == id) g_rt->DrawRoundedRectangle({{r.left - 3, r.top - 3, r.right + 3, r.bottom + 3}, rad + 3, rad + 3}, Br(cText, 0.9f), 1.5f);
}

// --------------------------------- the picture: glasses and the screen in space

struct P3 { float x, y, z; };
P3 operator+(P3 a, P3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
P3 operator-(P3 a, P3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
P3 operator*(P3 a, float k) { return {a.x * k, a.y * k, a.z * k}; }
float Dot(P3 a, P3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
P3 Cross(P3 a, P3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
P3 Unit(P3 a) { return a * (1 / std::sqrt(Dot(a, a))); }
P3 Turn(P3 p, float yaw, float pitch) {  // positive yaw looks left, positive pitch looks up; forward is -z
    float c = std::cos(pitch), s = std::sin(pitch);
    p = {p.x, p.y * c - p.z * s, p.y * s + p.z * c};
    c = std::cos(yaw); s = std::sin(yaw);
    return {p.x * c + p.z * s, p.y, -p.x * s + p.z * c};
}
struct Camera {
    P3 at, right, up, fwd;
    float cx, cy, f;
    Camera(P3 from, P3 to, float x, float y, float focal) : at(from), cx(x), cy(y), f(focal) {
        fwd = Unit(to - from);
        right = Unit(Cross(fwd, {0, 1, 0}));
        up = Cross(right, fwd);
    }
    float Depth(P3 p) const { return Dot(p - at, fwd); }
    D2D1_POINT_2F operator()(P3 p) const {
        P3 d = p - at;
        float z = std::max(0.05f, Dot(d, fwd));
        return {cx + f * Dot(d, right) / z, cy - f * Dot(d, up) / z};
    }
};
ComPtr<ID2D1PathGeometry> Shape(const std::vector<D2D1_POINT_2F>& p) {
    ComPtr<ID2D1PathGeometry> g;
    ComPtr<ID2D1GeometrySink> s;
    if (FAILED(g_d2d->CreatePathGeometry(&g)) || FAILED(g->Open(&s))) return nullptr;
    s->BeginFigure(p[0], D2D1_FIGURE_BEGIN_FILLED);
    s->AddLines(p.data() + 1, (UINT32)p.size() - 1);
    s->EndFigure(D2D1_FIGURE_END_CLOSED);
    s->Close();
    return g;
}

float SizePos() { return (float)(std::log(g_sh->set.scale / kScaleMin) / std::log(kScaleMax / kScaleMin)); }
float DistPos() { return (float)(std::log(g_sh->set.distance / kDistMin) / std::log(kDistMax / kDistMin)); }

// The picture follows the real settings, and the real head while the screen is running.
void Scene(float open, bool on, bool running) {
    const float t = (float)g_clock;
    float yaw = 0.34f * std::sin(t * 0.7f), pitch = 0.07f * std::sin(t * 0.47f);
    if (g_calm) yaw = 0.2f, pitch = 0;
    if (running && g_sh->status.tracking) { yaw = g_sh->status.yaw; pitch = g_sh->status.pitch; }
    yaw = Ease(201, std::clamp(yaw, -1.2f, 1.2f), 16);
    pitch = Ease(202, std::clamp(pitch, -0.6f, 0.6f), 16);
    float lit = Ease(203, running ? 1.0f : 0.0f, 3.2f);     // the screen unfolds
    float wake = Ease(204, on ? 1.0f : 0.0f, 5);            // the lenses light up
    float follow = Ease(205, g_sh->set.locked ? 0.0f : 1.0f, 9);
    float size = Ease(206, (float)g_sh->set.scale.load(), 14);
    float dist = Ease(207, 1.5f + 1.5f * DistPos(), 14);

    Camera cam({-1.75f, 1.05f, 2.75f}, {0.1f, 0.05f, -0.9f}, 520 - 150 * open, 236, 560);

    // Floor
    auto floorLine = [&](P3 a, P3 b) {
        P3 m = (a + b) * 0.5f;
        float r = std::sqrt(m.x * m.x + (m.z + 1.6f) * (m.z + 1.6f));
        float alpha = 0.34f * std::max(0.0f, 1 - r / 5.2f);
        if (alpha > 0.01f && cam.Depth(a) > 0.3f && cam.Depth(b) > 0.3f) Line(cam(a), cam(b), 0x6F9199, alpha);
    };
    for (int i = -10; i <= 10; i++)
        for (int k = -10; k < 10; k++) {
            float a = i * 0.5f, b = k * 0.5f, z = -1.6f;
            floorLine({a, -0.95f, b + z}, {a, -0.95f, b + 0.5f + z});
            floorLine({b, -0.95f, a + z}, {b + 0.5f, -0.95f, a + z});
        }

    // Screen
    const float hw = dist * 0.47f * size, hh = hw * 0.5625f, unfold = 1 - (1 - lit) * (1 - lit) * (1 - lit);
    auto place = [&](float u, float v) { return Turn({u * hw, v * hh, -dist}, yaw * follow, pitch * follow); };
    auto quad = [&](float x0, float y0, float x1, float y1) {
        return Shape({cam(place(x0, y1)), cam(place(x1, y1)), cam(place(x1, y0)), cam(place(x0, y0))});
    };
    D2D1_POINT_2F mid = cam(place(0, 0)), edge = cam(place(1, 0));
    if (lit > 0) {
        float rad = std::fabs(edge.x - mid.x) * 2.3f;
        g_glow->SetCenter(mid);
        g_glow->SetRadiusX(rad);
        g_glow->SetRadiusY(rad * 0.75f);
        g_glow->SetOpacity(lit);
        g_rt->FillRectangle({0, 0, kW, kH}, g_glow.Get());
    }
    auto outline = quad(-1, -1, 1, 1);
    g_rt->FillGeometry(outline.Get(), Br(cText, 0.05f));
    if (lit > 0) {
        auto part = [&](float x0, float y0, float x1, float y1, UINT32 c, float a) {
            g_rt->FillGeometry(quad(x0, y0 * unfold, x1, y1 * unfold).Get(), Br(c, a * std::min(1.0f, lit * 1.6f)));
        };
        part(-1, -1, 1, 1, 0x21343A, 1);
        part(-1, -1, 1, -0.86f, 0x0F1A1E, 1);                  // taskbar
        for (int i = -2; i <= 2; i++) part(i * 0.09f - 0.028f, -0.965f, i * 0.09f + 0.028f, -0.895f, i ? 0x8FA3A6 : cAccent, 1);
        part(-0.86f, -0.62f, 0.12f, 0.72f, 0xF1E9DC, 1);        // a document
        part(-0.86f, 0.6f, 0.12f, 0.72f, 0xD8CDBB, 1);
        for (int i = 0; i < 6; i++) part(-0.76f, 0.4f - i * 0.16f, i % 3 == 2 ? -0.34f : 0.0f, 0.44f - i * 0.16f, 0x8D8475, 1);
        part(0.24f, 0.06f, 0.86f, 0.72f, cAccent, 1);           // a video
        g_rt->FillGeometry(Shape({cam(place(0.48f, 0.55f * unfold)), cam(place(0.48f, 0.23f * unfold)), cam(place(0.64f, 0.39f * unfold))}).Get(), Br(cInk, lit));
        part(0.24f, -0.62f, 0.86f, -0.06f, 0x35505A, 1);
        for (int i = 0; i < 5; i++) part(0.32f + i * 0.1f, -0.54f, 0.38f + i * 0.1f, -0.44f + 0.07f * ((i * 3) % 5), 0x9FD0C8, 1);
    }
    g_rt->DrawGeometry(outline.Get(), Br(running ? cText : cDim, 0.4f + 0.45f * lit), 1.3f);

    // Lines of sight; while connecting, light runs along them
    P3 eye = Turn({0, 0, -0.1f}, yaw, pitch);
    for (int i = 0; i < 4; i++) {
        P3 c = place(i & 1 ? 1.0f : -1.0f, i & 2 ? 1.0f : -1.0f);
        Line(cam(eye), cam(c), cAccent, 0.10f + 0.22f * wake - 0.14f * lit);
        if (on && !running && !g_calm)
            for (float d : {0.0f, 0.5f}) {
                float k = t * 0.8f + d;
                k -= std::floor(k);
                D2D1_POINT_2F p = cam(eye + (c - eye) * k);
                g_rt->FillEllipse({p, 2.4f, 2.4f}, Br(cAccentHot, std::sin(k * 3.14f)));
            }
    }

    // Glasses
    auto g = [&](float x, float y, float z) { return cam(Turn({x, y, z}, yaw, pitch)); };
    for (float s : {1.0f, -1.0f}) {
        Line(g(s * 0.5f, 0.07f, 0), g(s * 0.47f, 0.06f, 0.8f), 0x2B3B40, 1, 8);
        Line(g(s * 0.47f, 0.06f, 0.8f), g(s * 0.46f, -0.08f, 1.02f), 0x2B3B40, 1, 8);
        Line(g(s * 0.5f, 0.085f, 0), g(s * 0.47f, 0.075f, 0.8f), 0x7C9298, 0.8f, 1.4f);
        std::vector<D2D1_POINT_2F> lens;
        for (int i = 0; i < 36; i++) {
            float a = i * 6.2832f / 36, c = std::cos(a), n = std::sin(a);
            auto pw = [](float v) { return (v < 0 ? -1 : 1) * std::pow(std::fabs(v), 0.55f); };
            lens.push_back(g(s * 0.265f + 0.225f * pw(c), 0.15f * pw(n) - 0.012f * s * c, 0));
        }
        auto shape = Shape(lens);
        g_rt->FillGeometry(shape.Get(), Br(0x0C1417, 0.92f));
        g_rt->FillGeometry(shape.Get(), Br(cAccent, 0.42f * wake));
        g_rt->DrawGeometry(shape.Get(), Br(0x3A4E54), 5);
        g_rt->DrawGeometry(shape.Get(), Br(0x9DB4B9, 0.7f), 1.2f);
    }
    Line(g(-0.05f, 0.05f, 0), g(0.05f, 0.05f, 0), 0x3A4E54, 1, 7);
}

// ------------------------------------------------------------------- texts

struct Words { UINT32 color; const wchar_t *title, *sub; };
Words StatusText() {
    switch (g_sh->status.state) {
        case State::Off: break;
        case State::WaitGlasses: return {cAmber, L"Plug in your glasses", L"Connect them to the laptop with the USB-C cable."};
        case State::Connecting: return {cAmber, L"Waking up the glasses", L"This takes a few seconds. Your screens may blink."};
        case State::Busy: return {cAmber, L"The glasses are busy", L"Close SpaceWalker and Liquid. The screen will start as soon as the glasses are free."};
        case State::OtherGlasses: return {cAmber, L"New glasses", L"So far the app starts only with the VITURE Luma Ultra it was tested on."};
        case State::NoDisplay: return {cRed, L"No picture in the glasses", L"Windows can't see their display. Unplug the cable and plug it in again."};
        case State::NoLaptop: return {cRed, L"Laptop screen not found", L"Press Win+P and choose Extend."};
        case State::Failed: return {cRed, L"That didn't work", L"Trying again. Details are in log.txt."};
        case State::Running:
            if (!g_sh->status.tracking) return {cAmber, L"No head tracking", L"Press Stop, close other apps for the glasses, then launch again."};
            if (g_sh->status.unstable) return {cAmber, L"Learning your room", L"The cameras need light and things to look at. Look around slowly."};
            if (!g_sh->set.locked) return {cGreen, L"Your screen is live", L"It moves together with your head."};
            return {cGreen, L"Your screen is live", L"It stays in place while you move."};
    }
    return {cDim, L"Your laptop screen, in space", L"Put on the glasses and press Launch."};
}

// ---------------------------------------------------------------- controls

constexpr const wchar_t* kAuthorUrl = L"https://github.com/Arslan-95";

// Text that opens the author's page. The underline shows on hover.
void Link(Id id, const wchar_t* s, float x, float y, float h, float size, UINT32 c, Face face, bool right, float a = 1) {
    if (a <= 0) return;
    Text(s, R(right ? x - 300 : x, y, 300, h), size, c, face, right ? Right : Left, a);
    ComPtr<IDWriteTextLayout> l;
    DWRITE_TEXT_METRICS m{};
    if (FAILED(g_dw->CreateTextLayout(s, (UINT32)wcslen(s), g_fonts[(int)(size * 10) * 4 + face].Get(), 300, h, &l)) || FAILED(l->GetMetrics(&m))) return;
    float x0 = right ? x - m.width : x, base = y + h / 2 + size * 0.62f;
    Line({x0, base}, {x0 + m.width, base}, c, a * Hover(id));
    if (a > 0.5f) Hit(id, R(x0 - 4, y, m.width + 8, h), 6);
}

void Toggle(Id id, float x, float y, bool on) {
    float k = Ease(id, on ? 1.0f : 0.0f, 16);
    D2D1_RECT_F r = R(x, y, 44, 26);
    Box(r, 13, cField);
    Box(r, 13, cHot, Hover(id));
    Box(r, 13, cAccent, k);
    g_rt->FillEllipse({{x + 13 + 18 * k, y + 13}, 8.5f, 8.5f}, Br(k > 0.5f ? cInk : cText));
    Hit(id, r, 13);
}
void Segment(Id id, float x, float y, float w, const wchar_t* a, const wchar_t* b, bool second) {
    D2D1_RECT_F r = R(x, y, w, 40);
    Box(r, 11, cField);
    Box(r, 11, cHot, 0.6f * Hover(id));
    float k = Ease(id, second ? 1.0f : 0.0f, 16), half = w / 2;
    Box(R(x + 4 + (half - 4) * k, y + 4, half - 4, 32), 8, cText);
    Text(a, R(x, y, half, 40), 14, k < 0.5f ? cInk : cDim, Strong, Mid);
    Text(b, R(x + half, y, half, 40), 14, k < 0.5f ? cDim : cInk, Strong, Mid);
    Hit(id, r, 11);
}
constexpr float kSlX = kW - kPanelW + 28, kSlW = kPanelW - 56;
void Slider(Id id, float dx, float y, const wchar_t* name, const std::wstring& value, float pos, bool enabled) {
    float a = Ease(id + 50, enabled ? 1.0f : 0.35f), x = kSlX + dx;
    Text(name, R(x, y, 150, 22), 14, cText, Body, Left, a);
    Text(value, R(x + 110, y, kSlW - 110, 22), 14, cText, Display, Right, a);
    float cy = y + 36, px = x + kSlW * std::clamp(pos, 0.0f, 1.0f);
    Box(R(x, cy - 2, kSlW, 4), 2, cField, a);
    Box(R(x, cy - 2, px - x, 4), 2, cAccent, a);
    float rad = 7.5f + 2 * (g_drag == id ? 1.0f : Hover(id)) * (enabled ? 1 : 0);
    g_rt->FillEllipse({{px, cy}, rad, rad}, Br(enabled ? cText : 0x6A7879));
    if (enabled) Hit(id, R(x - 8, cy - 14, kSlW + 16, 28));
}

void Panel(float open) {
    if (open <= 0) return;
    float dx = (1 - open) * (kPanelW + 10), x = kW - kPanelW + dx, in = x + 28;
    g_rt->FillRectangle(R(x, 0, kPanelW + 10, kH), Br(cPanel));
    Line({x + 0.5f, 0}, {x + 0.5f, kH}, cLine, 1);
    Hit(PanelBack, R(x, 0, kPanelW, kH));  // clicks on the panel do not reach what is under it
    g_items.back().r.left += 0.5f;
    Text(L"Settings", R(in, 58, 200, 32), 22, cText, Display);

    Segment(Dof, in, 104, kSlW, L"6DoF", L"3DoF", !g_sh->set.sixDof);
    Text(g_sh->set.sixDof ? L"Turning, leaning and walking" : L"Turning your head only", R(in, 147, kSlW, 20), 12.5f, cDim);
    Segment(Mode, in, 178, kSlW, L"Pinned", L"Follows you", !g_sh->set.locked);
    Text(g_sh->set.locked ? L"The screen stays in one place" : L"The screen moves with your head", R(in, 221, kSlW, 20), 12.5f, cDim);

    wchar_t t[32];
    swprintf_s(t, L"%.0f%%", g_sh->set.scale * 100);
    Slider(Size, dx, 254, L"Size", t, SizePos(), true);
    swprintf_s(t, L"%.1f m", g_sh->set.distance.load());
    Slider(Dist, dx, 312, L"Distance", t, DistPos(), g_sh->set.sixDof && g_sh->set.locked);

    Line({in, 376}, {in + kSlW, 376}, cLine, 1);
    Text(L"Less blur", R(in, 388, 200, 22), 14, cText);
    Text(L"Sharper motion, dimmer picture", R(in, 409, 212, 18), 12.5f, cDim);
    Toggle(Sharp, in + kSlW - 44, 394, g_sh->set.sharp);
    Text(L"Motion prediction", R(in, 440, 200, 22), 14, cText);
    Text(L"Keeps up with quick turns", R(in, 461, 212, 18), 12.5f, cDim);
    Toggle(Predict, in + kSlW - 44, 446, g_sh->set.predict);
    Text(L"Settings are saved automatically", R(in, 500, kSlW, 20), 12, cDim, Body, Left, 0.8f);
}

void IconButton(Id id, float x, float y) {
    D2D1_RECT_F r = R(x, y, 36, 32);
    Box(r, 9, id == Close ? 0x8E3030 : cHot, Hover(id));
    float cx = x + 18, cy = y + 16;
    if (id == Minimize) Line({cx - 5, cy}, {cx + 5, cy}, cText, 0.9f, 1.3f);
    if (id == Close) { Line({cx - 4.5f, cy - 4.5f}, {cx + 4.5f, cy + 4.5f}, cText, 0.9f, 1.3f); Line({cx - 4.5f, cy + 4.5f}, {cx + 4.5f, cy - 4.5f}, cText, 0.9f, 1.3f); }
    Hit(id, r, 9);
}

void Paint() {
    if (!g_rt) {
        RECT rc;
        GetClientRect(g_wnd, &rc);
        auto props = D2D1::RenderTargetProperties();
        props.dpiX = props.dpiY = g_dpi;
        if (FAILED(g_d2d->CreateHwndRenderTarget(props, D2D1::HwndRenderTargetProperties(g_wnd, D2D1::SizeU(rc.right, rc.bottom)), &g_rt))) return;
        g_rt->CreateSolidColorBrush(D2D1::ColorF(0), &g_br);
        g_rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        ComPtr<ID2D1GradientStopCollection> st;
        D2D1_GRADIENT_STOP sky[2] = {{0, D2D1::ColorF(cTop)}, {1, D2D1::ColorF(cBottom)}};
        g_rt->CreateGradientStopCollection(sky, 2, &st);
        g_rt->CreateLinearGradientBrush({{0, 0}, {0, kH}}, st.Get(), &g_sky);
        D2D1_GRADIENT_STOP glow[3] = {{0, D2D1::ColorF(cAccent, 0.34f)}, {0.45f, D2D1::ColorF(cAccent, 0.12f)}, {1, D2D1::ColorF(cAccent, 0)}};
        g_rt->CreateGradientStopCollection(glow, 3, st.ReleaseAndGetAddressOf());
        g_rt->CreateRadialGradientBrush(D2D1::RadialGradientBrushProperties({0, 0}, {0, 0}, 1, 1), st.Get(), &g_glow);
        if (!g_br || !g_sky || !g_glow) { g_rt.Reset(); return; }
    }
    static double last = 0;
    double now = GetTickCount64() / 1000.0;
    g_dt = std::clamp(now - last, 0.001, 0.05);
    last = now;
    g_clock += g_dt;

    const bool on = ScreenIsOn(), running = on && g_sh->status.state == State::Running;
    g_items.clear();
    g_moving = false;
    float open = Ease(208, g_panel ? 1.0f : 0.0f, 12);
    g_rt->BeginDraw();
    g_rt->FillRectangle({0, 0, kW, kH}, g_sky.Get());
    Scene(open, on, running);

    Text(L"Viture Desktop", R(40, 26, 300, 28), 22, cText, Display);
    Link(Author, L"by Arslan-95", 40, 52, 22, 14, g_hot == Author ? cAccentHot : cAccent, Strong, false);

    // State
    Words w = StatusText();
    if (!on) w = {cDim, L"Your laptop screen, in space", L"Put on the glasses and press Launch."};
    g_rt->FillEllipse({{45, 351}, 4.5f, 4.5f}, Br(w.color));
    Text(w.title, R(60, 334, 400, 34), 25, cText, Display);
    Text(w.sub, R(40, 372, 380, 44), 14.5f, cDim, Body, Left, 1, true);

    // Launch / Stop
    float k = Ease(209, on ? 1.0f : 0.0f, 12), hot = Hover(Launch);
    D2D1_RECT_F b = R(40, 424, 176, 56);
    Box(b, 15, cAccent, 1 - k);
    Box(b, 15, cAccentHot, hot * (1 - k));
    Box(b, 15, cField, k);
    Box(b, 15, cHot, hot * k);
    if (k > 0.5f) Frame(b, 15, cAccent, k);
    UINT32 ink = k < 0.5f ? cInk : cText;
    if (k < 0.5f) g_rt->FillGeometry(Shape({{72, 443}, {72, 461}, {87, 452}}).Get(), Br(ink));
    else Box(R(72, 445, 14, 14), 3, cAccent);
    Text(!on ? L"Launch" : running ? L"Stop" : L"Cancel", R(100, 423, 110, 56), 20, ink, Display);
    Hit(Launch, b, 15);

    // Center and numbers appear when the screen is running
    float r = Ease(210, running ? 1.0f : 0.0f, 8);
    if (r > 0) {
        b = R(226 - 14 * (1 - r), 424, 132, 56);
        Box(b, 15, cField, r);
        Box(b, 15, cHot, Hover(Center) * r);
        Text(L"Recenter", R(b.left, 429, 132, 26), 16, cText, Display, Mid, r);
        Text(L"Ctrl + Alt + R", R(b.left, 452, 132, 18), 12, cDim, Body, Mid, r);
        if (running) Hit(Center, b, 15);
        const bool dark = g_sh->set.dark;
        float dk = Ease(211, dark ? 1.0f : 0.0f, 14);
        b = R(368 - 28 * (1 - r), 424, 144, 56);
        Box(b, 15, cField, r);
        Box(b, 15, cHot, Hover(Dark) * r);
        Box(b, 15, cText, dk * r);
        Text(L"Laptop screen", R(b.left, 429, 144, 26), 16, dk < 0.5f ? cText : cInk, Display, Mid, r);
        Text(dark ? L"Off · Ctrl + Alt + D" : L"On · Ctrl + Alt + D", R(b.left, 452, 144, 18), 12, dk < 0.5f ? cDim : 0x4A4038, Body, Mid, r);
        if (running) Hit(Dark, b, 15);
        float a = r * (1 - open);
        wchar_t v[3][32] = {L"–", L"–", L"–"};
        if (g_sh->status.fps > 0) {
            swprintf_s(v[0], L"%.0f", g_sh->status.fps.load());
            swprintf_s(v[1], L"%u", g_sh->status.missed.load());
            if (g_sh->status.latencyMs > 0) swprintf_s(v[2], L"%.0f ms", g_sh->status.latencyMs.load());
        }
        const wchar_t* names[3] = {L"frames/s", L"dropped", L"delay"};
        if (a > 0)
            for (int i = 0; i < 3; i++) {
                float x = 556 + i * 84.0f;
                Text(v[i], R(x, 428, 84, 28), 22, cText, Display, Right, a);
                Text(names[i], R(x, 455, 84, 18), 12.5f, cDim, Body, Right, a);
            }
    }

    // Bottom line
    D2D1_RECT_F q = R(32, 496, 74, 28);
    Box(q, 8, cHot, Hover(Quit));
    Text(L"Quit app", q, 13, cDim, Body, Mid);
    Hit(Quit, q, 8);
    Text(L"The × button only hides it next to the clock", R(118, 496, 300, 28), 12.5f, cDim, Body, Left, 0.8f);
    Link(MadeBy, L"Made by Arslan-95", kW - 40, 496, 28, 13, g_hot == MadeBy ? cText : cDim, Body, true, 1 - open);

    Panel(open);

    // Top buttons, above the panel
    D2D1_RECT_F s = R(kW - 206, 14, 106, 32);
    float so = g_panel ? 1.0f : Hover(Gear);
    Box(s, 9, cField);
    Box(s, 9, cHot, so);
    Text(g_panel ? L"Done" : L"Settings", s, 13.5f, cText, Strong, Mid);
    Hit(Gear, s, 9);
    IconButton(Minimize, kW - 88, 14);
    IconButton(Close, kW - 48, 14);

    if (g_rt->EndDraw() == D2DERR_RECREATE_TARGET) { g_rt.Reset(); g_br.Reset(); g_sky.Reset(); g_glow.Reset(); }

    // Idle animation only while the window is being used, and slower while the glasses need the GPU.
    bool alive = !g_calm && GetForegroundWindow() == g_wnd;
    if (g_moving && !running) SetTimer(g_wnd, T_ANIM, 15, nullptr);
    else if (g_moving || alive) SetTimer(g_wnd, T_ANIM, running ? 30 : 15, nullptr);
    else KillTimer(g_wnd, T_ANIM);
}
void Redraw() { InvalidateRect(g_wnd, nullptr, FALSE); }

// ----------------------------------------------------------------- settings

void Load() {
    auto num = [](const wchar_t* k, double def, double lo, double hi) {
        wchar_t b[32];
        GetPrivateProfileStringW(L"screen", k, L"", b, 32, g_ini.c_str());
        double v = *b ? _wtof(b) : def;
        return v >= lo && v <= hi ? v : def;
    };
    g_sh->set.sixDof = num(L"6dof", 1, 0, 1) != 0;
    g_sh->set.locked = num(L"pinned", 1, 0, 1) != 0;
    g_sh->set.sharp = num(L"less_blur", 1, 0, 1) != 0;
    g_sh->set.predict = num(L"prediction", 1, 0, 1) != 0;
    g_sh->set.scale = num(L"size", 1, kScaleMin, kScaleMax);
    g_sh->set.distance = num(L"distance", 2, kDistMin, kDistMax);
    g_told = num(L"tray_hint_shown", 0, 0, 1) != 0;
}
std::wstring Snapshot() {
    wchar_t b[128];
    swprintf_s(b, L"%d %d %d %d %.3f %.3f %d", (int)g_sh->set.sixDof, (int)g_sh->set.locked, (int)g_sh->set.sharp, (int)g_sh->set.predict, g_sh->set.scale.load(), g_sh->set.distance.load(), (int)g_told);
    return b;
}
std::wstring g_saved;
void Save() {
    std::wstring now = Snapshot();
    if (now == g_saved) return;
    g_saved = now;
    auto put = [](const wchar_t* k, double v) {
        wchar_t b[32];
        swprintf_s(b, L"%.3g", v);
        WritePrivateProfileStringW(L"screen", k, b, g_ini.c_str());
    };
    put(L"6dof", g_sh->set.sixDof);
    put(L"pinned", g_sh->set.locked);
    put(L"less_blur", g_sh->set.sharp);
    put(L"prediction", g_sh->set.predict);
    put(L"size", g_sh->set.scale);
    put(L"distance", g_sh->set.distance);
    put(L"tray_hint_shown", g_told);
}

// -------------------------------------------------------- icon by the clock

void TrayAdd() {
    g_tray.cbSize = sizeof g_tray;
    g_tray.hWnd = g_wnd;
    g_tray.uID = 1;
    g_tray.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP | NIF_SHOWTIP;
    g_tray.uCallbackMessage = WM_APP_TRAY;
    if (!g_tray.hIcon)
        g_tray.hIcon = (HICON)LoadImageW(g_inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);
    wcscpy_s(g_tray.szTip, L"Viture Desktop By Arslan-95");
    Shell_NotifyIconW(NIM_ADD, &g_tray);
    g_tray.uVersion = NOTIFYICON_VERSION_4;
    Shell_NotifyIconW(NIM_SETVERSION, &g_tray);
}
void TrayTip() {
    std::wstring tip = std::wstring(L"Viture Desktop: ") + (ScreenIsOn() ? StatusText().title : L"off");
    if (tip == g_tray.szTip) return;
    wcsncpy_s(g_tray.szTip, tip.c_str(), _TRUNCATE);
    g_tray.uFlags = NIF_TIP | NIF_SHOWTIP;
    Shell_NotifyIconW(NIM_MODIFY, &g_tray);
}
void Show() {
    ShowWindow(g_wnd, IsIconic(g_wnd) ? SW_RESTORE : SW_SHOW);
    SetForegroundWindow(g_wnd);
    SetTimer(g_wnd, T_REFRESH, 500, nullptr);
    Redraw();
}
void HideToTray() {
    ShowWindow(g_wnd, SW_HIDE);
    if (g_told) return;
    g_told = true;
    g_tray.uFlags = NIF_INFO;
    wcscpy_s(g_tray.szInfoTitle, L"Viture Desktop is still running");
    wcscpy_s(g_tray.szInfo, L"Click this icon to open the window. Right-click it to quit.");
    g_tray.dwInfoFlags = NIIF_NONE;
    Shell_NotifyIconW(NIM_MODIFY, &g_tray);
}
void DoQuit() {
    ShowWindow(g_wnd, SW_HIDE);
    Shell_NotifyIconW(NIM_DELETE, &g_tray);
    Save();
    DestroyWindow(g_wnd);
}
void TrayMenu(int x, int y) {
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, 1, L"Open");
    AppendMenuW(m, MF_STRING | (g_sh->status.state == State::Running ? 0 : MF_GRAYED), 2, L"Recenter");
    AppendMenuW(m, MF_STRING | (g_sh->status.state == State::Running ? 0 : MF_GRAYED), 5, g_sh->set.dark ? L"Turn laptop screen on" : L"Turn laptop screen off");
    AppendMenuW(m, MF_STRING, 3, ScreenIsOn() ? L"Stop" : L"Launch");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, 4, L"Quit");
    SetMenuDefaultItem(m, 1, FALSE);
    SetForegroundWindow(g_wnd);  // otherwise the menu does not close on a click elsewhere
    int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, x, y, 0, g_wnd, nullptr);
    DestroyMenu(m);
    if (cmd == 1) Show();
    if (cmd == 2) g_sh->set.recenter++;
    if (cmd == 5) g_sh->set.dark = !g_sh->set.dark;
    if (cmd == 3) ScreenOn(!ScreenIsOn());
    if (cmd == 4) DoQuit();
}

// ------------------------------------------------------------------- input

void Activate(Id id) {
    switch (id) {
        case Launch: ScreenOn(!ScreenIsOn()); break;
        case Author:
        case MadeBy: ShellExecuteW(g_wnd, L"open", kAuthorUrl, nullptr, nullptr, SW_SHOWNORMAL); break;
        case Gear: g_panel = !g_panel; break;
        case Minimize: ShowWindow(g_wnd, SW_MINIMIZE); return;
        case Close: HideToTray(); return;
        case Center: g_sh->set.recenter++; break;
        case Dark: g_sh->set.dark = !g_sh->set.dark; break;
        case Dof: g_sh->set.sixDof = !g_sh->set.sixDof; break;
        case Mode: g_sh->set.locked = !g_sh->set.locked; break;
        case Sharp: g_sh->set.sharp = !g_sh->set.sharp; break;
        case Predict: g_sh->set.predict = !g_sh->set.predict; break;
        case Quit: DoQuit(); return;
        default: break;
    }
    Redraw();
}
void SetSlider(Id id, float pos) {
    pos = std::clamp(pos, 0.0f, 1.0f);
    if (id == Size) {
        double v = kScaleMin * std::pow(kScaleMax / kScaleMin, pos);
        g_sh->set.scale = std::fabs(v - 1) < 0.03 ? 1.0 : v;  // 100% is the sharpest, make it easy to hit
    }
    if (id == Dist) g_sh->set.distance = kDistMin * std::pow(kDistMax / kDistMin, pos);
    Redraw();
}
Id At(LPARAM l, float* x = nullptr) {
    float px = GET_X_LPARAM(l) * 96 / g_dpi, py = GET_Y_LPARAM(l) * 96 / g_dpi;
    if (x) *x = px;
    for (size_t n = g_items.size(); n-- > 0;) {  // the last drawn is on top
        auto& i = g_items[n];
        if (px >= i.r.left && px < i.r.right && py >= i.r.top && py < i.r.bottom) return i.id == PanelBack ? None : i.id;
    }
    return None;
}
void Key(WPARAM k) {
    if (k == VK_TAB) {
        std::vector<Id> ids;
        for (auto& i : g_items) {
            bool inPanel = i.id >= Dof && i.id <= Predict;
            if (i.id != PanelBack && (g_panel ? inPanel || i.id == Gear : !inPanel)) ids.push_back(i.id);
        }
        std::sort(ids.begin(), ids.end());
        if (ids.empty()) return;
        auto it = std::find(ids.begin(), ids.end(), g_focus);
        int n = (int)ids.size(), at = it == ids.end() ? (GetKeyState(VK_SHIFT) < 0 ? 0 : -1) : (int)(it - ids.begin());
        g_focus = ids[(at + (GetKeyState(VK_SHIFT) < 0 ? n - 1 : 1)) % n];
        g_keys = true;
    } else if (k == VK_ESCAPE) {
        if (g_panel) g_panel = false;
        else HideToTray();
    } else if ((k == VK_SPACE || k == VK_RETURN) && g_keys) {
        Activate(g_focus);
        return;
    } else if ((k == VK_LEFT || k == VK_RIGHT) && g_keys) {
        float d = k == VK_LEFT ? -0.05f : 0.05f;
        if (g_focus == Size) SetSlider(Size, SizePos() + d);
        else if (g_focus == Dist) SetSlider(Dist, DistPos() + d);
        else if (g_focus == Dof || g_focus == Mode) Activate(g_focus);
    } else return;
    Redraw();
}

SIZE WindowSize() { return {(LONG)std::lround(kW * g_dpi / 96), (LONG)std::lround(kH * g_dpi / 96)}; }

LRESULT CALLBACK Proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == g_taskbar && g_taskbar) { TrayAdd(); return 0; }  // Explorer restarted
    switch (m) {
        case WM_PAINT: {
            PAINTSTRUCT ps;
            BeginPaint(h, &ps);
            Paint();
            EndPaint(h, &ps);
            return 0;
        }
        case WM_ERASEBKGND: return 1;
        case WM_ACTIVATE: Redraw(); break;
        case WM_NCHITTEST: {  // the empty top of the window moves it
            POINT p{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
            ScreenToClient(h, &p);
            return p.y * 96 / g_dpi < 60 && At(MAKELPARAM(p.x, p.y)) == None ? HTCAPTION : HTCLIENT;
        }
        case WM_SIZE:
            if (g_rt) g_rt->Resize(D2D1::SizeU(LOWORD(l), HIWORD(l)));
            return 0;
        case WM_DPICHANGED: {
            g_dpi = LOWORD(w);
            g_rt.Reset();
            g_br.Reset();
            g_sky.Reset();
            g_glow.Reset();
            auto* r = (RECT*)l;
            SIZE s = WindowSize();
            SetWindowPos(h, nullptr, r->left, r->top, s.cx, s.cy, SWP_NOZORDER | SWP_NOACTIVATE);
            Redraw();
            return 0;
        }
        case WM_MOUSEMOVE: {
            float x;
            Id id = At(l, &x);
            if (g_drag != None) { SetSlider(g_drag, (x - kSlX) / kSlW); return 0; }
            if (id != g_hot) {
                g_hot = id;
                TRACKMOUSEEVENT t{sizeof t, TME_LEAVE, h, 0};
                TrackMouseEvent(&t);
                Redraw();
            }
            return 0;
        }
        case WM_MOUSELEAVE: g_hot = None; Redraw(); return 0;
        case WM_LBUTTONDOWN: {
            float x;
            Id id = At(l, &x);
            g_keys = false;
            g_focus = id;
            if (id == Size || id == Dist) {
                g_drag = id;
                SetCapture(h);
                SetSlider(id, (x - kSlX) / kSlW);
            } else if (id != None) Activate(id);
            return 0;
        }
        case WM_LBUTTONUP: if (g_drag != None) ReleaseCapture(); return 0;
        case WM_CAPTURECHANGED: g_drag = None; Redraw(); return 0;
        case WM_SETCURSOR:
            if (LOWORD(l) == HTCLIENT) { SetCursor(LoadCursorW(nullptr, g_hot == None ? IDC_ARROW : IDC_HAND)); return TRUE; }
            break;
        case WM_KEYDOWN: Key(w); return 0;
        case WM_TIMER:
            if (w == T_REFRESH) {
                // The laptop screen is off and the picture has stopped: start again, which brings the screen back.
                static unsigned beat = 0;
                static ULONGLONG alive = 0;
                if (!g_sh->status.dark || beat != g_sh->status.beat) {
                    beat = g_sh->status.beat;
                    alive = GetTickCount64();
                } else if (GetTickCount64() - alive > 8000) {
                    alive = GetTickCount64();
                    ScreenRestart(true);
                }
                TrayTip();
                if (IsWindowVisible(h) && !IsIconic(h)) Redraw();
            }
            if (w == T_ANIM) Redraw();
            if (w == T_SAVE) Save();
            if (w == T_DEVICES) {
                KillTimer(h, T_DEVICES);
                if (g_sh->status.state == State::Running && !GlassesPlugged()) ScreenRestart();  // unplugged: wait for them again
            }
            return 0;
        case WM_DEVICECHANGE: SetTimer(h, T_DEVICES, 700, nullptr); return TRUE;
        case WM_CLOSE: HideToTray(); return 0;
        case WM_APP_SHOW: Show(); return 0;
        case WM_APP_QUIT: DoQuit(); return 0;
        case WM_APP_TRAY:
            if (LOWORD(l) == NIN_SELECT || LOWORD(l) == NIN_KEYSELECT || LOWORD(l) == NIN_BALLOONUSERCLICK) Show();
            if (LOWORD(l) == WM_CONTEXTMENU) TrayMenu(GET_X_LPARAM(w), GET_Y_LPARAM(w));
            return 0;
        case WM_ENDSESSION: if (w) { Save(); ScreenShutdown(); } return 0;
        case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

}  // namespace

int RunUi(const wchar_t* dir) {
    g_inst = GetModuleHandleW(nullptr);
    g_ini = std::wstring(dir) + L"\\settings.ini";
    Load();
    g_saved = Snapshot();
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, g_d2d.GetAddressOf())) ||
        FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), (IUnknown**)g_dw.GetAddressOf()))) return 1;
    g_taskbar = RegisterWindowMessageW(L"TaskbarCreated");

    WNDCLASSEXW wc{sizeof wc};
    wc.lpfnWndProc = Proc;
    wc.hInstance = g_inst;
    wc.lpszClassName = L"VitureScreenUi";
    wc.hIcon = LoadIconW(g_inst, MAKEINTRESOURCEW(1));
    wc.hIconSm = (HICON)LoadImageW(g_inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);
    RegisterClassExW(&wc);

    // In the middle of the main screen, so it never opens on the glasses.
    MONITORINFO mi{sizeof mi};
    HMONITOR mon = MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY);
    GetMonitorInfoW(mon, &mi);
    g_dpi = (float)GetDpiForSystem();
    SIZE s = WindowSize();
    g_wnd = CreateWindowExW(0, wc.lpszClassName, L"Viture Desktop By Arslan-95", WS_POPUP | WS_SYSMENU | WS_MINIMIZEBOX,
                            (mi.rcWork.left + mi.rcWork.right - s.cx) / 2, (mi.rcWork.top + mi.rcWork.bottom - s.cy) / 2, s.cx, s.cy, nullptr, nullptr, g_inst, nullptr);
    if (!g_wnd) return 1;
    if (UINT d = GetDpiForWindow(g_wnd); d != (UINT)g_dpi) {
        g_dpi = (float)d;
        s = WindowSize();
        SetWindowPos(g_wnd, nullptr, (mi.rcWork.left + mi.rcWork.right - s.cx) / 2, (mi.rcWork.top + mi.rcWork.bottom - s.cy) / 2, s.cx, s.cy, SWP_NOZORDER);
    }
    BOOL dark = TRUE, moves = TRUE;
    DwmSetWindowAttribute(g_wnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof dark);
    DWM_WINDOW_CORNER_PREFERENCE corner = DWMWCP_ROUND;
    DwmSetWindowAttribute(g_wnd, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof corner);
    SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &moves, 0);
    g_calm = !moves;  // Windows setting "Animation effects"
    auto cap = D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND);
    g_d2d->CreateStrokeStyle(cap, nullptr, 0, &g_round);

    g_sh->ui = g_wnd;
    TrayAdd();
    ScreenInit();
    SetTimer(g_wnd, T_SAVE, 2000, nullptr);
    Show();

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    g_sh->ui = nullptr;
    ScreenShutdown();
    return 0;
}

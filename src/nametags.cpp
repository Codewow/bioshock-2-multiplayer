// Name tags above remote players' bodies, drawn by a small Dear ImGui overlay on IDXGISwapChain::Present
// (as BioShock 1's overlay.cpp). BS2 does not show script Canvas text drawn from ShockHUD.PostRender
// (SetPos/DrawText ran with Style 1 and a valid font, nothing appeared), so the overlay draws instead.
//
// The game thread publishes a model each frame (camera + tag points); Present projects and draws it.
// The overlay takes no input: no WndProc hook, ImGui never changes the cursor.
#include "nametags.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <MinHook.h>
#include <wincodec.h>
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")
#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "engine.h"
#include "log.h"
#include "menu.h"
#include "modes.h"
#include "net.h"
#include "puppets.h"

namespace coop {
extern bool g_lockReady;
namespace {
using Present_t = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
Present_t g_origPresent = nullptr;

struct Tag {
    FVector at;
    std::string name;
    uint32_t colour = IM_COL32(255, 230, 120, 255);
    bool always = false;  // any distance, clamped to the screen edge, with the distance (Horde last-enemy markers)
};
struct Model {
    bool valid = false;
    FVector eye{};
    FRotator rot{};
    float fov = 90.f;
    std::vector<Tag> tags;
};
CRITICAL_SECTION g_lock;
Model g_model;

bool g_init = false, g_failed = false;
ID3D11Device* g_device = nullptr;
ID3D11DeviceContext* g_context = nullptr;

bool InitImGui(IDXGISwapChain* swap) {
    DXGI_SWAP_CHAIN_DESC sd{};
    if (FAILED(swap->GetDesc(&sd)) || !sd.OutputWindow) return false;
    if (FAILED(swap->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&g_device)))) return false;
    g_device->GetImmediateContext(&g_context);
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange | ImGuiConfigFlags_NoMouse;
    const bool ok = ImGui_ImplWin32_Init(sd.OutputWindow) && ImGui_ImplDX11_Init(g_device, g_context);
    Log("tags: overlay on window %p (%ux%u): %s", sd.OutputWindow, sd.BufferDesc.Width, sd.BufferDesc.Height,
        ok ? "ready" : "init failed");
    return ok;
}

bool Project(const Model& m, const FVector& p, float w, float h, ImVec2& out, float& dist) {
    constexpr float kU2R = 6.28318530718f / 65536.f;
    int pitchU = m.rot.Pitch & 0xFFFF;
    if (pitchU > 32767) pitchU -= 65536;
    const float pitch = pitchU * kU2R, yaw = (m.rot.Yaw & 0xFFFF) * kU2R;
    const float cp = cosf(pitch), sp = sinf(pitch), cy = cosf(yaw), sy = sinf(yaw);
    const float fwd[3] = {cp * cy, cp * sy, sp}, right[3] = {-sy, cy, 0.f}, up[3] = {-sp * cy, -sp * sy, cp};
    const float d[3] = {p.X - m.eye.X, p.Y - m.eye.Y, p.Z - m.eye.Z};
    const float z = d[0] * fwd[0] + d[1] * fwd[1] + d[2] * fwd[2];
    if (z < 10.f) return false;
    dist = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
    const float x = d[0] * right[0] + d[1] * right[1] + d[2] * right[2];
    const float y = d[0] * up[0] + d[1] * up[1] + d[2] * up[2];
    const float scale = (w * 0.5f) / tanf(m.fov * 0.5f * 3.14159265f / 180.f);
    out = ImVec2(w * 0.5f + x * scale / z, h * 0.5f - y * scale / z);
    return true;
}

struct FeedLine {
    std::string text;
    DWORD at;
};
std::vector<FeedLine> g_feed;  // under g_lock

void Draw() {
    Model m;
    std::vector<FeedLine> feed;
    EnterCriticalSection(&g_lock);
    m = g_model;
    const DWORD now = GetTickCount();
    g_feed.erase(std::remove_if(g_feed.begin(), g_feed.end(), [now](const FeedLine& f) { return now - f.at > 6000; }),
                 g_feed.end());
    feed = g_feed;
    LeaveCriticalSection(&g_lock);
    ImGuiIO& io = ImGui::GetIO();
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    const float fontPx = io.DisplaySize.y >= 700.f ? 18.f : 15.f;
    float fy = 40.f;
    for (const FeedLine& f : feed) {
        const ImVec2 sz = ImGui::GetFont()->CalcTextSizeA(fontPx, FLT_MAX, 0.f, f.text.c_str());
        const ImVec2 p(io.DisplaySize.x - sz.x - 16.f, fy);
        dl->AddRectFilled(ImVec2(p.x - 4, p.y - 2), ImVec2(p.x + sz.x + 4, p.y + sz.y + 2), IM_COL32(0, 0, 0, 150), 3.f);
        dl->AddText(ImGui::GetFont(), fontPx, p, IM_COL32(255, 120, 100, 255), f.text.c_str());
        fy += sz.y + 8.f;
    }
    DrawModesHud();
    DrawMenu();
    DrawSessionBanner();
    if (!m.valid) return;
    for (const Tag& t : m.tags) {
        ImVec2 s;
        float dist = 0.f;
        const bool front = Project(m, t.at, io.DisplaySize.x, io.DisplaySize.y, s, dist);
        if (!t.always && (!front || dist > 4000.f)) continue;
        std::string text = t.name;
        if (t.always) {
            // Behind the camera: mirrored to the bottom edge, so the marker still says which way to turn.
            if (!front) {
                Model back = m;
                back.rot.Yaw += 32768;
                back.rot.Pitch = 0;
                if (!Project(back, t.at, io.DisplaySize.x, io.DisplaySize.y, s, dist)) continue;
                s.x = io.DisplaySize.x - s.x;
                s.y = io.DisplaySize.y - 30.f;
            }
            const float mx = 60.f, my = 40.f;
            s.x = (std::min)((std::max)(s.x, mx), io.DisplaySize.x - mx);
            s.y = (std::min)((std::max)(s.y, my), io.DisplaySize.y - my * 0.5f);
            char d[32];
            snprintf(d, sizeof(d), " %.0f m", dist / 52.5f);
            text += d;
            dl->AddNgonFilled(ImVec2(s.x, s.y + 8.f), 7.f, t.colour, 4);
        }
        const ImVec2 sz = ImGui::GetFont()->CalcTextSizeA(fontPx, FLT_MAX, 0.f, text.c_str());
        const ImVec2 p(s.x - sz.x * 0.5f, s.y - sz.y);
        dl->AddRectFilled(ImVec2(p.x - 4, p.y - 2), ImVec2(p.x + sz.x + 4, p.y + sz.y + 2), IM_COL32(0, 0, 0, 140), 3.f);
        dl->AddText(ImGui::GetFont(), fontPx, p, t.colour, text.c_str());
    }
}


// !shot: the next presented frame (with the overlay) is written as a 24-bit BMP to coop_logs\shots. A copy of the game's
// own back buffer, so it works with the window behind others and shows nothing but the game.
CRITICAL_SECTION g_shotLock;
bool SavePng(const std::wstring& path, UINT w, UINT h, UINT stride, std::vector<uint8_t>& px);
std::wstring g_shotPath;
void SaveBackBuffer(IDXGISwapChain* swap, const std::wstring& path) {
    ID3D11Texture2D* back = nullptr;
    if (FAILED(swap->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&back)))) return;
    D3D11_TEXTURE2D_DESC d{};
    back->GetDesc(&d);
    ID3D11Texture2D* src = back;
    ID3D11Texture2D* resolved = nullptr;
    if (d.SampleDesc.Count > 1) {
        D3D11_TEXTURE2D_DESC r = d;
        r.SampleDesc.Count = 1;
        r.SampleDesc.Quality = 0;
        r.BindFlags = 0;
        r.MiscFlags = 0;
        if (SUCCEEDED(g_device->CreateTexture2D(&r, nullptr, &resolved))) {
            g_context->ResolveSubresource(resolved, 0, back, 0, d.Format);
            src = resolved;
        }
    }
    D3D11_TEXTURE2D_DESC sd = d;
    sd.SampleDesc.Count = 1;
    sd.SampleDesc.Quality = 0;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.MiscFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    sd.MipLevels = 1;
    sd.ArraySize = 1;
    ID3D11Texture2D* staging = nullptr;
    bool ok = false;
    if (SUCCEEDED(g_device->CreateTexture2D(&sd, nullptr, &staging))) {
        g_context->CopyResource(staging, src);
        D3D11_MAPPED_SUBRESOURCE m{};
        if (SUCCEEDED(g_context->Map(staging, 0, D3D11_MAP_READ, 0, &m))) {
            const bool bgra = d.Format == DXGI_FORMAT_B8G8R8A8_UNORM || d.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
                              d.Format == DXGI_FORMAT_B8G8R8X8_UNORM;
            const bool rgba = d.Format == DXGI_FORMAT_R8G8B8A8_UNORM || d.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
            if (bgra || rgba) {
                const UINT w = d.Width, h = d.Height, row = (w * 3 + 3) & ~3u;
                std::vector<uint8_t> px(static_cast<size_t>(row) * h);
                for (UINT y = 0; y < h; ++y) {
                    const uint8_t* in = static_cast<const uint8_t*>(m.pData) + static_cast<size_t>(m.RowPitch) * y;
                    uint8_t* out = px.data() + static_cast<size_t>(row) * y;
                    for (UINT x = 0; x < w; ++x) {
                        const uint8_t* c = in + x * 4;
                        out[x * 3 + 0] = bgra ? c[0] : c[2];
                        out[x * 3 + 1] = c[1];
                        out[x * 3 + 2] = bgra ? c[2] : c[0];
                    }
                }
                ok = SavePng(path, w, h, row, px);
            }
            g_context->Unmap(staging, 0);
        }
        staging->Release();
    }
    if (resolved) resolved->Release();
    back->Release();
    const size_t slash = path.find_last_of(L"\\/");
    Log("shot: %ls %ux%u format %d -> %s", slash == std::wstring::npos ? path.c_str() : path.c_str() + slash + 1, d.Width, d.Height,
        static_cast<int>(d.Format), ok ? "saved" : "FAILED");
}
// Screenshots are PNG (WIC): a 640x360 BMP was 690 kB and filled the disk (2026-12-24).
bool SavePng(const std::wstring& path, UINT w, UINT h, UINT stride, std::vector<uint8_t>& px) {
    const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool ok = false;
    IWICImagingFactory* fac = nullptr;
    IWICStream* st = nullptr;
    IWICBitmapEncoder* enc = nullptr;
    IWICBitmapFrameEncode* fr = nullptr;
    WICPixelFormatGUID fmt = GUID_WICPixelFormat24bppBGR;
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&fac))) &&
        SUCCEEDED(fac->CreateStream(&st)) && SUCCEEDED(st->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) &&
        SUCCEEDED(fac->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) &&
        SUCCEEDED(enc->Initialize(st, WICBitmapEncoderNoCache)) && SUCCEEDED(enc->CreateNewFrame(&fr, nullptr)) &&
        SUCCEEDED(fr->Initialize(nullptr)) && SUCCEEDED(fr->SetSize(w, h)) && SUCCEEDED(fr->SetPixelFormat(&fmt)) &&
        fmt == GUID_WICPixelFormat24bppBGR &&
        SUCCEEDED(fr->WritePixels(h, stride, static_cast<UINT>(px.size()), px.data())) && SUCCEEDED(fr->Commit()) &&
        SUCCEEDED(enc->Commit()))
        ok = true;
    if (fr) fr->Release();
    if (enc) enc->Release();
    if (st) st->Release();
    if (fac) fac->Release();
    if (co == S_OK || co == S_FALSE) CoUninitialize();
    if (!ok) DeleteFileW(path.c_str());
    return ok;
}
void TakePendingShot(IDXGISwapChain* swap) {
    if (!g_lockReady) return;
    std::wstring shotPath;
    EnterCriticalSection(&g_shotLock);
    shotPath.swap(g_shotPath);
    LeaveCriticalSection(&g_shotLock);
    if (!shotPath.empty()) SaveBackBuffer(swap, shotPath);
}

HRESULT STDMETHODCALLTYPE HookPresent(IDXGISwapChain* swap, UINT sync, UINT flags) {
    if (!g_init && !g_failed) {
        if (InitImGui(swap)) g_init = true;
        else g_failed = true;
    }
    if (g_init) {
        __try {
            ImGui_ImplDX11_NewFrame();
            ImGui_ImplWin32_NewFrame();
            ImGui::NewFrame();
            Draw();
            ImGui::Render();
            ID3D11Texture2D* back = nullptr;
            if (SUCCEEDED(swap->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&back)))) {
                ID3D11RenderTargetView* rtv = nullptr;
                if (SUCCEEDED(g_device->CreateRenderTargetView(back, nullptr, &rtv))) {
                    g_context->OMSetRenderTargets(1, &rtv, nullptr);
                    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
                    rtv->Release();
                }
                back->Release();
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            static int reported = 0;
            if (reported++ < 10) Log("tags: exception %08lx in Present", GetExceptionCode());
        }
        TakePendingShot(swap);
    }
    return g_origPresent(swap, sync, flags);
}

void* FindPresentAddress() {
    WNDCLASSEXW wc{sizeof(wc), CS_CLASSDC, DefWindowProcW, 0, 0, GetModuleHandleW(nullptr), nullptr, nullptr, nullptr,
                   nullptr, L"Coop2DummyDX", nullptr};
    RegisterClassExW(&wc);
    HWND hwnd = CreateWindowW(L"Coop2DummyDX", L"", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, nullptr, nullptr, wc.hInstance,
                              nullptr);
    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 1;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hwnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    IDXGISwapChain* swap = nullptr;
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    void* present = nullptr;
    if (SUCCEEDED(D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                                                D3D11_SDK_VERSION, &sd, &swap, &dev, nullptr, &ctx))) {
        present = (*reinterpret_cast<void***>(swap))[8];
        swap->Release();
        dev->Release();
        ctx->Release();
    }
    DestroyWindow(hwnd);
    UnregisterClassW(L"Coop2DummyDX", wc.hInstance);
    return present;
}

int g_offEyeHeight = -2, g_offFov = -2;
}  // namespace

bool g_lockReady = false;
void InstallNameTags() {
    InitializeCriticalSection(&g_lock);
    InitializeCriticalSection(&g_shotLock);
    g_lockReady = true;
    void* present = FindPresentAddress();
    const MH_STATUS st = MH_Initialize();
    const bool ok = present && (st == MH_OK || st == MH_ERROR_ALREADY_INITIALIZED) &&
                    MH_CreateHook(present, reinterpret_cast<void*>(&HookPresent),
                                  reinterpret_cast<void**>(&g_origPresent)) == MH_OK &&
                    MH_EnableHook(present) == MH_OK;
    Log("tags: Present hook at %p %s", present, ok ? "installed" : "FAILED");
}

void UpdateNameTags() {
    Model m;
    LocalPlayer me = ReadLocalPlayer();
    if (me.pawn && me.controller && (IsNetActive() || ModesAny())) {
        if (g_offEyeHeight == -2) g_offEyeHeight = FindPropertyOffset(me.pawn, "BaseEyeHeight");
        if (g_offFov == -2) g_offFov = FindPropertyOffset(me.controller, "FovAngle");
        const float eyeH = g_offEyeHeight >= 0
                               ? *reinterpret_cast<float*>(static_cast<uint8_t*>(me.pawn) + g_offEyeHeight)
                               : 64.f;
        float fov = g_offFov >= 0 ? *reinterpret_cast<float*>(static_cast<uint8_t*>(me.controller) + g_offFov) : 90.f;
        if (fov < 10.f || fov > 170.f) fov = 90.f;
        m.valid = true;
        m.eye = FVector{me.location.X, me.location.Y, me.location.Z + (eyeH > 0.f && eyeH < 200.f ? eyeH : 64.f)};
        m.rot = me.rotation;
        m.fov = fov;
        const std::string map = CurrentMapName();
        // No player tags while a script holds the view (NullInput, the end sequence's BathysphereUIActive): the camera is
        // not the pawn's, and the tag was drawn over the end credits (Gulag 12-31 04:48).
        bool scripted = false;
        if (!ModesAny()) {
            struct { wchar_t* data; int32_t num, max; } str{};
            std::string ctx;
            const int off = FindPropertyOffset(me.controller, "LastPlayerInputContext");
            if (off >= 0) memcpy(&str, static_cast<uint8_t*>(me.controller) + off, sizeof(str));
            if (off >= 0 && str.data && str.num > 0 && str.num < 64)
                for (int i = 0; i + 1 < str.num; ++i) ctx += static_cast<char>(str.data[i]);
            scripted = ctx == "NullInput" || ctx.find("Bathysphere") != std::string::npos;
        }
        for (const PlayerState& r : RemotePlayers()) {
            if (scripted) break;
            if (r.map != map || (r.flags & kPlayerDead)) continue;
            void* body = PuppetActor(r.id);
            if (!body) continue;
            FVector at = ActorLocation(body);
            at.Z += 90.f;
            Tag t{at, r.name.empty() ? "Player " + std::to_string(r.id) : r.name};
            ModesTagColor(r.id, &t.colour);
            m.tags.push_back(t);
        }
        std::vector<ModeTag> extra;
        ModesExtraTags(extra);
        for (const ModeTag& x : extra) m.tags.push_back(Tag{x.at, x.name, x.colour, x.always});
    }
    EnterCriticalSection(&g_lock);
    g_model = std::move(m);
    LeaveCriticalSection(&g_lock);
}
void PostFeed(const std::string& line) {
    Log("feed: %s", line.c_str());
    if (!g_lockReady) return;
    EnterCriticalSection(&g_lock);
    g_feed.push_back(FeedLine{line, GetTickCount()});
    if (g_feed.size() > 5) g_feed.erase(g_feed.begin());
    LeaveCriticalSection(&g_lock);
}
void RequestFrameShot(const std::string& tag) {
    if (!g_lockReady) return Log("shot: overlay not ready");
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring dir = exe;
    dir = dir.substr(0, dir.find_last_of(L"\\/")) + L"\\coop_logs\\shots";
    CreateDirectoryW(dir.c_str(), nullptr);
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t name[160];
    std::wstring wt;
    for (char c : tag) wt += (isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-') ? static_cast<wchar_t>(c) : L'_';
    swprintf_s(name, L"\\%u_%02d%02d%02d_%.60s.png", GetCurrentProcessId(), t.wHour, t.wMinute, t.wSecond, wt.c_str());
    EnterCriticalSection(&g_shotLock);
    g_shotPath = dir + name;
    LeaveCriticalSection(&g_shotLock);
}
}  // namespace coop

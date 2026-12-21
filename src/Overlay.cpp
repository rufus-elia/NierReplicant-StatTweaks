// In-game menu for StatTweaks: a Dear ImGui window drawn on top of the game.
//
//   Open/close: Insert (configurable), L3+R3 on a gamepad, Esc closes.
//   Navigation: mouse, keyboard (arrows / Enter / Space), or gamepad (D-pad / A / B).
//
// How it hooks in (all verified against the game exe):
//   * Drawing:  IDXGISwapChain::Present / ResizeBuffers of the game's swapchain
//               (found through Lunar Tear's rhiSwapchainPtr).
//   * Input to the menu: the game window's WndProc is subclassed; messages are queued and
//               handed to ImGui on the render thread.
//   * Input blocked from the game while the menu is open:
//       - keyboard: the game's own WH_KEYBOARD hook (exe+0x7C4B00) - key-downs are skipped,
//                   key-ups still pass so nothing gets stuck
//       - XInput pads: XInputGetState (xinput9_1_0.dll, the game's import)
//       - DirectInput mouse/joystick: IDirectInputDevice8W::GetDeviceState / GetDeviceData
//       - cursor: the game's SetCursorPos/GetCursorPos (re-centering for the camera)
//     Only calls coming from the game's own code are filtered, so the menu still gets input.

#include "Common.h"

#define DIRECTINPUT_VERSION 0x0800
#include <d3d11.h>
#include <dxgi.h>
#include <dinput.h>
#include <xinput.h>
#include <cstdio>
#include <cstring>

#include "imgui.h"
#include "imgui_impl_win32.h"
#include "imgui_impl_dx11.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace st {

std::atomic<bool> menuOpen{false};

namespace {

// GUIDs defined locally so we don't need dxguid.lib
const GUID kIID_IDirectInput8W = {0xBF798031, 0x483A, 0x4DA2, {0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00}};
const GUID kGUID_SysMouse      = {0x6F1D2B60, 0xD5A0, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
const GUID kIID_ID3D11Device   = {0xdb6f6ddb, 0xac77, 0x4e88, {0x82, 0x53, 0x81, 0x9d, 0xf9, 0xbb, 0xf1, 0x40}};
const GUID kIID_ID3D11Texture2D = {0x6f15aaf2, 0xd208, 0x4e89, {0x9a, 0xb4, 0x48, 0x95, 0x35, 0xd3, 0x4f, 0x9c}};

// ---- originals -------------------------------------------------------------------------------
using PresentFn        = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using ResizeBuffersFn  = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
using XInputGetStateFn = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);
using GetDevStateFn    = HRESULT(STDMETHODCALLTYPE*)(IDirectInputDevice8W*, DWORD, LPVOID);
using GetDevDataFn     = HRESULT(STDMETHODCALLTYPE*)(IDirectInputDevice8W*, DWORD, LPDIDEVICEOBJECTDATA, LPDWORD, DWORD);
using SetCursorPosFn   = BOOL(WINAPI*)(int, int);
using GetCursorPosFn   = BOOL(WINAPI*)(LPPOINT);
using KeyboardProcFn   = LRESULT(CALLBACK*)(int, WPARAM, LPARAM);

PresentFn        g_origPresent = nullptr;
ResizeBuffersFn  g_origResize = nullptr;
XInputGetStateFn g_origXInputGetState = nullptr;
GetDevStateFn    g_origGetDeviceState = nullptr;
GetDevDataFn     g_origGetDeviceData = nullptr;
SetCursorPosFn   g_origSetCursorPos = nullptr;
GetCursorPosFn   g_origGetCursorPos = nullptr;
KeyboardProcFn   g_origGameKeyboard = nullptr;
WNDPROC          g_origWndProc = nullptr;

// ---- render state ------------------------------------------------------------------------------
bool                    g_initTried = false, g_ready = false;
IDXGISwapChain*         g_swapchain = nullptr;
ID3D11Device*           g_device = nullptr;
ID3D11DeviceContext*    g_context = nullptr;
ID3D11RenderTargetView* g_rtv = nullptr;
HWND                    g_hwnd = nullptr;
bool                    g_wasOpen = false;
POINT                   g_frozenCursor = {};
BYTE                    g_lastJoy[sizeof(DIJOYSTATE)] = {};
bool                    g_haveJoy = false;
UINT                    g_bbWidth = 0, g_bbHeight = 0;   // back buffer size (may differ from the window)
float                   g_mouseScaleX = 1.0f, g_mouseScaleY = 1.0f;

// Window messages are received on the window thread but ImGui runs on the render thread.
struct Msg { UINT msg; WPARAM w; LPARAM l; };
constexpr int kMaxMsgs = 256;
Msg     g_msgs[kMaxMsgs];
int     g_msgCount = 0;
SRWLOCK g_msgLock = SRWLOCK_INIT;

// UI feedback
double g_statusUntil = 0;
char   g_status[96] = "";

void SetStatus(const char* s) {
    snprintf(g_status, sizeof(g_status), "%s", s);
    g_statusUntil = ImGui::GetTime() + 3.0;
}

void ToggleMenu(bool open) {
    if (open == menuOpen) return;
    if (open && g_origGetCursorPos) g_origGetCursorPos(&g_frozenCursor);
    menuOpen = open;
}

// ---- input filters -----------------------------------------------------------------------------
LRESULT CALLBACK Hook_GameKeyboard(int code, WPARAM w, LPARAM l) {
    // Skip the game's key-down tracking while the menu is open (key-ups still pass, no stuck keys).
    if (menuOpen && code == HC_ACTION && !(l & 0x80000000)) return CallNextHookEx(nullptr, code, w, l);
    return g_origGameKeyboard(code, w, l);
}

DWORD WINAPI Hook_XInputGetState(DWORD idx, XINPUT_STATE* s) {
    DWORD r = g_origXInputGetState(idx, s);
    if (menuOpen && r == ERROR_SUCCESS && s && FromGame(__builtin_return_address(0)))
        memset(&s->Gamepad, 0, sizeof(s->Gamepad));
    return r;
}

HRESULT STDMETHODCALLTYPE Hook_GetDeviceState(IDirectInputDevice8W* self, DWORD cb, LPVOID data) {
    HRESULT hr = g_origGetDeviceState(self, cb, data);
    if (FAILED(hr) || !data || !FromGame(__builtin_return_address(0))) return hr;
    if (cb == sizeof(DIJOYSTATE)) {
        if (!menuOpen) { memcpy(g_lastJoy, data, cb); g_haveJoy = true; return hr; }
        // Neutral joystick: last axes, no buttons, POV hats centered (0 would mean "up").
        auto* js = static_cast<DIJOYSTATE*>(data);
        if (g_haveJoy) memcpy(js, g_lastJoy, cb); else memset(js, 0, cb);
        memset(js->rgbButtons, 0, sizeof(js->rgbButtons));
        for (DWORD& pov : js->rgdwPOV) pov = 0xFFFFFFFF;
    } else if (menuOpen) {
        memset(data, 0, cb);   // mouse / anything else: no movement, no buttons
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE Hook_GetDeviceData(IDirectInputDevice8W* self, DWORD cbObj, LPDIDEVICEOBJECTDATA rg,
                                             LPDWORD inOut, DWORD flags) {
    HRESULT hr = g_origGetDeviceData(self, cbObj, rg, inOut, flags);
    if (menuOpen && SUCCEEDED(hr) && inOut && FromGame(__builtin_return_address(0))) *inOut = 0;
    return hr;
}

BOOL WINAPI Hook_SetCursorPos(int x, int y) {
    if (menuOpen && FromGame(__builtin_return_address(0))) return TRUE;
    return g_origSetCursorPos(x, y);
}

BOOL WINAPI Hook_GetCursorPos(LPPOINT p) {
    if (menuOpen && p && FromGame(__builtin_return_address(0))) { *p = g_frozenCursor; return TRUE; }
    return g_origGetCursorPos(p);
}

bool IsInputMessage(UINT m) {
    return (m >= WM_MOUSEFIRST && m <= WM_MOUSELAST) || (m >= WM_KEYFIRST && m <= WM_KEYLAST) ||
           m == WM_INPUT || m == WM_MOUSELEAVE || m == WM_NCMOUSEMOVE;
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM w, LPARAM l) {
    bool keyDown = (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN);
    bool firstPress = keyDown && !(l & (1 << 30));
    if (firstPress && static_cast<int>(w) == cfg.menuKey) { ToggleMenu(!menuOpen); return 0; }
    if (firstPress && menuOpen && w == VK_ESCAPE) { ToggleMenu(false); return 0; }

    if (menuOpen && IsInputMessage(msg)) {
        AcquireSRWLockExclusive(&g_msgLock);
        if (g_msgCount < kMaxMsgs) g_msgs[g_msgCount++] = {msg, w, l};
        ReleaseSRWLockExclusive(&g_msgLock);
        if (msg == WM_KEYUP || msg == WM_SYSKEYUP) return CallWindowProcW(g_origWndProc, hwnd, msg, w, l);
        return 0;   // swallowed: the game doesn't see it
    }
    return CallWindowProcW(g_origWndProc, hwnd, msg, w, l);
}

void DrainMessages(bool feedImGui) {
    Msg local[kMaxMsgs];
    AcquireSRWLockExclusive(&g_msgLock);
    int n = g_msgCount;
    memcpy(local, g_msgs, n * sizeof(Msg));
    g_msgCount = 0;
    ReleaseSRWLockExclusive(&g_msgLock);
    if (!feedImGui) return;
    for (int i = 0; i < n; ++i) {
        LPARAM l = local[i].l;
        UINT m = local[i].msg;
        // Client-area mouse messages carry window coordinates; map them to back buffer pixels.
        if (m >= WM_MOUSEFIRST && m <= WM_MOUSELAST && m != WM_MOUSEWHEEL && m != WM_MOUSEHWHEEL &&
            (g_mouseScaleX != 1.0f || g_mouseScaleY != 1.0f)) {
            int x = static_cast<int>(static_cast<short>(LOWORD(l)) * g_mouseScaleX);
            int y = static_cast<int>(static_cast<short>(HIWORD(l)) * g_mouseScaleY);
            l = MAKELPARAM(static_cast<WORD>(x), static_cast<WORD>(y));
        }
        ImGui_ImplWin32_WndProcHandler(g_hwnd, m, local[i].w, l);
    }
}

void PollGamepadCombo() {
    static bool prev = false;
    if (!cfg.gamepadMenuCombo || !g_origXInputGetState) return;
    bool now = false;
    for (DWORD i = 0; i < XUSER_MAX_COUNT && !now; ++i) {
        XINPUT_STATE s = {};
        if (g_origXInputGetState(i, &s) == ERROR_SUCCESS) {
            WORD both = XINPUT_GAMEPAD_LEFT_THUMB | XINPUT_GAMEPAD_RIGHT_THUMB;
            now = (s.Gamepad.wButtons & both) == both;
        }
    }
    if (now && !prev) ToggleMenu(!menuOpen);
    prev = now;
}

// ---- rendering -------------------------------------------------------------------------------
void ReleaseRTV() { if (g_rtv) { g_rtv->Release(); g_rtv = nullptr; } }

bool CreateRTV() {
    ID3D11Texture2D* back = nullptr;
    if (FAILED(g_swapchain->GetBuffer(0, kIID_ID3D11Texture2D, reinterpret_cast<void**>(&back))) || !back) return false;
    D3D11_TEXTURE2D_DESC td;
    back->GetDesc(&td);
    g_bbWidth = td.Width;
    g_bbHeight = td.Height;
    D3D11_RENDER_TARGET_VIEW_DESC rd = {};
    rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    switch (td.Format) {   // typeless back buffers need an explicit view format
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:    rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; break;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:    rd.Format = DXGI_FORMAT_B8G8R8A8_UNORM; break;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: rd.Format = DXGI_FORMAT_R10G10B10A2_UNORM; break;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: rd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT; break;
        default: rd.Format = td.Format; break;
    }
    HRESULT hr = g_device->CreateRenderTargetView(back, &rd, &g_rtv);
    back->Release();
    return SUCCEEDED(hr);
}

void SetupStyle(float scale) {
    ImGuiStyle& s = ImGui::GetStyle();
    ImGui::StyleColorsDark();
    s.WindowRounding = 6.0f;
    s.FrameRounding = 4.0f;
    s.GrabRounding = 4.0f;
    s.WindowPadding = ImVec2(14, 12);
    s.ItemSpacing = ImVec2(10, 8);
    s.Colors[ImGuiCol_WindowBg].w = 0.94f;
    s.ScaleAllSizes(scale);

    ImGuiIO& io = ImGui::GetIO();
    char path[MAX_PATH] = {};
    UINT n = GetWindowsDirectoryA(path, MAX_PATH);
    ImFont* font = nullptr;
    if (n > 0 && n < MAX_PATH - 32) {
        strcat_s(path, MAX_PATH, "\\Fonts\\segoeui.ttf");
        if (GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES)
            font = io.Fonts->AddFontFromFileTTF(path, 18.0f * scale);
    }
    if (!font) {
        ImFontConfig fc;
        fc.SizePixels = 13.0f * scale;
        io.Fonts->AddFontDefault(&fc);
    }
}

bool InitImGui(IDXGISwapChain* sc) {
    g_swapchain = sc;
    if (FAILED(sc->GetDevice(kIID_ID3D11Device, reinterpret_cast<void**>(&g_device))) || !g_device) {
        Log(LT_LOG_ERROR, "Menu: swapchain has no D3D11 device");
        return false;
    }
    g_device->GetImmediateContext(&g_context);
    DXGI_SWAP_CHAIN_DESC desc = {};
    sc->GetDesc(&desc);
    g_hwnd = desc.OutputWindow;
    if (!g_hwnd) { Log(LT_LOG_ERROR, "Menu: no output window"); return false; }

    float height = static_cast<float>(desc.BufferDesc.Height);
    if (height <= 0) {
        RECT rc = {};
        GetClientRect(g_hwnd, &rc);
        height = static_cast<float>(rc.bottom - rc.top);
    }
    float scale = height / 1080.0f;
    if (scale < 1.0f) scale = 1.0f;
    if (scale > 3.0f) scale = 3.0f;

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;   // don't write imgui.ini into the game folder
    io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    SetupStyle(scale);

    if (!ImGui_ImplWin32_Init(g_hwnd) || !ImGui_ImplDX11_Init(g_device, g_context)) {
        Log(LT_LOG_ERROR, "Menu: ImGui backend init failed");
        return false;
    }
    g_origWndProc = reinterpret_cast<WNDPROC>(
        SetWindowLongPtrW(g_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&WndProc)));
    if (!g_origWndProc) { Log(LT_LOG_ERROR, "Menu: could not subclass the game window"); return false; }

    char keyName[32] = "?";
    GetKeyNameTextA(static_cast<LONG>(MapVirtualKeyA(cfg.menuKey, MAPVK_VK_TO_VSC)) << 16, keyName, sizeof(keyName));
    if (cfg.menuKey == VK_INSERT) snprintf(keyName, sizeof(keyName), "Insert");
    Log(LT_LOG_INFO, "Menu ready (%ux%u, UI scale %.2f). Open with %s%s", desc.BufferDesc.Width,
        desc.BufferDesc.Height, scale, keyName, cfg.gamepadMenuCombo ? " or L3+R3" : "");
    return true;
}

// ---- the menu ----------------------------------------------------------------------------------
bool MultSlider(const char* id, std::atomic<double>& v, float lo, float hi) {
    float f = static_cast<float>(v.load());
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::SliderFloat(id, &f, lo, hi, "x%.2f", ImGuiSliderFlags_AlwaysClamp)) { v = f; return true; }
    return false;
}

void StatRow(const char* name, const char* id, std::atomic<double>& mul, int base, int now, bool have) {
    ImGui::TableNextRow();
    ImGui::TableNextColumn(); ImGui::TextUnformatted(name);
    ImGui::TableNextColumn(); MultSlider(id, mul, 0.1f, 10.0f);
    ImGui::TableNextColumn();
    if (have) ImGui::Text("%d -> %d", base, now); else ImGui::TextDisabled("-");
}

void DrawMenu(bool justOpened) {
    ImGuiIO& io = ImGui::GetIO();
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_FirstUseEver,
                            ImVec2(0.5f, 0.5f));
    if (justOpened) ImGui::SetNextWindowFocus();
    ImGui::Begin("StatTweaks", nullptr, ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_AlwaysAutoResize);
    const float w = ImGui::GetFontSize() * 30.0f;
    ImGui::Dummy(ImVec2(w, 0));
    ImGui::TextDisabled("Insert / L3+R3 / Esc to close.  Keyboard, mouse or gamepad.");

    // --- attack speed
    if (ImGui::CollapsingHeader("Attack speed", ImGuiTreeNodeFlags_DefaultOpen)) {
        bool on = strengthBoostOn;
        if (ImGui::Checkbox("Strength boost (F8)", &on)) strengthBoostOn = on;
        ImGui::TextUnformatted("Strength multiplier");
        MultSlider("##strength", cfg.strength, 0.5f, 5.0f);
        int t = static_cast<int>(cfg.minSpeedTier.load());
        ImGui::TextUnformatted("Minimum speed tier");
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (ImGui::SliderInt("##mintier", &t, -1, 9, t < 0 ? "off" : "tier %d", ImGuiSliderFlags_AlwaysClamp))
            cfg.minSpeedTier = t;

        ImGui::Spacing();
        if (snap.haveSwing) {
            int tier = snap.usedTier;
            float ratio = snap.ratio;
            int s = snap.strength;
            ImGui::Text("Last swing: Strength %d (base %d), weapon weight %.1f", s, snap.baseStrength.load(),
                        ratio > 0 ? s / ratio : 0.0f);
            char label[48];
            snprintf(label, sizeof(label), "tier %d / 9   (ratio %.2f)", tier, ratio);
            ImGui::ProgressBar(tier / 9.0f, ImVec2(-FLT_MIN, 0), label);
            const float* th = SwingThresholds();
            if (th && tier < 9) ImGui::TextDisabled("Max speed needs ratio %.2f (Strength / weight).", th[9]);
            else if (tier >= 9) ImGui::TextDisabled("At the cap - more Strength won't make you faster.");
        } else {
            ImGui::TextDisabled("Swing your weapon to see your speed tier.");
        }
    }

    // --- parry
    if (ImGui::CollapsingHeader("Parry (just guard)", ImGuiTreeNodeFlags_DefaultOpen)) {
        bool on = cfg.parryEnabled;
        if (ImGui::Checkbox("Extend parry window", &on)) cfg.parryEnabled = on;
        ImGui::TextUnformatted("Extra time after the game's window closes");
        int ms = cfg.parryExtendMs;
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (ImGui::SliderInt("##parryms", &ms, 0, 1000, ms == 0 ? "off" : "+%d ms", ImGuiSliderFlags_AlwaysClamp))
            cfg.parryExtendMs = ms;
        bool req = cfg.parryRequireGuard;
        if (ImGui::Checkbox("End early when you attack or move on", &req)) cfg.parryRequireGuard = req;

        float vanilla = snap.parryVanillaMs;
        if (vanilla >= 0) {
            ImGui::Text("Game's window last time: %.0f ms  ->  with mod: %.0f ms", vanilla,
                        vanilla + (cfg.parryEnabled ? cfg.parryExtendMs.load() : 0));
        } else {
            ImGui::TextDisabled("Tap guard once to measure the game's own window.");
        }
        ImGui::Text("Parries: %d  (in the extra time: %d)", snap.parries.load(), snap.parriesFromExtension.load());
        if (snap.parryExtActive) ImGui::TextColored(ImVec4(0.4f, 0.9f, 0.5f, 1.0f), "Extra window open now");
    }

    // --- stats
    if (ImGui::CollapsingHeader("Stats", ImGuiTreeNodeFlags_DefaultOpen)) {
        bool have = snap.level > 0;
        if (have) ImGui::Text("Level %d   (base -> with mod)", snap.level.load());
        else ImGui::TextDisabled("Stats appear after the next loading screen or 'Apply now'.");
        if (ImGui::BeginTable("stats", 3, ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn("stat", ImGuiTableColumnFlags_WidthStretch, 1.0f);
            ImGui::TableSetupColumn("mult", ImGuiTableColumnFlags_WidthStretch, 1.6f);
            ImGui::TableSetupColumn("vals", ImGuiTableColumnFlags_WidthStretch, 1.0f);
            StatRow("Max HP",        "##hp",   cfg.maxHp,        snap.baseHp,   snap.hp,   have);
            StatRow("Max MP",        "##mp",   cfg.maxMp,        (int)snap.baseMp.load(), (int)snap.mp.load(), have);
            StatRow("Attack",        "##atk",  cfg.attack,       snap.baseAtk,  snap.atk,  have);
            StatRow("Magic",         "##mag",  cfg.magic,        snap.baseMag,  snap.mag,  have);
            StatRow("Defense",       "##def",  cfg.defense,      snap.baseDef,  snap.def,  have);
            StatRow("Magic defense", "##mdef", cfg.magicDefense, snap.baseMdef, snap.mdef, have);
            ImGui::EndTable();
        }
        if (ImGui::Button("Apply now")) QueueApplyStatsNow();
        ImGui::SameLine();
        if (ApplyStatsPending()) ImGui::TextDisabled("applying... (needs the game unpaused)");
        else ImGui::TextDisabled("(otherwise at the next loading screen)");
    }

    // --- fishing
    if (ImGui::CollapsingHeader("Fishing")) {
        bool one = cfg.fishOnePull;
        if (ImGui::Checkbox("One good pull lands the fish", &one)) { cfg.fishOnePull = one; ApplyFishing(); }
        ImGui::TextDisabled("After hooking, the first pull in the right direction empties the fish's\n"
                            "stamina and the game reels it in. Hooking works as normal.");
    }

    // --- garden
    if (ImGui::CollapsingHeader("Garden")) DrawGarden();

    // --- inventory
    if (ImGui::CollapsingHeader("Inventory")) DrawInventory();

    // --- config
    if (ImGui::CollapsingHeader("Config")) {
        bool dbg = cfg.debug;
        if (ImGui::Checkbox("Debug log (lunartear.log)", &dbg)) cfg.debug = dbg;
        bool combo = cfg.gamepadMenuCombo;
        if (ImGui::Checkbox("L3+R3 opens this menu", &combo)) cfg.gamepadMenuCombo = combo;
        if (ImGui::Button("Save to config.ini")) SetStatus(SaveConfig() ? "Saved." : "Save failed - see log.");
        ImGui::SameLine();
        if (ImGui::Button("Reload file")) { LoadConfig(); SetStatus("Reloaded from config.ini."); }
        ImGui::SameLine();
        if (ImGui::Button("Reset to 1.0")) { ResetMultipliers(); SetStatus("All multipliers reset (not saved)."); }
    }

    if (g_status[0] && ImGui::GetTime() < g_statusUntil) {
        ImGui::Separator();
        ImGui::TextUnformatted(g_status);
    }
    ImGui::End();
}

void Frame(IDXGISwapChain* sc) {
    ApplyFishing();
    if (!g_initTried) {
        g_initTried = true;
        g_ready = InitImGui(sc);
    }
    if (!g_ready) return;
    if (sc != g_swapchain) { ReleaseRTV(); g_swapchain = sc; }
    PumpApplyStats();
    PumpInventory();
    PumpGarden();

    PollGamepadCombo();
    bool open = menuOpen;
    if (open && !g_rtv && !CreateRTV()) { DrainMessages(false); return; }

    RECT rc = {};
    GetClientRect(g_hwnd, &rc);
    float cw = static_cast<float>(rc.right - rc.left), ch = static_cast<float>(rc.bottom - rc.top);
    g_mouseScaleX = (cw > 0 && g_bbWidth) ? g_bbWidth / cw : 1.0f;
    g_mouseScaleY = (ch > 0 && g_bbHeight) ? g_bbHeight / ch : 1.0f;
    DrainMessages(open);

    if (!open) {
        if (g_wasOpen) {   // closing: forget held keys/buttons so nothing sticks next time
            ImGui::GetIO().ClearInputKeys();
            ImGui::GetIO().ClearInputMouse();
            g_wasOpen = false;
        }
        return;
    }
    bool justOpened = !g_wasOpen;
    g_wasOpen = true;

    ImGui::GetIO().MouseDrawCursor = true;   // the game hides the system cursor
    ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();
    if (g_bbWidth && g_bbHeight)   // draw in back buffer pixels even if the window is a different size
        ImGui::GetIO().DisplaySize = ImVec2(static_cast<float>(g_bbWidth), static_cast<float>(g_bbHeight));
    ImGui::NewFrame();
    DrawMenu(justOpened);
    ImGui::Render();

    ID3D11RenderTargetView* oldRTVs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView* oldDSV = nullptr;
    g_context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, oldRTVs, &oldDSV);
    g_context->OMSetRenderTargets(1, &g_rtv, nullptr);
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
    g_context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, oldRTVs, oldDSV);
    for (auto* r : oldRTVs) if (r) r->Release();
    if (oldDSV) oldDSV->Release();
}

HRESULT STDMETHODCALLTYPE Hook_Present(IDXGISwapChain* sc, UINT sync, UINT flags) {
    if (!(flags & DXGI_PRESENT_TEST)) Frame(sc);
    return g_origPresent(sc, sync, flags);
}

HRESULT STDMETHODCALLTYPE Hook_ResizeBuffers(IDXGISwapChain* sc, UINT n, UINT w, UINT h, DXGI_FORMAT f, UINT fl) {
    ReleaseRTV();
    return g_origResize(sc, n, w, h, f, fl);
}

// ---- installation ------------------------------------------------------------------------------
void InstallInputHooks() {
    InstallHook(exeBase + RVA_KEYBOARD_HOOK, (void*)&Hook_GameKeyboard, (void**)&g_origGameKeyboard, "GameKeyboard");

    if (HMODULE x = GetModuleHandleW(L"xinput9_1_0.dll")) {
        if (void* p = (void*)GetProcAddress(x, "XInputGetState"))
            InstallHook(reinterpret_cast<uintptr_t>(p), (void*)&Hook_XInputGetState, (void**)&g_origXInputGetState,
                        "XInputGetState");
    }

    if (HMODULE u = GetModuleHandleW(L"user32.dll")) {
        if (void* p = (void*)GetProcAddress(u, "SetCursorPos"))
            InstallHook(reinterpret_cast<uintptr_t>(p), (void*)&Hook_SetCursorPos, (void**)&g_origSetCursorPos, "SetCursorPos");
        if (void* p = (void*)GetProcAddress(u, "GetCursorPos"))
            InstallHook(reinterpret_cast<uintptr_t>(p), (void*)&Hook_GetCursorPos, (void**)&g_origGetCursorPos, "GetCursorPos");
    }

    // DirectInput device methods: borrow the vtable from a throwaway mouse device.
    using DI8CreateFn = HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, LPVOID*, LPUNKNOWN);
    HMODULE di = LoadLibraryW(L"dinput8.dll");
    auto create = di ? reinterpret_cast<DI8CreateFn>(GetProcAddress(di, "DirectInput8Create")) : nullptr;
    IDirectInput8W* dinput = nullptr;
    IDirectInputDevice8W* dev = nullptr;
    if (create && SUCCEEDED(create(GetModuleHandleW(nullptr), DIRECTINPUT_VERSION, kIID_IDirectInput8W,
                                   reinterpret_cast<LPVOID*>(&dinput), nullptr)) && dinput &&
        SUCCEEDED(dinput->CreateDevice(kGUID_SysMouse, &dev, nullptr)) && dev) {
        void** vt = *reinterpret_cast<void***>(dev);
        InstallHook(reinterpret_cast<uintptr_t>(vt[9]), (void*)&Hook_GetDeviceState, (void**)&g_origGetDeviceState,
                    "GetDeviceState");
        InstallHook(reinterpret_cast<uintptr_t>(vt[10]), (void*)&Hook_GetDeviceData, (void**)&g_origGetDeviceData,
                    "GetDeviceData");
    } else {
        Log(LT_LOG_WARNING, "Menu: could not hook DirectInput - mouse/joystick may still move the game");
    }
    if (dev) dev->Release();
    if (dinput) dinput->Release();
}

DWORD WINAPI OverlayThread(LPVOID) {
    // Wait for the game to create its swapchain (Lunar Tear exposes the engine's swapchain wrapper).
    IDXGISwapChain* sc = nullptr;
    for (int waited = 0; !sc; waited += 250) {
        if (waited > 120000) { Log(LT_LOG_ERROR, "Menu: no swapchain after 2 minutes, menu disabled"); return 0; }
        Sleep(250);
        tpRhiSwapchain** pp = api->game ? api->game->rhiSwapchainPtr : nullptr;
        if (pp && *pp && (*pp)->dxgiSwapchain) sc = static_cast<IDXGISwapChain*>((*pp)->dxgiSwapchain);
    }
    void** vt = *reinterpret_cast<void***>(sc);
    bool ok = InstallHook(reinterpret_cast<uintptr_t>(vt[8]), (void*)&Hook_Present, (void**)&g_origPresent, "Present");
    ok &= InstallHook(reinterpret_cast<uintptr_t>(vt[13]), (void*)&Hook_ResizeBuffers, (void**)&g_origResize,
                      "ResizeBuffers");
    if (!ok) { Log(LT_LOG_ERROR, "Menu: could not hook the swapchain, menu disabled"); return 0; }
    InstallInputHooks();
    return 0;
}

} // namespace

void StartOverlay() {
    HANDLE t = CreateThread(nullptr, 0, OverlayThread, nullptr, 0, nullptr);
    if (t) CloseHandle(t);
}

} // namespace st

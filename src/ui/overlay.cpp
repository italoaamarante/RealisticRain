#include "ui/overlay.h"

#include <imgui.h>

#include <cmath>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>
#include <windowsx.h>

#include "hooks/d3d11_hooks.h"
#include "ui/theme.h"
#include "utils/log.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace rr::ui {
namespace {

bool IsKeyboardMessage(UINT msg) {
    switch (msg) {
    case WM_KEYDOWN: case WM_KEYUP: case WM_SYSKEYDOWN: case WM_SYSKEYUP: case WM_CHAR: case WM_SYSCHAR: case WM_UNICHAR: case WM_DEADCHAR:
    case WM_SYSDEADCHAR:
        return true;
    default:
        return false;
    }
}

bool IsInputMessage(UINT msg) {
    switch (msg) {
    case WM_KEYDOWN: case WM_KEYUP: case WM_SYSKEYDOWN: case WM_SYSKEYUP: case WM_CHAR: case WM_SYSCHAR: case WM_UNICHAR:
    case WM_MOUSEMOVE: case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_LBUTTONDBLCLK: case WM_RBUTTONDOWN: case WM_RBUTTONUP:
    case WM_RBUTTONDBLCLK: case WM_MBUTTONDOWN: case WM_MBUTTONUP: case WM_MBUTTONDBLCLK: case WM_XBUTTONDOWN: case WM_XBUTTONUP:
    case WM_XBUTTONDBLCLK: case WM_MOUSEWHEEL: case WM_MOUSEHWHEEL: case WM_INPUT:
        return true;
    default:
        return false;
    }
}


} // namespace

bool Overlay::Init(HWND hwnd, ID3D11Device* device, ID3D11DeviceContext* context, float dpiScale) {
    IMGUI_CHECKVERSION();
    ctx_ = ImGui::CreateContext();
    ImGui::SetCurrentContext(ctx_);
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr; // window placement is not persisted to a stray imgui.ini in the game folder
    io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
    io.MouseDrawCursor = false;
    // The panel's own look (src/ui/theme.cpp): system fonts and a style scaled to the back buffer in Render.
    LoadFonts();
    ImGui::GetStyle() = BaseStyle();
    dpiMultiplier_ = dpiScale;
    appliedScale_ = 0.0f;
    hwnd_ = hwnd;
    if (!ImGui_ImplWin32_Init(hwnd)) {
        LogError("ImGui Win32 backend init failed");
        ImGui::DestroyContext(ctx_);
        ctx_ = nullptr;
        return false;
    }
    if (!ImGui_ImplDX11_Init(device, context)) {
        LogError("ImGui DX11 backend init failed");
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext(ctx_);
        ctx_ = nullptr;
        return false;
    }
    hasDevice_ = true;
    RECT rc{};
    GetClientRect(hwnd, &rc);
    virtualX_ = (rc.right - rc.left) / 2;
    virtualY_ = (rc.bottom - rc.top) / 2;
    LogInfo("ImGui {} overlay initialised (panel scale follows the back buffer, extra factor {:.2f})", IMGUI_VERSION, dpiScale);
    return true;
}

void Overlay::Shutdown() {
    if (!ctx_) return;
    ImGui::SetCurrentContext(ctx_);
    if (hasDevice_) ImGui_ImplDX11_Shutdown();
    hasDevice_ = false;
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext(ctx_);
    ctx_ = nullptr;
}

void Overlay::ReleaseDevice() {
    if (!ctx_ || !hasDevice_) return;
    ImGui::SetCurrentContext(ctx_);
    ImGui_ImplDX11_Shutdown();
    hasDevice_ = false;
}

bool Overlay::UseDevice(ID3D11Device* device, ID3D11DeviceContext* context) {
    if (!ctx_) return false;
    ReleaseDevice();
    ImGui::SetCurrentContext(ctx_);
    hasDevice_ = ImGui_ImplDX11_Init(device, context);
    if (!hasDevice_) LogError("ImGui DX11 backend init failed on the game's device; the panel is not drawn");
    if (!hasDevice_ && IsOpen()) SetOpen(false); // a panel that cannot be drawn must not keep the game's input
    return hasDevice_;
}

void Overlay::SetOpen(bool open) {
    // A panel that cannot be drawn is not opened: open, it takes the mouse from the game (until 2026-11-12 the keyboard too), and
    // with nothing on the screen the game looked frozen until the hotkey was pressed again.
    if (open && (!ctx_ || !hasDevice_)) {
        LogWarn("The panel cannot be drawn ({}): not opened", ctx_ ? "no graphics device for it at the moment" : "its interface did not start");
        open = false;
    }
    open_.store(open, std::memory_order_relaxed);
    hooks::SetGameInputBlocked(open);
    if (ctx_) {
        ImGui::SetCurrentContext(ctx_);
        ImGui::GetIO().MouseDrawCursor = open; // the game hides the OS cursor; ImGui draws its own
    }
    LogDebug("Panel {}", open ? "opened" : "closed");
}

bool Overlay::HandleWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, LRESULT* result) {
    if (!ctx_ || !IsOpen()) return false;
    ImGui::SetCurrentContext(ctx_);
    if (msg == WM_MOUSEMOVE) lastWmMouseTick_ = GetTickCount64();
    // Client coordinates onto the picture's (see Render): the clicks land where the cursor is drawn.
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    RECT client{};
    if (msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST && msg != WM_MOUSEWHEEL && msg != WM_MOUSEHWHEEL && display.x > 0.0f && display.y > 0.0f &&
        GetClientRect(hwnd, &client) && client.right > 0 && client.bottom > 0 &&
        (client.right != static_cast<LONG>(display.x) || client.bottom != static_cast<LONG>(display.y))) {
        const int x = static_cast<int>(static_cast<double>(GET_X_LPARAM(lParam)) * display.x / client.right);
        const int y = static_cast<int>(static_cast<double>(GET_Y_LPARAM(lParam)) * display.y / client.bottom);
        lParam = MAKELPARAM(static_cast<WORD>(static_cast<short>(x)), static_cast<WORD>(static_cast<short>(y)));
    }
    // The panel is used with the mouse and takes no keys: the keyboard stays the game's while it is open - its console, the driving
    // keys (the user, 2026-11-12: "no plugin não tem nada que use o teclado"). The plugin's own hotkeys are read apart
    // (Plugin::PollHotkey), and a hotkey being changed takes its key in Plugin::OnWndProc, before this. So the panel's Esc and
    // Ctrl+number never fire: with the keys the game's too, Esc would have closed the panel and opened the game's pause menu.
    if (IsKeyboardMessage(msg)) return false;
    // Raw input of the keyboard or of a game controller (a wheel, pedals, a gamepad read as HID): the game's, the panel open or not.
    if (msg == WM_INPUT) {
        RAWINPUTHEADER head{};
        UINT size = sizeof(head);
        if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lParam), RID_HEADER, &head, &size, sizeof(RAWINPUTHEADER)) == sizeof(head) &&
            (head.dwType == RIM_TYPEHID || head.dwType == RIM_TYPEKEYBOARD))
            return false;
    }
    ImGui_ImplWin32_WndProcHandler(hwnd, msg, wParam, lParam);
    if (IsInputMessage(msg)) {
        *result = (msg == WM_INPUT) ? DefWindowProcW(hwnd, msg, wParam, lParam) : 0;
        return true;
    }
    return false;
}

void Overlay::OnDirectInputMouse(const hooks::MouseSample& s) {
    if (!IsOpen()) return;
    lastDiMouseTick_ = GetTickCount64();
    virtualX_ += s.dx;
    virtualY_ += s.dy;
    diWheel_ += s.wheel;
    for (int i = 0; i < 3; ++i) diButtons_[i] = s.buttons[i];
}

void Overlay::Render(ID3D11RenderTargetView* target, UINT width, UINT height, const std::function<void()>& drawContent, bool alwaysDraw) {
    if (!ctx_ || !hasDevice_ || !target || (!IsOpen() && !alwaysDraw)) return;
    ImGui::SetCurrentContext(ctx_);
    hooks::PluginD3DScope scope;
    ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(static_cast<float>(width), static_cast<float>(height));

    // Mouse position: the OS cursor when it moves (the plugin frees it from the game's SetCursorPos/ClipCursor while
    // the panel is open), otherwise a virtual cursor driven by DirectInput deltas (exclusive-mode mice).
    // The window's client area and the picture may differ in size (Windows display scaling above 100 % with a game that is
    // not DPI aware, a window stretched by the driver): the cursor is mapped from the one onto the other, or clicks land off
    // the controls under it. Every frame, after the window procedure's own (unmapped) mouse events.
    const unsigned long long now = GetTickCount64();
    if (IsOpen() && GetForegroundWindow() == hwnd_) {
        POINT pt;
        RECT client{};
        if (GetCursorPos(&pt) && ScreenToClient(hwnd_, &pt) && GetClientRect(hwnd_, &client) && client.right > 0 && client.bottom > 0) {
            const long x = static_cast<long>(static_cast<double>(pt.x) * width / client.right);
            const long y = static_cast<long>(static_cast<double>(pt.y) * height / client.bottom);
            if (pt.x != lastOsCursor_.x || pt.y != lastOsCursor_.y) {
                lastOsCursor_ = pt;
                lastWmMouseTick_ = now;
                virtualX_ = x;
                virtualY_ = y;
            }
            if (now - lastWmMouseTick_.load() < 500) io.AddMousePosEvent(static_cast<float>(x), static_cast<float>(y));
        }
    }
    const bool diRecent = now - lastDiMouseTick_.load() < 500;
    const bool wmRecent = now - lastWmMouseTick_.load() < 500;
    if (IsOpen() && diRecent) {
        for (int i = 0; i < 3; ++i) {
            const bool down = diButtons_[i].load();
            if (down != prevDiButtons_[i]) io.AddMouseButtonEvent(i, down);
            prevDiButtons_[i] = down;
        }
    }
    if (IsOpen() && diRecent && !wmRecent) {
        long x = virtualX_.load(), y = virtualY_.load();
        x = x < 0 ? 0 : (x > static_cast<long>(width) - 1 ? static_cast<long>(width) - 1 : x);
        y = y < 0 ? 0 : (y > static_cast<long>(height) - 1 ? static_cast<long>(height) - 1 : y);
        virtualX_ = x;
        virtualY_ = y;
        io.AddMousePosEvent(static_cast<float>(x), static_cast<float>(y));
        const long wheel = diWheel_.exchange(0);
        if (wheel != 0) io.AddMouseWheelEvent(0.0f, static_cast<float>(wheel) / 120.0f);
    }

    // The panel scales with the back buffer (the game runs full screen at its own resolution; Windows' DPI does not
    // matter): the style is built again from scratch when the scale changes - scaling a scaled style compounds.
    const float scale = 0.78f * ComputePanelScale(dpiMultiplier_, static_cast<float>(width), static_cast<float>(height)); // (BINO QAP: a compact panel)
    if (std::fabs(scale - appliedScale_) >= 0.005f) {
        ImGuiStyle style = BaseStyle();
        style.ScaleAllSizes(scale);
        style.FontScaleDpi = scale;
        ImGui::GetStyle() = style;
        appliedScale_ = scale;
    }
    ImGui::NewFrame();
    drawContent();
    ImGui::Render();
    {
        ID3D11DeviceContext* ctx = nullptr;
        ID3D11Device* dev = nullptr;
        target->GetDevice(&dev);
        if (dev) {
            dev->GetImmediateContext(&ctx);
            dev->Release();
        }
        if (ctx) {
            ID3D11RenderTargetView* oldRtv = nullptr;
            ID3D11DepthStencilView* oldDsv = nullptr;
            ctx->OMGetRenderTargets(1, &oldRtv, &oldDsv);
            ctx->OMSetRenderTargets(1, &target, nullptr);
            ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
            ctx->OMSetRenderTargets(1, &oldRtv, oldDsv);
            if (oldRtv) oldRtv->Release();
            if (oldDsv) oldDsv->Release();
            ctx->Release();
        }
    }
}

} // namespace rr::ui

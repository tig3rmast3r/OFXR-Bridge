#include "xrfg/autonomous_ui.hpp"
#include "xrfg/settings_widgets.hpp"
#include "xrfg/desktop_profile_picker.hpp"
#include "xrfg/benchmark_suite.hpp"
#include "imgui.h"
#include "imgui_impl_win32.h"
#include "imgui_impl_dx11.h"

#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>
#include <algorithm>
#include <cmath>
#include <memory>
#include <fstream>
#include <vector>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

namespace xrfg::autonomous {
namespace {
using Microsoft::WRL::ComPtr;
constexpr wchar_t kClassName[] = L"OFXRBridgeSettingsV449";
constexpr UINT_PTR kRenderTimer = 1;

struct Window {
    DesktopProfiles profiles;
    bool rendering{};
    HWND handle{};
    ImGuiContext* imgui{};
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<IDXGISwapChain> swapchain;
    ComPtr<ID3D11RenderTargetView> target;
    bool win32_ready{};
    bool dx11_ready{};
    SettingsWidgetState widgets{};
    bool headset_preview{};
    double last_profile_refresh{};
    int desktop_font_percent{100};

    ~Window() {
        set_interface_visible(InterfaceSurface::desktop, false);
        if (imgui) {
            ImGui::SetCurrentContext(imgui);
            if (dx11_ready) ImGui_ImplDX11_Shutdown();
            if (win32_ready) ImGui_ImplWin32_Shutdown();
            ImGui::DestroyContext(imgui);
        }
    }
    bool render_target() {
        ComPtr<ID3D11Texture2D> buffer;
        return SUCCEEDED(swapchain->GetBuffer(0, IID_PPV_ARGS(&buffer))) &&
            SUCCEEDED(device->CreateRenderTargetView(buffer.Get(), nullptr, &target));
    }
    bool initialize() {
        DXGI_SWAP_CHAIN_DESC desc{};
        desc.BufferCount = 2;
        desc.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.OutputWindow = handle;
        desc.SampleDesc.Count = 1;
        desc.Windowed = TRUE;
        desc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
        const D3D_FEATURE_LEVEL levels[]{D3D_FEATURE_LEVEL_11_0};
        D3D_FEATURE_LEVEL actual{};
        auto result = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE,
            nullptr, 0, levels, 1, D3D11_SDK_VERSION, &desc, &swapchain, &device, &actual, &context);
        if (FAILED(result)) result = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP,
            nullptr, 0, levels, 1, D3D11_SDK_VERSION, &desc, &swapchain, &device, &actual, &context);
        if (FAILED(result) || !render_target()) return false;
        IMGUI_CHECKVERSION();
        imgui = ImGui::CreateContext();
        ImGui::GetIO().IniFilename = nullptr;
        ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
        apply_settings_style();
        profiles.refresh();
        desktop_font_percent = std::clamp(
            int(GetPrivateProfileIntW(L"tray", L"desktop_font_scale", 100, global_configuration_path().c_str())),
            85, 150);
        win32_ready = ImGui_ImplWin32_Init(handle);
        dx11_ready = win32_ready && ImGui_ImplDX11_Init(device.Get(), context.Get());
        return dx11_ready;
    }
    void finish_edits() {
        const auto& file=widgets.configuration_file.empty()?profiles.selected():widgets.configuration_file;
        ScopedConfigurationSelection selection(file);
        finish_settings_widget_edits(widgets);
        set_interface_visible(InterfaceSurface::desktop,false);
    }
    void render(bool present = true) {
        if(rendering)return; // Native file dialogs can pump this window's timer.
        struct FrameGuard {bool& active;explicit FrameGuard(bool& value):active(value){active=true;}~FrameGuard(){active=false;}} frame_guard(rendering);
        if (!dx11_ready || !target || (present && !IsWindowVisible(handle)) || IsIconic(handle)) {
            finish_edits(); return;
        }
        ImGui::SetCurrentContext(imgui);
        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();
        const auto size = ImGui::GetIO().DisplaySize;
        ImGui::SetNextWindowPos(ImVec2(0, 0));
        ImGui::SetNextWindowSize(size);
        ImGui::Begin("Settings", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
            ImGuiWindowFlags_NoSavedSettings);
        const auto previous=profiles.selected();
        if(profiles.observe(active_game_profile()) && widgets.initialized) {
            ScopedConfigurationSelection old(previous);
            finish_settings_widget_edits(widgets);
            set_interface_visible(InterfaceSurface::desktop,false);
        }
        ScopedConfigurationSelection selection(profiles.selected());
        const auto current_snapshot = snapshot();
        const double now = ImGui::GetTime();
        if (!current_snapshot.connected && !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId) &&
            (last_profile_refresh <= 0. || now - last_profile_refresh >= 2.)) {
            profiles.refresh();
            last_profile_refresh = now;
        }
        const float desktop_scale = headset_preview ? 1.F : float(desktop_font_percent) / 100.F;
        SettingsWidgetOptions options;
        options.compact=headset_preview;
        options.desktop_font_scale=desktop_scale;
        options.on_desktop_font_scale=[&](float next_scale){
            const int pct = std::clamp(int(std::lround(next_scale * 100.F)), 85, 150);
            if (pct == desktop_font_percent) return;
            desktop_font_percent = pct;
            const auto text = std::to_wstring(pct);
            WritePrivateProfileStringW(L"tray", L"desktop_font_scale", text.c_str(), global_configuration_path().c_str());
        };
        options.desktop_profile_header=[&](SettingsWidgetState& ui){return render_desktop_profile_picker(profiles,ui,selection,current_snapshot.connected,desktop_scale);};
        options.desktop_profile_banner=[&](const Snapshot& st,float width,float& height){render_desktop_profile_banner(profiles,st.connected,width,height,desktop_scale);};
        render_settings_widgets(widgets,current_snapshot,std::move(options));
        ImGui::End();
        ImGui::Render();
        const float clear[]{.06F, .07F, .09F, 1};
        context->OMSetRenderTargets(1, target.GetAddressOf(), nullptr);
        context->ClearRenderTargetView(target.Get(), clear);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        if (present) swapchain->Present(0, 0);
    }
    bool preview(const std::filesystem::path& path) {
        // Tab bars measure newly submitted labels on their first frame. Draw a
        // second frame before capture so a cold preview includes the tab strip.
        render(false);
        render(false);
        ComPtr<ID3D11Texture2D> source;
        if (FAILED(swapchain->GetBuffer(0, IID_PPV_ARGS(&source)))) return false;
        D3D11_TEXTURE2D_DESC desc{};
        source->GetDesc(&desc);
        desc.Usage = D3D11_USAGE_STAGING;
        desc.BindFlags = 0;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        desc.MiscFlags = 0;
        ComPtr<ID3D11Texture2D> staging;
        if (FAILED(device->CreateTexture2D(&desc, nullptr, &staging))) return false;
        context->CopyResource(staging.Get(), source.Get());
        D3D11_MAPPED_SUBRESOURCE mapping{};
        if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapping))) return false;
        const std::size_t bytes = static_cast<std::size_t>(desc.Width) * desc.Height * 4;
        std::vector<unsigned char> pixels(bytes);
        for (UINT y = 0; y < desc.Height; ++y) {
            const auto* row = static_cast<const unsigned char*>(mapping.pData) + y * mapping.RowPitch;
            auto* destination = pixels.data() + static_cast<std::size_t>(y) * desc.Width * 4;
            for (UINT x = 0; x < desc.Width; ++x) {
                destination[x * 4] = row[x * 4 + 2];
                destination[x * 4 + 1] = row[x * 4 + 1];
                destination[x * 4 + 2] = row[x * 4];
                destination[x * 4 + 3] = 255;
            }
        }
        context->Unmap(staging.Get(), 0);
        BITMAPFILEHEADER file{};
        file.bfType = 0x4D42;
        file.bfOffBits = sizeof(file) + sizeof(BITMAPINFOHEADER);
        file.bfSize = file.bfOffBits + static_cast<DWORD>(bytes);
        BITMAPINFOHEADER info{sizeof(info)};
        info.biWidth = static_cast<LONG>(desc.Width);
        info.biHeight = -static_cast<LONG>(desc.Height);
        info.biPlanes = 1;
        info.biBitCount = 32;
        info.biCompression = BI_RGB;
        info.biSizeImage = static_cast<DWORD>(bytes);
        std::ofstream output(path, std::ios::binary | std::ios::trunc);
        output.write(reinterpret_cast<const char*>(&file), sizeof(file));
        output.write(reinterpret_cast<const char*>(&info), sizeof(info));
        output.write(reinterpret_cast<const char*>(pixels.data()), pixels.size());
        swapchain->Present(0, 0);
        return output.good();
    }
};
std::unique_ptr<Window> window;

LRESULT CALLBACK procedure(HWND handle, UINT message, WPARAM wparam, LPARAM lparam) {
    ScopedConfigurationSelection automatic_routing;
    auto* state = reinterpret_cast<Window*>(GetWindowLongPtrW(handle, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        state = static_cast<Window*>(reinterpret_cast<CREATESTRUCTW*>(lparam)->lpCreateParams);
        SetWindowLongPtrW(handle, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(state));
        state->handle = handle;
    }
    if (state && state->imgui) {
        ImGui::SetCurrentContext(state->imgui);
        if (ImGui_ImplWin32_WndProcHandler(handle, message, wparam, lparam)) return TRUE;
    }
    switch (message) {
    case WM_TIMER:
        if (state && wparam == kRenderTimer) { tick_benchmark();state->render(); return 0; }
        break;
    case WM_SIZE:
        if (state && state->swapchain && wparam != SIZE_MINIMIZED) {
            state->context->OMSetRenderTargets(0, nullptr, nullptr);
            state->target.Reset();
            state->swapchain->ResizeBuffers(0, LOWORD(lparam), HIWORD(lparam), DXGI_FORMAT_UNKNOWN, 0);
            state->render_target();
        }
        return 0;
    case WM_CLOSE:
        if (state) state->finish_edits();
        ShowWindow(handle, SW_HIDE);
        if (!GetWindow(handle, GW_OWNER)) PostQuitMessage(0);
        return 0;
    case WM_ERASEBKGND: return TRUE;
    }
    return DefWindowProcW(handle, message, wparam, lparam);
}
} // namespace

bool show_settings_window(HWND owner) noexcept {
    try {
        if (!window) {
            WNDCLASSEXW cls{sizeof(cls)};
            cls.lpfnWndProc = procedure;
            cls.hInstance = GetModuleHandleW(nullptr);
            cls.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
            cls.lpszClassName = kClassName;
            if (!RegisterClassExW(&cls) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return false;
            auto candidate = std::make_unique<Window>();
            const auto title=L"OFXR-BRIDGE 0.4.0 (v"+std::to_wstring(XRFG_IMPLEMENTATION_VERSION)+L") - Settings";
            RECT frame{0, 0, 1160, 840};
            AdjustWindowRectEx(&frame, WS_OVERLAPPEDWINDOW, FALSE, WS_EX_APPWINDOW);
            const HWND handle = CreateWindowExW(WS_EX_APPWINDOW, kClassName,
                title.c_str(), WS_OVERLAPPEDWINDOW,
                CW_USEDEFAULT, CW_USEDEFAULT, frame.right - frame.left, frame.bottom - frame.top, owner, nullptr,
                cls.hInstance, candidate.get());
            if (!handle || !candidate->initialize()) {
                if (handle) DestroyWindow(handle);
                return false;
            }
            SetTimer(handle, kRenderTimer, 33, nullptr);
            window = std::move(candidate);
        }
        window->widgets.dlssg_profile_loaded=false; // Reopening after another game restores the new remembered target.
        ShowWindow(window->handle, SW_SHOW);
        SetForegroundWindow(window->handle);
        window->render();
        return true;
    } catch (...) { return false; }
}
void close_settings_window() noexcept {
    if (window) {
        window->finish_edits();
        KillTimer(window->handle, kRenderTimer);
        DestroyWindow(window->handle);
        window.reset();
    }
}
bool save_settings_preview(const std::filesystem::path& output, int section, bool headset) noexcept {
    try {
        if (!window) return false;
        window->widgets.section = section;
        if (headset) {
            RECT frame{0, 0, 1024, 768};
            AdjustWindowRectEx(&frame, WS_OVERLAPPEDWINDOW, FALSE, WS_EX_APPWINDOW);
            SetWindowPos(window->handle, nullptr, 0, 0, frame.right - frame.left, frame.bottom - frame.top,
                SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
            ImGui::SetCurrentContext(window->imgui);
            window->headset_preview = true;
            apply_settings_style(true);
        }
        return window->preview(output);
    }
    catch (...) { return false; }
}
} // namespace xrfg::autonomous

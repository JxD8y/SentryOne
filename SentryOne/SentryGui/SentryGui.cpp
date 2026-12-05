#include <windows.h>
#include <d3d11.h>
#include <tchar.h>
#include <string>
#include <vector>
#include <functional>
#include <dwmapi.h>

#include "imgui.h"
#include "backends/imgui_impl_win32.h"
#include "backends/imgui_impl_dx11.h"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dwmapi.lib")

// DirectX 11 globals
static ID3D11Device* g_pd3dDevice = nullptr;
static ID3D11DeviceContext* g_pd3dDeviceContext = nullptr;
static IDXGISwapChain* g_pSwapChain = nullptr;
static ID3D11RenderTargetView* g_mainRenderTargetView = nullptr;
static UINT g_ResizeWidth = 0, g_ResizeHeight = 0;

static UINT win_width = 640, win_height = 480;

bool CreateDeviceD3D(HWND hWnd);
void CleanupDeviceD3D();
void CreateRenderTarget();
void CleanupRenderTarget();

LRESULT WINAPI WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

void RenderSentryWindow() {

    // --- Persistent UI State ---
	static float dpi_scale = 1.0f;
    static char password[128] = "";
    static bool show_password = false;
    static bool show_debug_pane = false;
    static bool is_unlocking = false;
    static std::string status_message = "";
    static bool status_is_error = false;
    static std::vector<std::string> debug_logs = {
        "[INIT] UI Loaded!"
    };

    static std::string enc_alg_name = "XTS-AES-256";
    static std::string vol_name = "NVMe_Data";
    static std::string vol_sym_name = "D:\\";
    static std::string vol_cap = "1.0 TB";
    static std::string vol_sect = "4096B";

    // --- 1. Full-Viewport Background Window ---
    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
    ImGui::SetNextWindowSize(ImVec2(win_width, win_height));

    ImGuiWindowFlags bg_flags = ImGuiWindowFlags_NoTitleBar
        | ImGuiWindowFlags_NoResize
        | ImGuiWindowFlags_NoMove
        | ImGuiWindowFlags_NoCollapse
        | ImGuiWindowFlags_NoBringToFrontOnFocus
        | ImGuiWindowFlags_NoScrollbar;

    // Deep slate background palette
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.075f, 0.082f, 0.102f, 1.00f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);

    if (ImGui::Begin("##MainBackground", nullptr, bg_flags))
    {
        // Reserve bottom space if the debug drawer is open
        float debug_pane_height = show_debug_pane ? (160.0f * dpi_scale) : 0.0f;
        float available_height = win_height - debug_pane_height;

        // --- 2. Centered Modern Password Card ---
        float card_width = 430.0f * dpi_scale;
        float card_height = 295.0f * dpi_scale;
        ImVec2 card_pos(
            (win_width - card_width) * 0.5f,
            (available_height - card_height) * 0.5f
        );
        if (card_pos.y < 20.0f * dpi_scale) card_pos.y = 20.0f * dpi_scale;

        ImGui::SetCursorPos(card_pos);

        // Card styling
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.110f, 0.122f, 0.149f, 1.00f));
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.200f, 0.224f, 0.275f, 1.00f));
        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 10.0f * dpi_scale);
        ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(28.0f * dpi_scale, 24.0f * dpi_scale));

        if (ImGui::BeginChild("##AuthCard", ImVec2(card_width, card_height), ImGuiChildFlags_Borders, ImGuiWindowFlags_NoScrollbar))
        {
            // App & Technology Header
            ImGui::TextColored(ImVec4(0.38f, 0.65f, 0.98f, 1.00f), "SentryOne");
            ImGui::SameLine();
            ImGui::TextDisabled("|  %s", enc_alg_name.c_str());

            ImGui::Dummy(ImVec2(0.0f, 6.0f * dpi_scale));

            // Main Prompt Heading
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.96f, 0.98f, 1.00f));
            ImGui::Text("Unlock Encrypted Volume %s", vol_sym_name.c_str());
            ImGui::PopStyleColor();

            ImGui::TextColored(ImVec4(0.58f, 0.63f, 0.72f, 1.00f), "Volume: %s (%s) • Sector %s", vol_name.c_str(), vol_cap.c_str(), vol_sect.c_str());

            ImGui::Dummy(ImVec2(0.0f, 14.0f * dpi_scale));

            // Password Input + Show/Hide Toggle
            float content_width = ImGui::GetContentRegionAvail().x;
            float toggle_btn_width = 58.0f * dpi_scale;
            float spacing = 8.0f * dpi_scale;

            ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.067f, 0.075f, 0.094f, 1.00f));
            ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ImVec4(0.085f, 0.095f, 0.120f, 1.00f));
            ImGui::PushStyleColor(ImGuiCol_FrameBgActive, ImVec4(0.095f, 0.105f, 0.135f, 1.00f));
            ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 6.0f * dpi_scale);
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(12.0f * dpi_scale, 9.0f * dpi_scale));

            ImGui::SetNextItemWidth(content_width - toggle_btn_width - spacing);
            ImGuiInputTextFlags input_flags = ImGuiInputTextFlags_EnterReturnsTrue;
            if (!show_password)
                input_flags |= ImGuiInputTextFlags_Password;

            bool submitted = ImGui::InputTextWithHint("##PassInput", "Enter volume passphrase...", password, IM_ARRAYSIZE(password), input_flags);

            ImGui::SameLine(0.0f, spacing);

            // Show / Hide Button
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.16f, 0.18f, 0.22f, 1.00f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.22f, 0.25f, 0.30f, 1.00f));
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.14f, 0.16f, 0.20f, 1.00f));
            bool isDia = true;
            if (ImGui::Button(show_password ? "Hide" : "Show", ImVec2(toggle_btn_width, 0.0f)))
            {
                show_password = !show_password;
            }
            ImGui::PopStyleColor(3);

            ImGui::Dummy(ImVec2(0.0f, 12.0f * dpi_scale));

            // Primary Unlock Action Button (Accent Blue)
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.23f, 0.51f, 0.96f, 1.00f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.31f, 0.58f, 0.98f, 1.00f));
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.18f, 0.43f, 0.85f, 1.00f));

            if (ImGui::Button("Unlock Drive", ImVec2(content_width, 36.0f * dpi_scale)) || submitted)
            {
                if (std::strlen(password) == 0)
                {
                    status_message = "Passphrase cannot be empty.";
                    status_is_error = true;
                    debug_logs.push_back("[WARN] Empty passphrase submission rejected.");
                }
                else
                {
                    status_message = "Deriving Argon2id key & verifying header...";
                    status_is_error = false;
                    debug_logs.push_back("[AUTH] Attempting header decryption with Argon2id...");
                }
            }
            ImGui::PopStyleColor(3);
            ImGui::PopStyleVar(2);
            ImGui::PopStyleColor(3);

            // Status / Validation Line
            ImGui::Dummy(ImVec2(0.0f, 6.0f * dpi_scale));
            if (!status_message.empty())
            {
                ImVec4 status_col = status_is_error
                    ? ImVec4(0.96f, 0.38f, 0.38f, 1.00f)  // Soft red
                    : ImVec4(0.30f, 0.82f, 0.55f, 1.00f); // Emerald green
                ImGui::TextColored(status_col, "%s", status_message.c_str());
            }
            else
            {
                ImGui::TextDisabled("Hardware AES-NI acceleration active.");
            }
        }
        ImGui::EndChild();
        ImGui::PopStyleVar(3);
        ImGui::PopStyleColor(2);

        float toggle_w = 125.0f * dpi_scale;
        float toggle_h = 26.0f * dpi_scale;
        float margin = 12.0f * dpi_scale;

        ImGui::SetCursorPos(ImVec2(
            win_width - toggle_w - margin,
            win_height - toggle_h - margin - (show_debug_pane ? debug_pane_height : 45)
        ));

        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.13f, 0.14f, 0.18f, 0.95f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.19f, 0.21f, 0.26f, 1.00f));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 5.0f * dpi_scale);

        if (ImGui::Button(show_debug_pane ? "Hide Debug" : "Debug Log", ImVec2(toggle_w, toggle_h)))
        {
            show_debug_pane = !show_debug_pane;
        }
        ImGui::PopStyleVar();
        ImGui::PopStyleColor(2);

        if (show_debug_pane)
        {
            ImGui::SetCursorPos(ImVec2(0.0f, win_height - debug_pane_height));

            ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.050f, 0.055f, 0.070f, 1.00f));
            ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.180f, 0.200f, 0.250f, 1.00f));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f * dpi_scale, 10.0f * dpi_scale));

            if (ImGui::BeginChild("##DebugPane", ImVec2(win_width, debug_pane_height), ImGuiChildFlags_Borders))
            {
                // Toolbar row inside debug pane
                ImGui::TextColored(ImVec4(0.38f, 0.65f, 0.98f, 1.00f), "DIAGNOSTICS & CRYPTO LOG");
                ImGui::SameLine(win_width - (90.0f * dpi_scale));
                if (ImGui::SmallButton("Clear Log"))
                {
                    debug_logs.clear();
                }

                ImGui::Separator();

                // Scrollable log output
                ImGui::BeginChild("##LogScrollRegion", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None);
                for (const auto& entry : debug_logs)
                {
                    if (entry.find("[WARN]") != std::string::npos || entry.find("[ERR]") != std::string::npos)
                        ImGui::TextColored(ImVec4(0.96f, 0.55f, 0.35f, 1.00f), "%s", entry.c_str());
                    else if (entry.find("[AUTH]") != std::string::npos)
                        ImGui::TextColored(ImVec4(0.35f, 0.82f, 0.58f, 1.00f), "%s", entry.c_str());
                    else
                        ImGui::TextColored(ImVec4(0.68f, 0.72f, 0.80f, 1.00f), "%s", entry.c_str());
                }
                if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY())
                    ImGui::SetScrollHereY(1.0f);
                ImGui::EndChild();
            }
            ImGui::EndChild();
            ImGui::PopStyleVar();
            ImGui::PopStyleColor(2);
        }
    }
    ImGui::End();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor();

}

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, PWSTR lpCmdLine, int nShowCmd)
{
    UNREFERENCED_PARAMETER(hPrevInstance);
    UNREFERENCED_PARAMETER(lpCmdLine);
    ImGui_ImplWin32_EnableDpiAwareness();

    WNDCLASSEXW wc = {
        sizeof(wc), CS_CLASSDC, WndProc, 0L, 0L,
        hInstance, nullptr, nullptr, nullptr, nullptr,
        L"ImGuiDX11Class", nullptr
    };
    ::RegisterClassExW(&wc);

    HWND hwnd = ::CreateWindowW(
        wc.lpszClassName, L"SentryOne",
        WS_OVERLAPPEDWINDOW & ~WS_THICKFRAME & ~WS_MAXIMIZEBOX, 100, 100, win_width, win_height,
        nullptr, nullptr, wc.hInstance, nullptr
    );

    COLORREF captionColor = RGB(30, 30, 30);
    DwmSetWindowAttribute(hwnd, DWMWA_CAPTION_COLOR, &captionColor, sizeof(captionColor));

    // Set title bar text color
    COLORREF textColor = RGB(255, 255, 255);
    DwmSetWindowAttribute(hwnd, DWMWA_TEXT_COLOR, &textColor, sizeof(textColor));

    if (!CreateDeviceD3D(hwnd))
    {
        CleanupDeviceD3D();
        ::UnregisterClassW(wc.lpszClassName, wc.hInstance);
        return 1;
    }

    ::ShowWindow(hwnd, nShowCmd);
    ::UpdateWindow(hwnd);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    ImFont* font = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\seguisb.ttf", floorf(18.0f));

    if (font == nullptr)
    {
        io.Fonts->AddFontDefault();
    }

    ImGui::StyleColorsDark();
    

    ImGui_ImplWin32_Init(hwnd);
    ImGui_ImplDX11_Init(g_pd3dDevice, g_pd3dDeviceContext);

    float clear_color[4] = { 0.12f, 0.14f, 0.18f, 1.00f };

    bool done = false;
    while (!done)
    {
        MSG msg;
        while (::PeekMessage(&msg, nullptr, 0U, 0U, PM_REMOVE))
        {
            ::TranslateMessage(&msg);
            ::DispatchMessage(&msg);
            if (msg.message == WM_QUIT)
                done = true;
        }
        if (done)
            break;

        if (g_ResizeWidth != 0 && g_ResizeHeight != 0)
        {
            CleanupRenderTarget();
            g_pSwapChain->ResizeBuffers(0, g_ResizeWidth, g_ResizeHeight, DXGI_FORMAT_UNKNOWN, 0);
            g_ResizeWidth = g_ResizeHeight = 0;
            CreateRenderTarget();
        }

        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();

		RenderSentryWindow();

        ImGui::Render();
        g_pd3dDeviceContext->OMSetRenderTargets(1, &g_mainRenderTargetView, nullptr);
        g_pd3dDeviceContext->ClearRenderTargetView(g_mainRenderTargetView, clear_color);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());

        g_pSwapChain->Present(1, 0);
    }

    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();

    CleanupDeviceD3D();
    ::DestroyWindow(hwnd);
    ::UnregisterClassW(wc.lpszClassName, wc.hInstance);

    return 0;
}

// Dx helpers
bool CreateDeviceD3D(HWND hWnd)
{
    DXGI_SWAP_CHAIN_DESC sd = {};
    sd.BufferCount = 2;
    sd.BufferDesc.Width = 0;
    sd.BufferDesc.Height = 0;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferDesc.RefreshRate.Numerator = 60;
    sd.BufferDesc.RefreshRate.Denominator = 1;
    sd.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hWnd;
    sd.SampleDesc.Count = 1;
    sd.SampleDesc.Quality = 0;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    UINT createDeviceFlags = 0;
    D3D_FEATURE_LEVEL featureLevel;
    const D3D_FEATURE_LEVEL featureLevelArray[2] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0 };

    HRESULT res = D3D11CreateDeviceAndSwapChain(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, createDeviceFlags,
        featureLevelArray, 2, D3D11_SDK_VERSION, &sd,
        &g_pSwapChain, &g_pd3dDevice, &featureLevel, &g_pd3dDeviceContext
    );

    if (res != S_OK)
        return false;

    CreateRenderTarget();
    return true;
}

void CleanupDeviceD3D()
{
    CleanupRenderTarget();
    if (g_pSwapChain) { g_pSwapChain->Release(); g_pSwapChain = nullptr; }
    if (g_pd3dDeviceContext) { g_pd3dDeviceContext->Release(); g_pd3dDeviceContext = nullptr; }
    if (g_pd3dDevice) { g_pd3dDevice->Release(); g_pd3dDevice = nullptr; }
}

void CreateRenderTarget()
{
    ID3D11Texture2D* pBackBuffer = nullptr;
    g_pSwapChain->GetBuffer(0, IID_PPV_ARGS(&pBackBuffer));
    if (pBackBuffer)
    {
        g_pd3dDevice->CreateRenderTargetView(pBackBuffer, nullptr, &g_mainRenderTargetView);
        pBackBuffer->Release();
    }
}

void CleanupRenderTarget()
{
    if (g_mainRenderTargetView)
    {
        g_mainRenderTargetView->Release();
        g_mainRenderTargetView = nullptr;
    }
}

LRESULT WINAPI WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam))
        return true;

    switch (msg)
    {
    case WM_SIZE:
        if (wParam == SIZE_MINIMIZED)
            return 0;
        g_ResizeWidth = (UINT)LOWORD(lParam);
        g_ResizeHeight = (UINT)HIWORD(lParam);
        return 0;

    case WM_SYSCOMMAND:
        if ((wParam & 0xfff0) == SC_KEYMENU) // Disable ALT application menu
            return 0;
        break;

    case WM_DESTROY:
        ::PostQuitMessage(0);
        return 0;
    }
    return ::DefWindowProcW(hWnd, msg, wParam, lParam);
}
#include <windows.h>
#include <d3d11.h>
#include <shellapi.h>
#include <dwmapi.h>
#include <tchar.h>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>
#include <thread>
#include <mutex>
#include <atomic>

#include "imgui.h"
#include "backends/imgui_impl_win32.h"
#include "backends/imgui_impl_dx11.h"

#include "DriverClient.h"
#include "VolumeProgress.h"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "advapi32.lib")

#ifndef DWMWA_CAPTION_COLOR
#define DWMWA_CAPTION_COLOR 35
#endif
#ifndef DWMWA_TEXT_COLOR
#define DWMWA_TEXT_COLOR 36
#endif

// DirectX 11 globals
static ID3D11Device*           g_pd3dDevice = nullptr;
static ID3D11DeviceContext*    g_pd3dDeviceContext = nullptr;
static IDXGISwapChain*         g_pSwapChain = nullptr;
static ID3D11RenderTargetView* g_mainRenderTargetView = nullptr;
static UINT g_ResizeWidth = 0, g_ResizeHeight = 0;

static UINT g_WinWidth = 680;
static UINT g_WinHeight = 500;
static HWND g_MainHwnd = nullptr;

enum class AppMode
{
    Manager,
    Unlock,
    Protect,
    Lock,
    Unprotect
};

struct AppState
{
    AppMode Mode = AppMode::Manager;
    bool    OpenAfterUnlock = false;
    bool    ShouldQuit = false;
    bool    ShowDebugPane = false;
    bool    ShowPassword = false;
    bool    UnprotectConfirmed = false;
    bool    DriverConnected = false;
    DWORD   LastDriverError = ERROR_SUCCESS;

    std::wstring TargetArg;
    SENTRYONE_VOLUME_INFO TargetVolume = {};
    bool    HasTargetVolume = false;
    std::wstring TargetLabel;
    std::wstring TargetFs;
    ULONGLONG TargetSizeBytes = 0;

    std::vector<SENTRYONE_VOLUME_INFO> Volumes;

    char Password[SENTRYONE_MAX_PASSPHRASE_LEN + 1] = {};
    char ConfirmPassword[SENTRYONE_MAX_PASSPHRASE_LEN + 1] = {};

    std::string StatusMessage;
    bool        StatusIsError = false;
    bool        StatusIsSuccess = false;
    std::vector<std::string> DebugLogs;

    // Async migration state (Protect / Unprotect with native Explorer IProgressDialog)
    std::atomic<bool> MigrationRunning{ false };
    std::atomic<bool> MigrationDone{ false };
    std::thread       MigrationThread;
    std::mutex        MigrationMutex;
    SentryProgress::VolumeMigrationResult MigrationResult;
};

static AppState g_App;

static void AddLog(const std::string& msg)
{
    g_App.DebugLogs.push_back(msg);
    if (g_App.DebugLogs.size() > 200)
        g_App.DebugLogs.erase(g_App.DebugLogs.begin());
}

static std::string WideToUtf8(const std::wstring& ws)
{
    if (ws.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), (int)ws.size(), nullptr, 0, nullptr, nullptr);
    std::string s(len, '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), (int)ws.size(), s.data(), len, nullptr, nullptr);
    return s;
}

static std::string FormatBytes(ULONGLONG bytes)
{
    const char* units[] = { "B", "KB", "MB", "GB", "TB" };
    double val = (double)bytes;
    int idx = 0;
    while (val >= 1024.0 && idx < 4)
    {
        val /= 1024.0;
        idx++;
    }
    char buf[64];
    sprintf_s(buf, "%.1f %s", val, units[idx]);
    return buf;
}

static void ScrubPasswords()
{
    SecureZeroMemory(g_App.Password, sizeof(g_App.Password));
    SecureZeroMemory(g_App.ConfirmPassword, sizeof(g_App.ConfirmPassword));
}

// Publishes volume states to HKLM so unelevated Explorer (SentryShell.dll)
// can render lock/unlocked overlays & context menus without a background service.
static void PublishVolumeStatesToRegistry(const std::vector<SENTRYONE_VOLUME_INFO>& vols)
{
    HKEY hKey = nullptr;
    if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\SentryOne\\VolumeStates",
        0, nullptr, 0, KEY_WRITE, nullptr, &hKey, nullptr) != ERROR_SUCCESS)
    {
        return;
    }

    bool present[26] = {};
    for (const auto& v : vols)
    {
        WCHAR colon[3];
        if (SentryClient::NormalizeDriveColon(v.MountPoint, colon))
        {
            int idx = colon[0] - L'A';
            if (idx >= 0 && idx < 26)
            {
                present[idx] = true;
                WCHAR name[2] = { colon[0], L'\0' };
                DWORD stateVal = (DWORD)v.State;
                RegSetValueExW(hKey, name, 0, REG_DWORD, (const BYTE*)&stateVal, sizeof(stateVal));
            }
        }
    }

    // Remove only drive letters that are no longer mounted (avoids overlay flicker)
    for (int i = 0; i < 26; i++)
    {
        if (!present[i])
        {
            WCHAR name[2] = { (WCHAR)(L'A' + i), L'\0' };
            RegDeleteValueW(hKey, name);
        }
    }

    RegCloseKey(hKey);
}

static void RefreshTargetMetadata()
{
    g_App.TargetLabel.clear();
    g_App.TargetFs.clear();
    g_App.TargetSizeBytes = 0;

    if (!g_App.HasTargetVolume) return;
    SentryClient::GetVolumeLabelAndFs(g_App.TargetVolume.MountPoint, g_App.TargetLabel, g_App.TargetFs);
    SentryClient::GetVolumeSizeBytes(g_App.TargetVolume, g_App.TargetSizeBytes, nullptr);
}

static void RefreshVolumes()
{
    g_App.Volumes.clear();
    SENTRYONE_QUERY_RESPONSE resp = {};
    DWORD err = ERROR_SUCCESS;
    if (!SentryClient::QueryVolumes(resp, &err))
    {
        g_App.DriverConnected = false;
        g_App.LastDriverError = err;
        AddLog("[ERR] QueryVolumes failed: " + SentryClient::FormatWin32Error(err));
        return;
    }

    g_App.DriverConnected = true;
    g_App.LastDriverError = ERROR_SUCCESS;
    for (ULONG i = 0; i < resp.Count; i++)
        g_App.Volumes.push_back(resp.Volumes[i]);

    PublishVolumeStatesToRegistry(g_App.Volumes);
    AddLog("[DRV] Loaded " + std::to_string(g_App.Volumes.size()) + " volume(s) from SentryDrv.");

    if (!g_App.TargetArg.empty())
    {
        bool matched = false;
        bool allDigits = true;
        for (wchar_t ch : g_App.TargetArg)
        {
            if (ch < L'0' || ch > L'9') { allDigits = false; break; }
        }
        if (allDigits)
        {
            ULONG id = wcstoul(g_App.TargetArg.c_str(), nullptr, 10);
            for (const auto& v : g_App.Volumes)
            {
                if (v.VolumeId == id)
                {
                    g_App.TargetVolume = v;
                    g_App.HasTargetVolume = true;
                    RefreshTargetMetadata();
                    matched = true;
                    break;
                }
            }
        }
        if (!matched)
        {
            WCHAR targetColon[3] = {};
            bool targetIsDrive = SentryClient::NormalizeDriveColon(g_App.TargetArg.c_str(), targetColon);
            for (const auto& v : g_App.Volumes)
            {
                WCHAR volColon[3] = {};
                bool match = false;
                if (targetIsDrive && SentryClient::NormalizeDriveColon(v.MountPoint, volColon))
                    match = (volColon[0] == targetColon[0]);
                else
                    match = (_wcsicmp(v.MountPoint, g_App.TargetArg.c_str()) == 0 ||
                             _wcsicmp(v.DeviceName, g_App.TargetArg.c_str()) == 0);
                if (match)
                {
                    g_App.TargetVolume = v;
                    g_App.HasTargetVolume = true;
                    RefreshTargetMetadata();
                    matched = true;
                    break;
                }
            }
        }
        if (!matched)
        {
            g_App.HasTargetVolume = false;
            g_App.StatusMessage = "Volume not found: " + WideToUtf8(g_App.TargetArg);
            g_App.StatusIsError = true;
            AddLog("[WARN] " + g_App.StatusMessage);
        }
    }
}

static bool RegisterShellExtension(bool install)
{
    WCHAR exePath[MAX_PATH + 1] = {};
    if (!GetModuleFileNameW(nullptr, exePath, MAX_PATH))
        return false;

    WCHAR* slash = wcsrchr(exePath, L'\\');
    if (!slash) return false;
    *(slash + 1) = L'\0';

    std::wstring dllPath = exePath;
    dllPath += L"SentryShell.dll";

    if (GetFileAttributesW(dllPath.c_str()) == INVALID_FILE_ATTRIBUTES)
    {
        g_App.StatusMessage = "SentryShell.dll not found next to SentryGui.exe.";
        g_App.StatusIsError = true;
        AddLog("[ERR] Missing " + WideToUtf8(dllPath));
        return false;
    }

    std::wstring args = install ? L"/s \"" : L"/u /s \"";
    args += dllPath + L"\"";

    SHELLEXECUTEINFOW sei = {};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.lpVerb = L"runas";
    sei.lpFile = L"regsvr32.exe";
    sei.lpParameters = args.c_str();
    sei.nShow = SW_HIDE;

    if (!ShellExecuteExW(&sei))
    {
        g_App.StatusMessage = "Failed to invoke regsvr32: " + SentryClient::FormatWin32Error(GetLastError());
        g_App.StatusIsError = true;
        AddLog("[ERR] " + g_App.StatusMessage);
        return false;
    }

    DWORD exitCode = 1;
    if (sei.hProcess)
    {
        WaitForSingleObject(sei.hProcess, 10000);
        GetExitCodeProcess(sei.hProcess, &exitCode);
        CloseHandle(sei.hProcess);
    }

    if (exitCode == 0)
    {
        g_App.StatusMessage = install
            ? "Explorer shell extension registered. Restart Explorer if overlays do not appear immediately."
            : "Explorer shell extension unregistered.";
        g_App.StatusIsError = false;
        g_App.StatusIsSuccess = true;
        AddLog(std::string("[SHELL] ") + g_App.StatusMessage);
        return true;
    }

    g_App.StatusMessage = "regsvr32 failed (exit code " + std::to_string(exitCode) + "). Ensure Admin privileges.";
    g_App.StatusIsError = true;
    AddLog("[ERR] " + g_App.StatusMessage);
    return false;
}

static bool ExecuteLockVolume(const SENTRYONE_VOLUME_INFO& vol)
{
    if (SentryClient::IsSystemDrive(vol.MountPoint))
    {
        g_App.StatusMessage = "Locking the Windows system drive is blocked.";
        g_App.StatusIsError = true;
        g_App.StatusIsSuccess = false;
        AddLog("[ERR] " + g_App.StatusMessage);
        return false;
    }

    DWORD err = ERROR_SUCCESS;
    HANDLE hLockedVol = INVALID_HANDLE_VALUE;
    AddLog("[DRV] Locking and dismounting " + WideToUtf8(vol.MountPoint[0] ? vol.MountPoint : vol.DeviceName) + "...");
    if (!SentryClient::LockAndDismountVolume(vol, &hLockedVol, &err))
    {
        g_App.StatusMessage = "Could not lock and dismount volume (close open files/windows on this drive): " + SentryClient::FormatWin32Error(err);
        g_App.StatusIsError = true;
        g_App.StatusIsSuccess = false;
        AddLog("[ERR] " + g_App.StatusMessage);
        return false;
    }

    bool ok = SentryClient::LockVolume(vol.VolumeId, &err);
    if (hLockedVol != INVALID_HANDLE_VALUE)
    {
        DWORD br = 0;
        DeviceIoControl(hLockedVol, FSCTL_UNLOCK_VOLUME, nullptr, 0, nullptr, 0, &br, nullptr);
        CloseHandle(hLockedVol);
    }

    if (!ok)
    {
        g_App.StatusMessage = "Lock failed: " + SentryClient::FormatWin32Error(err);
        g_App.StatusIsError = true;
        g_App.StatusIsSuccess = false;
        AddLog("[ERR] " + g_App.StatusMessage);
        return false;
    }

    RefreshVolumes();
    SentryClient::NotifyShellDriveChanged(vol.MountPoint);

    g_App.StatusMessage = "Volume locked and key scrubbed from kernel RAM.";
    g_App.StatusIsError = false;
    g_App.StatusIsSuccess = true;
    AddLog("[AUTH] Volume " + std::to_string(vol.VolumeId) + " locked.");
    return true;
}

static void StartProtectMigration(const SENTRYONE_VOLUME_INFO& vol, std::string passphrase)
{
    if (g_App.MigrationRunning.load())
        return;

    if (g_App.MigrationThread.joinable())
        g_App.MigrationThread.join();

    g_App.MigrationRunning.store(true);
    g_App.MigrationDone.store(false);
    g_App.StatusMessage = "Protecting volume — see Explorer progress dialog...";
    g_App.StatusIsError = false;
    g_App.StatusIsSuccess = false;
    AddLog("[AUTH] Starting AES-256-XTS protection with Explorer progress dialog...");

    HWND hwnd = g_MainHwnd;
    g_App.MigrationThread = std::thread([hwnd, vol, pw = std::move(passphrase)]() mutable {
        auto res = SentryProgress::ProtectVolumeWithProgress(hwnd, vol, pw.data(), pw.size());
        if (!pw.empty())
            SecureZeroMemory(pw.data(), pw.size());

        {
            std::lock_guard<std::mutex> lock(g_App.MigrationMutex);
            g_App.MigrationResult = std::move(res);
        }
        g_App.MigrationRunning.store(false);
        g_App.MigrationDone.store(true);
    });
}

static void StartUnprotectMigration(const SENTRYONE_VOLUME_INFO& vol)
{
    if (g_App.MigrationRunning.load())
        return;

    if (g_App.MigrationThread.joinable())
        g_App.MigrationThread.join();

    g_App.MigrationRunning.store(true);
    g_App.MigrationDone.store(false);
    g_App.StatusMessage = "Removing protection — see Explorer progress dialog...";
    g_App.StatusIsError = false;
    g_App.StatusIsSuccess = false;
    AddLog("[AUTH] Starting unprotect migration with Explorer progress dialog...");

    HWND hwnd = g_MainHwnd;
    g_App.MigrationThread = std::thread([hwnd, vol]() {
        auto res = SentryProgress::UnprotectVolumeWithProgress(hwnd, vol);
        {
            std::lock_guard<std::mutex> lock(g_App.MigrationMutex);
            g_App.MigrationResult = std::move(res);
        }
        g_App.MigrationRunning.store(false);
        g_App.MigrationDone.store(true);
    });
}

static void PollMigrationCompletion()
{
    if (!g_App.MigrationDone.exchange(false))
        return;

    if (g_App.MigrationThread.joinable())
        g_App.MigrationThread.join();

    SentryProgress::VolumeMigrationResult res;
    {
        std::lock_guard<std::mutex> lock(g_App.MigrationMutex);
        res = std::move(g_App.MigrationResult);
    }

    g_App.StatusMessage = res.Message;
    g_App.StatusIsSuccess = res.Success;
    g_App.StatusIsError = !res.Success && !res.Cancelled;
    AddLog((res.Success ? "[AUTH] " : (res.Cancelled ? "[WARN] " : "[ERR] ")) + res.Message);

    RefreshVolumes();
    if (g_App.HasTargetVolume)
        SentryClient::NotifyShellDriveChanged(g_App.TargetVolume.MountPoint);

    if (res.Success && !res.BackupPreserved &&
        (g_App.Mode == AppMode::Protect || g_App.Mode == AppMode::Unprotect))
    {
        g_App.Mode = AppMode::Manager;
    }
}

static void PushAccentButtonColors()
{
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.23f, 0.51f, 0.96f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.31f, 0.58f, 0.98f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.18f, 0.43f, 0.85f, 1.00f));
}

static void PushDangerButtonColors()
{
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.76f, 0.24f, 0.24f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.86f, 0.31f, 0.31f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.64f, 0.19f, 0.19f, 1.00f));
}

static void PushSecondaryButtonColors()
{
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.16f, 0.18f, 0.22f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.22f, 0.25f, 0.30f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.14f, 0.16f, 0.20f, 1.00f));
}

static void PushInputStyle()
{
    ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.067f, 0.075f, 0.094f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ImVec4(0.085f, 0.095f, 0.120f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, ImVec4(0.095f, 0.105f, 0.135f, 1.00f));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 6.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(12.0f, 9.0f));
}

static void PopInputStyle()
{
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(3);
}

static std::string VolumeDisplayName(const SENTRYONE_VOLUME_INFO& vol)
{
    if (vol.MountPoint[0] != L'\0')
        return WideToUtf8(vol.MountPoint) + "\\";
    return WideToUtf8(vol.DeviceName);
}

static void RenderVolumeSubtitle()
{
    std::string meta = "Device: " + WideToUtf8(g_App.TargetVolume.DeviceName);
    if (!g_App.TargetLabel.empty())
        meta = WideToUtf8(g_App.TargetLabel) + "  |  " + meta;
    if (g_App.TargetSizeBytes > 0)
        meta += "  (" + FormatBytes(g_App.TargetSizeBytes) + ")";
    ImGui::TextColored(ImVec4(0.58f, 0.63f, 0.72f, 1.00f), "%s", meta.c_str());
}

static void RenderStatusLine()
{
    ImGui::Dummy(ImVec2(0.0f, 6.0f));
    if (!g_App.StatusMessage.empty())
    {
        ImVec4 col = g_App.StatusIsError
            ? ImVec4(0.96f, 0.38f, 0.38f, 1.00f)
            : (g_App.StatusIsSuccess ? ImVec4(0.30f, 0.82f, 0.55f, 1.00f) : ImVec4(0.95f, 0.75f, 0.30f, 1.00f));
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextColored(col, "%s", g_App.StatusMessage.c_str());
        ImGui::PopTextWrapPos();
    }
    else
    {
        ImGui::TextDisabled("Direct kernel CNG AES-256-XTS encryption active.");
    }
}

static void SwitchToVolumeMode(AppMode mode, const SENTRYONE_VOLUME_INFO& vol)
{
    ScrubPasswords();
    g_App.Mode = mode;
    g_App.TargetVolume = vol;
    g_App.TargetArg = vol.MountPoint[0] ? vol.MountPoint : vol.DeviceName;
    g_App.HasTargetVolume = true;
    g_App.UnprotectConfirmed = false;
    g_App.StatusMessage.clear();
    g_App.StatusIsError = false;
    g_App.StatusIsSuccess = false;
    RefreshTargetMetadata();
}

static void RenderManagerCard(float cardWidth, float cardHeight)
{
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.110f, 0.122f, 0.149f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.200f, 0.224f, 0.275f, 1.00f));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 10.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(24.0f, 20.0f));

    if (ImGui::BeginChild("##ManagerCard", ImVec2(cardWidth, cardHeight), ImGuiChildFlags_Borders))
    {
        ImGui::TextColored(ImVec4(0.38f, 0.65f, 0.98f, 1.00f), "SentryOne");
        ImGui::SameLine();
        ImGui::TextDisabled("|  XTS-AES-256 Volume Manager");

        ImGui::SameLine(cardWidth - 110.0f);
        PushSecondaryButtonColors();
        if (ImGui::SmallButton("Refresh"))
            RefreshVolumes();
        ImGui::PopStyleColor(3);

        ImGui::Dummy(ImVec2(0.0f, 8.0f));
        ImGui::Separator();
        ImGui::Dummy(ImVec2(0.0f, 6.0f));

        if (!g_App.DriverConnected)
        {
            ImGui::TextColored(ImVec4(0.96f, 0.38f, 0.38f, 1.00f), "%s",
                SentryClient::FormatWin32Error(g_App.LastDriverError).c_str());
        }
        else if (g_App.Volumes.empty())
        {
            ImGui::TextDisabled("No volumes reported by SentryDrv.");
        }
        else
        {
            ImGui::BeginChild("##VolumeListScroll", ImVec2(0.0f, cardHeight - 135.0f), ImGuiChildFlags_None);
            for (const auto& vol : g_App.Volumes)
            {
                ImGui::PushID((int)vol.VolumeId);
                std::string title = VolumeDisplayName(vol);
                ImVec4 stateCol = ImVec4(0.60f, 0.65f, 0.72f, 1.00f);
                if (vol.State == SentryOneStateProtectedLocked)
                    stateCol = ImVec4(0.96f, 0.72f, 0.22f, 1.00f);
                else if (vol.State == SentryOneStateProtectedUnlocked)
                    stateCol = ImVec4(0.30f, 0.82f, 0.55f, 1.00f);

                ImGui::TextColored(ImVec4(0.95f, 0.96f, 0.98f, 1.00f), "%s", title.c_str());
                ImGui::SameLine(130.0f);
                ImGui::TextColored(stateCol, "%s", SentryClient::StateToLabel(vol.State));

                float btnX = cardWidth - 210.0f;
                ImGui::SameLine(btnX);
                bool isSysDrive = SentryClient::IsSystemDrive(vol.MountPoint);
                if (vol.State == SentryOneStateUnprotected)
                {
                    ImGui::BeginDisabled(isSysDrive);
                    PushAccentButtonColors();
                    if (ImGui::SmallButton(isSysDrive ? "System" : "Protect"))
                        SwitchToVolumeMode(AppMode::Protect, vol);
                    ImGui::PopStyleColor(3);
                    ImGui::EndDisabled();
                }
                else if (vol.State == SentryOneStateProtectedLocked)
                {
                    PushAccentButtonColors();
                    if (ImGui::SmallButton("Unlock"))
                        SwitchToVolumeMode(AppMode::Unlock, vol);
                    ImGui::PopStyleColor(3);
                }
                else
                {
                    ImGui::BeginDisabled(isSysDrive);
                    PushSecondaryButtonColors();
                    if (ImGui::SmallButton("Lock"))
                        ExecuteLockVolume(vol);
                    ImGui::PopStyleColor(3);
                    ImGui::EndDisabled();
                    ImGui::SameLine();
                    PushDangerButtonColors();
                    if (ImGui::SmallButton("Unprotect"))
                        SwitchToVolumeMode(AppMode::Unprotect, vol);
                    ImGui::PopStyleColor(3);
                }

                ImGui::Separator();
                ImGui::PopID();
            }
            ImGui::EndChild();
        }

        ImGui::Dummy(ImVec2(0.0f, 6.0f));
        PushSecondaryButtonColors();
        if (ImGui::Button("Install Explorer Extension"))
            RegisterShellExtension(true);
        ImGui::SameLine();
        if (ImGui::Button("Uninstall Extension"))
            RegisterShellExtension(false);
        ImGui::PopStyleColor(3);

        RenderStatusLine();
    }
    ImGui::EndChild();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(2);
}

static void RenderActionCard(float cardWidth, float cardHeight)
{
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.110f, 0.122f, 0.149f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.200f, 0.224f, 0.275f, 1.00f));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 10.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(28.0f, 24.0f));

    if (ImGui::BeginChild("##AuthCard", ImVec2(cardWidth, cardHeight), ImGuiChildFlags_Borders, ImGuiWindowFlags_NoScrollbar))
    {
        ImGui::TextColored(ImVec4(0.38f, 0.65f, 0.98f, 1.00f), "SentryOne");
        ImGui::SameLine();
        ImGui::TextDisabled("|  XTS-AES-256");

        ImGui::SameLine(cardWidth - 88.0f);
        PushSecondaryButtonColors();
        if (ImGui::SmallButton("Volumes") && !g_App.MigrationRunning.load())
        {
            ScrubPasswords();
            g_App.Mode = AppMode::Manager;
            g_App.StatusMessage.clear();
            RefreshVolumes();
        }
        ImGui::PopStyleColor(3);

        ImGui::Dummy(ImVec2(0.0f, 6.0f));

        if (!g_App.HasTargetVolume)
        {
            ImGui::TextColored(ImVec4(0.96f, 0.38f, 0.38f, 1.00f), "Target volume not found.");
            RenderStatusLine();
        }
        else
        {
            std::string volTitle = VolumeDisplayName(g_App.TargetVolume);
            float contentWidth = ImGui::GetContentRegionAvail().x;
            float toggleWidth = 58.0f;
            float spacing = 8.0f;

            if (g_App.Mode == AppMode::Unlock)
            {
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.96f, 0.98f, 1.00f));
                ImGui::Text("Unlock Encrypted Volume %s", volTitle.c_str());
                ImGui::PopStyleColor();
                RenderVolumeSubtitle();
                ImGui::Dummy(ImVec2(0.0f, 14.0f));

                PushInputStyle();
                ImGui::SetNextItemWidth(contentWidth - toggleWidth - spacing);
                ImGuiInputTextFlags flags = ImGuiInputTextFlags_EnterReturnsTrue;
                if (!g_App.ShowPassword) flags |= ImGuiInputTextFlags_Password;
                bool submitted = ImGui::InputTextWithHint("##PassInput", "Enter volume passphrase...",
                    g_App.Password, IM_ARRAYSIZE(g_App.Password), flags);
                ImGui::SameLine(0.0f, spacing);
                PushSecondaryButtonColors();
                if (ImGui::Button(g_App.ShowPassword ? "Hide" : "Show", ImVec2(toggleWidth, 0.0f)))
                    g_App.ShowPassword = !g_App.ShowPassword;
                ImGui::PopStyleColor(3);

                ImGui::Dummy(ImVec2(0.0f, 12.0f));
                PushAccentButtonColors();
                if (ImGui::Button("Unlock Drive", ImVec2(contentWidth, 36.0f)) || submitted)
                {
                    size_t len = std::strlen(g_App.Password);
                    if (len == 0)
                    {
                        g_App.StatusMessage = "Passphrase cannot be empty.";
                        g_App.StatusIsError = true;
                        AddLog("[WARN] Empty passphrase rejected.");
                    }
                    else
                    {
                        DWORD err = ERROR_SUCCESS;
                        AddLog("[AUTH] Deriving PBKDF2-HMAC-SHA256 key inside SentryDrv...");
                        bool ok = SentryClient::UnlockVolume(g_App.TargetVolume.VolumeId, g_App.Password, len, &err);
                        ScrubPasswords();

                        if (ok)
                        {
                            SentryClient::DismountVolume(g_App.TargetVolume, nullptr);
                            RefreshVolumes();
                            SentryClient::NotifyShellDriveChanged(g_App.TargetVolume.MountPoint);
                            g_App.StatusMessage = "Volume unlocked successfully.";
                            g_App.StatusIsError = false;
                            g_App.StatusIsSuccess = true;
                            AddLog("[AUTH] Volume unlocked.");

                            if (g_App.OpenAfterUnlock)
                            {
                                SentryClient::OpenDriveInExplorer(g_App.TargetVolume.MountPoint);
                                g_App.ShouldQuit = true;
                            }
                        }
                        else
                        {
                            g_App.StatusMessage = SentryClient::FormatWin32Error(err);
                            g_App.StatusIsError = true;
                            g_App.StatusIsSuccess = false;
                            AddLog("[ERR] Unlock failed: " + g_App.StatusMessage);
                        }
                    }
                }
                ImGui::PopStyleColor(3);
                PopInputStyle();
            }
            else if (g_App.Mode == AppMode::Protect)
            {
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.96f, 0.98f, 1.00f));
                ImGui::Text("Protect Volume %s", volTitle.c_str());
                ImGui::PopStyleColor();
                RenderVolumeSubtitle();
                ImGui::Dummy(ImVec2(0.0f, 10.0f));

                bool busy = g_App.MigrationRunning.load();
                ImGui::BeginDisabled(busy);
                PushInputStyle();
                ImGui::SetNextItemWidth(contentWidth - toggleWidth - spacing);
                ImGuiInputTextFlags flags = g_App.ShowPassword ? 0 : ImGuiInputTextFlags_Password;
                ImGui::InputTextWithHint("##ProtectPass", "Choose a strong passphrase...",
                    g_App.Password, IM_ARRAYSIZE(g_App.Password), flags);
                ImGui::SameLine(0.0f, spacing);
                PushSecondaryButtonColors();
                if (ImGui::Button(g_App.ShowPassword ? "Hide" : "Show", ImVec2(toggleWidth, 0.0f)))
                    g_App.ShowPassword = !g_App.ShowPassword;
                ImGui::PopStyleColor(3);

                ImGui::Dummy(ImVec2(0.0f, 6.0f));
                ImGui::SetNextItemWidth(contentWidth);
                ImGui::InputTextWithHint("##ProtectConfirm", "Confirm passphrase...",
                    g_App.ConfirmPassword, IM_ARRAYSIZE(g_App.ConfirmPassword), flags);

                ImGui::Dummy(ImVec2(0.0f, 10.0f));
                PushAccentButtonColors();
                if (ImGui::Button(busy ? "Encrypting..." : "Encrypt & Protect Drive", ImVec2(contentWidth, 36.0f)))
                {
                    size_t len = std::strlen(g_App.Password);
                    if (len < 4)
                    {
                        g_App.StatusMessage = "Passphrase must be at least 4 characters.";
                        g_App.StatusIsError = true;
                    }
                    else if (std::strcmp(g_App.Password, g_App.ConfirmPassword) != 0)
                    {
                        g_App.StatusMessage = "Passphrases do not match.";
                        g_App.StatusIsError = true;
                    }
                    else
                    {
                        std::string pw(g_App.Password, len);
                        ScrubPasswords();
                        StartProtectMigration(g_App.TargetVolume, std::move(pw));
                    }
                }
                ImGui::PopStyleColor(3);
                PopInputStyle();
                ImGui::EndDisabled();
            }
            else if (g_App.Mode == AppMode::Unprotect)
            {
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.96f, 0.98f, 1.00f));
                ImGui::Text("Turn Off Protection on %s", volTitle.c_str());
                ImGui::PopStyleColor();
                RenderVolumeSubtitle();
                ImGui::Dummy(ImVec2(0.0f, 12.0f));

                ImGui::PushTextWrapPos(0.0f);
                ImGui::TextColored(ImVec4(0.96f, 0.72f, 0.22f, 1.00f),
                    "This stages existing files via Explorer progress UI, removes the AES-256-XTS header, and restores plaintext access.");
                ImGui::PopTextWrapPos();
                ImGui::Dummy(ImVec2(0.0f, 10.0f));

                bool busy = g_App.MigrationRunning.load();
                ImGui::BeginDisabled(busy);
                ImGui::Checkbox("I confirm I want to remove SentryOne encryption", &g_App.UnprotectConfirmed);
                ImGui::Dummy(ImVec2(0.0f, 10.0f));

                ImGui::BeginDisabled(!g_App.UnprotectConfirmed);
                PushDangerButtonColors();
                if (ImGui::Button(busy ? "Decrypting..." : "Confirm & Remove Protection", ImVec2(contentWidth, 36.0f)))
                {
                    StartUnprotectMigration(g_App.TargetVolume);
                }
                ImGui::PopStyleColor(3);
                ImGui::EndDisabled();
                ImGui::EndDisabled();
            }
            else if (g_App.Mode == AppMode::Lock)
            {
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.96f, 0.98f, 1.00f));
                ImGui::Text("Lock Volume %s", volTitle.c_str());
                ImGui::PopStyleColor();
                RenderVolumeSubtitle();
                ImGui::Dummy(ImVec2(0.0f, 14.0f));

                PushAccentButtonColors();
                if (ImGui::Button("Lock Drive Now", ImVec2(contentWidth, 36.0f)))
                {
                    ExecuteLockVolume(g_App.TargetVolume);
                }
                ImGui::PopStyleColor(3);
            }

            RenderStatusLine();
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(2);
}

static void RenderSentryWindow()
{
    PollMigrationCompletion();

    const float winW = (float)g_WinWidth;
    const float winH = (float)g_WinHeight;

    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
    ImGui::SetNextWindowSize(ImVec2(winW, winH));

    ImGuiWindowFlags bgFlags = ImGuiWindowFlags_NoTitleBar
        | ImGuiWindowFlags_NoResize
        | ImGuiWindowFlags_NoMove
        | ImGuiWindowFlags_NoCollapse
        | ImGuiWindowFlags_NoBringToFrontOnFocus
        | ImGuiWindowFlags_NoScrollbar;

    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.075f, 0.082f, 0.102f, 1.00f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);

    if (ImGui::Begin("##MainBackground", nullptr, bgFlags))
    {
        float debugHeight = g_App.ShowDebugPane ? 150.0f : 0.0f;
        float availHeight = winH - debugHeight;

        float cardWidth = (g_App.Mode == AppMode::Manager) ? 590.0f : 460.0f;
        float cardHeight = (g_App.Mode == AppMode::Manager) ? 350.0f : 315.0f;
        ImVec2 cardPos((winW - cardWidth) * 0.5f, (availHeight - cardHeight) * 0.5f - 10.0f);
        if (cardPos.y < 16.0f) cardPos.y = 16.0f;
        ImGui::SetCursorPos(cardPos);

        if (g_App.Mode == AppMode::Manager)
            RenderManagerCard(cardWidth, cardHeight);
        else
            RenderActionCard(cardWidth, cardHeight);

        // Debug log toggle button
        float toggleW = 115.0f;
        float toggleH = 26.0f;
        float margin = 12.0f;
        ImGui::SetCursorPos(ImVec2(winW - toggleW - margin, winH - toggleH - margin - debugHeight));

        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.13f, 0.14f, 0.18f, 0.95f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.19f, 0.21f, 0.26f, 1.00f));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 5.0f);
        if (ImGui::Button(g_App.ShowDebugPane ? "Hide Debug" : "Debug Log", ImVec2(toggleW, toggleH)))
            g_App.ShowDebugPane = !g_App.ShowDebugPane;
        ImGui::PopStyleVar();
        ImGui::PopStyleColor(2);

        if (g_App.ShowDebugPane)
        {
            ImGui::SetCursorPos(ImVec2(0.0f, winH - debugHeight));
            ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.050f, 0.055f, 0.070f, 1.00f));
            ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.180f, 0.200f, 0.250f, 1.00f));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f, 10.0f));

            if (ImGui::BeginChild("##DebugPane", ImVec2(winW, debugHeight), ImGuiChildFlags_Borders))
            {
                ImGui::TextColored(ImVec4(0.38f, 0.65f, 0.98f, 1.00f), "DIAGNOSTICS & CRYPTO LOG");
                ImGui::SameLine(winW - 92.0f);
                if (ImGui::SmallButton("Clear Log"))
                    g_App.DebugLogs.clear();

                ImGui::Separator();
                ImGui::BeginChild("##LogScrollRegion", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None);
                for (const auto& entry : g_App.DebugLogs)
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

// Parse CLI arguments. Returns false if the process already handled the request headlessly and should exit.
static bool ParseCommandLine(PWSTR cmdLine, int& outExitCode)
{
    outExitCode = 0;
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) return true;

    UNREFERENCED_PARAMETER(cmdLine);

    if (argc >= 2)
    {
        std::wstring cmd = argv[1];
        if (_wcsicmp(cmd.c_str(), L"--install-shell") == 0)
        {
            outExitCode = RegisterShellExtension(true) ? 0 : 1;
            LocalFree(argv);
            return false;
        }
        if (_wcsicmp(cmd.c_str(), L"--uninstall-shell") == 0)
        {
            outExitCode = RegisterShellExtension(false) ? 0 : 1;
            LocalFree(argv);
            return false;
        }
        if (_wcsicmp(cmd.c_str(), L"--unlock") == 0 && argc >= 3)
        {
            g_App.Mode = AppMode::Unlock;
            g_App.TargetArg = argv[2];
            for (int i = 3; i < argc; i++)
            {
                if (_wcsicmp(argv[i], L"--open-after") == 0)
                    g_App.OpenAfterUnlock = true;
            }
        }
        else if (_wcsicmp(cmd.c_str(), L"--protect") == 0 && argc >= 3)
        {
            g_App.Mode = AppMode::Protect;
            g_App.TargetArg = argv[2];
        }
        else if (_wcsicmp(cmd.c_str(), L"--unprotect") == 0 && argc >= 3)
        {
            g_App.Mode = AppMode::Unprotect;
            g_App.TargetArg = argv[2];
        }
        else if (_wcsicmp(cmd.c_str(), L"--lock") == 0 && argc >= 3)
        {
            g_App.Mode = AppMode::Lock;
            g_App.TargetArg = argv[2];
            RefreshVolumes();
            if (g_App.HasTargetVolume && ExecuteLockVolume(g_App.TargetVolume))
            {
                LocalFree(argv);
                return false;
            }
        }
        else if (_wcsicmp(cmd.c_str(), L"--open") == 0 && argc >= 3)
        {
            g_App.TargetArg = argv[2];
            RefreshVolumes();
            if (g_App.HasTargetVolume && g_App.TargetVolume.State == SentryOneStateProtectedLocked)
            {
                g_App.Mode = AppMode::Unlock;
                g_App.OpenAfterUnlock = true;
            }
            else
            {
                SentryClient::OpenDriveInExplorer(argv[2]);
                LocalFree(argv);
                return false;
            }
        }
    }

    LocalFree(argv);
    return true;
}

bool CreateDeviceD3D(HWND hWnd);
void CleanupDeviceD3D();
void CreateRenderTarget();
void CleanupRenderTarget();
LRESULT WINAPI WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, PWSTR lpCmdLine, int nShowCmd)
{
    UNREFERENCED_PARAMETER(hPrevInstance);
    ImGui_ImplWin32_EnableDpiAwareness();

    AddLog("[INIT] SentryOne UI initialized.");

    int earlyExit = 0;
    if (!ParseCommandLine(lpCmdLine, earlyExit))
        return earlyExit;

    if (g_App.Volumes.empty())
        RefreshVolumes();

    WNDCLASSEXW wc = {
        sizeof(wc), CS_CLASSDC, WndProc, 0L, 0L,
        hInstance, nullptr, nullptr, nullptr, nullptr,
        L"SentryOneGuiClass", nullptr
    };
    ::RegisterClassExW(&wc);

    RECT rc = { 0, 0, (LONG)g_WinWidth, (LONG)g_WinHeight };
    DWORD style = WS_OVERLAPPEDWINDOW & ~WS_THICKFRAME & ~WS_MAXIMIZEBOX;
    AdjustWindowRect(&rc, style, FALSE);

    g_MainHwnd = ::CreateWindowW(
        wc.lpszClassName, L"SentryOne",
        style,
        CW_USEDEFAULT, CW_USEDEFAULT,
        rc.right - rc.left, rc.bottom - rc.top,
        nullptr, nullptr, wc.hInstance, nullptr
    );

    COLORREF captionColor = RGB(30, 30, 30);
    DwmSetWindowAttribute(g_MainHwnd, DWMWA_CAPTION_COLOR, &captionColor, sizeof(captionColor));
    COLORREF textColor = RGB(255, 255, 255);
    DwmSetWindowAttribute(g_MainHwnd, DWMWA_TEXT_COLOR, &textColor, sizeof(textColor));

    if (!CreateDeviceD3D(g_MainHwnd))
    {
        CleanupDeviceD3D();
        ::UnregisterClassW(wc.lpszClassName, wc.hInstance);
        return 1;
    }

    ::ShowWindow(g_MainHwnd, nShowCmd);
    ::UpdateWindow(g_MainHwnd);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    ImFont* font = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\seguisb.ttf", std::floor(17.0f));
    if (!font) io.Fonts->AddFontDefault();

    ImGui::StyleColorsDark();
    ImGui_ImplWin32_Init(g_MainHwnd);
    ImGui_ImplDX11_Init(g_pd3dDevice, g_pd3dDeviceContext);

    float clearColor[4] = { 0.075f, 0.082f, 0.102f, 1.00f };

    bool done = false;
    while (!done && !g_App.ShouldQuit)
    {
        MSG msg;
        while (::PeekMessage(&msg, nullptr, 0U, 0U, PM_REMOVE))
        {
            ::TranslateMessage(&msg);
            ::DispatchMessage(&msg);
            if (msg.message == WM_QUIT)
                done = true;
        }
        if (done) break;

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
        g_pd3dDeviceContext->ClearRenderTargetView(g_mainRenderTargetView, clearColor);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());

        g_pSwapChain->Present(1, 0);
    }

    if (g_App.MigrationThread.joinable())
        g_App.MigrationThread.join();

    ScrubPasswords();

    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();

    CleanupDeviceD3D();
    ::DestroyWindow(g_MainHwnd);
    ::UnregisterClassW(wc.lpszClassName, wc.hInstance);

    return 0;
}

bool CreateDeviceD3D(HWND hWnd)
{
    DXGI_SWAP_CHAIN_DESC sd = {};
    sd.BufferCount = 2;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferDesc.RefreshRate.Numerator = 60;
    sd.BufferDesc.RefreshRate.Denominator = 1;
    sd.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hWnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    D3D_FEATURE_LEVEL featureLevel;
    const D3D_FEATURE_LEVEL featureLevels[2] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0 };

    HRESULT res = D3D11CreateDeviceAndSwapChain(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
        featureLevels, 2, D3D11_SDK_VERSION, &sd,
        &g_pSwapChain, &g_pd3dDevice, &featureLevel, &g_pd3dDeviceContext
    );
    if (res != S_OK) return false;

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
        if (wParam == SIZE_MINIMIZED) return 0;
        g_ResizeWidth = (UINT)LOWORD(lParam);
        g_ResizeHeight = (UINT)HIWORD(lParam);
        g_WinWidth = g_ResizeWidth;
        g_WinHeight = g_ResizeHeight;
        return 0;

    case WM_SYSCOMMAND:
        if ((wParam & 0xfff0) == SC_KEYMENU) return 0;
        break;

    case WM_CLOSE:
        if (g_App.MigrationRunning.load())
        {
            MessageBoxW(
                hWnd,
                L"A volume migration is currently running.\nPlease wait for it to finish or click Cancel on the Explorer progress dialog.",
                L"SentryOne",
                MB_OK | MB_ICONINFORMATION
            );
            return 0;
        }
        break;

    case WM_DESTROY:
        ::PostQuitMessage(0);
        return 0;
    }
    return ::DefWindowProcW(hWnd, msg, wParam, lParam);
}

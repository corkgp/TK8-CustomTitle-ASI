#include <Windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <shellapi.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include "MinHook.h"
#include "kiero.h"
#include "imgui.h"
#include "imgui_impl_win32.h"
#include "imgui_impl_dx12.h"

#include "CppSDK/SDK/Engine_classes.hpp"
#include "CppSDK/SDK/UMG_classes.hpp"

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "shell32.lib")

// ------------------------- Mod Metadata -------------------------

static constexpr const char* kModName = "Tekken 8 Custom Player Title";
static constexpr size_t kTitleBufSize = 256;
static constexpr size_t kPresetNameBufSize = 64;
static constexpr int kMaxPresets = 32;

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

// ------------------------- Keybinds, Presets & Auto-INI -------------------------

enum ModFlags : uint32_t {
    MOD_NONE = 0,
    MOD_LCTRL = 1u << 0,
    MOD_RCTRL = 1u << 1,
    MOD_LSHIFT = 1u << 2,
    MOD_RSHIFT = 1u << 3,
    MOD_LALT = 1u << 4,
    MOD_RALT = 1u << 5
};

enum class BadgeAnchor : int {
    BottomLeft = 0,
    BottomRight = 1,
    TopLeft = 2,
    TopRight = 3,
    Custom = 4
};

enum class StatusToastAnchor : int {
    SameAsStartupBadge = 0,
    BottomLeft = 1,
    BottomRight = 2,
    TopLeft = 3,
    TopRight = 4,
    Custom = 5
};

struct KeyBind {
    int vk = 0;
    uint32_t mods = MOD_NONE;

    bool operator==(const KeyBind& o) const { return vk == o.vk && mods == o.mods; }
    bool operator!=(const KeyBind& o) const { return !(*this == o); }
};

enum class RebindTarget : int {
    None = 0,
    ToggleModKey = 1,
    MenuKey = 2
};

struct TitlePreset {
    char name[kPresetNameBufSize] = "Preset 1";
    char left[kTitleBufSize] = "";
    char right[kTitleBufSize] = "";
};

struct TitleConfig {
    KeyBind toggleModBind{ VK_F5, MOD_NONE };
    KeyBind menuBind{ VK_F5, MOD_LCTRL };
    bool keybindsConfigured = false;
    bool enableToggleKeybind = true;
    bool enableOnLaunch = false;

    // Startup confirmation badge
    bool showStartupBadge = true;
    int startupBadgeSeconds = 5;
    int badgeAnchor = static_cast<int>(BadgeAnchor::BottomLeft);
    int badgeCustomX = -1;
    int badgeCustomY = -1;

    // Enable/Disable status notification overlay
    bool showStatusToast = true;
    int statusToastSeconds = 3;
    int statusToastAnchor = static_cast<int>(StatusToastAnchor::SameAsStartupBadge);
    int statusToastCustomX = -1;
    int statusToastCustomY = -1;

    // User-managed presets
    std::vector<TitlePreset> presets;
    int activePresetIndex = 0;
};

static HMODULE g_hModule = nullptr;
static std::string g_iniPath;
static std::mutex g_cfgMutex;
static TitleConfig g_cfg;

// ProcessEvent heartbeat & self-healing hook recovery state
static std::atomic<void*> g_peHookAddr{ nullptr };
static std::atomic<bool> g_peIsHost{ false };
static std::atomic<uint64_t> g_peAnyThreadHits{ 0 };
static std::atomic<uint64_t> g_peGameThreadHits{ 0 };
static std::atomic<bool> g_peRecoverRunning{ false };

static void TriggerProcessEventRecoveryAsync();

static std::atomic<bool> g_modEnabled{ false };
static std::atomic<bool> g_applyRequested{ false };
static std::atomic<bool> g_fastToggleDirty{ false };
static std::atomic<bool> g_urgentSweep{ false };
static HANDLE g_configSaveEvent = nullptr;
static std::atomic<bool> g_configDirty{ false };
static std::atomic<bool> g_menuOpen{ false };
static std::atomic<bool> g_firstTimeSetupOpen{ false };
static std::atomic<int> g_rebindTarget{ static_cast<int>(RebindTarget::None) };
static std::atomic<DWORD> g_gameThreadId{ 0 };
static std::atomic<HWND> g_unrealHwnd{ nullptr };
static std::atomic<uint64_t> g_statusToastSeq{ 0 };
static std::atomic<bool> g_showStartupBadgeFast{ true };

// Cross-ASI coordination handles (badge/toast stacking, setup cascade, rebind lock)
static ULONGLONG g_badgeStartTick = 0;
static bool g_badgeExpired = false;
static HANDLE g_badgeSlotHandle = nullptr;
static int g_badgeSlotIndex = -1;
static int g_badgeSlotCorner = -1;

static uint64_t g_lastHandledToastSeq = 0;
static ULONGLONG g_toastStartTick = 0;
static bool g_toastActive = false;
static HANDLE g_toastSlotHandle = nullptr;
static int g_toastSlotIndex = -1;
static int g_toastSlotCorner = -1;

static HANDLE g_setupSlotHandle = nullptr;
static int g_setupSlotIndex = -1;
static HANDLE g_rebindLockHandle = nullptr;

static bool g_wasMenuOpen = false;
static bool g_applyBadgeCustomPosOnce = true;
static bool g_badgePosDirty = false;
static bool g_applyToastCustomPosOnce = true;
static bool g_toastPosDirty = false;

static float ClampFloat(float val, float lo, float hi) {
    if (val < lo) return lo;
    if (val > hi) return hi;
    return val;
}

static void ReleaseSlotHandle(HANDLE& handle, int& slotIndex, int& slotCorner) {
    if (handle) {
        CloseHandle(handle);
        handle = nullptr;
    }
    slotIndex = -1;
    slotCorner = -1;
}

static int AcquireSlotHandle(int corner, HANDLE& handle, int& slotIndex, int& slotCorner) {
    if (handle && slotCorner == corner && slotIndex >= 0) {
        return slotIndex;
    }
    ReleaseSlotHandle(handle, slotIndex, slotCorner);

    const DWORD pid = GetCurrentProcessId();
    for (int slot = 0; slot < 16; ++slot) {
        wchar_t evName[128]{};
        std::swprintf(evName, sizeof(evName) / sizeof(evName[0]),
            L"Local\\TK8_ASI_BadgeSlot_%lu_%d_%d", pid, corner, slot);

        SetLastError(0);
        HANDLE h = CreateEventW(nullptr, TRUE, FALSE, evName);
        if (h) {
            if (GetLastError() != ERROR_ALREADY_EXISTS) {
                handle = h;
                slotIndex = slot;
                slotCorner = corner;
                return slot;
            }
            CloseHandle(h);
        }
    }

    slotIndex = 0;
    slotCorner = corner;
    return 0;
}

static void ReleaseBadgeSlot() {
    ReleaseSlotHandle(g_badgeSlotHandle, g_badgeSlotIndex, g_badgeSlotCorner);
}

static int AcquireBadgeSlot(int corner) {
    return AcquireSlotHandle(corner, g_badgeSlotHandle, g_badgeSlotIndex, g_badgeSlotCorner);
}

static void ReleaseToastSlot() {
    ReleaseSlotHandle(g_toastSlotHandle, g_toastSlotIndex, g_toastSlotCorner);
}

static int AcquireToastSlot(int corner) {
    return AcquireSlotHandle(corner, g_toastSlotHandle, g_toastSlotIndex, g_toastSlotCorner);
}

static void ReleaseSetupSlot() {
    if (g_setupSlotHandle) {
        CloseHandle(g_setupSlotHandle);
        g_setupSlotHandle = nullptr;
    }
    g_setupSlotIndex = -1;
}

static int AcquireSetupSlot() {
    if (g_setupSlotHandle && g_setupSlotIndex >= 0) {
        return g_setupSlotIndex;
    }
    const DWORD pid = GetCurrentProcessId();
    for (int slot = 0; slot < 16; ++slot) {
        wchar_t evName[128]{};
        std::swprintf(evName, sizeof(evName) / sizeof(evName[0]),
            L"Local\\TK8_ASI_SetupSlot_%lu_%d", pid, slot);

        SetLastError(0);
        HANDLE h = CreateEventW(nullptr, TRUE, FALSE, evName);
        if (h) {
            if (GetLastError() != ERROR_ALREADY_EXISTS) {
                g_setupSlotHandle = h;
                g_setupSlotIndex = slot;
                return slot;
            }
            CloseHandle(h);
        }
    }
    g_setupSlotIndex = 0;
    return 0;
}

static void SetRebindTarget(RebindTarget target) {
    g_rebindTarget.store(static_cast<int>(target), std::memory_order_relaxed);
    if (target != RebindTarget::None) {
        if (!g_rebindLockHandle) {
            wchar_t evName[96]{};
            std::swprintf(evName, sizeof(evName) / sizeof(evName[0]),
                L"Local\\TK8_ASI_Rebinding_%lu", GetCurrentProcessId());
            g_rebindLockHandle = CreateEventW(nullptr, TRUE, FALSE, evName);
        }
    }
    else if (g_rebindLockHandle) {
        CloseHandle(g_rebindLockHandle);
        g_rebindLockHandle = nullptr;
    }
}

static bool IsAnotherModRebinding() {
    if (g_rebindLockHandle) return false;
    wchar_t evName[96]{};
    std::swprintf(evName, sizeof(evName) / sizeof(evName[0]),
        L"Local\\TK8_ASI_Rebinding_%lu", GetCurrentProcessId());
    HANDLE h = OpenEventW(SYNCHRONIZE, FALSE, evName);
    if (h) {
        CloseHandle(h);
        return true;
    }
    return false;
}

static bool IsModifierKey(WPARAM vk) {
    return vk == VK_CONTROL || vk == VK_LCONTROL || vk == VK_RCONTROL ||
        vk == VK_SHIFT || vk == VK_LSHIFT || vk == VK_RSHIFT ||
        vk == VK_MENU || vk == VK_LMENU || vk == VK_RMENU;
}

static uint32_t GetCurrentModifiers() {
    uint32_t m = MOD_NONE;
    if (GetAsyncKeyState(VK_LCONTROL) & 0x8000) m |= MOD_LCTRL;
    if (GetAsyncKeyState(VK_RCONTROL) & 0x8000) m |= MOD_RCTRL;
    if (GetAsyncKeyState(VK_LSHIFT) & 0x8000) m |= MOD_LSHIFT;
    if (GetAsyncKeyState(VK_RSHIFT) & 0x8000) m |= MOD_RSHIFT;
    if (GetAsyncKeyState(VK_LMENU) & 0x8000) m |= MOD_LALT;
    if (GetAsyncKeyState(VK_RMENU) & 0x8000) m |= MOD_RALT;
    return m;
}

static std::string GetKeyName(int vk) {
    UINT sc = MapVirtualKeyA(static_cast<UINT>(vk), MAPVK_VK_TO_VSC);
    switch (vk) {
    case VK_INSERT: case VK_DELETE: case VK_HOME: case VK_END:
    case VK_PRIOR: case VK_NEXT: case VK_LEFT: case VK_RIGHT:
    case VK_UP: case VK_DOWN: case VK_DIVIDE: case VK_NUMLOCK:
        sc |= 0x100;
        break;
    default:
        break;
    }
    char name[64]{};
    if (GetKeyNameTextA(static_cast<LONG>(sc << 16), name, sizeof(name)) > 0) {
        return std::string(name);
    }
    char fallback[16]{};
    std::snprintf(fallback, sizeof(fallback), "VK_%02X", vk);
    return std::string(fallback);
}

static std::string FormatModifiers(uint32_t mods) {
    std::string s;
    if (mods & MOD_LCTRL)  s += "L-Ctrl + ";
    if (mods & MOD_RCTRL)  s += "R-Ctrl + ";
    if (mods & MOD_LSHIFT) s += "L-Shift + ";
    if (mods & MOD_RSHIFT) s += "R-Shift + ";
    if (mods & MOD_LALT)   s += "L-Alt + ";
    if (mods & MOD_RALT)   s += "R-Alt + ";
    return s;
}

static std::string FormatKeyBind(const KeyBind& kb) {
    return FormatModifiers(kb.mods) + GetKeyName(kb.vk);
}

static std::string TrimWhitespace(const char* s) {
    if (!s) return {};
    const char* start = s;
    while (*start == ' ' || *start == '\t' || *start == '\r' || *start == '\n') ++start;
    const char* end = start + std::strlen(start);
    while (end > start && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r' || end[-1] == '\n')) --end;
    return std::string(start, static_cast<size_t>(end - start));
}

static std::string DisplayPresetName(const char* name) {
    if (!name || name[0] == '\0') return "(Unnamed)";
    return std::string(name);
}

// Builds the live status string shared by the Startup Confirmation Badge and Status Toast.
static std::string BuildCustomTitleStatusText(const TitleConfig& cfg, bool enabled) {
    if (!enabled) return "DISABLED";

    if (cfg.activePresetIndex < 0 || cfg.activePresetIndex >= static_cast<int>(cfg.presets.size())) {
        return "ENABLED | None";
    }

    const TitlePreset& active = cfg.presets[static_cast<size_t>(cfg.activePresetIndex)];
    const bool hasTitleText = !TrimWhitespace(active.left).empty() || !TrimWhitespace(active.right).empty();
    if (!hasTitleText) {
        return "ENABLED | None";
    }

    const std::string presetName = TrimWhitespace(active.name);
    if (!presetName.empty()) {
        return "ENABLED | Preset: " + presetName;
    }

    return "ENABLED | Custom Title";
}

static void EnsureAtLeastOnePreset(TitleConfig& cfg) {
    if (cfg.presets.empty()) {
        TitlePreset def{};
        std::snprintf(def.name, sizeof(def.name), "Preset 1");
        cfg.presets.push_back(def);
    }
    if (cfg.activePresetIndex < 0 || cfg.activePresetIndex >= static_cast<int>(cfg.presets.size())) {
        cfg.activePresetIndex = 0;
    }
}

static void InitIniPath(HMODULE mod) {
    char path[MAX_PATH]{};
    GetModuleFileNameA(mod, path, MAX_PATH);
    std::string ini(path);
    const size_t dot = ini.find_last_of('.');
    const size_t slash = ini.find_last_of("\\/");
    if (dot != std::string::npos && (slash == std::string::npos || dot > slash)) {
        ini.resize(dot);
    }
    g_iniPath = ini + ".ini";
}

static void LoadConfig() {
    if (g_iniPath.empty()) return;
    const char* p = g_iniPath.c_str();
    std::lock_guard<std::mutex> lock(g_cfgMutex);

    const int cfgFlag = GetPrivateProfileIntA("Settings", "KeybindsConfigured", -1, p);
    int savedToggleKey = GetPrivateProfileIntA("Settings", "ToggleModKey", -1, p);
    uint32_t savedToggleMods = static_cast<uint32_t>(GetPrivateProfileIntA("Settings", "ToggleModMods", 0, p));
    if (savedToggleKey == -1) {
        savedToggleKey = GetPrivateProfileIntA("Settings", "TemplateKey", -1, p);
        savedToggleMods = static_cast<uint32_t>(GetPrivateProfileIntA("Settings", "TemplateMods", 0, p));
    }
    const int savedMenuKey = GetPrivateProfileIntA("Settings", "MenuKey", -1, p);

    if (cfgFlag == 1) {
        g_cfg.keybindsConfigured = true;
    }
    else if (cfgFlag == 0) {
        g_cfg.keybindsConfigured = false;
    }
    else {
        g_cfg.keybindsConfigured = (savedToggleKey != -1 && savedMenuKey != -1);
    }

    g_cfg.toggleModBind.vk = (savedToggleKey != -1) ? savedToggleKey : VK_F5;
    g_cfg.toggleModBind.mods = savedToggleMods;
    g_cfg.menuBind.vk = (savedMenuKey != -1) ? savedMenuKey : VK_F5;
    g_cfg.menuBind.mods = static_cast<uint32_t>(
        GetPrivateProfileIntA("Settings", "MenuMods", (savedMenuKey == -1) ? static_cast<int>(MOD_LCTRL) : 0, p)
        );
    g_cfg.enableToggleKeybind = GetPrivateProfileIntA("Settings", "EnableToggleKeybind", 1, p) != 0;
    g_cfg.enableOnLaunch = GetPrivateProfileIntA("Settings", "EnableOnLaunch", 0, p) != 0;

    g_cfg.showStartupBadge = GetPrivateProfileIntA("Settings", "ShowStartupBadge", 1, p) != 0;
    g_cfg.startupBadgeSeconds = GetPrivateProfileIntA("Settings", "StartupBadgeSeconds", 5, p);
    g_cfg.badgeAnchor = GetPrivateProfileIntA("Settings", "BadgeAnchor", static_cast<int>(BadgeAnchor::BottomLeft), p);
    g_cfg.badgeCustomX = GetPrivateProfileIntA("Settings", "BadgePosX", -1, p);
    g_cfg.badgeCustomY = GetPrivateProfileIntA("Settings", "BadgePosY", -1, p);

    g_cfg.showStatusToast = GetPrivateProfileIntA("Settings", "ShowStatusToast", 1, p) != 0;
    g_cfg.statusToastSeconds = GetPrivateProfileIntA("Settings", "StatusToastSeconds", 3, p);
    g_cfg.statusToastAnchor = GetPrivateProfileIntA("Settings", "StatusToastAnchor", static_cast<int>(StatusToastAnchor::SameAsStartupBadge), p);
    g_cfg.statusToastCustomX = GetPrivateProfileIntA("Settings", "StatusToastPosX", -1, p);
    g_cfg.statusToastCustomY = GetPrivateProfileIntA("Settings", "StatusToastPosY", -1, p);

    if (g_cfg.startupBadgeSeconds < 1) g_cfg.startupBadgeSeconds = 1;
    if (g_cfg.startupBadgeSeconds > 15) g_cfg.startupBadgeSeconds = 15;
    if (g_cfg.badgeAnchor < 0 || g_cfg.badgeAnchor > static_cast<int>(BadgeAnchor::Custom)) {
        g_cfg.badgeAnchor = static_cast<int>(BadgeAnchor::BottomLeft);
    }
    if (g_cfg.statusToastSeconds < 1) g_cfg.statusToastSeconds = 1;
    if (g_cfg.statusToastSeconds > 15) g_cfg.statusToastSeconds = 15;
    if (g_cfg.statusToastAnchor < 0 || g_cfg.statusToastAnchor > static_cast<int>(StatusToastAnchor::Custom)) {
        g_cfg.statusToastAnchor = static_cast<int>(StatusToastAnchor::SameAsStartupBadge);
    }

    g_cfg.presets.clear();
    const int presetCount = GetPrivateProfileIntA("Presets", "Count", 0, p);
    if (presetCount > 0) {
        const int clamped = (presetCount > kMaxPresets) ? kMaxPresets : presetCount;
        g_cfg.presets.reserve(static_cast<size_t>(clamped));
        for (int i = 0; i < clamped; ++i) {
            char kName[32]{}, kLeft[32]{}, kRight[32]{}, defName[32]{};
            std::snprintf(kName, sizeof(kName), "Name%d", i);
            std::snprintf(kLeft, sizeof(kLeft), "Left%d", i);
            std::snprintf(kRight, sizeof(kRight), "Right%d", i);
            std::snprintf(defName, sizeof(defName), "Preset %d", i + 1);

            TitlePreset preset{};
            GetPrivateProfileStringA("Presets", kName, defName, preset.name, static_cast<DWORD>(kPresetNameBufSize), p);
            GetPrivateProfileStringA("Presets", kLeft, "", preset.left, static_cast<DWORD>(kTitleBufSize), p);
            GetPrivateProfileStringA("Presets", kRight, "", preset.right, static_cast<DWORD>(kTitleBufSize), p);
            g_cfg.presets.push_back(preset);
        }
        g_cfg.activePresetIndex = GetPrivateProfileIntA("Presets", "ActiveIndex", 0, p);
    }
    else {
        char legLeft[kTitleBufSize]{}, legRight[kTitleBufSize]{};
        char legTLeft[kTitleBufSize]{}, legTRight[kTitleBufSize]{};
        GetPrivateProfileStringA("Settings", "CustomTitleLeft", "", legLeft, static_cast<DWORD>(kTitleBufSize), p);
        GetPrivateProfileStringA("Settings", "CustomTitleRight", "", legRight, static_cast<DWORD>(kTitleBufSize), p);
        GetPrivateProfileStringA("Settings", "TemplateTextLeft", "", legTLeft, static_cast<DWORD>(kTitleBufSize), p);
        GetPrivateProfileStringA("Settings", "TemplateTextRight", "", legTRight, static_cast<DWORD>(kTitleBufSize), p);

        TitlePreset p1{};
        std::snprintf(p1.name, sizeof(p1.name), "Preset 1");
        std::snprintf(p1.left, sizeof(p1.left), "%s", legLeft);
        std::snprintf(p1.right, sizeof(p1.right), "%s", legRight);
        g_cfg.presets.push_back(p1);

        if (legTLeft[0] != '\0' || legTRight[0] != '\0') {
            TitlePreset p2{};
            std::snprintf(p2.name, sizeof(p2.name), "Preset 2");
            std::snprintf(p2.left, sizeof(p2.left), "%s", legTLeft);
            std::snprintf(p2.right, sizeof(p2.right), "%s", legTRight);
            g_cfg.presets.push_back(p2);
        }
        g_cfg.activePresetIndex = 0;
    }

    EnsureAtLeastOnePreset(g_cfg);

    g_modEnabled.store(g_cfg.enableOnLaunch, std::memory_order_relaxed);
    g_firstTimeSetupOpen.store(!g_cfg.keybindsConfigured, std::memory_order_relaxed);
    g_showStartupBadgeFast.store(g_cfg.showStartupBadge, std::memory_order_relaxed);
}

static void WriteConfigToDisk(const TitleConfig& snap) {
    if (g_iniPath.empty()) return;
    const char* p = g_iniPath.c_str();

    char buf[32]{};
    WritePrivateProfileStringA("Settings", "KeybindsConfigured", snap.keybindsConfigured ? "1" : "0", p);
    WritePrivateProfileStringA("Settings", "EnableToggleKeybind", snap.enableToggleKeybind ? "1" : "0", p);
    WritePrivateProfileStringA("Settings", "EnableOnLaunch", snap.enableOnLaunch ? "1" : "0", p);

    std::snprintf(buf, sizeof(buf), "%d", snap.toggleModBind.vk);
    WritePrivateProfileStringA("Settings", "ToggleModKey", buf, p);
    std::snprintf(buf, sizeof(buf), "%u", snap.toggleModBind.mods);
    WritePrivateProfileStringA("Settings", "ToggleModMods", buf, p);

    std::snprintf(buf, sizeof(buf), "%d", snap.menuBind.vk);
    WritePrivateProfileStringA("Settings", "MenuKey", buf, p);
    std::snprintf(buf, sizeof(buf), "%u", snap.menuBind.mods);
    WritePrivateProfileStringA("Settings", "MenuMods", buf, p);

    WritePrivateProfileStringA("Settings", "ShowStartupBadge", snap.showStartupBadge ? "1" : "0", p);
    std::snprintf(buf, sizeof(buf), "%d", snap.startupBadgeSeconds);
    WritePrivateProfileStringA("Settings", "StartupBadgeSeconds", buf, p);
    std::snprintf(buf, sizeof(buf), "%d", snap.badgeAnchor);
    WritePrivateProfileStringA("Settings", "BadgeAnchor", buf, p);
    std::snprintf(buf, sizeof(buf), "%d", snap.badgeCustomX);
    WritePrivateProfileStringA("Settings", "BadgePosX", buf, p);
    std::snprintf(buf, sizeof(buf), "%d", snap.badgeCustomY);
    WritePrivateProfileStringA("Settings", "BadgePosY", buf, p);

    WritePrivateProfileStringA("Settings", "ShowStatusToast", snap.showStatusToast ? "1" : "0", p);
    std::snprintf(buf, sizeof(buf), "%d", snap.statusToastSeconds);
    WritePrivateProfileStringA("Settings", "StatusToastSeconds", buf, p);
    std::snprintf(buf, sizeof(buf), "%d", snap.statusToastAnchor);
    WritePrivateProfileStringA("Settings", "StatusToastAnchor", buf, p);
    std::snprintf(buf, sizeof(buf), "%d", snap.statusToastCustomX);
    WritePrivateProfileStringA("Settings", "StatusToastPosX", buf, p);
    std::snprintf(buf, sizeof(buf), "%d", snap.statusToastCustomY);
    WritePrivateProfileStringA("Settings", "StatusToastPosY", buf, p);

    WritePrivateProfileStringA("Presets", nullptr, nullptr, p);
    std::snprintf(buf, sizeof(buf), "%d", static_cast<int>(snap.presets.size()));
    WritePrivateProfileStringA("Presets", "Count", buf, p);
    std::snprintf(buf, sizeof(buf), "%d", snap.activePresetIndex);
    WritePrivateProfileStringA("Presets", "ActiveIndex", buf, p);

    for (size_t i = 0; i < snap.presets.size(); ++i) {
        char kName[32]{}, kLeft[32]{}, kRight[32]{};
        std::snprintf(kName, sizeof(kName), "Name%zu", i);
        std::snprintf(kLeft, sizeof(kLeft), "Left%zu", i);
        std::snprintf(kRight, sizeof(kRight), "Right%zu", i);
        WritePrivateProfileStringA("Presets", kName, snap.presets[i].name, p);
        WritePrivateProfileStringA("Presets", kLeft, snap.presets[i].left, p);
        WritePrivateProfileStringA("Presets", kRight, snap.presets[i].right, p);
    }
}

static DWORD WINAPI ConfigWriterThread(LPVOID) {
    while (g_configSaveEvent && WaitForSingleObject(g_configSaveEvent, INFINITE) == WAIT_OBJECT_0) {
        Sleep(200); // Coalesce rapid edits into a single off-thread disk write
        ResetEvent(g_configSaveEvent);
        if (!g_configDirty.exchange(false, std::memory_order_acq_rel)) continue;
        TitleConfig snap{};
        {
            std::lock_guard<std::mutex> lock(g_cfgMutex);
            EnsureAtLeastOnePreset(g_cfg);
            snap = g_cfg;
        }
        WriteConfigToDisk(snap);
    }
    return 0;
}

static void SaveConfig() {
    if (g_configSaveEvent) {
        bool showBadge = true;
        {
            std::lock_guard<std::mutex> lock(g_cfgMutex);
            EnsureAtLeastOnePreset(g_cfg);
            showBadge = g_cfg.showStartupBadge;
        }
        g_showStartupBadgeFast.store(showBadge, std::memory_order_relaxed);
        g_configDirty.store(true, std::memory_order_release);
        SetEvent(g_configSaveEvent);
        return;
    }

    TitleConfig snap{};
    {
        std::lock_guard<std::mutex> lock(g_cfgMutex);
        EnsureAtLeastOnePreset(g_cfg);
        snap = g_cfg;
    }
    g_showStartupBadgeFast.store(snap.showStartupBadge, std::memory_order_relaxed);
    WriteConfigToDisk(snap);
}

static void FlushPendingConfigSync() {
    if (!g_configDirty.exchange(false, std::memory_order_acq_rel)) return;
    TitleConfig snap{};
    {
        std::lock_guard<std::mutex> lock(g_cfgMutex);
        EnsureAtLeastOnePreset(g_cfg);
        snap = g_cfg;
    }
    WriteConfigToDisk(snap);
}

// ------------------------- Patch-Resistant UE5 Runtime Resolver -------------------------

template <typename T>
struct GObjectsPtrTraits { using PtrType = decltype(std::declval<T&>().operator->()); };

template <typename T>
struct GObjectsPtrTraits<T*> { using PtrType = T*; };

using GObjectsPtr = typename GObjectsPtrTraits<decltype(SDK::UObject::GObjects)>::PtrType;

struct FChunkedArrayHeader {
    uintptr_t Objects;
    uintptr_t PreAllocated;
    int32_t MaxElements;
    int32_t NumElements;
    int32_t MaxChunks;
    int32_t NumChunks;
};

struct FNamePoolHeader {
    uint64_t Lock;
    uint32_t CurrentBlock;
    uint32_t CurrentByteCursor;
    uint8_t* Blocks[1];
};

static GObjectsPtr g_gobjects = nullptr;
static FNamePoolHeader* g_namePool = nullptr;
static SDK::UClass* g_widgetClass = nullptr;
static SDK::UClass* g_textBlockClass = nullptr;
static SDK::UFunction* g_textBlockGetTextFunc = nullptr;
static SDK::UClass* g_richTextBlockClass = nullptr;
static SDK::UFunction* g_richTextBlockGetTextFunc = nullptr;
static SDK::UFunction* g_getVisibilityFunc = nullptr;
static SDK::UObject* g_kismetTextLibCDO = nullptr;
static SDK::UFunction* g_convStringToTextFunc = nullptr;
static SDK::UFunction* g_convTextToStringFunc = nullptr;
static SDK::UObject* g_kismetStringLibCDO = nullptr;
static SDK::UFunction* g_convStringToNameFunc = nullptr;

static std::atomic<uint32_t> g_setZoneChainVisNameIdx{ 0 };
static std::atomic<uint32_t> g_setShogoNameIdx{ 0 };
static std::atomic<uint32_t> g_destructNameIdx{ 0 };
static std::atomic<uint32_t> g_constructNameIdx{ 0 };
static uint32_t g_shogoPanelLNameIdx = 0;
static uint32_t g_shogoPanelRNameIdx = 0;
static bool g_nameIdsInitialized = false;

static bool g_gobjectsMatchedStatic = false;
static std::atomic<bool> g_resolverReady{ false };
static std::atomic<bool> g_resolverDone{ false };
static char g_resolverStatus[128] = "Initializing...";

using ProcessEventFn = void(__fastcall*)(SDK::UObject*, SDK::UFunction*, void*);
static ProcessEventFn oProcessEvent = nullptr;

static bool IsReadableMemory(const void* ptr, size_t size) {
    if (!ptr || reinterpret_cast<uintptr_t>(ptr) < 0x10000) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(ptr, &mbi, sizeof(mbi)) == 0) return false;
    if (mbi.State != MEM_COMMIT) return false;
    if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;

    const DWORD readableMask = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
        PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    if ((mbi.Protect & readableMask) == 0) return false;

    const uintptr_t start = reinterpret_cast<uintptr_t>(ptr);
    const uintptr_t regionEnd = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    return (start + size) <= regionEnd;
}

static inline bool IsLikelyValidPtr(const void* ptr) {
    const uintptr_t p = reinterpret_cast<uintptr_t>(ptr);
    return p >= 0x10000 && p < 0x00007FFFFFFFFFFFULL;
}

struct CachedObjRef {
    SDK::UObject* ptr = nullptr;
    int32_t index = -1;

    void Clear() { ptr = nullptr; index = -1; }
    bool IsSet() const { return ptr != nullptr && index >= 0; }
};

static inline CachedObjRef MakeCachedObjRef(SDK::UObject* obj) {
    CachedObjRef ref{};
    if (!IsLikelyValidPtr(obj)) return ref;
    ref.ptr = obj;
    ref.index = obj->Index;
    return ref;
}

static inline bool IsCachedRefLive(const CachedObjRef& ref) {
    if (!ref.ptr || ref.index < 0 || !g_gobjects) return false;
    if (ref.index >= g_gobjects->Num()) return false;
    return g_gobjects->GetByIndex(ref.index) == ref.ptr;
}

static CachedObjRef g_setShogoFuncRef{};

static bool IsValidGObjectsCandidate(uintptr_t addr) {
    if (!IsReadableMemory(reinterpret_cast<void*>(addr), sizeof(FChunkedArrayHeader))) return false;
    const auto* hdr = reinterpret_cast<const FChunkedArrayHeader*>(addr);

    if (hdr->MaxElements < 0x10000 || hdr->MaxElements > 0x2000000) return false;
    if ((hdr->MaxElements % 0x10000) != 0) return false;
    if (hdr->NumElements < 5000 || hdr->NumElements > hdr->MaxElements) return false;
    if (hdr->MaxChunks != (hdr->MaxElements / 0x10000)) return false;
    if (hdr->NumChunks <= 0 || hdr->NumChunks > hdr->MaxChunks) return false;
    if (hdr->NumChunks != ((hdr->NumElements + 0xFFFF) / 0x10000)) return false;

    const size_t ptrTableBytes = static_cast<size_t>(hdr->MaxChunks) * sizeof(uintptr_t);
    if (!IsReadableMemory(reinterpret_cast<void*>(hdr->Objects), ptrTableBytes)) return false;

    const auto* chunks = reinterpret_cast<const uintptr_t*>(hdr->Objects);
    if (!IsReadableMemory(reinterpret_cast<void*>(chunks[0]), 64)) return false;
    if (!IsReadableMemory(reinterpret_cast<void*>(chunks[hdr->NumChunks - 1]), 64)) return false;
    if (hdr->NumChunks < hdr->MaxChunks && chunks[hdr->NumChunks] != 0) return false;

    auto* candidate = reinterpret_cast<GObjectsPtr>(addr);
    SDK::UObject* o0 = candidate->GetByIndex(0);
    if (!IsReadableMemory(o0, sizeof(SDK::UObject))) return false;
    if (!IsReadableMemory(o0->Class, sizeof(SDK::UObject))) return false;
    return true;
}

static bool IsValidFNamePoolCandidate(uintptr_t addr) {
    if (!IsReadableMemory(reinterpret_cast<void*>(addr), 0x18)) return false;
    const auto* hdr = reinterpret_cast<const FNamePoolHeader*>(addr);

    if (hdr->CurrentBlock >= 8192) return false;
    if (hdr->CurrentByteCursor == 0 || hdr->CurrentByteCursor > 0x20000) return false;

    const uint8_t* block0 = hdr->Blocks[0];
    if (!IsReadableMemory(block0, 32)) return false;

    const uint16_t h0 = *reinterpret_cast<const uint16_t*>(block0);
    if ((h0 & 1) != 0 || (h0 >> 6) != 4) return false;
    if (std::memcmp(block0 + 2, "None", 4) != 0) return false;

    const uint16_t h1 = *reinterpret_cast<const uint16_t*>(block0 + 6);
    if ((h1 & 1) != 0 || (h1 >> 6) != 12) return false;
    if (std::memcmp(block0 + 8, "ByteProperty", 12) != 0) return false;

    if (hdr->CurrentBlock > 0) {
        const size_t blocksEndOffset = offsetof(FNamePoolHeader, Blocks) +
            (static_cast<size_t>(hdr->CurrentBlock) + 1) * sizeof(uint8_t*);
        if (!IsReadableMemory(reinterpret_cast<void*>(addr), blocksEndOffset)) return false;
        if (!IsReadableMemory(hdr->Blocks[hdr->CurrentBlock], 16)) return false;
    }
    return true;
}

static GObjectsPtr FindGObjects() {
    const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
    const uintptr_t staticAddr = base + static_cast<uintptr_t>(SDK::Offsets::GObjects);
    if (IsValidGObjectsCandidate(staticAddr)) {
        g_gobjectsMatchedStatic = true;
        return reinterpret_cast<GObjectsPtr>(staticAddr);
    }

    g_gobjectsMatchedStatic = false;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return nullptr;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return nullptr;

    const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
        if ((sec->Characteristics & IMAGE_SCN_MEM_WRITE) == 0) continue;
        const size_t size = sec->Misc.VirtualSize ? sec->Misc.VirtualSize : sec->SizeOfRawData;
        if (size < sizeof(FChunkedArrayHeader)) continue;

        const uintptr_t start = base + sec->VirtualAddress;
        const uintptr_t end = start + size - sizeof(FChunkedArrayHeader);
        for (uintptr_t cur = start; cur <= end; cur += 8) {
            if (IsValidGObjectsCandidate(cur)) return reinterpret_cast<GObjectsPtr>(cur);
        }
    }
    return nullptr;
}

static FNamePoolHeader* FindFNamePool() {
    const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return nullptr;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return nullptr;

    const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
        if ((sec->Characteristics & IMAGE_SCN_MEM_WRITE) == 0) continue;
        const size_t size = sec->Misc.VirtualSize ? sec->Misc.VirtualSize : sec->SizeOfRawData;
        if (size < 0x100) continue;

        const uintptr_t start = base + sec->VirtualAddress;
        const uintptr_t end = start + size - 0x18;
        for (uintptr_t cur = start; cur <= end; cur += 8) {
            if (IsValidFNamePoolCandidate(cur)) return reinterpret_cast<FNamePoolHeader*>(cur);
        }
    }
    return nullptr;
}

static uint32_t GetFNameCompIdx(const SDK::FName& name) {
    uint32_t compIdx = 0;
    std::memcpy(&compIdx, &name, sizeof(uint32_t));
    return compIdx;
}

static bool FNameEquals(const SDK::FName& name, const char* target, size_t targetLen) {
    if (!g_namePool) return false;

    const uint32_t compIdx = GetFNameCompIdx(name);
    const uint32_t blockIdx = compIdx >> 16;
    const uint32_t byteOffset = (compIdx & 0xFFFFu) * 2u;
    if (blockIdx >= 8192 || blockIdx > g_namePool->CurrentBlock) return false;

    const uint8_t* block = g_namePool->Blocks[blockIdx];
    if (!IsLikelyValidPtr(block)) return false;

    const uint8_t* entry = block + byteOffset;
    const uint16_t header = *reinterpret_cast<const uint16_t*>(entry);
    const bool isWide = (header & 1u) != 0;
    const uint16_t len = header >> 6;
    if (len != targetLen) return false;

    if (!isWide) return std::memcmp(entry + 2, target, targetLen) == 0;

    const auto* wideChars = reinterpret_cast<const wchar_t*>(entry + 2);
    for (size_t i = 0; i < targetLen; ++i) {
        if (static_cast<char>(wideChars[i] & 0xFF) != target[i]) return false;
    }
    return true;
}

static bool FNameStartsWith(const SDK::FName& name, const char* prefix, size_t prefixLen) {
    if (!g_namePool) return false;

    const uint32_t compIdx = GetFNameCompIdx(name);
    const uint32_t blockIdx = compIdx >> 16;
    const uint32_t byteOffset = (compIdx & 0xFFFFu) * 2u;
    if (blockIdx >= 8192 || blockIdx > g_namePool->CurrentBlock) return false;

    const uint8_t* block = g_namePool->Blocks[blockIdx];
    if (!IsLikelyValidPtr(block)) return false;

    const uint8_t* entry = block + byteOffset;
    const uint16_t header = *reinterpret_cast<const uint16_t*>(entry);
    const bool isWide = (header & 1u) != 0;
    const uint16_t len = header >> 6;
    if (len < prefixLen) return false;

    if (!isWide) return std::memcmp(entry + 2, prefix, prefixLen) == 0;

    const auto* wideChars = reinterpret_cast<const wchar_t*>(entry + 2);
    for (size_t i = 0; i < prefixLen; ++i) {
        if (static_cast<char>(wideChars[i] & 0xFF) != prefix[i]) return false;
    }
    return true;
}

template <size_t N>
static bool ObjNameEquals(const SDK::UObject* obj, const char(&literal)[N]) {
    if (!obj) return false;
    if (g_namePool) return FNameEquals(obj->Name, literal, N - 1);
    if (g_gobjectsMatchedStatic) return obj->GetName() == literal;
    return false;
}

template <size_t N>
static bool ObjNameStartsWith(const SDK::UObject* obj, const char(&prefix)[N]) {
    if (!obj) return false;
    if (g_namePool) return FNameStartsWith(obj->Name, prefix, N - 1);
    if (g_gobjectsMatchedStatic) return obj->GetName().rfind(prefix, 0) == 0;
    return false;
}

static void EnsureCachedNameIds() {
    if (g_nameIdsInitialized) return;
    if (!g_kismetStringLibCDO || !g_convStringToNameFunc || !oProcessEvent) return;

    auto resolveIdx = [](const wchar_t* s) -> uint32_t {
        struct ConvStringToNameParams {
            SDK::FString InString;
            SDK::FName ReturnValue;
        } params{};
        params.InString = SDK::FString(s);
        const auto origFlags = g_convStringToNameFunc->FunctionFlags;
        g_convStringToNameFunc->FunctionFlags |= 0x400; // FUNC_Native
        oProcessEvent(g_kismetStringLibCDO, g_convStringToNameFunc, &params);
        g_convStringToNameFunc->FunctionFlags = origFlags;
        return GetFNameCompIdx(params.ReturnValue);
        };

    g_setZoneChainVisNameIdx.store(resolveIdx(L"SetZoneChainVisibility"), std::memory_order_relaxed);
    g_setShogoNameIdx.store(resolveIdx(L"SetShogo"), std::memory_order_relaxed);
    g_destructNameIdx.store(resolveIdx(L"Destruct"), std::memory_order_relaxed);
    g_constructNameIdx.store(resolveIdx(L"Construct"), std::memory_order_relaxed);
    g_shogoPanelLNameIdx = resolveIdx(L"WBP_UI_ShogoPanel_L");
    g_shogoPanelRNameIdx = resolveIdx(L"WBP_UI_ShogoPanel_R");
    g_nameIdsInitialized = true;
}

static inline bool IsSetZoneChainVisFunc(const SDK::UFunction* fn) {
    if (!fn) return false;
    const uint32_t idx = GetFNameCompIdx(fn->Name);
    const uint32_t cached = g_setZoneChainVisNameIdx.load(std::memory_order_relaxed);
    if (cached != 0) return idx == cached;

    if (ObjNameEquals(fn, "SetZoneChainVisibility")) {
        if (idx != 0) g_setZoneChainVisNameIdx.store(idx, std::memory_order_relaxed);
        return true;
    }
    return false;
}

static inline bool IsSetShogoFunc(const SDK::UFunction* fn) {
    if (!fn) return false;
    const uint32_t idx = GetFNameCompIdx(fn->Name);
    const uint32_t cached = g_setShogoNameIdx.load(std::memory_order_relaxed);
    if (cached != 0) return idx == cached;

    if (ObjNameEquals(fn, "SetShogo")) {
        if (idx != 0) g_setShogoNameIdx.store(idx, std::memory_order_relaxed);
        return true;
    }
    return false;
}

static inline bool IsDestructFunc(const SDK::UFunction* fn) {
    if (!fn) return false;
    const uint32_t idx = GetFNameCompIdx(fn->Name);
    const uint32_t cached = g_destructNameIdx.load(std::memory_order_relaxed);
    if (cached != 0) return idx == cached;

    if (ObjNameEquals(fn, "Destruct")) {
        if (idx != 0) g_destructNameIdx.store(idx, std::memory_order_relaxed);
        return true;
    }
    return false;
}

static inline bool IsConstructFunc(const SDK::UFunction* fn) {
    if (!fn) return false;
    const uint32_t idx = GetFNameCompIdx(fn->Name);
    const uint32_t cached = g_constructNameIdx.load(std::memory_order_relaxed);
    if (cached != 0) return idx == cached;

    if (ObjNameEquals(fn, "Construct")) {
        if (idx != 0) g_constructNameIdx.store(idx, std::memory_order_relaxed);
        return true;
    }
    return false;
}

static bool HasMissingRuntimeRefs() {
    return !g_widgetClass || !g_getVisibilityFunc ||
        !g_textBlockClass || !g_textBlockGetTextFunc ||
        !g_richTextBlockClass || !g_richTextBlockGetTextFunc ||
        !g_kismetTextLibCDO || !g_convStringToTextFunc || !g_convTextToStringFunc ||
        !g_kismetStringLibCDO || !g_convStringToNameFunc;
}

static void RefreshMissingRuntimeRefs() {
    if (!g_gobjects || !HasMissingRuntimeRefs()) return;

    const int32_t total = g_gobjects->Num();
    for (int32_t i = 0; i < total; ++i) {
        SDK::UObject* obj = g_gobjects->GetByIndex(i);
        if (!IsLikelyValidPtr(obj) || !IsLikelyValidPtr(obj->Class)) continue;

        if (ObjNameEquals(obj->Class, "Class")) {
            if (!g_widgetClass && ObjNameEquals(obj, "Widget")) {
                g_widgetClass = static_cast<SDK::UClass*>(obj);
            }
            else if (!g_textBlockClass && ObjNameEquals(obj, "TextBlock")) {
                g_textBlockClass = static_cast<SDK::UClass*>(obj);
            }
            else if (!g_richTextBlockClass && ObjNameEquals(obj, "RichTextBlock")) {
                g_richTextBlockClass = static_cast<SDK::UClass*>(obj);
            }
        }
        else if (IsLikelyValidPtr(obj->Outer) && ObjNameEquals(obj->Class, "Function")) {
            if (ObjNameEquals(obj->Outer, "KismetTextLibrary")) {
                if (!g_convStringToTextFunc && ObjNameEquals(obj, "Conv_StringToText")) {
                    g_convStringToTextFunc = static_cast<SDK::UFunction*>(obj);
                }
                else if (!g_convTextToStringFunc && ObjNameEquals(obj, "Conv_TextToString")) {
                    g_convTextToStringFunc = static_cast<SDK::UFunction*>(obj);
                }
            }
            else if (!g_convStringToNameFunc && ObjNameEquals(obj, "Conv_StringToName") && ObjNameEquals(obj->Outer, "KismetStringLibrary")) {
                g_convStringToNameFunc = static_cast<SDK::UFunction*>(obj);
            }
            else if (!g_getVisibilityFunc && ObjNameEquals(obj, "GetVisibility") && ObjNameEquals(obj->Outer, "Widget")) {
                g_getVisibilityFunc = static_cast<SDK::UFunction*>(obj);
            }
            else if (!g_textBlockGetTextFunc && ObjNameEquals(obj, "GetText") && ObjNameEquals(obj->Outer, "TextBlock")) {
                g_textBlockGetTextFunc = static_cast<SDK::UFunction*>(obj);
            }
            else if (!g_richTextBlockGetTextFunc && ObjNameEquals(obj, "GetText") && ObjNameEquals(obj->Outer, "RichTextBlock")) {
                g_richTextBlockGetTextFunc = static_cast<SDK::UFunction*>(obj);
            }
        }
        else if (obj->IsDefaultObject()) {
            if (!g_kismetTextLibCDO && ObjNameEquals(obj->Class, "KismetTextLibrary")) {
                g_kismetTextLibCDO = obj;
            }
            else if (!g_kismetStringLibCDO && ObjNameEquals(obj->Class, "KismetStringLibrary")) {
                g_kismetStringLibCDO = obj;
            }
        }

        if (!HasMissingRuntimeRefs()) break;
    }
}

static bool ResolveUnrealRuntime(void** outProcessEventAddr) {
    if (!g_gobjects) g_gobjects = FindGObjects();
    if (!g_gobjects) {
        std::snprintf(g_resolverStatus, sizeof(g_resolverStatus), "Failed: GObjects not found");
        return false;
    }

    if (!g_namePool) g_namePool = FindFNamePool();
    if (!g_namePool && !g_gobjectsMatchedStatic) {
        std::snprintf(g_resolverStatus, sizeof(g_resolverStatus), "Failed: FNamePool not found");
        return false;
    }

    g_widgetClass = nullptr;
    g_textBlockClass = nullptr;
    g_textBlockGetTextFunc = nullptr;
    g_richTextBlockClass = nullptr;
    g_richTextBlockGetTextFunc = nullptr;
    g_getVisibilityFunc = nullptr;
    g_kismetTextLibCDO = nullptr;
    g_convStringToTextFunc = nullptr;
    g_convTextToStringFunc = nullptr;
    g_kismetStringLibCDO = nullptr;
    g_convStringToNameFunc = nullptr;

    RefreshMissingRuntimeRefs();

    if (!g_widgetClass || !g_kismetTextLibCDO || !g_convStringToTextFunc) {
        std::snprintf(g_resolverStatus, sizeof(g_resolverStatus), "Failed: Widget/KismetTextLibrary not found");
        return false;
    }

    void** vtable = *reinterpret_cast<void***>(g_widgetClass);
    if (!IsReadableMemory(vtable, (static_cast<size_t>(SDK::Offsets::ProcessEventIdx) + 1) * sizeof(void*))) {
        std::snprintf(g_resolverStatus, sizeof(g_resolverStatus), "Failed: ProcessEvent vtable invalid");
        return false;
    }

    *outProcessEventAddr = vtable[SDK::Offsets::ProcessEventIdx];
    return true;
}

static bool TryResolveUnrealRuntimeSEH(void** outProcessEventAddr) {
    __try {
        return ResolveUnrealRuntime(outProcessEventAddr);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// ------------------------- Shared ProcessEvent Bus & Custom Title Logic -------------------------

static constexpr wchar_t kPeBusPropName[] = L"TK8_ASI_PE_BUS_V1";
static constexpr uint32_t kPeBusMagic = 0x544B3850u; // 'TK8P'
static constexpr uint32_t kPeBusVersion = 1u;

using SharedPeCallbackFn = bool(__fastcall*)(SDK::UObject*, SDK::UFunction*, void*, ProcessEventFn);

struct SharedProcessEventBus {
    uint32_t magic;
    uint32_t version;
    ProcessEventFn originalProcessEvent;
    volatile LONG callbackCount;
    SharedPeCallbackFn callbacks[32];
};

static SharedProcessEventBus* g_peBus = nullptr;

static void __fastcall SharedProcessEventDispatch(SDK::UObject* obj, SDK::UFunction* fn, void* params) {
    SharedProcessEventBus* bus = g_peBus;
    if (!bus || !bus->originalProcessEvent) return;

    const LONG count = InterlockedCompareExchange(&bus->callbackCount, 0, 0);
    for (LONG i = 0; i < count && i < 32; ++i) {
        SharedPeCallbackFn cb = bus->callbacks[i];
        if (cb && cb(obj, fn, params, bus->originalProcessEvent)) {
            return;
        }
    }
    bus->originalProcessEvent(obj, fn, params);
}

static bool AttachToSharedProcessEventBus(
    HWND hwnd,
    void* peAddr,
    HANDLE hInitMutex,
    SharedPeCallbackFn cb,
    bool* outIsHost,
    MH_STATUS* outStatus
) {
    if (!hwnd || !peAddr || !cb) return false;
    if (hInitMutex) WaitForSingleObject(hInitMutex, INFINITE);

    bool ok = false;
    bool isHost = false;
    MH_STATUS st = MH_OK;

    auto* bus = reinterpret_cast<SharedProcessEventBus*>(GetPropW(hwnd, kPeBusPropName));
    if (!bus || bus->magic != kPeBusMagic || bus->version != kPeBusVersion) {
        bus = static_cast<SharedProcessEventBus*>(
            HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(SharedProcessEventBus))
            );
        if (bus) {
            bus->magic = kPeBusMagic;
            bus->version = kPeBusVersion;
            g_peBus = bus;

            st = MH_CreateHook(peAddr, &SharedProcessEventDispatch,
                reinterpret_cast<void**>(&bus->originalProcessEvent));
            if (st == MH_OK) {
                st = MH_EnableHook(peAddr);
            }

            if (st == MH_OK) {
                SetPropW(hwnd, kPeBusPropName, reinterpret_cast<HANDLE>(bus));
                isHost = true;
                ok = true;
            }
            else {
                g_peBus = nullptr;
                HeapFree(GetProcessHeap(), 0, bus);
                bus = nullptr;
            }
        }
    }
    else {
        g_peBus = bus;
        ok = true;
    }

    if (ok && bus) {
        oProcessEvent = bus->originalProcessEvent;
        const LONG count = bus->callbackCount;
        bool alreadyRegistered = false;
        for (LONG i = 0; i < count && i < 32; ++i) {
            if (bus->callbacks[i] == cb) {
                alreadyRegistered = true;
                break;
            }
        }
        if (!alreadyRegistered) {
            if (count >= 0 && count < 32) {
                bus->callbacks[count] = cb;
                MemoryBarrier();
                InterlockedIncrement(&bus->callbackCount);
            }
            else {
                ok = false;
            }
        }
    }

    if (hInitMutex) ReleaseMutex(hInitMutex);
    if (outIsHost) *outIsHost = isHost;
    if (outStatus) *outStatus = st;
    return ok;
}

static bool FindGameWindowAndThread(HWND* outHwnd, DWORD* outTid) {
    struct FindData { DWORD pid; HWND hwnd; DWORD tid; } data{ GetCurrentProcessId(), nullptr, 0 };
    EnumWindows([](HWND hwnd, LPARAM lParam) -> BOOL {
        auto* d = reinterpret_cast<FindData*>(lParam);
        DWORD pid = 0;
        DWORD tid = GetWindowThreadProcessId(hwnd, &pid);
        if (pid == d->pid) {
            char cls[64]{};
            if (GetClassNameA(hwnd, cls, sizeof(cls)) > 0 && std::strcmp(cls, "UnrealWindow") == 0) {
                d->hwnd = hwnd;
                d->tid = tid;
                return FALSE;
            }
        }
        return TRUE;
        }, reinterpret_cast<LPARAM>(&data));
    if (data.hwnd && data.tid != 0) {
        *outHwnd = data.hwnd;
        *outTid = data.tid;
        return true;
    }
    return false;
}

// Cached engine-allocated FTexts so repeated SetShogo calls do not leak allocations
struct CachedFText {
    std::string sourceUtf8;
    SDK::FText value{};
    bool valid = false;
};

enum ScreenClassTag : uint8_t {
    SC_Other = 0,
    SC_HudPlayer,
    SC_HudRoot,
    SC_HudAny,
    SC_ShogoPanel
};

struct ScreenClassSlot {
    SDK::UClass* cls = nullptr;
    uint8_t tag = SC_Other;
};

static ScreenClassSlot g_screenClassCache[1024]{};
static int32_t g_lastGObjectsTotal = 0;

static std::vector<CachedObjRef> g_cachedShogoPanels[2];
static std::unordered_map<uintptr_t, CachedObjRef> g_panelTextWidgets;
static std::unordered_map<uintptr_t, int32_t> g_destructedPanels;
static std::atomic<bool> g_panelDiscoveryNeeded{ true };

static CachedFText g_cachedLeftText;
static CachedFText g_cachedRightText;
static CachedFText g_cachedOrigLeftText;
static CachedFText g_cachedOrigRightText;
static std::unordered_map<uintptr_t, std::string> g_capturedOrigShogo;
static std::unordered_map<uintptr_t, std::string> g_appliedCustomShogo;

static ULONGLONG g_lastSweepTick = 0;
static ULONGLONG g_lastFullSweepTick = 0;
static constexpr ULONGLONG kMinFullSweepIntervalMs = 300;
static constexpr ULONGLONG kFallbackSweepIntervalMs = 2500;
static ULONGLONG g_lastUrgentSweepTick = 0;
static constexpr ULONGLONG kUrgentSweepCoalesceMs = 16;
static ULONGLONG g_pendingDelayedSweepTick = 0;

static inline uint8_t ClassifyScreenClass(const SDK::UObject* obj) {
    SDK::UClass* cls = obj->Class;
    const uint32_t slot = static_cast<uint32_t>((reinterpret_cast<uintptr_t>(cls) * 11400714819323198485ull) >> 54);
    if (g_screenClassCache[slot].cls == cls) {
        return g_screenClassCache[slot].tag;
    }

    uint8_t tag = SC_Other;
    if (ObjNameStartsWith(cls, "WBP_UI_")) {
        if (ObjNameEquals(cls, "WBP_UI_ShogoPanel_C")) tag = SC_ShogoPanel;
        else if (ObjNameStartsWith(cls, "WBP_UI_HUD_Player")) tag = SC_HudPlayer;
        else if (ObjNameEquals(cls, "WBP_UI_HUD_S2_C") || ObjNameEquals(cls, "WBP_UI_HUD_C")) tag = SC_HudRoot;
        else if (ObjNameStartsWith(cls, "WBP_UI_HUD")) tag = SC_HudAny;
    }
    g_screenClassCache[slot].cls = cls;
    g_screenClassCache[slot].tag = tag;
    return tag;
}

static bool IsPanelMarkedDestructed(const SDK::UObject* obj) {
    if (!IsLikelyValidPtr(obj)) return true;
    const auto it = g_destructedPanels.find(reinterpret_cast<uintptr_t>(obj));
    return it != g_destructedPanels.end() && it->second == obj->Index;
}

static void AddCachedShogoPanel(int side, SDK::UObject* obj) {
    if ((side != 0 && side != 1) || !IsLikelyValidPtr(obj)) return;
    const CachedObjRef ref = MakeCachedObjRef(obj);
    if (!ref.IsSet()) return;

    g_destructedPanels.erase(reinterpret_cast<uintptr_t>(obj));

    auto& list = g_cachedShogoPanels[side];
    for (auto& existing : list) {
        if (existing.ptr == ref.ptr) {
            existing.index = ref.index;
            return;
        }
    }
    list.push_back(ref);
}

static void ErasePanelStateByKey(uintptr_t key) {
    g_panelTextWidgets.erase(key);
    g_capturedOrigShogo.erase(key);
    g_appliedCustomShogo.erase(key);
}

static void PruneDeadOrDestructedPanels() {
    for (int side = 0; side < 2; ++side) {
        auto& list = g_cachedShogoPanels[side];
        for (auto it = list.begin(); it != list.end(); ) {
            if (!IsCachedRefLive(*it) || IsPanelMarkedDestructed(it->ptr)) {
                ErasePanelStateByKey(reinterpret_cast<uintptr_t>(it->ptr));
                it = list.erase(it);
            }
            else {
                ++it;
            }
        }
    }

    if (g_gobjects && !g_destructedPanels.empty()) {
        const int32_t total = g_gobjects->Num();
        for (auto it = g_destructedPanels.begin(); it != g_destructedPanels.end(); ) {
            const int32_t idx = it->second;
            const bool stillSameSlot = (idx >= 0 && idx < total &&
                reinterpret_cast<uintptr_t>(g_gobjects->GetByIndex(idx)) == it->first);
            if (!stillSameSlot) it = g_destructedPanels.erase(it);
            else ++it;
        }
    }
}

static void InvalidateCachedFTexts() {
    g_cachedLeftText.valid = false;
    g_cachedRightText.valid = false;
    g_cachedOrigLeftText.valid = false;
    g_cachedOrigRightText.valid = false;
}

static std::string FStringToUtf8(const SDK::FString& fstr) {
    struct RawFString {
        const wchar_t* Data;
        int32_t Num;
        int32_t Max;
    } raw{};
    static_assert(sizeof(SDK::FString) >= sizeof(RawFString), "Unexpected SDK::FString layout");
    std::memcpy(&raw, &fstr, sizeof(RawFString));

    if (!IsLikelyValidPtr(raw.Data) || raw.Num <= 1 || raw.Num > 512) return {};
    int wlen = raw.Num;
    while (wlen > 0 && raw.Data[wlen - 1] == L'\0') --wlen;
    if (wlen <= 0) return {};

    const int needed = WideCharToMultiByte(CP_UTF8, 0, raw.Data, wlen, nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, raw.Data, wlen, out.data(), needed, nullptr, nullptr);
    return out;
}

static std::string FTextToUtf8(const SDK::FText& text) {
    if (!g_kismetTextLibCDO || !g_convTextToStringFunc || !oProcessEvent) return {};
    struct ConvTextToStringParams {
        SDK::FText InText;
        SDK::FString ReturnValue;
    } params{};
    params.InText = text;

    const auto origFlags = g_convTextToStringFunc->FunctionFlags;
    g_convTextToStringFunc->FunctionFlags |= 0x400; // FUNC_Native
    oProcessEvent(g_kismetTextLibCDO, g_convTextToStringFunc, &params);
    g_convTextToStringFunc->FunctionFlags = origFlags;

    return FStringToUtf8(params.ReturnValue);
}

static bool IsBlankUtf8(const std::string& s) {
    for (unsigned char c : s) {
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n') return false;
    }
    return true;
}

static bool IsVisHiddenOrCollapsed(SDK::ESlateVisibility vis) {
    return vis == SDK::ESlateVisibility::Hidden || vis == SDK::ESlateVisibility::Collapsed;
}

static bool GetWidgetVis(SDK::UObject* obj, SDK::ESlateVisibility* outVis) {
    if (!outVis || !IsLikelyValidPtr(obj) || !g_widgetClass || !g_getVisibilityFunc || !oProcessEvent) return false;
    if (!IsLikelyValidPtr(obj->Class) || obj->IsDefaultObject() || !obj->IsA(g_widgetClass)) return false;

    struct GetVisParams {
        SDK::ESlateVisibility ReturnValue;
        uint8_t Pad[7]{};
    } params{};

    const auto origFlags = g_getVisibilityFunc->FunctionFlags;
    g_getVisibilityFunc->FunctionFlags |= 0x400;
    oProcessEvent(obj, g_getVisibilityFunc, &params);
    g_getVisibilityFunc->FunctionFlags = origFlags;

    *outVis = params.ReturnValue;
    return true;
}

static bool HasAncestorObjectFast(const SDK::UObject* obj, const SDK::UObject* ancestor, int maxDepth = 12) {
    if (!obj || !ancestor) return false;
    const SDK::UObject* cur = obj->Outer;
    for (int d = 0; d < maxDepth && IsLikelyValidPtr(cur); ++d) {
        if (cur == ancestor) return true;
        cur = cur->Outer;
    }
    return false;
}

static std::string ReadTextWidgetUtf8(SDK::UObject* widget) {
    if (!IsLikelyValidPtr(widget) || !IsLikelyValidPtr(widget->Class) || widget->IsDefaultObject() || !oProcessEvent) {
        return {};
    }

    SDK::UFunction* getTextFn = nullptr;
    if (g_textBlockClass && g_textBlockGetTextFunc && widget->IsA(g_textBlockClass)) {
        getTextFn = g_textBlockGetTextFunc;
    }
    else if (g_richTextBlockClass && g_richTextBlockGetTextFunc && widget->IsA(g_richTextBlockClass)) {
        getTextFn = g_richTextBlockGetTextFunc;
    }
    if (!getTextFn) return {};

    struct GetTextParams {
        SDK::FText ReturnValue;
        uint8_t Pad[0x18]{};
    } params{};
    const auto origFlags = getTextFn->FunctionFlags;
    getTextFn->FunctionFlags |= 0x400;
    oProcessEvent(widget, getTextFn, &params);
    getTextFn->FunctionFlags = origFlags;
    return FTextToUtf8(params.ReturnValue);
}

static bool GetOrCreateFText(const std::string& utf8, CachedFText& cache, SDK::FText* outText) {
    if (!outText || !g_kismetTextLibCDO || !g_convStringToTextFunc || !oProcessEvent) {
        return false;
    }

    if (cache.valid && cache.sourceUtf8 == utf8) {
        *outText = cache.value;
        return true;
    }

    std::wstring wide;
    if (!utf8.empty()) {
        const int needed = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()), nullptr, 0);
        if (needed <= 0) return false;
        wide.resize(static_cast<size_t>(needed));
        MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()), wide.data(), needed);
    }

    struct ConvStringToTextParams {
        SDK::FString InString;
        SDK::FText ReturnValue;
    } params{};
    params.InString = SDK::FString(wide.c_str());

    const auto origFlags = g_convStringToTextFunc->FunctionFlags;
    g_convStringToTextFunc->FunctionFlags |= 0x400; // FUNC_Native
    oProcessEvent(g_kismetTextLibCDO, g_convStringToTextFunc, &params);
    g_convStringToTextFunc->FunctionFlags = origFlags;

    cache.sourceUtf8 = utf8;
    cache.value = params.ReturnValue;
    cache.valid = true;
    *outText = cache.value;
    return true;
}

static bool IsArchetypeOrCDOFast(const SDK::UObject* obj) {
    const SDK::UObject* cur = obj;
    for (int d = 0; d < 8 && cur; ++d) {
        if (!IsLikelyValidPtr(cur)) return true;
        if (cur->IsDefaultObject()) return true;
        cur = cur->Outer;
    }
    return false;
}

static bool HasHudPlayerAncestorFast(const SDK::UObject* obj) {
    const SDK::UObject* cur = obj ? obj->Outer : nullptr;
    for (int depth = 0; depth < 12 && IsLikelyValidPtr(cur); ++depth) {
        if (IsLikelyValidPtr(cur->Class) && !cur->IsDefaultObject()) {
            const uint8_t sc = ClassifyScreenClass(cur);
            if (sc == SC_HudPlayer || sc == SC_HudRoot || sc == SC_HudAny) {
                return true;
            }
        }
        cur = cur->Outer;
    }
    return false;
}

static void InvokeSetShogo(SDK::UObject* panel, SDK::UFunction* setShogoFunc, const SDK::FText& text) {
    if (!IsLikelyValidPtr(panel) || !IsLikelyValidPtr(setShogoFunc) || !oProcessEvent) return;
    struct SetShogoParams {
        SDK::FText ShogoText;
        uint8_t ExtraPad[0x40]{};
    } params{};
    params.ShogoText = text;
    oProcessEvent(panel, setShogoFunc, &params);
}

static void GetActivePresetTitles(std::string& outLeft, std::string& outRight) {
    std::lock_guard<std::mutex> lock(g_cfgMutex);
    EnsureAtLeastOnePreset(g_cfg);
    const TitlePreset& active = g_cfg.presets[static_cast<size_t>(g_cfg.activePresetIndex)];
    outLeft = active.left;
    outRight = active.right;
}

// O(1) apply/restore over cached Shogo panels without scanning GObjects
static void ApplyCachedTitlesFast() {
    if (!g_gobjects || !g_widgetClass || !oProcessEvent) return;
    if (!IsCachedRefLive(g_setShogoFuncRef)) return;

    const bool enabled = g_modEnabled.load(std::memory_order_relaxed);
    if (!enabled && g_appliedCustomShogo.empty()) return;

    auto* setShogoFunc = static_cast<SDK::UFunction*>(g_setShogoFuncRef.ptr);
    std::string titles[2];
    if (enabled) {
        GetActivePresetTitles(titles[0], titles[1]);
    }

    for (int side = 0; side < 2; ++side) {
        auto& panels = g_cachedShogoPanels[side];
        for (auto it = panels.begin(); it != panels.end(); ) {
            if (!IsCachedRefLive(*it) || IsPanelMarkedDestructed(it->ptr)) {
                ErasePanelStateByKey(reinterpret_cast<uintptr_t>(it->ptr));
                it = panels.erase(it);
                continue;
            }

            SDK::UObject* panel = it->ptr;
            const auto key = reinterpret_cast<uintptr_t>(panel);
            SDK::ESlateVisibility panelVis = SDK::ESlateVisibility::Visible;
            const bool panelHidden = GetWidgetVis(panel, &panelVis) && IsVisHiddenOrCollapsed(panelVis);

            std::string liveText;
            const auto txtIt = g_panelTextWidgets.find(key);
            if (txtIt != g_panelTextWidgets.end()) {
                if (IsCachedRefLive(txtIt->second)) {
                    liveText = ReadTextWidgetUtf8(txtIt->second.ptr);
                }
                else {
                    g_panelTextWidgets.erase(txtIt);
                }
            }

            const auto appliedIt = g_appliedCustomShogo.find(key);
            const bool weAppliedCustom = (appliedIt != g_appliedCustomShogo.end());

            if (!IsBlankUtf8(liveText) && (!weAppliedCustom || liveText != appliedIt->second)) {
                g_capturedOrigShogo[key] = liveText;
            }

            CachedFText& customCache = (side == 0) ? g_cachedLeftText : g_cachedRightText;
            CachedFText& origCache = (side == 0) ? g_cachedOrigLeftText : g_cachedOrigRightText;
            const std::string& customStr = titles[side];

            if (enabled && !customStr.empty()) {
                if (panelHidden) {
                    ++it;
                    continue;
                }

                const auto origIt = g_capturedOrigShogo.find(key);
                const bool hasOrigTitle = (origIt != g_capturedOrigShogo.end() && !IsBlankUtf8(origIt->second));
                if (!hasOrigTitle) {
                    ++it;
                    continue;
                }

                if (weAppliedCustom && appliedIt->second == customStr && (liveText.empty() || liveText == customStr)) {
                    ++it;
                    continue;
                }

                SDK::FText customText{};
                if (GetOrCreateFText(customStr, customCache, &customText)) {
                    InvokeSetShogo(panel, setShogoFunc, customText);
                    g_appliedCustomShogo[key] = customStr;
                }
            }
            else if (weAppliedCustom) {
                const auto origIt = g_capturedOrigShogo.find(key);
                if (origIt != g_capturedOrigShogo.end()) {
                    SDK::FText origText{};
                    if (GetOrCreateFText(origIt->second, origCache, &origText)) {
                        InvokeSetShogo(panel, setShogoFunc, origText);
                    }
                }
                g_appliedCustomShogo.erase(key);
            }

            ++it;
        }
    }
}

static void RunTitleSweepOnGameThread(bool forceDiscover = false) {
    if (!g_gobjects || !g_widgetClass || !oProcessEvent) return;

    const bool enabled = g_modEnabled.load(std::memory_order_relaxed);
    if (!enabled && g_appliedCustomShogo.empty()) return;

    const int32_t total = g_gobjects->Num();
    if (total < g_lastGObjectsTotal) {
        std::memset(g_screenClassCache, 0, sizeof(g_screenClassCache));
    }
    g_lastGObjectsTotal = total;

    PruneDeadOrDestructedPanels();

    SDK::UFunction* setShogoFunc = IsCachedRefLive(g_setShogoFuncRef)
        ? static_cast<SDK::UFunction*>(g_setShogoFuncRef.ptr)
        : nullptr;

    const bool needDiscover =
        forceDiscover ||
        g_panelDiscoveryNeeded.exchange(false, std::memory_order_acq_rel) ||
        !setShogoFunc ||
        g_cachedShogoPanels[0].empty() ||
        g_cachedShogoPanels[1].empty();

    // Pass 1: Discover SetShogo and all live non-destructed Shogo panels across replays/matches
    if (needDiscover) {
        std::vector<SDK::UObject*> preferred[2];
        std::vector<SDK::UObject*> fallback[2];
        const uint32_t setShogoIdx = g_setShogoNameIdx.load(std::memory_order_relaxed);

        for (int32_t i = 0; i < total; ++i) {
            SDK::UObject* obj = g_gobjects->GetByIndex(i);
            if (!IsLikelyValidPtr(obj) || !IsLikelyValidPtr(obj->Class)) continue;

            const uint32_t nameIdx = GetFNameCompIdx(obj->Name);

            if (!setShogoFunc && ((setShogoIdx != 0) ? (nameIdx == setShogoIdx) : ObjNameEquals(obj, "SetShogo"))) {
                if (IsLikelyValidPtr(obj->Outer) && ObjNameEquals(obj->Class, "Function") &&
                    ObjNameEquals(obj->Outer, "WBP_UI_ShogoPanel_C")) {
                    setShogoFunc = static_cast<SDK::UFunction*>(obj);
                    g_setShogoFuncRef = MakeCachedObjRef(obj);
                }
                continue;
            }

            if (obj->IsDefaultObject()) continue;

            const bool isLeft = (g_shogoPanelLNameIdx != 0)
                ? (nameIdx == g_shogoPanelLNameIdx)
                : ObjNameEquals(obj, "WBP_UI_ShogoPanel_L");
            const bool isRight = !isLeft && ((g_shogoPanelRNameIdx != 0)
                ? (nameIdx == g_shogoPanelRNameIdx)
                : ObjNameEquals(obj, "WBP_UI_ShogoPanel_R"));
            if (!isLeft && !isRight) continue;

            if (IsPanelMarkedDestructed(obj)) continue;
            if (ClassifyScreenClass(obj) != SC_ShogoPanel || !obj->IsA(g_widgetClass) || IsArchetypeOrCDOFast(obj)) continue;

            const int side = isLeft ? 0 : 1;
            if (HasHudPlayerAncestorFast(obj)) {
                preferred[side].push_back(obj);
            }
            else {
                fallback[side].push_back(obj);
            }
        }

        for (int s = 0; s < 2; ++s) {
            const auto& chosenList = !preferred[s].empty() ? preferred[s] : fallback[s];
            for (SDK::UObject* chosen : chosenList) {
                AddCachedShogoPanel(s, chosen);
            }
        }
    }

    if (!setShogoFunc || (g_cachedShogoPanels[0].empty() && g_cachedShogoPanels[1].empty())) return;

    // Pass 2: Scan for child TextBlock/RichTextBlock only for panels missing both a cached text widget and a captured original title
    std::vector<SDK::UObject*> panelsNeedingText;
    for (int s = 0; s < 2; ++s) {
        for (const auto& ref : g_cachedShogoPanels[s]) {
            if (!IsCachedRefLive(ref)) continue;
            const auto key = reinterpret_cast<uintptr_t>(ref.ptr);
            const auto txtIt = g_panelTextWidgets.find(key);
            if (txtIt != g_panelTextWidgets.end() && IsCachedRefLive(txtIt->second)) continue;
            if (txtIt != g_panelTextWidgets.end()) g_panelTextWidgets.erase(txtIt);

            const auto origIt = g_capturedOrigShogo.find(key);
            if (origIt == g_capturedOrigShogo.end() || IsBlankUtf8(origIt->second)) {
                panelsNeedingText.push_back(ref.ptr);
            }
        }
    }

    if (!panelsNeedingText.empty() && (g_textBlockClass || g_richTextBlockClass)) {
        for (int32_t i = 0; i < total && !panelsNeedingText.empty(); ++i) {
            SDK::UObject* obj = g_gobjects->GetByIndex(i);
            if (!IsLikelyValidPtr(obj) || !IsLikelyValidPtr(obj->Class) || obj->IsDefaultObject()) continue;

            const bool isText =
                (g_textBlockClass && (obj->Class == g_textBlockClass || obj->IsA(g_textBlockClass))) ||
                (g_richTextBlockClass && (obj->Class == g_richTextBlockClass || obj->IsA(g_richTextBlockClass)));
            if (!isText || IsArchetypeOrCDOFast(obj)) continue;

            for (auto it = panelsNeedingText.begin(); it != panelsNeedingText.end(); ) {
                if (HasAncestorObjectFast(obj, *it, 12)) {
                    const std::string cur = ReadTextWidgetUtf8(obj);
                    if (!IsBlankUtf8(cur)) {
                        g_panelTextWidgets[reinterpret_cast<uintptr_t>(*it)] = MakeCachedObjRef(obj);
                        it = panelsNeedingText.erase(it);
                        continue;
                    }
                }
                ++it;
            }
        }
    }

    ApplyCachedTitlesFast();
}

static thread_local bool t_inTitleHook = false;

static bool OnCustomTitleProcessEventBody(SDK::UObject* obj, SDK::UFunction* fn, void* params, ProcessEventFn /*origPE*/) {
    if (!g_nameIdsInitialized) {
        EnsureCachedNameIds();
    }

    // 1. Intercept WBP_UI_ShogoPanel_C::SetShogo first for zero-flicker replacement
    if (fn && IsSetShogoFunc(fn) && params && IsLikelyValidPtr(params) &&
        obj && obj->Class && !obj->IsDefaultObject() && ClassifyScreenClass(obj) == SC_ShogoPanel) {
        const uint32_t objNameIdx = GetFNameCompIdx(obj->Name);
        const bool isLeft = (g_shogoPanelLNameIdx != 0)
            ? (objNameIdx == g_shogoPanelLNameIdx)
            : ObjNameEquals(obj, "WBP_UI_ShogoPanel_L");
        const bool isRight = !isLeft && ((g_shogoPanelRNameIdx != 0)
            ? (objNameIdx == g_shogoPanelRNameIdx)
            : ObjNameEquals(obj, "WBP_UI_ShogoPanel_R"));

        if ((isLeft || isRight) && HasHudPlayerAncestorFast(obj)) {
            const int side = isLeft ? 0 : 1;
            g_setShogoFuncRef = MakeCachedObjRef(fn);
            AddCachedShogoPanel(side, obj);

            const auto key = reinterpret_cast<uintptr_t>(obj);
            const auto* inText = reinterpret_cast<const SDK::FText*>(params);
            const std::string incomingOrig = FTextToUtf8(*inText);
            g_capturedOrigShogo[key] = incomingOrig;

            // Do not replace if the game is clearing/leaving the title blank (unequipped title plate)
            if (IsBlankUtf8(incomingOrig)) {
                g_appliedCustomShogo.erase(key);
                return false;
            }

            if (g_modEnabled.load(std::memory_order_relaxed)) {
                std::string leftStr, rightStr;
                GetActivePresetTitles(leftStr, rightStr);
                const std::string& wanted = isLeft ? leftStr : rightStr;
                if (!wanted.empty()) {
                    SDK::FText customText{};
                    if (GetOrCreateFText(wanted, isLeft ? g_cachedLeftText : g_cachedRightText, &customText)) {
                        InvokeSetShogo(obj, fn, customText);
                        g_appliedCustomShogo[key] = wanted;
                        return true;
                    }
                }
            }
        }
        return false;
    }

    // 2. Drop only the destructing HUD/panel's cached entries (never wipe a newly spawned replay's HUD)
    if (fn && IsDestructFunc(fn) && obj && obj->Class && !obj->IsDefaultObject()) {
        const uint8_t scTag = ClassifyScreenClass(obj);
        if (scTag == SC_HudPlayer || scTag == SC_HudRoot) {
            for (int s = 0; s < 2; ++s) {
                auto& list = g_cachedShogoPanels[s];
                for (auto it = list.begin(); it != list.end(); ) {
                    if (!IsCachedRefLive(*it) || HasAncestorObjectFast(it->ptr, obj, 12)) {
                        if (IsLikelyValidPtr(it->ptr)) {
                            const auto pKey = reinterpret_cast<uintptr_t>(it->ptr);
                            g_destructedPanels[pKey] = it->index;
                            ErasePanelStateByKey(pKey);
                        }
                        it = list.erase(it);
                    }
                    else {
                        ++it;
                    }
                }
            }
            std::memset(g_screenClassCache, 0, sizeof(g_screenClassCache));
            InvalidateCachedFTexts();
            g_panelDiscoveryNeeded.store(true, std::memory_order_release);
        }
        else if (scTag == SC_ShogoPanel) {
            const auto key = reinterpret_cast<uintptr_t>(obj);
            g_destructedPanels[key] = obj->Index;
            ErasePanelStateByKey(key);
            for (int s = 0; s < 2; ++s) {
                auto& list = g_cachedShogoPanels[s];
                for (auto it = list.begin(); it != list.end(); ) {
                    if (it->ptr == obj) it = list.erase(it);
                    else ++it;
                }
            }
            g_panelDiscoveryNeeded.store(true, std::memory_order_release);
        }
        return false;
    }

    const ULONGLONG now = GetTickCount64();

    auto isSequenceCallback = [&]() -> bool {
        return (obj && obj->Class && (ObjNameStartsWith(obj->Class, "UMGSequence") || ObjNameStartsWith(obj->Class, "MovieScene"))) ||
            (fn && ObjNameStartsWith(fn, "OnAnimation"));
        };

    // 3. Rate-limited full sweep + 16ms urgent coalesce + O(1) instant fast-toggle path
    const bool applyPending = g_applyRequested.load(std::memory_order_acquire);
    const bool urgentPending = g_urgentSweep.load(std::memory_order_acquire);
    if ((applyPending || urgentPending) && !isSequenceCallback()) {
        if (applyPending && (g_lastFullSweepTick == 0 || (now - g_lastFullSweepTick >= kMinFullSweepIntervalMs))) {
            g_applyRequested.store(false, std::memory_order_release);
            g_urgentSweep.store(false, std::memory_order_release);
            g_fastToggleDirty.store(false, std::memory_order_release);
            RunTitleSweepOnGameThread(true);
            g_lastFullSweepTick = now;
            g_lastUrgentSweepTick = now;
            g_lastSweepTick = now;
        }
        else if (urgentPending && (g_lastUrgentSweepTick == 0 || (now - g_lastUrgentSweepTick >= kUrgentSweepCoalesceMs))) {
            g_urgentSweep.store(false, std::memory_order_release);
            RunTitleSweepOnGameThread(false);
            g_lastUrgentSweepTick = now;
            g_lastSweepTick = now;
        }
        else if (applyPending && g_fastToggleDirty.exchange(false, std::memory_order_acq_rel)) {
            ApplyCachedTitlesFast();
        }
    }

    // 4. Coalesced post-Construct delayed sweep
    if (g_pendingDelayedSweepTick != 0 && now >= g_pendingDelayedSweepTick && !isSequenceCallback()) {
        g_pendingDelayedSweepTick = 0;
        if (g_modEnabled.load(std::memory_order_relaxed)) {
            RunTitleSweepOnGameThread(true);
            g_lastSweepTick = now;
        }
    }

    // 5. Low-frequency fallback sweep (2500ms) + late runtime-ref self-healing
    if ((now - g_lastSweepTick >= kFallbackSweepIntervalMs) && !isSequenceCallback()) {
        g_lastSweepTick = now;
        if (HasMissingRuntimeRefs()) {
            RefreshMissingRuntimeRefs();
            if (!g_nameIdsInitialized) {
                EnsureCachedNameIds();
            }
        }
        if (g_modEnabled.load(std::memory_order_relaxed)) {
            RunTitleSweepOnGameThread(false);
        }
    }

    // 6. Event-driven discovery & fallback triggers on Construct & SetZoneChainVisibility
    if (fn && obj && obj->Class && !obj->IsDefaultObject()) {
        if (IsConstructFunc(fn)) {
            const uint8_t scTag = ClassifyScreenClass(obj);
            if (scTag == SC_ShogoPanel) {
                g_destructedPanels.erase(reinterpret_cast<uintptr_t>(obj));
            }
            if (scTag == SC_HudPlayer || scTag == SC_HudRoot || scTag == SC_ShogoPanel) {
                g_panelDiscoveryNeeded.store(true, std::memory_order_release);
                if (g_modEnabled.load(std::memory_order_relaxed)) {
                    g_urgentSweep.store(true, std::memory_order_release);
                    g_pendingDelayedSweepTick = now + 200;
                }
            }
        }
        else if (g_modEnabled.load(std::memory_order_relaxed) &&
            IsSetZoneChainVisFunc(fn) && ClassifyScreenClass(obj) == SC_HudPlayer) {
            g_panelDiscoveryNeeded.store(true, std::memory_order_release);
            g_urgentSweep.store(true, std::memory_order_release);
            g_pendingDelayedSweepTick = now + 200;
        }
    }

    return false;
}

static bool __fastcall OnCustomTitleProcessEvent(SDK::UObject* obj, SDK::UFunction* fn, void* params, ProcessEventFn origPE) {
    if (t_inTitleHook) return false;
    g_peAnyThreadHits.fetch_add(1, std::memory_order_relaxed);

    const DWORD curTid = GetCurrentThreadId();
    const DWORD gameTid = g_gameThreadId.load(std::memory_order_relaxed);
    if (gameTid != 0 && curTid != gameTid) {
        // Self-heal if g_gameThreadId latched onto a transient boot/overlay window thread:
        // UMG widgets only dispatch ProcessEvent on the true UE GameThread.
        if (g_peGameThreadHits.load(std::memory_order_relaxed) == 0 &&
            IsLikelyValidPtr(obj) && g_widgetClass && IsLikelyValidPtr(obj->Class) && obj->IsA(g_widgetClass)) {
            g_gameThreadId.store(curTid, std::memory_order_relaxed);
        }
        else {
            return false;
        }
    }

    g_peGameThreadHits.fetch_add(1, std::memory_order_relaxed);

    bool handled = false;
    t_inTitleHook = true;
    __try {
        handled = OnCustomTitleProcessEventBody(obj, fn, params, origPE);
    }
    __finally {
        t_inTitleHook = false;
    }
    return handled;
}

static void SetModEnabledState(bool newState) {
    g_modEnabled.store(newState, std::memory_order_relaxed);
    g_statusToastSeq.fetch_add(1, std::memory_order_release);
    if (g_resolverReady.load(std::memory_order_acquire)) {
        if (g_peGameThreadHits.load(std::memory_order_relaxed) == 0) {
            TriggerProcessEventRecoveryAsync();
        }
        g_fastToggleDirty.store(true, std::memory_order_release);
        g_applyRequested.store(true, std::memory_order_release);
    }
}

// ------------------------- DirectX 12 + ImGui -------------------------

struct SrvHeapAllocator {
    ID3D12DescriptorHeap* heap = nullptr;
    D3D12_CPU_DESCRIPTOR_HANDLE cpuStart{};
    D3D12_GPU_DESCRIPTOR_HANDLE gpuStart{};
    UINT incSize = 0;
    std::vector<UINT> freeIndices;

    void Create(ID3D12Device* device, ID3D12DescriptorHeap* srvHeap, UINT capacity) {
        heap = srvHeap;
        cpuStart = heap->GetCPUDescriptorHandleForHeapStart();
        gpuStart = heap->GetGPUDescriptorHandleForHeapStart();
        incSize = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        freeIndices.clear();
        freeIndices.reserve(capacity);
        for (UINT i = capacity; i > 0; --i) freeIndices.push_back(i - 1);
    }

    void Alloc(D3D12_CPU_DESCRIPTOR_HANDLE* outCpu, D3D12_GPU_DESCRIPTOR_HANDLE* outGpu) {
        if (freeIndices.empty()) return;
        const UINT idx = freeIndices.back();
        freeIndices.pop_back();
        outCpu->ptr = cpuStart.ptr + static_cast<SIZE_T>(idx) * incSize;
        outGpu->ptr = gpuStart.ptr + static_cast<UINT64>(idx) * incSize;
    }

    void Free(D3D12_CPU_DESCRIPTOR_HANDLE cpu) {
        if (incSize == 0 || cpu.ptr < cpuStart.ptr) return;
        freeIndices.push_back(static_cast<UINT>((cpu.ptr - cpuStart.ptr) / incSize));
    }
};

struct FrameContext {
    ID3D12CommandAllocator* allocator = nullptr;
    ID3D12Resource* renderTarget = nullptr;
    D3D12_CPU_DESCRIPTOR_HANDLE rtvHandle{};
    UINT64 fenceValue = 0;
};

using PresentFn = HRESULT(__stdcall*)(IDXGISwapChain3*, UINT, UINT);
using ResizeBuffersFn = HRESULT(__stdcall*)(IDXGISwapChain3*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
using ExecuteCommandListsFn = void(__stdcall*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);

static PresentFn oPresent = nullptr;
static ResizeBuffersFn oResizeBuffers = nullptr;
static ExecuteCommandListsFn oExecuteCommandLists = nullptr;
static std::atomic<WNDPROC> g_origWndProc{ nullptr };

static std::recursive_mutex g_dxMutex;
static std::atomic<ID3D12Device*> g_device{ nullptr };
static std::atomic<ID3D12CommandQueue*> g_commandQueue{ nullptr };
static IDXGISwapChain* g_swapChain = nullptr;
static ID3D12DescriptorHeap* g_rtvHeap = nullptr;
static ID3D12DescriptorHeap* g_srvHeap = nullptr;
static ID3D12GraphicsCommandList* g_cmdList = nullptr;
static ID3D12Fence* g_fence = nullptr;
static HANDLE g_fenceEvent = nullptr;
static UINT64 g_fenceValue = 0;
static SrvHeapAllocator g_srvAllocator;
static std::vector<FrameContext> g_frames;
static HWND g_hwnd = nullptr;
static std::atomic<bool> g_imguiReady{ false };
static bool g_recreateTargets = false;
static int g_imguiInitTries = 0;
static std::string g_pendingShellUrl;

static void WaitForGpuIdle() {
    ID3D12CommandQueue* queue = g_commandQueue.load(std::memory_order_acquire);
    if (!queue || !g_fence || !g_fenceEvent) return;
    const UINT64 target = ++g_fenceValue;
    if (SUCCEEDED(queue->Signal(g_fence, target))) {
        if (g_fence->GetCompletedValue() < target) {
            g_fence->SetEventOnCompletion(target, g_fenceEvent);
            WaitForSingleObject(g_fenceEvent, INFINITE);
        }
    }
}

static void ReleaseRenderTargets() {
    for (auto& f : g_frames) {
        if (f.renderTarget) {
            f.renderTarget->Release();
            f.renderTarget = nullptr;
        }
    }
}

static void CleanupPartialImGuiInit() {
    ReleaseRenderTargets();
    for (auto& f : g_frames) {
        if (f.allocator) {
            f.allocator->Release();
            f.allocator = nullptr;
        }
    }
    g_frames.clear();
    if (g_cmdList) { g_cmdList->Release();    g_cmdList = nullptr; }
    if (g_rtvHeap) { g_rtvHeap->Release();    g_rtvHeap = nullptr; }
    if (g_fence) { g_fence->Release();      g_fence = nullptr; }
    if (g_fenceEvent) { CloseHandle(g_fenceEvent); g_fenceEvent = nullptr; }
    if (g_srvHeap) { g_srvHeap->Release();    g_srvHeap = nullptr; }
}

static bool CreateRenderTargets(IDXGISwapChain3* swapChain) {
    ID3D12Device* dev = g_device.load(std::memory_order_acquire);
    if (!dev || !swapChain) return false;

    DXGI_SWAP_CHAIN_DESC sd{};
    if (FAILED(swapChain->GetDesc(&sd)) || sd.BufferCount == 0) return false;
    const UINT count = sd.BufferCount;

    ReleaseRenderTargets();

    if (g_frames.size() != count || !g_rtvHeap) {
        for (auto& f : g_frames) {
            if (f.allocator) {
                f.allocator->Release();
                f.allocator = nullptr;
            }
        }
        g_frames.clear();
        if (g_rtvHeap) {
            g_rtvHeap->Release();
            g_rtvHeap = nullptr;
        }

        D3D12_DESCRIPTOR_HEAP_DESC rtvDesc{};
        rtvDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        rtvDesc.NumDescriptors = count;
        rtvDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        if (FAILED(dev->CreateDescriptorHeap(&rtvDesc, IID_PPV_ARGS(&g_rtvHeap))) || !g_rtvHeap) {
            return false;
        }

        g_frames.resize(count);
        for (UINT i = 0; i < count; ++i) {
            if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g_frames[i].allocator))) ||
                !g_frames[i].allocator) {
                ReleaseRenderTargets();
                for (auto& f : g_frames) {
                    if (f.allocator) { f.allocator->Release(); f.allocator = nullptr; }
                }
                g_frames.clear();
                g_rtvHeap->Release();
                g_rtvHeap = nullptr;
                return false;
            }
        }
    }

    const UINT rtvStep = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    D3D12_CPU_DESCRIPTOR_HANDLE rtvHandle = g_rtvHeap->GetCPUDescriptorHandleForHeapStart();
    for (UINT i = 0; i < count; ++i) {
        g_frames[i].rtvHandle = rtvHandle;
        if (FAILED(swapChain->GetBuffer(i, IID_PPV_ARGS(&g_frames[i].renderTarget))) || !g_frames[i].renderTarget) {
            ReleaseRenderTargets();
            return false;
        }
        dev->CreateRenderTargetView(g_frames[i].renderTarget, nullptr, rtvHandle);
        rtvHandle.ptr += rtvStep;
    }

    g_recreateTargets = false;
    return true;
}

static LRESULT CALLBACK hkWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_CLOSE || msg == WM_DESTROY) {
        FlushPendingConfigSync();
    }

    const bool anyUiOpen = g_menuOpen.load(std::memory_order_relaxed) ||
        g_firstTimeSetupOpen.load(std::memory_order_relaxed);
    const bool imguiReady = g_imguiReady.load(std::memory_order_acquire);

    bool typingInTextBox = false;
    if (anyUiOpen && imguiReady) {
        std::lock_guard<std::recursive_mutex> lock(g_dxMutex);
        typingInTextBox = ImGui::GetIO().WantTextInput;
    }

    if ((msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) && !(lParam & 0x40000000)) {
        const int target = g_rebindTarget.load(std::memory_order_relaxed);
        if (target != static_cast<int>(RebindTarget::None)) {
            if (wParam == VK_ESCAPE) {
                SetRebindTarget(RebindTarget::None);
                return 0;
            }
            if (IsModifierKey(wParam)) return 0;

            const KeyBind newBind{ static_cast<int>(wParam), GetCurrentModifiers() };
            bool updated = false;
            bool shouldSave = false;
            {
                std::lock_guard<std::mutex> lock(g_cfgMutex);
                if (target == static_cast<int>(RebindTarget::ToggleModKey) && newBind != g_cfg.menuBind) {
                    g_cfg.toggleModBind = newBind;
                    updated = true;
                }
                else if (target == static_cast<int>(RebindTarget::MenuKey) && newBind != g_cfg.toggleModBind) {
                    g_cfg.menuBind = newBind;
                    updated = true;
                }
                shouldSave = updated && g_cfg.keybindsConfigured;
            }
            if (shouldSave) SaveConfig();
            SetRebindTarget(RebindTarget::None);
            return 0;
        }

        if (!g_firstTimeSetupOpen.load(std::memory_order_relaxed) &&
            !IsAnotherModRebinding() &&
            !typingInTextBox &&
            !IsModifierKey(wParam)) {
            const KeyBind pressed{ static_cast<int>(wParam), GetCurrentModifiers() };
            KeyBind menuBind{};
            KeyBind toggleModBind{};
            bool allowToggleKey = true;
            {
                std::lock_guard<std::mutex> lock(g_cfgMutex);
                menuBind = g_cfg.menuBind;
                toggleModBind = g_cfg.toggleModBind;
                allowToggleKey = g_cfg.enableToggleKeybind;
            }

            if (pressed == menuBind) {
                g_menuOpen.store(!g_menuOpen.load(std::memory_order_relaxed), std::memory_order_relaxed);
                return 0;
            }
            if (allowToggleKey && pressed == toggleModBind && g_resolverReady.load(std::memory_order_acquire)) {
                static ULONGLONG s_lastToggleKeyTick = 0;
                const ULONGLONG nowTick = GetTickCount64();
                if (nowTick - s_lastToggleKeyTick >= 250) {
                    s_lastToggleKeyTick = nowTick;
                    SetModEnabledState(!g_modEnabled.load(std::memory_order_relaxed));
                }
                return 0;
            }
        }
    }

    if (anyUiOpen && imguiReady) {
        bool captureMouse = false;
        bool captureKeyboard = false;
        {
            std::lock_guard<std::recursive_mutex> lock(g_dxMutex);
            ImGui_ImplWin32_WndProcHandler(hwnd, msg, wParam, lParam);
            const ImGuiIO& io = ImGui::GetIO();
            captureMouse = io.WantCaptureMouse;
            captureKeyboard = io.WantCaptureKeyboard;
        }
        switch (msg) {
        case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_LBUTTONDBLCLK:
        case WM_RBUTTONDOWN: case WM_RBUTTONUP: case WM_RBUTTONDBLCLK:
        case WM_MBUTTONDOWN: case WM_MBUTTONUP: case WM_MBUTTONDBLCLK:
        case WM_MOUSEWHEEL: case WM_MOUSEHWHEEL: case WM_MOUSEMOVE:
            if (captureMouse) return TRUE;
            break;
        case WM_KEYDOWN: case WM_KEYUP: case WM_SYSKEYDOWN: case WM_SYSKEYUP:
        case WM_CHAR: case WM_SYSCHAR:
            if (captureKeyboard) return TRUE;
            break;
        default:
            break;
        }
    }

    WNDPROC prev = g_origWndProc.load(std::memory_order_acquire);
    return prev ? CallWindowProcW(prev, hwnd, msg, wParam, lParam)
        : DefWindowProcW(hwnd, msg, wParam, lParam);
}

static void HelpMarker(const char* desc) {
    ImGui::SameLine();
    ImGui::TextDisabled("(?)");
    if (ImGui::BeginItemTooltip()) {
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 35.0f);
        ImGui::TextUnformatted(desc);
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
}

static void TextLink(const char* label, const char* url) {
    const ImVec4 linkCol = ImVec4(0.40f, 0.72f, 1.00f, 1.00f);
    const ImVec4 hoverCol = ImVec4(0.60f, 0.85f, 1.00f, 1.00f);

    ImGui::TextColored(linkCol, "%s", label);
    if (ImGui::IsItemHovered()) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        const ImVec2 min = ImGui::GetItemRectMin();
        const ImVec2 max = ImGui::GetItemRectMax();
        ImGui::GetWindowDrawList()->AddLine(
            ImVec2(min.x, max.y),
            ImVec2(max.x, max.y),
            ImGui::GetColorU32(hoverCol)
        );
        if (ImGui::BeginItemTooltip()) {
            ImGui::TextUnformatted(url);
            ImGui::EndTooltip();
        }
        if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            g_pendingShellUrl = url;
        }
    }
}

static void PositionBadgeWindow(
    const ImGuiIO& io,
    BadgeAnchor anchor,
    int slot,
    float slotStride,
    int& customX,
    int& customY,
    bool draggableNow,
    bool& applyCustomPosOnce
) {
    constexpr float kMargin = 12.0f;
    if (anchor == BadgeAnchor::Custom) {
        if (customX < 0 || customY < 0) {
            customX = static_cast<int>(kMargin);
            customY = static_cast<int>(ClampFloat(io.DisplaySize.y - 52.0f, kMargin, io.DisplaySize.y - 20.0f));
            applyCustomPosOnce = true;
        }
        if (!draggableNow || applyCustomPosOnce) {
            const float cx = ClampFloat(static_cast<float>(customX), 0.0f, ClampFloat(io.DisplaySize.x - 40.0f, 0.0f, io.DisplaySize.x));
            const float cy = ClampFloat(static_cast<float>(customY), 0.0f, ClampFloat(io.DisplaySize.y - 20.0f, 0.0f, io.DisplaySize.y));
            ImGui::SetNextWindowPos(ImVec2(cx, cy), ImGuiCond_Always, ImVec2(0.0f, 0.0f));
            applyCustomPosOnce = false;
        }
        return;
    }

    const float stackOffset = static_cast<float>(slot) * slotStride;
    ImVec2 pos{};
    ImVec2 pivot{};
    switch (anchor) {
    case BadgeAnchor::BottomLeft:
        pos = ImVec2(kMargin, io.DisplaySize.y - kMargin - stackOffset);
        pivot = ImVec2(0.0f, 1.0f);
        break;
    case BadgeAnchor::BottomRight:
        pos = ImVec2(io.DisplaySize.x - kMargin, io.DisplaySize.y - kMargin - stackOffset);
        pivot = ImVec2(1.0f, 1.0f);
        break;
    case BadgeAnchor::TopLeft:
        pos = ImVec2(kMargin, kMargin + stackOffset);
        pivot = ImVec2(0.0f, 0.0f);
        break;
    case BadgeAnchor::TopRight:
        pos = ImVec2(io.DisplaySize.x - kMargin, kMargin + stackOffset);
        pivot = ImVec2(1.0f, 0.0f);
        break;
    default:
        break;
    }
    ImGui::SetNextWindowPos(pos, ImGuiCond_Always, pivot);
}

static void DrawOverlays() {
    ImGuiIO& io = ImGui::GetIO();
    const bool menuOpen = g_menuOpen.load(std::memory_order_relaxed);
    const bool setupOpen = g_firstTimeSetupOpen.load(std::memory_order_relaxed);
    const bool modEnabled = g_modEnabled.load(std::memory_order_relaxed);
    const bool resolverReady = g_resolverReady.load(std::memory_order_acquire);
    const bool resolverDone = g_resolverDone.load(std::memory_order_acquire);
    io.MouseDrawCursor = menuOpen || setupOpen;

    if (menuOpen != g_wasMenuOpen) {
        g_applyBadgeCustomPosOnce = true;
        g_applyToastCustomPosOnce = true;
        if (!menuOpen && (g_badgePosDirty || g_toastPosDirty)) {
            SaveConfig();
            g_badgePosDirty = false;
            g_toastPosDirty = false;
        }
        g_wasMenuOpen = menuOpen;
    }

    TitleConfig snap{};
    {
        std::lock_guard<std::mutex> lock(g_cfgMutex);
        EnsureAtLeastOnePreset(g_cfg);
        snap = g_cfg;
    }

    const std::string activePresetName = DisplayPresetName(snap.presets[static_cast<size_t>(snap.activePresetIndex)].name);
    const std::string statusText = BuildCustomTitleStatusText(snap, modEnabled);
    const float slotStride = ImGui::GetTextLineHeight() + ImGui::GetStyle().WindowPadding.y * 2.0f + 8.0f;

    // Detect enable/disable toggle event for status notification overlay
    const uint64_t currentToastSeq = g_statusToastSeq.load(std::memory_order_acquire);
    if (currentToastSeq != g_lastHandledToastSeq) {
        g_lastHandledToastSeq = currentToastSeq;
        if (snap.showStatusToast) {
            g_toastStartTick = GetTickCount64();
            g_toastActive = true;
            if (snap.statusToastAnchor == static_cast<int>(StatusToastAnchor::SameAsStartupBadge)) {
                g_badgeExpired = true;
            }
        }
    }

    // 1. Startup confirmation badge
    float badgeAlpha = 1.0f;
    if (snap.showStartupBadge && !g_badgeExpired && resolverDone) {
        const ULONGLONG now = GetTickCount64();
        if (g_badgeStartTick == 0) g_badgeStartTick = now;
        const ULONGLONG totalMs = static_cast<ULONGLONG>(snap.startupBadgeSeconds) * 1000ULL;
        const ULONGLONG elapsed = now - g_badgeStartTick;
        if (elapsed >= totalMs) {
            g_badgeExpired = true;
        }
        else if (totalMs - elapsed < 1000ULL) {
            badgeAlpha = static_cast<float>(totalMs - elapsed) / 1000.0f;
        }
    }

    const bool toastSharesBadgePos = (snap.statusToastAnchor == static_cast<int>(StatusToastAnchor::SameAsStartupBadge));
    const bool showBadgePreview = menuOpen && snap.showStartupBadge && !(g_toastActive && toastSharesBadgePos);
    const bool showBadge = snap.showStartupBadge && (!g_badgeExpired || showBadgePreview);
    if (showBadgePreview) badgeAlpha = 1.0f;

    if (showBadge) {
        const auto anchor = static_cast<BadgeAnchor>(snap.badgeAnchor);
        const bool isCustom = (anchor == BadgeAnchor::Custom);
        const bool draggableNow = isCustom && menuOpen;

        int slot = 0;
        if (isCustom) ReleaseBadgeSlot();
        else slot = AcquireBadgeSlot(snap.badgeAnchor);

        int badgeX = snap.badgeCustomX;
        int badgeY = snap.badgeCustomY;
        PositionBadgeWindow(io, anchor, slot, slotStride,
            badgeX, badgeY, draggableNow, g_applyBadgeCustomPosOnce);
        if (badgeX != snap.badgeCustomX || badgeY != snap.badgeCustomY) {
            std::lock_guard<std::mutex> lock(g_cfgMutex);
            g_cfg.badgeCustomX = badgeX;
            g_cfg.badgeCustomY = badgeY;
            snap.badgeCustomX = badgeX;
            snap.badgeCustomY = badgeY;
        }

        ImGuiWindowFlags badgeFlags =
            ImGuiWindowFlags_NoDecoration |
            ImGuiWindowFlags_AlwaysAutoResize |
            ImGuiWindowFlags_NoSavedSettings |
            ImGuiWindowFlags_NoFocusOnAppearing |
            ImGuiWindowFlags_NoNav;
        if (!draggableNow) badgeFlags |= ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoMove;

        ImGui::SetNextWindowBgAlpha(0.72f * badgeAlpha);
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, badgeAlpha);
        if (ImGui::Begin("##CustomTitleStartupBadge", nullptr, badgeFlags)) {
            if (!resolverDone) {
                ImGui::Text("%s: Initializing...", kModName);
            }
            else if (resolverReady) {
                if (draggableNow) {
                    ImGui::Text("%s: %s | [%s] Toggle | [%s] Menu  (Drag to move)",
                        kModName,
                        statusText.c_str(),
                        FormatKeyBind(snap.toggleModBind).c_str(),
                        FormatKeyBind(snap.menuBind).c_str());
                }
                else {
                    ImGui::Text("%s: %s | [%s] Toggle | [%s] Menu",
                        kModName,
                        statusText.c_str(),
                        FormatKeyBind(snap.toggleModBind).c_str(),
                        FormatKeyBind(snap.menuBind).c_str());
                }
            }
            else {
                ImGui::Text("%s Error: %s", kModName, g_resolverStatus);
            }

            if (draggableNow) {
                const ImVec2 curPos = ImGui::GetWindowPos();
                const int nx = static_cast<int>(ClampFloat(curPos.x, 0.0f, ClampFloat(io.DisplaySize.x - 40.0f, 0.0f, io.DisplaySize.x)));
                const int ny = static_cast<int>(ClampFloat(curPos.y, 0.0f, ClampFloat(io.DisplaySize.y - 20.0f, 0.0f, io.DisplaySize.y)));
                if (std::fabs(static_cast<float>(nx - snap.badgeCustomX)) >= 1.0f ||
                    std::fabs(static_cast<float>(ny - snap.badgeCustomY)) >= 1.0f) {
                        {
                            std::lock_guard<std::mutex> lock(g_cfgMutex);
                            g_cfg.badgeCustomX = nx;
                            g_cfg.badgeCustomY = ny;
                        }
                        snap.badgeCustomX = nx;
                        snap.badgeCustomY = ny;
                        g_badgePosDirty = true;
                }
                if (g_badgePosDirty && !ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                    SaveConfig();
                    g_badgePosDirty = false;
                }
            }
        }
        ImGui::End();
        ImGui::PopStyleVar();
    }
    else {
        ReleaseBadgeSlot();
    }

    // 2. Enable/Disable status notification overlay
    float toastAlpha = 1.0f;
    if (g_toastActive) {
        const ULONGLONG now = GetTickCount64();
        const ULONGLONG totalMs = static_cast<ULONGLONG>(snap.statusToastSeconds) * 1000ULL;
        const ULONGLONG elapsed = now - g_toastStartTick;
        if (elapsed >= totalMs) {
            g_toastActive = false;
        }
        else if (totalMs - elapsed < 750ULL) {
            toastAlpha = static_cast<float>(totalMs - elapsed) / 750.0f;
        }
    }

    const bool showSeparateToastPreview = menuOpen && snap.showStatusToast && !toastSharesBadgePos;
    const bool showToast = snap.showStatusToast && (g_toastActive || showSeparateToastPreview);
    if (showSeparateToastPreview && !g_toastActive) toastAlpha = 1.0f;

    if (showToast) {
        BadgeAnchor effectiveAnchor = BadgeAnchor::BottomLeft;
        int curX = -1;
        int curY = -1;
        bool* applyOncePtr = nullptr;
        bool draggableNow = false;
        int slot = 0;

        if (toastSharesBadgePos) {
            effectiveAnchor = static_cast<BadgeAnchor>(snap.badgeAnchor);
            curX = snap.badgeCustomX;
            curY = snap.badgeCustomY;
            applyOncePtr = &g_applyBadgeCustomPosOnce;
            draggableNow = (effectiveAnchor == BadgeAnchor::Custom) && menuOpen;
            if (effectiveAnchor == BadgeAnchor::Custom) ReleaseToastSlot();
            else slot = AcquireToastSlot(static_cast<int>(effectiveAnchor));
        }
        else {
            effectiveAnchor = static_cast<BadgeAnchor>(snap.statusToastAnchor - 1);
            curX = snap.statusToastCustomX;
            curY = snap.statusToastCustomY;
            applyOncePtr = &g_applyToastCustomPosOnce;
            draggableNow = (effectiveAnchor == BadgeAnchor::Custom) && menuOpen;
            if (effectiveAnchor == BadgeAnchor::Custom) ReleaseToastSlot();
            else slot = AcquireToastSlot(static_cast<int>(effectiveAnchor));
        }

        const int origX = curX;
        const int origY = curY;
        PositionBadgeWindow(io, effectiveAnchor, slot, slotStride,
            curX, curY, draggableNow, *applyOncePtr);
        if (curX != origX || curY != origY) {
            std::lock_guard<std::mutex> lock(g_cfgMutex);
            if (toastSharesBadgePos) {
                g_cfg.badgeCustomX = curX;
                g_cfg.badgeCustomY = curY;
                snap.badgeCustomX = curX;
                snap.badgeCustomY = curY;
            }
            else {
                g_cfg.statusToastCustomX = curX;
                g_cfg.statusToastCustomY = curY;
                snap.statusToastCustomX = curX;
                snap.statusToastCustomY = curY;
            }
        }

        ImGuiWindowFlags toastFlags =
            ImGuiWindowFlags_NoDecoration |
            ImGuiWindowFlags_AlwaysAutoResize |
            ImGuiWindowFlags_NoSavedSettings |
            ImGuiWindowFlags_NoFocusOnAppearing |
            ImGuiWindowFlags_NoNav;
        if (!draggableNow) toastFlags |= ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoMove;

        ImGui::SetNextWindowBgAlpha(0.76f * toastAlpha);
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, toastAlpha);
        if (ImGui::Begin("##CustomTitleStatusToast", nullptr, toastFlags)) {
            if (draggableNow) {
                ImGui::Text("%s: %s  (Drag to move)",
                    kModName,
                    statusText.c_str());
            }
            else {
                ImGui::Text("%s: %s",
                    kModName,
                    statusText.c_str());
            }

            if (draggableNow) {
                const ImVec2 winPos = ImGui::GetWindowPos();
                const int nx = static_cast<int>(ClampFloat(winPos.x, 0.0f, ClampFloat(io.DisplaySize.x - 40.0f, 0.0f, io.DisplaySize.x)));
                const int ny = static_cast<int>(ClampFloat(winPos.y, 0.0f, ClampFloat(io.DisplaySize.y - 20.0f, 0.0f, io.DisplaySize.y)));
                bool& dirtyRef = toastSharesBadgePos ? g_badgePosDirty : g_toastPosDirty;
                if (std::fabs(static_cast<float>(nx - curX)) >= 1.0f ||
                    std::fabs(static_cast<float>(ny - curY)) >= 1.0f) {
                        {
                            std::lock_guard<std::mutex> lock(g_cfgMutex);
                            if (toastSharesBadgePos) {
                                g_cfg.badgeCustomX = nx;
                                g_cfg.badgeCustomY = ny;
                            }
                            else {
                                g_cfg.statusToastCustomX = nx;
                                g_cfg.statusToastCustomY = ny;
                            }
                        }
                        dirtyRef = true;
                }
                if (dirtyRef && !ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                    SaveConfig();
                    dirtyRef = false;
                }
            }
        }
        ImGui::End();
        ImGui::PopStyleVar();
    }
    else {
        ReleaseToastSlot();
    }

    // 3. First-Time Keybind Setup popup
    if (setupOpen) {
        const int slot = AcquireSetupSlot();
        const float offset = static_cast<float>(slot) * 40.0f;
        ImGui::SetNextWindowPos(
            ImVec2(io.DisplaySize.x * 0.5f + offset, io.DisplaySize.y * 0.5f + offset),
            ImGuiCond_FirstUseEver,
            ImVec2(0.5f, 0.5f)
        );
        ImGui::SetNextWindowSize(ImVec2(450.0f, 0.0f), ImGuiCond_FirstUseEver);

        if (ImGui::Begin("Tekken 8 Custom Player Title - First-Time Setup", nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoCollapse)) {
            ImGui::TextWrapped("Set your shortcuts for Tekken 8 Custom Player Title. Supports single keys or modifier + key combinations (e.g. L-Ctrl + F5).");
            ImGui::TextDisabled("Use distinct shortcuts if multiple ASI mods are installed.");
            ImGui::Separator();

            const int target = g_rebindTarget.load(std::memory_order_relaxed);
            const std::string heldMods = (target != static_cast<int>(RebindTarget::None))
                ? FormatModifiers(GetCurrentModifiers()) : "";

            if (target == static_cast<int>(RebindTarget::ToggleModKey)) {
                std::string prompt = "Enable/Disable Mod: " + heldMods + "Press key... (ESC to cancel)";
                ImGui::Button(prompt.c_str());
            }
            else {
                std::string label = "Enable/Disable Mod Shortcut: " + FormatKeyBind(snap.toggleModBind) + " (Click to Rebind)";
                if (ImGui::Button(label.c_str())) SetRebindTarget(RebindTarget::ToggleModKey);
            }

            if (target == static_cast<int>(RebindTarget::MenuKey)) {
                std::string prompt = "Overlay Menu: " + heldMods + "Press key... (ESC to cancel)";
                ImGui::Button(prompt.c_str());
            }
            else {
                std::string label = "Overlay Menu Shortcut: " + FormatKeyBind(snap.menuBind) + " (Click to Rebind)";
                if (ImGui::Button(label.c_str())) SetRebindTarget(RebindTarget::MenuKey);
            }

            ImGui::Separator();

            if (ImGui::Button("Save & Continue")) {
                SetRebindTarget(RebindTarget::None);
                {
                    std::lock_guard<std::mutex> lock(g_cfgMutex);
                    g_cfg.keybindsConfigured = true;
                }
                SaveConfig();
                g_firstTimeSetupOpen.store(false, std::memory_order_relaxed);
                ReleaseSetupSlot();
            }
            ImGui::SameLine();
            if (ImGui::Button("Reset Defaults (F5 / L-Ctrl + F5)")) {
                std::lock_guard<std::mutex> lock(g_cfgMutex);
                g_cfg.toggleModBind = { VK_F5, MOD_NONE };
                g_cfg.menuBind = { VK_F5, MOD_LCTRL };
            }
        }
        ImGui::End();
    }
    else {
        ReleaseSetupSlot();
    }

    // 4. Settings GUI window (with progressive disclosure)
    if (menuOpen) {
        bool open = true;
        ImGui::SetNextWindowSize(ImVec2(430.0f, 0.0f), ImGuiCond_FirstUseEver);
        if (ImGui::Begin(kModName, &open, ImGuiWindowFlags_AlwaysAutoResize)) {
            bool configChanged = false;
            bool triggerApply = false;

            // --- Primary Section (Always Visible) ---
            bool enabledBox = modEnabled;
            ImGui::BeginDisabled(!resolverReady);
            if (ImGui::Checkbox("Enable Mod", &enabledBox)) {
                SetModEnabledState(enabledBox);
            }
            ImGui::EndDisabled();
            HelpMarker("Enables or disables custom title replacement live. Disabling restores the original in-game titles immediately.");

            if (ImGui::Checkbox("Enable Mod on Launch", &snap.enableOnLaunch)) configChanged = true;
            HelpMarker("Automatically enables Custom Player Title when Tekken 8 starts.");

            ImGui::Separator();

            // Preset selector + Add / Remove
            ImGui::SetNextItemWidth(220.0f);
            if (ImGui::BeginCombo("Preset", activePresetName.c_str())) {
                for (int i = 0; i < static_cast<int>(snap.presets.size()); ++i) {
                    const bool selected = (i == snap.activePresetIndex);
                    std::string itemLabel = DisplayPresetName(snap.presets[static_cast<size_t>(i)].name) + "##preset_" + std::to_string(i);
                    if (ImGui::Selectable(itemLabel.c_str(), selected)) {
                        snap.activePresetIndex = i;
                        configChanged = true;
                        if (modEnabled) triggerApply = true;
                    }
                    if (selected) ImGui::SetItemDefaultFocus();
                }
                ImGui::EndCombo();
            }

            ImGui::SameLine();
            ImGui::BeginDisabled(static_cast<int>(snap.presets.size()) >= kMaxPresets);
            if (ImGui::Button("+ Add")) {
                TitlePreset added{};
                std::snprintf(added.name, sizeof(added.name), "Preset %zu", snap.presets.size() + 1);
                snap.presets.push_back(added);
                snap.activePresetIndex = static_cast<int>(snap.presets.size()) - 1;
                configChanged = true;
                if (modEnabled) triggerApply = true;
            }
            ImGui::EndDisabled();

            ImGui::SameLine();
            ImGui::BeginDisabled(snap.presets.size() <= 1);
            if (ImGui::Button("Remove")) {
                if (snap.presets.size() > 1 &&
                    snap.activePresetIndex >= 0 &&
                    snap.activePresetIndex < static_cast<int>(snap.presets.size())) {
                    snap.presets.erase(snap.presets.begin() + snap.activePresetIndex);
                    if (snap.activePresetIndex >= static_cast<int>(snap.presets.size())) {
                        snap.activePresetIndex = static_cast<int>(snap.presets.size()) - 1;
                    }
                }
                EnsureAtLeastOnePreset(snap);
                configChanged = true;
                if (modEnabled) triggerApply = true;
            }
            ImGui::EndDisabled();

            // Active preset editor
            TitlePreset& editPreset = snap.presets[static_cast<size_t>(snap.activePresetIndex)];
            bool titleTextEdited = false;

            if (ImGui::InputText("Preset Name", editPreset.name, kPresetNameBufSize)) {
                configChanged = true;
            }
            if (ImGui::InputText("Left Side (P1)", editPreset.left, kTitleBufSize)) {
                configChanged = true;
                titleTextEdited = true;
            }
            HelpMarker("Custom title for Player 1 (Left). Leave blank to keep the default in-game title.");
            if (ImGui::InputText("Right Side (P2)", editPreset.right, kTitleBufSize)) {
                configChanged = true;
                titleTextEdited = true;
            }
            HelpMarker("Custom title for Player 2 (Right). Leave blank to keep the default in-game title.");

            if (titleTextEdited && modEnabled) {
                triggerApply = true;
            }

            ImGui::Separator();

            // --- Collapsible Section 1: Notifications ---
            if (ImGui::CollapsingHeader("Notifications")) {
                ImGui::TextDisabled("Startup Confirmation Badge");

                if (ImGui::Checkbox("Show Startup Badge", &snap.showStartupBadge)) configChanged = true;
                if (ImGui::SliderInt("Badge Duration (sec)", &snap.startupBadgeSeconds, 1, 15)) configChanged = true;

                static constexpr const char* kAnchorLabels[] = {
                    "Bottom-Left (Auto-Stack)",
                    "Bottom-Right (Auto-Stack)",
                    "Top-Left (Auto-Stack)",
                    "Top-Right (Auto-Stack)",
                    "Custom (Draggable)"
                };
                if (ImGui::Combo("Badge Position", &snap.badgeAnchor, kAnchorLabels, 5)) {
                    ReleaseBadgeSlot();
                    if (snap.badgeAnchor == static_cast<int>(BadgeAnchor::Custom)) {
                        g_applyBadgeCustomPosOnce = true;
                    }
                    configChanged = true;
                }

                if (snap.badgeAnchor == static_cast<int>(BadgeAnchor::Custom)) {
                    if (ImGui::Button("Reset Custom Badge Position")) {
                        snap.badgeCustomX = 12;
                        snap.badgeCustomY = static_cast<int>(ClampFloat(io.DisplaySize.y - 52.0f, 12.0f, io.DisplaySize.y - 20.0f));
                        g_applyBadgeCustomPosOnce = true;
                        configChanged = true;
                    }
                }

                ImGui::Separator();
                ImGui::TextDisabled("Enable/Disable Status Overlay");

                if (ImGui::Checkbox("Show Status on Enable/Disable", &snap.showStatusToast)) configChanged = true;
                if (ImGui::SliderInt("Status Duration (sec)", &snap.statusToastSeconds, 1, 15)) configChanged = true;

                static constexpr const char* kToastAnchorLabels[] = {
                    "Same as Startup Badge",
                    "Bottom-Left (Auto-Stack)",
                    "Bottom-Right (Auto-Stack)",
                    "Top-Left (Auto-Stack)",
                    "Top-Right (Auto-Stack)",
                    "Custom (Draggable)"
                };
                if (ImGui::Combo("Status Position", &snap.statusToastAnchor, kToastAnchorLabels, 6)) {
                    ReleaseToastSlot();
                    if (snap.statusToastAnchor == static_cast<int>(StatusToastAnchor::Custom)) {
                        g_applyToastCustomPosOnce = true;
                    }
                    configChanged = true;
                }
                HelpMarker("Follows the Startup Badge position by default, or select an independent corner/custom draggable position.");

                if (snap.statusToastAnchor == static_cast<int>(StatusToastAnchor::Custom)) {
                    if (ImGui::Button("Reset Custom Status Position")) {
                        snap.statusToastCustomX = 12;
                        snap.statusToastCustomY = static_cast<int>(ClampFloat(io.DisplaySize.y - 92.0f, 12.0f, io.DisplaySize.y - 20.0f));
                        g_applyToastCustomPosOnce = true;
                        configChanged = true;
                    }
                }
            }

            // --- Collapsible Section 2: Shortcuts ---
            if (ImGui::CollapsingHeader("Shortcuts")) {
                if (ImGui::Checkbox("Enable Mod Toggle Keybind", &snap.enableToggleKeybind)) configChanged = true;

                const int target = g_rebindTarget.load(std::memory_order_relaxed);
                const std::string heldMods = (target != static_cast<int>(RebindTarget::None))
                    ? FormatModifiers(GetCurrentModifiers()) : "";

                if (target == static_cast<int>(RebindTarget::ToggleModKey)) {
                    std::string prompt = "Enable/Disable Mod: " + heldMods + "Press key... (ESC to cancel)";
                    ImGui::Button(prompt.c_str());
                }
                else {
                    std::string label = "Enable/Disable Mod Shortcut: " + FormatKeyBind(snap.toggleModBind) + " (Rebind)";
                    if (ImGui::Button(label.c_str())) SetRebindTarget(RebindTarget::ToggleModKey);
                }

                if (target == static_cast<int>(RebindTarget::MenuKey)) {
                    std::string prompt = "Overlay Menu: " + heldMods + "Press key... (ESC to cancel)";
                    ImGui::Button(prompt.c_str());
                }
                else {
                    std::string label = "Overlay Menu Shortcut: " + FormatKeyBind(snap.menuBind) + " (Rebind)";
                    if (ImGui::Button(label.c_str())) SetRebindTarget(RebindTarget::MenuKey);
                }

                if (ImGui::Button("Reset Shortcuts (F5 / L-Ctrl + F5)")) {
                    snap.toggleModBind = { VK_F5, MOD_NONE };
                    snap.menuBind = { VK_F5, MOD_LCTRL };
                    configChanged = true;
                }
            }

            // --- Footer (Error state & Credits) ---
            if (resolverDone && !resolverReady) {
                ImGui::Separator();
                ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.35f, 1.0f), "Error: %s", g_resolverStatus);
            }

            ImGui::Separator();
            ImGui::TextDisabled("Credits:");
            ImGui::SameLine(0.0f, 4.0f);
            TextLink("Koenji", "https://tekkenmods.com/mod/4021");
            ImGui::SameLine(0.0f, 4.0f);
            ImGui::TextDisabled("(ExtraSettings)");
            ImGui::SameLine(0.0f, 6.0f);
            {
                const ImVec2 p = ImGui::GetCursorScreenPos();
                const float r = 1.8f;
                const float cy = p.y + ImGui::GetTextLineHeight() * 0.5f;
                ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(p.x + r, cy), r, ImGui::GetColorU32(ImGuiCol_TextDisabled));
                ImGui::Dummy(ImVec2(r * 2.0f, ImGui::GetTextLineHeight()));
            }
            ImGui::SameLine(0.0f, 6.0f);
            TextLink("corkgp", "https://corkgp.carrd.co/");
            ImGui::SameLine(0.0f, 4.0f);
            ImGui::TextDisabled("(ASI Mod)");

            if (configChanged) {
                {
                    std::lock_guard<std::mutex> lock(g_cfgMutex);
                    g_cfg = snap;
                }
                SaveConfig();
            }
            if (triggerApply && resolverReady && g_modEnabled.load(std::memory_order_relaxed)) {
                if (g_peGameThreadHits.load(std::memory_order_relaxed) == 0) {
                    TriggerProcessEventRecoveryAsync();
                }
                g_fastToggleDirty.store(true, std::memory_order_release);
                g_applyRequested.store(true, std::memory_order_release);
            }
        }
        ImGui::End();

        if (!open) g_menuOpen.store(false, std::memory_order_relaxed);
    }
}

static void EnsureWndProcHooked(HWND hwnd) {
    if (!hwnd || g_origWndProc.load(std::memory_order_acquire)) return;
    WNDPROC curProc = reinterpret_cast<WNDPROC>(GetWindowLongPtrW(hwnd, GWLP_WNDPROC));
    if (curProc && curProc != hkWndProc) {
        g_origWndProc.store(curProc, std::memory_order_release);
        WNDPROC prevProc = reinterpret_cast<WNDPROC>(
            SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(hkWndProc))
            );
        if (prevProc && prevProc != hkWndProc) {
            g_origWndProc.store(prevProc, std::memory_order_release);
        }
    }
}

static bool InitImGuiDX12(IDXGISwapChain3* swapChain) {
    ID3D12Device* dev = g_device.load(std::memory_order_acquire);
    ID3D12CommandQueue* queue = g_commandQueue.load(std::memory_order_acquire);
    if (!dev || !queue || g_imguiInitTries >= 5) return false;

    DXGI_SWAP_CHAIN_DESC sd{};
    if (FAILED(swapChain->GetDesc(&sd)) || sd.BufferCount == 0 || !sd.OutputWindow) return false;

    HWND expectedHwnd = g_unrealHwnd.load(std::memory_order_relaxed);
    if (expectedHwnd && sd.OutputWindow != expectedHwnd) return false;

    ++g_imguiInitTries;

    g_hwnd = sd.OutputWindow;
    const DWORD hwndTid = GetWindowThreadProcessId(g_hwnd, nullptr);
    if (hwndTid != 0) {
        g_gameThreadId.store(hwndTid, std::memory_order_relaxed);
    }

    D3D12_DESCRIPTOR_HEAP_DESC srvDesc{};
    srvDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    srvDesc.NumDescriptors = 64;
    srvDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(dev->CreateDescriptorHeap(&srvDesc, IID_PPV_ARGS(&g_srvHeap))) || !g_srvHeap) {
        CleanupPartialImGuiInit();
        return false;
    }
    g_srvAllocator.Create(dev, g_srvHeap, 64);

    if (!CreateRenderTargets(swapChain) || g_frames.empty() || !g_frames[0].allocator) {
        CleanupPartialImGuiInit();
        return false;
    }

    if (FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_frames[0].allocator, nullptr, IID_PPV_ARGS(&g_cmdList))) || !g_cmdList) {
        CleanupPartialImGuiInit();
        return false;
    }
    g_cmdList->Close();

    if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_fence))) || !g_fence) {
        CleanupPartialImGuiInit();
        return false;
    }
    g_fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!g_fenceEvent) {
        CleanupPartialImGuiInit();
        return false;
    }

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui::StyleColorsDark();
    ImGui::GetIO().IniFilename = nullptr;

    if (!ImGui_ImplWin32_Init(g_hwnd)) {
        ImGui::DestroyContext();
        CleanupPartialImGuiInit();
        return false;
    }

    ImGui_ImplDX12_InitInfo initInfo{};
    initInfo.Device = dev;
    initInfo.CommandQueue = queue;
    initInfo.NumFramesInFlight = static_cast<int>(sd.BufferCount);
    initInfo.RTVFormat = sd.BufferDesc.Format;
    initInfo.DSVFormat = DXGI_FORMAT_UNKNOWN;
    initInfo.SrvDescriptorHeap = g_srvHeap;
    initInfo.UserData = &g_srvAllocator;
    initInfo.SrvDescriptorAllocFn = [](ImGui_ImplDX12_InitInfo* info, D3D12_CPU_DESCRIPTOR_HANDLE* outCpu, D3D12_GPU_DESCRIPTOR_HANDLE* outGpu) {
        static_cast<SrvHeapAllocator*>(info->UserData)->Alloc(outCpu, outGpu);
        };
    initInfo.SrvDescriptorFreeFn = [](ImGui_ImplDX12_InitInfo* info, D3D12_CPU_DESCRIPTOR_HANDLE cpu, D3D12_GPU_DESCRIPTOR_HANDLE) {
        static_cast<SrvHeapAllocator*>(info->UserData)->Free(cpu);
        };

    if (!ImGui_ImplDX12_Init(&initInfo)) {
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();
        CleanupPartialImGuiInit();
        return false;
    }

    g_swapChain = swapChain;
    g_imguiReady.store(true, std::memory_order_release);
    return true;
}

static void __stdcall hkExecuteCommandLists(ID3D12CommandQueue* queue, UINT numLists, ID3D12CommandList* const* lists) {
    ID3D12Device* dev = g_device.load(std::memory_order_acquire);
    if (!g_commandQueue.load(std::memory_order_acquire) && dev && queue &&
        queue->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
        ID3D12Device* qDev = nullptr;
        if (SUCCEEDED(queue->GetDevice(IID_PPV_ARGS(&qDev)))) {
            bool sameDev = (qDev == dev);
            if (!sameDev) {
                IUnknown* unkA = nullptr;
                IUnknown* unkB = nullptr;
                if (SUCCEEDED(qDev->QueryInterface(IID_PPV_ARGS(&unkA))) &&
                    SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&unkB)))) {
                    sameDev = (unkA == unkB);
                }
                if (unkA) unkA->Release();
                if (unkB) unkB->Release();
            }
            if (sameDev) {
                ID3D12CommandQueue* expected = nullptr;
                if (g_commandQueue.compare_exchange_strong(expected, queue, std::memory_order_release)) {
                    queue->AddRef();
                }
            }
            qDev->Release();
        }
    }
    oExecuteCommandLists(queue, numLists, lists);
}

static HRESULT __stdcall hkResizeBuffers(IDXGISwapChain3* swapChain, UINT bufferCount, UINT width, UINT height, DXGI_FORMAT newFormat, UINT flags) {
    {
        std::lock_guard<std::recursive_mutex> lock(g_dxMutex);
        if (g_imguiReady.load(std::memory_order_acquire) && (!g_swapChain || swapChain == g_swapChain)) {
            WaitForGpuIdle();
            ReleaseRenderTargets();
            g_recreateTargets = true;
        }
    }
    return oResizeBuffers(swapChain, bufferCount, width, height, newFormat, flags);
}

static HRESULT __stdcall hkPresent(IDXGISwapChain3* swapChain, UINT syncInterval, UINT flags) {
    HWND hwndToHook = nullptr;
    std::string urlToOpen;
    {
        std::lock_guard<std::recursive_mutex> lock(g_dxMutex);

        if (!g_swapChain || swapChain == g_swapChain) {
            if (!g_device.load(std::memory_order_acquire)) {
                DXGI_SWAP_CHAIN_DESC sd{};
                HWND expectedHwnd = g_unrealHwnd.load(std::memory_order_relaxed);
                if (SUCCEEDED(swapChain->GetDesc(&sd)) && (!expectedHwnd || sd.OutputWindow == expectedHwnd)) {
                    ID3D12Device* dev = nullptr;
                    if (SUCCEEDED(swapChain->GetDevice(IID_PPV_ARGS(&dev))) && dev) {
                        ID3D12Device* expectedDev = nullptr;
                        if (!g_device.compare_exchange_strong(expectedDev, dev, std::memory_order_release)) {
                            dev->Release();
                        }
                    }
                }
            }

            if (!g_imguiReady.load(std::memory_order_acquire)) {
                if (g_device.load(std::memory_order_acquire) && g_commandQueue.load(std::memory_order_acquire)) {
                    InitImGuiDX12(swapChain);
                }
            }
            else if (g_recreateTargets) {
                CreateRenderTargets(swapChain);
            }

            if (g_imguiReady.load(std::memory_order_acquire) && g_hwnd && !g_origWndProc.load(std::memory_order_acquire)) {
                hwndToHook = g_hwnd;
            }

            ID3D12CommandQueue* queue = g_commandQueue.load(std::memory_order_acquire);
            if (g_imguiReady.load(std::memory_order_acquire) && queue && !g_frames.empty() && g_cmdList && g_fence && g_fenceEvent) {
                const bool uiIdle =
                    !g_menuOpen.load(std::memory_order_relaxed) &&
                    !g_firstTimeSetupOpen.load(std::memory_order_relaxed) &&
                    !g_wasMenuOpen &&
                    !g_toastActive &&
                    (g_badgeExpired || !g_showStartupBadgeFast.load(std::memory_order_relaxed)) &&
                    (g_statusToastSeq.load(std::memory_order_acquire) == g_lastHandledToastSeq);

                if (!uiIdle) {
                    const UINT idx = swapChain->GetCurrentBackBufferIndex();
                    if (idx < g_frames.size() && g_frames[idx].renderTarget && g_frames[idx].allocator) {
                        ImGui_ImplDX12_NewFrame();
                        ImGui_ImplWin32_NewFrame();
                        ImGui::NewFrame();

                        DrawOverlays();

                        ImGui::Render();

                        ImDrawData* drawData = ImGui::GetDrawData();
                        if (drawData && drawData->CmdListsCount > 0) {
                            FrameContext& ctx = g_frames[idx];
                            if (ctx.fenceValue != 0 && g_fence->GetCompletedValue() < ctx.fenceValue) {
                                g_fence->SetEventOnCompletion(ctx.fenceValue, g_fenceEvent);
                                WaitForSingleObject(g_fenceEvent, 2000);
                            }

                            if ((ctx.fenceValue == 0 || g_fence->GetCompletedValue() >= ctx.fenceValue) &&
                                SUCCEEDED(ctx.allocator->Reset()) &&
                                SUCCEEDED(g_cmdList->Reset(ctx.allocator, nullptr))) {
                                D3D12_RESOURCE_BARRIER barrier{};
                                barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                                barrier.Transition.pResource = ctx.renderTarget;
                                barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                                barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
                                barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
                                g_cmdList->ResourceBarrier(1, &barrier);

                                g_cmdList->OMSetRenderTargets(1, &ctx.rtvHandle, FALSE, nullptr);
                                ID3D12DescriptorHeap* heaps[] = { g_srvHeap };
                                g_cmdList->SetDescriptorHeaps(1, heaps);

                                ImGui_ImplDX12_RenderDrawData(drawData, g_cmdList);

                                barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
                                barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
                                g_cmdList->ResourceBarrier(1, &barrier);
                                g_cmdList->Close();

                                ID3D12CommandList* cmdLists[] = { g_cmdList };
                                oExecuteCommandLists(queue, 1, cmdLists);

                                const UINT64 sig = ++g_fenceValue;
                                if (SUCCEEDED(queue->Signal(g_fence, sig))) {
                                    ctx.fenceValue = sig;
                                }
                            }
                        }

                        if (!g_pendingShellUrl.empty()) {
                            urlToOpen.swap(g_pendingShellUrl);
                        }
                    }
                }
            }
        }
    }

    if (hwndToHook) {
        EnsureWndProcHooked(hwndToHook);
    }
    if (!urlToOpen.empty()) {
        ShellExecuteA(nullptr, "open", urlToOpen.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }

    return oPresent(swapChain, syncInterval, flags);
}

// ------------------------- Initialization -------------------------

static HANDLE OpenHookInitMutex() {
    wchar_t name[96]{};
    std::swprintf(name, sizeof(name) / sizeof(name[0]),
        L"Local\\TK8_ASI_HookInitMutex_%lu", GetCurrentProcessId());
    return CreateMutexW(nullptr, FALSE, name);
}

static DWORD WINAPI RecoverProcessEventHookThread(LPVOID) {
    HWND liveHwnd = nullptr;
    DWORD liveTid = 0;
    if (FindGameWindowAndThread(&liveHwnd, &liveTid)) {
        g_unrealHwnd.store(liveHwnd, std::memory_order_relaxed);
        g_gameThreadId.store(liveTid, std::memory_order_relaxed);
    }
    else {
        liveHwnd = g_unrealHwnd.load(std::memory_order_relaxed);
    }

    void* peAddr = g_peHookAddr.load(std::memory_order_acquire);
    if (!peAddr) {
        TryResolveUnrealRuntimeSEH(&peAddr);
        if (peAddr) g_peHookAddr.store(peAddr, std::memory_order_release);
    }

    if (liveHwnd && peAddr) {
        HANDLE hInitMutex = OpenHookInitMutex();
        if (g_peIsHost.load(std::memory_order_acquire)) {
            if (hInitMutex) WaitForSingleObject(hInitMutex, INFINITE);
            MH_EnableHook(peAddr);
            if (hInitMutex) ReleaseMutex(hInitMutex);
        }
        else {
            bool isHost = false;
            MH_STATUS st = MH_OK;
            if (AttachToSharedProcessEventBus(liveHwnd, peAddr, hInitMutex, &OnCustomTitleProcessEvent, &isHost, &st)) {
                if (isHost) g_peIsHost.store(true, std::memory_order_release);
            }
        }
        if (hInitMutex) CloseHandle(hInitMutex);
    }

    g_panelDiscoveryNeeded.store(true, std::memory_order_release);
    g_applyRequested.store(true, std::memory_order_release);
    g_peRecoverRunning.store(false, std::memory_order_release);
    return 0;
}

static void TriggerProcessEventRecoveryAsync() {
    if (g_peRecoverRunning.exchange(true, std::memory_order_acq_rel)) return;
    HANDLE t = CreateThread(nullptr, 0, RecoverProcessEventHookThread, nullptr, 0, nullptr);
    if (t) CloseHandle(t);
    else g_peRecoverRunning.store(false, std::memory_order_release);
}

static DWORD WINAPI MainThread(HMODULE hModule) {
    g_hModule = hModule;
    InitIniPath(hModule);
    LoadConfig();

    g_configSaveEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (g_configSaveEvent) {
        HANDLE cfgThread = CreateThread(nullptr, 0, ConfigWriterThread, nullptr, 0, nullptr);
        if (cfgThread) CloseHandle(cfgThread);
    }

    if (MH_Initialize() != MH_OK) return 1;

    HWND gameHwnd = nullptr;
    DWORD gameTid = 0;
    while (!FindGameWindowAndThread(&gameHwnd, &gameTid)) {
        Sleep(200);
    }
    g_unrealHwnd.store(gameHwnd, std::memory_order_relaxed);
    g_gameThreadId.store(gameTid, std::memory_order_relaxed);

    // Wait until UnrealWindow is visible with a real client area (avoids early-boot DX12 hook races)
    for (int wait = 0; wait < 150; ++wait) {
        RECT rc{};
        if (IsWindowVisible(gameHwnd) && GetClientRect(gameHwnd, &rc) &&
            (rc.right - rc.left) > 0 && (rc.bottom - rc.top) > 0) {
            break;
        }
        Sleep(100);
    }
    if (FindGameWindowAndThread(&gameHwnd, &gameTid)) {
        g_unrealHwnd.store(gameHwnd, std::memory_order_relaxed);
        g_gameThreadId.store(gameTid, std::memory_order_relaxed);
    }

    // Wait for UE5 GObjects/FNamePool readiness before creating dummy DX12 objects or installing hooks
    void* peAddr = nullptr;
    for (int attempt = 0; attempt < 120; ++attempt) {
        if (TryResolveUnrealRuntimeSEH(&peAddr)) break;
        Sleep(250);
    }

    // Brief settle window so any early-boot third-party DX12 overlay finishes hooking before kiero::init runs
    Sleep(1500);

    HANDLE hInitMutex = OpenHookInitMutex();

    bool dxHooked = false;
    while (!dxHooked) {
        if (hInitMutex) WaitForSingleObject(hInitMutex, INFINITE);
        if (kiero::init(kiero::RenderType::D3D12) == kiero::Status::Success) {
            auto* methods = kiero::getMethodsTable();
            void* execAddr = reinterpret_cast<void*>(methods[54]);
            void* presentAddr = reinterpret_cast<void*>(methods[140]);
            void* resizeAddr = reinterpret_cast<void*>(methods[145]);

            if (MH_CreateHook(execAddr, &hkExecuteCommandLists, reinterpret_cast<void**>(&oExecuteCommandLists)) == MH_OK) MH_EnableHook(execAddr);
            if (MH_CreateHook(presentAddr, &hkPresent, reinterpret_cast<void**>(&oPresent)) == MH_OK) MH_EnableHook(presentAddr);
            if (MH_CreateHook(resizeAddr, &hkResizeBuffers, reinterpret_cast<void**>(&oResizeBuffers)) == MH_OK) MH_EnableHook(resizeAddr);
            dxHooked = true;
        }
        if (hInitMutex) ReleaseMutex(hInitMutex);
        if (!dxHooked) Sleep(500);
    }

    for (int wait = 0; wait < 100 && !g_imguiReady.load(std::memory_order_acquire); ++wait) {
        Sleep(100);
    }

    if (peAddr) {
        bool isHost = false;
        MH_STATUS st = MH_OK;
        if (AttachToSharedProcessEventBus(gameHwnd, peAddr, hInitMutex, &OnCustomTitleProcessEvent, &isHost, &st)) {
            g_peHookAddr.store(peAddr, std::memory_order_release);
            g_peIsHost.store(isHost, std::memory_order_release);
            g_resolverReady.store(true, std::memory_order_release);
            std::snprintf(
                g_resolverStatus,
                sizeof(g_resolverStatus),
                "OK (GObjects:%s | Names:%s | PE:%s)",
                g_gobjectsMatchedStatic ? "Static" : "AutoScan",
                g_namePool ? "FNamePool" : "SDK",
                isHost ? "SharedHost" : "SharedClient"
            );
            if (g_modEnabled.load(std::memory_order_relaxed)) {
                g_applyRequested.store(true, std::memory_order_release);
            }
        }
        else {
            std::snprintf(g_resolverStatus, sizeof(g_resolverStatus),
                "Failed: PE Bus (%s)", MH_StatusToString(st));
        }
    }

    if (hInitMutex) CloseHandle(hInitMutex);
    g_resolverDone.store(true, std::memory_order_release);

    // Self-healing watchdog: if ProcessEvent never fired within 4s of attaching, re-sync HWND/TID & hook
    if (g_resolverReady.load(std::memory_order_acquire)) {
        Sleep(4000);
        if (g_peGameThreadHits.load(std::memory_order_relaxed) == 0) {
            TriggerProcessEventRecoveryAsync();
        }
    }
    return 0;
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID) {
    if (ul_reason_for_call == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hModule);
        HANDLE thread = CreateThread(nullptr, 0, reinterpret_cast<LPTHREAD_START_ROUTINE>(MainThread), hModule, 0, nullptr);
        if (thread) CloseHandle(thread);
    }
    return TRUE;
}
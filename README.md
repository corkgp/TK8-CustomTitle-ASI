# Tekken 8 Custom Player Title (ASI)

A standalone, client-side C++ `.asi` port of the custom player title feature from [Koenji's ExtraSettings](https://tekkenmods.com/mod/4021) (UE4SS) for **Tekken 8** (loaded via Ultimate ASI Loader), expanded with multi-preset management, an ImGui overlay menu, and in-game update checking.

[![Tekken 8 Custom Player Title Showcase](assets/preview.png)](https://www.youtube.com/watch?v=PcXTQ-T8R5c)

*▶ Click the preview above or the hyperlink [here to watch the full showcase video on YouTube](https://www.youtube.com/watch?v=PcXTQ-T8R5c).*

## Features

All options can be toggled live in-game without restarting or requiring UE4SS, and turning the mod off restores original in-game titles immediately.

### Title Customization & Presets

* **Live Title Replacement & Instant Restore:** Customize Left (P1) and Right (P2) player titles in real time across matches and replays without restarting or requiring UE4SS. Toggling the mod off immediately restores the original in-game titles.

* **Preset Manager:** Create, rename, switch, and delete up to 32 title presets saved automatically to `TekkenCustomTitle.ini` next to the `.asi`. Leaving either side blank keeps that player's default in-game title.

### In-Game Overlay, Notifications & Updates

* **Real-Time ImGui Menu:** Configure all presets and options live via a Dear ImGui overlay saved automatically to `TekkenCustomTitle.ini` next to the `.asi`.

* **Customizable Notifications & Shortcuts:** Includes rebindable hotkeys, an optional startup confirmation badge, and an enable/disable status overlay with adjustable duration and corner or custom draggable positioning.

* **Built-In Update Checker:** Checks GitHub Releases on launch (or manually via **Check for Updates** in the **Updates** section), displays a changelog prompt when a newer version is available (reopenable anytime via **View Update**), and installs the updated `.asi` in place with optional `.old` backups (`TekkenCustomTitle_vX.Y.Z.asi.old` and `TekkenCustomTitle_vX.Y.Z.ini.old`) to apply on next game launch.

## Default Controls

* **Toggle Mod On/Off:** `F5`

* **Open/Close Settings Menu:** `L-Ctrl + F5`

*(Both shortcuts can be configured during the first-time setup prompt or rebound anytime inside the **Shortcuts** section of the overlay menu.)*

## Installation

1. Download `Ultimate-ASI-Loader-NoPDB_x64.zip` from the [Ultimate ASI Loader Releases](https://github.com/ThirteenAG/Ultimate-ASI-Loader/releases) page, extract `dinput8.dll`, and place it into your Tekken 8 Win64 binaries folder (where `Polaris-Win64-Shipping.exe` is located):

   ```
   <SteamLibrary>\steamapps\common\TEKKEN 8\Polaris\Binaries\Win64
   ```

   *(If `dinput8.dll` is already used by another mod, it can be renamed to `version.dll`, `winmm.dll`, `dsound.dll`, `dxgi.dll`, `d3d12.dll`, or `xinput1_4.dll`.)*

2. Download the latest `TekkenCustomTitle.asi` from the **Releases** page and place it in the same `Win64` folder (or a `scripts` / `plugins` subfolder supported by Ultimate ASI Loader).

3. Launch **Tekken 8**. On first launch, follow the shortcut setup prompt and press your configured menu shortcut (default `L-Ctrl + F5`) to set up your presets and enable the mod.

## Notes

* **Client-Side Only:** Custom titles are visual modifications visible only on your screen.

* **Default Startup State:** The mod starts disabled when the game launches until toggled on (`F5`) or set to start automatically via **Enable Mod on Launch** in the menu.

* **Update Checker Network Requests:** When **Check for Updates on Launch** is enabled (default), Tekken 8 Custom Player Title makes a single HTTPS GET request via Windows WinHTTP to `api.github.com` on startup to check for newer releases. You can disable automatic checks anytime under **Updates** in the overlay menu.

## Uninstallation

1. Delete `TekkenCustomTitle.asi` and the auto-generated `TekkenCustomTitle.ini` from your `Win64` (or `scripts` / `plugins`) folder.

2. Only remove `dinput8.dll` (or your renamed ASI loader DLL) if you do not have any other ASI mods installed.

## Building from Source

### Prerequisites

* [**Visual Studio 2022 or newer**](https://visualstudio.microsoft.com/downloads/) with the **Desktop development with C++** workload (`v143` toolset, Windows 10/11 SDK, **C++20** or newer — includes standard Windows SDK import libraries such as `d3d12.lib`, `dxgi.lib`, and `winhttp.lib`, which are linked automatically via `#pragma comment(lib, ...)`)

* [**Dumper-7**](https://github.com/Encryqed/Dumper-7) (to generate your own `CppSDK` headers for Tekken 8)

### Required Third-Party Dependencies

Place the following libraries in your project's include/library paths:

1. [**MinHook**](https://github.com/TsudaKageyu/minhook) — API hooking (`MinHook.h` + compiled `.lib`)

2. [**kiero**](https://github.com/Rebzzel/kiero) — DirectX 12 swapchain/command queue hooking (`kiero.h`, `kiero.cpp` with `KIERO_INCLUDE_D3D12` enabled)

3. [**Dear ImGui**](https://github.com/ocornut/imgui) — Overlay UI (`imgui.h`, `imgui*.cpp`, `backends/imgui_impl_win32.*`, `backends/imgui_impl_dx12.*`)

4. **Tekken 8 `CppSDK`** — Generate via Dumper-7 and place at `CppSDK/SDK/` (`Engine_classes.hpp`, `UMG_classes.hpp`, `Basic.cpp`, and `CoreUObject_functions.cpp` if required by your Dumper-7 build)

### Build Steps

1. Create a new **Dynamic-Link Library (DLL)** project in **Visual Studio 2022 or newer** and add `dllmain.cpp` along with the required dependency source files (`kiero.cpp`, ImGui `.cpp` files, and `CppSDK/SDK/Basic.cpp`).

2. Add the include and library paths for `MinHook`, `kiero`, `Dear ImGui` (including its `backends/` folder so `imgui_impl_win32.h` and `imgui_impl_dx12.h` resolve directly), and `CppSDK` in **Project Properties -> C/C++ -> General -> Additional Include Directories** and **Linker -> General -> Additional Library Directories**.

3. Under **C/C++ -> Language**, set **C++ Language Standard** to **ISO C++20 Standard (`/std:c++20`)** (or newer).

4. Set the build configuration to **Release** and platform to **x64**.

5. Under **Configuration Properties -> General**, verify **Configuration Type** is **Dynamic Library (.dll)** and set **Target Extension** to `.asi`.

6. Press `Ctrl + Shift + B` to build `TekkenCustomTitle.asi`.

## Other Tekken 8 ASI Mods

* [**Tekken 8 HUD Disabler (ASI)**](https://github.com/corkgp/TK8-HudDisabler-ASI) — Hide or toggle individual Battle HUD, Replay, Loading Screen, Character Select, and Post-Match UI elements and announcer lines.
* [**Tekken 8 Tranquility (ASI)**](https://github.com/corkgp/TK8-Tranquility-ASI) — Hide player names, ranks, title plates, Tekken Prowess, win streaks, and post-match rank UI.
* [**Tekken 8 Welcome Announcer (ASI)**](https://github.com/corkgp/TK8-WelcomeAnnouncer-ASI) — Restores and plays the unused "Welcome to the King of Iron Fist Tournament" announcer voicelines on the Character Select screen.

## Credits

* [**Koenji**](https://tekkenmods.com/mod/4021) — Original *ExtraSettings* UE4SS mod (custom player title feature)

* [**corkgp**](https://corkgp.carrd.co/) — Standalone C++ ASI port, preset system, and ImGui menu *(built with AI assistance and tested in-game)*

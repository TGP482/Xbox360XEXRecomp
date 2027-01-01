# Game Title - XEX Recomp

An unofficial native PC port of the Xbox 360 version of Game Title, with extended graphics options and other enhancements.

This port was created using the [Xbox 360 XEX Recomp](https://github.com/TGP482/Xbox360XEX-Recomp) tool.

> [!NOTE]
> This project does not include any game assets. You must provide the files from your own legally acquired copy of the game to install or build.

## Installation

- Put your game files, optional Title Update and DLC packages in the `assets` folder. This can be an ISO, the extracted data files, or an Xbox Live Arcade package.
- Run `Game.exe`. The first start compiles the game's code for your PC, this only happens once.
- Recomp settings can be adjusted through the Settings overlay, which is opened with F10, or Back and Start together on a controller.

## Features

### Display
- **Monitor** - Picks the monitor the game shows on, for Fullscreen and Borderless (and where Windowed opens). Lists every connected monitor by its Windows number and desktop resolution.
- **Display Mode** - Switch between Fullscreen, Borderless and Windowed.
- **Resolution** - Lists every mode your monitor reports and defaults to your desktop resolution, replacing the original 1280x720 resolution.
- **Render Resolution** - Renders the game at 20% to 200% of the output resolution, allowing supersampling or downscaling independent of the window size.
- **V-Sync** - Reduces screen tearing.
- **HDR Output** - Enables HDR10 output on displays with Windows HDR turned on, detected automatically. Highlights extend up to the display's peak brightness.
- **Max Frame Rate** - Caps the frame rate to your monitor's refresh rate or a custom value, or removes the cap entirely.
- **FPS Counter** - Displays the frame rate on screen.
- **Colour Blind Mode** - Adjusts the colours for Protanopia, Deuteranopia or Tritanopia.

### Graphics
- **Renderer** - Choose between DirectX 12, DirectX 11 and Vulkan, which can be switched while the game is running.
- **Multisample Antialiasing (MSAA)** - Enables 2x, 4x or 8x MSAA to smooth jagged edges while preserving a sharp image.
- **Anisotropic Filtering** - Forces the selected anisotropic filtering level on all textures.

### Textures
- **Texture Replacement** - Replaces the game's textures with the `.dds` or `.png` images in the `textures\replacement` folder beside the exe.
- **Texture Dumping** - Saves every texture the game uses into the `textures\dumps` folder beside the exe as you play.
- **Dump Format** - Choose between PNG or DDS, which keeps the original compression and mipmaps.

### Input
- **Mouse and Keyboard** - Basic keyboard and mouse support with rebindable controls.
- **Controller** - Supports Xbox, PlayStation and Switch controllers through SDL3, with hot plugging and rumble.
- **Input Devices** - Picks which devices each player uses, from the keyboard and mouse and the connected controllers.

### General
- **Pause On Focus Loss** - Pauses the game and its sound while the window is in the background or minimized.
- **Language** - Choose between Automatic, which follows the Windows display language, and the languages the game ships with.
- **Dashboard** - Lets you create and switch between profiles, connect to other players and view your achievements.
- **Achievements** - Saves the achievements you unlock on your PC, with a notification when you unlock one.
- **Audio Output** - Choose between Automatic, which follows the speakers set up in Windows, Mono, 2.0 Stereo and 5.1 Surround.

### Miscellaneous
- **Boot Splash** - Place a `splash.png` (or `.bmp`) beside the exe to display a splash screen at launch.

## Playing Online

<!-- Remove this section if the game has no multiplayer -->
Xbox LIVE and System Link can be played online with the players you connect to on the Dashboard. No third-party programs are needed.
- Press F10 by default to open the Settings overlay.
- On the **Dashboard** page, enter the same **Password** as the other players, and another player's IP address in **Friend's IP**.
- Select **Connect**, then join a match from the Xbox LIVE or System Link menus.

### If You Can't Connect
Make sure both players entered each other's IP address. If that isn't enough, one of you must port forward the following port on your router:

| Protocol | Port  |
|----------|-------|
| UDP      | 30740 |

> [!TIP]
> If you're unable to port forward, such as when your connection is behind CGNAT, or would like to keep your IP address private, you can use a virtual LAN service such as [Radmin VPN](https://www.radmin-vpn.com), [ZeroTier](https://www.zerotier.com) or [Hamachi](https://vpn.net) to play together instead. Join the same network before you select **Connect**, and the **Password** is all you need to enter.

## System Requirements

### Minimum
- **OS**
  - Windows 10 64-bit
- **CPU** with support for SSE4.2 and POPCNT
  - Intel Nehalem (Intel Core 1st Generation)
  - AMD Bulldozer (AMD FX series)
- **GPU** with support for Direct3D 11, Direct3D 12 or Vulkan 1.3
  - NVIDIA GeForce GT 630 (Kepler)
  - AMD Radeon HD 7750
  - Intel HD Graphics 510 (Skylake)

## Building

### 1. Clone the Repository
Clone this repository using [Git](https://git-scm.com/).

### 2. Add the Required Game Files
Place your extracted game data files in the `assets` folder. `default.xex` must be there, with the game's folders beside it. An Xbox Live Arcade package doesn't have to be extracted.

> [!NOTE]
> Building does not support the ISO format, so the files must be extracted. ISOs only work for playing.

### 3. Install Dependencies
Install Visual Studio 2022 with **Desktop development with C++**, **C++ Clang tools for Windows** and **C++ CMake tools for Windows** (`build.bat` offers to add the last two).

### 4. Build the Project
Run `build.bat`. The first build recompiles the game and takes a while. The exe is written to `out\build\release`.

## Credits

- [Xbox 360 XEX Recomp](https://github.com/TGP482/Xbox360XEX-Recomp), the recompiler and runtime this is built on.
- [toml++](https://github.com/marzer/tomlplusplus) for the configs, [Dear ImGui](https://github.com/ocornut/imgui) for the settings overlay, [SDL](https://github.com/libsdl-org/SDL) for controllers and [FFmpeg](https://ffmpeg.org)'s libavcodec for decoding XMA.

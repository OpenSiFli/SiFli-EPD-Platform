# SiFli-EPD-Platform

[中文](README.md) | [English](README_EN.md)

SiFli-EPD-Platform is an application platform for SiFli SF32LB57 E-Paper devices, built on SiFli SDK, RT-Thread, and LVGL 9. The platform provides a launcher, system settings, file manager, networking, audio, input method, and power management, while extensible dynamic applications deliver e-book reading, weather, AI chat, notes, and more.

The platform supplies shared device capabilities, while each dynamic application implements its own pages, content, and business logic. Applications are packaged as `.sap` bundles that can be installed onto internal storage or a TF card, or preinstalled into the internal filesystem image during firmware builds.

## Documentation

Online docs: [SiFli EPD Platform Documentation](https://docs.sifli.com/projects/epd-platform/).

Repository documentation covers the [Quick Start](docs/content/getting-started/quick-start.md), [User Guide](docs/content/user/user-guide.md), [System Architecture](docs/content/architecture/architecture.md), [Building & Deployment](docs/content/build/building.md), and [First Application](docs/content/development/first-application.md). Interfaces and data formats for compute components remain in each component's README and are included when the docs site is built.

## Platform Features

| Category | Features |
| --- | --- |
| Home & UI | App launcher, status bar, notification center, control center, touch and hardware side-key navigation, Chinese/English UI, and UI scaling. |
| E-Paper Display | Partial and full refresh scheduling, dual-tone (cool/warm) frontlight, wallpapers, lock screen, and sleep/shutdown wallpaper rendering. |
| Input & Fonts | Global Chinese/English IME with Pinyin candidates, numeric/symbol input, and voice input; system UI uses MiSans while reading uses a unified static TrueType font with custom font import. |
| Files & Storage | Internal LittleFS and TF card FAT filesystems, file browsing, app installation/uninstallation, TF card hot-plug handling, and USB TF card reader mode. |
| Wireless | WLAN scan & connect, AP hotspot, Bluetooth device management, Bluetooth audio, and Bluetooth PAN tethering. Default networking prefers available WLAN, falling back to an active PAN connection. |
| Web Portal | Bilingual (Chinese/English) device web portal for managing TF card files, viewing device info, adjusting settings, installing `.sap` apps and reading fonts, backing up/restoring home layouts, and configuring AI, speech, and weather services. |
| AI & Speech | Multiple AI provider profiles, model selection, per-app access grants, streaming responses; speech-to-text (STT / ASR), text-to-speech (TTS), audio recording, and file transcription APIs. |
| Time & Reminders | Automatic network time sync, manual date/time, time zone, 12/24-hour clock, and a persistent reminder service used by the Calendar app. |
| Power Management | Auto-lock, system deep sleep, button wake, shutdown, battery monitoring, and coordinated sleep/resume for network, touch, and audio services. |

AI, online speech, and weather features require credentials or API keys from their respective service providers. AI and speech settings are managed as platform services in the Web Portal, while weather service configuration is managed by the Weather app.

## Dynamic Applications

| App | App ID | Highlights |
| --- | --- | --- |
| Books | `books` | Browse and read TXT, Markdown, EPUB, and MOBI; table of contents, reading progress, typography settings, TTS read-aloud, and AI reading companion with background layout, nearby-page pre-rendering, and caching. |
| Weather | `weather` | Configure cities and weather service credentials, view current conditions, forecasts, and air quality, and persist fetched weather data. |
| AI Chat | `ai_demo` | Model selection, streaming chat, conversation history, web search toggle, voice input, and read-aloud; available capabilities depend on the configured provider. |
| Calendar | `calendr` | Year, month, week, and day views; events, birthdays, anniversaries, countdowns, recurring entries, reminders, backup, and ICS import/export. |
| Gallery | `gallery` | Browse PNG, JPG, and JPEG images. |
| Music | `music` | Browse and play MP3, WAV, and FLAC; manage queues, favorites, playback progress, and M3U8 playlists. |
| Notes | `notes` | Notebooks, rich text editing, checklists, images, voice recordings, transcription, AI organization, search, trash, and import/export. |
| App Store | `store` | Browse online app catalog, search, resumable downloads, and silent install/update of dynamic apps. |

Standalone example templates [managed_app](docs/examples/managed_app) (`memdemo`) and [ai_summary](docs/examples/ai_summary) (`aisum`) demonstrate managed async operations, cold-state checkpoints, and hosted AI/speech services.

Note content and attachments are stored under `/Notes` on the TF card, while calendar entries live in internal storage. Each app determines its install location and data storage layout; see [Notes](modules/notes/README.md) and [Calendar](modules/calendr/README.md) for details.

## Hardware & Software Foundation

The currently supported build target is `sf32lb57-epd-gyd7n6_hcpu`.

| Component | Configuration |
| --- | --- |
| SoC | SF32LB57GYD7N6. |
| Display | E0470A03 E-Paper panel, 684 × 1216 UI resolution, with matching waveform data. |
| Input | FT5446 capacitive touch controller and hardware side buttons. |
| Memory & Storage | NOR Flash, PSRAM, and TF card slot. |
| Connectivity | Wi-Fi (AIC8800D40-N driver), Bluetooth, and USB TF card reader. |
| Audio | Speaker, PDM microphone, and Bluetooth audio output. |
| Software Stack | SiFli SDK 2.5.x, RT-Thread, LVGL 9, lwIP, LittleFS, and CherryUSB. |

Board configuration resides in `boards/`, E-Paper rendering adaptation and waveforms reside in `src/boards/`, and timing/waveform scheduling resides in the SDK's E0470A03 driver directory. Pinouts, panel power rails, and flash partitions match this board; other hardware targets require corresponding board adaptation.

The SDK is included as a Git submodule at `SiFli-SDK/`, tracking the [EPD branch of jingxbw-work/SiFli-SDK](https://github.com/jingxbw-work/SiFli-SDK/tree/EPD). Based on official `release/v2.5`, it integrates the D40-N driver along with font and software audio-mixing fixes used by the platform. The remote and branch are recorded in [.gitmodules](.gitmodules); builds pin the exact SDK commit referenced by the main repository, verified by the build preparation script.

The font fixes preserve the SDK's public TinyTTF API and TTF/CFF support. The platform reading component applies its own bounds on font format, glyph complexity, and memory budget; see the [Reader Font component](components/compute_reader_font/README.md).

The audio mixing fixes take effect only when `SOFTWARE_TX_MIX_ENABLE` is enabled. The board configuration enables software mixing so touch tones can be mixed during music playback with independent per-channel volume and mute controls.

## Directory Structure

```text
.
├── assets/                     # Platform icons, notification tones, and Web Portal assets
├── boards/                     # Board definitions and peripheral adaptations
├── components/                 # TF card, wireless, and compute components
├── font/                       # Font assets and license
├── modules/                    # Dynamic applications
│   ├── books/                  # Bookshelf and e-book format parsers
│   ├── notes/                  # Notes
│   ├── calendr/                # Calendar
│   └── common/                 # Shared reader, image, HTTP, and input modules
├── project/                    # Main firmware build, configuration, and partition table
│   └── acpu/                   # Companion ACPU compute firmware
├── SiFli-SDK/                  # SDK Git submodule
├── src/
│   ├── boards/                 # E-Paper driver, panel power, and waveforms
│   ├── platform/               # Platform APIs (AI, speech, image, compute, etc.)
│   ├── services/               # Background services (network, storage, audio, reader, portal)
│   ├── thirdparty/             # Third-party libraries used by the platform
│   └── ui/                     # System UI, widgets, and dynamic app runtime
└── tools/                      # Build prep, asset generation, app packaging, and image tools
```

The HCPU runs the UI and platform services, delegating supported compute workloads to the ACPU through a unified component interface. The component manifest lives in [project/compute-components.json](project/compute-components.json), and each component's `compute.json` describes its build and execution capabilities.

Dynamic apps call shared platform capabilities through exported symbols. App entry points, page widgets, and lifecycle APIs live in [src/ui/platform](src/ui/platform), while AI, speech, recording, image, and date APIs live in [src/platform](src/platform). Build tooling verifies that every symbol imported by an app is exported by the companion firmware.

### Reading Data Pipeline

The Books app invokes ACPU compute workloads through the platform's component compute API. HCPU handles storage I/O and UI interaction while ACPU performs heavy reading computation:

| Stage | Execution Core |
| --- | --- |
| Reading book, font, and image files; persisting reading position and caches | HCPU background services handle storage access and stream data on demand for compute jobs. |
| Document decompression & parsing (v6), image & SVG decoding (v1), font metrics & glyph rasterization (v3), pagination layout (v6), and index metadata verification (v1) | ACPU compute components. |
| Page pixel compositing (`epd/reader-render` v4 with `-O2` L8/A8 blending hot paths), touch & menu interaction, L8 direct bypass write, and E-Paper refresh driver | HCPU local compositor, UI, and display service. |

The active reading position is prepared with highest priority while nearby pages are laid out in the background, reusing chapter, layout, and glyph caches. EPUB supports independent target-chapter processing and TXT restores by source file offset; all tasks share compute scheduling and memory budgets.

See [Document Converter](modules/books/compute/README.md), [Reader Font](components/compute_reader_font/README.md), and [Page Compositor](components/compute_reader_render/README.md) for implementation details. ACPU algorithms are built with the platform firmware and invoked by dynamic apps through the platform API.

## Building

### Environment Setup

Asset conversion and filesystem image utilities currently use Windows executables. Run the following commands in Windows PowerShell with Git and `uv` installed. All build and flashing commands run from the repository root.

Clone the repository:

```powershell
git clone https://github.com/OpenSiFli/SiFli-EPD-Platform.git
Set-Location SiFli-EPD-Platform
```

First-time SDK and toolchain installation:

```powershell
git submodule update --init --recursive
.\SiFli-SDK\install.ps1
```

In every new terminal session, activate the SDK environment and set the board search path:

```powershell
. .\SiFli-SDK\export.ps1
$env:SIFLI_SDK_BOARD_SEARCH_PATH = (Resolve-Path .\boards).Path
```

Before the first build (or after dependency updates), install platform build dependencies and prepare the local TF card component:

```powershell
python .\tools\prepare_build.py
```

This script verifies that the `SiFli-SDK` submodule matches the commit pinned by the main repository, installs font packaging dependencies via `uv` (`tools/requirements-font.txt`), and packages/installs local `components/sdcard` into the active build environment.

When updating an existing checkout, sync the pinned SDK commit:

```powershell
git pull --ff-only
git submodule update --init --recursive
```

After an SDK update, re-activate the environment in a fresh terminal, re-run `tools/prepare_build.py`, and rebuild the firmware and apps.

### Building Platform Firmware

```powershell
python -m SCons -C project --board=sf32lb57-epd-gyd7n6_hcpu -j8
```

Primary build artifacts are generated under `project/build_sf32lb57-epd-gyd7n6_hcpu/`:

| Artifact | Purpose |
| --- | --- |
| `main.elf`, `main.bin/` | HCPU main firmware and partition binaries. |
| `acpu/acpu.bin` | Companion ACPU compute firmware. |
| `bootloader/bootloader.bin`, `ftab/ftab.bin` | Bootloader and flash table. |
| `fs_root.bin` | Internal LittleFS filesystem image. |
| `app-profile.json` | Companion firmware metadata required to build dynamic apps. |
| `app-packages/*.sap` | Built dynamic application packages. |
| `uart_download.bat`, `download.bat` | Serial UART and J-Link flashing scripts. |

The panel waveform file is `src/boards/epd_e0470a03_57x/waveform/epd_waveform.bin` and is included in the download manifest. Flash partitions are defined in `project/sf32lb57-epd-gyd7n6_hcpu/ptab.json`.

### Running Regression Tests

On Windows with Python, Visual Studio 2022 C++ build tools, CMake, and the SDK submodule initialized, you can run host regression tests. Pull requests run the `quick` group covering Wi-Fi, settings persistence, reader page cache, reading position save, and font cache (native LVGL/TinyTTF and remote reader font paths). Pushes to `main`, scheduled runs, and manual CI runs execute the `full` group, adding gallery, touch injection, refresh scheduling, and panel driver coverage. Logs and timing for each suite are saved to `outputs/host-tests/`.

```powershell
python tests/run.py quick
python tests/run.py full
python tests/run.py --suite font-cache
```

Four firmware build variants are supported (see [Build Configuration & Partition Table](docs/content/build/build-configuration.md)): default `release` (runtime idle uses `LIGHT` sleep, trims most platform MSH debug commands), `DEBUG_CONSOLE=1` (`release-console`, keeps `LIGHT` sleep while enabling platform debug commands), `TEST_DEBUG=1` (`debug`, runtime idle uses `IDLE` to keep UART RX active for serial regression commands), and `RELEASE_SLIM=1` (`release-slim`, trims FinSH, asserts, and LVGL logs). System sleep uniformly uses `DEEP` sleep. Variants share the default build directory; archive artifacts before switching variants, or use `tools/build_release.py` to package release archives and the companion `epd-app-sdk`.

```powershell
python -m SCons -C project --board=sf32lb57-epd-gyd7n6_hcpu TEST_DEBUG=1 -j8
python -m pip install pyserial
python tests/hardware/run.py --port COM4
python tests/hardware/run.py --port COM13
```

Both V1.1 boards run the same hardware test suite. Flash debug firmware, install Books and Gallery, and enter the unlocked home screen before testing. On test rigs where COM port numbers shift, inspect USB serial numbers/locations with `python -m serial.tools.list_ports -v` and target boards using `--usb-serial` or `--usb-location`. On-device logs are saved under `outputs/hardware-tests/`.

### Building Dynamic Applications

Build selected apps alongside the platform firmware:

```powershell
python -m SCons -C project --board=sf32lb57-epd-gyd7n6_hcpu APPS=books,weather,ai_demo,calendr,gallery,music,notes,store -j8
```

Or build apps standalone against an existing firmware build:

```powershell
python -m SCons -C modules APPS=books,notes -j8
```

`APPS` takes a comma-separated list of app IDs. Standalone builds read `main.elf`, config headers, and `app-profile.json` from the default firmware output directory above; pass `FIRMWARE=<path>` to point to a different build directory.

### Building Preinstalled Firmware

Bundle Books, Weather, AI Chat, Calendar, Gallery, Music, Notes, and App Store into the internal filesystem image:

```powershell
python -m SCons -C project --board=sf32lb57-epd-gyd7n6_hcpu APPS=books,weather,ai_demo,calendr,gallery,music,notes,store PREINSTALL=books,weather,ai_demo,calendr,gallery,music,notes,store STORAGE_IMAGE=1 -j8
```

| Parameter | Description |
| --- | --- |
| `APPS` | Apps to package as `.sap` bundles. |
| `PREINSTALL` | Apps to build and embed into `fs_root.bin`. |
| `STORAGE_IMAGE=1` | Includes `fs_root.bin` in the generated flashing manifest. |

**Flashing `fs_root.bin` overwrites the entire internal filesystem, including existing accounts, settings, installed apps, and internal app data; TF card contents are unaffected.** For routine firmware updates, rebuild without `STORAGE_IMAGE=1` so the download manifest preserves the device's internal filesystem.

## Flashing & Installation

### Flashing Firmware

Connect the device via USB, close any program holding the serial port, and disable USB TF card reader mode on the device. In an activated SDK terminal, run:

```powershell
& .\project\build_sf32lb57-epd-gyd7n6_hcpu\uart_download.bat
```

Enter the COM port number when prompted (e.g., enter `18` for `COM18`). For J-Link flashing, run `download.bat` in the same directory. The download scripts reference relative image paths and addresses for that build; keep the build directory structure intact when flashing directly from build outputs.

### Installing Dynamic Applications

**Method A: One-command push via Web Portal with `epd_dev.py` (Recommended)**

External developers can use the standalone `epd-app-sdk-<board>.zip` matching their firmware (without cloning the full firmware repository) or in-tree tools to initialize, build, and push apps:

```powershell
python tools/epd_dev.py init myapp --template managed --dir "C:/work/myapp"
python tools/epd_dev.py build --dir "C:/work/myapp" --compile-commands
python tools/epd_dev.py push "C:/work/myapp/output/myapp.sap" --host 192.168.169.1 --volume sd --user admin
```

**Method B: Offline installation via USB TF Card Reader**

1. On the device, enable **Settings → Wireless & Connections → USB → USB TF Card Reader**.
2. Copy the desired `.sap` packages from `app-packages/` onto the mounted TF card drive on your computer.
3. Safely eject the drive and disable USB TF Card Reader on the device.
4. Navigate to **Settings → Applications → Install App**, select the `.sap` file, choose the target storage location, and confirm installation.

While USB TF Card Reader mode is active, the device pauses local access to files and apps on the TF card and resumes access once disabled. Before stopping an existing app during upgrades, the installer runs a Stage B streaming ELF32 symbol pre-check to verify target board and exported symbol compatibility.

## Extending Applications

A dynamic application typically consists of:

| File | Contents |
| --- | --- |
| `app.json` | App ID, name, version, background capabilities, and file associations. |
| `SConstruct`, `SConscript`, `rtconfig.py` | Application build scripts. |
| `exports.map` | Module exported symbol definitions. |
| `i18n/strings.json` | Localized UI strings. |
| `assets/`, `res/` | Icons and other assets. |
| C source & header files | Pages, data models, and business logic. |

Start with [managed_app](docs/examples/managed_app) to learn the application structure, then refer to similar built-in apps for integrating platform services. Keep the directory name aligned with the ID in `app.json` (1–7 lowercase letters, digits, or underscores) and build with `APPS=<app_id>`.

`.sap` packages are generated by `tools/native_apps.py` and `tools/package_app.py`, bundling binaries, resources, manifest metadata, and integrity data. Application logic belongs under `modules/<app_id>/`, while reusable capabilities are exposed through platform public APIs.

## License

[Apache License 2.0](LICENSE)

The SDK, fonts, icons, and third-party components retain their respective licenses as documented alongside their sources or assets; see [font/MiSans-License.pdf](font/MiSans-License.pdf) for the MiSans font license.

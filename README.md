# Nextube-Remaster Open-Source Firmware

[![Build](https://github.com/MrToast99/Nextube-Remaster/actions/workflows/build.yml/badge.svg)](https://github.com/MrToast99/Nextube-Remaster/actions/workflows/build.yml) ![GitHub Downloads (all assets, latest release)](https://img.shields.io/github/downloads/MrToast99/Nextube-Remaster/latest/total)
 ![GitHub Downloads (all assets, all releases)](https://img.shields.io/github/downloads/MrToast99/Nextube-Remaster/total?label=downloads%40total)



**Unofficial** open-source replacement firmware for the [Rotrics Nextube](https://www.rotrics.com/) split-flap–style digital clock, reverse-engineered from a full flash dump of the original ESP32 firmware.

Like the work? Help keep me Caffeinated! <br>
[!["Buy Me A Coffee"](https://www.buymeacoffee.com/assets/img/custom_images/orange_img.png)](https://www.buymeacoffee.com/mrtoast99)

---

## Contents

- [What is this?](#what-is-this)
- [Features](#features)
- [Building (optional, for forks and contributors)](#building-optional-for-forks-and-contributors)
  - [Prerequisites](#prerequisites)
  - [Local Build](#local-build)
  - [Versioning](#versioning)
  - [CI Build](#ci-build)
- [Flashing](#flashing)
  - [Option A — Browser / ESPConnect](#option-a--browser-based-no-tools-required)
  - [Option B — esptool full flash](#option-b--first-time--full-flash-esptool-cli)
  - [Option C — Individual partitions](#option-c--individual-partitions-esptool-cli)
  - [Over-the-Air (OTA)](#over-the-air-ota)
    - [Online Updater (one click)](#online-updater-recommended--one-click-no-downloads)
    - [Automatic Update Checks](#automatic-update-checks)
    - [Returning to factory firmware](#returning-to-the-original-factory-firmware)
- [Web Management UI](#web-management-ui)
  - [Setup (WiFi Provisioning and First Setup)](#setup-wifi-provisioning-and-first-connection)
  - [Web UI Language](#web-ui-language)
  - [Static IP & Network Diagnostics](#static-ip--network-diagnostics)
  - [Advanced LCD Tuning (LCD Calibration)](#advanced-lcd-tuning-lcd-calibration)
    - [Calibration walkthrough](#calibration-walkthrough)
    - [Calibration Test Screen](#calibration-test-screen)
  - [Admin Authentication (optional)](#admin-authentication-optional)
- [Modes](#modes)
  - [Mode Rotation](#mode-rotation)
  - [Theme Rotation](#theme-rotation)
  - [Touch Buttons](#touch-buttons)
- [Weather](#weather)
  - [City format](#city-format)
  - [Live city verification](#live-city-verification)
  - [External weather (push your own data)](#external-weather-push-your-own-data)
- [Pushed images on tube 5/6](#pushed-images-on-tube-56-24h-custom)
- [Air Quality panel](#air-quality-panel)
- [Station panel](#station-panel)
- [Energy panel](#energy-panel)
- [Sending data from Home Assistant (blueprints)](#sending-data-from-home-assistant-blueprints)
- [NTP & Clock Accuracy](#ntp--clock-accuracy)
  - [How synchronisation works](#how-synchronisation-works)
  - [Time discipline modes](#time-discipline-modes)
  - [NTP sync log](#ntp-sync-log)
- [Social Media Counters](#social-media-counters)
  - [Optional API Keys](#optional-api-keys)
  - [Local Relay (`social_relay.py`)](#local-relay-social_relaypy)
- [Home Assistant MQTT](#home-assistant-mqtt)
  - [What gets exposed](#what-gets-exposed)
  - [Setup](#setup)
  - [MQTT topics](#mqtt-topics)
  - [Notes](#notes)
  - [Ticker](#ticker)
- [Follow Sun/Moon LED Mode](#follow-sunmoon-led-mode)
- [WLED Sync](#wled-sync)
  - [Setup (Nextube side)](#setup-nextube-side)
  - [Setup (WLED side)](#setup-wled-side)
  - [Notes](#notes-2)
- [Themes](#themes)
  - [Built-in Themes](#built-in-themes)
  - [WeatherLive theme](#weatherlive-theme)
  - [DotMatrix theme](#dotmatrix-theme)
  - [Segments theme](#segments-theme)
  - [Custom Face](#custom-face)
  - [Adding a Custom Theme](#adding-a-custom-theme)
  - [Image Converter Helper](#image-converter-helper)
- [Custom TTF Fonts](#custom-ttf-fonts)
  - [How it works](#how-it-works)
  - [Shadow](#shadow)
  - [Uploading a font](#uploading-a-font)
  - [Reducing font file size](#reducing-font-file-size-with-pyftsubset)
- [REST API](#rest-api)
- [Troubleshooting](#troubleshooting)
  - [The device isn't responding to web requests](#the-device-isnt-responding-to-web-requests)
- [Hardware](#hardware)
  - [Audio / DAC Notes](#audio--dac-notes)
  - [Microphone Notes](#microphone-notes)
  - [SHT30 Temperature / Humidity Sensor](#sht30-temperature--humidity-sensor)
  - [Replacement LCD Panels](#replacement-lcd-panels)
  - [Flash Layout](#flash-layout-16mb)
- [Project Structure](#project-structure)
- [License](#license)
- [Community](#community)
- [Acknowledgements](#acknowledgements)

---

## What is this?

The Nextube is a desktop clock with six small IPS LCD displays that simulate a split-flap/Nixie-tube aesthetic. The original firmware relies on Rotrics' cloud servers and a mobile app, both of which are increasingly unreliable. This project replaces it with fully self-contained firmware featuring a built-in web management UI — no apps, no cloud, no accounts.

## Features

| Feature | Status |
|---|---|
| 6× ST7735 LCD display driver | ✅ Working |
| WS2812 RGB LED accent lighting (static/breath/rainbow) | ✅ Working |
| Capacitive touch pads (3 buttons) | ✅ Working |
| PCF8563 RTC (battery-backed) | ✅ Working |
| WiFi AP+STA (WPA2-secured setup network with per-device PIN) | ✅ Working |
| NTP time sync | ✅ Working |
| PCF8563 RTC-disciplined clock (PCF slave mode — ~1 ms between NTP syncs, default) | ✅ Working |
| Built-in web management UI (SPA) | ✅ Working |
| REST API (backward-compatible + extensions) | ✅ Working |
| mDNS (`http://nextube-remaster.local`) | ✅ Working |
| OTA firmware updates via web UI | ✅ Working |
| OTA web UI / LittleFS updates via web UI | ✅ Working |
| One-click Online Updater | ✅ Working |
| Firmware + LittleFS version mismatch detection | ✅ Working |
| Weather display (temp, humidity, condition icon) | ✅ Working |
| wttr.in weather (free, no key) | ✅ Working |
| Open-Meteo weather (free, no key) | ✅ Working |
| OpenWeatherMap weather (free-tier API key) | ✅ Working |
| Met.no weather (free, no key, elevation-aware) | ✅ Working |
| External weather (push your own data via `POST /api/weather`) | ✅ Working |
| Air quality panel (US / European AQI, free keyless Open-Meteo) | ✅ Working |
| Live weather city verification in web UI | ✅ Working |
| YouTube subscriber counter (direct + relay) | ✅ Working |
| Bilibili follower counter (direct) | ✅ Working |
| Instagram follower counter (via local relay, recommended) | ✅ Working |
| TikTok follower counter (via local relay) | ✅ Working |
| Mastodon follower counter (direct API) | ✅ Working |
| Local social counter relay (`social_relay.py`) | ✅ Working |
| DAC audio playback (LTK8002D amp, WAV files) | ✅ Working |
| Clock themes (Nixie/Digital/Flip art) | ✅ Working |
| WeatherLive procedural theme (animated sky, sun/moon phase, stars, live weather) | ✅ Working |
| Pushed images on 24H Custom tube 5/6 (`POST /api/cx_image`) | ✅ Working |
| Album/slideshow mode (sliding window — each tube shows a different image) | ✅ Working |
| Date mode (date display, DD/MM/YY) | ✅ Working |
| Spectrum mode (microphone audio visualiser — 24 Goertzel bands, 4 per tube → LED + LCD) | ✅ Working |
| Per-mode enable/disable toggles | ✅ Working |
| Auto mode rotation with configurable interval | ✅ Working |
| Auto theme rotation with configurable interval and per-theme selection | ✅ Working |
| LittleFS file browser with upload/delete/mkdir/rename | ✅ Working |
| Automatic firmware update check (compares against latest GitHub release) | ✅ Working |
| Home Assistant MQTT integration (sensor + mode + display + brightness) | ✅ Working |
| WLED Sync — receive UDP Notifier broadcasts; accent LEDs follow WLED color | ✅ Working |
| Weather Panel 3 — animated sunrise/sunset (20 Hz rising/setting sun + mountains) | ✅ Working |
| Multilingual web UI — 12 languages (EN/DE/FR/ES/IT/PT/NL/SV/NO/DA/FI/PL) with per-browser preference | ✅ Working |
| Tube display localisation — day-of-week abbreviation in 12 languages on clock/date panels | ✅ Working |
| Replacement-panel calibration — per-tube gamma, VCOM, color balance, black level, shadow lift, with an on-device test screen | ✅ Working |
| Custom TrueType fonts for clock digits and panel text (stb_truetype, PSRAM-cached glyph renderer, configurable drop shadow) | ✅ Working |
| Follow Sun/Moon LED mode — accent LEDs track the sun by day, moon by night | ✅ Working |
| Static IP configuration (optional, DHCP remains default) | ✅ Working |
| Network Info panel — disconnect/reconnect log, signal strength, link details | ✅ Working |
| Debug logging controls — per-subsystem verbosity, no serial connection required | ✅ Working |

## Building (optional, for forks and contributors)

> [!TIP]
> **Most users don't need this section.** Building from source is only for forking the project or contributing code. To just run the firmware, download a pre-built binary from the [GitHub release](https://github.com/MrToast99/Nextube-Remaster/releases) assets and skip straight to [Flashing](#flashing).

### Prerequisites

- [ESP-IDF v5.5.x](https://docs.espressif.com/projects/esp-idf/en/v5.5/esp32/get-started/) installed
- Or just push to GitHub — the CI workflow builds automatically

### Local Build

```bash
# Activate ESP-IDF environment
source ~/esp/esp-idf/export.sh

# Build
idf.py build

# Flash via USB (adjust port)
idf.py -p /dev/ttyUSB0 flash monitor
```

### Versioning

Firmware and LittleFS/Web UI versions are tracked independently in `version.json`:

```json
{
  "firmware_version": "1.0.10",
  "fs_version":       "1.0.9",
  "name": "Nextube-Remaster",
  "description": "..."
}
```

| Key | Controls | When to bump |
|---|---|---|
| `firmware_version` | `nextube-fw-*-ota.bin` / `nextube-fw-*-full.bin` | Any change to `main/`, `components/`, `CMakeLists.txt`, etc. |
| `fs_version` | `nextube-littlefs-*.bin` | Any change to `data/` (web UI, theme images, audio) |

CMake reads `firmware_version` and injects it as `FW_VERSION_STR` into all components via `target_compile_definitions(PUBLIC)` in `components/config_mgr/CMakeLists.txt`. `fs_version` is written to `data/web/version.txt` and bundled into the LittleFS image — the web UI reads it at runtime to detect mismatches. Bumping only `fs_version` never triggers the mismatch banner. Bumping only `firmware_version` will show the banner until the matching `littlefs.bin` is flashed.

To release a new version, update `version.json` and tag the commit.

### CI Build

Every push to `main` triggers a GitHub Actions build. Tagged releases (`v*`) automatically create a GitHub Release with downloadable firmware binaries and generated release notes that identify which partitions changed (firmware-only OTA, LittleFS-only, or full re-flash) by comparing changed files against the previous tag.

## Flashing

### Option A — Browser-based (no tools required)

**[ESPConnect](https://thelastoutpostworkshop.github.io/ESPConnect/)** is the easiest way to flash — no Python, no drivers, no CLI. It runs entirely in the browser using the Web Serial API (Chrome / Edge only).

1. Open **https://thelastoutpostworkshop.github.io/ESPConnect/** in Chrome or Edge
2. Connect the Nextube via USB
3. Click **Connect** and select the device's COM port
4. Set baud rate to **460800**
5. Flash `nextube-fw-full.bin` at offset `0x0`
6. Once flashing is complete, click **Disconnect** in ESPConnect to release the serial port
7. **Unplug the USB cable, wait 3 seconds, then plug it back in** (or use the power switch if you have one)

> [!IMPORTANT]
> **Steps 6 and 7 are required.** The Nextube cannot start its WiFi setup network while ESPConnect is still connected to the serial port. After power-cycling you will see the display light up and the `Nextube-Setup` WiFi network will appear within about 10 seconds. If the network does not appear, unplug and replug the USB cable once more.

> **Note:** Web Serial requires Chrome or Edge. Firefox is not supported. Use USB-A to USB-C, C-C cables don't seem to work.

> **macOS:** this method works fine on macOS, but only in **Chrome** — Safari does not support Web Serial. You may need to install the [CP210x / CH34x USB-serial driver](https://www.silabs.com/developers/usb-to-uart-bridge-vcp-drivers) for the port to show up.

### Option B — First-time / Full Flash (esptool CLI)

Use the merged binary for a clean install — this writes all partitions in one shot:

```bash
esptool.py --chip esp32 --port /dev/ttyUSB0 --baud 921600 \
  write_flash 0x0 nextube-fw-full.bin
```

> **Windows:** replace `/dev/ttyUSB0` with your COM port (e.g. `COM3`).

After the flash tool resets the device, the firmware performs one automatic restart to ensure the WiFi hardware initialises cleanly — this is normal and takes about half a second.

### Option C — Individual Partitions (esptool CLI)

```bash
esptool.py --chip esp32 --port /dev/ttyUSB0 --baud 921600 \
  --flash_mode dio --flash_freq 40m --flash_size 16MB \
  write_flash \
  0x1000   bootloader.bin \
  0x8000   partition-table.bin \
  0x10000  nextube-fw-ota.bin \
  0x910000 littlefs.bin
```

### Over-the-Air (OTA)

#### Online Updater (recommended — one click, no downloads)

When the update check finds a newer GitHub release (see [Automatic Update Checks](#automatic-update-checks)), the toast includes an **Online Updater** button. Click it to install everything in one step — no manual downloads, no file picking. **The device pulls the release directly from GitHub itself:**

1. **Review** — a panel shows the release notes and confirms both assets (firmware + web UI) are present, then you click **Proceed**.
2. **Firmware** — the device downloads the new firmware from GitHub over HTTPS into memory, **verifies it by SHA-256** and checks the image's own structure, checksum and built-in hash, and only then erases the spare slot and flashes itself, with live download and flash progress. A damaged or cut-short file is refused with the reason and nothing is written. If memory is too fragmented to hold the image, the clock frees its picture and font caches and tries once more.
3. **Reboot** — into the new firmware.
4. **Web UI** — the device then pulls and applies the matching web UI on its own; the browser tracks progress and finishes with **✓ Update finished**, a list of which files actually changed, and a **Reload page** button.

The firmware download, the Web UI update, **Verify & Repair Stock Files** and the [Theme Manager](#downloadable-theme-packs)'s catalog check and installs all run on one shared network task (the same one that polls weather, subscribers and update checks), whose memory is set aside once at startup. Starting an update therefore never needs a free block of RAM, so it can't fail with "Task create failed" on a clock that has been running for days. Only one of these jobs runs at a time, they need the clock to be online, and the routine polling pauses until the job finishes.

**Automatic rollback:** a newly installed firmware is only kept once it has stayed up for 3 minutes, or once you restart the clock yourself from the web UI. If it crashes, hangs or is reset by the watchdog before that, or the power is cut in that window, the clock starts the previous firmware again and the web UI shows an **OTA rollback** banner naming the version that failed. (The web UI files are replaced separately, so after a rollback the web UI may briefly be newer than the firmware; run the Online Updater again once the cause is fixed.)

**Update probation:** for the first 24 hours of uptime after an update the clock also counts crashes. A crash or watchdog reset counts; a power cut, a brown-out or a restart you trigger does not. Two such resets less than an hour of uptime apart, or three in total during those 24 hours, make the clock go back to the previous firmware (which stays in the other flash slot until the next update) and show the same banner. After 24 hours of uptime without that, the update is final. Updates installed by flashing over USB are not put on probation.

**Automatic Firmware Update:** in the **System** tab, the **Automatic Firmware Update** card lets the clock install new releases by itself. Once a day, inside a 2-hour window that starts at the hour you choose (local time), it looks for a new release on GitHub and, if one is found, downloads and installs the firmware, then the matching web UI, and restarts. It only installs a release that includes both files with their SHA-256 hashes, and you can limit it to patch releases (same major.minor) or allow any stable release. **Check now** shows what the clock would do without installing anything. A version that was rolled back, or that failed twice, is skipped. After an automatic update, the web UI shows a banner (with a link to the release notes) the next time you open it, until you click OK. It is off by default, and a new firmware installed this way is on the same probation as any other update.


#### Manual Updating

The web UI groups three update paths into one **Firmware & Filesystem Update** card under the **System** tab, each its own expandable section in the order you'd normally reach for them (use these for sideloading a build, or when the device can't reach GitHub):

| Section | File | When to use |
|---|---|---|
| **Firmware Update (OTA)** | `nextube-fw-v{ver}-ota.bin` | New firmware, bug fixes |
| **Web UI Update** | `nextube-WebUI-v{ver}.zip` | New web interface — config-safe delta patch, no reboot |
| **LittleFS Recovery** | `nextube-littlefs-v{ver}.bin` | Reflash of just the on-device asset partition — only when release notes require it, or to recover a corrupted filesystem |

**Step by step — updating firmware:**

1. Download `nextube-fw-v{ver}-ota.bin` from the [GitHub release](https://github.com/MrToast99/Nextube-Remaster/releases) assets.
2. Open **System → Firmware & Filesystem Update**, expand **Firmware Update (OTA)**, choose the file, and click **Upload & Flash**.
3. A progress bar tracks the upload and flash; the tubes show a wait screen. When flashing completes the device **reboots itself** into the new firmware and the page reconnects automatically.

**Step by step — updating the web UI:**

1. Download `nextube-WebUI-v{ver}.zip` from the same release.
2. Open **System → Firmware & Filesystem Update**, expand **Web UI Update**, choose the ZIP, and click **Upload & Apply**.
3. Changed files are written in place. Your config, custom themes, album images, and audio clips are **never touched**, and **no reboot is needed** — reload the browser page and the new UI is live. A file that's already byte-identical on the device (same content, same checksum) is skipped rather than rewritten, so re-applying a patch — or one that ships mostly-unchanged assets like fonts or icons — doesn't cost a flash write for content that hasn't actually changed.

**Updating both (a normal release):** flash the firmware first, let the device reboot, then apply the Web UI ZIP. If you do firmware only, the version-mismatch banner (below) will remind you the web UI is stale.

**LittleFS Recovery** (`nextube-littlefs-v{ver}.bin` via **System → Firmware & Filesystem Update → LittleFS Recovery**) is the heavyweight alternative to the ZIP: it erases and rewrites the **entire** LittleFS asset partition (firmware is untouched). Your settings survive automatically (saved to NVS before the erase, restored on next boot), but custom themes, album images, and audio files are wiped — back those up first via **System → LittleFS Files**. Use it only when the release notes explicitly call for a full LittleFS reflash.

> **Do not** upload `nextube-fw-full.bin` via OTA — it is the merged USB-flash image, not a valid OTA app image.

> **Spectrum mode:** if the device is in Spectrum visualiser mode when an OTA starts, the firmware automatically switches to Clock mode and waits briefly for the microphone to release the I²S peripheral before proceeding — this is expected and takes less than a second.

> **Admin password:** if an admin password is set, uploads require a signed-in session; an expired session is caught before the upload starts and re-prompts for sign-in.

#### Version mismatch detection

After a firmware-only OTA, the web UI shows a warning banner if the LittleFS web UI version doesn't match the new firmware's expected version. Follow the prompt to apply the matching web UI — the `nextube-WebUI-v{ver}.zip` via **System → Firmware & Filesystem Update → Web UI Update** (recommended), or the full `nextube-littlefs-v{ver}.bin` via **System → Firmware & Filesystem Update → LittleFS Recovery**.

**Settings are preserved automatically (both paths):** the Web UI ZIP never touches `config.json` at all, and a full LittleFS Recovery flash saves your `config.json` to NVS (a separate flash partition that is never erased by a LittleFS update) before wiping the partition, then restores it on the next boot. Either way you do not need to re-enter your Wi-Fi credentials, theme, brightness, or any other settings.

**Custom files are preserved only by the ZIP path:** a full LittleFS Recovery flash erases any themes, album images, or audio files you have uploaded. Back them up using the LittleFS file browser (**System → LittleFS Files**) before a recovery flash; the Web UI ZIP leaves them untouched.

#### Missing stock-file detection

The version-mismatch banner above only catches a *version number* disagreement — it can't tell you that one specific built-in file (a sound, a font, an icon) is actually missing from the device while everything else reports the correct version. That gap is real: a device that skipped over an update where a particular file changed, or had one removed by hand through the LittleFS file browser, can end up on a "matching" version with a genuine hole in it.

The device checks every stock file it shipped with (themes excluded: those are the [Theme Manager](#downloadable-theme-packs)'s job, which installs, updates, repairs and re-downloads them) — once at boot (a few seconds in, and only while **Enable auto boot-up scan** under **System → Verify & Repair Stock Files** is on, which it is by default), and again in the background right after any Web UI Update, Online Updater pull, or Verify & Repair completes — and shows a **"Missing built-in files"** banner if anything expected is actually gone, naming one example and the total count. That check only looks at whether each file exists (a cheap check, safe to run automatically); it can't tell a *stale* file (present, but wrong content — e.g. left over from a version that predates a later change) from a healthy one. The scan itself is paced in small batches so it never freezes the display, and it always runs in the background — applying an update or running Verify & Repair finishes immediately, without waiting for this scan to catch up first.

Turning **Enable auto boot-up scan** off only skips that automatic run at boot; the manual **Verify & Repair** button and the exception picker below keep working anytime regardless.

**Deliberately removed a stock file to save space?** (Themes need no exception: the check ignores them.) Click **Manage exceptions** on the missing-files banner to pick exactly which of the currently-missing files or folders to stop flagging — grouped by folder. Excepted files are remembered across every future scan and never counted as missing again, while anything genuinely new going missing later still shows up normally. The full saved list is also viewable and editable anytime — even when nothing is currently missing — via the separate **Manage exceptions** button under **System → Verify & Repair Stock Files**, with a **Remove** option per entry. Saving or removing an exception updates the banner immediately rather than waiting for the next scan. Web UI updates and hotpatches also leave excepted files alone, so an update never re-creates part of a folder you removed (a full LittleFS flash still restores everything).

**Manually restoring a missing file instead?** Uploading it back through **System → LittleFS Files** — a single file, or a whole folder at once (see [Adding a Custom Theme](#adding-a-custom-theme) for the folder-upload workflow) — checks it off the missing list the moment the upload finishes, no need to wait for the next scan or run Verify & Repair afterward.

**Repair without a full reflash — "Verify & Repair Stock Files"** (**System** tab, and a **Repair now** button on the missing-files banner itself): a heavier, explicitly user-triggered check that verifies every stock file's actual *content* (again not the themes, so a theme updated through the Theme Manager is never put back to the version this firmware shipped) against what this exact firmware build shipped, then re-downloads only the files found missing or stale — reusing one connection for the whole run — directly from the public GitHub repo at the git tag matching the device's own installed version (never a newer tag than what's actually installed). Nothing is ever bundled ahead of time for this: the device's own firmware image already carries the expected checksum for every stock file, so the only network activity is fetching bytes for something already known, locally, to be wrong. One pass repairs however many files actually need it; past 25 files it shows a note that a full LittleFS Recovery reflash may finish faster, but keeps repairing automatically either way. The result tells you exactly which files were repaired, not just a count. LittleFS Recovery remains the guaranteed-complete fallback for anything this can't handle — no internet reachable, a very old device whose version predates this mechanism, or a repair that partially fails.

#### Automatic Update Checks

The web UI automatically checks for new GitHub releases and shows a **dismissable toast notification** in the bottom-right corner if a newer version is available. The check runs once when the page loads and repeats every 24 hours while the page is open. No data leaves your network beyond the GitHub API query (`api.github.com/repos/MrToast99/Nextube-Remaster/releases/latest`).

The notification tells you which partitions changed (firmware-only, LittleFS-only, or both). Click **Online Updater** on the toast to install it automatically (see [Online Updater](#online-updater-recommended--one-click-no-downloads)), or note which files to download for a manual update. Dismiss it by clicking **✕** — it won't reappear until the next page load or 24-hour interval.

**Clock-face indicator (tube 6):** when the update toast appears, the firmware can also paint a **4-row solid red bar at the physical bottom of tube 6** (the rightmost tube) on every render frame so you know an update is waiting without having the web UI open. This is opt-in — enable it under **Appearance → Clock face → Enable clock face update notification**. The bar appears as soon as an update is detected and clears automatically when the toast is dismissed or the option is unchecked. The indicator state is RAM-only and resets on reboot (the update check re-runs on next page load).

#### Migrating from an older SPIFFS build (v1.0.10 or older, all releases past v1.1.0 are already LittleFS)

Changing the partition subtype from `spiffs` to `littlefs` requires re-flashing the partition table — a firmware-only OTA is **not** sufficient. Perform a full USB re-flash using `nextube-fw-full.bin` (Option A or B above) once, then all subsequent OTA updates work normally.

#### Returning to the original factory firmware

The release includes `Stock Recovery Firmware/full_bak-used_flash_0x0.bin` — a complete flash dump of the original Rotrics firmware taken before any modifications. **This file is provided solely as a safety net for restoring the device to its factory state.** Flash it the same way as `nextube-fw-full.bin` (Option A or B above) at offset `0x0`. Doing so will erase all Nextube-Remaster settings, themes, and configuration and put the device back exactly as it shipped from Rotrics.

## Web Management UI

### Setup (WiFi Provisioning) and First connection

The device uses a **WPA2-secured** `Nextube-Setup` network for initial WiFi provisioning. The password is an **8-digit PIN** unique to each device, generated on first boot and stored in NVS.

> [!IMPORTANT]
> **The WiFi password is the PIN scrolling on the tubes** — there is no fixed or default password. Watch the display for the 8-digit code (it starts scrolling automatically once the device boots into setup mode), then type those digits into the password field when you connect to `Nextube-Setup`.

**Finding the PIN:**
- **LCD tubes** — while the setup AP is active and no client is connected, the PIN scrolls across the tubes as a repeating marquee: 3 blank tubes followed by all 8 digits, cycling continuously. Read the digits as they scroll past — the 3-blank gap gives your eye a clear reset point between repetitions.
- **Web UI** — once logged in, go to **Connections → Setup AP → Show** to display the PIN. You can also regenerate it there.
- **Serial monitor** — on first boot the PIN is logged: `Generated new AP PIN (first boot): 47391082`

**Connecting to the setup AP:**
1. The tubes display the 8-digit PIN (or find it in the serial log).
2. **`Nextube-Setup` is a WiFi network, not a page or app** — open the same WiFi settings you'd use to join any network (on a phone: Settings → WiFi; on a laptop: click the WiFi icon in the taskbar/menu bar) and look for **Nextube-Setup** in the list of nearby networks, exactly like connecting to a router at home or a coffee shop. Tap/click it, then enter the PIN **as the WiFi password** when prompted.
3. Navigate to **http://192.168.4.1**.
4. A **setup wizard** appears automatically — this step is required and can't be skipped. Choose one:
   - **Restore from backup** — upload a previously-downloaded `nextube-config.json` (downloaded from **System → Backup & Restore** on any Nextube) to restore WiFi credentials along with every other setting in one step.
   - **Set up manually** — scan for your network (or type the SSID directly), enter the password, and connect.

   Once connected, optionally set an admin password under **System → Admin Authentication**.
5. **After you submit (either path — manual entry or a restored backup), the wizard shows a "Connecting…" screen and waits for the device to join your network** — this can take up to 40 seconds. Once it does, the screen shows the device's actual new IP address as a tappable link (plus its `.local` hostname as a fallback), and quietly tries to open that address for you automatically as soon as your own phone/laptop is back on the same network. It can't do this the instant the device connects — your browser is still on the temporary `Nextube-Setup` network at that point, a separate subnet with no route to the new one — so nothing will happen until *you've* reconnected too; the page just keeps trying in the background for about a minute in case your OS switches networks automatically.

   **`Nextube-Setup` will disappear from your WiFi list within about a minute of that.** This is expected and means it worked — the device closes its own setup network once it successfully joins yours (see **AP lifecycle** below), so your phone/laptop will look like it "lost" a WiFi connection for a moment. That's normal. Once you're back on your own WiFi, tap the address shown on that screen (or go to **http://nextube-remaster.local**, or check your router's connected-devices list) if the automatic redirect didn't already get there first.

   If `Nextube-Setup` disappears but you can't reach the device at the address shown, `nextube-remaster.local`, or on your router either, the WiFi credentials you entered (or that were in the restored backup) were likely rejected (wrong password, weak signal, or a 5 GHz-only network — the Nextube is 2.4 GHz only). Use the **recovery hotkey** below to bring the setup AP back and try again.

> [!TIP]
> **No laptop nearby?** A smartphone works perfectly for initial setup. Connect your phone to **Nextube-Setup**, open a browser, and go to **http://192.168.4.1** to complete the WiFi configuration. Once the Nextube joins your home network, manage it from any device on the same network.

**AP lifecycle:**
- **No credentials saved** — AP stays up indefinitely for first-time setup.
- **Credentials saved, STA connects** — AP closes **60 seconds** after the device gets an IP, giving the browser time to finish loading the UI.
- **Credentials saved, STA fails to connect** — The AP does **not** reopen automatically. Use the touch-pad hotkey (see below) to bring it up on demand. The device keeps retrying STA in the background.
- **STA drops after connecting** — The AP does **not** return automatically. Use the touch-pad hotkey to regain access at `192.168.4.1`.

**Recovery hotkey — force the AP on demand:**

Hold the **LEFT** and **RIGHT** touch pads at the same time for **15 seconds**. The `Nextube-Setup` network starts broadcasting immediately. The AP closes automatically 60 seconds after the device next obtains a WiFi IP. This works regardless of whether STA is connected or disconnected, and is a no-op if the AP is already active.

After setup, access the management interface via:

- **http://nextube-remaster.local** (mDNS — works on most platforms without knowing the IP)
- **http://\<device-ip\>** (shown on the dashboard and in your router's DHCP table)

The web UI has six tabs, ordered the way you would set a clock up:
- **Home** — live status (time, mode, weather, local sensor temp/humidity if SHT30 fitted, subscribers, heap) and **Quick Actions** for switching modes
- **Appearance** — how the clock looks
  - **Theme** — the theme dropdown (populated dynamically from LittleFS; add a folder to `/images/themes/` and it appears in the dropdown automatically), with the **Live preview** and the **Custom face** settings below it: background, font and digit colors, drop shadow, **Night color set**, and the TrueType font used as the clockface digit renderer and weather-panel text font (any `.ttf` uploaded to `/fonts/`; **None** reverts to the theme's JPEG digit artwork — see [Custom TTF Fonts](#custom-ttf-fonts)). **Live preview** — six tubes mirroring what the clock would show with the settings currently on the page, saved or not: the selected theme's own digit images (DotMatrix is drawn exactly as the device draws it; Custom/WeatherLive faces use a port of the device's own renderer — the live sky, sun/moon, stars, clouds, rain/snow and lightning from the device's current weather, the real logisoso digits or your custom TTF font, AM/PM, and every info panel), the 24H Custom info panels on image themes and DotMatrix, the time format's tube layout, and the accent LED mode/colors as a glowing arch above each tube (Follow Sun/Moon cross-fades between tubes like the clock). Pins under the search box while you scroll through the Theme card. Can be switched off; the toggle is saved with your other settings (`web_live_preview`). A custom TTF font is drawn by the browser, so it can differ slightly from the clock's rasterizer, and pushed `/api/cx_image` images aren't shown
  - **Clock face** — time format, leading zero, the clock-face update notification, the clock's display language, and the **24H Custom** info panels for tubes 5 and 6 (single or dual panels, AQI scale, panel duration)
  - **Brightness and night** — LCD and LED brightness, with a separate night brightness and the hours it applies
  - **LED Accent Lighting** (Static / Breath / Rainbow / Off / **Follow Sun/Moon**) with per-tube color pickers — see [Follow Sun/Moon LED mode](#follow-sunmoon-led-mode)
  - **Theme Manager** (downloadable themes) and **Theme Rotation** (cycle all or selected themes on a timer)
- **Modes** — what the clock shows
  - **Enabled Modes** toggles and **Mode Rotation** (auto rotation on a timer)
  - **Weather** (source, city, units, panel rotation interval, per-panel enable/disable)
  - **Social Media Counters** (YouTube / Bilibili / Instagram / TikTok / Mastodon — see [Social Media Counters](#social-media-counters))
  - **Album Settings**
  - **Spectrum Mode** — LED source (amplitude-modulated glow color **or** follow accent mode), LCD bar color (fixed **or** follow live WLED primary), Noise Floor threshold
- **Connections** — **WiFi Configuration** (SSID/password, hostname, optional static IP — see [Static IP & Network Diagnostics](#static-ip--network-diagnostics); it only reconnects when credentials actually change, preserving the live connection for all other saves), **Network Info**, **Setup AP** (PIN show / regenerate), **Home Assistant MQTT** (broker, port, credentials, optional telemetry groups — see [Home Assistant MQTT](#home-assistant-mqtt)) and **WLED Sync** (see [WLED Sync](#wled-sync))
- **Device** — the clock's hardware
  - **Date and time zone** (region, date format, NTP servers)
  - **Indoor Sensor (SHT30)** and **Audio Settings** (volume, button click sound, ticker notification sound)
  - **Scheduled Anti Burn-in / LCD Refresh**
  - **Advanced LCD Tuning** — per-tube gamma, VCOM, panel profile, brightness trim, color inversion, window offsets, with a calibration test screen and a live A/B compare (see [Advanced LCD Tuning](#advanced-lcd-tuning-lcd-calibration))
- **System**
  - OTA firmware update and web UI / LittleFS update, **Automatic Firmware Update**, and **Backup & Restore**
  - LittleFS file browser (browse / upload / delete / new folder / rename) and **Verify & Repair Stock Files**
  - Device log viewer — live RAM-buffered log (last 200 lines), auto-refresh, per-subsystem enable/disable toggles, and a **Debug logging** checkbox that raises the runtime log level to DEBUG for diagnostic-only lines (not saved, resets on reboot)
  - Firmware update check (automatic on page load and every 24 h; dismissable toast; compares against latest GitHub release)
  - **Admin Authentication** (enable/disable password protection, change password, sign out)
  - **Danger Zone** — factory reset (settings-only or full) and reboot
  - About (shows firmware + web UI versions independently)

### Web UI Language

The web interface is available in **12 languages**:

| Code | Language |
|---|---|
| `en` | English *(default, always inline — no file load needed)* |
| `de` | German |
| `fr` | French |
| `es` | Spanish |
| `it` | Italian |
| `pt` | Portuguese |
| `nl` | Dutch |
| `sv` | Swedish |
| `no` | Norwegian |
| `da` | Danish |
| `fi` | Finnish |
| `pl` | Polish |

On first load the UI auto-detects your **browser's preferred language**. If a matching translation is available it is fetched from `/lang/<code>.json` on the device and applied; otherwise the UI falls back to English. Your selection is saved in `localStorage` and persists across reloads and browser restarts.

To switch languages manually, use the **Language** dropdown at the top of any page.

**Tube display language** (the day-of-week abbreviation shown on clock and date panels — e.g. *Mon*, *Lun*, *Mo*) is a separate **device-wide** setting stored in firmware config. Configure it under **Appearance → Clock face → Clock Display language**. It defaults to English and does not follow the web UI language — this lets the physical clock show one language while the management interface is in another.

### Static IP & Network Diagnostics

**Connections → WiFi Configuration** includes an optional **Use static IP** toggle. When enabled, set the IP address, subnet mask, gateway, and DNS (a second DNS server is optional). DHCP is used whenever this is off (the default) or any required field is left blank on boot.

> [!IMPORTANT]
> **Requires reboot to take effect**, same as the Hostname field above. If you enter settings that make the device unreachable (wrong gateway/subnet), hold the **LEFT** and **RIGHT** touch pads for 15 seconds to bring up the `Nextube-Setup` recovery network (see [Setup](#setup-wifi-provisioning-and-first-connection) above) and fix the settings from there — misconfigured static IP doesn't prevent the device from associating to your WiFi, so this recovery path always works.

Below the WiFi Configuration card, a collapsible **Network Info** panel shows read-only diagnostics, fetched on demand when expanded:
- **Connected since** — time since the current WiFi association was established
- **Disconnects (session)** — count of STA disconnect events since the last reboot
- **Last disconnect reason** — the most recent `wifi_err_reason_t` code, with common ones (beacon timeout, auth failure, handshake timeout, etc.) shown as human-readable text
- **Signal** — RSSI of the current AP association, in dBm
- **MAC / BSSID / Channel** — link-level details of the current AP association
- **Netmask / Gateway / DNS** — the STA interface's active IP configuration, whether obtained via DHCP or set statically

### Advanced LCD Tuning (LCD Calibration)

**Device → Advanced LCD Tuning** contains per-tube hardware calibration controls for mixed panel sets (original + replacement tubes, or batches of replacement panels that differ slightly from each other). The controls are in five groups — **Panel type**, **Position**, **Brightness and shadows**, **Color matching** and **Fine-tuning: curves and pedestal** — and a bar stays pinned above them with the tube picker (**All** or one tube; **Copy from** copies another tube's settings), the **A · Saved / B · Edits** compare switch, **Live** and **Discard edits**. A dot marks every setting that differs from its default; every per-tube slider has a **↺** button at its right that puts that one slider back to its neutral value, each group has **Reset to default**, and **Reset to defaults** at the bottom puts one tube or all six back. Edits become permanent with **Save** and are applied immediately without a reboot.

#### Calibration walkthrough

How to match a replacement tube to a stock one, using the **Calibration Test Screen** (described below) to judge each step by eye. You need the web UI open and, ideally, one original tube beside the replacement to compare against. Work in the lighting the clock will actually live in.

**Setup.** Open **Device → Advanced LCD Tuning**. In the **Calibration Test Screen** section at the top of the card tick the replacement tube (and a stock tube to compare), pick a pattern and press **Show on tubes**. You can look at an edit before keeping it: **B · Edits** puts your unsaved edits on the tubes and **A · Saved** puts the saved values back, and with **Live** ticked every edit shows on the tubes as you make it (**Discard edits** drops them; a preview that is left on puts the saved values back by itself after 5 minutes). The pattern repaints on its own, so the loop is: change → compare A/B → **Save**.

1. **Get the basics right — pattern: Full white.**
   - White should look white. If a tube looks like a photo negative, tick **Color Inversion** for it.
   - Look at the right and bottom edges for a 1 px stray line. If you see one, set **Column Offset +2** and **Row Offset +1** for that tube.
2. **Set contrast — pattern: Grey ramp.** The 16 bands run from black to white. You want every band distinguishable and the steps roughly even.
   - Washed out (black looks grey, white looks dull): set **Panel Profile → Vivid** and raise **VCOM** (start at 40; up toward 60 if still flat, down toward 25 if over-saturated).
   - The darkest bands merge into black: lower **Gamma** toward 1.0, or raise **Shadow Lift**.
   - The brightest bands merge into white: lower **VCOM** a little.
3. **Fix any tint — patterns: Color bars, then Full white.** The white bar and the full-white screen should look neutral, and the red / green / blue / yellow / cyan / magenta bars should match the stock tube. Use **Color Balance** to pull down the channel that is too strong:
   - orange or white looks **pink / magenta** → lower **B** (or **R**)
   - looks **yellow** → lower **G** (or raise **B**)
   - looks **green** → lower **G**
   - looks **blue / cold** → lower **B**

   Change one channel by 5–10 points at a time. Gains above 100 can clip that channel's brightest values, so prefer lowering the strong channel over raising the weak ones.
4. **Keep the glow — pattern: Orange + dim glow.** The top swatch is the digit color; below it the same orange steps down through 40 / 25 / 15 / 8 / 4 %, with a black strip at the bottom. The dimmest swatches stand in for the tube-fill glow behind the digits.
   - Swatches disappear into black too early: raise **Shadow Lift** (try 30–50 %). If you are using a high Gamma (above about 1.5) that is usually the cause — bring Gamma down first.
   - The black strip looks grey instead of black: raise **Black Level** a few points (2–5 %). Keep it small — it also swallows the faintest glow.
   - Check the swatches still look *orange* and not red or brown. Shadow Lift preserves color ratios, but heavy Gamma doesn't.
   - Dim steps drift purple or blue instead of brown-orange (common on replacement panels): use **Channel Curves** — lower **R** and **G** to lift their dark ends, or raise **B** to deepen blue's.
   - Black itself looks blue or tinted next to a stock tube: add a little **Black Pedestal** to **R** and **G** (start at 3–6 %). Keep it small — it lightens every black pixel on that tube.
5. **Match brightness last — pattern: Full white on both tubes.** Lower the brighter tube's **Individual Brightness Trim** until the two match. Do this last because every earlier step changes the overall level.
6. **Check on the real clock face.** Press **Stop** (or let the 5 minutes run out) and look at an actual theme. Fine-tune from there; the test patterns are a guide, not the final word.

**Quick reference — symptom → control**

| What you see | Try |
|---|---|
| Photo-negative colors | Color Inversion |
| 1 px line on the right / bottom edge | Column Offset +2, Row Offset +1 |
| Everything looks washed out | Panel Profile → Vivid, VCOM 40–60 |
| Dark detail or the dim glow is gone | Lower Gamma toward 1.0; raise Shadow Lift |
| Faint grey haze where it should be black | Black Level 2–5 % |
| Dim steps look purple / blue instead of brown-orange | Channel Curves — lower R and G, or raise B |
| Black looks blue next to a stock tube | Black Pedestal on R and G (3–6 %) |
| Whites look pink / yellow / green / blue | Color Balance — lower the strong channel |
| One tube brighter than its neighbours | Individual Brightness Trim |

#### Calibration Test Screen

| Setting | Description |
|---|---|
| **Tubes / Pattern** | Paints a fixed pattern on the chosen tubes so the settings below can be judged by eye, ideally next to a stock tube. Patterns: **Orange + dim glow** (a full orange swatch, then the same orange at 40 / 25 / 15 / 8 / 4 %, then black — shows whether the tube-fill glow survives), **Grey ramp** (16 steps, black to white — shows crushed shadows or blown highlights), **Color bars** (white, R, G, B, yellow, cyan, magenta, 50 % grey — shows tint) and **Full white** (uniformity and tint). |

**Using it:** tick the tubes (All / None are there for convenience), choose a pattern, press **Show on tubes**; **Stop** returns the tubes to normal. The screen cannot start while an anti burn-in or snow session is running — you get a "cancel it first" message. See the walkthrough above for which pattern to use when.

The pattern goes through each tube's full correction chain, so it shows exactly what the clock face will get. Edits show on the pattern right away with **B · Edits** or **Live**, or when you press **Save**. It stops by itself after 5 minutes, or press **Stop**. It shares the anti burn-in session, so it can't start while a burn-in or snow session is running.

#### Gamma Correction

| Setting | Per-tube | Range | Default | Description |
|---|---|---|---|---|
| **Gamma** | ✅ Yes (6 sliders) | 0.5–3.0 | 1.0 | Software midtone correction applied in the pixel render loop. `1.0` = identity (zero overhead). Values above 1.0 darken midtones — try **1.3–1.8** for washed ST7735S replacement panels; above about 1.5 the dim tube-fill glow starts to fade (see **Shadow Lift** and the walkthrough above). Values below 1.0 brighten midtones. |

Gamma is implemented as a pre-computed integer lookup table (`out = in ^ γ`, separate tables for the R and B 5-bit channels and the G 6-bit channel per tube, so Color Balance can scale each independently). There is no floating-point math per pixel at render time — the overhead is negligible even at 5 Hz.

#### Panel Profile

| Setting | Per-tube | Values | Default | Description |
|---|---|---|---|---|
| **Profile** | ✅ Yes | Standard · Vivid | Standard | Selects the hardware gamma curve (register 0xE0/0xE1) written to the ST7735 during init. **Standard** is tuned for the original Green-Tab panels; **Vivid** uses a recalibrated curve for ST7735S replacement panels. Changing the profile triggers a per-tube software reset (SWRESET) + full reinit — the display task is briefly suspended for the duration. |
| **VCOM** | ✅ Yes | 0–63 | 14 | Sets the VMCTR1 AC driving voltage (register 0xC5). Higher values increase contrast and color saturation. Original panels use **14** (0x0E). For ST7735S replacements, start at **40** and tune from there — increase toward 60 if still washed, decrease toward 25 if over-saturated. Also requires a SWRESET+reinit to take effect (handled automatically). |

> **Why SWRESET is needed:** The ST7735S only latches VCOM and the hardware gamma registers during the `SLPOUT → DISPON` initialisation window. Writes issued while the display is already on are silently ignored. The firmware performs a CS-gated software reset on the affected tube only — the other five tubes are unaffected.

#### Individual Brightness Trim

| Setting | Per-tube | Range | Default | Description |
|---|---|---|---|---|
| **Brightness** | ✅ Yes | 0–100 % | 100 % | Scales RGB565 pixel components (R5, G6, B5) by `value / 100` in the render loop. Use when a replacement panel is noticeably brighter than the originals. Applied in the same integer-only pixel pass as gamma — no additional overhead. |

#### Shadow Lift

| Setting | Per-tube | Range | Default | Description |
|---|---|---|---|---|
| **Shadow Lift** | ✅ Yes | 0–100 % | 0 % (off) | Brightens dark pixels only: black stays black, bright pixels are untouched, and a dim pixel's color ratios are kept (a faint orange glow stays orange). Use when tuning gamma/VCOM on a replacement panel crushes the dim tube-fill glow. Gain is up to 4× on the darkest non-black values at 100 %, fading to none toward white. Folded into the same lookup table as gamma and brightness trim, so there is no extra per-pixel cost. |

Gamma is applied first, so a high gamma leaves less to lift — if the glow only returns at high Shadow Lift, try lowering Gamma toward 1.0–1.3 first.

#### Color Balance

| Setting | Per-tube | Range | Default | Description |
|---|---|---|---|---|
| **R / G / B gain** | ✅ Yes (3 sliders per tube) | 50–150 % | 100 % | Scales each color channel independently before gamma. Use when a replacement panel has a tint next to a stock tube — orange looking pink (lower **B**) or yellow (lower **G**), for example. Gains above 100 % can clip that channel's brightest values. Folded into the same lookup table as gamma, so no extra per-pixel cost. |

#### Channel Curves

| Setting | Per-tube | Range | Default | Description |
|---|---|---|---|---|
| **R / G / B curve** | ✅ Yes (3 sliders per tube) | 50–200 % | 100 % | Multiplies the gamma exponent for that one color channel (on top of the tube's main **Gamma**). Below 100 % lifts that channel's dark end, above 100 % deepens it, and 100 % leaves it alone. Use it to fix the *hue* of the dim steps independently of the bright ones — e.g. dim oranges turning purple because blue stays too strong in the darks (lower **R** and **G**, or raise **B**). Where **Color Balance** scales a channel evenly, this reshapes it; the two combine. Folded into the same lookup table, so no extra per-pixel cost. |

#### Black Pedestal

| Setting | Per-tube | Range | Default | Description |
|---|---|---|---|---|
| **R / G / B pedestal** | ✅ Yes (3 sliders per tube) | 0–30 % | 0 % (off) | Raises the level that pure black is drawn at, for that one color channel. Use it when a replacement panel's black has a color cast — a blue-leaking backlight can be neutralized by adding a little red and green. Applied last (after Black Level and Shadow Lift), and it lightens every black pixel on that tube, so keep it small (3–6 % is usually plenty). The opposite of **Black Level**, which pushes dark values down to black. |

#### Black Level

| Setting | Per-tube | Range | Default | Description |
|---|---|---|---|---|
| **Black level** | ✅ Yes | 0–30 % | 0 % (off) | Pushes values at or below this fraction of full scale to pure black, removing faint haze in the dark areas of a replacement panel. Keep it low — high values also swallow the dim tube-fill glow (raise **Shadow Lift** to bring that back). Applied after gamma, before Shadow Lift. |

#### Color Inversion

| Setting | Per-tube | Description |
|---|---|---|
| **Invert** | ✅ Yes (per-tube checkbox) | Sends INVON (0x21) to tubes that need color inversion. Some ST7735S batches default to an inverted color space — whites appear black without this. Takes effect immediately (no SWRESET needed; INVON/INVOFF survive normal display-on mode). |

#### Window Offsets

| Setting | Per-tube | Range | Default | Description |
|---|---|---|---|---|
| **Column Offset** | ✅ Yes | −8 to +8 | 0 | Shifts the CASET window start column. LH096NT-IF09W and similar ST7735S variants typically need **+2** to prevent 1 px of uninitialised frame-buffer from appearing at the right edge. |
| **Row Offset** | ✅ Yes | −8 to +8 | 0 | Shifts the RASET window start row. Same ST7735S variants typically need **+1** to prevent 1 px at the bottom edge. |

#### Anti-Burn-In

| Setting | Description |
|---|---|
| **Color Cycle** | Cycles each selected tube through red → green → blue → white → black (30 s per step) to exercise every sub-pixel at both voltage extremes. Can run for 1–4 hours or until manually stopped. |
| **Static Snow** | Writes truly random RGB565 pixels to every selected tube each frame (5 Hz) — more thorough than the color cycle because every pixel address receives an independent random level. Tube selection and duration are the same as color cycle. |
| **Scheduled** | Automatic overnight burn-in recovery. Fires at a configured hour on a **daily**, **weekly** (every Sunday), or **monthly** (1st of month) schedule. Tube bitmask, session duration, and trigger hour are all configurable. Disabled by default. |
| **Quick Refresh** | One-click, one-off 5-minute color-cycle recovery on all 6 tubes, in the Scheduled Anti Burn-in / LCD Refresh card (Device tab). Works whether or not the schedule above is enabled, and doesn't change any of its settings. If a burn-in or snow session is already running, it's left alone rather than cut short. |

The CASET window also drifts ±2 px every hour automatically (synchronized to the real-time hour value) as a passive column-shift anti-burn-in measure — no configuration needed.

### Admin Authentication (optional)

Authentication is **disabled by default** — the web UI is fully accessible to anyone on your network without a password, matching the behaviour of all previous firmware versions.

To enable password protection, go to **System → Admin Authentication**, enter a password (6 to 64 characters) twice and click **Enable Authentication**. The password is stored as a PBKDF2-SHA256 hash in NVS — it survives firmware OTA and is never visible in any API response. It is cleared only by a **Full factory reset**.

Once enabled:
- Every visit shows a login prompt. Sessions are stored in your browser's `localStorage` and remain valid for 7 days (sliding window).
- Five wrong password attempts in a row trigger a **60-second lockout**.
- All mutation endpoints and any endpoint that returns secrets (settings, AP PIN) require a valid bearer token.
- `/api/status`, static files, and the login endpoints remain open so the UI can always load and authenticate.

Authentication can be disabled again at any time from the same **Admin Authentication** card with **Disable Authentication** (requires a valid session to turn off). You can also change the password there, or sign out to clear your local session.

Sessions are **RAM-only** and lost on reboot — you will be asked to log in once after each restart.

## Modes

| Mode | Description |
|---|---|
| **Clock** | 12H or 24H digital clock. **24H Custom** shows rotating info panel(s) on the right-hand tube(s) (configurable under Appearance → Clock face). Available panels: Day+date, Indoor temp & humidity (SHT30), Outdoor temperature + today's Hi/Lo, Sunrise & Sunset times (NOAA algorithm, geocoded from weather city), Weather icon, and **Pushed image** (an 80×160 JPG you POST from an external script — see [Pushed images on tube 5/6](#pushed-images-on-tube-56-24h-custom)). **Single-panel (default):** `H H : M M` with one rotating panel on tube 6. **Dual-panel:** the colon is dropped (`H H  M M`) and tubes 5 **and** 6 each show an **independently-configured** rotating panel — each tube has its own enabled-panel set and cycles through it on the shared rotation interval. Selecting the **WeatherLive** theme replaces the clock with a fully procedural animated weather sky — see [WeatherLive theme](#weatherlive-theme). |
| **Date** | Date display (DD/MM/YY). Can be enabled alongside Clock — both appear as separate stops in the touch cycle. |
| **YouTube** | Live subscriber count. Direct fetch or via local relay (recommended — see [Social Media Counters](#social-media-counters)). |
| **Instagram** | Live follower count. **Relay** (via local relay, no API key needed) is the default and recommended fetch method — Instagram increasingly blocks direct requests from the device outright, regardless of headers sent. **Internal** (direct, no relay) remains available but is unreliable and likely to fail; only use it if relay isn't an option. |
| **TikTok** | Live follower count. Requires the local relay (`social_relay.py`) — TikTok's bot detection blocks direct ESP32 fetches. |
| **Mastodon** | Live follower count. Fetched directly from the configured Mastodon instance API — no relay required. |
| **Weather** | Up to three panels cycling on a configurable interval: **Panel 1** — temperature + °C/°F + condition icon; **Panel 2** — humidity + % + condition icon; **Panel 3** — animated sunrise/sunset (rising/setting sun + mountain silhouettes at 20 Hz, solar times in HH:MM). Any combination of panels can be enabled; at least one must remain on. Temperatures rounded to whole degrees; leading zeros suppressed; minus sign shifts with digit count. All 6 tubes show `······` (dots) until the first fetch completes. |
| **Energy** | Home Assistant energy data on all six tubes (off by default; enable under **Modes → Enabled Modes**). Its own pages rotate on a page timer: **Flow** (solar → home ← grid, battery), **Now** (grid, solar and battery power), **Today** (solar produced, bought and sold in kWh) and **Home** (home use today). Pages with no data are skipped. See [Energy panel](#energy-panel). |
| **Album** | Slideshow of JPEGs from `/images/album/`. Each tube shows a **different** image offset by its position — with 6+ images all tubes are unique; with fewer they wrap gracefully. Images advance as a sliding window every `album_switch_ms` (default 2 s). |
| **Spectrum** | Microphone audio visualiser. 24 Goertzel bands (280 Hz up to an adjustable top frequency, default 8 kHz, log-spaced) drive **4 segmented mini-bars per tube** with a white peak-dot indicator. Tubes read left-to-right from bass to treble. Uses the onboard electret capsule + LMV321IDBVR preamp on GPIO35 (ADC1_CH7). Adaptive per-band noise floor subtraction ensures bars sit at zero in silence. **LED source**, **LED ring color**, **LCD bar color**, and **Noise Floor** threshold are independently configurable in **Modes → Spectrum Mode**. |

### Mode Rotation

Enable **Auto Rotation** under **Modes → Mode Rotation** to automatically cycle through all enabled modes on a configurable interval (15 s → 1 hour). When disabled, modes only change via the Quick Actions buttons or the physical left/right touch pads. Any manual mode change resets the rotation timer.

### Theme Rotation

Enable **Theme Rotation** under **Appearance → Theme Rotation** to automatically cycle through themes on a timer (1 minute → 4 hours, default 5 minutes).

- **All themes** — leave every checkbox ticked (or click **All**) to rotate through every theme installed on the device. Any custom theme you upload to `/images/themes/` is picked up automatically at the next rotation event — no restart required.
- **Selected themes** — uncheck themes you want to exclude. Only the ticked themes participate in rotation. Click **None** to start a fresh selection.
- The rotation order is alphabetical. Any manual theme change (saving a new theme via the dropdown) resets the timer.
- The active theme is held in RAM during rotation and is not written to flash on each step. The theme shown at boot will be whichever was last explicitly saved via the web UI.

### Touch Buttons

| Button | Action |
|---|---|
| LEFT | Previous enabled mode |
| MIDDLE | Toggle LCD displays on/off (backlight). With **Turn LEDs off while the tubes are off** enabled (Appearance → LED Accent Lighting), the rear accent LEDs switch off and on with them. **Hold** (optional): set **Middle Button Timer** (Device tab, above Audio Settings) to a number of minutes, then hold the pad for about a second. The tubes switch off for that long and come back on by themselves. Tap again to end it early. The tap and the timer are not saved: after a power cycle or restart the tubes start on and a running timer is cancelled. The exception is switching the tubes off from Home Assistant, which is remembered (see Nextube Display below); tapping the middle button turns them on again. |
| RIGHT | Next enabled mode |
| LEFT + RIGHT (hold 15 s) | Force the setup AP on — broadcasts `Nextube-Setup` so you can reach the web UI at `192.168.4.1` to fix WiFi credentials |

## Weather

Weather mode cycles through all enabled weather APIs until one succeeds. Supported sources:

| Source | API Key | Geocoding | Notes |
|---|---|---|---|
| **wttr.in** | None | wttr.in built-in | Accepts many formats — see below |
| **Open-Meteo** | None | Open-Meteo geocoding API | Splits `City,CC` into name + country filter |
| **OpenWeatherMap** | Free-tier key | OWM built-in | Accepts city, state, zip — see below. Register at [openweathermap.org](https://home.openweathermap.org/users/sign_up) — free tier includes 1 000 calls/day |
| **Met.no** | None | Open-Meteo geocoding API | **Default.** Uses same geocoder as Open-Meteo; elevation auto-fetched for accurate forecasts |
| **External** | None | None (you supply lat/lon) | No online fetch of current conditions — you push your own reading via `POST /api/weather` (optionally filling gaps from Open-Meteo). See [External weather (push your own data)](#external-weather-push-your-own-data) |

### City format

All providers share a single **City** field (**Modes → Weather → City**). The same string is used by whichever provider is active, so pick a format that works for your selected source.

**Plain city name — works with all providers:**
```
London
Tokyo
Paris
```
When two cities share a name (e.g. *Springfield*, *Florence*) the provider returns the first match, which may be the wrong country. Use `City,CC` to disambiguate.

**`City,CC` — recommended for ambiguous city names, supported by all providers:**
```
Florence,IT       ← Florence, Italy  (not Florence, South Carolina)
Springfield,US
London,GB
Sydney,AU
```
`CC` is the two-letter [ISO 3166-1 alpha-2](https://en.wikipedia.org/wiki/ISO_3166-1_alpha-2) country code — or the full country name (e.g. `Canada`); both are accepted.  
Open-Meteo and Met.no: the geocoder fetches up to five candidates by name, and the firmware picks the first whose country matches the `CC` segment — comparing it against both the result's `country_code` **and** its full `country` name.  
wttr.in and OpenWeatherMap pass the whole string to their own resolvers.

**Multi-word city names** (e.g. *New York*, *Los Angeles*) work as-is on every provider — the firmware percent-encodes the city before each request, so a plain space is fine: `New York,US`.

### Live city verification

The web UI checks your **City** entry **as you type** (and on load / when you change the source), so you know whether it will actually resolve *before* saving:

- **✓ valid** — shows the resolved place and coordinates, e.g. `✓ Ottawa, Ontario, Canada (45.42, -75.70)`.
- **✗ not found** — prompts you to try the `City,CountryCode` form.
- **OpenWeatherMap** — verified through OWM's own geocoder using the API key you entered, so a missing or rejected key is reported here too.

It resolves against the same service the firmware uses (the keyless Open-Meteo geocoder for Open-Meteo/Met.no, which also closely matches wttr.in), so "valid here" means "will resolve on the device". The lookup runs in your browser against the providers' public APIs; if it can't reach them it falls back to a basic format check rather than reporting a false failure. Verification is advisory — it never blocks saving.

**OpenWeatherMap extras** (OWM only, not recognised by other providers):
```
Austin,Texas,US          ← City, state, country (useful for US cities)
94040,US                 ← US zip code
EC1A,GB                  ← UK postcode prefix
```

### External weather (push your own data)

Selecting **Modes → Weather → Source → External** stops the firmware from contacting any online service. Instead, *you* push readings to the device — ideal if your home-automation system already averages several providers for a more stable result. Set the source to **External** and save (no reboot needed; the poller stops on its next cycle).

**Using Home Assistant?** The **Nextube weather** blueprint does the pushing from a list of your sensors; see [Sending data from Home Assistant](#sending-data-from-home-assistant-blueprints). The rest of this section is the JSON the clock accepts, for any other source (it works the same over `POST /api/weather` and over MQTT).

**Endpoint:** `POST /api/weather`

```json
{
  "temp_c":       15.3,
  "humidity":     65,
  "condition":    "Cloudy",
  "icon":         "overcastClouds",
  "weather_code": 3,
  "lat":          51.30,
  "lon":          -114.02,
  "wind_kph":     12.4,
  "precip_mm":    0.6,
  "day_min_c":    8.1,
  "day_max_c":    16.9,
  "cloud_cover_pct": 80,
  "us_aqi":       42,
  "outlook_mm":   [0, 0, 0.4, 1.2, 0.8, 0],
  "pressure_hpa": 1013.2,
  "wind_dir_deg": 315,
  "wind_gust_kph": 27,
  "rain_today_mm": 4.2,
  "max_age_min":  30
}
```

All fields are **optional** — any field you omit keeps its current value (partial updates work, exactly like the network providers):

| Field | Type | Notes |
|---|---|---|
| `temp_c` | number | Temperature in **°C**. Omit to leave unchanged. |
| `temp_f` | number | Temperature in **°F** — converted to Celsius on ingest. **Send only one of `temp_c` / `temp_f`**, in whichever unit your source produces; if both are present, `temp_c` wins. |
| `humidity` | number | Relative humidity %. Omit to leave unchanged. |
| `condition` | string | Free text shown on the panel (e.g. `"Cloudy"`). |
| `icon` | string | One of the built-in icon names (below). Unknown names are ignored (previous icon kept). |
| `weather_code` | number | [WMO weather code](https://open-meteo.com/en/docs#weathervariables). Fills `icon`/`condition` automatically when those are absent — so Open-Meteo-style data works directly. |
| `lat` / `lon` | number | Optional. Used **on-device** for the Sunrise & Sunset panel (no extra API call). Send both or neither. |
| `wind_kph` | number | Wind speed in km/h. Feeds the Wind panel and the WeatherLive wind. Send only one of `wind_kph` / `wind_mph` / `wind_ms`, in whichever unit your source produces (converted on ingest; the display unit is **Modes → Weather → Wind unit**). |
| `precip_mm` | number | Current rain rate in mm/h. Scales the WeatherLive rain/snow particles. |
| `day_min_c` / `day_max_c` | number | Today's **measured** low/high in °C, for the high/low panels. Send both or neither. |
| `cloud_cover_pct` | number | Cloud cover 0–100 %. Scales the WeatherLive cloud density. |
| `us_aqi` / `european_aqi` | number | Air Quality Index on either or both scales, for the air-quality panel (which one it shows follows the **AQI scale** setting; if you send only one and the other is selected the panel shows `--`). `pm2_5` (µg/m³) is optional. |
| `outlook_mm` | array | The next hours of precipitation in mm, up to 24 values, slot 0 being the hour of the push. Drives the rain/snow outlook panel. `outlook_snow_cm` (snowfall per hour; any value above 0 marks that hour as snow) and `outlook_prob` (chance, 0–100 %) are optional arrays of the same length. Push a fresh array at least hourly, e.g. from Home Assistant's `weather.get_forecasts` (hourly). |
| `pressure_hpa` | number | Pressure in hPa (or `pressure_kpa` / `pressure_inhg`; send one). For the [Station panel](#station-panel). With `pressure_trend` (`rising`, `steady` or `falling`) you choose the arrow yourself; without it the clock works it out from the last 3 hours of pushes, calling a change of 1 hPa or more rising or falling (it shows steady until about an hour of history exists, and starts over after a reboot). |
| `wind_dir_deg` | number | Direction the wind blows **from**, 0–359 (0 = north). |
| `wind_gust_kph` | number | Gust speed (or `wind_gust_mph` / `wind_gust_ms`). Pairs with `wind_kph`. |
| `rain_today_mm` | number | Rain since midnight (or `rain_today_in`), e.g. from a rain gauge. Your automation resets it at midnight; the clock shows what it is told. Without it the clock uses Open-Meteo's figure. |
| `max_age_min` | number | Minutes after the last push at which the reading counts as stale and the weather panels show `--`. `0` (the default) never expires. Kept in RAM only: send it with your pushes. |

> [!IMPORTANT]
> **Temperature units:** send your reading in **only one** format — `temp_c` *or* `temp_f` — using whichever unit your source produces. The firmware stores everything in Celsius internally and converts `temp_f` on the way in. What the clock *displays* (°C or °F) is controlled separately by **Modes → Weather → Units**, independent of which format you POST.

**Built-in icon names:** `sun`, `fewClouds`, `overcastClouds`, `fog`, `rain`, `snow`, `squalls`, `thunderstorm`.

**Icon selection** — send any one of:
- an explicit `"icon"` name from the list above, **or**
- a `"weather_code"` (WMO) and the firmware maps it to an icon + condition, **or**
- neither, to leave the current icon unchanged.

**Sunrise/Sunset location:** the sun panel computes rise/set times locally from `lat`/`lon`. In External mode there is no geocoding, so coordinates come only from your push. The last pushed `lat`/`lon` is **persisted to flash** (written only when it changes, so periodic pushes don't wear flash) and **restored on boot**, so the panel works immediately after a reboot. Send `lat`/`lon` once (or in every push — harmless); until coordinates are provided the panel shows `--:--`.

**Pushing everything:** with the fields above, one push can drive every weather panel, so External needs no online service at all. The only thing it doesn't cover is anything you leave out; those panels show `--`.

**Fill gaps from Open-Meteo (optional):** with the source set to External, **Modes → Weather → Fill gaps from Open-Meteo** makes the clock ask the free Open-Meteo service (at the `lat`/`lon` you push) for what your push lacks: wind, the daily range, cloud cover, the rain/snow outlook and the air-quality panel. Anything you *do* push wins while it is fresh. Off by default, so External still contacts no online service unless you turn this on.

**Requirements & notes:**
- Weather must be **enabled** (**Modes → Weather → Enable**) so the panel and subsystem are running.
- The endpoint honours auth like every other mutation route: with no admin password set it is open on the LAN; once a password is set, send the `Authorization: Bearer <token>` header.
- Pushed data is held until the next push. By default it does not expire, so if your automation stops pushing, the last value stays on screen; send `max_age_min` to have the panels show `--` instead once a reading gets too old (any push, even a partial one, resets the timer).

Example with `curl`:
```bash
curl -X POST http://nextube.local/api/weather \
     -H "Content-Type: application/json" \
     -d '{"temp_c":15.3,"humidity":65,"condition":"Cloudy","icon":"overcastClouds","lat":51.30,"lon":-114.02}'
```

Weather fetching (online sources): On WiFi connect the first fetch happens immediately with automatic 5-second retries until data arrives. After the first successful fetch, weather is refreshed every 10 minutes.

Weather mode auto-cycles between up to three panels on a configurable interval (default 5 s). Each panel can be individually enabled or disabled under **Modes → Weather → Display Panels**; at least one must remain on.

**Panel 1 — temperature + icon:**
```
positive 1-digit:  [blank] [blank] [blank] [units] [°C/°F] [icon]
positive 2-digit:  [blank] [blank] [tens]  [units] [°C/°F] [icon]
negative 1-digit:  [blank] [blank] [−]     [units] [°C/°F] [icon]
negative 2-digit:  [blank] [−]     [tens]  [units] [°C/°F] [icon]

e.g.   2°C:  _   _   _   2   °C  ☁
e.g.  15°C:  _   _   1   5   °C  ☁
e.g.  −7°C:  _   _   −   7   °C  ☁
e.g. −23°C:  _   −   2   3   °C  ☁
```

**Panel 2 — humidity + icon:**
```
[blank] [blank] [tens/blank] [units] [%] [icon]
```

**Panel 3 — Sunrise & Sunset (animated):**
```
tube 0 : animated sunrise — full-circle sun rises from behind mountain silhouettes, holds at top, loops
tube 1 : local sunrise time "HH:MM" (or "--:--" until geocoding completes)
tube 2 : blank
tube 3 : blank
tube 4 : animated sunset  — sun descends into mountains, holds at bottom, loops
tube 5 : local sunset time "HH:MM"
```
Solar times are calculated on-device using the NOAA solar position algorithm from lat/lon — the coordinates resolved by the weather fetch (online sources), or the `lat`/`lon` you supply via `POST /api/weather` (External source, persisted across reboots). No extra API call is made. Before coordinates are available (no successful fetch yet, no city configured, or no coordinates pushed) the times show `--:--`. The animation runs at 20 Hz; switching from another weather panel to Panel 3 starts the animation within 50 ms.

**Large sunrise / sunset times (option, off by default):** turn on **Large sunrise / sunset times** under **Modes → Weather → Display panels** to read the times from across the room. The page then shows the sunrise and the sunset one after another (each for the panel rotation time), laid out like the clock:
```
tube 0 : animated sun (rising for the sunrise screen, setting for the sunset screen)
tube 1-2 : hour    tube 3 : colon    tube 4-5 : minutes   (12H drops AM/PM; the sun says which time it is)
```
Digits use your theme's own clock digits (or the WeatherLive font). Before the location is known, or on a day without a sunrise or sunset, the digits show dashes.

**Panel 8 — Station (off by default):** three screens in turn, each held for the panel time: the pressure with a rising / steady / falling mark, the wind direction (a compass and the letters) with the gust, and the rain so far today. See [Station panel](#station-panel).

**Panel 7 — Rain / snow outlook (off by default):** the next 24 hours of precipitation as one smooth curve across all six tubes, from the same Open-Meteo request as the daily range (so it works whichever weather source you use, once a location is known). It is drawn over the same background as the other weather pages (the live sky on WeatherLive, the theme's own background otherwise) and switches between light ink on a dark background and dark ink on a light one, so it stays readable at midday. With WeatherLive animation on, the sky keeps moving behind it. The chart starts with the current hour (a dot) and covers four hours per tube, with one time pill under each tube (*now*, then the hour that tube starts at), with a thin line up from it to that hour and a dot on the curve there: blue for rain, light cyan for snow. A higher curve means more rain; the top is 4 mm per hour, dotted guides mark 1 and 2.5 mm, and a second dot marks the heaviest hour, with its amount in a small label above it. Above the chart, one row says it in words, a tube each: **RAIN** or **SNOW**, the start time, *in* how long (or **NOW** *to* when), the heaviest hour in mm, the chance, and how many hours it lasts. If nothing wet is forecast it shows **DRY NEXT 24H**. An hour counts as wet from 0.2 mm, or from any measurable amount at a 60 % chance or more. Turn it on under **Modes → Weather → Display panels**. The same data is in `GET /api/status` (`precip_outlook`) and in Home Assistant (below).

**Waiting (no data yet):**
```
[·] [·] [·] [·] [·] [·]   (all tubes show dot.jpg until first fetch)
```

Required LittleFS image files — see the **Themes** section for the full folder structure. Key files for weather:

```
AMPM/              blank.jpg   dot.jpg
MultiInfo/Temperature/   degreec.jpg   degreef.jpg   minus.jpg
MultiInfo/Weather/       sun.jpg  fewClouds.jpg  overcastClouds.jpg  fog.jpg
                        rain.jpg  snow.jpg  squalls.jpg  thunderstorm.jpg
                        sand.jpg  tornado.jpg  volcanicAsh.jpg
```

## Pushed images on tube 5/6 (24H Custom)

The **Pushed image** info panel lets an external script drive the right-hand tube(s) with arbitrary artwork — a tiny status icon, a sparkline rendered elsewhere, a now-playing thumbnail, anything you can produce as a JPG. It is one of the rotating 24H Custom panels, so it shares the tube with whatever other panels you enable.

**Enable it:** Appearance → **Clock face** (Time Format **24H Custom**), tick **Pushed Image** for tube 6 (and/or tube 5 in dual-panel mode). Use Clock mode with **24H Custom** time format on any normal (asset) theme.

> Asset/base themes only. The **WeatherLive** theme draws its own procedural panels and ignores the pushed-image panel.

**Endpoint:** `POST /api/cx_image?tube=5|6` — the request body is the raw JPG.

| Parameter | Notes |
|---|---|
| `tube` (query) | `6` = rightmost tube (LCD 5); `5` = 2nd-from-right (LCD 4, only visible in **dual-panel** mode). Required. |
| body | A **JPEG that decodes to exactly 80×160 px** (the tube resolution). Max 96 KB. Non-80×160 images are rejected with `400`. |

**Behaviour:**
- The image is decoded to RGB565 once on receipt and held in PSRAM. It is shown whenever the Pushed-image panel is the active rotation slot, and **persists until the next push or a reboot** (it is not saved to flash).
- A fresh push appears within one display tick (~200 ms) if its panel is currently on-screen; otherwise on the panel's next rotation.
- Until the first image is pushed, an enabled-but-empty Pushed-image slot falls back to the Day+date panel (so the tube is never blank).
- Honours auth like every other mutation route: open on the LAN with no admin password set; otherwise send `Authorization: Bearer <token>`.

Example with `curl` (push a frame to the rightmost tube):
```bash
curl -X POST "http://nextube.local/api/cx_image?tube=6" \
     -H "Content-Type: image/jpeg" \
     --data-binary @frame.jpg
```

Generate an 80×160 JPG on the fly (ImageMagick):
```bash
magick -size 80x160 xc:black -gravity center \
       -fill white -pointsize 28 -annotate 0 "OK" frame.jpg
curl -X POST "http://nextube.local/api/cx_image?tube=6" --data-binary @frame.jpg
```

## Air Quality panel

An outdoor **Air Quality Index** info panel for tube 5/6, available on both the **WeatherLive** face and the asset themes (rendered over the theme's `blank.jpg`). It shows a large **"AQI"** label over the index value, sized to fit 1–3 digits and **color-coded by health band**.

**Data source:** the free, keyless **Open-Meteo Air Quality API**, reusing the same geocoded location as the weather provider — so it works with any weather source (Met.no, Open-Meteo, wttr.in, OWM, external) and needs **no API key**. The value refreshes on the weather poll (every 10 min, but AQI itself is only hourly in nature).

**Two scales** (Appearance → Clock face → **AQI scale**):

| Setting | Behaviour |
|---|---|
| **Auto (by location)** | European AQI (0–100) inside the Europe bounding box, US EPA AQI (0–500) elsewhere |
| **US AQI** | Always the US EPA index (0–500): green → yellow → orange → red → purple → maroon |
| **European AQI** | Always the CAMS/EEA index (0–100+): good → fair → moderate → poor → very poor → extremely poor |

The number is drawn in its band color; the "AQI" label uses the theme/Custom-Face font color. Until the first fetch completes it shows `--`.

**Enable it:** Appearance → **Clock face** (Time Format **24H Custom**), tick **Air Quality** for tube 6 (and/or tube 5 in dual-panel mode), and pick the **AQI scale**. Also exposed to Home Assistant as the **Nextube Air Quality** sensor — see [Home Assistant MQTT](#home-assistant-mqtt).

## Rain / snow outlook panel

A Tube 5/6 info panel (24H Custom) that answers "do I need an umbrella?". It shows the first wet spell in the next 24 hours in three lines (**RAIN** or **SNOW**, the start time large, and *in* how long or **NOW** *to* when), with the next 24 hours as a smooth curve underneath, in the same style as the six-tube Weather page: a dot for this hour, a dot and a small label for the heaviest hour (in mm per hour), and *now* / *24h* under the ends. Blue is rain, light cyan snow; a higher curve means heavier, with the top at 4 mm per hour; on a light background it switches to navy ink and deeper blues. **DotMatrix** keeps a pixel bar graph instead, one bar per hour (the theme's dot color, the current hour marked), since a smooth curve does not fit its dot grid. With nothing wet forecast it shows **DRY** *next 24H*. An hour counts as wet from 0.2 mm, or from any measurable amount at a 60 % chance or more. It works on every theme (asset themes, DotMatrix, Segments, Custom and WeatherLive) and takes its forecast from Open-Meteo whichever weather source you use, once the clock knows its location.

**Enable it:** Appearance → **Clock face** (Time Format **24H Custom**), tick **Rain / snow outlook** for tube 6 (and/or tube 5 in dual-panel mode). The Live preview does not draw this panel. The same forecast is also a full-width page of Weather mode (see **Weather**) and is available to Home Assistant (see below).

## Station panel

A Tube 5/6 info panel (24H Custom) and a Weather-mode page (panel 8) for a weather station's extras. The Tube 5/6 panel is one tube in three zones:

- **Pressure** with a mark for the trend: ▲ rising, ▼ falling, a bar for steady.
- **Wind**: a compass whose needle points the way the wind blows (its north tick is red), the direction letters beside it in your language (N, NE, … or NO, O, SO in German, and so on), and the gust underneath. In still air the needle is a dot and the letters say *calm*.
- **Rain today**, with a drop.

The Weather page shows the same three things on all six tubes, one view at a time. Missing data shows `--` in its zone.

**Where the data comes from:**
- **Pressure, wind direction, gust and rain today** come from Open-Meteo on every weather source (once a location is known), or from your own push (a fresh push wins). On the External source, tick **Fill gaps from Open-Meteo** to get them without pushing.
- **Rain today** is Open-Meteo's hourly precipitation added up from local midnight, so it is the nearest weather model's figure, not a gauge. A rain gauge pushed as `rain_today_mm` or `rain_today_in` replaces it while the push is fresh.
- The pressure trend is worked out on the clock from the last 3 hours, unless you push `pressure_trend`.

**Units:** **Modes → Weather → Station units**. *Follow wind units* (the default) shows hPa and mm, or inHg and inches when the Wind units are mph; the gust uses the Wind units (km/h, mph or m/s). *Metric* and *US* force one set, and *Metric, kPa* is metric with the pressure in kPa (e.g. 101.3).

**Enable it:** Appearance → **Clock face** (Time Format **24H Custom**), tick **Station** for tube 6 (and/or tube 5 in dual-panel mode); for the Weather page, tick **Station** under **Modes → Weather → Display Panels**. The Live preview does not draw this panel. In the DotMatrix theme the panel is three rows of dots instead of the compass and drop.

## Energy panel

Shows your home's energy picture from Home Assistant (the same sensors as its Energy dashboard): **grid balance**, **solar** and **battery**, with colour doing most of the work: **green** = exporting or charging, **red** = importing from the grid, **amber** = solar. The clock has no connection to Home Assistant's dashboard itself. Instead a Home Assistant automation (the **Nextube energy panel** blueprint, see [Sending data from Home Assistant](#sending-data-from-home-assistant-blueprints)) **pushes** the numbers to the clock every 30 seconds or so, over MQTT or `POST /api/energy`, the same way the External weather source works.

**Two forms, same data:**
- **Tube 5/6 panel** (24H Custom): one zone per source that is pushed. With grid, solar and battery you get three zones (grid number with an import/export triangle, solar with a sun, battery percentage with a fill icon and its charge or discharge power); with two sources the zones are taller; with only the grid, one big zone.
- **Energy mode** (its own mode, with its own pages that rotate on their own timer): all six tubes, one page at a time. Turn it on under **Modes → Enabled Modes → Energy**, and choose the pages and the page time in the **Energy** card:
  - **Flow:** a diagram across the tubes, **Solar → Home ← Grid**, with the battery on the last tube. Arrow thickness follows the power, and the grid arrow points toward the house when importing and away when exporting.
  - **Now:** a pair of tubes for each source (an icon, then its power in kW): grid, solar and battery.
  - **Today:** a pair for each of **solar produced**, **grid import** and **grid export**, in **kWh**.
  - **Home:** the house's consumption today in kWh, and the share of it that wasn't bought from the grid (when solar and import totals are pushed).

  A page with no data is skipped by the rotation, and the Energy mode also takes part in Mode Rotation like any other mode.

**A source that you don't have is simply left out.** A field that is never pushed (or is pushed as `null`) doesn't get a zone, so a house with no battery shows a two-zone panel, and a tube for a missing source stays dark on the flow page. If a source was being pushed and then stops (the sensor went `unavailable`, or Home Assistant is down) it shows `--` once `max_age_min` has passed, so a dead sensor is never mistaken for "no battery". **Modes → Weather → Show solar / Show battery** hide a zone even when its data is pushed.

**Endpoint:** `POST /api/energy` (JSON; same auth as the other routes). Every field is optional and a field left out keeps its last value.

| Field | Notes |
|---|---|
| `grid_w` (or `grid_kw`) | Grid power. **Import is positive, export negative.** If your sensors are separate import and export, send import minus export. |
| `solar_w` (or `solar_kw`) | Solar production, 0 or more. |
| `home_w` (or `home_kw`) | Household consumption. Optional: the clock works it out as solar + grid − battery charge when it is missing. |
| `battery_pct` | Battery level, 0–100. |
| `battery_w` (or `battery_kw`) | Battery power. **Charging is positive, discharging negative.** |
| `solar_today_kwh`, `grid_import_today_kwh`, `grid_export_today_kwh`, `home_today_kwh` | **Today's totals in kWh**, for the Energy mode's Today and Home pages. Send the sensors that Home Assistant restarts at midnight (see below); the clock just shows what it is told. |
| `max_age_min` | Show `--` for a source whose last push is older than this. `0` (the default) never expires; 5 is a good value with the automation below. |

Send a field as `null` to say "I have no such source" (for example `"battery_pct": null`), which hides its zone straight away.

```bash
curl -X POST http://nextube-remaster.local/api/energy \
     -H "Content-Type: application/json" \
     -d '{"grid_w":-1200,"solar_w":3400,"home_w":2200,"battery_pct":78,"battery_w":0,"max_age_min":5}'
```

### Home Assistant setup

Use the **Nextube energy panel** blueprint; the steps are in [Sending data from Home Assistant](#sending-data-from-home-assistant-blueprints). In the blueprint:

- **Several sensors for one source are added together.** Solar through multiple breakers or inverters, or a three-phase grid: pick them all in the one field. If one of them is unavailable the source isn't sent, so the clock shows `--` for it rather than a sum that reads too low (a switch lets it add up the rest instead).
- **Units are detected.** W, kW or MW are converted by itself.
- **Grid and battery signs.** It takes either one signed grid sensor, or separate import and export sensors, with a switch to flip the sign if yours is the other way round (the same for the battery).
- **Sends every 15 seconds to 2 minutes,** as you choose, and once when Home Assistant starts.
- **Sources you leave empty** are sent as `null` (switchable), so their zones disappear at once. A sensor that is `unavailable` is skipped, so the clock shows `--` for it once the stale time passes instead of a wrong number.

The live panel and the Now and Flow pages use **power** sensors (W or kW). For the **Today** and **Home** pages, use energy sensors that **start again at midnight**. If yours are cumulative (the ones the Energy dashboard uses), create a daily **Utility Meter** helper for each one (Settings → Devices & services → Helpers → Create helper → Utility Meter, source sensor = your cumulative sensor, meter reset cycle = **Daily**) and give those to the blueprint. Without the totals, the Today and Home pages are simply skipped.

<details>
<summary>Plain YAML, without the blueprint</summary>

It takes one sensor per source; for solar through several breakers, first add them up with a **Sensor group** helper of type *Sum* (Settings → Devices & services → Helpers) and use that. Create an automation (Settings → Automations → Create → Edit in YAML) and put your own sensor entity ids at the top of the payload template. Delete or empty the line of any source you don't have (for example no battery: leave out `batt_pct` and `batt_w`). Sensors that are in kW: replace `_w` with `_kw` in the matching `dict(...)` call.

```yaml
alias: Nextube energy panel
mode: single
trigger:
  - platform: time_pattern
    seconds: "/30"                       # every 30 seconds
  - platform: homeassistant
    event: start
action:
  - service: mqtt.publish
    data:
      topic: nextube/nextube-remaster/energy/set      # nextube/<hostname>/energy/set
      retain: true
      payload: >-
        {%- set grid  = 'sensor.grid_power' -%}            {# watts, import positive; leave out or set to '' if you have none #}
        {%- set solar = 'sensor.solar_power' -%}           {# watts, production #}
        {%- set home  = 'sensor.home_power' -%}            {# watts; optional, the clock works it out if missing #}
        {%- set batt_pct = 'sensor.battery_level' -%}      {# percent #}
        {%- set batt_w   = 'sensor.battery_power' -%}      {# watts, charging positive #}
        {%- set d = {"max_age_min": 5, "ts": now().timestamp() | int} -%}
        {%- if grid  and is_number(states(grid))  -%}{%- set d = dict(d, grid_w=states(grid)|float) -%}{%- endif -%}
        {%- if solar and is_number(states(solar)) -%}{%- set d = dict(d, solar_w=states(solar)|float) -%}{%- endif -%}
        {%- if home  and is_number(states(home))  -%}{%- set d = dict(d, home_w=states(home)|float) -%}{%- endif -%}
        {%- if batt_pct and is_number(states(batt_pct)) -%}{%- set d = dict(d, battery_pct=states(batt_pct)|float) -%}{%- endif -%}
        {%- if batt_w   and is_number(states(batt_w))   -%}{%- set d = dict(d, battery_w=states(batt_w)|float) -%}{%- endif -%}
        {{ d | to_json }}
```

To send over REST instead, replace the `mqtt.publish` action with `rest_command.nextube_energy` (see [If you can't use MQTT](#if-you-cant-use-mqtt-rest)) and pass the same text as its `payload`.

</details>

## Sending data from Home Assistant (blueprints)

Two Home Assistant **blueprints** do the sending for you. A blueprint is a ready-made automation: you import it once, pick your own sensors from lists, and there is no YAML to write.

| Blueprint | Feeds the clock's | File |
|---|---|---|
| **Nextube weather** | External weather source and the [Station panel](#station-panel) | `helpers/home_assistant/nextube_weather.yaml` |
| **Nextube energy panel** | [Energy panel and Energy mode](#energy-panel) | `helpers/home_assistant/nextube_energy_panel.yaml` |

### Blueprint setup

The same four steps for either blueprint. They send over **MQTT**, which needs nothing extra in Home Assistant's configuration files.

1. **On the clock, turn MQTT on** (**Connections → Home Assistant MQTT**: tick Enable and enter the same broker Home Assistant uses; reboot). Note the clock's hostname (Connections → WiFi; the default is `nextube-remaster`).
2. **Import the blueprint** in Home Assistant: Settings → Automations & Scenes → Blueprints → **Import Blueprint**, and paste its address:
   - Weather: `https://github.com/MrToast99/Nextube-Remaster/blob/main/helpers/home_assistant/nextube_weather.yaml`
   - Energy: `https://github.com/MrToast99/Nextube-Remaster/blob/main/helpers/home_assistant/nextube_energy_panel.yaml`
3. **Create the automation:** Blueprints → the Nextube blueprint → **Create automation**. Pick the sensors you have and leave the rest empty. Leave **How to send** on *MQTT*. If your hostname isn't `nextube-remaster`, change the **MQTT topic** to `nextube/<hostname>/weather/set` (weather) or `nextube/<hostname>/energy/set` (energy). Save.
4. **On the clock, switch the feature on:**
   - Weather: **Modes → Weather → Enable weather**, then set **Source** to **External** and save.
   - Energy: **Modes → Enabled Modes → Energy** (then pick its pages in the **Energy** card), and/or **Appearance → Clock face** (Time Format **24H Custom**) → tick **Energy** for tube 5 or 6.

The values appear within a minute. The messages are retained and carry a timestamp, so after a clock reboot it gets its last values straight away, and a message older than 10 minutes is ignored.

**The weather blueprint** takes temperature, humidity, pressure, wind speed, gust, wind direction and rain today (all optional), and a weather entity for the icon and condition. It reads each sensor's unit (°C/°F, hPa/kPa/inHg, km/h/mph/m/s/knots, mm/in) and converts it, sends your Home Assistant location for the sunrise and sunset panel, and skips a sensor that is `unavailable`. Sending every 1 to 15 minutes, as you choose.

**The energy blueprint** is described in [Energy panel → Home Assistant setup](#home-assistant-setup).

### If you can't use MQTT: REST

Both blueprints can send over HTTP instead. Home Assistant has no built-in "send an HTTP request" action, so add a REST command once in `configuration.yaml` (then restart Home Assistant or reload the REST commands), and set the blueprint's **How to send** to *REST command* with that command's name:

```yaml
rest_command:
  nextube_weather:
    url: "http://nextube-remaster.local/api/weather"   # or the clock's IP address
    method: POST
    content_type: "application/json"
    # headers:                                          # only if you set an admin password
    #   Authorization: "Bearer YOUR_TOKEN"
    payload: "{{ payload }}"
    timeout: 5
  nextube_energy:
    url: "http://nextube-remaster.local/api/energy"
    method: POST
    content_type: "application/json"
    payload: "{{ payload }}"
    timeout: 5
```

With REST the clock shows `--` after a reboot until the next push arrives. With more than one clock, add a command per clock and give each automation its own.

### Nothing shows up?

- The clock's Connections page should show MQTT connected, and the topic must use the clock's hostname exactly.
- Weather only takes pushed data when **Source** is **External**.
- A message whose timestamp is more than 10 minutes off the clock's own time is ignored, so check that Home Assistant and the clock both have the right time.
- Not using a blueprint? The plain-YAML versions are under [Energy panel](#home-assistant-setup) and [Data in over MQTT](#data-in-over-mqtt).

## NTP & Clock Accuracy

The Nextube synchronises its system clock from NTP servers immediately on WiFi connect, then once per hour. Between syncs, accuracy depends on the active **Time Discipline Mode**.

### How synchronisation works

On each hourly NTP sync the firmware:

1. Measures how far the ESP32 internal clock has drifted against the NTP timestamp.
2. Hard-sets or gradually slews the clock depending on the active discipline mode and the magnitude of drift.
3. Writes the **rounded NTP second** to the PCF8563 RTC so the battery-backed time survives a power cycle. The write rounds to the nearest second (not truncates), eliminating the 0–1 s systematic bias truncation would otherwise introduce.

### Time discipline modes

| Mode | Name | How it works | Typical accuracy between NTP syncs |
|---|---|---|---|
| **0** | Off | Clock set exactly to NTP each hour; no correction applied between syncs | ESP32 XTAL drift — typically 100–350 ppm (360–1260 ms/hr, erratic) |
| **1** | ESP Rate | Learns the ESP32 XTAL drift rate via an exponential moving average and pre-compensates continuously using `adjtime()` | ~10–50 ms/hr depending on XTAL stability |
| **2** | PCF8563 Slave *(default)* | Every minute, reads the PCF8563 RTC and applies a small `adjtime()` nudge to keep the system clock aligned with the RTC crystal | ~1–2 ms steady-state; one-off ≤0.5 s realignment immediately after each NTP sync |

**Mode 2 is the default and recommended setting.** The PCF8563's crystal is far more stable than the ESP32's internal XTAL oscillator — in testing the PCF8563 shows ~0 ppm drift per hour while the ESP32 XTAL varies between 112–337 ppm (erratic, not temperature-correlated). PCF slave mode delivers ~1 ms steady-state clock accuracy on the physical tubes at the cost of one I²C read per minute.

### NTP sync log

At each NTP sync a single line is emitted at `INFO` level on the `ntp` tag:

**Mode 2 — PCF slave (default):**
```
ntp: NTP sync: XTAL (ESP) would have been +1048 ms — PCF (RTC) kept <=4 ms between syncs
```

The first number is how far the ESP32 crystal's free-running timebase drifted since the last sync — what the clock *would have been* without discipline (the actual clock was held by the PCF every minute). The number after the dash is the worst single-minute error the PCF slave saw over the past hour.

**Mode 0 — off, small drift (gradual slew):**
```
ntp: NTP sync: slewing +12 ms (~7 min)
```

**Mode 0 — off, large drift (hard set):**
```
ntp: NTP sync: +1048 ms corrected
```

Per-minute PCF corrections are silent at `INFO` level; set the `ntp` tag to `DEBUG` to see each individual tick correction.

---

## Social Media Counters

Five platforms are supported. Tube 0 shows the platform icon; tubes 1–5 show the follower/subscriber count with K/M scaling (e.g. 1 230 000 → `1230 K`).

| Platform | Fetch method | Relay required? |
|---|---|---|
| **YouTube** | Direct fetch **or** via local relay | Optional (relay strongly recommended — direct ESP32 fetches are often bot-blocked) |
| **Bilibili** | Direct unofficial API | No |
| **Instagram** | Direct unofficial public-profile API **or** via local relay | **Recommended (default)** — Instagram increasingly blocks direct ESP32 fetches outright, regardless of the exact request sent |
| **TikTok** | Via local relay | **Yes** — TikTok's JS fingerprinting blocks direct device fetches |
| **Mastodon** | Direct Mastodon instance API | No |

Configure all platforms under **Modes → Social Media Counters** in the web UI.

### Optional API Keys

By default all platforms use unofficial or keyless fetch methods. Official API keys are optional but improve reliability and are less likely to be rate-limited or blocked.

| Platform | Field | Where to get a key |
|---|---|---|
| **YouTube** | `YouTube API Key` | [Google Cloud Console — YouTube Data API v3](https://console.cloud.google.com/apis/library/youtube.googleapis.com) — free quota is 10 000 units/day; a single subscriber-count lookup costs 1 unit. Create a project → Enable the API → Credentials → API Key. |
| **TikTok** | `TikTok Research API Key` | [TikTok for Developers — Research API](https://developers.tiktok.com/products/research-api/) — requires a developer account and application approval. Use a bearer token from the approved app. If no key is set, the relay's browser-based method is used instead. |

Both keys are entirely optional. Leave the field blank to use the default keyless method.

**Master switch (`Enable`)** — turning it off or on takes effect on the next poll cycle; no restart needed. All social counter platforms (including YouTube/Bilibili) are **disabled by default** — enable whichever you use and save. Polling only happens while the master switch and at least one platform are both enabled.

**Polling interval** — applies to all platforms. Preset buttons: 5 m, 10 m, 30 m, 1 h, 6 h, 12 h, 24 h. Default is **1 hour**. Minimum 5 minutes. Changes take effect after the current sleep expires — no restart needed.

### Local Relay (`social_relay.py`)

> [!TIP]
> **Do you need the relay?**
> - **No interest in social counters** — skip this section entirely. The relay is not required for any other feature.
> - **YouTube with an API key** — skip the relay. Enter your [YouTube Data API v3](https://console.cloud.google.com/apis/library/youtube.googleapis.com) key in the web UI and the device fetches counts directly.
> - **TikTok** — the relay is required. TikTok's bot detection blocks direct ESP32 fetches entirely.
> - **YouTube without an API key, or Instagram** — the relay is strongly recommended. Instagram increasingly rejects direct device requests outright regardless of settings; YouTube without a key is also often blocked. Run the relay on any PC on the same network.
> - **Mastodon / Bilibili** — no relay needed; these platforms are fetched directly from the device.

`helpers/social_relay/social_relay.py` is a lightweight Python HTTP proxy that runs on any PC on the same network as the Nextube. It fetches YouTube, TikTok, and Instagram counts using a real Chromium browser (Playwright), bypassing bot-detection checks that block the ESP32's plain HTTP client, then serves the result as simple JSON at `http://<relay-host>:8888/`.

#### Quick start

```bash
python helpers/social_relay/social_relay.py
```

> **Firewall note:** The relay listens on port **8888**. If your machine's firewall prompts you when the script first starts, allow access for Python on your **private/home network**. Without this the Nextube cannot reach the relay. On Windows, Defender Firewall will show a pop-up the first time — click *Allow access*. On macOS, accept the incoming-connection prompt. On Linux, allow the port with e.g. `sudo ufw allow 8888/tcp`.

**All dependencies are installed automatically on first run** — no `pip install` step needed. The script detects missing packages at startup and installs them:

- `playwright` (the browser automation library)
- Chromium browser binary (`playwright install chromium`)
- `playwright-stealth` (suppresses headless-browser fingerprint signals)

On subsequent runs the packages are already present and startup is instant.

#### What gets installed

| Package | Purpose |
|---|---|
| `playwright>=1.40` | Chromium browser control |
| `playwright-stealth>=1.0.6` | Patches ~12 browser signals (navigator.webdriver, WebGL vendor, plugin arrays, etc.) that TikTok, Instagram, and YouTube use to detect automation |

To install manually instead (e.g. in a virtual environment):

```bash
pip install playwright playwright-stealth
playwright install chromium
```

#### Routes

| Route | Returns |
|---|---|
| `GET /youtube?channel=<id>` | `{"subscribers": 12345}` |
| `GET /tiktok?user=<username>` | `{"followers": 12345}` |
| `GET /instagram?user=<username>` | `{"followers": 12345}` |
| `GET /health` | `OK` |

#### YouTube channel identifier

The relay accepts any of these formats in the `channel=` parameter:

| Format | Example | URL built |
|---|---|---|
| Channel ID | `UCvFu9z6btYUaK3PEtsg6zoA` | `youtube.com/channel/UC…` |
| Handle with `@` | `@MrToast99` | `youtube.com/@MrToast99` |
| Bare handle | `mrtoast99` | `youtube.com/@mrtoast99` |

Find a channel ID in the channel URL or via `youtube.com/@handle/about`.

#### Fetch strategy

All three platforms use the same layered fallback:

1. **Playwright/Chromium** — real browser with stealth patches; passes TLS fingerprinting and JS bot-detection checks. Primary method.
2. **curl** — correct OS TLS fingerprint; no JS execution. Fallback for TikTok and Instagram.
3. **urllib** — pure Python; may be WAF-blocked. Last resort.

Results are cached for 5 minutes. The ESP32 HTTP timeout for relay requests is 45 seconds, giving Playwright time to launch Chromium on cold start.

#### Configuring the relay host

1. Start the relay — it prints the relay address on startup, e.g. `http://192.168.1.50:8888`
2. Open the Nextube web UI → **Modes → Social Media Counters**
3. Enter the IP address (without port) in **Relay host**
4. Save

The relay must be running whenever the device polls. It does not need to be running continuously — the Nextube caches the last received count and only re-fetches on the next polling interval.

## Home Assistant MQTT

The Nextube can connect to a Home Assistant MQTT broker and register itself automatically via **MQTT auto-discovery** — no manual HA entity configuration needed.

### What gets exposed

| Entity | HA domain | Group | What it does |
|---|---|---|---|
| **Nextube Temperature** | `sensor` | Always | SHT30 temperature in °C, updated every 60 s |
| **Nextube Humidity** | `sensor` | Always | SHT30 relative humidity %, updated every 60 s |
| **Nextube Air Quality** | `sensor` | Always | Outdoor AQI (US or European per the panel's scale setting) from Open-Meteo, updated every 60 s |
| **Nextube Next Precipitation** | `sensor` | Always | `rain`, `snow` or `none`: the first wet spell in the next 24 hours (Open-Meteo hourly forecast) |
| **Nextube Next Precipitation In** | `sensor` | Always | Minutes until that spell starts (0 when it is already wet; unknown when none is forecast) |
| **Nextube Next Precipitation Amount** | `sensor` | Always | Heaviest hour of that spell, in mm/h |
| **Nextube Mode** | `select` | Always | Read and set the active display mode (Clock, Weather, Energy, YouTube, …) |
| **Nextube Display** | `switch` | Always | Turn the backlight ON or OFF (same as the middle touch button). The accent LEDs follow it only when **Turn LEDs off while the tubes are off** is enabled. Switching it **OFF** is remembered across a power cut, so a night-time automation is not undone by a power blip: the tubes stay off until Home Assistant turns them on or you tap the middle button. Tap or timer changes are not saved. |
| **Nextube LCD Brightness** | `number` | Always | LCD brightness 0–100 slider. Shows the brightness actually in use; during the Night Mode window it reads and sets the night brightness, otherwise the daytime one. Reads 0 while the display is off. |
| **Nextube LED Brightness** | `number` | Always | Accent LED (rear glow) brightness 0–100 slider. Same night/day behavior as LCD Brightness. Reads 0 while LED mode is Off (except Spectrum mode's custom glow, which stays lit), and while the tubes are off with **Turn LEDs off while the tubes are off** enabled. |
| **Nextube LED Mode** | `select` | Always | Accent LED effect. Options (exact values for automations): `Static`, `Breath`, `Rainbow`, `Off`, `WLED` (= WLED Controller in the web UI), `SunMoon` (= Follow Sun/Moon). `WLED` is only offered when WLED Sync is enabled and the device has been rebooted since. |
| **Nextube Ticker** | `text` | Always | Scrolling message ticker — type any text and press Enter to display it across all 6 tubes |
| **Nextube Ticker Speed** | `number` | Always | Marquee scroll speed slider, 1–20 px per tick (higher = faster). RAM-only; resets to 4 on reboot |
| **Nextube Ticker Sound** | `switch` | Always | Enable/disable the chime played on each incoming ticker message |
| **Nextube XTAL Drift** | `sensor` | Clock telemetry *(default off)* | Signed ms the ESP32 crystal would have drifted without NTP discipline; retained, updated each NTP sync |
| **Nextube RTC Max Error** | `sensor` | Clock telemetry *(default off)* | Worst single-minute clock error (ms) the PCF8563 discipline saw since the last sync; PCF slave mode only |
| **Nextube RSSI** | `sensor` | Device health *(default off)* | WiFi signal strength in dBm; updated every 60 s |
| **Nextube Free Heap** | `sensor` | Device health *(default off)* | Free heap bytes; updated every 60 s |
| **Nextube Uptime** | `sensor` | Device health *(default off)* | Device uptime in minutes; updated every 60 s |
| **Button press** (left / middle / right) | `device_automation` | Button presses *(default off)* | HA device-trigger fired on each capacitive touch press; usable in HA automations (e.g. "left button → toggle bedroom lights") |

### Setup

1. Make sure your Home Assistant instance has an MQTT broker running (the built-in **Mosquitto** add-on works). Plain `mqtt://` (no TLS) is used.
2. Open the Nextube web UI → **Connections → Home Assistant MQTT**.
3. Check **Enable** (restart required).
4. Enter your broker's **Broker** hostname or IP address (e.g. `homeassistant.local` or `192.168.1.x`).
5. Set **Port** (default `1883`).
6. Fill in **Username** and **Password** if your broker requires authentication; leave blank for anonymous access.
7. Leave **Publish HA auto-discovery payloads** checked (recommended).
8. Optionally enable extra publishing groups: **Clock telemetry** (NTP sync drift sensors — off by default), **Device health** (RSSI / heap / uptime sensors, 60 s interval — off by default), **Button presses** (touch events as HA device-automation triggers — off by default). New entity groups appear after the next broker reconnect or reboot.
9. Click **Save**, then reboot the device (**System → Danger Zone → Reboot Device**).

After reboot HA will show a new **Nextube** device under **Settings → Devices & Services → MQTT** within a few seconds of the device connecting.

### MQTT topics

All topics use the device hostname (default `nextube-remaster`, configurable in **Network Settings**) as the unique ID.

| Direction | Topic | Payload |
|---|---|---|
| Publish | `nextube/<hostname>/sensor/temperature/state` | `{"temperature": 21.4}` |
| Publish | `nextube/<hostname>/sensor/humidity/state` | `{"humidity": 55.1}` |
| Publish | `nextube/<hostname>/mode/state` | `Clock` (plain string) |
| **Subscribe** | `nextube/<hostname>/mode/set` | `Weather` (mode name) |
| Publish | `nextube/<hostname>/display/state` | `ON` or `OFF` |
| **Subscribe** | `nextube/<hostname>/display/set` | `ON` or `OFF` |
| Publish | `nextube/<hostname>/brightness/state` | `75` (integer 0–100) |
| **Subscribe** | `nextube/<hostname>/brightness/set` | `75` (integer 0–100) |
| Publish | `nextube/<hostname>/led_brightness/state` | `60` (integer 0–100) |
| **Subscribe** | `nextube/<hostname>/led_brightness/set` | `60` (integer 0–100) |
| Publish | `nextube/<hostname>/led_mode/state` | `Breath` (`Static`/`Breath`/`Rainbow`/`Off`/`WLED`/`SunMoon`) |
| **Subscribe** | `nextube/<hostname>/led_mode/set` | Same 6 values as above |
| Publish | `nextube/<hostname>/ticker/state` | Current ticker text, or `""` when cleared |
| **Subscribe** | `nextube/<hostname>/ticker/set` | UTF-8 string ≤ 255 chars; empty payload = cancel |
| Publish | `nextube/<hostname>/ticker_speed/state` | `4` (integer 1–20, px per tick) |
| **Subscribe** | `nextube/<hostname>/ticker_speed/set` | `4` (integer 1–20; clamped, echoed back) |
| Publish | `nextube/<hostname>/ticker_sound/state` | `ON` / `OFF` — chime on ticker text |
| **Subscribe** | `nextube/<hostname>/ticker_sound/set` | `ON` / `OFF` — persisted to config |
| **Subscribe** | `nextube/<hostname>/energy/set` | Energy data JSON, same as `POST /api/energy` (see [Data in over MQTT](#data-in-over-mqtt)) |
| **Subscribe** | `nextube/<hostname>/weather/set` | Weather data JSON, same as `POST /api/weather` (External source) |
| Publish | `nextube/<hostname>/ntp/xtal_drift/state` | Signed ms the free-running ESP crystal drifted since the previous NTP sync (retained; updated per sync) |
| Publish | `nextube/<hostname>/ntp/rtc_err/state` | Worst single-minute clock error (ms) the PCF8563 discipline allowed since the previous sync (retained; PCF-slave mode only) |
| Publish | `nextube/<hostname>/health/state` | *(optional group)* `{"rssi":-53,"heap":51234,"uptime_min":185}` every 60 s |
| Publish | `nextube/<hostname>/button/state` | *(optional group)* `left` / `middle` / `right` on each touch press |
| Publish | `nextube/<hostname>/update/state` | `ON` or `OFF` (retained) — a newer firmware release is available |
| Publish | `nextube/<hostname>/update/latest_version/state` | `1.18.0` (retained) — latest release tag found |
| Publish | `homeassistant/sensor/<hostname>_temp/config` | HA discovery JSON (retained) |
| Publish | `homeassistant/sensor/<hostname>_hum/config` | HA discovery JSON (retained) |
| Publish | `homeassistant/select/<hostname>_mode/config` | HA discovery JSON (retained) |
| Publish | `homeassistant/switch/<hostname>_display/config` | HA discovery JSON (retained) |
| Publish | `homeassistant/number/<hostname>_brightness/config` | HA discovery JSON (retained) |
| Publish | `homeassistant/number/<hostname>_led_brightness/config` | HA discovery JSON (retained) |
| Publish | `homeassistant/select/<hostname>_led_mode/config` | HA discovery JSON (retained) |
| Publish | `homeassistant/text/<hostname>_ticker/config` | HA discovery JSON (retained) |
| Publish | `homeassistant/number/<hostname>_ticker_speed/config` | HA discovery JSON (retained) |
| Publish | `homeassistant/switch/<hostname>_ticker_sound/config` | HA discovery JSON (retained) |
| Publish | `homeassistant/sensor/<hostname>_xtal_drift/config` | HA discovery JSON (retained) |
| Publish | `homeassistant/sensor/<hostname>_rtc_err/config` | HA discovery JSON (retained) |
| Publish | `homeassistant/binary_sensor/<hostname>_update/config` | HA discovery JSON (retained) |
| Publish | `homeassistant/sensor/<hostname>_update_ver/config` | HA discovery JSON (retained) |
| Publish | `homeassistant/sensor/<hostname>_{rssi,heap,uptime}/config` | HA discovery JSON (retained; health group only) |
| Publish | `homeassistant/device_automation/<hostname>_btn_{left,middle,right}/config` | HA device-trigger discovery (retained; buttons group only) |

### Data in over MQTT

Home Assistant can **push weather and energy data to the clock over MQTT**, with the same JSON as `POST /api/weather` and `POST /api/energy` (every field and rule in [External weather](#external-weather-push-your-own-data) and the [Energy panel](#energy-panel) applies). The two [blueprints](#sending-data-from-home-assistant-blueprints) set this up from the Home Assistant UI; this section is the detail behind them. It needs MQTT enabled on the clock; no REST command or token is involved.

| Direction | Topic | Payload |
|---|---|---|
| **Subscribe** | `nextube/<hostname>/energy/set` | The `POST /api/energy` JSON, e.g. `{"grid_w":-1200,"solar_w":3400,"battery_pct":78,"ts":1795000000}` |
| **Subscribe** | `nextube/<hostname>/weather/set` | The `POST /api/weather` JSON, e.g. `{"temp_c":15.3,"humidity":65,"pressure_hpa":1013.2,"wind_dir_deg":315,"ts":1795000000}` |

- **Retained messages are fine, with a timestamp.** Add `"ts"` (epoch seconds) to the payload and the clock ignores a message older than 10 minutes, so a retained message from before a long outage does not look fresh when the clock reconnects. Without `ts` a retained message is accepted as if it had just arrived.
- **Size:** a message up to about 3 KB is accepted (a weather push with the 24-hour outlook is about 1 KB). Larger ones are ignored with a log line.
- For weather the External source must be selected (**Modes → Weather → Source → External**), exactly as for the HTTP push.

Without the weather blueprint, a plain automation using the built-in `mqtt.publish` action:

```yaml
alias: Nextube weather
trigger:
  - platform: time_pattern
    minutes: "/5"
action:
  - service: mqtt.publish
    data:
      topic: nextube/nextube-remaster/weather/set     # nextube/<hostname>/weather/set
      retain: true
      payload: >-
        {{ {
          'ts': now().timestamp() | int,
          'temp_c': states('sensor.outdoor_temperature') | float,
          'humidity': states('sensor.outdoor_humidity') | float,
          'pressure_hpa': states('sensor.outdoor_pressure') | float,
          'wind_kph': states('sensor.wind_speed') | float,
          'wind_dir_deg': states('sensor.wind_bearing') | float,
          'rain_today_mm': states('sensor.rain_today') | float,
          'max_age_min': 20
        } | to_json }}
```

Use only the entities you have; leave a line out and that field simply keeps its value (or `--` after `max_age_min`). A sensor that is `unavailable` makes `| float` fail, which is one reason the blueprint is the easier route (it skips such a sensor).

### Notes

- **Boot-time gate** — MQTT is only started if both **Enable** is checked *and* a broker address is set. Disabling MQTT frees the task stack and stops all polling — useful if you don't use Home Assistant.
- **Optional publishing groups** — three checkboxes under **Connections → Home Assistant MQTT** control extra telemetry: **Clock telemetry** (XTAL drift + RTC max error per NTP sync; default off), **Device health** (WiFi RSSI / free heap / uptime sensors every 60 s; default off), and **Button presses** (touch events as HA device triggers, usable in automations — e.g. "left button → toggle the bedroom lights"; default off). Publishing toggles take effect immediately; HA *entities* for a newly enabled group appear after the next broker reconnect or reboot.
- **Restart required** — changes to MQTT settings take effect after a reboot (unlike the weather and social counter master switches, which apply live).
- **Reconnection** — the MQTT client reconnects automatically on broker restart or network interruption with a 5 s backoff. Discovery payloads are republished on every reconnect so entities reappear after a broker wipe.
- **TLS** — the current implementation uses plain `mqtt://`. If you need TLS, a reverse-proxy (e.g. nginx with stream passthrough) in front of Mosquitto is the simplest workaround for now.
- **Multiple devices** — each Nextube uses its hostname as the unique ID. Give each device a different hostname in **Network Settings** to avoid topic collisions.
- **Update check runs on-device** — independent of MQTT and of whether the web UI is ever open, the firmware itself checks GitHub for a newer release once on boot and every 24 hours after, entirely on its own. `Nextube Update Available` and `Nextube Latest Version` simply report that check's result over MQTT. This is on by default.

### Ticker

Publish any UTF-8 string to `nextube/<hostname>/ticker/set` to display a scrolling marquee across all 6 LCD tubes:

```
mosquitto_pub -h <broker> -t "nextube/nextube-remaster/ticker/set" -m "Good morning! Motion detected."
```

| Behaviour | Detail |
|---|---|
| **Scroll speed** | Default 4 px per 200 ms tick → 20 px/s on screen. Adjustable 1–20 via the **Nextube Ticker Speed** number entity (or `ticker_speed/set`). At the default, a typical 15-character message (~600 px wide, rendered double size) scrolls for about 75 seconds. RAM-only — resets to 4 on reboot. |
| **Cancel** | Publish an empty payload to `ticker/set` — the display returns to the previous mode immediately. |
| **New message while scrolling** | The current scroll stops and the new message starts from the right edge. |
| **Font** | `u8g2_font_logisoso28_tf` rendered with 2× pixel scaling (effective ~56 px) — full Latin character set including accented glyphs (é á ö ü ñ etc.). |
| **Background** | All tubes are blanked to solid black for the duration of the scroll, so the marquee shows on a clean background regardless of the previous mode. |
| **Color** | Matches the currently loaded theme's digit color. |
| **Mode rotation** | Paused for the duration of the ticker; resumes when the text finishes scrolling. |
| **Not persistent** | Ticker text is RAM-only; clears on device reboot. |
| **Notification sound** | Optional (off by default): when **Ticker Sound** is enabled, each non-empty `ticker/set` plays the configured sound file (default `/spiffs/audio/bell.wav`, changeable under **Device → Audio Settings → Ticker Notification Sound**). Toggle via the HA **Nextube Ticker Sound** switch, `ticker_sound/set`, or the web UI; persists across reboots. Requires **audio output** enabled in device settings. |
| **Requires MQTT** | Ticker is only available when Home Assistant MQTT integration is enabled. |

In Home Assistant, the **Nextube Ticker** appears as a `text` entity on the Nextube device card — type your message and press Enter. The **Nextube XTAL Drift** and **Nextube RTC Max Error** telemetry sensors update after every NTP sync, giving graphable long-term history of the crystal's drift and the RTC discipline's hold accuracy.

## Follow Sun/Moon LED Mode

The accent LEDs can track the sun during the day and the moon at night instead of running a fixed animation. Select **Follow Sun/Moon** under **Appearance → LED Accent Lighting**. The LEDs are mostly off — only the tube(s) nearest the sun/moon's current position across the sky glow, fading smoothly as it passes between two adjacent tubes (e.g. the sun sitting exactly between tube 2 and tube 3 lights both at half intensity; as it drifts toward tube 3, tube 2 fades out while tube 3 brightens). Sun and moon each get their own configurable color. The moon default (pale blue-white), while tThe sun default is a saturated warm yellow tuned for the LEDs specifically,.

Position is computed from the same real geocoded sunrise/sunset the WeatherLive theme uses (see [Time-of-day sky](#weatherlive-theme)), independently of which clock face is actually selected — Follow Sun/Moon LEDs work with any theme. Set a location under **Modes → Weather** for accurate timing; without one, a fixed 6 AM–7 PM approximation is used instead. Moon position (and whether it's visible at all — it isn't shown near new moon) uses the same phase-based approximation as WeatherLive's on-screen moon, not a precise lunar-position calculation.

### Notes

| Behaviour | Detail |
|---|---|
| **Update rate** | Recomputed every 5 s — plenty responsive for a value that moves across the sky over hours, without the RMT burst overhead of a fast animation mode. |
| **Brightness** | Respects the normal LED Brightness and Night Brightness sliders like every other accent mode — no separate brightness setting. |
| **No location, no weather** | Falls back to a fixed 6 AM–7 PM sun window; the moon's window is still derived from that fallback and its phase. |
| **Takes effect immediately** | No reboot needed — like Static/Breath/Rainbow, switching to or from Follow Sun/Moon applies on the next tick after Save. |

---

## WLED Sync

The accent LEDs can mirror a WLED-controlled LED strip on your LAN in real time. When enabled, Nextube listens on the WLED UDP Notifier broadcast port and applies the primary color + brightness to all 6 WS2812B accent LEDs whenever WLED changes state — no target IP or extra configuration on the WLED side.

The **Spectrum mode LCD bars** can also follow the WLED primary color: enable **Follow WLED primary color** next to the LCD Bar Color picker in Spectrum settings. The bars track WLED live (changing the WLED color recolors the bars within a second) and fall back to the configured fixed color whenever no WLED data is available — sync disabled, no packet received yet, the strip turned off, or a palette effect that leaves WLED's primary color black.

### Setup (Nextube side)

1. Open **Connections → WLED Sync**.
2. Check **Enable** and optionally change the UDP port (default **21324**).
3. Click **Save**, then reboot the device.

### Setup (WLED side)

In the WLED app: **Config → Sync interfaces → UDP Sync → Send on direct change ✓**. That's all — WLED broadcasts to `255.255.255.255` (LAN subnet), so no Nextube IP is needed.

### Notes

| Behaviour | Detail |
|---|---|
| **Color fidelity** | Solid effects: the exact solid color is mirrored. Single-color animations (Breath, Chase, Blink, etc.): the configured primary color is shown statically — WLED UDP Notifier sends state, not per-frame pixel data. Palette-based animations (Rainbow, Fire, Ocean, Color Cycle, etc.): Nextube runs its own rainbow animation, because these effects don't publish a meaningful primary color in the sync packet. |
| **WLED offline** | Nextube holds the last received color indefinitely — no crash, no fallback to black. |
| **First boot** | Before any packet is received `wled_sync_get()` returns false → the accent LEDs run their normal config-driven effect (Static/Breath/Rainbow/Off). No delay or dark flash. |
| **Boot-time gate** | The UDP listener task is only created if **Enable** is checked at boot. Restart required after toggling. |
| **No TLS / HTTP** | Pure UDP receive — no `tls_sem` contention. Stack 3 KB, Core 0, priority 3. |

---

## Themes

### Built-in Themes

Six image themes ship pre-loaded in LittleFS with every firmware image (plus the built-in WeatherLive, DotMatrix and Segments themes, which are drawn by the firmware). More can be downloaded from the [Theme Manager](#downloadable-theme-packs). Select them from **Appearance → Theme** in the web UI; the dropdown is populated at runtime by scanning `/images/themes/` — any theme you upload appears there automatically.

| Theme | Style |
|---|---|
| **Nixie** *(default)* | Warm amber Nixie-tube glyphs on a dark background — replicates classic neon vacuum tubes |
| **DarkSlate** | Cool slate-blue digits on near-black — modern minimalist |
| **FlipClock** | Split-flap flip animation — simulates the mechanical split-flap display |
| **NotionRain** | Dark rain-effect styling |
| **RetroPaper** | Off-white paper tone — old VFD or e-ink feel |
| **WireMesh** | Wireframe outlined glyphs — technical circuit-board aesthetic |

Available as optional downloads in the Theme Manager (not built into the firmware): **Formula1** (high-contrast racing-style segmented digits), **GlitchGR** (green-on-dark with glitch-art distortion), **LightFuture** (light background, dark digits — inverted minimal look), the **Nixie** colour variants, and **NixieOY** under Legacy.

All built-in themes include the complete required asset set: digits, AMPM indicators, weather icons, WeekDate images, and info-panel assets. See [Adding a Custom Theme](#adding-a-custom-theme) to install your own.

**Theme rotation** — enable **Theme Rotation** under **Appearance** to auto-cycle through all or a curated selection of themes on a timer. See [Theme Rotation](#theme-rotation) for details.

### WeatherLive theme

**WeatherLive** is a built-in **procedural** theme (no JPEG assets) — selecting it in the theme dropdown replaces the digit artwork with a fully animated, real-time sky rendered on the fly across all six tubes. It tracks your actual location and weather:

- **Time-of-day sky** — a dithered gradient that shifts through night → dawn → day → dusk, keyed to the **real geocoded sunrise/sunset** (±55 min twilight windows), so day length follows the season and location.
- **Sun & moon arc** — the sun arcs from sunrise to sunset; at night a moon traces the same path with the **true lunar phase** (crescent → gibbous → full) and position.
- **Twinkling stars** at night, fading in/out through twilight.
- **Weather-driven** drifting clouds, wind-blown rain/snow, and lightning flashes on thunderstorms (which also flash the LED ring when the weather-event LED override is on). Driven by the same weather data as the rest of the firmware (online source or your `POST /api/weather`).
- **Info panel(s)** on tube 5/6 honouring the **24H Custom** dual-tube layout: Day + Date (localised month abbreviation), current temperature over today's Hi/Lo range bar, and Sunrise/Sunset. When a **Custom Face** TTF font is selected the temperature, Hi/Lo, and other panel text are rendered with that font; the Hi/Lo range track, current-temperature marker, and humidity teardrop all honour the shadow setting from **Appearance → Theme**.

**Settings:** when WeatherLive is selected, a **WeatherLive scene** dropdown appears under the theme picker:
- **Realtime (animated)** — re-renders every tick (~20 Hz) for smooth motion.
- **Static (updates ~10 min)** — a still snapshot redrawn only on clock/data changes (near-zero CPU).

**Night color set:** because the sky darkens dramatically at night, a color set tuned for the day sky can be illegible after dark (and vice versa). Enable **Night color set** under **Appearance → Theme** to configure a second Font color / Digit color / Shadow set that the clock **crossfades to through twilight**, tracking the scene's real geocoded sunrise/sunset (the same signal that fades the stars in) — not the Night Brightness hour window. Colors blend smoothly over the ~55-minute twilight ramp; the shadow on/off flag flips once at mid-twilight. Only active while the WeatherLive sky is the background — static theme-image and Custom color/gradient backgrounds always use the day set. Tip: **WeatherLive Demo**'s accelerated 60-second day cycle previews the full crossfade in one minute.

**WeatherLive Demo** is a sibling theme that accelerates the day/night cycle (full day every 60 s) and auto-cycles every weather condition (10 s each) to preview the whole repertoire unattended.

Notes:
- WeatherLive renders a **subset** of the 24H Custom panels procedurally and **ignores** the Weather-icon and Pushed-image panels (those need JPEG assets / asset themes); in the web UI the Weather-icon panel option is hidden while WeatherLive is selected.
- In non-Clock modes (weather, follower counts, …) WeatherLive has no JPEG assets, so digits/symbols are drawn as procedural glyphs on a black background; the social-media platform logos still load from the built-in system assets.

### DotMatrix theme

**DotMatrix** is a second built-in **procedural** theme (no JPEG assets, like WeatherLive) — every glyph is drawn at runtime from a 7×14 dot grid, so the whole display reads like a classic scoreboard or departure-board panel instead of photo-realistic digit art.

**Settings:** when DotMatrix is selected, two color pickers appear under the theme picker:
- **Dot color (on)** — color of lit dots.
- **Dot color (off)** — color of unlit dots. Every cell in a glyph is always painted one or the other, never left transparent, so the display always shows a full lit/unlit grid rather than glyphs floating on black.

**Coverage:**
- Clock digits, AM/PM, colon/dot/minus, and the °C/°F unit mark all render from the dot-matrix font.
- Weather-condition icons (sun, clouds, rain, snow, …), the humidity and wind panel icons, and the sunrise/sunset icons are dedicated hand-drawn dot-matrix pictograms rather than JPEG art.
- **24H Custom info panels** (tube 5/6): weekdate, indoor/outdoor temperature & humidity, wind, air quality, and sunrise/sunset all render in this theme's blocky style, each panel sharing one consistent dot pitch across its elements (larger icons are drawn at a coarser sub-grid so they don't look mismatched against smaller text) over a tiled unlit-dot background instead of a black one.
- Wind speed is labelled **kph** (not km/h), **mph**, or **m/s**.
- The Outdoor Temperature panel shows a dot-matrix progress bar between today's low and high instead of the smooth gradient track used by other themes.
- Hi/Lo and sunrise/sunset icons always use the configured **dot color (on)** rather than the semantic red/blue or sun-crossing-horizon animation other themes use.
- This theme never applies drop shadows, regardless of the Custom Face shadow setting.

Unlike WeatherLive, DotMatrix does **not** hide the Weather Icon or Pushed Image panel options — Weather Icon uses the same dot-matrix condition pictograms as the other weather panels, and Pushed Image shows the raw pushed JPG/PNG as-is (unaffected by theme, same as any asset theme). In non-Clock modes (weather, follower counts, …) social-media platform logos still load from the built-in system assets; anything else with no dedicated dot-matrix glyph falls back to a plain unlit grid.

### Segments theme

**Segments** is a third built-in **procedural** theme (no JPEG assets, like WeatherLive/DotMatrix) — every glyph is drawn at runtime as a real 16-segment display character (the kind used on classic alphanumeric LED/VFD displays), each segment a hexagon tapering to a point at both ends rather than a blocky dot grid.

**Settings:** when Segments is selected, two color pickers appear under the theme picker:
- **Segment color (on)** — color of lit segments.
- **Segment color (off)** — color of unlit segments. Every one of a glyph's 16 segments is always painted one or the other, so the display always shows the full sleeping segment pattern rather than glyphs floating on black.

**Coverage:**
- Clock digits, AM/PM (shown as a plain **A**/**P**), colon/dot/minus, and the °C/°F unit mark all render from the segment font.
- Weather-condition icons, the humidity/wind/AQI panel icons, and platform logos have no segment-shaped equivalent — anything without a dedicated glyph falls back to the plain unlit segment pattern.
- **24H Custom info panels** (tube 5/6) are not yet segment-styled — they currently render with the same text rendering other asset themes use, over a black background.

### Custom Face

**Custom Face** layers a TrueType font over a background of your choosing. Configure it under **Appearance → Theme** (the Custom face settings).

| Setting | Description |
|---|---|
| **Background** | **WeatherLive (animated sky)** — the fully procedural animated sky described above; **Custom color / gradient** — a solid fill or gradient you configure yourself (see below); or any installed **theme name** — that theme's static background artwork with no animation. |
| **Digit font** | Any `.ttf` uploaded to `/fonts/` on the device, or **Logisoso (built-in)**. Click **↺** to refresh the list after uploading a new font. |
| **Info panel font** | The font for the labels and info panels (weather, date, Tube 5/6, the Station panel). **Same as digit font** (the default), **Logisoso (built-in)**, or any uploaded `.ttf`. Lets you keep a decorative clock font such as Kings and use a plainer one such as Roboto for small text. |
| **Font color** | Color applied to clock digits rendered by the TTF engine. |
| **Glyph color** | Color for weather-panel glyphs and info-panel text rendered with the TTF engine. |
| **Shadow** | Toggle drop shadow on/off and pick its color. Applies to clock digits, panel text, and the graphical weather elements (Hi/Lo range bar, current-temperature marker, and humidity teardrop). |
| **Night color set** | A second Font color / Digit color / Shadow set the display crossfades to through twilight, tracking the WeatherLive sky's real sunrise/sunset. Only active on the WeatherLive background — see the note in [WeatherLive theme](#weatherlive-theme). |

These color, shadow, font and background settings apply to everything drawn with the Custom face or the WeatherLive sky: the clock, the weather panels, the date and the social counters (YouTube, Instagram, TikTok, Mastodon). A change shows on whichever of them is on screen right away; there is no need to wait for the clock face or a mode rotation.

**Custom color / gradient background:** when selected, a **Fill style** dropdown and one or two color pickers appear:

| Fill style | Result |
|---|---|
| **Solid color** | One flat color fills the background. Only **Fill color** is shown. |
| **Linear gradient (vertical)** | Fades top → bottom between **Fill color** (start) and **Gradient end color**. |
| **Linear gradient (horizontal)** | Fades left → right between the two colors. |
| **Linear gradient (diagonal)** | Fades corner → corner between the two colors. |
| **Radial gradient** | Fades centre → edge between the two colors. |

The background is rendered once and shared identically across every tube, the same as the procedural WeatherLive sky and a static theme background — not recomputed per tube.

**How it interacts with themes:**

- **Any asset theme (Nixie, FlipClock, etc.)** — the TTF font renders digits; all other panel assets (weather icons, social media logos, WeekDate images) continue loading from the theme.
- **WeatherLive** — the TTF font renders all panel text: temperature, Hi/Lo, sunrise/sunset, date, and humidity. The shadow setting also controls the graphical range track, temperature marker, and humidity teardrop. The procedural sky background is unaffected.

**Shadow without a custom font:** the shadow checkbox and color operate independently of the font selection — on WeatherLive the shadow applies to the procedural graphical elements even when **Digit font → **Logisoso (built-in)** is selected.

**Time formats and 24H Custom panels** determine which info panels appear on tubes 5/6 alongside the clock digits:

| Time format | Tube layout | Info panels |
|---|---|---|
| **12H** | `[AM/PM] H H : M M` | None — all six tubes show clock elements |
| **24H** | `H H : M M [blank] [blank]` | None |
| **24H (No Sec)** | `H H : M M [info] [info]` | Tube 5 and 6 show rotating info panels |
| **24H (Custom / CX)** | `H H : M M [blank] [info]` *(single)* or `H H M M [info] [info]` *(dual)* | Fully configurable per-tube rotating panel sets |

**24H Custom info panels** (configured per tube under **Appearance → Clock face**):

| Panel | Content |
|---|---|
| Day + Date | Localised day-of-week abbreviation + date digits |
| Indoor Temp & Humidity | SHT30 sensor reading (°C/°F + %) |
| Outdoor Temp + Hi/Lo | Current outdoor temperature with today's high/low range |
| Sunrise & Sunset | Local solar times in HH:MM (NOAA algorithm, geocoded from weather city) |
| Weather Icon | Condition icon (sun, clouds, rain, snow, …) |
| Outdoor Humidity | Outdoor relative humidity (teardrop symbol + %) |
| Wind | Wind speed (wind symbol + value; km/h, mph, or m/s) |
| Air Quality | Outdoor AQI, big value color-coded by health band — see [Air Quality panel](#air-quality-panel) |
| Pushed Image | Custom 80×160 JPG pushed via `POST /api/cx_image?tube=5\|6` — see [Pushed images on tube 5/6](#pushed-images-on-tube-56-24h-custom) |

**Dual-panel mode** (`cx_dual_panel`): drops the colon tube so the layout becomes `H H  M M [tube 5] [tube 6]`. Tubes 5 and 6 each have an independent enabled-panel set and cycle through it on the shared rotation interval.

See [Custom TTF Fonts](#custom-ttf-fonts) for font upload instructions and `pyftsubset` subsetting to reduce font file size.

### Downloadable Theme Packs

Use **Appearance → Theme Manager**: press **Check for themes** to load the catalog, then **Install**, **Update** or **Remove** next to a theme. **Verify installed** re-checks the files of every installed catalog theme against its pack (no internet needed); a theme with a changed or missing file is tagged **Differs from catalog** and can be repaired with **Update**. The catalog and the previews are kept on the clock, so they are still there after a reboot or a firmware update. While automatic update checks are on, the clock also refreshes the catalog by itself once a day (a few minutes after startup at the earliest, retrying after two hours if it fails), and the web UI shows a toast with an **Open** button when an installed theme has an update (once per catalog version). The catalog can list about 110 themes (a `catalog.json` over 64 KB is refused); the clock keeps its own copy of the preview for the first 64. Each row shows a strip of the theme's digits 0–9 (click it to see all ten digits at their real tube size, fetched from the repository on demand), its size and what changed (the clock saves these small previews in its own storage when the catalog is loaded and the page uses those first, falling back to the repository only for one it doesn't have yet); the clock's own themes that are not in the catalog are listed under *Other installed themes* so they can be removed as well.

Themes that are not shipped inside the firmware (colour variants, community themes) live in the repository's [`themes/`](themes/) folder as one ZIP per theme, listed in `themes/catalog.json`. The clock fetches that catalog from `raw.githubusercontent.com` (the repository set under **Update repository**, `main` branch) and installs a pack the same way a Web UI update is applied: the tubes show the wait screen, the ZIP is downloaded into PSRAM, its SHA-256 is checked against the catalog, and it is extracted into `/images/themes/<id>/`. The old folder is moved aside first and restored if anything fails. Each installed pack keeps a small `.pack.json` (`id`, `rev`) so a higher `rev` in the catalog shows as an update. Right after the catalog loads the clock fingerprints every catalog theme that is on the clock. A folder with no marker (for example one that shipped with the firmware) is compared with the catalog entry: an exact match gets its `.pack.json` written and is tracked from then on, while a folder that differs (an older or hand-edited copy) is tagged **Differs from catalog** and can be replaced with the catalog version. A folder that already has a marker is not re-read on a normal catalog check; the **Verify installed** button re-hashes every installed catalog theme against what its pack contained (no internet needed), and if a file was changed, added or lost since, the marker is dropped and the theme is tagged **Differs from catalog** the same way, so a damaged theme can be repaired from the Theme Manager. A theme whose folder is missing is assumed to have been removed on purpose and is listed as a download. Older designs such as NixieOY are listed in a separate **Legacy** section below the main list. Removing a theme deletes its folder; if it was the active theme the clock switches to **WeatherLive**, which is drawn by the firmware and needs no files. The stock-file check and Verify & Repair do not look at theme folders, so removing or updating a theme here never raises a missing-files banner or gets undone. A saved theme whose folder is missing at startup (for example NixieOY after a full LittleFS flash) falls back to **Nixie**, or to WeatherLive if that is missing too. See [`themes/README.md`](themes/README.md) for how packs and versions are built.

### Adding a Custom Theme

The web UI theme dropdown is populated dynamically by scanning `/images/themes/` on LittleFS at runtime (via `/api/themes`). Any folder you upload there with the required file structure will appear in the dropdown automatically — no firmware update needed.

#### Option A — File browser (recommended)

Use the built-in LittleFS file browser under **System → LittleFS Files**:

1. Browse to `/images/themes/`
2. Click **📂 New Folder** → enter your theme name (e.g. `MyTheme`)
3. Navigate into `MyTheme/`, click **New Folder** → `Numbers`
4. Navigate into `Numbers/`, click **⬆ Upload File(s)** → select `0.jpg` … `9.jpg`
5. Go back to `MyTheme/` and repeat for `AMPM/` and `MultiInfo/Weather/` (and any other subfolders needed)
6. Open the **Appearance** tab — your theme appears in the dropdown immediately

#### Option B — Bulk folder upload

Prepare the full folder structure locally first, then go to **System → LittleFS Files**, browse to `/images/themes/`, and click **📁 Upload Folder**. Select your local theme directory. All files are uploaded in one pass with paths preserved.

### Required Folder Structure

All paths are relative to `/images/themes/{ThemeName}/`.

```
{ThemeName}/
├── Numbers/
│   ├── 0.jpg  1.jpg  2.jpg  3.jpg  4.jpg
│   └── 5.jpg  6.jpg  7.jpg  8.jpg  9.jpg
├── AMPM/
│   ├── blank.jpg        ← empty tube / suppressed digit placeholder
│   ├── dot.jpg          ← weather-waiting indicator (all 6 tubes)
│   ├── am.jpg           ← 12H clock AM indicator
│   ├── pm.jpg           ← 12H clock PM indicator
│   ├── colon.jpg        ← clock separator (tube 2)
│   ├── youtube.jpg      ← YouTube mode icon (tube 0)
│   ├── instagram.jpg    ← Instagram mode icon (tube 0)
│   ├── tiktok.jpg       ← TikTok mode icon (tube 0)
│   └── mastodon.jpg     ← Mastodon mode icon (tube 0)
│
│   * The four social media icons (youtube, instagram, tiktok, mastodon) fall
│     back to /images/system/{name}.jpg when absent from a theme — so older or
│     custom themes that predate these icons still display correctly.
│     All other missing AMPM assets render as black.
├── MultiInfo/
│   ├── Temperature/
│   │   ├── degreec.jpg  ← °C symbol
│   │   ├── degreef.jpg  ← °F symbol
│   │   └── minus.jpg    ← negative temperature sign
│   ├── Humidity/
│   │   └── humidity.jpg ← % symbol
│   └── Weather/
│       ├── sun.jpg           overcastClouds.jpg   fewClouds.jpg
│       ├── fog.jpg           rain.jpg             snow.jpg
│       ├── squalls.jpg       thunderstorm.jpg     sand.jpg
│       └── tornado.jpg       volcanicAsh.jpg
│
│   * "MultiInfo" was "MutiInfo" — a typo inherited from the stock firmware —
│     in older builds. Themes uploaded before this fix still work: the
│     firmware falls back to the legacy misspelled folder name per-asset if
│     the corrected path isn't found. New themes should use "MultiInfo".
│   
└── FlipClock/            ← required only for FlipClock theme
    └── (same Numbers + AMPM sub-structure, used for split-flap animation)
```

### Image Dimensions

All tube images must be exactly **80 × 160 pixels** (portrait), saved as JPEG. The ST7735 displays are 80 × 160 px; images at any other size will display at the wrong resolution or be rejected by the size check in the display driver.

| Tube dimension | Value |
|---|---|
| Width | 80 px |
| Height | 160 px |
| Format | JPEG (any quality; 80–90 % is a good balance of size vs. artefacts) |
| Color space | RGB (no CMYK) |

> [!TIP]
> Keep individual JPEGs under ~15 KB where possible. A full theme with all required images typically sits between 500 KB and 2 MB, well within the 7 MB LittleFS partition.

### Image Converter Helper

`helpers/image_converter/nextube_image_converter.py` is a standalone Python tool for preparing images for the device. Run it with:

```bash
python helpers/image_converter/nextube_image_converter.py
```

A browser UI opens at **http://localhost:5000** (or the next free port up to 5010 — the console prints the address it picked). Features:

**Regular image conversion:**
- Drag-and-drop individual images **or** click **📁 Browse Folder** to upload a whole directory at once
- Interactive crop editor with aspect-ratio-locked drag box and live 80×160 preview
- Auto center-crop and stretch modes
- JPEG or PNG output
- **Folder upload preserves the source directory structure and original filenames** in the output ZIP — ready to be decompressed and uploaded straight into the LittleFS file browser using 'upload folder'.

**`.zipper` theme import:**
- Drag-and-drop a `.zipper` file onto the drop zone (or click **📦 Import .zipper Theme**) to import a theme package created by the original Nextube desktop software
- A `.zipper` is a ZIP of PNG assets named `0.png`–`9.png`, `am.png`, `pm.png`, `blank.png`, and `colon.png`
- The filename is used as the theme name (e.g. `neon yellow.zipper` → theme `neon yellow`) — editable before converting
- Each asset is shown in a grid with a pre-computed suggested crop; click any thumbnail to fine-tune its crop individually in the editor
- Missing assets (e.g. a `.zipper` that omits `colon.png`) are listed with a warning but do not block conversion
- **Convert & Download Theme ZIP** packages all assets into the correct LittleFS folder structure:
  ```
  {ThemeName}/Numbers/0.jpg … 9.jpg
  {ThemeName}/AMPM/am.jpg  pm.jpg  blank.jpg  colon.jpg
  ```
  Unzip the downloaded file directly into `/images/themes/` via the LittleFS file browser and the theme appears in the dropdown immediately

Requires Python 3 and Pillow (`pip install Pillow` — auto-installed on first run).

## Custom TTF Fonts

The WeatherLive theme and all custom clock faces support user-supplied TrueType fonts for clock digits and panel text. Any `.ttf` file stored in `/fonts/` on the device is available for selection in the web UI under **Appearance → Theme → Digit font**.

### How it works

- The full `.ttf` file is loaded into **PSRAM** once (on start-up or when changed via the web UI). Only the characters actually displayed are rasterized — everything else costs nothing at render time.
- A 128-slot FIFO **glyph cache** in PSRAM holds pre-rasterized bitmaps so each character is decoded once per size, then reused.
- Font height is automatically **normalized** using `0` as the reference: the renderer scales the font so the digit `0` fills the target pixel height. Glyphs that are natively taller than `0` in the font file (e.g. `1` in Jim Nightshade) are automatically capped to the same height, so all digits appear visually uniform regardless of the font's internal bounding-box metrics.
- **Clock mode** renders each digit individually, centered in its own tube at full tube height. A decimal point or comma sits on the digits' baseline, like the built-in font; a colon stays centred.
- **Weather and WeatherLive panel text** (temperature, Hi/Lo, humidity value, wind speed, etc.) is rendered as a string that is first fitted to the tube width, then height-capped so no glyph overflows. The degree symbol (°) is appended inline as part of the temperature string and positioned naturally by the renderer rather than drawn as a separate fixed element.
- **Width overflow is handled in two passes to keep stroke weight uniform.** First, all digits `0`–`9` are scanned and if the widest one would exceed the tube width (80 px minus 5 px margin each side), the universal height scale is reduced so that every character shrinks proportionally — stroke weight stays consistent across the whole string. Second, a per-glyph fallback catches any individual character (e.g. `K`, `M`, `°`) that is still wider than the tube after the universal reduction; those are capped individually and do not affect the scale applied to other glyphs.

### Shadow

When a Custom Face font is active a **drop shadow** can be drawn around glyphs. **Digit shadow** and **Font shadow** are independent controls — each has its own On/Off toggle and color under **Appearance → Theme** (and independent day/night variants if Night color set is enabled). Splitting them lets you, for example, run a dark digit color with a matching dark digit shadow while keeping font/label text light with a lighter (or disabled) font shadow, without the two fighting each other. Both are a soft bloom (±2 px) behind each rendered character.

- **Digit shadow** — the clock face numerals only.
- **Font shadow** — info-panel and label text, plus the graphical weather-panel elements that are visually part of the same text:

  | Element | Shadow behaviour |
  |---|---|
  | Hi/Lo temperature range track (tube 4) | Soft underline shadow below the bar |
  | Current-temperature marker (tube 4) | Drop shadow offset below the circle |
  | Humidity teardrop (tube 5) | Halo around the teardrop outline |
  | Station compass, trend mark, gust mark and rain drop | Halo around each glyph |

Set either color to pure black for a classic engraved look, or to a tinted hue to complement the theme palette. Turn a shadow off entirely by setting its On/Off toggle to Off — no need to fight with color values.

### Uploading a font

1. Use **System → LittleFS Files** to browse to `/fonts/` (create the folder if it does not exist).
2. Click **⬆ Upload File(s)** and select your `.ttf` file.
3. Go to **Appearance → Theme**, click the **↺** button next to the Digit font field to scan for available fonts, then choose your file from the dropdown.
4. Click **Save** — the new font takes effect on the next clock tick.

### Reducing font file size with `pyftsubset`

Full TTF files can be 200 KB – 2 MB. For the 11 supported display languages (EN/DE/FR/ES/IT/PT/NL/SV/NO/DA/FI) only a small Latin subset is actually needed. Install [fonttools](https://fonttools.readthedocs.io) and run:

```bash
pip install fonttools
```

```bash
pyftsubset MyFont.ttf \
  --unicodes="U+0020-007E,U+00A0-00FF,U+2013,U+2014,U+201C,U+201E,U+2026" \
  --output-file=MyFont-subset.ttf \
  --no-hinting \
  --layout-features=""
```

| Range | Content |
|---|---|
| `U+0020–007E` | Basic Latin — digits `0–9`, `A–Z`, `a–z`, `:` `.` `%` `-` and common punctuation |
| `U+00A0–00FF` | Latin-1 Supplement — all Western European and Nordic diacritics (ä ö ü ß å æ ø ñ ç é à °) plus `¡` `¿` |
| `U+2013` `U+2014` | En dash, em dash |
| `U+201C` `U+201E` | Typographic double quotes (used in French and German strings) |
| `U+2026` | Ellipsis `…` (used in Finnish UI strings) |

- `--no-hinting` — removes TrueType hint tables; not used by the on-device renderer and reduces file size.
- `--layout-features=""` — strips GSUB/GPOS OpenType feature tables (ligatures, kerning, etc.) which the renderer does not use.

Typical reduction: 200 KB → 30–60 KB; 1 MB → 60–150 KB.

**Batch process a folder (PowerShell):**

```powershell
Get-ChildItem *.ttf | ForEach-Object {
    pyftsubset $_.Name `
        --unicodes="U+0020-007E,U+00A0-00FF,U+2013,U+2014,U+201C,U+201E,U+2026" `
        --output-file="$($_.BaseName)-subset.ttf" `
        --no-hinting `
        --layout-features=""
}
```

**Batch process a folder (bash):**

```bash
for f in *.ttf; do
  pyftsubset "$f" \
    --unicodes="U+0020-007E,U+00A0-00FF,U+2013,U+2014,U+201C,U+201E,U+2026" \
    --output-file="${f%.ttf}-subset.ttf" \
    --no-hinting \
    --layout-features=""
done
```

> [!IMPORTANT]
> **Build dependency:** `stb_truetype.h` (a single-header C library from [github.com/nothings/stb](https://github.com/nothings/stb)) must be placed at `components/font_render/stb_truetype.h` before building. It is not bundled with the repo — copy it once after cloning and it is picked up automatically by the build system.

---

## REST API

All endpoints return JSON. The API is backward-compatible with the original firmware's endpoints and adds new ones.

**Authentication** — when auth is enabled, all mutation endpoints and any endpoint that returns secrets require a valid session. Obtain a bearer token via `/api/auth/login` and pass it as `Authorization: Bearer <token>` on every subsequent request. When auth is disabled, all tokens are accepted automatically — no header needed. `/api/status` and static file serving are always open.

```
# Auth — bootstrap (open, no token required)
POST /api/auth/set_password    → set password for first time; rejected once already set
POST /api/auth/login           → {"password":"…"} → {"token":"<64-char hex>"}

# Auth — session management (requires valid token)
GET  /api/auth/check           → 200 if token is valid, 401 if expired/missing
POST /api/auth/logout          → invalidates the current session
POST /api/auth/change_password → {"old_password":"…","new_password":"…"}
POST /api/auth/set_enabled     → {"enabled":true/false} — enable or disable auth requirement
                                  (requires valid token when disabling; open when enabling)

# WiFi setup AP (requires auth)
GET  /api/wifi/ap_pin        → {"pin":"12345678"}
POST /api/wifi/regen_pin     → generate and persist a new AP PIN → {"pin":"…"}

# Status (open)
GET  /api/ping               → {"status":"ok"}
GET  /api/status             → live status: time, wifi, weather, heap, firmware, admin_set, auth_enabled, ap_active,
                               burnin_active (+ burnin_remaining_s while one runs; 0 = no time limit),
                               testpat_active (+ testpat_remaining_s while a calibration test pattern is showing)
GET  /api/network_info       → WiFi diagnostics: disconnect_count, last_disconnect_reason, connected_duration_s, mac, bssid, channel, rssi, netmask, gateway, dns1, dns2, phy_11n

# Display (requires auth)
GET  /api/wl_scene           → what the WeatherLive sky is drawn from, for the web UI's live preview:
                               {"sunrise","sunset" (minutes of day; 6:00/19:00 unless "has_loc"),"south",
                               "has_loc","valid", plus when weather is
                               valid "icon","temp_c","humidity","wind_kph","cloud_cover_pct","precip_mm",
                               "day_range_valid","day_min_c","day_max_c"; "aqi","aqi_eu" once air quality
                               has been fetched; "indoor_temp_c","indoor_hum" if SHT30}

# Settings (requires auth)
GET  /api/settings           → full configuration JSON
POST /api/settings           → update config (JSON body; partial — only keys present are changed)
POST /api/weather            → push external weather data (External source); JSON: temp_c OR temp_f, humidity, condition, icon, weather_code, lat, lon (all optional)
POST /api/energy             → push Home Assistant energy data for the Energy panel; JSON, all optional: grid_w, solar_w, home_w, battery_pct, battery_w (or the _kw forms), max_age_min; null = no such source
POST /api/cx_image?tube=5|6  → push an 80×160 JPG (binary body) to a 24H Custom tube-5/6 "Pushed image" info panel (asset themes)
GET  /api/firmwareVersion    → {"version":"1.0.0"}
GET  /api/hardwareVersion    → {"version":"1.31"}
POST /api/reset              → reset settings to defaults + reboot (preserves admin password & AP PIN)
POST /api/factory_reset_full → full factory reset: clears settings + admin password + AP PIN, then reboots
POST /api/update_firmware    → OTA firmware upload (binary body, nextube-fw-ota.bin)
POST /api/update_fs          → OTA LittleFS upload (binary body, nextube-littlefs-*.bin)
POST /api/update_spiffs      → alias for /api/update_fs (backward-compatible)
GET  /api/themes             → {"themes":["ThemeA","ThemeB",...]} — scanned from LittleFS at runtime
GET  /api/themes/catalog     → the cached theme-pack catalog merged with what is installed ({"loaded","pack_version","age_s","themes":[{id,name,family,variant,category,rev,size,notes,preview,preview_local,bundled,installed,installed_rev,update,differs,compatible,active}]}); no network access. Cached previews are served as /theme-previews/<id>_r<rev>.jpg. The catalog itself is kept in /theme-catalog.json on the clock's flash, so it (and the previews) survive reboots and firmware updates; a LittleFS flash erases both and the next refresh restores them
POST /api/themes/refresh     → fetch themes/catalog.json from the repository, check installed themes against it and save the previews (async)
POST /api/themes/install     → download and install one catalog theme (JSON: {"id":"Nixie"}; async; the SHA-256 in the catalog is checked first)
POST /api/themes/verify      → re-hash every installed catalog theme against its pack, no network (async); a theme that no longer matches loses its marker and shows as differing
POST /api/themes/remove      → delete an installed theme folder (JSON: {"id":"Nixie"}; async, progress on /api/themes/status); the active theme falls back to WeatherLive
GET  /api/themes/status      → {"state":"idle|running|done|error","op","id","phase","progress","changed","error"} for refresh / install / verify / remove
GET  /api/file/ls?dir=/      → LittleFS directory listing
POST /api/file/rename        → rename a file or folder (JSON: {"from":"/path","to":"/newpath"})
POST /api/wifi/scan          → trigger WiFi scan
GET  /api/wifi/scan          → scan results
GET  /api/logs               → in-RAM device log (last 64 lines)
POST /api/logs/clear         → clear in-RAM log buffer
POST /api/update_notify      → {"active":true/false} — activate or clear the 4-row red update indicator on tube 6
```

**Debug / diagnostics** (all require auth when enabled; intended for troubleshooting, not automation):

```
GET  /api/debug/tasks        → per-task CPU accounting (FreeRTOS runtime stats): name, priority,
                               core, state, stack high-water mark, run_us, and pct.
                               `pct` is INSTANTANEOUS — the handler takes two snapshots ~250 ms
                               apart and diffs them, so it is correct at any uptime (an earlier
                               lifetime pct broke once the 32-bit µs counters wrapped at ~71 min).
                               pct is per-chip: both cores accrue, so the sum across all tasks ≈
                               200% (IDLE0+IDLE1 absorb the slack). The response also reports
                               `window_us` (the measured interval); `run_us` is the raw lifetime
                               counter if you want to diff it yourself. Note: the call blocks ~250 ms
                               by design. The go-to tool for diagnosing IDLE-starvation task-WDT warnings.
GET  /api/debug/adc          → single raw mic ADC reading: {"channel","gpio","raw","voltage_mv"}
POST /api/debug/dac          → inject a test signal on the audio DAC (GPIO25):
                               {"mode":"tone","freq_hz":1000,"amplitude":64} | {"mode":"dc","level":200}
                               | {"mode":"silence"} | {"mode":"hiz"} | {"mode":"normal"}
POST /api/debug/pwm          → override backlight PWM: {"freq_hz":10000,"brightness_pct":80}
                               or {"restore":true}
POST /api/debug/loglevel     → runtime per-tag log verbosity: {"tag":"ntp","level":4}
                               (0=none … 5=verbose) or {"tag":"…","enabled":false}; resets on reboot
POST /api/debug/burnin       → trigger the burn-in / color-cycle routine (see Advanced LCD Tuning);
                               {"stop_all":true} stops any running color-cycle or snow session (and a test pattern);
                               {"mask":63,"duration_s":300,"pattern":2} instead shows a calibration test pattern
                               on the masked tubes (1 grey ramp, 2 orange + dim glow, 3 color bars, 4 full white) —
                               responds {"status":"busy"} if a burn-in or snow session is already running
POST /api/debug/snow         → trigger the static-snow routine (see Advanced LCD Tuning)
GET  /api/debug/micframe     → atomic snapshot of one DMA capture: {"samples":[512 raw ADC values],
                               "dec":[256 decimated values]} — both arrays come from the same frame
GET  /api/debug/micbands     → per-band spectrum state for all 24 Goertzel bands:
                               raw energy (before noise-floor subtraction), noise floor, post-floor
                               power and display value; updated even on silence-gated frames
```

## Troubleshooting

### The device isn't responding to web requests

If the clock's display still looks normal but the web UI, OTA, or the API stop responding, check the network first, then fall back to the serial console for a live look at what the firmware is actually doing.

1. **Confirm it's actually online.** `ping <device-ip>` (or `ping nextube-remaster.local`). If ping answers but nothing over HTTP does, the network stack is fine and it's specifically the web server that's stuck — worth knowing before you assume the whole device has crashed.
2. **If the clock is already conencted to a USB and open a serial monitor.** Use PuTTY (or any serial terminal: `screen`, `minicom`, `idf.py monitor`) with:
   - **Connection type:** Serial
   - **Serial line:** the device's COM port (Windows Device Manager → Ports (COM & LPT); on Linux/macOS it's `/dev/ttyUSB0` or similar, same port used for flashing)
   - **Speed (baud rate):** `115200`

> [!IMPORTANT]
> This only gets you a live look at the *actual* hang, though, if the clock's USB cable was **already** plugged into a computer when it stopped responding — opening a terminal on an existing connection is what can avoid a reset. If the clock normally runs off a wall adapter or power bank and isn't connected to a computer, getting serial access means unplugging it and moving it to one first, which is itself a power cycle — you'll only get a fresh boot log and no crash data, so simply just power-cycle it in place to get running again.

3. **Read what's already there before touching anything.** Every 5 minutes the firmware logs a line like:
   ```
   I (169824) heap: uptime=45m  internal: free=142336 largest=98304  psram: free=3604700 largest=3538944  (lifetime min total: 3140180)  httpd sockets: 2
   ```
   - `internal: free / largest` — free internal RAM and the largest single contiguous block. A healthy device has these close together; a `largest` much smaller than `free` (e.g. free=140 KB but largest=9 KB) means the internal heap is fragmented, which can cause specific allocations to fail even though there's plenty of memory in total.
   - `httpd sockets: N` — how many of the web server's connection slots are currently in use (out of 12). Climbing steadily toward 12 over days of uptime, rather than staying low and stable, points at connections not being released properly (e.g. after a WiFi drop) rather than a one-off blip.
   - A `Guru Meditation Error` block or a `rst:0x...` boot banner instead of normal log lines means the device actually crashed or already rebooted on its own — very different from a hang, and worth including verbatim if you're reporting the issue.
4. **Only power-cycle after you've looked.** A reboot resets the heap and connection state, so anything above that would have explained *why* it stopped responding is gone once you do. If you don't need the root cause, a power-cycle is a safe, non-destructive fix — this is a memory/connection-state issue, not data corruption.

## Hardware

Reverse-engineered from PCB Rev **1.31** (2022/01/19):

| Component | Part | Pins |
|---|---|---|
| **MCU** | ESP32-WROVER-E (ESP32-D0WD-V3) | 16MB Flash, 8MB PSRAM (only 4MB assignable) |
| **Displays** | 6× ST7735 80×160 IPS | SPI: SCK=12, MOSI=13, DC=14, RST=27, BL=19(PWM) |
| | | CS: 33, 26, 21, 0, 5, 18 (left→right) |
| **LEDs** | 6× WS2812B RGB | Data=GPIO32 |
| **Touch** | 3× capacitive pads | LEFT=GPIO4(pad0), MIDDLE=GPIO2(pad2), RIGHT=GPIO15(pad3) |
| **RTC** | PCF8563 + CR1220 coin cell | I²C: SCL=22, SDA=23 (addr 0x51) |
| **Temp/Humidity** | SHT30 | I²C: SCL=22, SDA=23 (addr 0x44) |
| **Audio** | LTK8002D amplifier | DAC=GPIO25 |
| **Microphone** | Unmarked 4 mm SMT electret capsule (≈−42 dBV/Pa, see [Microphone Notes](#microphone-notes)) + LMV321IDBVR op-amp preamp | ADC=GPIO35 (ADC1_CH7, input-only) |

> **RTC battery:** The PCF8563 is backed by a **CR1220** coin cell on the underside of the PCB. Without a charged battery the RTC loses its time on every power-cycle. The firmware detects this condition (seed epoch < 2024-01-01) and blanks the clock tubes until the first NTP sync completes, rather than displaying the incorrect epoch-0 time.

> **Note on GPIO2 (MIDDLE touch):** GPIO2 is a boot-strapping pin with an internal pull-down. The ESP32 requires GPIO2 LOW to enter download mode — holding the middle touch pad during a serial flash attempt can prevent the chip entering download mode even when GPIO0 is correctly held low. This has no effect during normal operation.

### Audio / DAC Notes

#### Signal chain

```
ESP32 GPIO25 (DAC1, 8-bit)
    → [0.1 µF AC coupling cap]
    → [1 kΩ series resistor (Ri)]
    → LTK8002D Pin 3 (+IN)
    → LTK8002D internal BTL amplifier (3 W, ~3× gain)
    → Pins 5 / 8 (VO1 / VO2, bridge-tied load)
    → 4 Ω speaker
```

The LTK8002D is a **pure analog** Class-AB BTL amplifier — it has no I²S,
PDM, or any other digital audio interface. The ESP32's built-in 8-bit DAC
on GPIO25 is the only audio source.

#### DAC driver — `dac_oneshot` clocked by a `gptimer`, brought up **per-clip**

Playback drives the DAC directly: a hardware timer (`gptimer`) fires once per
sample, and its interrupt writes one byte with `dac_oneshot_output_voltage()` —
the only DAC API ESP-IDF documents as interrupt-safe. There is no DMA ring and
no I²S involved.

This replaced an earlier `dac_continuous` implementation, which drove the DAC
through the **I²S0 controller** — the same controller the microphone's
`adc_continuous` capture needs (see [Microphone Notes](#microphone-notes)).
They cannot both hold it, so audio and Spectrum mode used to be mutually
exclusive: with the microphone enabled, every clip failed outright
(`i2s controller 0 has been occupied by adc`). Clocking the DAC from its own
timer touches no I²S peripheral at all, so the two now run at the same time
with nothing to arbitrate. It also removed the DMA path's ~19.6 kHz minimum
rate — clips now play at their own native sample rate — and removed a
~4 KB-per-clip allocation from the same small pool of DMA-capable memory the
microphone and displays also draw from.

As before, the DAC is **not** left running between sounds: the one-shot
channel and timer are created per clip by the playback task and torn down the
moment the clip finishes. Silence means *nothing is clocked or driving the
pad* — matching how the stock firmware behaved.

**Idle state (no clip playing), in *both* the enabled and disabled cases:**
the GPIO25 pad is **isolated** via `rtc_gpio_isolate()` — input and output
buffers off, no pulls, pad disconnected from the digital domain. This is the
exact state the stock firmware's `dac_output_disable()` (IDF 3.3.5) left the
pad in, and it is the critical detail for a silent idle: any *driven* idle
state — output LOW, digital Hi-Z, and (confirmed directly with the DAC test
modes below) **a static one-shot hold at mid-rail** — all measurably hiss.
Every current transient on the die — the 1 kHz FreeRTOS tick, flash read
bursts, the per-second clock redraw — couples into the amp through a driven
pad as a constant static floor, activity hiss, and a 1 Hz tick. With the pad
isolated the idle is near-silent. The cost of that silence is a small click at
the pad transition around every clip — see below.

| Parameter | Value |
|---|---|
| Sample rate | The clip's own native rate (current bundled sounds: 16 000 Hz) — no fixed rate, no resampling |
| Bit depth | 8-bit unsigned PCM (0–255) |
| Channels | Mono (DAC channel 0, GPIO25) |
| Playback operating point | **128** (= VDD/2 ≈ 1.65 V) — the level the pad connects and disconnects at |
| Idle (between clips, either enabled or disabled) | GPIO25 pad **isolated** (`rtc_gpio_isolate`), no timer, no clock |
| Per-clip ramp in/out | One DAC code step **per sample** between 128 and the clip's own first/last sample — see below |
| Sample buffer | Two 1024-byte halves in plain internal RAM (not DMA-capable — this engine needs no DMA memory at all); the whole clip is pre-composed in PSRAM and streamed into them |

#### Silence level — why 128, not 0

The coupling capacitor between the DAC output and the amplifier input charges
to the DC level of the DAC at idle. Because the cap blocks DC, the amplifier
sees `V_DAC − V_cap`. At steady state `V_cap = V_DAC_idle`, so the amplifier
input sits at 0 V differential — perfect silence — **regardless** of what the
idle DAC voltage actually is.

The pipeline uses **128** because:
- 128 ÷ 255 × 3.3 V ≈ VDD/2 — the centre of the DAC's linear range
- 16-bit WAV samples are down-converted to 8-bit, volume-scaled, and centred
  on 128 before playback
- If the pad is isolated at a level other than 128, the coupling cap is left
  holding the wrong voltage, and the *next* transition — connecting the pad
  for the following clip — re-centres it as an audible pop. Confirmed directly
  on hardware: isolating from 128 is silent; isolating from 0 pops.

#### Pop/click mitigation — mid-rail parking and fast (not slow) ramps

Two things reduce the click at each pad transition, and one of them is the
opposite of the intuitive fix:

- **Park at mid-rail.** The pad connects at 128 when a clip starts and is
  walked back to 128 before it's released at the end, so the coupling cap
  never has to re-centre from a level that isn't 128 — see above.
- **Ramp fast, not slow.** Only if the clip's own first or last sample isn't
  already 128 does a ramp run at all, and it steps **exactly one DAC code per
  sample** — as fast as the sample rate allows, not spread over a fixed
  duration. This is deliberately counter-intuitive: an 8-bit ramp is not a
  smooth voltage change, it's a staircase of ~13 mV steps, and what the amp
  hears is the *step rate*. A short, fast ramp puts that staircase at the
  sample rate — 16 kHz for the current assets, above hearing. A long, gentle
  ramp puts the same staircase at a few hundred Hz, which is squarely audible
  as a crackle. Confirmed on hardware by manually stepping the DAC test mode's
  DC level: every step clicks, regardless of step size — the click is the
  step, and slowing the ramp down only lowers its frequency into a more
  audible range instead of removing it.

A small click at the pad transition is, as far as this hardware allows,
unavoidable: it's the price of the silent isolated idle above. Muting the
amplifier across the transition instead would need its shutdown (SD) pin
wired to a GPIO — see *LTK8002D hardware limitations* below.

#### LTK8002D hardware limitations

| Limitation | Detail |
|---|---|
| **No digital interface** | Analog input only — no I²S, no PDM, no volume register |
| **No software shutdown** | SD pin (pin 1) is pulled to VDD_5V via 100 kΩ — amp is permanently enabled; no ESP32 GPIO controls it |
| **Always-on noise floor** | Because the amp is always powered, it amplifies its own thermal noise and any supply noise with no audio playing |
| **Fixed gain** | ~3× (9.5 dB) set by internal resistors — not adjustable in software |

The firmware's **software volume control** (`audio_set_volume`) scales PCM
sample values before playback — the amplifier gain itself is fixed. Because
this happens digitally on an 8-bit converter, lowering the volume costs
resolution (roughly one bit per halving); a source recorded well below full
scale loses proportionally more headroom before the setting is even applied.
The bundled `click.wav`/`bell.wav` are normalised to full scale for this
reason. Volume changes take effect **immediately** — unlike the enable toggle
below, no reboot is required.

#### `Audio → Enable audio output` toggle

Audio output is **disabled by default**. The toggle takes effect on the **next reboot** — when the web UI saves a change to this setting it triggers a restart so the audio subsystem comes up cleanly in the chosen state.

**Boot with audio disabled (default):** `audio_init(false)` is called. Nothing is ever created — no timer, no DAC channel. The GPIO25 pad stays **isolated** (`rtc_gpio_isolate()`, applied once at the top of `app_main`) — disconnected from the digital domain, no clock.

**Boot with audio enabled:** `audio_init(true)` only sets the enabled flag; the pad stays isolated. The DAC and its timer are **not** brought up at boot — they're created per clip by the playback task and torn down again afterwards (re-isolating the pad), so idle is identical to the disabled case.

**Note:** the LTK8002D itself remains powered (SD pin tied high) in both cases, so its thermal self-noise floor is still present at a very low level.

> **Why isolation beats a driven idle:** a driven-LOW pad conducts ground/supply transients into the amp input through its pull-down FET. `rtc_gpio_isolate()` removes that conduction path entirely, so idle is near-silent, matching stock.

#### Idle noise — RESOLVED

Root cause: the **GPIO25 idle drive state** was conducting the ESP32's
ground/supply transients into the amplifier. `rtc_gpio_isolate()` on GPIO25
(the stock firmware's idle pad state) removes the conduction path; idle is
now measured equivalent to stock. The mitigations below remain in place —
they reduce rail transients and per-second SPI/CPU load, which still matter
for the small capacitive residual and for general efficiency:

| Mitigation | Effect |
|---|---|
| GPIO25 pad **isolated** at idle (`rtc_gpio_isolate`, between clips, enabled *and* disabled) | No timer/clock running, and the pad is disconnected from the digital domain — no conduction path for ground/supply transients into the amp (see toggle section) |
| DAC channel and timer created/destroyed **per clip** | The engine only runs while a sound is actually playing, then is fully torn down — matching the stock firmware's silent idle |
| `WIFI_PS_NONE` (radio always on) | MIN_MODEM was used while GPIO25 was clamped LOW, because the radio's continuous current was audible through that clamp's ground path. With the pad isolated the noise cost is gone — and MIN_MODEM's ~80% radio sleep was dropping downlink frames (MQTT `No PING_RESP` every keepalive, esp-tls `select() timeout` on handshakes), so the receiver now stays on |
| Bulk LCD pixel pushes use `spi_device_transmit()` (interrupt/DMA) instead of `spi_device_polling_transmit()` | The DMA path **yields the CPU** while each chunk clocks out, instead of busy-waiting with interrupts hot. This lowered the SPI-induced switching component of the noise floor during every clock-face/ticker redraw. Small command/parameter writes (≤8 bytes) stay on the polling path, where DMA setup would cost more than it saves |
| Colon-blink **partial push** (diff-box) | The once-per-second colon blink rewrites only the two changed colon-dot rectangles instead of repainting the whole tube — far less per-second SPI traffic (and CPU) on the shared rail |
| RMT transmissions paused during playback (`leds_set_audio_active`) | No WS2812 current spikes while a sound is playing |
| Static-mode change detection | No periodic RMT refresh when LED color/brightness is unchanged |

**Optional hardware hardening** (no longer required for quiet idle): a
**100 µF + 100 nF** decoupling cap close to the ESP32 `VDD3P3_RTC` pin further
reduces supply transients reaching the DAC's analog domain during playback.

### Microphone Notes

#### Signal chain

```
4 mm SMT electret capsule (unmarked — see candidates below)
    → LMV321IDBVR single op-amp (SOT-23-5) — hardware preamp / bias stage
    → GPIO35 (ADC1_CH7, input-only)
    → ESP32 ADC1, 12-bit, 12 dB attenuation (0–3.3 V full scale)
```

The capsule on PCB Rev 1.31 (near the top edge of the board) carries **no markings**; identification is by package size/style only. Visual candidates: **CUI CMC-4015-25T**, **CUI CMC-4013-02S-423**, or **MIC-4013-6-G00** — dimensionally similar 4 mm SMT electrets. Measured ADC signal levels (raw-frame captures: ~±20 counts ≈ 16 mV for moderate room-level tones after the LMV321 stage) are more consistent with a standard **≈ −42 dBV/Pa** capsule than the −25 dBV/Pa the 4015-25T datasheet specifies, slightly favouring the 4013-class candidates. Functionally it does not matter: the firmware's analysis is fully relative (per-frame normalisation + adaptive noise floor), so capsule sensitivity only shifts where the floor settles. The **LMV321IDBVR** op-amp (marked `RC1F` on the PCB, located adjacent to the mic) provides the preamp stage between capsule and ADC. Both are analog-only components — no I²S or PDM interface. The correct ADC input is **GPIO35 / ADC1_CH7** (input-only pin). GPIO36 / ADC1_CH0 (`SENSOR_VP`) is **not** connected to the microphone on this hardware revision.

#### Sampling driver — `adc_continuous` (I²S0 DMA, hardware-clocked)

Capture is driven by the ESP32's **digital ADC controller via I²S0 DMA** (`adc_continuous`): the SAR is clocked in hardware at **32 kHz** (the digital controller's minimum is 20 kHz) and DMA delivers complete frames; the mic task low-passes and decimates by 2 down to the **16 kHz** analysis rate (8 kHz of bandwidth) with a 4-tap `[1 3 3 1]/8` filter, which doubles as the anti-alias filter: its gain is −0.5 dB at 2 kHz, −2 dB at 4, −4.8 dB at 6 and −9 dB at 8 kHz, and 9 / 10 / 12 kHz fold back to 7 / 6 / 4 kHz attenuated by 12 / 15 / 25 dB. Exact sample spacing, near-zero CPU per sample.

**Why hardware clocking is non-negotiable** (every software-timed approach was tried and failed):
- `esp_timer` + `adc_oneshot_read()` at 125 µs: each read costs **300–600 µs** (driver mutex, per-read reconfiguration), so the timer ran in permanent catch-up — the *real* sample rate was ~1.7 kHz, making every band above the true ~850 Hz Nyquist **aliased noise** (measured ~78 % of Core 0 for the privilege).
- Register-level SAR reads fixed the rate and cut CPU to ~16 %, but RTOS preemption produced **sampling jitter** (esp_timer catch-up clusters samples back-to-back, then they're treated as uniform) — a swept-tone test showed high-frequency energy smeared into the low bands and nothing detected above ~450 Hz.

**I²S0 is not shared with anything.** Audio playback used to drive the DAC through this same controller, so a clip and Spectrum mode couldn't run at once — see [Audio / DAC Notes](#audio--dac-notes). Playback now clocks the DAC from its own hardware timer instead, so the microphone holds this handle for the device's entire uptime with nothing to hand it back to.

| Parameter | Value |
|---|---|
| Hardware rate | 32 000 Hz (I²S0-clocked, DMA) ÷ 2 → 16 000 Hz effective (8 kHz bandwidth) |
| Frame size | 256 samples (16 ms per Goertzel frame, ~62 fps, 62.5 Hz bins) |
| Bit depth | 12-bit, ADC_ATTEN_DB_12 |
| Window | Hann (suppresses off-band leakage — a loud bass note no longer splatters across all bands) |
| CPU cost | Near-zero acquisition (DMA); ~4–5 % of Core 0 for Goertzel analysis.  Capture is gated to Spectrum mode (all other modes pay zero) and httpd is pinned to Core 1 (task-WDT history).  **Note:** noise baselines captured on firmware ≤ v1.13.x were measured under the old aliased sampling — re-capture (or Reset to Auto) after updating. |

#### Frequency bands

**24 bands** are computed per frame using the **Goertzel algorithm** — far cheaper than an FFT for a fixed set of target frequencies. Each band is the **sum of all 62.5 Hz analysis bins inside its frequency range** (up to ~123 bins across 250–7937 Hz, mapped to bands by geometric band edges; only the bins the current top frequency needs are computed), not a single bin at the band centre — a single bin only hears ±125 Hz, and the log-spaced centres above ~1 kHz sit 200–400 Hz apart, so tones between centres would fall into spectral cracks and vanish (a tone-sweep test measured literal zero at 3.2 kHz before this fix). Bands are logarithmically spaced from 280 Hz up to the **Spectrum top frequency** (Modes → Spectrum Mode; 1200–8000 Hz, default **8000 Hz**), grouped **4 per tube** so each display shows a small 4-bar mini-spectrum. The default spreads the six tubes over the whole analysable range so the upper tubes follow hi-hats and cymbals; the microphone hears less above ~2.5 kHz, so those tubes work from a weaker signal. Lower the setting (for example to 2000 Hz) to give each tube a narrower slice of the range the microphone hears best. Changing it restarts the noise learning, and a saved baseline made for another range is ignored until you capture a new one. The table below lists the band centres at the default of 8000 Hz. This layout avoids the 125–250 Hz region that attracts SPI switching harmonics and mains-frequency interference on this PCB:

| Tube | Bar 0 | Bar 1 | Bar 2 | Bar 3 | Range |
|---|---|---|---|---|---|
| 0 | 280 Hz | 324 Hz | 375 Hz | 434 Hz | Bass |
| 1 | 502 Hz | 580 Hz | 671 Hz | 777 Hz | Upper bass / lower mid |
| 2 | 899 Hz | 1040 Hz | 1203 Hz | 1391 Hz | Midrange |
| 3 | 1610 Hz | 1862 Hz | 2155 Hz | 2493 Hz | Upper mid |
| 4 | 2884 Hz | 3336 Hz | 3860 Hz | 4466 Hz | Presence |
| 5 | 5166 Hz | 5977 Hz | 6915 Hz | 8000 Hz | Treble |

Ratio between adjacent bands ≈ 1.16× per step at the default (1.09× at 2000 Hz, 1.12× in the old 280–3800 Hz layout). Below ~500 Hz the bands are narrower than the 62.5 Hz analysis bins, so each owns at most one bin (a few own none and are measured at their centre), and neighbouring low bars overlap. The display reads left-to-right from bass (tube 0) to treble (tube 5).

#### Noise floor and peak-hold

Because the LMV321 preamp amplifies broadband electrical noise alongside audio, a **two-phase adaptive noise floor estimator** runs per band:

- **Phase 1 (first ~4 s, 250 frames):** fast convergence (α = 0.02, no signal guard) locks the per-band noise floor from zero.
- **Phase 2 (steady state):** slow drift tracking (α = 0.002) only when the current bin is below 4× the estimated floor — prevents audio signals from biasing the floor upward.

Each band's noise floor is subtracted before the peak-hold, and the floor itself is kept within **2× the quiet reference** (the floor when Phase 1 ended, or the saved baseline): sustained loud sound can no longer drag it up to the music's own level — measured with a bass-heavy track, the lowest bands' floor had climbed from ~8 to ~190, so the bars subtracted the music itself. (A permanently noisier room needs a new **Capture Baseline**.) A band must also exceed **2× its floor** (the floor plus a dead zone of 1× the floor) before it counts towards the silence gate; the bars themselves use a smaller dead zone of 0.25× the floor so that quiet mids and treble, which sit only just above the noise in a typical room, still move the middle and right tubes (the gate still blanks everything in a quiet room): measured in a quiet room, band energy is bursty — the median sits below the mean and the 99th percentile is 5× (low bands) to 20×+ (higher bands) above it — so the mean alone let bursts light the bars, mostly on the noisy low bands. Bars sit at zero in a quiet room without any manual tuning. A secondary **Noise Floor** setting (`mic_silence_gate` in config, adjustable under **Modes → Spectrum Mode → Noise Floor**) is the sensitivity of a *spectral* gate that blanks all bars when nothing audible is playing. Each band's power above its own noise threshold is counted in units of that threshold, and a band only counts once it has stayed clearly above its threshold for about 80 ms; the gate opens when the counted units add up to enough (2 at a setting of 30, scaling in proportion with the slider). Measuring against each band's own noise level means a quiet tone at 1–5 kHz opens the gate just as a bass note does — an earlier version summed raw power across all bands, so the bass dominated it and quiet treble-only sounds were ignored — and requiring a band to persist keeps one-to-three-frame noise bursts from opening it. Once open, the gate stays open for a short while (up to about a quarter of a second, in proportion to how long it has been open) after the sound dips, so the gaps between beats don't blank the bars. **Default 25; 0 disables** (the bars then show whatever is above each band's threshold). *(Semantics changed: the old gate compared time-domain RMS² with a default of 250 — it was volume-calibrated rather than correctness-calibrated, blanking clearly-detected mid-frequency tones at listening level while letting loud sub-bass open the display onto nothing but speaker-distortion hash. Users upgrading should re-tune the slider, starting at 25.)*

**Per-band scaling.** The microphone typically hears bass far stronger than the mids and treble (measured with a bass-heavy track: band 0 at ~300 vs ~4 in the mids), so scaling every bar to the loudest band left tubes 2–6 dark. Each bar is now scaled almost entirely (95 %) to 2× its *own* recent average level (rising quickly, falling over ~8 s) and slightly (5 %) to the loudest band's (which keeps a little of the bass-heavy shape), and never to less than 4× its own noise threshold so a quiet room stays quiet. Bar height follows the band's level to the power 0.6 (`SPEC_GAMMA`; lower lifts quiet bands, higher gives loud hits more punch). These values were tuned against recorded music so that the bass hits reach full height while the mids and treble move at about the level a software analyser shows, instead of everything sitting at the same middle height. Constants `SPEC_EQ`, `REF_GAIN`, `REF_UP`, `REF_DOWN` and `REF_SNR` in `microphone.c`; `SPEC_EQ` 0 gives the old all-against-the-loudest behaviour.

**Burst rejection.** The microphone also picks up brief broadband noise bursts (about one every 3–4 s, mostly a single 16 ms frame, at the same rate with music or without). The silence gate hides them in a quiet room, but with music on they used to flash most of the upper bars to full at once. A frame in which at least 10 of the 20 bars above the bass would jump to about their maximum is dropped (the bars keep the previous frame's state); at most two frames in a row are dropped, so a genuinely loud, sustained sound still gets through.

Display dynamics: band power is smoothed with a short EMA (τ ≈ 45 ms) so tones near a band boundary hold a steady bar instead of flickering between neighbours, then peak-hold applies instant attack with exponential decay (`peak × 0.85` per frame in the mic task; a second cosmetic peak-dot layer in the display falls from top to bottom in about 1 s at the default speed). The Spectrum display task runs at **50 Hz** (20 ms tick): it keeps a record of what each tube shows and sends only the bar segments (or, in the oscilloscope style, the rows) that changed, with a full repaint on mode entry, colour or offset changes and every 5 s as a self-heal; all other modes run at 5 Hz.

#### Accent-LED ripple (skipped bands)

The WS2812 accent LEDs dim themselves by internal PWM (about 1.27 kHz on the unit it was measured on), and that ripple couples
into the microphone. Measured in a quiet room, 99 % of it lands in a few narrow ranges —
1.19–1.31 kHz (the fundamental), with weaker lines near 2.5 kHz and 3.75 kHz (its harmonics) and nothing meaningful from 4 to 8 kHz — and it is zero at 0 % and 100 % brightness and strongest near
50 %. How much a given color adds is not predictable (the three channels' ripple adds with phase offsets: white came out about
2× below the sum of its channels, cyan at 50 % about 5× above it), and an earlier version that predicted and subtracted it
cost the bars their responsiveness. So those frequency ranges are simply **not analysed**: any band that sits inside one is
shown as the average of its neighbours, which keeps the display contiguous and makes the bars independent of the LED color,
brightness and mode. At the default 8 kHz top frequency the ripple bins are simply left out of the bands that contain them, and the two bands that sit entirely inside the upper range (about 2.5 and 2.9 kHz — bar 3 of the fourth tube and bar 0 of the fifth) are shown as the average of their neighbours; at a 2 kHz top frequency the masked bands are instead the two near 1.2 and 1.3 kHz. In a tone test the microphone itself hears about 10 dB less above ~2.5 kHz and about 25 dB less at 7–10 kHz than at 1 kHz (with ±10 dB of room scatter), though it still registered 8 kHz tones; the default 8 kHz top frequency gives the upper tubes treble content (hi-hats, cymbals) but at lower signal-to-noise, so lower the setting if those tubes stay dark.

| Setting | Range | Default | Description |
|---|---|---|---|
| **Display style** (Spectrum card) | Bars / Oscilloscope / Split scope | Bars | **Oscilloscope** draws the microphone waveform as a single trace across all six tubes (480 columns, about 30 ms of audio) in the LCD bar color with a dim center line. It triggers on a rising zero crossing so steady tones hold still, scales to a slowly falling peak envelope (never amplifying room noise) and goes flat while the silence gate is closed. The LED glow still follows the bands. Only the tube rows between the old and new trace are redrawn each frame. **Split scope** gives every tube its own frequency band instead (see below). |
| **Oscilloscope line thickness** (Spectrum card) | 1–8 px | 2 | Width of the oscilloscope and split-scope trace. |
| **Bar rise speed** (Spectrum card) | 1–10 | 4 | How fast a bar jumps up when a band gets louder (1 = slow and smooth, 10 = instant). |
| **Bar fall speed** (Spectrum card) | 1–10 | 4 | How fast a bar drops back (1 = lingers, 10 = drops at once). |
| **Peak dot fall speed** (Spectrum card) | 1–10 | 3 | How fast the white peak dot falls after its peak (3 = about 1.8 s from top to bottom, 5 = about 1 s). |
| **Peak dot hold** (Spectrum card) | 0–2000 ms | 350 ms | How long the peak dot waits at its peak before it starts to fall. |
| **Spectrum top frequency** (Spectrum card) | 1200–8000 Hz | 8000 Hz | Centre of the highest band; the 24 bands are spread from 280 Hz up to it. Takes effect after Save (the noise floor relearns for a few seconds). |

**Split scope** gives each tube the waveform of its own frequency band instead of one trace across all six: the microphone signal passes through six steep band-pass filters (24 dB/octave on both sides), one per tube, covering that tube's four bands from the lowest tube (left) to the highest (right) — the same ranges the bars use, set by **Spectrum top frequency**, with the top edge held at 7 kHz. Each tube has its own time scale (about 18 ms across the tube for the lowest down to 2.5 ms for the highest), its own trigger and its own level scaling, and goes flat when its bands are below the silence gate. The filters only run while this style is on.

The ripple ranges are chosen for the reference unit (`LED_RIPPLE_HZ` in `microphone.c`); LED chip batches can differ.

#### Spectrum LED Control

The LED ring behaviour in Spectrum mode is independently configurable under **Modes → Spectrum Mode → LED Source**:

| Source | Behaviour |
|---|---|
| **Custom glow color** (default) | Each LED is driven by the amplitude of its corresponding frequency band — loud = bright, silent = off. An LED only lights while at least one bar on its own tube is showing (a lit segment), so levels below what the tube displays never make it flicker. The color is set by the **LED Glow Color** picker and is the same for all LEDs. |
| **Follow accent mode** | The LEDs animate in whatever accent mode is configured (**Static**, **Breath**, **Rainbow**, or **Off**), using the per-tube colors from the LED settings, ignoring the audio by default. The LCD bars still respond to the microphone normally. |

The **LCD Bar Color** picker is separate from the LED source and always applies — it controls the color of the frequency bars drawn on the LCDs regardless of which LED source is selected. The **Peak Dot Color** picker controls the peak-hold dot that tops each bar (see "Display dynamics" above) independently of the bar color itself; defaults to white.

**Beat-reactive nudge (optional):** with **Follow accent mode** selected, an additional **Beat-reactive nudge for Breath / Rainbow** checkbox appears. When enabled, those two accent modes get an extra push (brightness surge for Breath, an extra hue jump for Rainbow) each time the microphone detects a percussive hit, on top of their normal animation. This is a lightweight broadband-transient detector, not true beats-per-minute tracking — the spectrum analyser's bands start at 280 Hz, so it reacts to snare/hihat/kick harmonics rather than a resolved sub-bass kick drum, and it won't lock to tempo the way a dedicated beat-detection algorithm would. Off by default; only has any effect for Breath and Rainbow specifically.

### SHT30 Temperature / Humidity Sensor

The **SHT30** is fitted on the Nextube PCB and shares the I²C bus with the PCF8563 RTC.

| Parameter | Value |
|---|---|
| I²C address | 0x44 (ADDR pin low) |
| Bus | Shared with PCF8563 RTC — SCL=GPIO22, SDA=GPIO23 |
| Poll interval | Every 30 seconds (background FreeRTOS task) |
| Detection | Probed at boot via `i2c_master_probe()`; if the probe fails the driver disables itself silently |

Readings appear on the **Home** tab under *Local Sensor* (temperature and humidity) and are included in the `/api/status` response as `sensor.temp_c` and `sensor.humidity`. The displayed temperature respects the **Units** setting (Celsius / Fahrenheit).

### Replacement LCD Panels

> [!IMPORTANT]
> **LCD replacement support requires firmware v1.8 or later.** Earlier versions lack the per-tube calibration settings (VCOM, gamma, column/row offsets, panel profile) needed to configure ST7735S replacement panels correctly.

The six original displays are **80×160 px ST7735 "Green Tab" IPS panels**. If one or more tubes fail they can be replaced with compatible ST7735S modules — the most common drop-in replacement confirmed to work with this firmware is:

 <img width="335" height="100" alt="image" src="https://github.com/user-attachments/assets/8837cff8-df31-41ae-81ee-644e3794f72e" />

Note the connector when purchasing

| Part number | Notes | Source |
|---|---|---|
| **LH096NT-IF09W** | ST7735S controller, 80×160 IPS, 0.96″, 4-pin FPC; confirmed working (Requires Invert Set)| [Alibaba listing](https://www.alibaba.com/product-detail/0-96-inch-Small-TFT-Display_1600887795945.html) |
| **LY096X1608TBBIG09C08** | ST7735S controller, 80×160 IPS, 0.96″, 4-pin FPC; confirmed working (No Invert Required) | [Alibaba listing](https://www.alibaba.com/product-detail/TFT-LCD-0-96-Inch-80X160_1600462526823.html) |

ST7735S panels are electrically identical to the original ST7735 but have a different factory register set: the default VCOM voltage and gamma curve produce washed, low-contrast colors on the Nextube PCB without calibration. The firmware's **Advanced LCD Tuning** settings (see below) handle this entirely in software — no hardware modification is required.

> [!TIP]
> **LCD swap guide:** For a step-by-step video walkthrough of the physical panel replacement process, see the [community discussion thread](https://github.com/MrToast99/Nextube-Remaster/discussions/35).

#### Quick-start for LH096NT-IF09W replacement panels

1. Flash firmware, open the web UI
2. Go to **Device → Advanced LCD Tuning → Panel type → Panel Profile**
3. For each replaced tube set **Profile → Vivid** and **VCOM → 40** as a starting point
4. Click **Save** and evaluate — if colors are still washed raise VCOM toward 50–60; if they look over-saturated or too dark lower it toward 25–30
5. If colors remain washed even at high VCOM, raise **Gamma Correction** for that tube (try **1.3–1.8**; higher values crush the dim tube-fill glow, which **Shadow Lift** can bring back)
6. If colors are inverted (white background appears black), tick **Color Inversion** for that tube
   - If the dim tube-fill glow disappears while the digits look right, raise **Shadow Lift** for that tube until it returns (high Gamma is the usual cause; keep it near 1.0–1.3 if you can)
   - Use the **Calibration Test Screen** (Orange + dim glow pattern) next to a stock tube to compare, and **Color Balance** to correct a pink or yellow cast
7. If there is a 1-pixel static border on the right or bottom edge, set **Column Offset → +2** and **Row Offset → +1** for that tube
8. Click **Save** — changes take effect immediately without a reboot

For fine-tuning against a stock tube — contrast, tint, the dim tube-fill glow and brightness matching — follow the [Calibration walkthrough](#calibration-walkthrough) under Advanced LCD Tuning, which uses the built-in test patterns.

> **Note on window offsets:** The LH096NT-IF09W ST7735S variant uses a frame-buffer that is 2 px wider than the visible area. Without the +2 column offset, the rightmost column of uninitialized frame-buffer appears as a thin static line. Row offset of +1 corrects the same issue at the bottom edge.

---

### Flash Layout (16MB)

| Offset | Size | Partition |
|---|---|---|
| 0x001000 | — | Bootloader |
| 0x008000 | — | Partition table |
| 0x009000 | 20K | NVS |
| 0x00E000 | 8K | OTA data |
| 0x010000 | 4.5M | app0 (OTA slot 0) |
| 0x490000 | 4.5M | app1 (OTA slot 1) |
| 0x910000 | 7M | LittleFS |

## Project Structure

```
nextube-fw/
├── .github/workflows/build.yml    # CI/CD
├── main/
│   ├── main.c                     # Application entry point + touch handler
│   ├── idf_component.yml          # Managed component dependencies (joltwallet/littlefs, etc.)
│   └── fw_version.h.in            # Version header template (processed by CMake)
├── components/
│   ├── board/include/board_pins.h # Hardware pin & display constants (incl. PIN_MIC_ADC_CHAN)
│   ├── config_mgr/                # JSON config persistence (NVS + LittleFS)
│   │   ├── CMakeLists.txt         # Injects FW_VERSION_STR / FS_VERSION_STR to all consumers
│   │   └── include/fw_version.h  # Auto-generated by CMake — do not edit manually
│   ├── display/                   # 6× ST7735 SPI display driver + mode renderer
│   ├── leds/                      # WS2812 RGB LED accent lighting task
│   ├── wled_sync/                 # Receives WLED UDP Notifier broadcasts; syncs accent LEDs to WLED color
│   ├── microphone/                # ADC mic sampling, Goertzel band analysis, peak-hold envelope
│   ├── touch/                     # Capacitive touch input (L/R = mode cycle, M = pause/resume or backlight)
│   ├── rtc/                       # PCF8563 RTC driver
│   ├── sht30/                     # SHT30 I²C temperature/humidity sensor driver
│   ├── audio/                     # DAC audio playback (WAV)
│   ├── wifi_manager/              # AP+STA WiFi (WPA2 setup AP; on-demand via LEFT+RIGHT hotkey; NVS-backed per-device PIN)
│   ├── web_server/                # HTTP server + REST API + OTA handlers + log viewer
│   ├── update_check/              # Automatic firmware update check (compares against latest GitHub release)
│   ├── ntp_time/                  # NTP synchronisation
│   ├── ha_mqtt/                   # Home Assistant MQTT auto-discovery + optional telemetry groups
│   ├── weather/                   # Weather client (wttr.in / Open-Meteo / OWM / Met.no)
│   ├── sun_calc/                  # Sunrise/sunset time calculation (NOAA algorithm) from lat/lon
│   ├── subscribers/               # Subscriber/follower counter (YouTube, Bilibili, Instagram, TikTok, Mastodon)
│   ├── periodic_net_poll/         # Shared network task: weather/subscribers/update_check polling, plus the firmware / Web UI / stock-repair / Theme Manager jobs
│   ├── u8g2/                      # Vendored u8g2 bitmap font library (fetched via CMake FetchContent)
│   └── font_render/               # stb_truetype TrueType rasterizer — PSRAM glyph cache, norm_ratio height correction
│       ├── font_render.c          # Renderer implementation (stb_truetype.h must be placed here before building)
│       └── include/font_render.h  # Public API: fr_init, fr_load_face, fr_draw_glyph_centered, fr_draw_text, …
├── data/web/                      # Web UI source (bundled into LittleFS)
│   ├── index.html                 # Self-contained SPA (English inline; i18n engine built-in)
│   ├── lang/                      # Lazy-loaded translation files (de fr es it pt nl sv no da fi)
│   └── version.txt                # Auto-generated by CMake — do not edit manually
├── helpers/
│   ├── image_converter/
│   │   └── nextube_image_converter.py # Standalone Python tool: convert & crop images to 80×160 JPEG
│   └── social_relay/
│       ├── social_relay.py        # Local HTTP proxy for YouTube & TikTok counters (auto-installs Playwright)
│       └── requirements.txt       # Optional: manual pip install list for social_relay.py
├── version.json                   # Single source of truth for firmware + LittleFS version numbers
├── partitions.csv                 # Flash partition layout (LittleFS at 0x910000, 7 MB)
├── sdkconfig.defaults             # ESP-IDF SDK config overrides
└── CMakeLists.txt                 # Project build file
```

## License

MIT License. This is an independent community project with no affiliation to Rotrics.

## Community

**A big thank you to Andrew Lau** for sharing and promoting this firmware in the Nextube Facebook community — it's genuinely appreciated!

I'm not really active on Facebook, so if you have a bug report, feature request, or question, **GitHub is the best place to reach me**: open an [issue](https://github.com/MrToast99/Nextube-Remaster/issues) or start a [discussion](https://github.com/MrToast99/Nextube-Remaster/discussions) and I'll get back to you there.

## Acknowledgements

- [previoustube/previoustube](https://github.com/previoustube/previoustube) — pioneering reverse engineering of the Nextube hardware
- The original firmware strings analysis provided the complete API surface, task architecture, and peripheral configuration

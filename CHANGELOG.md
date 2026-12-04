# Changelog


## [1.22.2] - 2026-12-04

### Changed
- **The tubes start on after a restart.** The middle button and Middle Button Timer no longer save the display on/off state, so a restart or power cut brings the tubes back on. Switching them no longer waits on a flash write, so the click sound and the switch itself are quicker.
- **Home Assistant "off" survives a power cut.** If the Nextube Display switch was turned off from Home Assistant, the tubes stay off after a power cut until Home Assistant turns them on or you tap the middle button.
- Switching the tubes off with the middle button now takes effect immediately.

### Fixed
- With **Turn LEDs off while the tubes are off** enabled, the rear LEDs could trail the tubes by up to about a quarter of a second when switching. They now switch together with the tubes. (#125)
- Changing the brightness setting while the tubes are switched off no longer lights them. (#125)

## [1.22.1] - 2026-12-02

### Added
- **Turn LEDs off while the tubes are off**, a new option (Appearance, LED Accent Lighting). When on, the rear accent LEDs go dark and come back together with the tubes when you press the middle button or use the Home Assistant display switch. Off by default, so nothing changes unless you enable it. (#123)
- **Middle Button Timer**, a new setting (Device, above Audio Settings) that lets you hold the middle button for about a second to switch the tubes off for the number of minutes you set (up to 24 hours), then back on. A tap still switches them on or off and ends the timer early. The timer does not survive a power cycle or restart: the timer is cancelled and the tubes come back on at startup. Off by default.

## [1.22.0] - 2026-11-17

### Added
- **External weather** can now drive every weather panel: a push can also carry wind (`wind_kph`, `wind_mph` or `wind_ms`), rain rate (`precip_mm`), today's measured low/high (`day_min_c` + `day_max_c`), cloud cover (`cloud_cover_pct`), air quality (`us_aqi` / `european_aqi`) and the 24-hour rain/snow outlook (`outlook_mm`, `outlook_snow_cm`, `outlook_prob`) (#121, #122).
- **External weather** readings can be set to go stale: send `max_age_min` and the weather panels show `--` once the last push is older than that, instead of keeping an old reading on screen (#121).
- **External weather: Fill gaps from Open-Meteo**, a new option (Modes, Weather). When on, wind, the rain/snow outlook, air quality and the daily range that your push doesn't supply come from the free Open-Meteo service, using the `lat`/`lon` you push. Before, these stayed empty on the External source (#122).

- **Energy panel** and **Energy mode** for Home Assistant energy data. The Tube 5/6 panel shows grid balance (green = exporting, red = importing), solar and battery. The new **Energy mode** has its own pages and page timer: a six-tube flow diagram (solar to home to grid, with the battery), power now, **today's kWh** (solar produced, bought, sold), and home use today. Home Assistant pushes the numbers to the new `POST /api/energy` every 30 seconds or so; a source you don't have (no battery, no solar) is left out, and one that stops reporting shows `--`. A Home Assistant blueprint sets up the sending side from the UI (pick your sensors, units are detected), and the README has the plain-YAML version too.
- **Weather and Energy data over MQTT:** Home Assistant can now push the same JSON as `POST /api/weather` and `POST /api/energy` to `nextube/<hostname>/weather/set` and `energy/set`, with no REST command or token. Retained messages work: add a `ts` timestamp and a message older than 10 minutes is ignored. The Energy blueprint sends over MQTT by default.
- **Nextube weather**, a new Home Assistant blueprint for the External weather source: pick your temperature, humidity, pressure, wind, gust, direction and rain sensors (units are detected) and it sends them over MQTT. The README's Home Assistant setup is now one section covering both blueprints.
- **Station panel**, a new Tube 5/6 info panel and Weather-mode page: pressure with a rising / steady / falling mark, wind direction (a compass and letters in your language) with the gust, and rain so far today. Pressure, direction, gust and rain today come from Open-Meteo on every weather source, or from your own push (`pressure_hpa`, `wind_dir_deg`, `wind_gust_kph`, `rain_today_mm`, optional `pressure_trend`). New **Station units** setting (follows the wind units by default; hPa, kPa or inHg) (#121).

- **Info panel font**, a new setting in the Font section, under its colour and shadow (Appearance, Clock face): the labels and info panels can use their own font, e.g. a plain one like Roboto with a decorative clock font like Kings. The default, *Same as digit font*, changes nothing.

### Fixed
- Firmware updates are safer: before anything is erased, the clock now checks the whole new firmware (its structure, checksum and built-in hash), so a damaged or cut-short file is refused with the reason and nothing is written. An update also no longer fails just because memory is fragmented; the clock frees its picture and font caches first and tries again.
- A decimal point in a TTF font now sits on the baseline of the digits, like the built-in font does, instead of floating mid-tube.
- Cloud cover and the current rain rate (which scale the WeatherLive sky) were never read from Open-Meteo, because the request also asked for its older wind block, which makes it leave out the newer one. Wind, cloud cover, rain rate, pressure, gusts and wind direction now all arrive.
- Wide letters such as the W in "NW" no longer run off the edge of the tube on the Station panel; text on the Station and Energy panels is now sized to its real width.

- After a firmware or web UI upload, the update page no longer depends on the clock's `.local` name coming back. It also checks the clock's IP address and, if the name still doesn't resolve after 20 seconds, carries on at the address; it waits up to 4 minutes before giving up.

### Changed
- The Digit font picker now sits in the Digit section, above Night color set, and the Info panel font picker lines up with the Font section's colour row.
- The Station panel redraws much faster on animated faces such as WeatherLive.
- About 50 KB of the clock's scarce internal memory is freed by keeping the device log and the Album picture list in PSRAM, which helps keep updates and Wi-Fi stable.
- The log now says why an Album picture does not show: a file over 200 KB, one that is not a `.jpg`, one past the 64-picture limit, or a JPEG the clock cannot read (progressive, CMYK or larger than the tube; the image converter fixes these). With display debug logging on, it also lists which picture each tube shows as the album rotates (#120).

## [1.21.1] - 2026-11-04

### Added
- **Better colour pickers** in the web UI, on every device: clicking a colour swatch opens a small window with a hex box, RGB sliders and typeable number boxes, chips for common and recently used colours, and a button for the browser's own picker. On a phone it slides up from the bottom.
- The firmware version in System, About is now a link to that version's release notes on GitHub (#116).

### Changed
- Time zone data updated to IANA 2026f: Cuba (**America/Havana**) skips the 1 November 2026 fall-back and stays on UTC−4 until November 2027. If you use that zone, the page will offer to update it.

## [1.21.0] - 2026-10-24

### Added
- **Automatic Firmware Update** (System tab): the clock can install new releases by itself once a day, inside a 2-hour window you choose. It installs the firmware and then the matching web UI, and only when the release carries both files with their SHA-256 hashes. Choose patch releases only or any stable release. A **Check now** button shows what the clock would do. The next time you open the web UI after an automatic update, a banner says which version the clock updated from and to, with a link to the release notes, until you click OK. A version that was rolled back, or failed twice, is not tried again.
- **Rain / snow outlook** weather page (Weather mode, off by default): the next 24 hours of precipitation as a smooth curve across all six tubes, with the first wet spell in words (kind, start time, in how long, how heavy, how likely, for how long), or DRY NEXT 24H. The same forecast is also a **Rain / snow outlook** info panel for Tube 5/6 in 24H Custom (first wet spell in three lines plus the 24-hour curve; DotMatrix keeps a pixel bar graph), and is available to Home Assistant as three new sensors (next precipitation type, minutes until it starts, amount) and in the status data.
- **Large sunrise / sunset times** option for the Sunrise & Sunset weather page (off by default): shows the sunrise and the sunset on separate screens, one big time each, laid out like the clock so it reads from across the room.
- **Advanced LCD Tuning** (formerly Advanced Display) can show your edits on the clock before you save them: flip between **A · Saved** and **B · Edits**, or tick **Live** to see every edit as you make it (the saved values come back by themselves after 5 minutes). A bar stays pinned with the tube picker and **Copy from**, the settings are grouped (Panel type, Position, Brightness and shadows, Color matching, Fine-tuning), and a dot marks every setting that differs from its default.
- **Reset tube settings** at the bottom of Advanced LCD Tuning: puts one tube, or all six, back to the default panel profile and VCOM, gamma, color inversion, window offsets and brightness, shadow, color, curve, pedestal and black level trims. Nothing changes on the clock until you press Save.

### Changed
- **The web UI is reorganised into six tabs: Home, Appearance, Modes, Connections, Device and System.** Appearance holds Theme (with the Custom face settings), Clock face, Brightness and night, LED Accent Lighting, Theme Manager and Theme Rotation; Modes holds Enabled Modes, Mode Rotation, Weather, Social Media Counters, Album and Spectrum; Connections holds WiFi, Setup AP, Home Assistant MQTT and WLED Sync; Device holds Date and time zone, the indoor sensor, audio, Scheduled Anti Burn-in and Advanced LCD Tuning. System is as before, minus Setup AP. One floating **Save** button replaces the per-section Save buttons. Your settings are not affected.
- The web page loads faster on a freshly flashed clock: the LittleFS image now carries the compressed page (about 196 KB instead of 727 KB), the same as a clock that has had a Web UI update, and the release-notes renderer is only fetched when you open an update's notes instead of on every page load.
- Typing in the settings is lighter: the page no longer re-reads every field twice per keystroke to decide whether to show the Save button.
- The weather pages and the Tube 5/6 info panels are now handled from one shared list in the settings code, so adding a panel later touches one place. Your saved settings and the settings file format are unchanged.
- The wind icon on the Wind page and the Tube 5/6 wind panel is redrawn with three flowing streaks that curl at the ends.
- Time zone data updated to IANA 2026e: Manitoba (**America/Winnipeg**, also **America/Rainy_River**) moves to permanent UTC−5 on 31 October 2026, so the clock stops changing for daylight saving there.

### Fixed
- The online updater should no longer end with "Web UI update: device unreachable" when the Web UI was in fact installed: if it cannot read the update status, it now checks the Web UI version on the clock and finishes normally once it matches.
- Flashing firmware again within a few minutes of a previous flash now says the clock is still checking the last update and how long to wait (or to restart it), instead of "OTA begin fail".
- After flashing firmware or a Web UI file from the Update tab, the page now reconnects and reloads by itself instead of ending with "Device did not come back online" while the clock was in fact back.
- The online updater now reads the Web UI update's progress even when the clock does not accept the page's login right after the reboot, and if you reload the page while an update is finishing, it picks the progress up again instead of leaving you guessing.
- Uploading a large file in **LittleFS Files** no longer fills the page with "API error" toasts: status checks pause during an upload, and a failed background status check now only turns the connection indicator to Offline.
- Jumping to a setting from the search box on the Appearance tab no longer leaves the match hidden under the pinned live preview: the page now scrolls it into view below the preview, showing the whole card when it fits.
- **Anti Burn-in / LCD Refresh** now keeps full control of its tubes: WeatherLive and other modes' animations, info panels, labels and fallback fills could draw over the solid color or test pattern for a moment, and now they are blocked from tubes the refresh is using.
- The Time Zone list now shows the zone you saved, not the first zone that shares its rule: Australia/Sydney no longer appears as Antarctica/Macquarie, and saving no longer swaps the stored zone name for the other one. The selected zone is also highlighted and centered in the list when you open the tab.

## [1.20.1] - 2026-10-15

### Added
- **Split scope** Spectrum display style (Spectrum settings → Display style): six band-pass filters split the microphone signal by frequency and each tube draws the waveform of its own band, lowest tube on the left. A tube goes flat when its band is quiet, and the line thickness setting applies to it too.
- Removing a theme in the **Theme Manager** now shows a progress bar on its row, like installing does.
- A green mint **Nixie Cage** variant (hex mesh cage with a mint glow) in the **Theme Manager**.
- The Theme Manager now checks the catalog by itself once a day (while automatic update checks are on), and opening the web UI shows a toast with an **Open** button when an installed theme has an update.
- The Theme Manager catalog can now list about 110 themes (it was limited to about 28); the clock saves previews for the first 64.

### Changed
- A new firmware is now only kept once it has stayed up for 3 minutes (or after you restart the clock yourself); if it crashes or the clock is reset before that, it automatically returns to the previous firmware. Before, a build that started fine and failed a minute later was never rolled back.
- The first 24 hours of uptime after an update are now a probation: if the new firmware crashes or is reset by the watchdog twice within an hour of uptime, or three times in all, the clock goes back to the previous firmware by itself. Power cuts, brown-outs and restarts you trigger do not count.
- The **OTA rollback** banner now explains that the new firmware was reset before it was confirmed (a crash, a watchdog reset or a power cut within 3 minutes of the update) or crashed repeatedly during its first day, and is translated into all 12 languages.

### Fixed
- Changing the WeatherLive font, digit or shadow color (or the font), or the Custom face background, while the clock was showing a weather panel, the date or a social counter (YouTube, Instagram, TikTok, Mastodon) did not show until the clock face next redrew, for example after a mode rotation, and these modes could show plain white text or the plain sky after a restart. They now use the current settings right away.
- Firmware updates (Update Now), Web UI updates and Verify & Repair Stock Files could fail to start with "Task create failed" once the clock had been running a while and its free memory was fragmented (rebooting first was the workaround). They now run on a task that is set up once at startup, so starting one no longer needs any free memory.

## [1.20.0] - 2026-10-11

### Added
- **Shadow Lift** (Display → Advanced Display) — a per-tube slider that brightens only the dark parts of the picture, for replacement panels (e.g. LH096NT-IF09W) that lose the dim tube-fill glow once gamma/VCOM are tuned to keep the digits orange. Black stays black and bright digits are unchanged.
- **Color Balance** (Display → Advanced Display) — per-tube red / green / blue gain sliders, to correct a tint on a replacement panel (for example orange looking pink or yellow next to a stock tube).
- **Channel Curves** (Display → Advanced Display) — per-tube red / green / blue gamma shaping, to fix the color of the dim steps on a replacement panel independently of the bright ones (for example dim oranges turning purple).
- **Black Pedestal** (Display → Advanced Display) — per-tube red / green / blue sliders that raise what pure black is drawn at, so a replacement panel whose black leaks blue can be neutralized.
- **Black Level** (Display → Advanced Display) — a per-tube slider that pushes the darkest pixels to pure black, removing faint haze in dark areas of a replacement panel.
- Spectrum now ignores the narrow frequency ranges where the accent LEDs' PWM ripple lands (mainly about 1.2–1.3 kHz at the default range), showing those bars as the average of their neighbours. This stops the LEDs making the bars flicker for any color or mode, without slowing the bars down.
- **Spectrum top frequency** (Spectrum settings) — the six tubes now span 280 Hz up to an adjustable top (1200–8000 Hz, default 8000 Hz) instead of a fixed 280–3800 Hz. The analysis now reaches 8 kHz (it used to stop at 4 kHz), so the treble tubes can follow hi-hats and cymbals. The default spreads the whole range across the six tubes; set it lower (for example 2000 Hz) for a narrower slice of the range the microphone hears best. After updating, capture the quiet-room baseline again (the old one is ignored automatically).
- **Polish** added: the whole web interface is translated, and Polish can be chosen as the clock's display language for the day, month and Indoor/Outdoor text on the tubes (written without Polish accents there, for example Sr for Śr, because the tube font only has Latin-1).
- **Theme Manager** (Display tab) — download extra themes and colour variants from the project's repository, and remove the ones you don't use. Each theme shows a strip of its digits 0–9 (saved on the clock when the catalog loads, so they show from the clock itself) that you can click to see all ten digits at their real tube size (loaded from the repository when you click), a download is checked against a hash before it is installed, and an **Update available** tag appears when the repository has a newer version. When the catalog loads, a theme folder already on the clock is checked against it: an exact match is recognised (so updates work from then on), a modified or older copy shows **Differs from catalog** with an Update button (the **Verify installed** button re-checks every installed theme the same way, so one with a changed or missing file is flagged too), and a theme whose folder is missing is offered as a download. Removing the theme in use switches the clock to WeatherLive, older themes such as NixieOY are listed under **Legacy**, and a saved theme whose folder is missing falls back to Nixie (or WeatherLive if Nixie is missing too).
- Verify & Repair Stock Files and the missing-files banner no longer look at theme folders (the Theme Manager installs, updates and re-downloads those), so a theme updated there is never reverted to the version the firmware shipped and removing one never needs an exception.
- The Theme Manager keeps its catalog and previews on the clock, so they are still there after a reboot or a firmware update instead of needing a new **Refresh** (a LittleFS flash clears them).
- **Spectrum display style** (Spectrum settings) — choose **Bars** or **Oscilloscope**. The oscilloscope draws the live microphone waveform as one trace across all six tubes in the bar color, with a faint center line; it holds still on steady tones, scales itself to the loudness and goes flat when the room is silent. **Oscilloscope line thickness** sets the trace width from 1 to 8 pixels.
- Spectrum now redraws only the parts of the tubes that changed, so the bars and the oscilloscope update up to 50 times a second instead of 20 and use about half the display CPU.
- **Bar speeds and peak dot** (Spectrum settings) — new sliders for how fast the Spectrum bars rise and fall, how fast the white peak dot falls, and how long it holds at its peak before falling. The defaults are a slightly softer rise and fall (4), a slow peak dot fall (3) and a short peak hold (350 ms).
- Spectrum's **custom glow color** now only lights an accent LED while at least one bar on the same tube is showing, so faint noise-level activity no longer makes the LEDs flicker when the tubes look empty.
- A **↺ reset** button beside every per-tube calibration slider (Display → Advanced Display) puts that one slider back to its neutral value.
- **Calibration Test Screen** (Display → Advanced Display) — shows a test pattern (orange with dim-glow swatches, grey ramp, color bars or full white) on the tubes you choose, through each tube's full correction settings, so replacement panels can be tuned side by side with a stock tube. Stops by itself after 5 minutes.

### Fixed
- Booting into Spectrum mode skipped the boot animation and then lagged until startup finished, because the visualizer and microphone started while Wi-Fi was still connecting. Spectrum now shows the boot animation until the network is up (at most 30 seconds), like the weather modes, and the microphone stays off until then.
- The clock could reset with a stack overflow in the background check for missing stock files (a few seconds after startup, or after a Web UI update). That check now has more stack space.
- In a quiet room the Spectrum bars on the first two or three tubes flickered on bursts of low-frequency noise. Each frequency band now has to rise clearly above its own noise level before it shows, which quiets the noisy low bands the most and leaves the quieter bands just as sensitive.
- With bass-heavy music only the first Spectrum tube moved: every bar was scaled to the loudest band, so the quieter mid and treble bands stayed below the cut-off and dark. Each bar is now scaled mostly to its own recent average level.
- Spectrum's silence gate (the **Noise Floor** setting) now judges each frequency band against its own noise level instead of summing raw power, so quiet single tones and treble-only sounds light the bars where they used to be ignored, and brief noise bursts open it less often.
- Spectrum bars lost their response to sustained loud music, especially bass: the clock's adaptive noise floor drifted up to the music's own level and then subtracted it. The floor can now rise to at most twice the quiet-room level it learned (or your saved baseline).
- Spectrum bars could drop out on loud, close-up beats (for example a strong kick drum right after quiet): the clock's guard against Wi-Fi interference spikes mistook them for interference and threw them away. It now waits one frame (16 ms) to see whether the burst is gone before discarding it.
- Switching the accent LEDs back to **Static** after Breath, Rainbow, Off, WLED or Sun/Moon (or after Spectrum's reactive glow) with the same color and brightness as before could leave them stuck on the previous effect's last color, or dark, until you changed the color or brightness. They now repaint as soon as Static takes over again.
- Replaced theme artwork (a Web UI update, Verify & Repair, or files you upload or delete in the LittleFS file browser) kept showing the old images on the clock until you switched themes away and back. The clock now refreshes its theme images by itself a moment after the files change.
- A Web UI update or hotpatch could re-create part of a built-in theme you had deleted (and excepted under Missing built-in files) — the update wrote back whichever of its files it shipped, leaving a half-installed theme in the list. Updates now leave excepted files alone.
- Changing LCD brightness from the web UI or Home Assistant took about 45 seconds to reach the new level instead of changing right away — the slow fade meant for Night Mode's start and end was also applied to manual changes. Manual changes now apply immediately; Night Mode still fades.
- The Display tab's Live preview showed the time in the browser's timezone instead of the clock's, so it could be hours off from the Dashboard. It now follows the clock's own time.

## [1.19.0] - 2026-09-29

### Added
- New **Segments** clock theme — a procedural 16-segment display font (like DotMatrix, no images to install), with independent on/off segment colors.
- Home Assistant MQTT now exposes a **Nextube LED Brightness** slider (0–100) alongside the existing display Brightness one, so the rear accent LEDs can be dimmed or turned off from HA automations independently of the tube backlight.
- Home Assistant MQTT now also exposes a **Nextube LED Mode** selector (`Static` / `Breath` / `Rainbow` / `Off` / `WLED` / `SunMoon`) — the LED Accent Lighting mode (Display tab) can now be read and changed from HA automations too, not just its brightness. `WLED` only appears when WLED Sync is enabled and running.
- **Scheduled Anti Burn-in / LCD Refresh** (Display tab) has a new **Quick Refresh** button — runs a one-off 5-minute color-cycle recovery on all 6 tubes right now, without waiting for the next scheduled run or needing the schedule enabled at all.
- The Scheduled Anti Burn-in / LCD Refresh schedule now offers a **Daily** option alongside the existing Weekly and Monthly ones.
- While an Anti Burn-in / LCD Refresh session is running (scheduled, manual or Quick Refresh), the Display tab shows how long is left and a **Cancel** button to stop it early.
- **Display** tab has a new **Live preview** at the top: six tubes showing what the clock would look like with your current settings, before you save — the selected theme's real digits, your time format, and the accent LEDs as a glow above each tube. It stays pinned at the top while you scroll through Display Settings, and can be switched off (saved with your other settings). Replaces the smaller preview that only appeared for the Custom face. DotMatrix and WeatherLive/Custom faces are drawn the same way the clock draws them — including WeatherLive's live sky from your current weather, sun/moon, clouds, rain and snow, and the 24H Custom info panels on every theme.

### Fixed
- 24H Custom info panels on the RetroPaper theme (air quality, wind, temperature, humidity, outdoor temp/humidity) drew their text with a dark shadow that smudged the ink-on-paper look; on light themes they now use the theme's ink color with no shadow. On the other themes, these panels no longer pick up the Custom face's shadow settings.
- Scheduled Anti Burn-in / LCD Refresh could skip a day it should have run — once the scheduled hour had passed on a day that wasn't due (e.g. Weekly, not a Sunday), changing the schedule later that same day didn't take effect until the next day. It now takes effect immediately, and a restart during the scheduled hour no longer starts a second run.
- The web UI and Home Assistant connection could become slow or drop during an Anti Burn-in / LCD Refresh color-cycle session, especially on the animated WeatherLive face — the tubes were being repainted many times a second with the same color. They're now repainted only when the color changes (plus a light refresh every couple of seconds).
- Anti Burn-in / LCD Refresh (scheduled or manual) could get stuck showing indefinitely, needing a power cycle to recover — its session timer compared against the clock time, so an NTP time correction arriving while a session was running could push the "done" time out of reach for hours or longer. It now times itself independently of the clock, so a time correction can no longer extend or cancel a running session.
- The Online Updater's changelog preview was capped at a fixed 160px tall regardless of screen size — cramped on a desktop monitor with room to spare, and on a very short viewport (e.g. a phone in landscape) the whole dialog had no fallback if it ran out of room. It now scales with the window (up to 400px), and the dialog itself gains its own scrollbar as a last resort so nothing can ever be pushed off-screen with no way to reach it.
- Weather Mode's Outdoor/Indoor Temperature and Humidity panels always showed an "Out"/"In" label, even with only one of the two enabled. The label now only appears when both the indoor and outdoor version of that panel are turned on.
- On asset (JPEG) clock themes and the static Custom/WeatherLive face, the once-a-second blinking colon kept overwriting tube 2 during a running Anti Burn-in / LCD Refresh session (scheduled, manual or Quick Refresh) — causing that tube to flicker between the colon and the intended solid color-cycle fill instead of holding steady like the other tubes.

### Changed
- Updated the Markdown renderer behind the Online Updater's changelog preview (nine major versions newer) — more correct GitHub-flavored Markdown rendering. Now shipped unminified as `marked.js` (~45 KB) rather than the old `marked.min.js` (~36 KB minified) — a small size tradeoff not worth adding a minification build step for. Applying this update (Web UI Update or Online Updater) automatically removes the old `marked.min.js` left behind by the previous build, rather than leaving it to waste space forever.
- The web UI's section headers, Dashboard tiles and Quick Actions buttons now have icons, matching the tab icons.
- Renamed the Home Assistant MQTT **Nextube Brightness** entity to **Nextube LCD Brightness**, to distinguish it from the new Nextube LED Brightness slider. The entity itself is unchanged (same unique ID and topics), so existing automations referencing it keep working — only the friendly name shown in HA updates.
- During the Night Mode window, the HA LCD and LED Brightness sliders now set the night brightness they're showing, instead of silently changing the daytime value and snapping back.
- A new **Nixie** theme (new tube artwork) is the default, replacing NixieOY, and comes with colour variants (Wire, Cage, and "true order" versions of each) that can be downloaded from the **Theme Manager**. NixieOY is not lost: it moves to the Theme Manager's **Legacy** section, where it can be downloaded again, and clocks that already have it keep it until you remove it.
- **Formula1**, **GlitchGR** and **LightFuture** are no longer built into the firmware (about 700 KB smaller). Clocks that already have them keep them; they can be downloaded from the **Theme Manager** whenever you want them.
- Retired the **RedDigits** theme — the new **Segments** theme covers that look.
- Verify & Repair Stock Files no longer stops and asks you to use LittleFS Recovery once more than 25 files need fixing — one Verify & Repair pass now repairs everything found, reusing the same connection for the whole run instead of reconnecting per file. Past 25 files it still notes that a full reflash may be faster, but keeps going either way.
- Renamed the **Check & Repair** button to **Verify & Repair**, matching its own card's title, and the **Enable auto boot-up check** toggle to **Enable auto boot-up scan** — both used "check" for two different things (a quick presence scan vs. a full content verification), which read as more related than they are.

## [1.18.5] - 2026-09-18

### Added
- The "Missing built-in files" banner has a new **Manage exceptions** option, for anyone who's deliberately removed stock themes to save space. It lists exactly what's missing — grouped by folder, so removing a whole theme is one click — and whatever you uncheck is remembered and never flagged as missing again, while anything genuinely new going missing later still shows up normally. The saved list is also viewable anytime via a new **Manage exceptions** button under System → Verify & Repair Stock Files, with a Remove option per entry. Fully translated into all 10 supported languages.
- Verify & Repair Stock Files has a new **Enable auto boot-up check** toggle (on by default) — turning it off skips the automatic scan a few seconds after every boot, while Check & Repair and the exception picker both keep working on demand.
- System → LittleFS Files uploads (single files or a whole folder) now show a live progress bar and status line ("Uploading (3/12) filename.jpg… 45%") instead of a single "Uploading…" toast with no feedback until it finishes or fails.
- The time zone list (Network → Time Zone) is refreshed from the current IANA time zone database — includes recent real-world changes such as Alberta/BC/NWT (Canada) and Morocco dropping seasonal time changes, and Moldova's DST transition time shifting slightly. If your saved time zone's rule changed, or if it was removed, a banner now explains what happened as soon as the page loads — regardless of which tab you're on. Where a one-click fix is available, clicking it jumps straight to the Time Zone field and briefly highlights it so you can see the corrected value before saving.

### Fixed
- Uploading a folder full of files was much slower than it needed to be — the device re-checked free space from scratch before every single file (a scan that takes a couple of seconds on its own), so a folder of even a few dozen small files spent most of its time checking space rather than transferring it. It now trusts its last check as long as there's comfortable headroom, and only re-scans for real when getting close to the limit.
- Applying a Web UI update (or LittleFS hotpatch, or running Check & Repair) took far longer than the "extraction took N ms" it reported — after copying the new files, the device also ran its full missing-file scan before letting anything resume, adding 10-15+ seconds that never showed up in that number. One real device measured a ~34s stall for a ~2.6s update. That scan now runs in the background afterward instead, so the update finishes and the device comes back immediately; the missing-files banner just catches up a moment later.
- Instagram's **Internal** fetch method (Services → Instagram) rejects most direct requests from the device outright regardless of the exact request sent, so **Relay** (via `social_relay.py`) is now the default and recommended method, with a clear note next to Internal that it's likely to fail. 
- Updating the time zone list or a translation file (`zones.json`, `lang/*.json`) could leave every already-open browser tab showing the old content for up to an hour after the new file landed on the device, with no way to tell — the browser was trusting its own cached copy instead of asking again. Those two file types are now always re-checked with the device on load.

## [1.18.4] - 2026-09-13

### Added
- **Controlled boot** — the tubes now show a small animated shape (pulsing, rotating, cycling color/shape) instead of placeholder/dashes content until NTP time, weather, or a configured social platform's data is actually ready, then cut straight to a complete frame. Clock/Date/Album/Spectrum resolve almost instantly; Weather mode, a WeatherLive/Custom-face sky, or a configured social mode wait longer, capped at 30 s so a device that can't currently reach its configured WiFi doesn't animate forever. A never-configured device still gets AP-PIN setup immediately regardless.
- WeatherLive's sky now scales cloud density/opacity and rain/snow intensity continuously from the actual cloud-cover % and precipitation rate instead of a fixed value per condition icon — a light drizzle now reads visibly sparser than a downpour.
- Diagnostic: every HTTP-triggered reboot path now logs the requesting client's IP address just before restarting, to help trace the source of an otherwise-unexplained reboot.
- Settings → System → Debug logging now has a **Persist across reboot** option, so a chosen subsystem's verbose logging survives a restart instead of resetting to normal — useful for catching boot-time issues that happen before you can react.
- Spectrum mode's LCD peak-hold dot was hardcoded white — it's now a configurable color (Display → Spectrum Mode → Peak Dot Color), independent of the bar color. Defaults to white.

### Fixed
- The shared backlight came up to ~50% brightness immediately at init, before any tube panel had actually been reset — so it was lit while tubes still showed reset garbage, then flashed per-tube as they finished initializing. It now starts fully off and only ramps up once real content (or the boot splash) is ready.
- Web UI: saving *any* setting could silently revert the device to whatever mode was active when the settings page first loaded, if the mode changed afterward (Dashboard buttons, touch panel, Home Assistant, WLED rotation) without a page reload. The dashboard's status poll now keeps that cached mode in sync.

### Changed
- Web UI: System → Firmware Update (OTA), Web UI Update, and LittleFS Recovery — previously three separate cards scattered across the System tab — are now one **Firmware & Filesystem Update** card, each in its own expandable section, with a brief note on what each is for and the order you'd normally reach for them (firmware, then Web UI, with LittleFS Recovery as the optional full data-partition reflash). No change to what any of the three actions themselves do.

## [1.18.3] - 2026-09-10

### Added
- **Indoor Temperature / Indoor Humidity panels** (Weather Mode) — two new rotating panels showing the clock's internal SHT30 sensor reading, alongside the existing outdoor Temperature/Humidity/Sunrise & Sunset/Wind/Daily Hi-Lo panels. Off by default; enable them under Services → Weather → Display Panels (a unit without the sensor never rotates into them). Laid out like their outdoor counterparts, and every Weather Mode temperature/humidity panel now carries a small "In"/"Out" label so indoor and outdoor readings are never mistaken for each other.
- **Pause Rotation** control (Dashboard → Quick Actions) — freezes the current mode without touching the Mode Rotation setting itself, so the configured interval, weights, and mode list are all preserved; a timed pause auto-resumes on its own, and resuming (manually or automatically) always picks the schedule back up on a fresh dwell instead of possibly jumping immediately. Doesn't persist across a reboot (always starts unpaused). The durations it offers are configurable under Display → Mode Rotation → "Pause Rotation timers": an "until turned back on" option and a comma-separated list of hour values (e.g. `1,2,8`). When only one option is configured the button is a plain pause/resume toggle with no menu.

### Fixed
- Web UI: on narrow phone screens (iOS Safari, ~390px wide), the Display → Advanced Panel Profile and Window Offset tables' last column (VCOM / Row) could run off the right edge of the screen — the per-tube control blocks now use a much smaller side indent on small screens, matching the space actually needed. The Color Inversion checkboxes' text also visibly overlapped on real iOS Safari even after that fix (a per-item width that fit fine in desktop testing didn't hold up against the device's actual font/checkbox rendering) — they now use a fixed 2-column grid on small screens instead of trying to fit 3 across a single flexible row. iOS Safari also rendered a large gap between each checkbox and its "Tube N" label (the checkbox's native box was sized well beyond its visible square) — checkboxes site-wide now get an explicit, fixed size instead of leaving it to each browser's own native control sizing. (#88)
- A sustained Home Assistant MQTT reconnect failure (e.g. the broker's hostname no longer resolving) could permanently pin one of the web server's 12 available connection slots per Firmware/Filesystem Update, LittleFS hotpatch, or Verify & Repair Stock Files request made while MQTT was stuck reconnecting — each of those waited indefinitely for MQTT to fully stop before proceeding, so a wedged MQTT client meant that wait, and the browser's connection, never returned. The wait is now capped at 3 seconds; past that it proceeds without further waiting instead of hanging. This underlying wait has existed for longer than this release, but a change in this release also made the Partial/Full Factory Reset paths depend on it for the first time.
- Web UI: the dashboard's background status poll (every 5s) had no timeout and no guard against overlapping requests — if the device was ever slow to answer for any reason, every 5s added another pending connection on top instead of waiting for the previous one, so a single slow response could snowball into several. It now skips a tick if the last poll hasn't returned yet, and gives up after 8s instead of waiting indefinitely.
- Web UI: on iOS 15 and older, the page loaded but never actually connected — the status poll above used `AbortSignal.timeout()`, unsupported before Safari 16, which throws immediately and silently aborted the whole first-connect sequence before it ever reached the dashboard. All uses of it across the page (status poll, firmware/filesystem update, stock-file repair, first-time-setup redirect) now fall back to an equivalent manually-timed abort on older Safari instead.
- Web UI: System → Web UI Update ("Upload & Apply") could pop a spurious "API error" toast partway through — unlike the firmware/filesystem update flows, the Web UI hotpatch never paused the dashboard's background status poll, so a `/api/status` request that stalled behind the ~minute-long LittleFS write would hit the poll's new 8-second timeout and surface as an error even though the update itself was fine. The hotpatch now suppresses the poll for its duration like the other update flows, and `/api/status` no longer opens `version.txt` on every call (it's cached alongside the filesystem-usage figures, re-read only when a hotpatch/pull/OTA changes it).
- Hardened the "stop Home Assistant MQTT before a flash write" step used by every OTA / Web UI Update / hotpatch / stock-file repair. The bounded stop could still fall through to a direct, unbounded `esp_mqtt_client_stop()` if its worker task couldn't be created (most likely right after boot, when internal RAM is most fragmented and the MQTT client is most likely wedged mid-first-connect — exactly when that call blocks). It now retries the worker briefly and otherwise skips stopping MQTT rather than blocking the update; the wait is also shorter (1.5 s) and `ha_mqtt_resume()` waits for any overrunning background stop so the two can't race. Separately, the online updater's post-reboot Web UI pull could hang with the wait screen never appearing on the tubes: a `/api/status` filesystem-usage poll landing in the narrow window just before the pull marks itself active would park the display via the reference-counted path, then unpark it when that poll finished — resuming the display task while the pull was still drawing the wait screen, so both hit the SPI bus at once ("previous polling transaction not terminated") and the pull wedged on the corrupted transaction. The wait-screen park is now a distinct one-way hold that the reference-counted pause/unpause can't release, and `/api/status` skips its walk outright while any update is active.
- Saving settings re-applied the NTP servers, timezone, audio-enabled flag, and SHT30 temperature offset every time, even when none of those fields changed — restarting the SNTP engine and logging "NTP servers updated" / "Timezone updated" / "audio_set_enabled: change saved" / "Temperature offset set to …" on every unrelated save. Each is now applied only when its own value actually changed, matching how the display appliers (VCOM, gamma, offsets, …) already worked.
- Internal-RAM fragmentation grew slowly over long uptime with a dashboard tab left open, since `/api/status` (polled every 5s) rebuilds its whole JSON response from scratch each time, and every one of those small tree-node allocations previously landed in the same limited, fragmentation-prone internal-RAM region as WiFi/crypto's DMA-sensitive buffers, for no reason — nothing about a JSON tree needs DMA. All JSON building/parsing firmware-wide (this endpoint, weather data, etc.) now allocates from PSRAM instead.

## [1.18.1] - 2026-09-06

### Fixed
- Home Assistant showed the clock's Mode and Theme as "Unknown" until the next MQTT reconnect, or until you changed them again — both are now retained so Home Assistant shows the current value immediately, including right after a Home Assistant restart.
- A custom or uploaded theme always showed as "Unknown" in Home Assistant even with the fix above, since the Theme dropdown's list of valid options was a hardcoded list that never included it. It's now built from the same on-device theme list the web UI's own picker uses.
- The Ticker text entity showed "Unknown" whenever no ticker message had been actively set since the last MQTT reconnect (including right after flashing, or after a Home Assistant restart) — it now always reports its actual current text, or blank if there isn't one.
- The Home Assistant brightness slider reported the configured daytime brightness even when Night Mode had the panels dimmed or off — it now reports what the panels are actually doing. Adjusting it from Home Assistant still changes the daytime setting, so it may visibly snap back if Night Mode is still active — that's Night Mode working as intended, not a bug.
- A mode change, along with display on/off, brightness, theme, and rotation, could take up to 60 seconds to reach Home Assistant, since the MQTT publish task only checked for changes once a minute. It now checks every 30 seconds by default, and as often as every second via the new "Clock to MQTT interval" setting (below). Sensor and health/NTP telemetry keep their original ~60 second cadence.
- Spectrum mode could show a couple of columns of the previous mode's content (most visibly WeatherLive's sky) bleeding in on the left edge of a tube after switching into Spectrum.
- System → Web UI Update looked stuck on "Uploading…" for the whole operation, even though the upload itself (a small ZIP) finished almost instantly and the device was actually spending up to a minute extracting and writing files. It now shows a distinct "writing files to the device" state as soon as the upload completes, so it's clear the transfer succeeded and the device is working, not hung.
- A Partial or Full Factory Reset could crash the device mid-reset, before the config file was actually cleared, so the reset appeared to silently "not take" — clearing the WiFi driver's stored network disconnects it immediately, and the Home Assistant MQTT client's own disconnect handler could hang badly enough to trip the watchdog racing to close its connection over that same socket. Both reset paths now cleanly stop MQTT (and everything else network/flash-sensitive) before touching WiFi at all.
- A Partial or Full Factory Reset could also silently fail to clear your settings if a pending config backup happened to be sitting in NVS at the time (a safety net written just before a filesystem update, normally cleaned up on the next boot) — the reset cleared your config, but the very next reboot would quietly restore it right back from that leftover backup. Both reset paths now also clear it.

### Added
- **"Clock to MQTT interval" setting** (Services → Home Assistant MQTT) — controls how often mode/display/brightness/theme/rotation changes are checked and published to Home Assistant, 1-60 seconds, default 30. Lower it for near-instant updates, or raise it toward 60 for fewer MQTT messages; sensor/health/NTP telemetry keeps its own ~60 second cadence regardless.
- **Live color preview** (Display → Custom Face) — a row of tube-shaped tiles renders your Font/Digit colors, shadows, and background live as you edit them. When the night color set is on, a ☀️/🌙 switch next to the preview flips it between day and night sets on demand, instead of waiting for real twilight (or Drift's timer).
- **Settings search** — a "Find a setting" box above the tabs jumps straight to a matching label, heading, or button anywhere on the page, instead of hunting through six tabs by hand; a query matching more than one setting shows a dropdown to pick from.
- **First-time setup now shows (and tries to open) the clock's new address** — once it joins your home WiFi, the "Connecting…" screen shows a proper tappable link to its new IP instead of just describing it, and automatically tries to jump there once your own device reconnects to the same network. Restoring a config backup during setup gets the same treatment, since it carries new WiFi credentials too.
- **Per-tab unsaved-changes indicator** — a small dot appears on any tab button with a pending edit, so you can tell which tab needs attention without switching to each one.
- **Night color set "Drift" mode** (Display → Custom Face) — an alternative to Follow Sun: continuously oscillates between the day and night color sets on a fixed timer (5 s to 1 hour, default 5 min), for an ambient effect independent of your location or time of day.
- **Shadow size** (Display → Custom Face, Font and Digit, day and night sets) — a 1-4 slider next to each shadow color controls how wide the drop shadow's blur spreads, independently for info-panel text vs. clock digits, and for day vs. night. Default (2) matches every existing config's prior fixed blur.
- A brief power-on glow when the clock boots — the backlight fades up from off instead of snapping straight to full brightness, over 3 seconds.

### Changed
- Web UI: System → Danger Zone now reads as a distinct hazard zone at a glance — a red-tinted card background/border, and the reset buttons match the gradient treatment every other important button already uses.
- Web UI: general accessibility and code-quality pass (screen-reader/keyboard support, reduced code duplication in the settings page).
- Web UI: visual refresh across cards, buttons, dashboard stats, dialogs, and color pickers for a more polished, consistent look.
- Web UI: Save buttons briefly show a checkmark on a successful save, alongside the existing toast.
- README: clarified the first-time WiFi setup steps — that `Nextube-Setup` is a WiFi network you join from your own device's WiFi settings, and that the network disappearing after you submit your credentials means it worked, not that something broke.
- Web UI: all 11 languages regenerated to add strings that had been English-only, including this update's new "Clock to MQTT interval" setting.
- Crossing the Night Mode brightness boundary now glides over about 45 seconds instead of snapping instantly, matching the smooth crossfade the WeatherLive night color set already does through real twilight.

## [1.18.0] - 2026-08-31

### Added
- The web UI now warns if a built-in file (a sound, font, or icon that should ship with this firmware) is actually missing from the device, and points you at LittleFS Recovery to restore a complete set — catches gaps a version-number check alone can't see, like a device that skipped an update where a specific file changed.
- New "Verify & Repair Stock Files" action (System tab, and a "Repair now" button on the missing-files banner) — checks every built-in file's actual content, not just whether it exists, and re-downloads only the ones that are missing or stale, one at a time, without needing a full filesystem reflash.
- "Verify & Repair Stock Files" and the Online Updater's Web UI step now tell you exactly which files were changed, not just a count.

### Fixed
- The web UI could stop responding entirely after several days of uptime on an unstable WiFi connection. The server now recovers stuck connections instead of eventually running out of them.
- Audio never played while the microphone was in use (Spectrum mode, or the beat-reactive LED option) — the two now work at the same time.
- The volume slider required a reboot to take effect. It now applies immediately.
- Both included sound files had an audible pop or click at the start and/or end.
- Home Assistant MQTT could occasionally fail to connect at boot with several other features enabled.
- The update banners incorrectly implied you must back up your config before a LittleFS Recovery flash — it's actually backed up and restored automatically. A manual export is now offered as an optional precaution instead.
- The web UI could briefly show "connection refused" right after a firmware flash, Web UI update, or Verify & Repair even though the device came back online fine a few seconds later — it now waits for the device to actually respond before reloading, instead of reloading on a fixed timer that could fire too early.
- Rare "Task create failed" error when starting a firmware update, Web UI update, or Verify & Repair shortly after another background check (weather, social counters) had just kicked off its own network activity.
- `social_relay.py`: serving more than one request at a time (e.g. the web UI's live counters plus a background poll from the device) could throw "Cannot switch to a different thread" and silently fall back to a slower, less reliable fetch method — every request now runs correctly regardless of how many arrive at once.
- `social_relay.py`: a YouTube handle typed without the leading `@` that happened to start with "UC" (common for organization names) was routed to the wrong URL and failed to fetch.
- The progress bar during a firmware update's download step could jump straight from 0% to the end instead of animating, and the same applied to the corresponding step in a Web UI update or Verify & Repair.
- Uploading a whole folder (e.g. a new image theme) via the File Manager failed on every file inside it with "Cannot create file" unless the destination folder already existed on the device, and — even once that was fixed — a large folder could stall for several seconds per file and trip the device's internal watchdog.

### Changed
- Audio playback rewritten — more reliable, and no longer blocked by the microphone.
- Replaced the built-in click and bell sounds; the old ones were too quiet and the bell sound had an audible glitch of its own.
- Web UI Update patches no longer rewrite files that haven't actually changed — faster to apply, and less flash wear for content like fonts and icons that rarely change.
- Added a Troubleshooting section to the README for diagnosing a device that isn't responding.
- Weather and Social Media Counters: the master enable/disable switches now apply live — no restart needed in either direction.
- Internal: a broad pass across nearly every background task's memory footprint — measured real usage instead of assuming it, right-sized several tasks that were carrying more reserved memory than they ever actually used, and consolidated three of them (weather, social media counters, update checking, none of which ever actually ran at the same time) into one shared task. Beyond enabling the live-toggle behavior above, this doesn't change how any feature behaves — it's freeing up a meaningful amount of the device's limited internal memory for everything else running on it.

## [1.17.9] - 2026-08-18

### Added
- **"Fix now" button on the "Web UI update required" banner** — if a previous update's Web UI step didn't complete after the reboot, you can now repair it with one click directly from the banner instead of manually uploading a zip file. Applies live in most cases; falls back to a brief automatic reboot only if a live repair isn't possible at that moment.

## [1.17.8] - 2026-08-17

### Added
- Spectrum mode: optional beat-reactive nudge for the Breath and Rainbow LED accent modes — when LED source is set to "Follow accent mode," detected beats now give brightness/hue an extra pulse in time with the music. Off by default.

### Fixed
- Custom TTF font selection could silently revert to the default font (Logisoso) after toggling out of Spectrum mode or restarting — caused by a race condition in the web UI's font list loader.
- Dashboard Quick Actions buttons didn't correctly reflect the currently active mode (the Clock button was always shown as active regardless of the actual mode).
- Weather data (wttr.in) could fail to load because responses larger than 4 KB — common for detailed forecasts — were silently truncated and rejected.
- WeatherLive's Indoor Humidity/Temperature panel would repaint every frame without recovering after a sensor read failure, instead of falling back gracefully like other panel types.
- Rare crash/failure to start the microphone task during Spectrum mode under boot-time memory pressure.
- Rare instability related to microphone ADC hardware allocation under boot-time memory pressure.
- WiFi could associate with a much weaker access point than necessary on networks with multiple access points sharing the same SSID (mesh / whole-home WiFi), causing a slow or briefly unreachable web UI after roaming.
- Glyph drop-shadow color could render incorrectly on WeatherLive text redrawn from cache.
- Burn-in-protection and snow-overlay tubes could still be drawn over by other WeatherLive elements underneath.

### Security
- The web UI self-update mechanism now requires and verifies a SHA-256 checksum during its brief post-update authentication window, closing a gap where update content could previously be substituted unchecked.
- Release notes fetched from GitHub and shown in the web UI are now sanitized before rendering, closing a stored-XSS risk.
- `/api/network_info` and `/api/themes` now require authentication (previously reachable without logging in).

### Changed
- Internal cleanup pass across the codebase: removed dead code, deduplicated repeated logic, and fixed miscellaneous concurrency edge cases. No user-visible behavior change.

## [1.17.7] - 2026-08-09

### Added
- **First-boot setup wizard** — on a fresh flash or after a full factory reset, the web UI now opens with a mandatory setup wizard (no way to skip past it) offering two paths: **Restore from backup** (upload a previously-downloaded `config.json` to restore WiFi and every other setting in one step) or **Set up manually** (scan for your network or type the SSID, enter the password, connect — status is tracked live).

### Fixed
- **Color picker bars barely showing the selected color in Chrome** — Custom Face / DotMatrix color fields rendered as mostly plain background with only a thin sliver of actual color in Chrome, correct in Firefox. Now renders full in both.

## [1.17.6] - 2026-08-08

### Added
- **Independent Font/Digit shadow controls for Custom Face** — the drop shadow behind clock digits and the shadow behind font/label text were previously a single shared setting. They're now fully independent (on/off + color, day and night), so you can e.g. run a dark digit color with a matching dark digit shadow while keeping font/label text light with its own lighter (or disabled) shadow, without the two fighting each other. Grouped under clear "Font" / "Digit" headers in the UI.

### Changed
- **Setup AP instructions clarified** — new users were missing that the WiFi password for initial setup *is* the PIN scrolling on the tubes. That step now has its own prominent callout and clearer wording, and the Setup AP section itself moved to be the first topic under Web Management UI (matching the actual order a new user encounters it).

- README reorganized for easier navigation — deep hardware/audio/mic reference material moved later in the document, Table of Contents corrected and expanded.

- New confirmed-compatible replacement LCD panel added to the hardware guide (LY096X1608TBBIG09C08).

## [1.17.5] - 2026-07-18

### Added
- **Debug logging controls** — new collapsible section under System → Device Logs. Per-subsystem checkboxes toggle each subsystem between normal (INFO) and verbose (DEBUG) logging live, with "All on"/"All off" shortcuts. Makes it possible to capture verbose diagnostics from the web UI alone — no serial connection or firmware rebuild required.

### Fixed
- **Multi-second web UI delays** (GitHub issue #82) — root cause found and fixed: `/api/status` was recomputing LittleFS storage usage on every single poll (every 5 seconds), which could take ~2.7s on devices with a lot of stored files/themes. Usage is now cached and only recomputed on boot or after an actual file change (upload/delete/hotpatch), not on every poll. Eliminates the "browser stuck waiting to connect" symptom reported.

- **Network Info showing a garbled disconnect reason** (e.g. "Code -54") — WiFi disconnect reason codes can exceed 127 and were being stored in a signed 8-bit field, wrapping negative. Now stored correctly and shown as the proper mapped reason (e.g. "Auth fail (202)").

## [1.17.4] - 2026-07-16

### Added
- **Static IP configuration** — set IP/netmask/gateway/DNS under Network → WiFi Configuration, with client-side validation. Optional; DHCP remains the default.

- **Network Info panel** — collapsible diagnostics panel under WiFi Configuration: disconnect/reconnect log (count + reason), connection uptime, signal strength, MAC/BSSID/channel, and active netmask/gateway/DNS. Includes a manual refresh button.

- **Follow Sun/Moon LED mode** — the 6 RGB accent LEDs track the sun during the day and moon at night, with proximity-based brightness handoff between adjacent tubes.

### Changed
- Auto mode rotation interval now supports 5s/10s granularity (previously 15s minimum).

### Fixed
- Backup/restore config download no longer appears to hang — added visible busy state and a navigation guard during the download.

## [1.17.3] - 2026-07-12

### Added

- Home Assistant: autonomous update check — the clock now checks GitHub for new releases on its own (once on boot, then daily), independent of the web UI. Two new MQTT entities: `Nextube Update Available` and `Nextube Latest Version` (both under Diagnostics).

### Changed
- Refreshed visual design across the whole interface — cleaner cards, icons on the nav tabs, smoother transitions, and a batch of small alignment/contrast bugs fixed along the way.

 - LittleFS Recovery warning now correctly explains your config is backed up automatically and restored after the flash.

## [1.17.2] - 2026-07-09

### Added

- Night color set for Custom Clock Face and WeatherLive themes - allows you to define a second Font color / Digit color / Shadow set for nighttime. The clock crossfades between your day and night sets in step with the WeatherLive sky — tracking your **real geocoded sunrise/sunset** (the same signal that moves the sun and fades the stars in), not the Night Brightness hour window.

### Fixed
- Gated potential first boot issue that could ask user for admin password even when one is not set. This could happen if the network stack is to congested and does not return AUTH state to the browser in time. New warning message added.

## [1.17.1] - 2026-07-06

### Fixed
- Corrected new assetless themes not being in theme rotation (WeatherLive and DotMatrix)

## [1.17.0] - 2026-07-06

This update moves two hard asset themes (jpgs) to a single procedural theme. This makes adding new features much easier and takes a lot less space. 

### Added

- New procedural DotMatrix Theme

  - Two colors you control: "Dot color (on)" and "Dot color (off)" in the theme settings. The lit dots use your "on" color, and the background dots between them use your "off" color (dim, not black) — so it always looks like a real lit-up panel, not text floating on empty space.

  - Tube 5/6 dynamically scale characters to fit single tube and keep the "DotMatrix" visual styling

- New Custom color / gradient background when using Custom Clock Face

### Removed
- removed "DotMatrixRG" and "DotMatrixY" themes (saves ~612 KB of space)

- removed "Pomodoro" and "Countdown" theme assets (saves ~220 KB of space) 

- removed unused audio files (saves ~62 KB of space)

### Removed
The following were removed as they were impractiacal to actually use.

- Pomodoro

- Countdown

## [1.16.4] - 2026-07-05

### Fixed
- DotMatrixRG jpg error fix

## [1.16.3] - 2026-07-04

### Added
-Night LED Brightness

-Tube 5/6 Combined Temp/Humid panel

-Added font support for tube 5/6 in Asset based themes

### Fixed
-Folded per-tube brightness scaling into the gamma LUT — eliminates a per-pixel divide 

-ST7735S edge-line fix

-Fixed a deadlock risk where vTaskSuspend-from-outside

## [1.16.2] - 2026-06-30

### Added

- AQI (Air Quaility Index) for 24hr custom tube 5/6

  - US and EU AQI support

  - Health-band color coding on the AQI value

  - Home Assistant MQTT auto-discovery sensor

### Changed

- FreeType layout memo — caches univ_adj + baseline per face/size/fb, ~16 pt drop in display CPU

- Cloud falloff divide → fixed-point multiply

- Dirty-row per-span prev copy (skip full 25.6 KB memcpy on clean spans)

### Fixed
- A lot of small backend performance tweaks (mostly around WeatherLive)

- Fixed ZIP bounds check pointer-overflow 

- Additonal task error logging if something fails

- ST7735S edge rendering

## [1.16.1] - 2026-06-25

Small bug fix but an important one as it missed the final merge before v1.16.0 was released.

### Fixed
- 24 hours custom time, Tube5/6 Hi/Lo digit overlap when using TTF fonts.

## [1.16.0] - 2026-06-24

### Added

- **WeatherLive theme** — fully procedural animated clock (no image assets), HH:MM over a live sky

  - **Time-of-day sky** — gradient cycles night → dawn → day → dusk with warm twilight horizons

  - **Sun/moon arc** — travels left→right across all 6 tubes on a real geocoded sunrise/sunset, rising/falling in an arc (gap-aware of the physical bezels)

  - **True moon** — real phase shape (crescent→full) + geolocation-anchored position (absent near new moon, full moon up all night)

  - **Drifting clouds** — density/color by condition (few → overcast/storm)

  - **Precipitation** — rain streaks and snow, condition-driven

  - **Wind** — fetched live; drives cloud drift speed, gusts, rain slant, snow blow

  - **Lightning** — random flashes on thunderstorms; optional **yellow-white LED flash** (LED accent "weather override" checkbox)

  - **Tube 6 panel** — rotates weekday + DD + localized month abbreviation ↔ current temp over today's forecast high/low range bar

- New Tube 5/6 options in 24 hour custom mode 

  - New Wind Speed Info Panel

  - New Humidity Info Panel

  - New Daily Hi/Lo Info Panel

  - Allow custom Images to be pushed [(readme)](https://github.com/MrToast99/Nextube-Remaster#pushed-images-on-tube-56-24h-custom)

- Weather mode panels

  - New Wind Speed

  - New Daily Hi/Lo

- TTF Font support (only in Custom and WeatherLive clock faces)

  - There are some caveats to Font shape (avoid overly wide/thick or super thin fonts)

  - Fonts should be subsetted (removing unused glyphs, this saves storage and PSRAM allocation) this documented on [Fonts](https://github.com/MrToast99/Nextube-Remaster#custom-ttf-fonts)

- LttleFS now shows file timestamps

### Changed
- Greatly reduced httpd cpu and flash demand

  - Additional error handling

  - Favicon added to website

- Improvements to online updater

### **Note that a mode change might be required for new fonts to update**

## [1.15.0] - 2026-06-15

### Added
- Online Updater - you can now one click update the clock on releases past this one. The option to manually flash OTA and WebUI are still there. Thanks to @bagl3y for the Idea and initial PR.

- Setting City in Weather services now has live validation

### Changed
- Compressed index.html to be served as gzip, this nearly 1/4s the data read from flash 71 KB vs 307 KB, cuts ESP CPU load. 

### Fixed
- Corrected bug in Weather services that caused locations with a space (Los Angeles) to be invalid

## [1.14.0] - 2026-06-12

### Added
- Spectrum mode bar colors can be set to match WLED if configured

- Option to play sound clip on MQTT ticker start

- MQTT logging options

### Changed
- Clarified NTP sync line

- Added system uptime in minutes to serial log heap msg (5 min interval)

### Fixed
- Tackled spectrum modes resource usage, bar distribution, and responsiveness (some polish needed)

- OTA flash guard, If spectrum mode is active when flash is trigger, forces to clock then flashes. otherwise clock would start crash/reboot cycle

- Permanent display-task hang after X uptime

- Clock-minute freeze (FlipClock + 24H_CX/NS)

## [1.13.7] - 2026-06-10

After initially uncleanly yanking out dedug lines *coughs v1.13.6..* here is a proper release

### Changed
- Weather/geocoding HTTP timeout 5 s → 10 s (cold-boot connects no longer fail-fast).

- Hardware RSA accelerator enabled (MBEDTLS_HARDWARE_MPI) — ~4–8× faster TLS handshakes.

- Fixed first-boot freeze on the AP-PIN setup screen (display task stack 12 → 16 KB).

- Tube 6 shows weekday + date immediately on cold boot — weather-dependent panels fall back to the weekdate panel until weather data arrives instead on a black tube.

- Sunrise/sunset animation runs 1.5× faster.

- AP-PIN marquee no longer repaints unchanged frames (4 of 5 ticks were redundant full-tube SPI pushes).

### Fixed
- **AUDIO !!!** 

  - Idle noise floor fixed — root-caused via: GPIO25's driven-LOW idle conducted the ESP32's ground/supply transients into the amplifier. The pad is now fully isolated at idle (rtc_gpio_isolate, the stock firmware's pad state). Constant static, activity hiss, and the 1 Hz tick are gone; boot pop eliminated.

** Note that a full power off (unplug) might be required after flash to allow residual charge to drain.

## [1.13.5] - 2026-06-08

### Changed
- Switched to PCF8563 slave discipline (mode 2, default) keeping the clock within ~1 ms/m of NTP between syncs and reports its max deviation at each sync (hourly). Due to the PCF8563 not being able to store or count sub seconds (ms) and the ESP's internal oscillator being all over the place, this is likely our accuracy limit.

## [1.13.4] - 2026-06-05

### Fixed
- Corrected Time freezing when tube 5 was used is 24 hour custom mode.

## [1.13.3] - 2026-06-05

### Added
- 24 hour (Custom) mode tube 5 and 6

  - Now tube 5 can be used to display an info panel, enabling removed the colon from the clock face. 

### Fixed

- Guard to prevent OTA triggering a double back to back flash

- Reduced time drift

## [1.13.2] - 2026-06-03

### Added

- External weather API

  - POST /api/weather to push your own readings (for users averaging multiple providers in home automation). Fields all optional: temp_c/temp_f (send one), humidity, condition, icon, WMO weather_code, lat/lon.

  - New "External" weather source (UI dropdown + push instructions); internal poller is gated off so it never overwrites pushed data.

  - Sunrise/Sunset works offline in this mode: pushed lat/lon persisted to flash (written only on change) and restored on boot.

  - Temperature stays canonical Celsius internally; temp_f converted on ingest; display °C/°F remains an independent UI setting.

### Fixed

### Audio / noise floor
- DAC now per-clip: brought up only while a sound plays (120 ms fade in/out), then fully torn down — GPIO25 driven LOW at idle in both enabled and disabled states. Eliminates continuous-DMA idle switching noise.

- WiFi power-save reverted WIFI_PS_NONE → WIFI_PS_MIN_MODEM

- GPIO25 boot clamp to OUTPUT-LOW

### Display / SPI
- Bulk LCD pixel pushes moved to DMA (spi_device_transmit, yields CPU) from busy-wait polling; small command/param writes stay on polling. Lowers SPI-induced noise during every redraw.

- Colon-blink partial push (diff-box) — per-second blink rewrites only the colon-dot rectangles, not the whole tube.

## [1.13.1] - 2026-05-31

### Added
- On LittleFS flashes, config is now copied to NVS and restored on reboot (Flash OTA first then LittleFS). This essentially removes most needs to full flash and reimport configs

### Changed

- moved Clock Language to Display tab

- Added translations for "In" and "Out" on tube 6

- Corrected NotionRain and GlitchGR themes using missing / old tiny assets

### Fixed

- Corrected time acceleration after HA Ticker scroll task finished

- Improved auto color selection for Tube6 info

## [1.13.0] - 2026-05-30

### Added

- Languages! The Webui and clock (tube6) now support Western European + Nordic languages, 11 in total. (Cyrillic and CJK will be reviewed. Note that text strings were all AI translated so if something is wrong or missing let me know.)

- AP recovery mode - hold the two outer touch pads (1 + 3) for 15 seconds → the setup AP comes up and the PIN shows on the tubes.

- MQTT Message Ticker task

### Fixed

- FINALLY fixed the root cause of mdns probe spam. Config saves caused a retrigger of SNTP's resolver to dereference the now-dangling pointers → read garbage from reused stack → fired garbage DNS queries....

- Corrected Wled parsing error, now displays primary color from wled controller (solid works, likely need more work for animation handling)

- Changed wifi from WIFI_PS_MIN_MODEM to WIFI_PS_NONE so it runs at a steady power, less ripples on the shared power causing audio static

## [1.12.5] - 2026-05-27

### Fixed
- Another fix for mdns spam

- Fixed Occasional WDT httpd crash

- Fixed Main socials disabled but sub socials enabled kept the mode in touch rotation 

- 'Save and Reboot' banner now persistent across tabs till acknowledged 

- 2nd fix for Weather not appearing in rotation when older configs restored

## [1.12.4] - 2026-05-26

### Changed

- More Webui optimization and polish

- MQTT now supports mode rotation and Theme selection 

- Album mode now has slide timer and shuffle

- Added force fetch to socials (useful when reducing interval time)

### Fixed

- Social media counters now show blanks instead of 0 before fetch

- Fixed inconsistent weather state when older config restored (If OTA upgrading to next release you might need to re-restore config)   

### Removed

- Removed stale tube 6 comments/placeholders

- Removed Scoreboard mode place holders (could not see anyway to accommodate this mode)

## [1.12.3] - 2026-05-25

### Changed

- Webui Dashboard is now dynamic based on "modes" actually enabled

- Webui optimization and polish

### Fixed

- 24hrs (Custom) Tube 6: date, outside temp, and indoor temp did not show update notification bar

## [1.12.2] - 2026-05-24

Changes this release

### Added

- Indoor sensor temperature offset option

- Additional Mode Rotation options

### Fixed

- Youtube Data API v3 fetch error

- Tube 6 not following set DDMM or MMDD

## [1.12.1] - 2026-05-24

Changes this release

### Added

- Dirty flash detection and WebUI banner - system will now warn user if a OTA flash failed and reverted to previous version

### Fixed

- Removed accidental inclusion of Theme specific Social media placeholder images (must full flash or use LittleFS recovery to clear)

- Removed old youtube/bili components

- Sync'd sunrise/sunset animations

- Config load did not fully load Panel 2 settings for weather (sunrise/sunset)

- corrected -2 pixel shift on some boots causing edge artifacts

## [1.12.0] - 2026-05-22

Changes this release

### Added

- wled sync support #44

### Changed

- Changed default subscriber poll to 1 hr

- Wifi password is now visible as plain text on first entry and changes

- Weather panel 2 (sunrise/senset) now animated

### Fixed

- Corrected "Custom clock" showing in MQTT updated naming to "Date"

- Fixed "Set Relay host warning" on fresh flash, switched youtube to disabled by default

## [1.11.0] - 2026-05-21

Changes this release

### Added

- Support for HomeAssistant via MQTT [Readme Section](https://github.com/MrToast99/Nextube-Remaster#home-assistant-mqtt) suggested in #41 

### Changed

- Istagram Support added to social_relay server

- Increased Default/fallback Social media icon size

## [1.10.0] - 2026-05-21

Changes this release:

Tiktok and Youtube both have heavy BOT gaurds in place preventing the clock itself from being able to query followers. The current solution is a relay server that runs anywhere in your network that can run more sofisticated queries and pass the data to the clock. The relay does not require API keys, but if you choose to setup API keys for Tiktok and/or Youtube then you do not need the relay server.   

### Added

- Instagram, TikTok, Youtube, Mastodon Follower Counters #34 

  - new display modes: (tube 0 icon + follower count). Configured under *Services › Social Media Counters*. Instagram and Mastodon use public profile APIs — no OAuth or API keys required.

  - TikTok and Youtube: Default to use new 'social_relay.py' server [Read the How to](https://github.com/MrToast99/Nextube-Remaster#local-relay-social_relaypy). Or use a Developer API Key, Fetches piggyback on the existing subscriber task and poll interval.

- Social Counter Decimal Display: K and M suffix counts now show up to 2 decimal places when the integer part is a single digit (e.g. `1.23M`, `4.5K`).

- Weather — Sunrise & Sunset Panel: New panel 2 in *Services › Weather › Display Panels*. Shows sunrise icon + local time on tubes 1 & 2, sunset icon + local time on tubes 5 & 6. Calculated locally via NOAA algorithm from the configured city — no extra API call. Defaults off; requires city to be configured.

### Fixed

- FIxed sunrise/sunset not working from all weather providers due to none parsed geocode.

### Changed

```

helpers/

+-- image_converter/    nextube_image_converter.py

+-- social_relay/       social_relay.py + requirements.txt

```

## [1.9.6] - 2026-05-18

Change this release

### Added
- Added 5th panel option to 24 hour (Custom) - Sunrise & Sunset

## [1.9.5] - 2026-05-18

Chnages this release

### Changed
- OTA update now suspends all tasks while updating

- new OTA progress UI bar

- Reorder task start up (RTC seed before Display) should solve any outstanding "stopwatch" display's

- corrected Advanced Display row/col offsets not updating right away and waiting for panel refresh

## [1.9.4] - 2026-05-18

Changes this release

### Added

- 24H Custom Mode Clock Face with custom tube 6

  - Weather icon

  - Weekdate

  - Indoor H/T

  - Outdoor H/T

### Fixed

- Corrected typo preventing F from saving and default back to C

### Changed

- new "waiting" image - Loads on initial power up and while OTA is triggered

- removed more unused assets (Weekdate) 

### Changed

- Added U8g2 graphics library 

- NTP re-sync logging - Offset and elapsed time now reported in milliseconds

- Enhanced boot log: shows exact RTC date and epoch value at seed time

## [1.9.3] - 2026-05-17

Changes this release

### Added

- NTP smooth time, smooths out hourly adjustment if clock is off sync

- Accent LED controls added under Spectrum mode

- MORE time zones!

- Set Date format 

### Fixed

- Night mode not honoring time zone

- More mitigation for first boot crashes (Deferred Mic enable till after AP Pin has been satisfied)

## [1.9.2] - 2026-05-16

Change this release

### Fixed
- Actually corrected boot issue when AP PIN is displayed on first boot.

## [1.9.1] - 2026-05-16

### DO NOT DIRECT FLASH, OTA + WEB from v1.7.5 work fine, but full flash is busted this build

Changes this release

### Added
- LittleFS Storage gauge!

### Fixed
- Boot issue when AP PIN is displayed on first boot.

## [1.9.0] - 2026-05-15

### DO NOT DIRECT FLASH, OTA + WEB from v1.7.5 work fine, but full flash is busted this build

Changes this release

### Added

### Spectrum Mode — LED Source Selector
- Web UI: LED Source dropdown in Spectrum Mode card; custom color picker hides automatically when "Follow accent mode" is selected

### Theme Rotation
- Automatically cycles through installed themes on a configurable timer (1 min → 4 hrs, default 5 min)

- Per-theme selection: checkbox list with **All** / **None** shortcuts — leave all ticked to rotate every installed theme, or pick a subset

- Custom/user-uploaded themes discovered automatically from `/images/themes/` at each rotation event — no restart required

- Rotation order is alphabetical; any manual theme save resets the timer

- Active theme held in RAM during rotation (no flash wear); boot theme is whatever was last explicitly saved

### Weather API Rate Limiting
- Fixed-window rate limiter added to the weather component to stay comfortably within Open-Meteo's free-tier limits (600/min, 5,000/hr, 10,000/day)

- Running at 90% of each cap (540/min, 4,500/hr, 9,000/day) to leave headroom for transient bursts

- If a window is exhausted the fetch sleeps until it resets rather than dropping the request

### Security

**HTTP Body Length Handling (`web_server.c`)**

- Addressed PR #18: the claimed integer overflow was not present (signed `int` bounded to [1, 4096] before `malloc`), but the pattern was tidied anyway — validation stays on the signed `content_len`, then widened to `size_t` for all subsequent arithmetic, receive loop counter, and pointer arithmetic

- `api_themes()` insertion sort: all `strncpy` calls capped to `THEME_NAME_MAX - 1` with explicit null-termination replaced by `strlcpy`

## [1.8.0] - 2026-05-14

Many of you likely have worn stressed LCD panels. Fret not I have tested out and adjusted the Firmware to accommodate a modern replacement (LH096NT-IF09W).  

### Added

- Per-tube gamma correction

- Per-tube VCOM control 

- Per-tube panel profile 

- Replacement LCD documentation — README: new Replacement LCD Panels subsection confirming LH096NT-IF09W (ST7735S, 0.96″) as a verified drop-in, with an 8-step calibration guide. New Advanced Display (LCD Calibration) section documents all per-tube controls with reference tables.

### Changed

- NTP time re-resolves DNS every 24hrs to ensure IP is not stale

## [1.7.5] - 2026-05-12

Changes this release:

### Fixed
- Restored Touch and Spectrum mode

- Hopefully fixed Hostname flapping and mdns garbage

## [1.7.3] - 2026-05-10

Changes this release:

### Added
- Webui Admin auth changed to optional, Enable via system tab.

## [1.7.2] - 2026-05-09

Changes this release:

### Changed
- First time Admin password set and logins now faster

### Fixed
- DHCP requests should now adhere to set hostname

## [1.7.0] - 2026-05-09

Changes this release:

### Changed

- AP Pin now slow scrolls acoss the LCD's instead of the previous split view

### Fixed

- mDNS fix, reordered so hostname is set before network broadcast and not default "espressif" causing DNS garbage.

## [1.6.0] - 2026-05-08

While I aim for a smooth transition with this release, the growing prevalence of cyber threats targeting IoT devices necessitates stronger built-in security. To proactively protect your equipment. I have implemented mandatory setup pairing codes and required Admin authentication for all WebUI access.

### Security

- Setup AP is now WPA2 with a per-device 8-digit PIN (NVS-backed, survives reflash); PIN displays on the LCD tubes while AP is active; AP only starts on first boot and as a 90-second fallback if STA fails to connect and get IP

- URL decoder rejects %00 and ASCII control characters

- CORS wildcard (Access-Control-Allow-Origin: *) removed from all responses

- Admin password system: first-boot set-password flow + login modal in web UI

- 2 MB hard cap on file uploads (returns 413)

### Performance & stability

- Heap telemetry task logging internal vs PSRAM free/largest-block every 5 minutes 

- DAC log rate limiting, httpd config tuning

### Bugs

- Corrected mDNS being not set at boot causing mDNS annouce garage to loop back and flood DNS logs

- Corrected incorrect Heap math (caused by only 4MB of RAM being addressable of 8MB on board) ** This is a Hardware limitation, not software

### Added

- New Task toggles — weather, youtube, mdns now let users disable unwanted background tasks

- RTC seed timing fix — TZ apply + RTC clock seed now happens before the WiFi-wait in ntp_task; display shows correct saved time from first boot tick instead of 1970

## [1.5.0] - 2026-05-07

Changes this release:

### Firmware

- Corrected mDNS bug where mDNS started before IP and Hostname were set causing mDNS multicast spam

## [1.4.0] - 2026-05-06

Changes this release:

### Display

- Scheduled Anti Burn-in / LCD Refresh — new Display Settings card; fires the color-cycle recovery session automatically at a user-configured day, hour, and duration

  - Schedule: weekly (every Sunday) or monthly (1st of month)

  - Hour picker: 0–23 (12-hour AM/PM labels, midnight/noon annotated)

  - Duration: 30 min / 1 hr / 2 hr / 3 hr / 4 hr

  - Per-tube selection with All / None shortcuts

  - Persisted to config as burnin_auto_enabled, burnin_auto_mask, burnin_auto_duration_s, burnin_auto_interval, burnin_auto_hour

  - Display task checks at the configured hour using a day-of-year guard to prevent re-trigger within the same window

### System Tab — Reorganised

- "⚡ Hot Patch (Web UI Delta)" → "Web UI Update"; button renamed "Upload & Apply"; status gap between file picker and button fixed

- "Web UI Update (LittleFS)" → "LittleFS Recovery"; moved below LittleFS Files; warning copy updated to reference Backup & Restore

- Hardware Settings card removed — its only field moved to the Audio tab

- Version-mismatch banner updated to reference System → LittleFS Recovery

### Audio Tab
- Enable Microphone moved from System → Hardware Settings to Audio, above Enable Audio Output

## [1.3.0] - 2026-05-05

Changes this release:

### Firmware
- Enabled on tube indicator for available updates (red line appears on the top of Tube 6) this can be disabled in the WebUI

### WebUI
- Added controls for on tube 6 update indicator

- Increase OTA timeout 

 

**NOTE you can install the firmware and then simply upload a new web/index.html over the current (till I can figure out why the hotpatch.zip is not creating).

## [1.2.0] - 2026-05-05

Changes this Release:

Since most updates are either Firmware or the Webui itself there is no reason to constantly ask folks to reload the LittleFS partition for 1 or 2 files so.... I hereby grant HOT PATCHS! keep an eye out for them with future releases. 

The OTA (Firmware) still reboots, but now when only the Webui is updated and a release pushed there will be a new "hotpatch" zip that you can live load into the Webui. 

 

### Firmware (api_fs_hotpatch)

- Receives the ZIP raw into PSRAM in one shot

- Walks local file headers sequentially — no external ZIP library needed since -0 means STORE (raw bytes, no decompression)

- Creates missing parent directories, then fwrites each entry straight to /spiffs/

- config.json blocked server-side even if somehow included

- Filesystem stays mounted throughout — no reboot, changes live immediately

### Changed

- New ⚡ Hot Patch card above the full LittleFS OTA card

- Shows which files were patched in the response (web/index.html, etc.)

- Full LittleFS OTA stays untouched as fallback for clean installs or recovery

## [1.1.4] - 2026-05-05

Changes this Release:

### Changed

- Automatic firmware update check on page load and every 24 hours (in addition to existing manual check)

- Update notification toast (bottom-right) with See what's new ↗ (GitHub release link), Dismiss once (suppresses for 24 h), and Dismiss version (permanent per-version dismiss)

- Added Noise Floor threshold slider to Display → Spectrum Mode

- Aligned LED Glow Color and LCD Bar Color pickers using CSS grid for consistent layout

## [1.1.3] - 2026-05-04

Changes This Release:

### Security
- GET /api/settings no longer returns the WiFi password; replaced with a has_password boolean

- Added GET /api/backup endpoint that returns the full config including credentials (for explicit backup use only)

- POST /api/settings — password field is optional; omitting it preserves the stored password

### Fixed
- Config backup/restore: export now uses /api/backup so WiFi credentials survive a full restore without losing the password

- WiFi reconnect on restore: password-only changes no longer trigger a full disconnect/reconnect; only SSID changes do. Eliminates ~60 s of connectivity loss on restore.

- Audio idle noise: DAC continuous driver now stays live at level 0 when audio is disabled. Keeps the amp's AC-coupled input terminated at low impedance (~50 Ω), preventing WS2812/SPI rail switching noise from coupling in. Hi-Z and GPIO LOW both produced audible hiss.

- app_main stack overflow fix: mic calibration moved out of a large local array context

### Performance / Reliability
- Display: 8-row SPI batching (160 → 20 transactions per tube digit)

- Spectrum renderer: PSRAM framebuffer replaced with row-driven SRAM line buffer

- Mic task pinned to core 0 to prevent starvation by the display task

- Thread safety: all config reads across tasks (NTP, weather, YouTube/Bili, LEDs, mic, touch) now copy fields under the config mutex before use

### Changed
- fread/fwrite return values checked in config save/load

- Out-of-range JSON values clamped (volume, brightness) at parse time

- OTA upload rejects requests with missing Content-Length before calling esp_ota_begin()

- WiFi scan fixed for zero-AP result (prevented potential NULL dereference)

- File upload rejects requests that would exceed available partition space

## [1.1.2] - 2026-05-02

Changes in this release include:

### Microphone / Spectrum
•	24-band expansion —24 (4 per tube), log-spaced 280–3800 Hz. 

•	Selectable LCD bar color 

•	Ability to disable MIcrophone if desired

### Display / Themes
•	Theme JPEG error detection With Theme error banner in web UI 

### Web UI / File Browser
•	Folder renaming 

•	Spectrum Mode card — description updated to 24 bands/4 per tube; with color picker 

### Image Converter (helpers/nextube_image_converter.py)
•	Output filenames preserved — output files no longer appended with _{width}x{height}; original stem kept on both crop and stretch paths

## [1.1.1] - 2026-04-26

This release add support for:

- Deletion of folders

- Disable Microphone (Pending full implementation still)

## [1.1.0] - 2026-04-26

This release contains a big move from a SPIFFS partiton to LittleFS. To read a comarison [SPIFFS vs LittleFS](https://www.techrm.com/file-management-on-esp32-spiffs-and-littlefs-compared/).

## [1.0.10] - 2026-04-11

### New theme upload workflow is now

1. Browse to /images/themes/ → New Folder → MyTheme

2. New Folder → Numbers → upload 0.jpg…9.jpg

3. Back to MyTheme/ → New Folder → AMPM → upload blank.jpg, colon.jpg, am.jpg, pm.jpg

4. Theme appears in the dropdown immediately

The Upload Folder button is still there for bulk uploads.

## [1.0.9] - 2026-04-07

### Clock Display
- Leading zero toggle — new "Show leading zero" option in the Display tab (e.g. 09:30 vs 9:30), applies to 12H, 24H, and 24H_NS modes

- Blinking colon — colon now blinks every second on all themes except FlipClock (which retains its flip animation with solid colon)

- Bug fix — leading zero setting now takes effect immediately (within 200 ms) after saving; previously would not update on 24H_NS + FlipClock until the minute changed

### Network / Time
- Multiple NTP servers — up to 4 NTP server slots configurable in the web UI (slots 3 & 4 optional)

- Proper DST support — replaced manual UTC-offset with POSIX timezone strings (e.g. EST5EDT,M3.2.0,M11.1.0); DST transitions are now handled automatically by the system

- Timezone dropdown — ~50 named timezones grouped by region with an editable POSIX string field for custom entries

- Legacy migration — existing configs using the old numeric time_zone offset are automatically migrated on first boot

### Audio / DAC
- Expanded documentation on DAC signal chain, boot fade, APLL cold-start, LTK8002D hardware limitations, and WS2812B noise mitigations

## [1.0.8] - 2026-04-02

This Release rolls in PR #8 Thanks to @bagl3y and ability to disable the DAC entirelyfrom the Audio screen if desired. 

### 1. Scheduled Night Mode
- The display brightness can now automatically dim during night hours to prevent glare in dark rooms.

	- Primary Brightness: Your standard day-time or default level.

	- Night Mode Toggle: Enable/disable automatic switching.

	- Customizable Window: Set specific start and end hours (e.g., 22:00 to 07:00).

	- Smart Logic: Handles time ranges that wrap around midnight. If NTP is not yet synced, it safely defaults to the primary brightness level.

### 2. Settings Import/Export (Backup & Restore)
- Updating the SPIFFS partition normally wipes the config.json file. To solve this, I've added a management section in the System tab:

	- Export: Download your entire configuration (WiFi, Themes, Weather, Night Mode, etc.) as a nextube-config.json file to your PC.

	- Import: Restore your settings instantly from a backup file. The device applies the settings and reloads the interface automatically.

### UI Improvements
- Simplified the Display tab by grouping brightness controls.

- Improved the System tab with a dedicated "Backup & Restore" card.

- Cleaned up the settings API to ensure the display task is the sole owner of hardware brightness, preventing flickering during saves.

## [1.0.7] - 2026-03-30

Pulled in PR #7 thanks to @bagl3y !

### Key Changes
1.Lowered PWM Frequency (1000 Hz):

-  The original firmware uses a PWM frequency of 1 kHz (0x03E8 found in the binary), whereas this remaster was using 20 kHz.

- A lower frequency ensures more efficient switching of the backlight transistor, resulting in higher effective luminance.

2.Added ST7735 Power & Gamma Initialization:

- The previous initialization was too minimal for IPS panels.

- Added standard Power Control (PWCTR1-5) and VCOM Control (VMCTR1) sequences to properly drive the panel's internal voltages.

- Included Gamma Correction (GMCTRP1/N1) curves to prevent a "washed-out" look and ensure vibrant colors and deep blacks.

### Results
- Significantly higher maximum brightness.

- Improved contrast and color accuracy.

- Visual parity with the stock firmware's display quality.

### Other changes
- correct firmware/spiffs mismatch banner

- added save warning on Webui

## [1.0.6] - 2026-03-28

### Fixed

- **SHT30 sensor crash on mutex allocation failure** 

- **SHT30 torn read fixed** 

- **YouTube/Bilibili subscriber count data race fixed** 

- **JSON parsing length bound enforced** 

- **OTA handle leak on malloc failure** 

- **Audio DAC race on task timeout** 

- **Audio volume quantization**

- **Stale album image list after file upload/delete** 

- **Weather fetch infinite tight retry** 

### Changed

- **LRU image decode cache**

- **Cache flushed on theme change** 

- **Pre-allocated JPEG decode buffers** 

- **FlipClock animation uses pre-allocated buffer** 

- **`flip_prime_blank()` uses image cache** 

- **Blending system removed** 

- **YouTube/Bilibili poll interval** — increased from 5 minutes to 30 minutes.

- **Web server file transfer buffer** 

- **LWIP socket limit**

## [1.0.5] - 2026-03-25

### Fixed
- LED off inadvertently caused LCD's to turn off

- Partial revert of Wifi NVS code (prevents wifi loss during OTA updates)

### Changed
- New 24hr (no secs) clock (6th tube can be blank or Current weather icon)

## [1.0.4] - 2026-03-25

### Fixed

- OTA rollback —  firmware no longer silently reverts to previous version on first reboot after OTA flash

- WiFi first-connect — fixing the requirement to power cycle after first credential save

- Settings save dropping connection — display/theme saves no longer kill the web server

- Factory reset incomplete 

- RTC saving bug

- AP boot timeout — Setup AP now closes after 3 minutes if credentials are saved but STA never connects, preventing Nextube-Setup broadcasting indefinitely on deployed devices

### Added

SHT30 local sensor — Optional temperature/humidity sensor support; auto-detected on the shared I2C bus at boot; background polling every 30 s; exposed via /api/status and displayed in the web UI sensor tile

## [1.0.3] - 2026-03-22

- Added missing artwork, Some are still place holders (but its better then blanks)

- Split Weather panel into 2 screens with controls in the webui

- Added Update Checker

- Allow for custom theme packs (see notes on main Readme.md for structure), press refesh on Themes to scan uploaded files. 

- New "Update_type.txt" to package to say if a full or partial flash is needed.

## [1.0.2] - 2026-03-18

### Weather

- Met.no set as default weather source

- Temperature rounded to whole degrees in both tube display and log output

- °C/°F tube now OR-blends blank.jpg + degreec/degreef.jpg so the degree symbol renders correctly instead of looking like "0C"

- Waiting indicator changed from minus.jpg to dot.jpg (AMPM folder) on all 6 tubes while waiting for first fetch

- Removed 10-second startup delay — first fetch happens immediately on WiFi connect, retries every 5 seconds until successful, then resumes normal 10-minute polling

### Timers

- Middle touch button now pauses/resumes the timer in Countdown and Pomodoro modes (all other modes retain backlight toggle)

- Pomodoro work and break durations now configurable via Web UI (Services tab) and persisted in config.json

### Web UI / SPIFFS Browser

- Timer Settings card added to Services tab (countdown duration, Pomodoro work/break durations)

- Upload File(s) now supports multi-file selection

- New Upload Folder button — selects an entire local directory and recreates the full folder structure on SPIFFS

## [1.0.1] - 2026-03-17

### What's Fixed

**Web UI File Browser**

The SPIFFS file browser in the web interface now loads correctly. Previously, browsing audio files or images would silently fail and return an empty list. It now reliably lists all files and folders.

### What's Working Better and Nealy Fixed

**Audio Pops & Static**

The audible pop/static click that occurred at the start and end of every sound effect (button clicks, timer bells, alerts). The DAC output now ramps smoothly in and out instead of switching abruptly, making all audio transitions cleaner and but not yet silent.

**Audio Stutter**

Stuttering during longer sounds (e.g. timer.wav). The audio buffer is now correctly sized and drained, so brief storage slowdowns during playback no longer cause gaps or cut-offs in the audio but more work needed. 

---

### Under the Hood

- Hardened the settings save/load against malformed data that could previously crash the device

- Removed unused and duplicate internal code across the display and configuration modules

- Web UI status endpoint now correctly reflects the active display mode in all cases

## [1.0.0] - 2026-03-16

Initial public release, don't mind a few bugs


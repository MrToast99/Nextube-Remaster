/**
 * @file config_mgr.h
 * @brief Persistent JSON configuration – stored in /spiffs/config.json
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

/** Number of frequency bands stored in the mic noise baseline.
 *  Must equal MIC_BAND_COUNT in components/microphone/include/microphone.h.
 *  Kept as a local constant to avoid a circular header dependency between
 *  config_mgr and microphone (microphone already REQUIRES config_mgr).
 *  A _Static_assert in main.c enforces that the two constants stay in sync. */
#define CFG_MIC_BAND_COUNT  24

/* A freshly flashed firmware image is confirmed after this much uptime (see the OTA health gate in main.c); until then it cannot be flashed over. */
#define OTA_VALID_AFTER_S   180

/* Missing-stock-files exception list (see stock_exception_paths below) —
 * 32 entries is generous headroom (most real usage is a handful of removed
 * theme directories), and 96 chars comfortably fits any real STOCK_FILES
 * relative path. Bounded so config.json can't grow unbounded even if
 * someone excepts a large number of individual files one at a time. */
#define STOCK_EXCEPTION_MAX       32
#define STOCK_EXCEPTION_PATH_LEN  96

#ifdef __cplusplus
extern "C" {
#endif

/* ── App mode identifiers ──────────────────────────────────────────── */
typedef enum {
    APP_MODE_CLOCK      = 0,
    /* bit 1 is unused — was APP_MODE_COUNTDOWN; bit 2 is unused — was
     * APP_MODE_SCOREBOARD; bit 3 is unused — was APP_MODE_POMODORO. All
     * three kept as gaps so that saved enabled_modes bitmasks from older
     * firmware are not silently misread. */
    APP_MODE_DATE       = 4,
    APP_MODE_ALBUM      = 5,
    APP_MODE_WEATHER    = 6,
    APP_MODE_SPECTRUM   = 7,  /* microphone audio visualiser */
    APP_MODE_YOUTUBE    = 8,  /* social counter */
    APP_MODE_INSTAGRAM  = 9,
    APP_MODE_TIKTOK     = 10,
    APP_MODE_MASTODON   = 11,
    APP_MODE_ENERGY     = 12, /* Home Assistant energy data: flow, now, today's kWh, home */
    APP_MODE_MAX        = 13,
} app_mode_t;

/* ── Backlight effect modes ────────────────────────────────────────── */
typedef enum {
    BL_MODE_STATIC = 0,
    BL_MODE_BREATH,
    BL_MODE_RAINBOW,
    BL_MODE_OFF,
    BL_MODE_WLED = 4,  /* Follow WLED strips via UDP Notifier broadcast */
    BL_MODE_SUNMOON = 5,  /* Follow Sun/Moon — track the sun (day) / moon (night) across the 6 tubes */
} backlight_mode_t;
/* Highest backlight_mode_t value — loops over every mode (name lookups,
 * MQTT options) iterate 0..BL_MODE_LAST. Update when adding a mode. */
#define BL_MODE_LAST BL_MODE_SUNMOON

/* ── Configuration structure ───────────────────────────────────────── */
#define MIC_FLOOR_CHAIN_FLAG  0x8000u   /* see nextube_config_t.mic_floor_top_hz */

typedef struct {
    /* Display */
    app_mode_t       current_mode;
    char             theme[32];
    char             time_type[8];       /* "12H", "24H", or "24H_NS" */
    char             clock_tube5[16];    /* tube-5 content in 24H-no-sec mode: "blank"|"weather" */
    bool             leading_zero;       /* true = show "09:30", false = show " 9:30" */
    bool             web_live_preview;   /* web UI only: show the Display tab's live tube preview */
    uint8_t          led_brightness;     /* 0-100 */
    uint8_t          lcd_brightness;     /* primary brightness 0-100 */
    bool             auto_brightness;    /* enable night mode (shared window for LCD + LED) */
    uint8_t          night_brightness;   /* 0-100 — LCD backlight during the night window */
    uint8_t          led_night_brightness; /* 0-100 — accent LEDs during the night window */
    uint8_t          night_start_hour;   /* 0-23 */
    uint8_t          night_end_hour;     /* 0-23 (hour it switches back to primary) */
    backlight_mode_t backlight_mode;
    bool             backlight_on;
    uint8_t          backlight_rgb[6][3];
    uint8_t          sunmoon_sun_rgb[3];    /* Follow Sun/Moon mode — sun glow color */
    uint8_t          sunmoon_moon_rgb[3];   /* Follow Sun/Moon mode — moon glow color */
    uint8_t          led_effect_speed;  /* Breath / Rainbow animation speed 1 (slow) – 10 (fast); default 5 */
    bool             led_weather_override; /* let weather events (e.g. thunderstorm lightning) flash the accent LEDs */
    bool             led_follow_display;   /* accent LEDs go dark while the tubes are switched off (backlight_on == false) */
    uint16_t         display_timer_min;    /* middle pad hold: tubes off for this many minutes, then back on (0 = off, 1-1440) */
    bool             wlive_animate;        /* WeatherLive: true = realtime animation, false = static (redraw only on clock change) */
    /* Custom clock face — active when clock_face == "custom".  Ignored for
     * asset-theme clock faces (clock_face == ""), EXCEPT custom_font below,
     * which also drives the 24H_CX asset-theme info panels.                */
    char             clock_face[16];      /* "" = use theme, "custom" = Custom clock face */
    char             custom_bg[32];       /* background: "WeatherLive" = animated sky, "CustomColor" =
                                            * solid/gradient fill below, else theme name */
    char             custom_bg_fill[16];  /* "solid","linear_v","linear_h","diagonal","radial" —
                                            * only used when custom_bg == "CustomColor" */
    uint8_t          custom_bg_color1[3]; /* solid fill color, or gradient start color */
    uint8_t          custom_bg_color2[3]; /* gradient end color (ignored for "solid") */
    uint8_t          custom_font_color[3];   /* info-panel / label text RGB */
    uint8_t          custom_glyph_color[3];  /* clock digit glyph RGB */
    bool             custom_shadow;          /* font/text shadow on/off (info panels, labels — NOT clock digits, see custom_glyph_shadow) */
    uint8_t          custom_shadow_color[3]; /* font/text shadow RGB (used when custom_shadow=true) */
    uint8_t          custom_shadow_size;     /* font/text shadow blur radius, 1 (tight) .. 4 (wide); default 2.
                                               * Day value — see custom_shadow_size_night below for the night one. */
    bool             custom_glyph_shadow;          /* clock-digit-glyph shadow on/off — independent of custom_shadow (font/text) */
    uint8_t          custom_glyph_shadow_color[3]; /* clock-digit-glyph shadow RGB (used when custom_glyph_shadow=true) */
    uint8_t          custom_glyph_shadow_size;     /* clock-digit-glyph shadow blur radius, 1..4; default 2 — independent
                                                     * of custom_shadow_size (font/text). Day value — see
                                                     * custom_glyph_shadow_size_night below for the night one. */
    /* Night color set (issue #73) — a second font/glyph/shadow set that the
     * WeatherLive sky crossfades to through twilight, tracking the scene's
     * real geocoded sunrise/sunset. Only active while the animated WL sky is
     * the background; static/CustomColor backgrounds keep the day set. */
    bool             custom_night_colors;         /* enable the night set */
    uint8_t          custom_font_color_night[3];
    uint8_t          custom_glyph_color_night[3];
    bool             custom_shadow_night;         /* font/text shadow on/off at night (flips at mid-twilight) */
    uint8_t          custom_shadow_color_night[3];
    uint8_t          custom_shadow_size_night;    /* font/text shadow blur radius at night, 1..4; default 2.
                                                    * Like the on/off toggle above, this flips (not blends) at
                                                    * mid-twilight — a discrete 1-4 level has no meaningful
                                                    * in-between value the way an RGB channel does. Ignored in
                                                    * Drift mode, same as custom_shadow_night. */
    bool             custom_glyph_shadow_night;         /* clock-digit-glyph shadow on/off at night */
    uint8_t          custom_glyph_shadow_color_night[3];
    uint8_t          custom_glyph_shadow_size_night;    /* clock-digit-glyph shadow blur radius at night, 1..4;
                                                          * default 2 — independent of custom_shadow_size_night
                                                          * (font/text). Same flip-not-blend behaviour. */
    /* Night color set "Drift" mode: swaps the sun-position-driven crossfade
     * for a continuous A-B-A timer oscillation between the day and night
     * sets — an alternative to sun-tracking, not a variant of it. Default
     * false preserves existing "Follow sun" behaviour for every config that
     * predates this field. Only meaningful while custom_night_colors is on. */
    bool             custom_night_drift;
    uint16_t         custom_night_drift_period_s;  /* full A-B-A cycle length; default 300 (5 min), clamp >= 5 */
    char             custom_info_font[64];   /* WeatherLive / Custom face: TTF for the labels and info panels; "" = the same as custom_font, "builtin" = Logisoso */
    char             custom_font[64];        /* TTF filename in /spiffs/fonts/; "" = logisoso (u8g2 fallback).
                                               * Also applies to 24H_CX asset-theme Outdoor Temp/Humidity/Wind/
                                               * AQI/combined-H-T panels (they share wl_text() with WeatherLive). */
    /* "DotMatrix" theme — procedural 7x14-cell dot-matrix glyphs (ships with
     * no on-disk assets, like WeatherLive).  Every cell in a glyph's grid is
     * always painted, on or off, so both colors are independently set. */
    uint8_t          dm_on_color[3];         /* lit-dot RGB */
    uint8_t          dm_off_color[3];        /* unlit-dot RGB */
    /* "Segments" theme — procedural 16-segment display font (ships with no
     * on-disk assets, like DotMatrix/WeatherLive). Every one of a glyph's 16
     * segments is always painted, lit or unlit, so both colors are
     * independently set — same on/off-everywhere convention as DotMatrix. */
    uint8_t          seg_on_color[3];        /* lit-segment RGB */
    uint8_t          seg_off_color[3];       /* unlit-segment RGB */
    uint8_t          spectrum_rgb[3];       /* LED ring color for Spectrum mode [R, G, B] */
    uint8_t          spectrum_lcd_rgb[3];   /* LCD bar color for Spectrum mode [R, G, B] */
    bool             spectrum_lcd_wled;     /* true = LCD bars follow the WLED primary color
                                               (live, when WLED Sync is receiving packets);
                                               falls back to spectrum_lcd_rgb otherwise */
    uint8_t          spectrum_peak_rgb[3];  /* LCD bar peak-hold dot color [R, G, B];
                                               default white matches the old hardcoded dot */
    uint8_t          spectrum_bar_rise;     /* bar rise speed, 1 (slow, smooth) .. 10 (instant); default 4 */
    uint8_t          spectrum_bar_fall;     /* bar fall speed, 1 (lingers) .. 10 (drops at once); default 4 */
    uint8_t          spectrum_peak_fall;    /* peak dot fall speed, 1 (slow) .. 10 (fast); default 3 = 1.8 s top to bottom */
    uint8_t          spectrum_scope_thick;  /* oscilloscope trace thickness in pixels (1-8, default 2) */
    uint8_t          spectrum_style;        /* 0 = bars, 1 = oscilloscope trace across all six tubes, 2 = split scope (each tube its own band) */
    uint16_t         spectrum_peak_hold_ms; /* how long the peak dot waits at its peak before it starts to fall (0-2000, default 350) */
    uint8_t          spectrum_led_source;   /* 0 = custom glow color (amplitude-modulated),
                                               1 = follow configured accent mode (Static/Breath/Rainbow/Off) */
    bool             spectrum_led_beat_react; /* Breath/Rainbow only, and only while
                                               spectrum_led_source == 1: nudge the animation
                                               on each detected audio beat onset (mic_get_beat_pulse()).
                                               Default off — see components/microphone. */
    bool             notify_update_on_display; /* true = draw red indicator on tube 6 when a
                                                  firmware update is available.  Driven by the
                                                  web UI via POST /api/update_notify. */
    uint16_t         debug_log_persist_mask; /* bitmask: bit N = LOG_TAGS[N] (web UI's Debug
                                                 logging panel, same order) gets ESP_LOG_DEBUG
                                                 re-applied at boot, before display_task starts.
                                                 0 = no persisted tags (the panel's per-tag
                                                 toggles are otherwise runtime-only, reset every
                                                 reboot). See main.c's apply_persisted_debug_log_levels(). */
    /* Paths (or directory prefixes, ending in '/') the "Missing built-in
     * files" check should treat as expected-absent rather than missing —
     * set via that banner's exception picker (individual files, or a whole
     * directory like a removed theme, unchecked in one go). Matched exactly
     * or by prefix against STOCK_FILES entries in both stock_files_check()
     * and stock_repair_task() (web_server.c), so an excepted file is never
     * counted as missing or offered for repair. Genuinely new missing files
     * (not covered by any exception) still surface normally. */
    uint8_t          stock_exception_count;
    char             stock_exception_paths[STOCK_EXCEPTION_MAX][STOCK_EXCEPTION_PATH_LEN];
    bool             stock_auto_check_enabled; /* true (default) = stock_files_check_timer_cb()
                                                 runs automatically ~6s after boot (web_server.c).
                                                 Off just skips that automatic trigger — the
                                                 missing-files banner simply won't self-populate
                                                 at boot. The standalone "Verify & Repair" button
                                                 (stock_repair_task) and the post-hotpatch/
                                                 webui-pull refreshes still call
                                                 stock_files_check() directly and keep working, so
                                                 the banner still updates correctly after any of
                                                 those — this only turns off the unattended
                                                 boot-time scan itself. For someone who's
                                                 deliberately stripped down their stock files and
                                                 finds even the excepted, batched scan not worth
                                                 running unattended every boot. */
    uint16_t         enabled_modes;      /* bitmask: bit N = APP_MODE_N is enabled; default 0xFFF (all 12) */
    uint8_t          lcd_invert_mask;    /* bitmask: bit N = tube N needs INVON (color-inverted replacement panel) */
    uint8_t          lcd_init_profile[6];    /* per-tube panel profile: 0=Standard, 1=Vivid (gamma curve selector) */
    uint8_t          lcd_vcom[6];        /* per-tube VMCTR1 VCOM value 0x00–0x3F (0=14, standard; higher=more contrast) */
    float            lcd_gamma[6];       /* per-tube software gamma exponent 0.5–3.0 (1.0=off; >1 darkens midtones for washed panels) */
    int8_t           lcd_col_offset[6];  /* per-tube CASET column offset adj. -8..+8 (ST7735S variants need +2) */
    int8_t           lcd_row_offset[6];  /* per-tube RASET row offset adj. -8..+8 (ST7735S variants need +1) */
    uint8_t          lcd_tube_brightness[6]; /* per-tube software brightness 0-100 (100 = no scaling, default) */
    uint8_t          lcd_gain_r[6];          /* per-tube color balance 50-150 % (100 = neutral, default) */
    uint8_t          lcd_gain_g[6];
    uint8_t          lcd_gain_b[6];
    uint8_t          lcd_black_level[6];     /* per-tube black level 0-30 (0 = off, default); clips the darkest values to pure black */
    uint8_t          lcd_curve_r[6];         /* per-channel gamma multiplier 50-200 % (100 = neutral); <100 lifts that channel's darks */
    uint8_t          lcd_curve_g[6];
    uint8_t          lcd_curve_b[6];
    uint8_t          lcd_pedestal_r[6];      /* per-channel black pedestal 0-30 % (0 = off): the level pure black is raised to */
    uint8_t          lcd_pedestal_g[6];
    uint8_t          lcd_pedestal_b[6];
    uint8_t          lcd_shadow_lift[6];     /* per-tube shadow lift 0-100 (0 = off, default); brightens dark pixels only */

    /* Network */
    char             ssid[64];
    char             password[64];
    char             hostname[32];
    bool             static_ip_enabled;   /* false = DHCP (default) */
    char             static_ip[16];       /* dotted-quad; applied at boot only */
    char             static_netmask[16];
    char             static_gateway[16];
    char             static_dns1[16];
    char             static_dns2[16];     /* optional — empty = skip */

    /* Time */
    char             timezone[64];       /* POSIX TZ string e.g. "EST5EDT,M3.2.0,M11.1.0" */
    char             timezone_name[64];  /* IANA zone name the string above came from (e.g.
                                           * "America/Edmonton") — saved purely so the web UI
                                           * can detect a stale/renamed zone later: zones.json
                                           * is periodically regenerated from current tzdata
                                           * (tools/update_zones.py) and a zone's POSIX rule can
                                           * change (a DST law change, etc.) without its name
                                           * disappearing, which a plain "does my saved TZ string
                                           * still appear in zones.json" check can miss — it might
                                           * now just coincidentally match a DIFFERENT zone's
                                           * string. Empty on configs saved before this field
                                           * existed, or after a hand-typed custom TZ string —
                                           * both fall back to a same-string best-effort check
                                           * client-side. Defaults to "Etc/UTC", matching the
                                           * "UTC0" default below. */
    char             ntp_servers[4][64]; /* NTP server hostnames; empty string = skip slot */
    uint8_t          time_discipline_mode; /* experimental between-sync clock keeping (debug):
                                            * 0=off (reactive NTP), 1=ESP frequency disciplining,
                                            * 2=PCF8563 slaving */

    /* Weather */
    char             weather_source[16]; /* "wttr"/"openmeteo"/"metno" (no key), "openweather" (API key), or "external" (POST /api/weather) */
    char             weather_api_key[48];
    char             city[64];
    /* Last lat/lon pushed via POST /api/weather (external source).  Persisted so
     * the on-device Sunrise & Sunset panel works immediately on boot without a
     * geocoding call.  Written only when the coordinates change. */
    float            weather_ext_lat;
    float            weather_ext_lon;
    bool             weather_ext_loc_valid;
    bool             weather_ext_fill;   /* external source: fill wind/range/outlook/AQI the push lacks from Open-Meteo (needs lat/lon) */
    char             temp_format[12];    /* "Celsius" or "Fahrenheit" */
    char             wind_unit[8];       /* "km/h", "mph", or "m/s" */

    /* YouTube / Bilibili */
    char             video_site[16];     /* "youtube" or "bilibili" */
    char             youtube_id[48];
    char             youtube_key[48];
    char             bili_uid[24];

    /* Audio */
    char             click_file[64];     /* sound played on physical button press */
    bool             button_sound;       /* enable/disable button click sound */
    char             ticker_file[64];    /* sound played when MQTT/HA ticker text arrives */
    bool             ticker_sound;       /* play ticker_file when ticker text is set */
    bool             audio_enabled;      /* false = DAC off, complete silence  */
    uint8_t          volume;             /* 0-100 */
    bool             mic_enabled;        /* false = mic task idles; Spectrum mode shows silence */
    uint8_t          mic_adc_channel;    /* ADC1 channel 0-7 (0=GPIO36, 1=GPIO37, 2=GPIO38, 3=GPIO39,
                                           4=GPIO32, 5=GPIO33, 6=GPIO34, 7=GPIO35). Runtime-changeable
                                           via the debug panel without a rebuild. */
    uint16_t         mic_top_hz;         /* Spectrum range: centre of the highest of the 24 bands, Hz
                                            (1200-8000, default 8000); bands run from 280 Hz up to it */
    uint16_t         mic_floor_top_hz;   /* mic_top_hz | MIC_FLOOR_CHAIN_FLAG when mic_noise_floor[] was captured:
                                            a baseline from another layout, or from the older 8 kHz analysis
                                            chain (no flag), is ignored; 0 = unknown */
    float            mic_silence_gate;   /* Spectral silence gate: display blanks when
                                            the SUM of post-floor band power falls below
                                            this (silence <10, quiet audio >50; 0 = off).
                                            Frames below it publish all-zero bands.
                                            Runtime-tuneable via the debug panel.
                                            Default 25 (semantics changed from the old
                                            RMS² gate whose default was 250). */
    float            mic_noise_floor[CFG_MIC_BAND_COUNT]; /* Saved per-band noise baseline
                                           captured via "Capture Baseline" in the web UI.
                                           Applied at boot when mic_calibration_saved is true,
                                           skipping the ~4 s Phase 1 auto-calibration ramp. */
    bool             mic_calibration_saved;            /* true = mic_noise_floor[] is valid
                                           and should be applied on the next boot. */

    /* SHT30 sensor calibration */
    float            sht30_temp_offset;  /* °C added to every raw reading (negative corrects
                                           for ESP32 self-heating).  Default 0.  Applied at
                                           runtime via sht30_set_offset(); no restart required. */

    /* Background-feature toggles (boot-time gates — restart required to apply).
     * All default true so a config.json from older firmware retains current
     * behaviour after upgrade.  Disabling stops that subsystem's periodic
     * HTTPS polling — useful for users who don't want weather data,
     * subscriber counts, or LAN-side mDNS advertisement. (weather/
     * update_check/social share one background task — see
     * components/periodic_net_poll — so disabling only one of the three
     * doesn't free a dedicated stack; the shared task stays up until all
     * three are disabled.) */
    bool             weather_enabled;    /* gate weather polling (shared net_poll task) */
    bool             update_check_enabled; /* gate the periodic GitHub release check that
                                               drives the tube-6 update indicator and
                                               the Home Assistant "Nextube Update Available" topic */
    /* Automatic firmware update (controls in the hidden debug panel while it is being tested). */
    bool             auto_update_enabled;  /* install new releases by itself during a daily window */
    uint8_t          auto_update_policy;   /* 0 = same major.minor only (patch releases), 1 = any stable release */
    uint8_t          auto_update_hour;     /* local hour (0-23) the 2-hour window starts */
    bool             social_enabled;     /* master gate — if false, social counter polling never starts */
    bool             youtube_enabled;       /* gate subscribers_task YouTube fetch */
    uint16_t         sub_poll_interval_min; /* social counter re-poll interval in minutes (default 30, min 5) */
    bool             instagram_enabled; /* enable Instagram follower fetches (default true) */
    bool             tiktok_enabled;    /* enable TikTok follower fetches (default true) */
    char             instagram_user[48];   /* public Instagram username, no @ prefix */
    char             instagram_method[16]; /* "internal" (direct API) or "relay" */
    char             tiktok_user[48];       /* public TikTok username, no @ prefix */
    char             tiktok_key[64];        /* TikTok Research API bearer token; empty = use relay */
    char             tiktok_relay_host[64]; /* LAN IP of social_relay.py server, e.g. "192.168.1.100" */
    bool             mastodon_enabled;      /* enable Mastodon follower fetches (default false) */
    char             mastodon_user[48];     /* Mastodon username, no @ prefix */
    char             mastodon_instance[64]; /* Mastodon instance domain, e.g. "mastodon.social" */
    bool             mdns_enabled;       /* gate mDNS advertisement */

    /* MQTT / Home Assistant */
    bool             mqtt_enabled;       /* boot-time gate; restart required */
    char             mqtt_broker[64];    /* hostname or IP of MQTT broker */
    uint16_t         mqtt_port;          /* default 1883 */
    char             mqtt_user[32];      /* broker username (empty = anonymous) */
    char             mqtt_password[64];  /* broker password */
    bool             mqtt_ha_discovery;  /* publish HA auto-discovery payloads */
    /* Optional MQTT publishing groups (web UI checkboxes).  Publishing is
     * gated live; discovery payloads for newly enabled groups appear on the
     * next broker (re)connect or reboot. */
    bool             mqtt_pub_ntp;       /* NTP sync telemetry sensors (XTAL drift,
                                            RTC max error) — default off */
    bool             mqtt_pub_health;    /* WiFi RSSI / free heap / uptime sensors,
                                            published every 60 s — default off */
    bool             mqtt_pub_buttons;   /* touch presses as HA device triggers
                                            (left/middle/right) — default off */
    uint8_t          mqtt_publish_interval_s; /* "Clock to MQTT interval" — how often
                                            the publish task checks mode/display/
                                            brightness/theme/rotation for changes and
                                            publishes them; 1-60 s, default 30 */

    /* WLED Sync (receive) — listen for WLED UDP Notifier v2 broadcasts
     * and apply the primary color + brightness to the local accent LEDs.
     * Boot-time gate: restart required to start or stop the listener task.
     * Select backlight_mode = BL_MODE_WLED to activate synchronisation.      */
    bool             wled_sync_enabled;  /* start UDP listener task at boot     */
    uint16_t         wled_sync_port;     /* WLED Notifier port, default 21324   */

    /* Album */
    uint16_t         album_switch_ms;
    bool             album_shuffle;    /* true = randomise playback order on load */

    /* Weather panel rotation interval (ms between temp/humidity panel switch) */
    uint16_t         weather_panel_ms;
    bool             weather_panel0_en;  /* true = show temperature panel    */
    bool             weather_panel1_en;  /* true = show humidity panel       */
    bool             weather_panel2_en;  /* true = show sunrise/sunset panel */
    bool             weather_panel3_en;  /* true = show wind speed panel     */
    bool             weather_panel4_en;  /* true = show daily Hi/Lo panel    */
    bool             weather_panel5_en;  /* true = show indoor temperature panel (SHT30) */
    bool             weather_panel6_en;  /* true = show indoor humidity panel (SHT30)    */
    bool             weather_panel7_en;  /* true = show the 24 h rain / snow outlook chart (6 tubes) */
    uint16_t         energy_panel_ms;    /* Energy mode: how long each page is shown */
    bool             energy_page_flow;   /* Energy mode pages: flow diagram, power now, today's kWh, home today */
    bool             energy_page_now;
    bool             energy_page_today;
    bool             energy_page_home;
    bool             energy_show_solar;  /* Energy panel: show the solar zone when solar data is pushed (off = always left out) */
    bool             energy_show_battery;/* same for the battery zone */
    bool             weather_panel8_en;  /* true = show the Station page: pressure + trend, wind direction + gust, rain today */
    char             weather_station_units[8];   /* Station panel units: "follow" (the wind unit decides), "metric" (hPa, mm, km/h), "kpa" (metric with the pressure in kPa) or "us" (inHg, in, mph) */
    bool             weather_sun_split;  /* true = sunrise and sunset on separate screens, one large time each, laid out like the clock */

    /* Mode Rotation – auto-cycle through enabled modes on a timer.
     * When rotation_enabled is false the mode never changes automatically;
     * only UI API calls and physical button presses can change it.
     * rotation_modes == 0  → cycle all modes set in enabled_modes (default).
     * rotation_modes != 0  → cycle only the intersection of rotation_modes
     *                        and enabled_modes; falls back to enabled_modes if
     *                        the intersection is empty. */
    bool             rotation_enabled;     /* false = manual-only mode switching */
    uint16_t         rotation_interval_s;  /* seconds per mode; 0 treated as 60 */
    uint16_t         rotation_modes;       /* bitmask of modes to rotate; 0 = all enabled */
    uint8_t          rotation_weights[APP_MODE_MAX]; /* per-mode dwell multiplier (1–99, default 1).
                                            * effective dwell = rotation_interval_s × weight.
                                            * index == app_mode_t value.  0 treated as 1. */

    /* Quick Actions "Pause Rotation" button — which durations its menu offers.
     * UI-only: the device accepts any duration via POST /api/rotation_pause;
     * these just drive the web UI's menu. When only "until turned back on" is
     * offered, the button is a plain pause/resume toggle with no menu. */
    bool             rotation_pause_offer_indefinite;  /* offer "until turned back on" */
    char             rotation_pause_hours[32];         /* comma-separated hours, e.g. "1,2,8";
                                                        * empty = no timed pause options */

    /* Theme Rotation – auto-cycle through themes on a timer.
     * theme_rotation_count == 0 → rotate all installed themes.
     * theme_rotation_count  > 0 → rotate only the listed themes. */
    bool             theme_rotation_enabled;         /* false = manual-only */
    uint16_t         theme_rotation_interval_s;      /* seconds per theme; 0 treated as 300 */
    uint8_t          theme_rotation_count;           /* 0 = all themes */
    char             theme_rotation_themes[16][32];  /* selected theme names */

    /* Scheduled Burn-in – automatic LCD color-cycle recovery.
     * Fires at midnight on the configured interval (daily = every day,
     * weekly = every Sunday, monthly = 1st of month).  Calls
     * display_set_burnin_mask() autonomously from within the display task —
     * no web UI interaction required. */
    bool             burnin_auto_enabled;      /* false = disabled (default)         */
    uint8_t          burnin_auto_mask;         /* tube bitmask; 0x3F = all 6 tubes   */
    uint32_t         burnin_auto_duration_s;   /* session length, 1800–14400 s (default 3600 = 1 hr) */
    char             burnin_auto_interval[8];  /* "daily", "weekly" (Sunday), or "monthly" (1st) */
    uint8_t          burnin_auto_hour;         /* hour of day to fire, 0-23 (default 0 = midnight) */
    char             burnin_auto_mode[16];     /* "color-cycle" (default) or "snow" */

    /* Date display format (Custom Clock / date panels) */
    char             date_format[12];    /* "DD/MM/YY" (default, European) or "MM/DD/YY" (US) */

    /* Display localisation — ISO 639-1 language code controlling on-device text
     * that is rendered as words (currently the tube-6 WEEKDATE day name).
     * Supported: "en" (default), Western European (fr, de, es, it, pt, nl) and
     * Nordic (sv, no, da, fi).  The web UI language is chosen separately and
     * stored per-browser; this field is the device/tube setting only. */
    char             language[6];

    /* 24H Custom clock — tube 6 rotating info panels.
     * Each bool gates one panel; at least one must be enabled (enforced on load).
     * Rotation advances to the next enabled panel every tube6_panel_ms ms.      */
    bool             tube6_panel_weather;    /* Weather icon — shows current condition as full-tube JPEG */
    bool             tube6_panel_weekdate;   /* Day name (top half) + MMDD date (bottom half) */
    bool             tube6_panel_ht;         /* SHT30 temp (top half) + humidity (bottom half) */
    bool             tube6_panel_temp;       /* Outdoor temperature + today's forecast Hi/Lo */
    bool             tube6_panel_sunrise;    /* Sunrise & sunset times (U8g2 icon + local time) */
    bool             tube6_panel_push;       /* Externally-pushed JPG (POST /api/cx_image?tube=6) */
    bool             tube6_panel_humidity;   /* Outdoor humidity (drop symbol + value) */
    bool             tube6_panel_wind;        /* Wind speed (wind symbol + km/h value) */
    bool             tube6_panel_aqi;         /* Air quality — US EPA AQI (Open-Meteo, keyless) */
    bool             tube6_panel_outdoor_ht;  /* Outdoor temp (top half) + outdoor humidity (bottom half) —
                                                * combines what tube6_panel_temp + tube6_panel_humidity would
                                                * otherwise need two separate rotation slots for. */
    bool             tube6_panel_outlook;     /* Rain / snow outlook: first wet spell in the next 24 h + an hourly bar strip */
    bool             tube6_panel_energy;      /* Energy: grid balance, solar, battery (zones for the sources that are pushed) */
    bool             tube6_panel_station;     /* Station: pressure + trend, wind direction + gust, rain today */
    uint16_t         tube6_panel_ms;         /* ms per panel; below 1000 resets to 5000 */
    /* Dual info-panel mode (24H Custom): when true the colon is dropped and an
     * INDEPENDENT info panel is shown on BOTH tube 5 (2nd-from-right, LCD index
     * 4) and tube 6 (rightmost, LCD index 5).  Layout becomes H H M M [p5][p6].
     * tube 5 rotates through its own enabled set below; tube 6 keeps using the
     * tube6_panel_* set above.  When false: original single-panel layout
     * H H : M M [p6] with the colon. */
    bool             cx_dual_panel;
    bool             tube5_panel_weather;
    bool             tube5_panel_weekdate;
    bool             tube5_panel_ht;
    bool             tube5_panel_temp;
    bool             tube5_panel_sunrise;
    bool             tube5_panel_push;       /* Externally-pushed JPG (POST /api/cx_image?tube=5) */
    bool             tube5_panel_humidity;   /* Outdoor humidity (drop symbol + value) */
    bool             tube5_panel_wind;        /* Wind speed (wind symbol + km/h value) */
    bool             tube5_panel_aqi;         /* Air quality — US EPA AQI (Open-Meteo, keyless) */
    bool             tube5_panel_outdoor_ht;  /* Outdoor temp (top half) + outdoor humidity (bottom half) */
    bool             tube5_panel_outlook;     /* Rain / snow outlook (see tube6_panel_outlook) */
    bool             tube5_panel_energy;      /* Energy (see tube6_panel_energy) */
    bool             tube5_panel_station;     /* Station (see tube6_panel_station) */
    char             aqi_standard[8];         /* AQI scale: "auto" (by location) | "us" | "eu" */
    char             update_repo[64];
} nextube_config_t;

/** Initialise config module – loads from flash or sets defaults. */
void config_mgr_init(void);

/** Save current config.json to NVS before a LittleFS wipe.
 *  config_mgr_init() will restore it automatically if no config.json
 *  is found on the freshly-flashed filesystem. */
void config_backup_to_nvs(void);

/** Global TLS serialisation – acquire before any esp_http_client HTTPS call,
 *  release after esp_http_client_cleanup().  Guarantees only one mbedTLS
 *  SSL context exists at a time, preventing internal-SRAM exhaustion from
 *  concurrent handshakes — e.g. the shared periodic_net_poll task's own
 *  fetches (weather/subscribers/update_check) overlapping with an OTA pull,
 *  a WebUI update, or a stock-file repair running as a separate task. */
void tls_sem_take(void);
void tls_sem_give(void);

/* Heap diagnostics are compiled in only for the heap-tracing debug build (CONFIG_HEAP_TRACING_STANDALONE) or when NX_HEAP_LOG is
 * defined; in every other build both calls below are empty, so a release build has no extra log lines, no heap walks and no timers. */
#include "sdkconfig.h"
#if defined(CONFIG_HEAP_TRACING_STANDALONE) || defined(NX_HEAP_LOG)
#define NX_HEAP_DIAG 1
#endif

/** Heap-fragmentation watch. Call it at points that follow a runtime operation (and before the next one): when the largest free block
 *  of internal RAM that can hold a task stack has dropped by 1 KB or more since the previous call from anywhere, it logs
 *  "heap: largest A -> B after <label>" (and the recovery, when it grows back by 1 KB or more). The change is attributed to the
 *  interval before the call, so use a label for what just finished. Cheap enough for a few calls a minute. */
#ifdef NX_HEAP_DIAG
void heap_watch(const char *label);
#else
static inline void heap_watch(const char *label) { (void)label; }
#endif

/** Always logs "heap: [label] internal free=… largest=… free blocks=…" (the 8-bit internal heap a stack comes from), then runs
 *  heap_watch(). For fixed points in the boot sequence, to see where the layout of two boots starts to differ. */
#ifdef NX_HEAP_DIAG
void heap_checkpoint(const char *label);
#else
static inline void heap_checkpoint(const char *label) { (void)label; }
#endif

/** Acquire / release the config mutex.
 *  Must bracket any code that reads multiple fields from config_get() to
 *  prevent torn reads when config_set_json() writes concurrently.
 *  The underlying mutex is recursive: the same task may call config_lock()
 *  while already holding it (e.g. on_touch() → config_set_json()). */
void config_lock(void);
void config_unlock(void);

/** Get pointer to the live config.  Call only while holding config_lock(). */
const nextube_config_t *config_get(void);

/* The 24H Custom info panels, in the order the display numbers them (the panel kinds of render_cx_panel()), and the weather-mode pages.
 * The per-panel config flags (tube6_panel_*, tube5_panel_*, weather_panelN_en) stay separate fields and JSON keys; these helpers give the
 * display and the web server the same flags as arrays, so a new panel is one line in config_mgr.c's lists instead of a dozen places. */
enum { CFG_CXP_WEATHER, CFG_CXP_WEEKDATE, CFG_CXP_HT, CFG_CXP_TEMP, CFG_CXP_SUNRISE, CFG_CXP_PUSH, CFG_CXP_HUMIDITY, CFG_CXP_WIND,
       CFG_CXP_AQI, CFG_CXP_OUTDOOR_HT, CFG_CXP_OUTLOOK, CFG_CXP_STATION, CFG_CXP_ENERGY, CFG_CXP_COUNT };
#define CFG_WX_PANEL_COUNT 9
/* Which panels are enabled for tube 6 (tube == 6) or tube 5 (tube == 5), in CFG_CXP_* order. Returns how many are on. */
int  config_cx_panels(const nextube_config_t *cfg, int tube, bool out[CFG_CXP_COUNT]);
/* Which weather-mode pages are enabled (page 0..8). */
void config_weather_panels(const nextube_config_t *cfg, bool out[CFG_WX_PANEL_COUNT]);

/** The per-tube LCD tuning values only (everything the Advanced LCD Tuning card sets), under the same names as in nextube_config_t. */
typedef struct {
    uint8_t lcd_invert_mask;
    uint8_t lcd_init_profile[6];
    uint8_t lcd_vcom[6];
    float   lcd_gamma[6];
    int8_t  lcd_col_offset[6];
    int8_t  lcd_row_offset[6];
    uint8_t lcd_tube_brightness[6];
    uint8_t lcd_shadow_lift[6];
    uint8_t lcd_gain_r[6], lcd_gain_g[6], lcd_gain_b[6];
    uint8_t lcd_black_level[6];
    uint8_t lcd_curve_r[6], lcd_curve_g[6], lcd_curve_b[6];
    uint8_t lcd_pedestal_r[6], lcd_pedestal_g[6], lcd_pedestal_b[6];
} lcd_tuning_t;

/** Copies the saved LCD tuning values out of the live config. */
void config_get_lcd_tuning(lcd_tuning_t *out);

/** Starts from the saved LCD tuning and overlays the lcd_* keys found in `json` (same keys, ranges and clamping as config.json), without touching
 *  the live config or flash. Returns false when `json` is not valid JSON. Used by the LCD preview (A/B compare). */
bool config_parse_lcd_tuning(const char *json, lcd_tuning_t *out);

/** Update config from a JSON string, save to flash, and broadcast. */
bool config_set_json(const char *json, size_t len);

/** Serialise current config to a heap-allocated JSON string (caller frees).
 *  include_password: true  → includes the WiFi password (for flash save / backup).
 *                    false → omits it and adds a "has_password" bool instead
 *                            (for GET /api/settings, so the secret never leaves
 *                            the device and no second parse is needed). */
char *config_to_json(bool include_password);

/** Reset to factory defaults and save. */
void config_reset(void);

/** Flash write-health counter — session-scoped (resets on reboot), incremented
 * whenever a low-level flash write/erase genuinely fails: config.json save
 * (temp-file write or the atomic rename), or a LittleFS OTA partition
 * erase/write. Deliberately NOT incremented for application-level failures
 * (bad path, out of space) — only for conditions that indicate the flash
 * hardware itself is failing to do what it was asked. A healthy chip should
 * see this stay at 0 for the life of the device. */
void     config_mgr_note_flash_write_failure(void);
uint32_t config_mgr_get_flash_write_fail_count(void);

/** Advance to the next enabled mode and save.
 *  Called by the display task when the rotation timer fires.
 *  Skips modes that are not set in enabled_modes.  Thread-safe. */
void config_set_mode    (app_mode_t mode); /* RAM-only – no flash write */
void config_advance_mode(void);            /* RAM-only – no flash write */
void config_set_theme   (const char *theme); /* RAM-only – no flash write */
void config_set_backlight(bool on);          /* RAM-only – tubes start on after a restart */

/** "Home Assistant switched the tubes off" – the only display state kept across a power loss
 *  (one small NVS write, only when the value changes). Set by MQTT display/set OFF, cleared by
 *  MQTT ON, any tap that switches the tubes on, the timer ending, and a factory reset. */
void config_set_display_hold_off(bool off);
bool config_get_display_hold_off(void);

/** Return the canonical display name string for a mode enum value.
 *  Returns "Clock" for any out-of-range value.
 *  Single authoritative definition – eliminates duplicate string tables in
 *  main.c, config_mgr.c, and web_server.c. */
const char *app_mode_name(app_mode_t mode);

/** Return the canonical string for a backlight_mode_t value ("Static",
 *  "Breath", "Rainbow", "Off", "WLED", "SunMoon") — the same strings the
 *  web UI's #f-blmode select and parse_json()'s "backlight_mode" key use.
 *  Returns "Static" for any out-of-range value. */
const char *backlight_mode_name(backlight_mode_t mode);

#ifdef __cplusplus
}
#endif

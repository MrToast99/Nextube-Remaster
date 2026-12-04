/**
 * @file ha_mqtt.c
 * @brief Home Assistant MQTT integration for Nextube-Remaster.
 *
 * Topics (using device hostname as unique ID):
 *
 * Published:
 *   nextube/<host>/sensor/temperature/state  {"temperature": 21.4}
 *   nextube/<host>/sensor/humidity/state     {"humidity": 55.1}
 *   nextube/<host>/mode/state                "Clock"
 *   nextube/<host>/display/state             "ON" or "OFF"
 *   nextube/<host>/brightness/state          "75"
 *   nextube/<host>/led_brightness/state      "60"
 *   nextube/<host>/led_mode/state             "Breath"
 *   nextube/<host>/theme/state               "Nixie"
 *   nextube/<host>/rotation/state            "ON" or "OFF"
 *   nextube/<host>/ticker/state              current ticker text, or "" when cleared
 *   nextube/<host>/ticker_speed/state        ticker scroll speed (px per 200 ms tick)
 *   nextube/<host>/ticker_sound/state        "ON" or "OFF" — chime on ticker text
 *   nextube/<host>/ntp/xtal_drift/state      signed ms; per NTP sync (retained)
 *   nextube/<host>/ntp/rtc_err/state         ms; PCF worst hold error (retained)
 *   nextube/<host>/health/state              {"rssi","heap","uptime_min"} / 60 s
 *                                            (optional group: mqtt_pub_health)
 *   nextube/<host>/button/state              "left"/"middle"/"right" per press
 *                                            (optional group: mqtt_pub_buttons)
 *   nextube/<host>/update/state              "ON" or "OFF" — newer firmware release
 *                                            available (retained; from update_check task)
 *   nextube/<host>/update/latest_version/state "1.18.0" (retained)
 *
 * Subscribed:
 *   nextube/<host>/mode/set                  "Weather"
 *   nextube/<host>/display/set               "ON" or "OFF"
 *   nextube/<host>/brightness/set            "75"
 *   nextube/<host>/led_brightness/set        "60"
 *   nextube/<host>/led_mode/set              "Breath"
 *   nextube/<host>/theme/set                 "DarkSlate"
 *   nextube/<host>/rotation/set              "ON" or "OFF"
 *   nextube/<host>/ticker/set                UTF-8 string ≤ 255 chars; empty = cancel
 *   nextube/<host>/ticker_speed/set          ticker scroll speed 1–20 (px per 200 ms tick)
 *   nextube/<host>/ticker_sound/set          "ON"/"OFF" — play cfg->ticker_file on ticker text
 *
 * HA auto-discovery:
 *   homeassistant/sensor/<host>_temp/config
 *   homeassistant/sensor/<host>_hum/config
 *   homeassistant/sensor/<host>_fw/config
 *   homeassistant/select/<host>_mode/config
 *   homeassistant/select/<host>_theme/config
 *   homeassistant/switch/<host>_display/config
 *   homeassistant/switch/<host>_rotation/config
 *   homeassistant/number/<host>_brightness/config
 *   homeassistant/number/<host>_led_brightness/config
 *   homeassistant/select/<host>_led_mode/config
 *   homeassistant/text/<host>_ticker/config
 *   homeassistant/number/<host>_ticker_speed/config
 *   homeassistant/switch/<host>_ticker_sound/config
 *   homeassistant/sensor/<host>_xtal_drift/config
 *   homeassistant/sensor/<host>_rtc_err/config
 *   homeassistant/binary_sensor/<host>_update/config
 *   homeassistant/sensor/<host>_update_ver/config
 *
 * Firmware version:
 *   nextube/<host>/firmware/state              "1.10.0"  (retained)
 */

#include "ha_mqtt.h"
#include "config_mgr.h"
#include "fw_version.h"
#include "sht30.h"
#include "weather.h"     /* air-quality sensor (weather_get_aqi)        */
#include "display.h"
#include "update_check.h" /* autonomous GitHub release check → update binary sensor */
#include "audio.h"       /* ticker notification chime (audio_play_file) */
#include "ntp_time.h"    /* NTP sync-stats listener → HA sensors        */
#include "leds.h"        /* leds_effective_brightness — LED Brightness state */
#include "wled_sync.h"   /* wled_sync_is_running — gates the LED Mode "WLED" option */
#include "esp_wifi.h"    /* RSSI for the optional health sensors, and
                          * WIFI_EVENT for the outage-detection handler  */
#include "esp_netif.h"   /* IP_EVENT for the outage-detection handler   */
#include "esp_event.h"   /* esp_event_handler_register                 */
#include "esp_system.h"  /* esp_get_free_heap_size                      */
#include "esp_timer.h"   /* uptime for the health sensors               */
#include "esp_heap_caps.h" /* heap_caps_get_largest_free_block - diagnostic on client-start failure */

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <dirent.h>  /* opendir/readdir — build_theme_options_json()       */

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "mqtt_client.h"

static const char *TAG = "ha_mqtt";

/* ── File-scope state ──────────────────────────────────────────────── */
static esp_mqtt_client_handle_t s_client = NULL;
static volatile bool            s_connected = false;

/* Defined near ha_mqtt_pause()/_resume() below, alongside the rest of the
 * WiFi-outage-detection doc comment — forward-declared here so ha_mqtt_start()
 * can register it before its definition point in the file. */
static void ha_mqtt_wifi_event_handler(void *arg, esp_event_base_t base,
                                       int32_t event_id, void *event_data);

/* ── Topic helpers ─────────────────────────────────────────────────── */
#define TOPIC_MAXLEN 96

/* ── Ticker state ──────────────────────────────────────────────────── */
#define TICKER_MAX_LEN 255
static char              s_ticker_text[TICKER_MAX_LEN + 1] = "";
static SemaphoreHandle_t s_ticker_mutex                    = NULL;
/* Precomputed topic strings (built once in ha_mqtt_start) */
static char s_topic_ticker_set  [TOPIC_MAXLEN] = "";
static char s_topic_ticker_state[TOPIC_MAXLEN] = "";

/* Cached config values read at start() — broker may not be reachable
 * immediately; these are used throughout the task lifetime. */
static char   s_hostname[32];
static char   s_broker[64];
static uint16_t s_port;
static char   s_user[32];
static char   s_pass[64];
static bool   s_discovery;

static void make_topic(char *buf, size_t n, const char *suffix)
{
    snprintf(buf, n, "nextube/%s/%s", s_hostname, suffix);
}

/* Restrict a token to [A-Za-z0-9_-] in place, replacing everything else
 * with '_'. s_hostname is interpolated unescaped into both MQTT topic
 * strings and hand-built JSON discovery payloads — a hostname containing
 * '"' or '\' would corrupt the JSON, so it must never carry those chars. */
static void sanitize_mqtt_token(char *s)
{
    for (; *s; s++) {
        char c = *s;
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-'))
            *s = '_';
    }
}

/* Shared LCD + LED night window (auto_brightness toggle + night hours) —
 * the same condition display.c and leds.c apply. Call with config_lock()
 * held. */
static bool night_mode_active(const nextube_config_t *cfg)
{
    return cfg->auto_brightness &&
           ntp_is_night_window(cfg->night_start_hour, cfg->night_end_hour);
}

/* True current brightness of the panels right now — NOT simply
 * cfg->lcd_brightness, which is just the primary/daytime SETTING. The
 * actual output differs from it when the backlight is switched off (0) or
 * Night Mode is active (night_brightness). Reported so the MQTT "Nextube LCD
 * Brightness" number's STATE always matches reality.
 *
 * Writes (brightness/set) go to whichever setting is currently in effect —
 * night_brightness during the night window, lcd_brightness otherwise — so
 * the slider changes exactly what it shows instead of snapping back and
 * silently changing the other one. The LED Brightness number works the same
 * way (leds_effective_brightness()). Call with config_lock() held. */
static uint8_t effective_brightness(const nextube_config_t *cfg)
{
    if (!cfg->backlight_on) return 0;
    return night_mode_active(cfg) ? cfg->night_brightness : cfg->lcd_brightness;
}

/* ── Publish helpers ───────────────────────────────────────────────── */
static void publish(const char *topic, const char *payload, int retain)
{
    if (!s_connected || !s_client) return;
    esp_mqtt_client_publish(s_client, topic, payload, 0, 1, retain);
}

/* Builds the CONTENTS of the Theme select's "options":[...] array (no
 * brackets) into `out` — mirrors web_server.c's api_themes(): the same
 * three procedural built-ins, then every directory under
 * /spiffs/images/themes/ (custom/uploaded themes). A select entity's state
 * has to be one of its configured options or HA reports "unknown"
 * regardless of what's on the state topic, so a custom theme needs to
 * appear here too. Deliberately duplicates api_themes()'s scan rather than
 * sharing code across components — too small a duplicate to be worth a
 * cross-component refactor. Stops adding names once `out` is full rather
 * than overflowing it. */
static void build_theme_options_json(char *out, size_t out_sz)
{
    out[0] = '\0';
    size_t used = 0;

    /* On overflow, sets used = out_sz as a "stop, buffer is full" sentinel
     * instead of returning directly — an early return here would skip
     * closedir(dp) below when the overflow happens mid-scan, leaking a
     * directory handle every time a device has enough custom themes to
     * fill this. The caller's loop condition below checks `used < out_sz`
     * so it winds down normally (still reaching closedir()) instead of
     * needing its own check after every single call. */
#define ADD_THEME(name) do { \
        int n = snprintf(out + used, out_sz - used, "%s\"%s\"", used ? "," : "", (name)); \
        if (n < 0 || (size_t)n >= out_sz - used) { out[used] = '\0'; used = out_sz; } \
        else { used += (size_t)n; } \
    } while (0)

    ADD_THEME("WeatherLive");
    ADD_THEME("WeatherLive Demo");
    ADD_THEME("DotMatrix");
    ADD_THEME("Segments");

    DIR *dp = opendir("/spiffs/images/themes");
    if (dp) {
        struct dirent *e;
        while (used < out_sz && (e = readdir(dp)) != NULL) {
            if (e->d_type == DT_DIR && e->d_name[0] != '.')
                ADD_THEME(e->d_name);
        }
        closedir(dp);
    }
#undef ADD_THEME
}

/* ── Discovery payloads ────────────────────────────────────────────── */
/* include_sensors: publish the SHT30-backed temperature/humidity sensors and
 * the outdoor AQI sensor.  Callers pass false when the SHT30 is not present
 * so HA doesn't get discovery configs for entities that will never publish
 * a state.  Every other entity (mode/display/brightness/theme/rotation/
 * firmware/update) is unconditional — those don't depend on SHT30 presence.
 *
 * A vTaskDelay(1) follows every publish() call here and in
 * publish_ticker_discovery() below — the only place in this subsystem
 * where a dozen-plus publishes fire back-to-back, unlike every other call
 * site's single, isolated publish. On real hardware this burst measured
 * ~2s uninterrupted (each QoS-1 publish waits on the broker's PUBACK),
 * long enough to visibly stall anything else needing scheduling then (e.g.
 * the display task's boot-wait animation). The 1-tick delays are cheap
 * next to that, in exchange for giving other tasks real gaps to run — same
 * trade as stock_files_check()'s scan loop. */
static void publish_discovery(bool include_sensors)
{
    char topic[TOPIC_MAXLEN];
    /* One state/command topic pair reused by every entity below, rather
     * than a fresh pair per entity — they all shared one scope, so each
     * new entity grew this frame on the MQTT task's fixed stack. */
    char st[TOPIC_MAXLEN], cmd[TOPIC_MAXLEN];
    /* 1024, not the 768 every other payload in this function actually needs:
     * the Theme select's payload alone (skeleton + dev[] + both topics +
     * theme_opts[440] below) runs up to ~845 B worst case once a device
     * hostname near its 32-char cap and a handful of custom themes are both
     * in play — bumped here, once, for the whole function rather than
     * fighting for scraps inside 768 for just that one entity. */
    char payload[1024];

    /* Device block — reused in every payload.
     * sw_version appears in HA → Devices → device card as "Firmware version". */
    char dev[192];
    snprintf(dev, sizeof(dev),
             "\"identifiers\":[\"%s\"],\"name\":\"Nextube\","
             "\"model\":\"Nextube-Remaster\","
             "\"manufacturer\":\"MrToast99\","
             "\"sw_version\":\"%s\"",
             s_hostname, FW_VERSION_STR);

    if (include_sensors) {
        /* ── Temperature sensor ── */
        make_topic(st, sizeof(st), "sensor/temperature/state");
        snprintf(topic, sizeof(topic),
                 "homeassistant/sensor/%s_temp/config", s_hostname);
        snprintf(payload, sizeof(payload),
                 "{"
                 "\"name\":\"Nextube Temperature\","
                 "\"unique_id\":\"%s_temp\","
                 "\"state_topic\":\"%s\","
                 "\"value_template\":\"{{ value_json.temperature }}\","
                 "\"unit_of_measurement\":\"°C\","
                 "\"device_class\":\"temperature\","
                 "\"device\":{%s}"
                 "}",
                 s_hostname, st, dev);
        publish(topic, payload, 1);
        vTaskDelay(pdMS_TO_TICKS(1));

        /* ── Humidity sensor ── */
        make_topic(st, sizeof(st), "sensor/humidity/state");
        snprintf(topic, sizeof(topic),
                 "homeassistant/sensor/%s_hum/config", s_hostname);
        snprintf(payload, sizeof(payload),
                 "{"
                 "\"name\":\"Nextube Humidity\","
                 "\"unique_id\":\"%s_hum\","
                 "\"state_topic\":\"%s\","
                 "\"value_template\":\"{{ value_json.humidity }}\","
                 "\"unit_of_measurement\":\"%%\","
                 "\"device_class\":\"humidity\","
                 "\"device\":{%s}"
                 "}",
                 s_hostname, st, dev);
        publish(topic, payload, 1);
        vTaskDelay(pdMS_TO_TICKS(1));

        /* ── Air-quality sensor (outdoor AQI from Open-Meteo) ── */
        make_topic(st, sizeof(st), "sensor/aqi/state");
        snprintf(topic, sizeof(topic),
                 "homeassistant/sensor/%s_aqi/config", s_hostname);
        snprintf(payload, sizeof(payload),
                 "{"
                 "\"name\":\"Nextube Air Quality\","
                 "\"unique_id\":\"%s_aqi\","
                 "\"state_topic\":\"%s\","
                 "\"value_template\":\"{{ value_json.aqi }}\","
                 "\"device_class\":\"aqi\","
                 "\"state_class\":\"measurement\","
                 "\"device\":{%s}"
                 "}",
                 s_hostname, st, dev);
        publish(topic, payload, 1);
        vTaskDelay(pdMS_TO_TICKS(1));

    }

    /* ── Rain / snow outlook (next 24 h, Open-Meteo): one state topic, three sensors. Independent of the SHT30, so outside include_sensors. ── */
    make_topic(st, sizeof(st), "sensor/precip/state");
    snprintf(topic, sizeof(topic), "homeassistant/sensor/%s_precip_type/config", s_hostname);
    snprintf(payload, sizeof(payload),
             "{"
             "\"name\":\"Nextube Next Precipitation\","
             "\"unique_id\":\"%s_precip_type\","
             "\"state_topic\":\"%s\","
             "\"value_template\":\"{{ value_json.type }}\","
             "\"icon\":\"mdi:umbrella\","
             "\"device\":{%s}"
             "}",
             s_hostname, st, dev);
    publish(topic, payload, 1);
    vTaskDelay(pdMS_TO_TICKS(1));
    snprintf(topic, sizeof(topic), "homeassistant/sensor/%s_precip_in/config", s_hostname);
    snprintf(payload, sizeof(payload),
             "{"
             "\"name\":\"Nextube Next Precipitation In\","
             "\"unique_id\":\"%s_precip_in\","
             "\"state_topic\":\"%s\","
             "\"value_template\":\"{{ none if value_json.minutes < 0 else value_json.minutes }}\","
             "\"unit_of_measurement\":\"min\","
             "\"device_class\":\"duration\","
             "\"device\":{%s}"
             "}",
             s_hostname, st, dev);
    publish(topic, payload, 1);
    vTaskDelay(pdMS_TO_TICKS(1));
    snprintf(topic, sizeof(topic), "homeassistant/sensor/%s_precip_mm/config", s_hostname);
    snprintf(payload, sizeof(payload),
             "{"
             "\"name\":\"Nextube Next Precipitation Amount\","
             "\"unique_id\":\"%s_precip_mm\","
             "\"state_topic\":\"%s\","
             "\"value_template\":\"{{ value_json.mm }}\","
             "\"unit_of_measurement\":\"mm/h\","
             "\"device\":{%s}"
             "}",
             s_hostname, st, dev);
    publish(topic, payload, 1);
    vTaskDelay(pdMS_TO_TICKS(1));
    /* ── Mode select ── */
    make_topic(st, sizeof(st), "mode/state");
    make_topic(cmd, sizeof(cmd), "mode/set");
    snprintf(topic, sizeof(topic),
             "homeassistant/select/%s_mode/config", s_hostname);
    snprintf(payload, sizeof(payload),
             "{"
             "\"name\":\"Nextube Mode\","
             "\"unique_id\":\"%s_mode\","
             "\"state_topic\":\"%s\","
             "\"command_topic\":\"%s\","
             "\"options\":["
               "\"Clock\","
               "\"YouTube\",\"Date\",\"Album\",\"Weather\","
               "\"Spectrum\",\"Instagram\",\"TikTok\",\"Mastodon\",\"Energy\""
             "],"
             "\"device\":{%s}"
             "}",
             s_hostname, st, cmd, dev);
    publish(topic, payload, 1);
    vTaskDelay(pdMS_TO_TICKS(1));

    /* ── Display switch (backlight on/off) ── */
    make_topic(st, sizeof(st), "display/state");
    make_topic(cmd, sizeof(cmd), "display/set");
    snprintf(topic, sizeof(topic),
             "homeassistant/switch/%s_display/config", s_hostname);
    snprintf(payload, sizeof(payload),
             "{"
             "\"name\":\"Nextube Display\","
             "\"unique_id\":\"%s_display\","
             "\"state_topic\":\"%s\","
             "\"command_topic\":\"%s\","
             "\"payload_on\":\"ON\","
             "\"payload_off\":\"OFF\","
             "\"device\":{%s}"
             "}",
             s_hostname, st, cmd, dev);
    publish(topic, payload, 1);
    vTaskDelay(pdMS_TO_TICKS(1));

    /* ── Brightness number ── */
    make_topic(st, sizeof(st), "brightness/state");
    make_topic(cmd, sizeof(cmd), "brightness/set");
    snprintf(topic, sizeof(topic),
             "homeassistant/number/%s_brightness/config", s_hostname);
    snprintf(payload, sizeof(payload),
             "{"
             "\"name\":\"Nextube LCD Brightness\","
             "\"unique_id\":\"%s_brightness\","
             "\"state_topic\":\"%s\","
             "\"command_topic\":\"%s\","
             "\"min\":0,\"max\":100,\"step\":1,"
             "\"mode\":\"slider\","
             "\"device\":{%s}"
             "}",
             s_hostname, st, cmd, dev);
    publish(topic, payload, 1);
    vTaskDelay(pdMS_TO_TICKS(1));

    /* ── LED brightness number ── */
    make_topic(st, sizeof(st), "led_brightness/state");
    make_topic(cmd, sizeof(cmd), "led_brightness/set");
    snprintf(topic, sizeof(topic),
             "homeassistant/number/%s_led_brightness/config", s_hostname);
    snprintf(payload, sizeof(payload),
             "{"
             "\"name\":\"Nextube LED Brightness\","
             "\"unique_id\":\"%s_led_brightness\","
             "\"state_topic\":\"%s\","
             "\"command_topic\":\"%s\","
             "\"min\":0,\"max\":100,\"step\":1,"
             "\"mode\":\"slider\","
             "\"device\":{%s}"
             "}",
             s_hostname, st, cmd, dev);
    publish(topic, payload, 1);
    vTaskDelay(pdMS_TO_TICKS(1));

    /* ── LED mode select ── */
    /* Options come from backlight_mode_name(), the same list the settings
     * JSON uses. "WLED" is only offered while the WLED Sync listener is
     * running — it only starts at boot, and without it WLED mode just holds
     * the LEDs off with no explanation in HA (led_mode/set refuses it too). */
    char led_opts[96] = "";
    size_t lo = 0;
    for (int m = 0; m <= BL_MODE_LAST; m++) {
        if (m == BL_MODE_WLED && !wled_sync_is_running()) continue;
        int n = snprintf(led_opts + lo, sizeof(led_opts) - lo, "%s\"%s\"",
                         lo ? "," : "", backlight_mode_name((backlight_mode_t)m));
        if (n < 0 || (size_t)n >= sizeof(led_opts) - lo) break;
        lo += (size_t)n;
    }
    make_topic(st, sizeof(st), "led_mode/state");
    make_topic(cmd, sizeof(cmd), "led_mode/set");
    snprintf(topic, sizeof(topic),
             "homeassistant/select/%s_led_mode/config", s_hostname);
    snprintf(payload, sizeof(payload),
             "{"
             "\"name\":\"Nextube LED Mode\","
             "\"unique_id\":\"%s_led_mode\","
             "\"state_topic\":\"%s\","
             "\"command_topic\":\"%s\","
             "\"options\":[%s],"
             "\"device\":{%s}"
             "}",
             s_hostname, st, cmd, led_opts, dev);
    publish(topic, payload, 1);
    vTaskDelay(pdMS_TO_TICKS(1));

    /* ── Theme select ── */
    make_topic(st, sizeof(st), "theme/state");
    make_topic(cmd, sizeof(cmd), "theme/set");
    /* 440 keeps the full theme payload below (skeleton + dev[] + both
     * topics + this) comfortably under sizeof(payload) even at each field's
     * worst case (~845 B total — see payload[]'s own comment above) — not
     * that themes are expected to ever need anywhere near this many bytes.
     * See build_theme_options_json()'s doc comment — it stops cleanly
     * rather than overflowing if a device somehow has more custom themes
     * than even this fits. */
    char theme_opts[440];
    build_theme_options_json(theme_opts, sizeof(theme_opts));
    snprintf(topic, sizeof(topic),
             "homeassistant/select/%s_theme/config", s_hostname);
    snprintf(payload, sizeof(payload),
             "{"
             "\"name\":\"Nextube Theme\","
             "\"unique_id\":\"%s_theme\","
             "\"state_topic\":\"%s\","
             "\"command_topic\":\"%s\","
             "\"options\":[%s],"
             "\"icon\":\"mdi:palette\","
             "\"device\":{%s}"
             "}",
             s_hostname, st, cmd, theme_opts, dev);
    publish(topic, payload, 1);
    vTaskDelay(pdMS_TO_TICKS(1));

    /* ── Mode rotation switch ── */
    make_topic(st, sizeof(st), "rotation/state");
    make_topic(cmd, sizeof(cmd), "rotation/set");
    snprintf(topic, sizeof(topic),
             "homeassistant/switch/%s_rotation/config", s_hostname);
    snprintf(payload, sizeof(payload),
             "{"
             "\"name\":\"Nextube Mode Rotation\","
             "\"unique_id\":\"%s_rotation\","
             "\"state_topic\":\"%s\","
             "\"command_topic\":\"%s\","
             "\"payload_on\":\"ON\","
             "\"payload_off\":\"OFF\","
             "\"icon\":\"mdi:autorenew\","
             "\"device\":{%s}"
             "}",
             s_hostname, st, cmd, dev);
    publish(topic, payload, 1);
    vTaskDelay(pdMS_TO_TICKS(1));

    /* ── Firmware version sensor (diagnostic) ── */
    make_topic(st, sizeof(st), "firmware/state");
    snprintf(topic, sizeof(topic),
             "homeassistant/sensor/%s_fw/config", s_hostname);
    snprintf(payload, sizeof(payload),
             "{"
             "\"name\":\"Nextube Firmware\","
             "\"unique_id\":\"%s_fw\","
             "\"state_topic\":\"%s\","
             "\"entity_category\":\"diagnostic\","
             "\"icon\":\"mdi:chip\","
             "\"device\":{%s}"
             "}",
             s_hostname, st, dev);
    publish(topic, payload, 1);
    vTaskDelay(pdMS_TO_TICKS(1));

    /* ── Update available binary sensor ── */
    make_topic(st, sizeof(st), "update/state");
    snprintf(topic, sizeof(topic),
             "homeassistant/binary_sensor/%s_update/config", s_hostname);
    snprintf(payload, sizeof(payload),
             "{"
             "\"name\":\"Nextube Update Available\","
             "\"unique_id\":\"%s_update\","
             "\"state_topic\":\"%s\","
             "\"payload_on\":\"ON\","
             "\"payload_off\":\"OFF\","
             "\"device_class\":\"update\","
             "\"entity_category\":\"diagnostic\","
             "\"device\":{%s}"
             "}",
             s_hostname, st, dev);
    publish(topic, payload, 1);
    vTaskDelay(pdMS_TO_TICKS(1));

    /* ── Latest available version sensor (diagnostic) ── */
    make_topic(st, sizeof(st), "update/latest_version/state");
    snprintf(topic, sizeof(topic),
             "homeassistant/sensor/%s_update_ver/config", s_hostname);
    snprintf(payload, sizeof(payload),
             "{"
             "\"name\":\"Nextube Latest Version\","
             "\"unique_id\":\"%s_update_ver\","
             "\"state_topic\":\"%s\","
             "\"entity_category\":\"diagnostic\","
             "\"icon\":\"mdi:cloud-download\","
             "\"device\":{%s}"
             "}",
             s_hostname, st, dev);
    publish(topic, payload, 1);
    vTaskDelay(pdMS_TO_TICKS(1));

    ESP_LOGI(TAG, "HA auto-discovery payloads published");
}

/* ── State publishers ─────────────────────────────────────────────── */
/* Retained: mode/display/brightness/theme/rotation/ticker_speed/ticker_sound
 * are all "current value of a user setting" topics, not fast-changing
 * telemetry — they only change when the user actually picks something
 * different, same category as update/state and firmware/state below. Left
 * as retain=0 originally, which meant Home Assistant showed these as
 * "unknown" from a restart (or on first adding the entity) until the ESP32
 * happened to reconnect to MQTT or the user changed the value again — the
 * value WAS being published right after every connect (see
 * MQTT_EVENT_CONNECTED below), just never cached by the broker for a late
 * subscriber to pick up. Confirmed live: HA reported mode and theme as
 * unknown while the device's own state was correct the whole time. */
static void publish_mode(app_mode_t mode)
{
    char topic[TOPIC_MAXLEN];
    make_topic(topic, sizeof(topic), "mode/state");
    publish(topic, app_mode_name(mode), 1);
}

static void publish_display(bool on)
{
    char topic[TOPIC_MAXLEN];
    make_topic(topic, sizeof(topic), "display/state");
    publish(topic, on ? "ON" : "OFF", 1);
}

static void publish_brightness(uint8_t val)
{
    char topic[TOPIC_MAXLEN];
    char buf[8];
    make_topic(topic, sizeof(topic), "brightness/state");
    snprintf(buf, sizeof(buf), "%u", val);
    publish(topic, buf, 1);
}

static void publish_led_brightness(uint8_t val)
{
    char topic[TOPIC_MAXLEN];
    char buf[8];
    make_topic(topic, sizeof(topic), "led_brightness/state");
    snprintf(buf, sizeof(buf), "%u", val);
    publish(topic, buf, 1);
}

static void publish_led_mode(backlight_mode_t mode)
{
    char topic[TOPIC_MAXLEN];
    make_topic(topic, sizeof(topic), "led_mode/state");
    publish(topic, backlight_mode_name(mode), 1);
}

static void publish_theme(const char *theme)
{
    char topic[TOPIC_MAXLEN];
    make_topic(topic, sizeof(topic), "theme/state");
    publish(topic, theme, 1);
}

static void publish_rotation(bool enabled)
{
    char topic[TOPIC_MAXLEN];
    make_topic(topic, sizeof(topic), "rotation/state");
    publish(topic, enabled ? "ON" : "OFF", 1);
}

/* Retained — same reasoning as the block above: "an update is pending" is a
 * slow-changing status the user wants visible immediately on HA reconnect,
 * same treatment as firmware/state. */
static void publish_update_available(bool avail)
{
    char topic[TOPIC_MAXLEN];
    make_topic(topic, sizeof(topic), "update/state");
    publish(topic, avail ? "ON" : "OFF", 1);
}

static void publish_update_version(const char *ver)
{
    char topic[TOPIC_MAXLEN];
    make_topic(topic, sizeof(topic), "update/latest_version/state");
    publish(topic, ver, 1);
}

static void publish_ticker_speed(int px)
{
    char topic[TOPIC_MAXLEN];
    char buf[8];
    make_topic(topic, sizeof(topic), "ticker_speed/state");
    snprintf(buf, sizeof(buf), "%d", px);
    publish(topic, buf, 1);
}

static void publish_ticker_sound(bool enabled)
{
    char topic[TOPIC_MAXLEN];
    make_topic(topic, sizeof(topic), "ticker_sound/state");
    publish(topic, enabled ? "ON" : "OFF", 1);
}

/* Publishes the ticker's CURRENT text as a retained state — shared by
 * ha_mqtt_ticker_clear(), the ticker/set MQTT handler, and the
 * MQTT_EVENT_CONNECTED block below, so all three places that need to
 * publish the ticker's state go through one retain=1 call instead of each
 * hand-rolling its own. The two pre-existing call sites both used
 * retain=0 and neither ran on connect — so a device that booted (or
 * reconnected) without the ticker ever being actively set left HA with no
 * cached state at all for that entity: same underlying bug as mode/theme
 * reporting "Unknown", just manifesting as no state ever published rather
 * than a stale one. An empty string IS the correct "no ticker set" state —
 * HA's text entity shows that as blank, not "Unknown", once it's actually
 * been published at least once. */
static void publish_ticker_state(void)
{
    if (!s_ticker_mutex) return;
    char snapshot[TICKER_MAX_LEN + 1];
    xSemaphoreTake(s_ticker_mutex, portMAX_DELAY);
    strncpy(snapshot, s_ticker_text, sizeof(snapshot) - 1);
    snapshot[sizeof(snapshot) - 1] = '\0';
    xSemaphoreGive(s_ticker_mutex);
    publish(s_topic_ticker_state, snapshot, 1);
}

/* ── NTP sync-stats → HA sensors ─────────────────────────────────────
 * The listener runs in the SNTP callback context — which is lwIP's tcpip
 * thread (tiT).  It MUST NOT take any lock or call esp_mqtt_client_publish:
 * the publish acquires the MQTT client mutex, and if the MQTT task holds it
 * while blocked in a socket call that needs tiT to make progress, the two
 * deadlock and ALL networking freezes silently (observed: web UI, weather
 * and MQTT all dead from the first steady-state sync, no errors, while
 * non-network tasks kept running).  So the listener only stashes the values;
 * the MQTT task's 60 s loop publishes them from a safe context. */
static volatile int32_t s_ntp_pend_drift = 0;
static volatile float   s_ntp_pend_pcf   = -1.0f;
static volatile bool    s_ntp_pend       = false;

static void on_ntp_sync_stats(int32_t xtal_drift_ms, float pcf_max_err_ms,
                              int discipline_mode)
{
    (void)discipline_mode;
    s_ntp_pend_drift = xtal_drift_ms;
    s_ntp_pend_pcf   = pcf_max_err_ms;
    s_ntp_pend       = true;        /* written last — flag publishes the pair */
}

/* Called from the MQTT task's publish loop.  Retained messages so HA shows
 * the last sync even after a broker restart. */
static void publish_ntp_stats(void)
{
    char topic[TOPIC_MAXLEN];
    char val[16];

    make_topic(topic, sizeof(topic), "ntp/xtal_drift/state");
    snprintf(val, sizeof(val), "%d", (int)s_ntp_pend_drift);
    esp_mqtt_client_publish(s_client, topic, val, 0, 0, /*retain=*/1);

    float pcf = s_ntp_pend_pcf;
    if (pcf >= 0.0f) {
        make_topic(topic, sizeof(topic), "ntp/rtc_err/state");
        snprintf(val, sizeof(val), "%.1f", (double)pcf);
        esp_mqtt_client_publish(s_client, topic, val, 0, 0, /*retain=*/1);
    }
}

/* ── Optional health sensors: WiFi RSSI / free heap / uptime ─────────
 * One JSON payload on health/state, split into HA sensors by
 * value_template in the discovery configs.  Published from the 60 s
 * loop when cfg->mqtt_pub_health is set. */
static void publish_health(void)
{
    wifi_ap_record_t ap;
    int rssi = (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) ? ap.rssi : 0;

    char topic[TOPIC_MAXLEN];
    char payload[96];
    make_topic(topic, sizeof(topic), "health/state");
    snprintf(payload, sizeof(payload),
             "{\"rssi\":%d,\"heap\":%u,\"uptime_min\":%llu}",
             rssi,
             (unsigned)esp_get_free_heap_size(),
             (unsigned long long)(esp_timer_get_time() / 60000000LL));
    publish(topic, payload, 0);
}

/* ── Optional button events: touch presses as HA device triggers ─────
 * Called from the touch handler (main.c).  Safe before MQTT is up and
 * when the group is disabled — both no-op. */
void ha_mqtt_publish_button(const char *btn)
{
    if (!s_connected || !s_client || !btn) return;
    config_lock();
    bool en = config_get()->mqtt_pub_buttons;
    config_unlock();
    if (!en) return;

    char topic[TOPIC_MAXLEN];
    make_topic(topic, sizeof(topic), "button/state");
    esp_mqtt_client_publish(s_client, topic, btn, 0, 0, 0);
}

static void publish_sensors(void)
{
    char topic[TOPIC_MAXLEN];
    char payload[64];

    /* Outdoor air quality — independent of the SHT30, so publish before the
     * sensor-validity gate below.  weather_get_aqi() returns -1 until the first
     * successful fetch. */
    int aqi = weather_get_aqi(NULL);
    if (aqi >= 0) {
        make_topic(topic, sizeof(topic), "sensor/aqi/state");
        snprintf(payload, sizeof(payload), "{\"aqi\":%d}", aqi);
        publish(topic, payload, 0);
    }

    /* Next-24-hour rain / snow outlook: type "rain" / "snow" / "none", minutes until it starts (-1 = none), heaviest hour in mm. */
    {
        weather_outlook_t ol;
        if (weather_get_outlook(&ol)) {
            char op[128];
            make_topic(topic, sizeof(topic), "sensor/precip/state");
            unsigned mm10 = (ol.event && ol.peak_mm > 0.0f) ? (unsigned)(ol.peak_mm * 10.0f + 0.5f) : 0u;
            mm10 %= 1000u;
            const int minutes = ol.event ? (ol.start_min % 10000) : -1;
            snprintf(op, sizeof(op), "{\"type\":\"%s\",\"minutes\":%d,\"mm\":%u.%u,\"chance\":%u}",
                     ol.event ? (ol.snow_event ? "snow" : "rain") : "none", minutes, mm10 / 10u, mm10 % 10u,
                     ol.event ? ((unsigned)ol.chance_pct % 1000u) : 0u);
            publish(topic, op, 0);
        }
    }

    sht30_reading_t s;
    if (!sht30_get(&s)) return;

    make_topic(topic, sizeof(topic), "sensor/temperature/state");
    snprintf(payload, sizeof(payload), "{\"temperature\":%.1f}", (double)s.temp_c);
    publish(topic, payload, 0);

    make_topic(topic, sizeof(topic), "sensor/humidity/state");
    snprintf(payload, sizeof(payload), "{\"humidity\":%.1f}", (double)s.humidity);
    publish(topic, payload, 0);
}

/* ── Ticker discovery ─────────────────────────────────────────────── */
/* Same reasoning as publish_discovery() above for the vTaskDelay(1) after
 * every publish() call here — this is the same discovery burst, just
 * split into its own function; see that doc comment. */
static void publish_ticker_discovery(void)
{
    char topic[TOPIC_MAXLEN];
    char payload[768];
    char dev[192];
    snprintf(dev, sizeof(dev),
             "\"identifiers\":[\"%s\"],\"name\":\"Nextube\","
             "\"model\":\"Nextube-Remaster\","
             "\"manufacturer\":\"MrToast99\","
             "\"sw_version\":\"%s\"",
             s_hostname, FW_VERSION_STR);

    snprintf(topic, sizeof(topic),
             "homeassistant/text/%s_ticker/config", s_hostname);
    snprintf(payload, sizeof(payload),
             "{"
             "\"name\":\"Nextube Ticker\","
             "\"unique_id\":\"%s_ticker\","
             "\"state_topic\":\"%s\","
             "\"command_topic\":\"%s\","
             "\"max\":255,"
             "\"icon\":\"mdi:message-text\","
             "\"device\":{%s}"
             "}",
             s_hostname, s_topic_ticker_state, s_topic_ticker_set, dev);
    publish(topic, payload, 1);
    vTaskDelay(pdMS_TO_TICKS(1));

    /* ── Ticker speed number (px per 200 ms tick; higher = faster) ── */
    char ts_state[TOPIC_MAXLEN], ts_cmd[TOPIC_MAXLEN];
    make_topic(ts_state, sizeof(ts_state), "ticker_speed/state");
    make_topic(ts_cmd,   sizeof(ts_cmd),   "ticker_speed/set");
    snprintf(topic, sizeof(topic),
             "homeassistant/number/%s_ticker_speed/config", s_hostname);
    snprintf(payload, sizeof(payload),
             "{"
             "\"name\":\"Nextube Ticker Speed\","
             "\"unique_id\":\"%s_ticker_speed\","
             "\"state_topic\":\"%s\","
             "\"command_topic\":\"%s\","
             "\"min\":1,\"max\":20,\"step\":1,"
             "\"mode\":\"slider\","
             "\"icon\":\"mdi:speedometer\","
             "\"device\":{%s}"
             "}",
             s_hostname, ts_state, ts_cmd, dev);
    publish(topic, payload, 1);
    vTaskDelay(pdMS_TO_TICKS(1));

    /* ── Ticker sound switch (chime when ticker text arrives) ──
     * Plays cfg->ticker_file through the speaker on every non-empty
     * ticker/set.  Requires audio output to be enabled in device settings —
     * audio_play_file() is a no-op otherwise. */
    char sn_state[TOPIC_MAXLEN], sn_cmd[TOPIC_MAXLEN];
    make_topic(sn_state, sizeof(sn_state), "ticker_sound/state");
    make_topic(sn_cmd,   sizeof(sn_cmd),   "ticker_sound/set");
    snprintf(topic, sizeof(topic),
             "homeassistant/switch/%s_ticker_sound/config", s_hostname);
    snprintf(payload, sizeof(payload),
             "{"
             "\"name\":\"Nextube Ticker Sound\","
             "\"unique_id\":\"%s_ticker_sound\","
             "\"state_topic\":\"%s\","
             "\"command_topic\":\"%s\","
             "\"icon\":\"mdi:bell-ring\","
             "\"device\":{%s}"
             "}",
             s_hostname, sn_state, sn_cmd, dev);
    publish(topic, payload, 1);
    vTaskDelay(pdMS_TO_TICKS(1));

    /* ── NTP timekeeping sensors (clock-discipline telemetry) ──
     * Published after every steady-state NTP sync (see on_ntp_sync_stats).
     * state_class "measurement" makes HA record long-term statistics, so
     * crystal drift and RTC hold accuracy become graphable history. */
    char nx_state[TOPIC_MAXLEN], nr_state[TOPIC_MAXLEN];
    make_topic(nx_state, sizeof(nx_state), "ntp/xtal_drift/state");
    make_topic(nr_state, sizeof(nr_state), "ntp/rtc_err/state");

    snprintf(topic, sizeof(topic),
             "homeassistant/sensor/%s_xtal_drift/config", s_hostname);
    snprintf(payload, sizeof(payload),
             "{"
             "\"name\":\"Nextube XTAL Drift\","
             "\"unique_id\":\"%s_xtal_drift\","
             "\"state_topic\":\"%s\","
             "\"unit_of_measurement\":\"ms\","
             "\"state_class\":\"measurement\","
             "\"icon\":\"mdi:sine-wave\","
             "\"device\":{%s}"
             "}",
             s_hostname, nx_state, dev);
    publish(topic, payload, 1);
    vTaskDelay(pdMS_TO_TICKS(1));

    snprintf(topic, sizeof(topic),
             "homeassistant/sensor/%s_rtc_err/config", s_hostname);
    snprintf(payload, sizeof(payload),
             "{"
             "\"name\":\"Nextube RTC Max Error\","
             "\"unique_id\":\"%s_rtc_err\","
             "\"state_topic\":\"%s\","
             "\"unit_of_measurement\":\"ms\","
             "\"state_class\":\"measurement\","
             "\"icon\":\"mdi:clock-check-outline\","
             "\"device\":{%s}"
             "}",
             s_hostname, nr_state, dev);
    publish(topic, payload, 1);
    vTaskDelay(pdMS_TO_TICKS(1));

    /* ── Optional groups (web-UI checkboxes) ──
     * Discovery for these is published only when their group is enabled at
     * (re)connect time; enabling a checkbox takes effect for HA entities on
     * the next broker reconnect or reboot. */
    config_lock();
    bool pub_health  = config_get()->mqtt_pub_health;
    bool pub_buttons = config_get()->mqtt_pub_buttons;
    config_unlock();

    if (pub_health) {
        char h_state[TOPIC_MAXLEN];
        make_topic(h_state, sizeof(h_state), "health/state");
        static const struct { const char *id, *name, *tmpl, *unit, *icon, *devclass; } k_h[] = {
            { "rssi",   "Nextube WiFi RSSI", "{{ value_json.rssi }}",
              "dBm", "mdi:wifi",        ",\"device_class\":\"signal_strength\"" },
            { "heap",   "Nextube Free Heap", "{{ value_json.heap }}",
              "B",   "mdi:memory",      "" },
            { "uptime", "Nextube Uptime",    "{{ value_json.uptime_min }}",
              "min", "mdi:timer-outline", "" },
        };
        for (size_t i = 0; i < sizeof(k_h)/sizeof(k_h[0]); i++) {
            snprintf(topic, sizeof(topic),
                     "homeassistant/sensor/%s_%s/config", s_hostname, k_h[i].id);
            snprintf(payload, sizeof(payload),
                     "{"
                     "\"name\":\"%s\","
                     "\"unique_id\":\"%s_%s\","
                     "\"state_topic\":\"%s\","
                     "\"value_template\":\"%s\","
                     "\"unit_of_measurement\":\"%s\","
                     "\"state_class\":\"measurement\","
                     "\"icon\":\"%s\""
                     "%s,"
                     "\"device\":{%s}"
                     "}",
                     k_h[i].name, s_hostname, k_h[i].id, h_state, k_h[i].tmpl,
                     k_h[i].unit, k_h[i].icon, k_h[i].devclass, dev);
            publish(topic, payload, 1);
            vTaskDelay(pdMS_TO_TICKS(1));
        }
    }

    if (pub_buttons) {
        char b_state[TOPIC_MAXLEN];
        make_topic(b_state, sizeof(b_state), "button/state");
        static const char *const k_btns[] = { "left", "middle", "right" };
        for (size_t i = 0; i < 3; i++) {
            snprintf(topic, sizeof(topic),
                     "homeassistant/device_automation/%s_btn_%s/config",
                     s_hostname, k_btns[i]);
            snprintf(payload, sizeof(payload),
                     "{"
                     "\"automation_type\":\"trigger\","
                     "\"type\":\"button_short_press\","
                     "\"subtype\":\"%s\","
                     "\"topic\":\"%s\","
                     "\"payload\":\"%s\","
                     "\"device\":{%s}"
                     "}",
                     k_btns[i], b_state, k_btns[i], dev);
            publish(topic, payload, 1);
            vTaskDelay(pdMS_TO_TICKS(1));
        }
    }
}

/* ── Ticker public API ────────────────────────────────────────────── */
bool ha_mqtt_ticker_active(char *out, size_t len)
{
    if (!s_ticker_mutex) return false;
    xSemaphoreTake(s_ticker_mutex, portMAX_DELAY);
    bool active = (s_ticker_text[0] != '\0');
    if (active && out && len > 0) {
        size_t n = strlen(s_ticker_text);
        if (n >= len) n = len - 1;
        memcpy(out, s_ticker_text, n);
        out[n] = '\0';
    }
    xSemaphoreGive(s_ticker_mutex);
    return active;
}

void ha_mqtt_ticker_clear(void)
{
    if (!s_ticker_mutex) return;
    xSemaphoreTake(s_ticker_mutex, portMAX_DELAY);
    s_ticker_text[0] = '\0';
    xSemaphoreGive(s_ticker_mutex);
    publish_ticker_state();   /* reflects the now-cleared (empty) ticker, retained */
    ESP_LOGI(TAG, "Ticker cleared");
}

/* ── MQTT event handler ────────────────────────────────────────────── */
static void mqtt_event_handler(void *handler_args, esp_event_base_t base,
                               int32_t event_id, void *event_data)
{
    esp_mqtt_event_handle_t event = (esp_mqtt_event_handle_t)event_data;

    switch ((esp_mqtt_event_id_t)event_id) {

    case MQTT_EVENT_CONNECTED:
        heap_watch("mqtt connected");
        ESP_LOGI(TAG, "Connected to mqtt://%s:%u", s_broker, s_port);
        s_connected = true;

        /* Publish HA discovery payloads (only if SHT30 is present for sensors) */
        if (s_discovery) {
            publish_discovery(sht30_is_present());
        }

        /* Subscribe to command topics — same connect-time-burst reasoning
         * as publish_discovery()'s doc comment. This block sat right after
         * it, completely unyielded, and turned out to be the real cost once
         * that first fix was measured on hardware. */
        {
            char topic[TOPIC_MAXLEN];
            make_topic(topic, sizeof(topic), "mode/set");
            esp_mqtt_client_subscribe(s_client, topic, 1);
            vTaskDelay(pdMS_TO_TICKS(1));
            make_topic(topic, sizeof(topic), "display/set");
            esp_mqtt_client_subscribe(s_client, topic, 1);
            vTaskDelay(pdMS_TO_TICKS(1));
            make_topic(topic, sizeof(topic), "brightness/set");
            esp_mqtt_client_subscribe(s_client, topic, 1);
            vTaskDelay(pdMS_TO_TICKS(1));
            make_topic(topic, sizeof(topic), "led_brightness/set");
            esp_mqtt_client_subscribe(s_client, topic, 1);
            vTaskDelay(pdMS_TO_TICKS(1));
            make_topic(topic, sizeof(topic), "led_mode/set");
            esp_mqtt_client_subscribe(s_client, topic, 1);
            vTaskDelay(pdMS_TO_TICKS(1));
            make_topic(topic, sizeof(topic), "theme/set");
            esp_mqtt_client_subscribe(s_client, topic, 1);
            vTaskDelay(pdMS_TO_TICKS(1));
            make_topic(topic, sizeof(topic), "rotation/set");
            esp_mqtt_client_subscribe(s_client, topic, 1);
            vTaskDelay(pdMS_TO_TICKS(1));
            make_topic(topic, sizeof(topic), "ticker_speed/set");
            esp_mqtt_client_subscribe(s_client, topic, 1);
            vTaskDelay(pdMS_TO_TICKS(1));
            make_topic(topic, sizeof(topic), "ticker_sound/set");
            esp_mqtt_client_subscribe(s_client, topic, 1);
            vTaskDelay(pdMS_TO_TICKS(1));
            make_topic(topic, sizeof(topic), "energy/set");
            esp_mqtt_client_subscribe(s_client, topic, 1);
            vTaskDelay(pdMS_TO_TICKS(1));
            make_topic(topic, sizeof(topic), "weather/set");
            esp_mqtt_client_subscribe(s_client, topic, 1);
            vTaskDelay(pdMS_TO_TICKS(1));
            esp_mqtt_client_subscribe(s_client, s_topic_ticker_set, 1);
            vTaskDelay(pdMS_TO_TICKS(1));
        }
        /* Diagnostic, kept for future boot logs — confirmed this block and
         * the current-state-publish block below (~24ms and ~68ms) are fast;
         * the earlier connect-burst fix only ever timed
         * Connected-to-discovery-published, not these two. See CHANGELOG. */
        ESP_LOGI(TAG, "subscribed to 10 command topics");

        /* HA auto-discovery: ticker entity — added after both SHT30 branches */
        if (s_discovery) {
            publish_ticker_discovery();
        }

        /* Publish current state immediately after (re-)connect. Same
         * connect-time-burst reasoning as the discovery/subscribe blocks
         * above — a vTaskDelay(1) follows each publish here too. */
        {
            config_lock();
            const nextube_config_t *cfg = config_get();
            app_mode_t  cur_mode     = cfg->current_mode;
            bool        cur_on       = cfg->backlight_on;
            uint8_t     cur_br       = effective_brightness(cfg);
            uint8_t     cur_led_br   = leds_effective_brightness(cfg);
            backlight_mode_t cur_led_mode = cfg->backlight_mode;
            bool        cur_rot      = cfg->rotation_enabled;
            bool        cur_tsnd     = cfg->ticker_sound;
            char        cur_theme[32];
            strncpy(cur_theme, cfg->theme, sizeof(cur_theme) - 1);
            cur_theme[sizeof(cur_theme) - 1] = '\0';
            config_unlock();

            publish_mode(cur_mode);
            vTaskDelay(pdMS_TO_TICKS(1));
            publish_display(cur_on);
            vTaskDelay(pdMS_TO_TICKS(1));
            publish_brightness(cur_br);
            vTaskDelay(pdMS_TO_TICKS(1));
            publish_led_brightness(cur_led_br);
            vTaskDelay(pdMS_TO_TICKS(1));
            publish_led_mode(cur_led_mode);
            vTaskDelay(pdMS_TO_TICKS(1));
            publish_theme(cur_theme);
            vTaskDelay(pdMS_TO_TICKS(1));
            publish_rotation(cur_rot);
            vTaskDelay(pdMS_TO_TICKS(1));
            publish_ticker_speed(display_get_ticker_speed());
            vTaskDelay(pdMS_TO_TICKS(1));
            publish_ticker_sound(cur_tsnd);
            vTaskDelay(pdMS_TO_TICKS(1));
            publish_ticker_state();   /* current text (or empty) — see its doc comment */
            vTaskDelay(pdMS_TO_TICKS(1));
            if (sht30_is_present()) {
                publish_sensors();
                vTaskDelay(pdMS_TO_TICKS(1));
            }

            /* Firmware version — retained so HA has it after broker restart */
            {
                char fw_topic[TOPIC_MAXLEN];
                make_topic(fw_topic, sizeof(fw_topic), "firmware/state");
                publish(fw_topic, FW_VERSION_STR, /*retain=*/1);
            }
        }
        /* Diagnostic only — see the comment above the subscribe block's own
         * marker log. */
        ESP_LOGI(TAG, "current state published");
        break;

    case MQTT_EVENT_DISCONNECTED:
        heap_watch("mqtt disconnected");
        ESP_LOGI(TAG, "Disconnected from broker — will reconnect automatically");
        s_connected = false;
        break;

    case MQTT_EVENT_DATA: {
        /* esp-mqtt splits a publish across multiple MQTT_EVENT_DATA callbacks
         * whenever the payload is larger than its internal buffer.  Only the
         * FIRST fragment of such a message carries event->topic —
         * continuation fragments have topic_len == 0.  Without tracking the
         * topic across fragments, every strcmp() below silently fails on a
         * continuation fragment and the message is dropped with no error.
         *
         * s_frag_topic persists the topic for the duration of one logical
         * message (current_data_offset == 0 through the fragment that
         * reaches total_data_len), then is cleared so any later event that
         * unexpectedly carries no topic doesn't silently reuse a stale one. */
        static char s_frag_topic[TOPIC_MAXLEN] = "";

        if (event->current_data_offset == 0 && event->topic_len > 0) {
            int save_len = event->topic_len < (int)(sizeof(s_frag_topic) - 1)
                         ? event->topic_len : (int)(sizeof(s_frag_topic) - 1);
            memcpy(s_frag_topic, event->topic, save_len);
            s_frag_topic[save_len] = '\0';
        }

        /* Build null-terminated copies of topic and payload */
        char t[TOPIC_MAXLEN];
        if (event->topic_len > 0) {
            int tlen = event->topic_len < (int)(sizeof(t) - 1)
                      ? event->topic_len : (int)(sizeof(t) - 1);
            memcpy(t, event->topic, tlen);
            t[tlen] = '\0';
        } else {
            /* Continuation fragment — use the topic saved from fragment 0. */
            strncpy(t, s_frag_topic, sizeof(t) - 1);
            t[sizeof(t) - 1] = '\0';
        }

        const bool msg_complete = (event->current_data_offset + event->data_len >= event->total_data_len);
        if (msg_complete) {
            s_frag_topic[0] = '\0';   /* message complete — don't leak topic to next message */
        }

        /* Data pushed by Home Assistant: the same JSON as POST /api/energy and /api/weather, possibly retained. These can be much larger than the
         * 128-byte command payloads below, so they are collected across fragments into a PSRAM buffer and handed to the shared parser. */
        {
            char et[TOPIC_MAXLEN], wt[TOPIC_MAXLEN];
            make_topic(et, sizeof(et), "energy/set");
            make_topic(wt, sizeof(wt), "weather/set");
            const int kind = !strcmp(t, et) ? 1 : (!strcmp(t, wt) ? 2 : 0);
            if (kind) {
                static uint8_t *s_in_buf = NULL;
                static size_t   s_in_len = 0;
                static bool     s_in_over = false;
                const size_t IN_MAX = 3072;
                if (event->current_data_offset == 0) { s_in_len = 0; s_in_over = false; }
                if (!s_in_buf) s_in_buf = (uint8_t *)heap_caps_malloc(IN_MAX + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                if (!s_in_buf) break;
                if (s_in_len + (size_t)event->data_len > IN_MAX) s_in_over = true;
                else { memcpy(s_in_buf + s_in_len, event->data, (size_t)event->data_len); s_in_len += (size_t)event->data_len; }
                if (msg_complete) {
                    if (s_in_over) {
                        ESP_LOGW(TAG, "%s/set message too large (%d B) - ignored", kind == 1 ? "energy" : "weather", (int)event->total_data_len);
                    } else {
                        s_in_buf[s_in_len] = '\0';
                        const bool ok = (kind == 1) ? energy_set_json((const char *)s_in_buf) : weather_set_json((const char *)s_in_buf);
                        ESP_LOGD(TAG, "%s/set: %s (%u B)", kind == 1 ? "energy" : "weather", ok ? "applied" : "rejected", (unsigned)s_in_len);
                    }
                    s_in_len = 0;
                }
                break;
            }
        }

        char p[128];
        int  plen = event->data_len < (int)(sizeof(p) - 1)
                  ? event->data_len : (int)(sizeof(p) - 1);
        memcpy(p, event->data, plen);
        p[plen] = '\0';

        ESP_LOGI(TAG, "Received: %s = %s", t, p);

        /* One buffer reused for every command-topic comparison below (same
         * stack reasoning as publish_discovery()'s st/cmd pair). */
        char cmd_topic[TOPIC_MAXLEN];

        /* ── mode/set ── */
        make_topic(cmd_topic, sizeof(cmd_topic), "mode/set");
        if (strcmp(t, cmd_topic) == 0) {
            for (int i = 0; i < APP_MODE_MAX; i++) {
                if (strcmp(p, app_mode_name((app_mode_t)i)) == 0) {
                    config_set_mode((app_mode_t)i);
                    ESP_LOGI(TAG, "Mode set to %s via MQTT", p);
                    break;
                }
            }
            break;
        }

        /* ── display/set ── */
        make_topic(cmd_topic, sizeof(cmd_topic), "display/set");
        if (strcmp(t, cmd_topic) == 0) {
            if (strcmp(p, "ON") == 0) {
                config_set_backlight(true);
                config_set_display_hold_off(false);   /* flag survives a power loss, see config_mgr.h */
                ESP_LOGI(TAG, "Display ON via MQTT");
            } else if (strcmp(p, "OFF") == 0) {
                config_set_backlight(false);
                config_set_display_hold_off(true);
                ESP_LOGI(TAG, "Display OFF via MQTT");
            }
            break;
        }

        /* ── brightness/set ── */
        make_topic(cmd_topic, sizeof(cmd_topic), "brightness/set");
        if (strcmp(t, cmd_topic) == 0) {
            int val = atoi(p);
            if (val < 0)   val = 0;
            if (val > 100) val = 100;
            /* Write the setting currently in effect (see effective_brightness()). */
            config_lock();
            bool night = night_mode_active(config_get());
            config_unlock();
            const char *key = night ? "night_brightness" : "lcd_brightness";
            char json[48];
            snprintf(json, sizeof(json), "{\"%s\":%d}", key, val);
            config_set_json(json, strlen(json));
            ESP_LOGI(TAG, "LCD %s set to %d via MQTT", key, val);
            break;
        }

        /* ── led_brightness/set ── */
        make_topic(cmd_topic, sizeof(cmd_topic), "led_brightness/set");
        if (strcmp(t, cmd_topic) == 0) {
            int val = atoi(p);
            if (val < 0)   val = 0;
            if (val > 100) val = 100;
            /* Same as brightness/set: night value during the night window. */
            config_lock();
            bool night = night_mode_active(config_get());
            config_unlock();
            const char *key = night ? "led_night_brightness" : "led_brightness";
            char json[48];
            snprintf(json, sizeof(json), "{\"%s\":%d}", key, val);
            config_set_json(json, strlen(json));
            ESP_LOGI(TAG, "LED %s set to %d via MQTT", key, val);
            break;
        }

        /* ── led_mode/set ── */
        make_topic(cmd_topic, sizeof(cmd_topic), "led_mode/set");
        if (strcmp(t, cmd_topic) == 0) {
            /* Only apply a name this device itself recognizes (same as
             * mode/set). The JSON is built from the matched canonical name,
             * not p — p is a char[128] the compiler can't bound, which trips
             * -Werror=format-truncation against json[]. */
            for (int m = 0; m <= BL_MODE_LAST; m++) {
                const char *name = backlight_mode_name((backlight_mode_t)m);
                if (strcmp(p, name) != 0) continue;
                if (m == BL_MODE_WLED && !wled_sync_is_running()) {
                    /* Not offered in discovery either — see publish_discovery().
                     * Republish the real mode so HA snaps back. */
                    ESP_LOGW(TAG, "LED mode WLED refused via MQTT: WLED Sync "
                                  "isn't running (enable it and reboot)");
                    config_lock();
                    backlight_mode_t cur = config_get()->backlight_mode;
                    config_unlock();
                    publish_led_mode(cur);
                    break;
                }
                char json[48];
                snprintf(json, sizeof(json), "{\"backlight_mode\":\"%s\"}", name);
                config_set_json(json, strlen(json));
                ESP_LOGI(TAG, "LED mode set to %s via MQTT", name);
                break;
            }
            break;
        }

        /* ── theme/set ── */
        make_topic(cmd_topic, sizeof(cmd_topic), "theme/set");
        if (strcmp(t, cmd_topic) == 0) {
            config_set_theme(p);
            publish_theme(p);
            ESP_LOGI(TAG, "Theme set to %s via MQTT", p);
            break;
        }

        /* ── rotation/set ── */
        make_topic(cmd_topic, sizeof(cmd_topic), "rotation/set");
        if (strcmp(t, cmd_topic) == 0) {
            bool enable = (strcmp(p, "ON") == 0);
            char json[48];
            snprintf(json, sizeof(json), "{\"rotation_enabled\":%s}",
                     enable ? "true" : "false");
            config_set_json(json, strlen(json));
            publish_rotation(enable);
            ESP_LOGI(TAG, "Mode rotation %s via MQTT", enable ? "ON" : "OFF");
            break;
        }

        /* ── ticker_speed/set ── */
        make_topic(cmd_topic, sizeof(cmd_topic), "ticker_speed/set");
        if (strcmp(t, cmd_topic) == 0) {
            display_set_ticker_speed(atoi(p));        /* clamps to 1–20 internally */
            publish_ticker_speed(display_get_ticker_speed());  /* echo clamped value */
            ESP_LOGI(TAG, "Ticker speed set to %d via MQTT", display_get_ticker_speed());
            break;
        }

        /* ── ticker_sound/set ── */
        make_topic(cmd_topic, sizeof(cmd_topic), "ticker_sound/set");
        if (strcmp(t, cmd_topic) == 0) {
            bool on = (strcmp(p, "ON") == 0);
            if (on || strcmp(p, "OFF") == 0) {
                const char *json = on ? "{\"ticker_sound\":true}"
                                      : "{\"ticker_sound\":false}";
                config_set_json(json, strlen(json));
                publish_ticker_sound(on);
                ESP_LOGI(TAG, "Ticker sound %s via MQTT", on ? "ON" : "OFF");
            }
            break;
        }

        /* ── ticker/set ── */
        if (strcmp(t, s_topic_ticker_set) == 0) {
            /* Use event->data directly — up to TICKER_MAX_LEN chars, bypassing
             * the 128-byte p[] buffer used for other (shorter) payloads. */
            int ticker_n = event->data_len < TICKER_MAX_LEN
                         ? event->data_len : TICKER_MAX_LEN;
            if (ticker_n == 0) {
                ha_mqtt_ticker_clear();   /* empty payload = cancel ticker */
                ESP_LOGI(TAG, "Ticker cancelled via MQTT");
            } else {
                xSemaphoreTake(s_ticker_mutex, portMAX_DELAY);
                memcpy(s_ticker_text, event->data, ticker_n);
                s_ticker_text[ticker_n] = '\0';
                xSemaphoreGive(s_ticker_mutex);
                publish_ticker_state();   /* retained — see its own doc comment */
                ESP_LOGI(TAG, "Ticker set: \"%.*s\"", ticker_n, event->data);

                /* Optional notification chime.  audio_play_file() returns
                 * immediately (playback runs in its own task) and is a no-op
                 * when audio output is disabled in settings. */
                bool snd_en;
                char snd_file[64];
                config_lock();
                snd_en = config_get()->ticker_sound;
                strncpy(snd_file, config_get()->ticker_file, sizeof(snd_file) - 1);
                snd_file[sizeof(snd_file) - 1] = '\0';
                config_unlock();
                if (snd_en && snd_file[0] != '\0')
                    audio_play_file(snd_file);
            }
            break;
        }

        break;
    }

    case MQTT_EVENT_ERROR:
        ESP_LOGW(TAG, "MQTT error");
        break;

    default:
        break;
    }
}

/* ── Main task ─────────────────────────────────────────────────────── */
static void ha_mqtt_task(void *arg)
{
    /* Deliberately does NOT wait for WiFi to connect before creating
     * esp-mqtt's client (and its internal ~10 KB task) below — gets its
     * stack carved out in app_main()'s early xTaskCreate batch, same as
     * every other task, while internal heap is still relatively
     * unfragmented, rather than after WiFi/mDNS/TLS handshakes have already
     * churned it (see the task.stack_size comment below).
     *
     * esp_mqtt_client_start()'s return value only reflects whether the task
     * itself was created, not whether the broker is reachable — if WiFi
     * isn't up yet, the transport connect fails asynchronously and is
     * handled by the same "will reconnect automatically" path as any later
     * disconnect. */

    /* Gate MQTT client allocation until no HTTPS connection is in progress.
     *
     * Weather and social-counter tasks call tls_sem_take() before every
     * mbedTLS handshake and tls_sem_give() after cleanup.  The esp_mqtt
     * client_init() + start() calls allocate internal buffers from the heap;
     * doing this mid-handshake can fragment internal RAM enough that the
     * mbedTLS BigNum scratch allocations fail, causing RSA signature
     * verification to report "PK verify failed" instead of an explicit OOM.
     *
     * Taking + immediately releasing the semaphore here ensures we wait for
     * any in-flight TLS session to finish before we commit MQTT's heap
     * footprint.  Once init/start are done the client holds a plain TCP
     * socket (no TLS context), so subsequent weather fetches are unaffected. */
    tls_sem_take();
    tls_sem_give();

    /* Build broker URI */
    char uri[96];
    snprintf(uri, sizeof(uri), "mqtt://%s:%u", s_broker, (unsigned)s_port);
    ESP_LOGI(TAG, "Connecting to %s", uri);

    esp_mqtt_client_config_t mqtt_cfg = {
        .broker.address.uri = uri,
        .session.keepalive  = 30,
        .network.reconnect_timeout_ms = 5000,
        /* Default stack (6144) is too small once discovery payloads are
         * generated — publish_discovery() alone allocates ~2.0 KB of locals
         * (payload 1024 + theme_opts 440 + dev 192 + led_opts 96 + three
         * 96-byte topic buffers) on top of ~1-2 KB of MQTT library frames. 10240 gives
         * headroom for future additions — keep new entities reusing the
         * shared st/cmd topic pair there (and cmd_topic in the event
         * handler) rather than declaring their own, or this number creeps.
         *
         * DO NOT shrink this without measuring real peak usage under a run
         * with every feature active — a smaller value here previously
         * caused a silent stack overflow (heap corruption surfacing later
         * as unrelated mDNS/esp-tls/HTTP client allocation failures, not a
         * clean failure at the point of overflow).
         *
         * The separate, still-open *creation-time* failure ("Error create
         * mqtt task") is a fixed structural internal-RAM boundary, not a
         * "not enough total free RAM yet" problem — largest_internal reads
         * the same ~9216 B ceiling regardless of total free RAM or uptime,
         * so freeing bytes elsewhere or adding a startup delay won't help.
         * heap_caps_print_heap_info(MALLOC_CAP_INTERNAL) on the failure
         * path below dumps the actual region/block layout for diagnosing
         * what boxes in that gap — check that before guessing another
         * stack-size or timing fix. */
        .task.stack_size = 10240,
    };

    /* Set credentials only if username is provided */
    if (s_user[0] != '\0') {
        mqtt_cfg.credentials.username = s_user;
        mqtt_cfg.credentials.authentication.password = s_pass;
    }

    s_client = esp_mqtt_client_init(&mqtt_cfg);
    if (!s_client) {
        ESP_LOGE(TAG, "Failed to create MQTT client — task exiting");
        vTaskDelete(NULL);
        return;
    }

    esp_mqtt_client_register_event(s_client, ESP_EVENT_ANY_ID,
                                   mqtt_event_handler, NULL);

    esp_err_t start_err = ESP_FAIL;
    for (int attempt = 1; attempt <= 5; attempt++) {
        start_err = esp_mqtt_client_start(s_client);
        if (start_err == ESP_OK) break;
        /* largest_internal: the actual contiguous-block ceiling that decides
         * whether task.stack_size above will fit — not the total free
         * figure in the periodic heap log. MALLOC_CAP_8BIT matters:
         * MALLOC_CAP_INTERNAL alone also counts reclaimed IRAM, which isn't
         * byte-addressable and can't hold a task stack, so it would report
         * an unusably large but irrelevant number. */
        ESP_LOGE(TAG, "esp_mqtt_client_start failed (%s), attempt %d/5 (largest_internal=%u B)",
                 esp_err_to_name(start_err), attempt,
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        vTaskDelay(pdMS_TO_TICKS(5000));
    }
    if (start_err != ESP_OK) {
        ESP_LOGE(TAG, "MQTT client failed to start — MQTT disabled for this boot");
        /* All 5 retries exhausted — see the stack_size comment above for the
         * 9216 B investigation this is part of. Dump the actual region/block
         * breakdown rather than guessing another stack-size or timing fix. */
        heap_caps_print_heap_info(MALLOC_CAP_INTERNAL);
    }

    /* ── Publish loop ──────────────────────────────────────────────────
     * State that Home Assistant should reflect promptly (mode/display/
     * brightness/theme/rotation/update-available) is checked every tick —
     * "Clock to MQTT interval" in the web UI's MQTT card, 1-60 s, default 30 —
     * instead of a fixed 60 s, which is what made mode changes (touch
     * button, Quick Action, auto-rotation) look "delayed" in HA by up to a
     * minute. Sensor readings and health/NTP telemetry don't need that
     * freshness and are the more expensive/spammy side of this loop, so they
     * still run on a real ~60 s period regardless of the chosen interval —
     * slow_tick counts ticks up to slow_every (recomputed each iteration
     * since the interval can change live from a settings save) rather than
     * that period being the loop's own sleep. */
    app_mode_t last_mode       = (app_mode_t)-1;
    bool       last_on         = true;
    uint8_t    last_brightness = 255;   /* sentinel — forces publish on first tick */
    uint8_t    last_led_brightness = 255; /* sentinel — forces publish on first tick */
    int        last_led_mode   = -1;    /* sentinel — forces publish on first tick */
    bool       last_rotation   = false;
    char       last_theme[32]  = {0};   /* empty = sentinel, forces publish on first tick */
    int        last_update_avail = -1;  /* impossible bool value — forces publish on first tick,
                                            same trick as last_mode above (0/1 are both real values) */
    char       last_update_ver[16] = {0};
    int        slow_tick = 0;   /* counts ticks up to slow_every for the sensor/health/NTP block */

    while (1) {
        config_lock();
        uint8_t interval_s = config_get()->mqtt_publish_interval_s;
        config_unlock();
        if (interval_s < 1) interval_s = 1;   /* defensive — config_mgr already clamps to 1-60 */

        vTaskDelay(pdMS_TO_TICKS((uint32_t)interval_s * 1000));

        if (!s_connected) continue;

        /* Read current state */
        config_lock();
        const nextube_config_t *cfg = config_get();
        app_mode_t  cur_mode   = cfg->current_mode;
        bool        cur_on     = cfg->backlight_on;
        uint8_t     cur_br     = effective_brightness(cfg);
        uint8_t     cur_led_br = leds_effective_brightness(cfg);
        backlight_mode_t cur_led_mode = cfg->backlight_mode;
        bool        cur_rot    = cfg->rotation_enabled;
        char        cur_theme[32];
        strncpy(cur_theme, cfg->theme, sizeof(cur_theme) - 1);
        cur_theme[sizeof(cur_theme) - 1] = '\0';
        config_unlock();

        /* Ceiling-divide so the slow block still lands on ~60 s regardless
         * of interval_s (e.g. interval_s=10 → every 6th tick; interval_s=60
         * → every tick, matching this block's original fixed-60s cadence). */
        int slow_every = (60 + interval_s - 1) / interval_s;
        if (++slow_tick >= slow_every) {
            slow_tick = 0;

            /* Sensor readings */
            if (sht30_is_present()) {
                publish_sensors();
            }

            /* Optional health telemetry (RSSI / heap / uptime) + deferred NTP
             * sync stats (stashed by the SNTP-context listener — see
             * on_ntp_sync_stats for why it cannot publish directly). */
            config_lock();
            bool pub_health = config_get()->mqtt_pub_health;
            bool pub_ntp    = config_get()->mqtt_pub_ntp;
            config_unlock();
            if (pub_health) publish_health();
            if (s_ntp_pend) {
                if (pub_ntp) publish_ntp_stats();
                s_ntp_pend = false;
            }
        }

        /* Mode — publish when changed */
        if (cur_mode != last_mode) {
            publish_mode(cur_mode);
            last_mode = cur_mode;
        }

        /* Display state — publish when changed */
        if (cur_on != last_on) {
            publish_display(cur_on);
            last_on = cur_on;
        }

        /* Brightness — publish when changed */
        if (cur_br != last_brightness) {
            publish_brightness(cur_br);
            last_brightness = cur_br;
        }

        /* LED brightness — publish when changed */
        if (cur_led_br != last_led_brightness) {
            publish_led_brightness(cur_led_br);
            last_led_brightness = cur_led_br;
        }

        /* LED mode — publish when changed */
        if ((int)cur_led_mode != last_led_mode) {
            publish_led_mode(cur_led_mode);
            last_led_mode = (int)cur_led_mode;
        }

        /* Theme — publish when changed */
        if (strcmp(cur_theme, last_theme) != 0) {
            publish_theme(cur_theme);
            strncpy(last_theme, cur_theme, sizeof(last_theme) - 1);
        }

        /* Rotation — publish when changed */
        if (cur_rot != last_rotation) {
            publish_rotation(cur_rot);
            last_rotation = cur_rot;
        }

        /* Update available — publish when changed (fed by update_check task) */
        char cur_update_ver[16] = {0};
        bool cur_update_avail = update_check_get_status(cur_update_ver, sizeof(cur_update_ver));
        if (cur_update_avail != last_update_avail) {
            publish_update_available(cur_update_avail);
            last_update_avail = cur_update_avail;
        }
        /* Publish whenever we have a known latest tag at all — not gated on
         * cur_update_avail, so the diagnostic sensor reads a real value even
         * when already up to date (or ahead of the latest release), instead
         * of staying "unknown" until an update happens to be pending. */
        if (cur_update_ver[0] && strcmp(cur_update_ver, last_update_ver) != 0) {
            publish_update_version(cur_update_ver);
            strncpy(last_update_ver, cur_update_ver, sizeof(last_update_ver) - 1);
        }
    }
}

/* ── Public entry point ────────────────────────────────────────────── */
void ha_mqtt_start(void)
{
    /* No teardown path exists for s_client/the task below — calling this
     * twice would spawn a second ha_mqtt_task racing the first over the
     * shared s_client/s_connected globals. */
    static bool s_started = false;
    if (s_started) {
        ESP_LOGW(TAG, "ha_mqtt_start() called again — ignoring (already running)");
        return;
    }
    s_started = true;

    /* Snapshot the config fields we need at task creation time.
     * The task references these static copies for the rest of its lifetime. */
    config_lock();
    const nextube_config_t *cfg = config_get();
    strncpy(s_hostname, cfg->hostname,    sizeof(s_hostname) - 1);
    strncpy(s_broker,   cfg->mqtt_broker, sizeof(s_broker)   - 1);
    s_port      = cfg->mqtt_port;
    strncpy(s_user, cfg->mqtt_user,     sizeof(s_user) - 1);
    strncpy(s_pass, cfg->mqtt_password, sizeof(s_pass) - 1);
    s_discovery = cfg->mqtt_ha_discovery;
    config_unlock();

    /* Hostname flows unescaped into JSON discovery payloads (see
     * publish_discovery) — keep it to a safe charset. */
    sanitize_mqtt_token(s_hostname);

    /* Precompute ticker topic strings (hostname is now set above) */
    make_topic(s_topic_ticker_set,   sizeof(s_topic_ticker_set),   "ticker/set");
    make_topic(s_topic_ticker_state, sizeof(s_topic_ticker_state), "ticker/state");

    /* Create ticker mutex — must be done before the MQTT task starts so any
     * early ha_mqtt_ticker_* calls from other tasks are safe. */
    if (!s_ticker_mutex) s_ticker_mutex = xSemaphoreCreateMutex();

    /* Publish clock-discipline telemetry to HA after each NTP sync.  The
     * handler no-ops until the broker connection is up. */
    ntp_register_sync_listener(on_ntp_sync_stats);

    /* WiFi-outage detection (see ha_mqtt_wifi_event_handler()'s doc comment
     * near ha_mqtt_pause()/_resume() below) — registered here, before the
     * client task even exists, so a disconnect that happens before the first
     * successful connect is still tracked correctly (both handler calls
     * no-op safely against a NULL s_client either way — see ha_mqtt_pause()). */
    esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED,
                               ha_mqtt_wifi_event_handler, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                               ha_mqtt_wifi_event_handler, NULL);

    if (xTaskCreatePinnedToCore(ha_mqtt_task, "ha_mqtt",
                               4096, NULL, 3, NULL, 0) != pdPASS)
        ESP_LOGE(TAG, "ha_mqtt_task creation failed");
    else
        ESP_LOGI(TAG, "MQTT task started (broker: %s:%u)", s_broker, (unsigned)s_port);
}

/* Pause/resume the underlying esp-mqtt client — for callers that need MQTT
 * fully quiet, not just our own wrapper task. Suspending "ha_mqtt" only
 * freezes this task's 60s publish loop and connect-retry logic; esp-mqtt
 * owns a separate internal task for TCP/reconnect/keepalive once
 * esp_mqtt_client_start() succeeds, which keeps running regardless.
 * esp_mqtt_client_stop()/_start() operate on the client itself, reaching
 * that internal task too.
 *
 * Two independent callers can want this paused at once: web_server.c's
 * OTA/webUI/stock-repair paths, and ha_mqtt_wifi_event_handler() below
 * (stops esp-mqtt's own reconnect loop from retrying through a WiFi/DNS
 * outage). Tracked as a refcount so the two compose safely if they overlap
 * — e.g. WiFi flapping back mid-OTA must not resume MQTT into that
 * flash-write window just because the WiFi side thinks it's clear. */
static volatile int s_pause_refcount = 0;

/* esp_mqtt_client_stop() blocks until the client's internal task exits —
 * normally instant, but if that task is wedged in a blocking connect()
 * (e.g. broker hostname not resolving mid-reconnect-storm), it can hang
 * indefinitely. ha_mqtt_pause() runs inside several web_server.c HTTP
 * handlers (OTA, hotpatch, stock repair, factory reset) via
 * ota_suspend_tasks() — an unbounded hang there pins one of
 * WEB_SERVER_MAX_SOCKETS sockets forever (observed in the field as httpd
 * socket count climbing and never recovering during a stuck reconnect).
 *
 * Bound it: run stop() on a helper task, give up after
 * MQTT_STOP_TIMEOUT_MS. s_connected/s_pause_refcount are already updated
 * by the caller, so the rest of the firmware treats MQTT as paused either
 * way. Worst case on timeout: the helper task/semaphore are abandoned
 * instead of the socket.
 *
 * The helper task must NEVER fall back to a direct in-line
 * esp_mqtt_client_stop() — that is the exact unbounded call this wrapper
 * exists to keep off the calling (httpd) thread. It matters most right
 * after boot, when internal RAM is at its most fragmented (WiFi/mDNS/TLS
 * churn) so xTaskCreate here is most likely to fail, AND the MQTT client
 * is most likely wedged in a first-connect to a broker that hasn't
 * resolved yet — precisely when an in-line stop() hangs. If the helper
 * can't be created, we skip the stop: esp-mqtt's own client task keeps
 * running through the flash window (extra TCP + heap traffic, not ideal),
 * which is a far better failure mode than hanging an OTA/hotpatch forever
 * and pinning an httpd socket. */
#define MQTT_STOP_TIMEOUT_MS 1500

/* Set while a background mqtt_stop_task is running esp_mqtt_client_stop().
 * ha_mqtt_resume() waits for this to clear before esp_mqtt_client_start() —
 * starting the client while a stop is still in flight corrupts esp-mqtt's
 * internal state. Cleared by the helper task itself when stop() returns. */
static volatile bool s_mqtt_stop_inflight = false;

static void mqtt_stop_task(void *arg)
{
    (void)arg;
    esp_mqtt_client_stop(s_client);
    s_mqtt_stop_inflight = false;
    ESP_LOGI(TAG, "esp_mqtt_client_stop() returned");
    vTaskDelete(NULL);
}

/* Runs esp_mqtt_client_stop() on a throwaway task and waits at most
 * MQTT_STOP_TIMEOUT_MS for it. Never calls esp_mqtt_client_stop() directly
 * on the caller's (httpd) thread — that unbounded call is the exact hang
 * this wrapper exists to avoid: a wedged first-connect (broker not yet
 * resolvable right after boot) blocks it indefinitely, pinning an httpd
 * socket and freezing an OTA / hotpatch. On any failure path we leave
 * esp-mqtt's client running through the flash window (extra TCP + heap
 * traffic, not ideal) rather than block. */
static void ha_mqtt_stop_bounded(void)
{
    if (s_mqtt_stop_inflight) return;   /* a previous stop is still finishing */

    ESP_LOGI(TAG, "stopping esp-mqtt client (bounded, %dms)", MQTT_STOP_TIMEOUT_MS);
    s_mqtt_stop_inflight = true;
    BaseType_t created = pdFAIL;
    for (int attempt = 0; attempt < 3 && created != pdPASS; attempt++) {
        if (attempt) vTaskDelay(pdMS_TO_TICKS(100));
        created = xTaskCreatePinnedToCore(mqtt_stop_task, "mqtt_stop", 3072, NULL, 3, NULL, 0);
    }
    if (created != pdPASS) {
        s_mqtt_stop_inflight = false;
        ESP_LOGW(TAG, "mqtt_stop_task creation failed (3x) — leaving esp-mqtt "
                      "client running rather than risk a blocking in-line stop()");
        return;
    }
    /* Poll the flag rather than a semaphore so the helper task can outlive
     * this function without a dangling handle if it overruns the timeout. */
    for (int i = 0; i < MQTT_STOP_TIMEOUT_MS / 50 && s_mqtt_stop_inflight; i++)
        vTaskDelay(pdMS_TO_TICKS(50));
    if (s_mqtt_stop_inflight)
        ESP_LOGW(TAG, "esp_mqtt_client_stop() still running after %dms — "
                      "continuing; ha_mqtt_resume() will wait for it", MQTT_STOP_TIMEOUT_MS);
}

void ha_mqtt_pause(void)
{
    if (!s_client) return;   /* never started, or esp_mqtt_client_init() failed */
    if (s_pause_refcount++ > 0) return;   /* another reason already has it paused */
    s_connected = false;
    ESP_LOGI(TAG, "MQTT paused");
    ha_mqtt_stop_bounded();
}

/* Resume a client previously paused with ha_mqtt_pause().  s_connected
 * flips back to true via the normal MQTT_EVENT_CONNECTED handler once the
 * reconnect actually completes — not set here, since esp_mqtt_client_start()
 * only kicks off the connection attempt asynchronously. No-op if the client
 * was never started (ha_mqtt_pause() would also have no-op'd in that case,
 * so there's nothing to resume). */
void ha_mqtt_resume(void)
{
    if (!s_client) return;
    if (s_pause_refcount == 0) return;          /* not paused, or already balanced */
    if (--s_pause_refcount > 0) return;         /* still paused by another reason */
    /* A background stop from ha_mqtt_stop_bounded() may still be running
     * (it overran its short bound). Starting now would race it inside
     * esp-mqtt and corrupt the client — wait it out (up to ~10s). */
    for (int i = 0; i < 200 && s_mqtt_stop_inflight; i++)
        vTaskDelay(pdMS_TO_TICKS(50));
    if (s_mqtt_stop_inflight)
        ESP_LOGW(TAG, "MQTT resume: prior stop still running after 10s — starting anyway");
    esp_err_t e = esp_mqtt_client_start(s_client);
    if (e != ESP_OK)
        ESP_LOGW(TAG, "MQTT resume: esp_mqtt_client_start failed (%s)", esp_err_to_name(e));
    else
        ESP_LOGI(TAG, "MQTT resumed");
}

/* ── WiFi-outage detection ─────────────────────────────────────────────
 * WIFI_EVENT_STA_DISCONNECTED can fire repeatedly during a single outage —
 * once per failed reconnect attempt wifi_manager makes — while
 * IP_EVENT_STA_GOT_IP fires exactly once per actual recovery.  So this is
 * tracked as a level (currently down or not), not a per-event counter: only
 * an actual up→down or down→up transition touches ha_mqtt_pause()/_resume()
 * above, keeping their refcount balanced 1:1 regardless of how many
 * DISCONNECTED events land in between. Without this, esp-mqtt's own
 * transport-connect retry (network.reconnect_timeout_ms, 5 s) would keep
 * trying — and MQTT_EVENT_ERROR/DISCONNECTED would keep logging — for the
 * entire length of any WiFi/DNS outage, not just the moment it started. */
static bool s_wifi_down = false;

static void ha_mqtt_wifi_event_handler(void *arg, esp_event_base_t base,
                                       int32_t event_id, void *event_data)
{
    if (base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        if (!s_wifi_down) {
            s_wifi_down = true;
            ESP_LOGI(TAG, "WiFi lost — pausing MQTT until it's back");
            ha_mqtt_pause();
        }
    } else if (base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        if (s_wifi_down) {
            s_wifi_down = false;
            ESP_LOGI(TAG, "WiFi back — resuming MQTT");
            ha_mqtt_resume();
        }
    }
}

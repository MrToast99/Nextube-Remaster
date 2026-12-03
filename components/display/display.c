#include "display.h"
#include "lodepng.h"
#include "board_pins.h"
#include "u8g2.h"
#include "font_render.h"
#include "esp_log.h"
#include "esp_timer.h"          /* esp_timer_get_time — AP PIN phase clock */
#include "esp_attr.h"           /* RTC_NOINIT_ATTR — scheduled burn-in day stamp */
#include "esp_heap_caps.h"      /* PSRAM_MALLOC / heap_caps_malloc */
#include "driver/spi_master.h"
#include "driver/ledc.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "weather.h"
#include "outlook_calc.h"      /* the outlook's pure logic (host-tested): outlook_fmt_hour / outlook_eta_text */
#include "sun_calc.h"           /* sun_calc_solar / sun_calc_moon_phase — shared with leds.c */
#include "leds.h"               /* leds_weather_flash() — WeatherLive lightning */
#include "sht30.h"              /* sht30_get() — indoor H/T for 24H_CX panel */
#include "wifi_manager.h"       /* AP PIN visibility (S1) */
#include "wled_sync.h"          /* Spectrum LCD bars can follow WLED primary */
#include "ha_mqtt.h"            /* ticker overlay (ha_mqtt_ticker_active / _clear) */
#include "jpeg_decoder.h"       /* espressif/esp_jpeg v1.x managed component */
#include "esp_random.h"         /* esp_fill_random — static-snow burn-in */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
#include <sys/stat.h>      /* stat - saved-theme folder check */
#include <time.h>

static const char *TAG = "display";
static const int cs_pins[LCD_COUNT] = {
    PIN_LCD1_CS, PIN_LCD2_CS, PIN_LCD3_CS,
    PIN_LCD4_CS, PIN_LCD5_CS, PIN_LCD6_CS
};
static spi_device_handle_t spi_dev;

/* Display task handle — stored so display_apply_init_profiles() can suspend
 * the task for the duration of a per-tube SWRESET + reinit sequence, giving
 * the init code exclusive ownership of the SPI bus and CS lines.
 * NULL until display_task_start() is called; checked before use. */
static TaskHandle_t s_display_task_handle = NULL;

/* Cooperative park handshake: display_task checks s_park_req at its loop
 * boundary (never mid-render, never mid-SPI-transaction), sets s_parked, and
 * suspends itself. Used by OTA (display_show_wait) and by
 * display_pause_for_spi()/display_unpause() for callers that need the LCD
 * bus (VCOM/profile/invert appliers) or just need display_task to sit still
 * — notably around a raw SPI flash op (esp_flash_read/write/erase), which
 * forces ESP32's cache-disable path to park the OTHER core with its
 * interrupts masked. If that core is display_task mid a backlight PWM
 * critical section, both cores can end up interrupt-masked at once long
 * enough to trip the watchdog; pausing display_task first removes it from
 * the picture. Exported so web_server.c can wrap its own raw-flash calls
 * (e.g. api_status()'s esp_littlefs_info() walk) the same way. */
static volatile bool s_park_req = false;
static volatile bool s_parked   = false;

/* True from boot until the controlled-boot gate lets real content render,
 * plus BOOT_SETTLE_MS after — i.e. while the boot splash is on the tubes,
 * plus a grace window for real content to finish drawing. Exported so
 * stock_files_check_timer_cb() (web_server.c) can defer its scan here the
 * same way it already defers for wifi_manager_ap_pin_visible() — that scan
 * pauses the whole display for its full duration, which would otherwise
 * read as the splash hanging. The settle window covers the gate's own
 * retry landing mid-render right as boot_ready flips (e.g. a WeatherLive
 * sky painted but the clock digits not yet drawn on top of it). */
static volatile bool    s_boot_wait_active     = true;
static volatile int64_t s_boot_settle_until_us = 0;   /* 0 until boot_ready resolves */
#define BOOT_SETTLE_MS 8000

/* Ceiling on how long the boot splash waits for weather/social data (NOT
 * for NTP time, which resolves near-instantly from the RTC seed) before
 * giving up and rendering anyway — see the gate itself, below, for why. */
#define BOOT_DATA_TIMEOUT_MS 30000

/* Set by display_show_wait() — a ONE-WAY park held until reboot or an
 * explicit display_resume_after_wait(). While it's set, display_unpause()
 * must not resume the task or clear s_park_req: the wait-screen owner still
 * needs the display parked and is drawing wait.jpg from its own task. This
 * exists because display_show_wait() bypasses the refcount below (it's not
 * one of several equal peers — it outranks them), so without this flag a
 * concurrent display_pause_for_spi()/display_unpause() pair (e.g. the
 * /api/status FS-usage walk) that drops the refcount to zero would resume
 * the display task mid wait-screen draw → both tasks on the SPI bus at once
 * → "previous polling transaction not terminated", and the caller
 * (webui_pull_task) could then wedge on the corrupted transaction. */
static volatile bool s_wait_active = false;

/* Reference-counted: multiple callers (an /api/status poll, a file upload,
 * the boot-time stock-files check, the VCOM/profile/invert appliers) can
 * overlap, and a plain boolean flag lets whichever finishes first resume
 * display_task while another is still relying on it staying parked.
 * display_task now only resumes once the last holder releases it.
 * Spinlock, not a mutex — the critical section is just an int inc/dec, same
 * as s_busy_mux below. */
static volatile int  s_pause_refcount = 0;
static portMUX_TYPE  s_pause_mux = portMUX_INITIALIZER_UNLOCKED;

/* Cooperatively pause the display task at its loop boundary so the caller
 * may transmit on the LCD SPI bus itself, or do anything else display_task's
 * own SPI/LEDC activity must not run concurrently with (see the block
 * comment above). Returns true when the task is genuinely suspended (or not
 * running yet — boot path); false on timeout, in which case the caller MUST
 * NOT touch the bus / proceed with whatever it was avoiding a race with.
 * Safe to call from multiple tasks at once — see s_pause_refcount above.
 *
 * Why not vTaskSuspend() from outside: an asynchronous suspend can land
 * mid-transmit, holding the spi_master bus lock.  The caller's first
 * lcd_cmd() then blocks forever on that lock and the vTaskResume() that
 * would free it is never reached — both tasks wedged until power cycle. */
bool display_pause_for_spi(uint32_t timeout_ms)
{
    if (!s_display_task_handle) return true;   /* boot: task not started yet */
    /* display_show_wait() already owns the park (until reboot / an explicit
     * resume) — the task is, or is about to be, suspended and we must not
     * join the refcount or later resume it. Just confirm it's actually
     * suspended, then proceed. */
    if (s_wait_active) {
        for (uint32_t i = 0; i < timeout_ms / 10 &&
             eTaskGetState(s_display_task_handle) != eSuspended; i++)
            vTaskDelay(pdMS_TO_TICKS(10));
        return eTaskGetState(s_display_task_handle) == eSuspended;
    }

    taskENTER_CRITICAL(&s_pause_mux);
    bool are_first = (++s_pause_refcount == 1);
    taskEXIT_CRITICAL(&s_pause_mux);
    if (are_first) s_park_req = true;   /* only the first concurrent caller actually requests it */

    /* Every caller — first or joining an already-successful pause — waits
     * for confirmation display_task is really suspended before proceeding.
     * If s_parked is already true (another caller got there first), both
     * loops below fall through immediately; no double-wait cost. */
    for (uint32_t i = 0; i < timeout_ms / 10 && !s_parked; i++)
        vTaskDelay(pdMS_TO_TICKS(10));
    if (!s_parked) {
        taskENTER_CRITICAL(&s_pause_mux);
        bool are_last = (--s_pause_refcount == 0);
        taskEXIT_CRITICAL(&s_pause_mux);
        if (are_last) s_park_req = false;   /* withdraw only if no one else is still waiting on it */
        return false;
    }
    /* s_parked is set just BEFORE the task's vTaskSuspend(NULL); make sure
     * the suspend has actually landed so our later vTaskResume() isn't a
     * no-op on a still-running task (which would then suspend forever). */
    while (eTaskGetState(s_display_task_handle) != eSuspended)
        vTaskDelay(1);
    return true;
}

void display_unpause(void)
{
    if (!s_display_task_handle) return;
    bool resume = false;
    taskENTER_CRITICAL(&s_pause_mux);
    if (s_pause_refcount > 0) s_pause_refcount--;
    /* Resume only when the LAST refcount holder releases AND the wait-screen
     * owner isn't holding its own one-way park. Both checks under the mux so
     * they can't race a concurrent display_resume_after_wait(). */
    if (s_pause_refcount == 0 && !s_wait_active) {
        s_park_req = false;
        s_parked   = false;
        resume = true;
    }
    taskEXIT_CRITICAL(&s_pause_mux);
    if (resume) vTaskResume(s_display_task_handle);   /* not ISR/critical-section safe */
}

bool display_boot_wait_active(void)
{
    if (s_boot_wait_active) return true;
    return s_boot_settle_until_us != 0 && esp_timer_get_time() < s_boot_settle_until_us;
}

/* Short-lived "busy" backoff (display_busy_hint): a wall-clock deadline, in
 * esp_timer microseconds, until which the heavy WeatherLive realtime animation
 * skips its frame so a CPU/flash-bound web operation (config save, etc.) on the
 * lower-priority httpd task isn't starved by the display task.  Auto-expires —
 * unlike the OTA park, it never suspends the task. */
static volatile int64_t s_busy_until_us = 0;
/* 64-bit loads/stores are not atomic on Xtensa: the deadline is written by
 * httpd (core 0) and read by the display task (core 1) every frame, so both
 * sides go through this spinlock-guarded accessor pair.  A torn read was
 * only ever worth one mis-timed frame, but the fix costs a few dozen cycles. */
static portMUX_TYPE s_busy_mux = portMUX_INITIALIZER_UNLOCKED;
static inline int64_t busy_until_us(void)
{
    taskENTER_CRITICAL(&s_busy_mux);
    int64_t v = s_busy_until_us;
    taskEXIT_CRITICAL(&s_busy_mux);
    return v;
}
static inline void busy_set_until_us(int64_t v, bool only_if_later)
{
    taskENTER_CRITICAL(&s_busy_mux);
    if (!only_if_later || v > s_busy_until_us)
        s_busy_until_us = v;
    taskEXIT_CRITICAL(&s_busy_mux);
}

/* ── U8g2 virtual display for 24H-CX H/T panel text rendering ────────────────
 * We configure U8g2 for a 128×64 "nodisp" (no hardware) display.  The 128-px
 * width gives ample room for our 80-px tube; a 28-px font centred in 80 rows
 * produces a baseline at row ≈53, keeping all glyph pixels within the 64-row
 * buffer.  The 16 physical rows below (64–79 of each half) are left as the
 * black fill laid down by display_fill() at the start of every kind==2 render.
 * Buffer: 128 cols × 8 tile-rows = 1024 bytes, allocated internally by
 * u8g2_Setup_sh1106_128x64_noname_f (via u8g2_m_16_8_f).  Access via
 * u8g2_GetBufferPtr(&s_u8g2) after any draw call.
 * Callbacks are no-ops — all rendering stays in RAM. */
static u8g2_t s_u8g2;

static uint8_t ht_byte_cb(u8x8_t *u8x8, uint8_t msg, uint8_t arg_int, void *arg_ptr)
    { (void)u8x8; (void)msg; (void)arg_int; (void)arg_ptr; return 1; }
static uint8_t ht_gpio_cb(u8x8_t *u8x8, uint8_t msg, uint8_t arg_int, void *arg_ptr)
    { (void)u8x8; (void)msg; (void)arg_int; (void)arg_ptr; return 1; }

/* Update indicator flag — set true to overlay 4 red rows at the physical
 * bottom of tube 5 on every frame.  Declared here (before display_show_digit)
 * so the function can read it.  Implementation: display_set_update_indicator(). */
static volatile bool s_update_indicator = false;

/* ── 24H Custom clock — tube 6 panel rotation state ─────────────────────────
 * Tracks which info panel is currently on tube 6 and when it started.
 * Both variables are only ever read/written from the display task, so no
 * additional mutex is required. */
static uint8_t  s_cx_panel        = 0;   /* tube 6: index into its enabled panel list */
static int64_t  s_cx_panel_start  = 0;   /* esp_timer_get_time() µs when panel began (shared) */
static struct tm s_cx_last_t;            /* last struct tm at which the panels were rendered */
static int8_t   s_cx_last_kind    = -1;  /* tube 6: panel kind last drawn; -1 = none yet */
/* Dual-panel mode: tube 5 (LCD index 4) rotates through its own enabled set,
 * with its own index and last-kind so each panel clears/animates independently. */
static uint8_t  s_cx_panel5       = 0;   /* tube 5: index into its enabled panel list */
static int8_t   s_cx_last_kind5   = -1;  /* tube 5: panel kind last drawn; -1 = none yet */

/* ── 24H_CX externally-pushed image panels (asset themes) ───────────────────
 * An external script POSTs a JPG (exactly 80×160) to /api/cx_image?tube=5|6.
 * It is decoded to RGB565 here (in the httpd task) into a per-tube PSRAM blob;
 * render_cx_panel() blits it when the tube's "Pushed image" panel is enabled.
 * Index 0 = tube 5 (LCD 4), 1 = tube 6 (LCD 5).  s_cx_push_mutex guards the
 * decode-write vs. the display-task blit; s_cx_push_seq bumps on each push so
 * the display task re-renders promptly. */
static uint8_t         *s_cx_push_buf[2]   = { NULL, NULL };
static volatile bool    s_cx_push_valid[2] = { false, false };
static volatile uint32_t s_cx_push_seq     = 0;
static SemaphoreHandle_t s_cx_push_mutex   = NULL;

/* ── Burn-in mutex ───────────────────────────────────────────────────────────
 * Declared here (before the burn-in setter functions) so the setters can use
 * it at any point in the file.  Initialised in display_task() before the first
 * render tick.  Guards the paired burn-in/snow mask+end_time writes so they
 * are never observed in a torn state. */
static SemaphoreHandle_t s_timer_mutex = NULL;

/* ── Anti burn-in ────────────────────────────────────────────────────────── */
/* Hourly pixel shift: the CASET window is offset by s_burnin_shift_x pixels
 * so the same physical columns are not driven by static content indefinitely.
 * Value cycles through {-2,-1,0,+1,+2} as hour%5-2 (self-correcting from NTP).
 * Applied to every CASET command in display_fill, display_show_digit, and
 * render_spectrum — nowhere else needs it since all rendering goes through one
 * of those three entry points.
 *
 * Safety: LCD_OFFSET_X=24 so shift -2 → col 22 (still on-panel).
 *         LCD_WIDTH=80 so shift +2 → right edge col 105 (panel is ≥128 wide). */
static int8_t s_burnin_shift_x = 0;
/* Maximum |s_burnin_shift_x| — the edge-band painters cover this many GRAM
 * columns beyond the window on BOTH sides so any glass alignment within the
 * band always shows freshly painted content (see wl_paint_edge_margin_full). */
#define BURNIN_SHIFT_MAX 2

/* Burn-in color-cycle mask: each bit = one tube (bit 0 = tube 0 … bit 5 =
 * tube 5).  When a bit is set, that tube shows a cycling color sequence
 * (red → green → blue → white → black, 30 s per step) to exercise all
 * sub-pixels at both voltage extremes.  Normal rendering runs for unmasked
 * tubes.  Set/cleared via display_set_burnin_mask().                          */
static volatile uint8_t  s_burnin_mask     = 0;
/* 0 = no timer; else esp_timer_get_time() µs deadline. Monotonic, not
 * time(NULL): an RTC-seeded clock that NTP later steps would otherwise
 * stretch or cut a timed session by the size of the step. Only ever
 * read/written under s_timer_mutex (64-bit, not atomic on this core). */
static int64_t           s_burnin_end_us   = 0;

/* Scheduled burn-in: the slot — local day and hour,
 * ((year * 1000 + day-of-year) * 24 + hour) — the last scheduled run started
 * in. RTC_NOINIT so a software restart (OTA, crash, reboot) during that hour
 * doesn't start a second run; RTC memory holds garbage after a power-on,
 * hence the magic check. */
#define BURNIN_SCHED_MAGIC 0xB5C4ED02u
static RTC_NOINIT_ATTR uint32_t s_burnin_sched_magic;
static RTC_NOINIT_ATTR int32_t  s_burnin_sched_slot;

/* RGB565 color cycle — drives each sub-pixel high and low in turn. */
static const uint16_t s_burnin_colors[] = {
    0xF800,   /* red   — R max, G=0, B=0 */
    0x07E0,   /* green — R=0, G max, B=0 */
    0x001F,   /* blue  — R=0, G=0, B max */
    0xFFFF,   /* white — all max          */
    0x0000,   /* black — all min          */
};
#define BURNIN_COLOR_COUNT  ((int)(sizeof(s_burnin_colors)/sizeof(s_burnin_colors[0])))
#define BURNIN_COLOR_SECS   30   /* seconds per color step in the cycle */
#define BURNIN_REPAINT_US   2000000LL   /* safety repaint of an unchanged color, see the display task */

/* SPI pixel transfer chunk height — 8 rows × 80 px × 2 B = 1280 B on the
 * stack (SRAM).  Used by display_show_image().
 * Defined at file scope in case other renderers need the same constant. */
#define DISP_CHUNK_ROWS 8

/* ── MQTT Ticker overlay ─────────────────────────────────────────────────────
 * When the MQTT ticker is active the display task calls render_ticker() each
 * 200 ms tick and skips normal mode rendering.  The text scrolls from right to
 * left across all 6 tubes using the logisoso28 font at 4 px/tick (20 px/s).
 * render_ticker() clears the ticker and blanks all tubes once the text has
 * fully scrolled off the left edge of tube 0.
 *
 * U8G2_16BIT is defined globally (see components/u8g2/CMakeLists.txt) so
 * u8g2_uint_t = uint16_t and u8g2_int_t = int16_t.  Drawing at a negative x
 * (e.g. text already half-scrolled off left) works correctly: the cast
 * (u8g2_uint_t)negative_int wraps to the two's-complement uint16 value, and
 * U8g2's internal clip uses (u8g2_int_t) to restore the signed value, safely
 * discarding any glyph whose right edge is ≤ 0.                               */
#define TICKER_MAX_LEN     255
#define TICKER_SCROLL_PX     4   /* default px per 200 ms tick → 20 px/s */
#define TICKER_SCROLL_MIN    1   /* slowest (≈ 5 px/s)  */
#define TICKER_SCROLL_MAX   20   /* fastest (≈ 100 px/s) */
/* Runtime scroll speed in on-screen pixels per 200 ms tick.  Adjustable at
 * runtime via display_set_ticker_speed() (driven by the Home Assistant MQTT
 * "Ticker Speed" number entity).  RAM-only — resets to the default on reboot. */
static int s_ticker_scroll_px = TICKER_SCROLL_PX;
/* The ticker text is rendered into the 128×64 U8g2 buffer at native logisoso28
 * size, then blitted with 2× pixel scaling (both axes) so it appears double
 * size (~56 px) — the same technique as the big clock digits (pin_draw_tube).
 * x_start / text_px_w stay in on-screen pixels; only the per-tube draw offset
 * is halved into buffer space.  Output band = 64×2 = 128 rows, centred with a
 * 16-row top/bottom margin in the 160-row tube. */
#define TICKER_SCALE       2
#define TICKER_OUT_H       (64 * TICKER_SCALE)                 /* 128 */
#define TICKER_Y_MARGIN    ((LCD_HEIGHT - TICKER_OUT_H) / 2)   /* 16  */

static struct {
    char  text[TICKER_MAX_LEN + 1]; /* current message being scrolled */
    int   x_start;                  /* left edge of text in global 6×80 px canvas */
    int   text_px_w;                /* measured pixel width of text */
    bool  running;                  /* true while a scroll is in progress */
} s_ticker_state;

/* Static-snow burn-in: each frame writes truly random RGB565 pixels to every
 * tube in the mask, exercising each sub-pixel independently rather than as a
 * uniform color block.  State mirrors the color-cycle variables above. */
static volatile uint8_t s_snow_mask     = 0;
static int64_t          s_snow_end_us   = 0;   /* same convention as s_burnin_end_us */

/* A tube held by Anti Burn-in (color cycle, snow or test pattern) belongs to the burn-in painter in the display task: nothing else may write
 * to it, or its own content shows until the next repaint. Every writer the render paths funnel through (display_fill, display_show_digit,
 * display_show_digit_dirty, ht_blit_at, the update-indicator stamps, the spectrum margins) tests BURNIN_HELD() and returns. The burn-in's
 * own painters and the panel (re)initialisation raise s_bi_bypass around their writes. Single writer (the display task), so no lock. */
#define BURNIN_HELD(tube) (((s_burnin_mask | s_snow_mask) & (1u << (tube))) != 0)
static bool s_bi_bypass = false;

/* ── Panel profiles (VCOM + gamma) ──────────────────────────────────────────
 * ST7735 "Green Tab" (original panels) and ST7735S (replacements like
 * LH096NT-IF09W) need different VCOM and gamma to get proper contrast/color.
 * Profile 0 "Standard" (VCOM 0x0E) is tuned for the original Green Tab
 * panels; Profile 1 "Vivid" (VCOM 0x3C) raises AC driving voltage to fix the
 * washed/low-contrast look ST7735S panels have at Standard VCOM, with gamma
 * recalibrated to match. Only VCOM (0xC5) and the gamma registers (0xE0/E1)
 * differ — power-control registers (0xC0-0xC4) are identical and sent once
 * in st7735_init_one(). */
typedef struct {
    uint8_t vcom;       /* VMCTR1 (0xC5) — AC driving voltage for contrast     */
    uint8_t gmp[16];    /* GMCTRP1 (0xE0) — positive gamma correction          */
    uint8_t gmn[16];    /* GMCTRN1 (0xE1) — negative gamma correction          */
    int8_t  col_off;    /* added to LCD_OFFSET_X in every CASET (GRAM column)  */
    int8_t  row_off;    /* added to LCD_OFFSET_Y in every RASET (GRAM row)     */
} panel_profile_t;

static const panel_profile_t s_panel_profiles[] = {
    /* 0: Standard — original Nextube Green-Tab panels */
    {
        .vcom    = 0x0E,
        .gmp     = {0x02, 0x1C, 0x07, 0x12, 0x37, 0x32, 0x29, 0x2D,
                    0x29, 0x25, 0x2B, 0x39, 0x00, 0x01, 0x03, 0x10},
        .gmn     = {0x03, 0x1D, 0x07, 0x06, 0x2E, 0x2C, 0x29, 0x2D,
                    0x2E, 0x2E, 0x37, 0x3F, 0x00, 0x00, 0x02, 0x10},
        .col_off = 0, .row_off = 0,
    },
    /* 1: Vivid — ST7735S replacement panels (e.g. LH096NT-IF09W).
     * VCOM raised from 0x0E → 0x3C restores contrast lost to a mismatched
     * AC voltage.  Gamma recalibrated for the ST7735S transfer curve.
     * col_off=+1 / row_off=0: common ST7735S replacement panels have their
     * visible glass starting at GRAM COLSTART=25 rather than 24 used by the
     * original Green-Tab panels (ROWSTART=0 is the same).  Without col_off=+1
     * the CASET window misses the leftmost column of the glass, causing content
     * (including rain streaks) to appear shifted left by 1 px with a 1px stale
     * strip on the right edge.  lcd_col_offset / lcd_row_offset in config are
     * fine-tuning deltas added ON TOP of this profile-level offset — panels
     * that instead need COLSTART=26 should set lcd_col_offset=+1 additionally. */
    {
        .vcom    = 0x3C,
        .gmp     = {0x0F, 0x1A, 0x0F, 0x18, 0x2F, 0x28, 0x20, 0x22,
                    0x1F, 0x1B, 0x23, 0x37, 0x00, 0x07, 0x02, 0x10},
        .gmn     = {0x0F, 0x1B, 0x0F, 0x17, 0x33, 0x2C, 0x29, 0x2E,
                    0x30, 0x30, 0x39, 0x3F, 0x00, 0x07, 0x03, 0x10},
        .col_off = 1, .row_off = 0,
    },
};
#define PANEL_PROFILE_COUNT  ((int)(sizeof(s_panel_profiles) / sizeof(s_panel_profiles[0])))

/* Active per-tube profile index.  Zero-init = Profile 0 (Standard) at boot. */
static uint8_t s_init_profiles[LCD_COUNT];

/* ── Per-tube panel fine-tuning ──────────────────────────────────────────── */
/* Window offset overrides — added to LCD_OFFSET_X/Y in every CASET/RASET.
 * Two independent layers:
 *   s_profile_col_off / s_profile_row_off — set automatically from the active
 *     panel profile (profile 1 "Vivid" uses +2/+1 to match the ST7735S GRAM
 *     window that starts at COLSTART=26, ROWSTART=1 rather than 24/0).
 *   s_col_offsets / s_row_offsets — per-tube user fine-tuning on top of the
 *     profile base, set via display_apply_tube_offsets() (lcd_col_offset /
 *     lcd_row_offset in config).  Range -8..+8 each.
 * Effective offset = profile_col_off[tube] + col_offsets[tube].              */
static int8_t  s_profile_col_off[LCD_COUNT]; /* set by display_apply_init_profiles */
static int8_t  s_profile_row_off[LCD_COUNT]; /* set by display_apply_init_profiles */
static int8_t  s_col_offsets[LCD_COUNT];     /* user fine-tuning; default 0        */
static int8_t  s_row_offsets[LCD_COUNT];     /* user fine-tuning; default 0        */

/* Set by display_invalidate() (and internally by display_apply_tube_offsets) to
 * signal the display task to force-repaint every tube on its next tick.
 * Without this, a tube whose content hasn't changed (e.g. the hours digit in
 * no-seconds mode) will not pick up a new col/row offset until its digit finally
 * ticks over — leaving the right-edge static artifact visible for up to an hour. */
static volatile bool s_full_repaint_request = false;
/* Set by display_config_changed() after a settings save.  Forces the display
 * task to treat the next tick as a mode-change (re-render everything) without
 * blanking the tubes, so live config edits (shadow color, etc.) appear within
 * one tick even if change-detection tracking is momentarily stale. */
static volatile bool s_settings_saved = false;

/* Mode-rotation pause deadline (POST /api/rotation_pause), in esp_timer
 * microseconds — same shape as s_busy_until_us above, including the same
 * torn-64-bit-read/write concern across cores (httpd task writes, display
 * task reads every tick), hence the same spinlock-guarded accessor pair.
 * Runtime only — never written to config_mgr/flash, so any pause (timed or
 * indefinite) always clears on reboot; every other persisted rotation
 * setting (rotation_enabled, interval, weights) is untouched.
 *   0          -> not paused
 *   INT64_MAX  -> paused indefinitely, until display_set_rotation_paused(false, 0)
 *   otherwise  -> paused until this deadline, then auto-resumes on its own */
static volatile int64_t s_rotation_pause_until_us = 0;
static portMUX_TYPE s_rotation_pause_mux = portMUX_INITIALIZER_UNLOCKED;
static inline int64_t rotation_pause_until_us(void)
{
    taskENTER_CRITICAL(&s_rotation_pause_mux);
    int64_t v = s_rotation_pause_until_us;
    taskEXIT_CRITICAL(&s_rotation_pause_mux);
    return v;
}
static inline void rotation_pause_set_until_us(int64_t v)
{
    taskENTER_CRITICAL(&s_rotation_pause_mux);
    s_rotation_pause_until_us = v;
    taskEXIT_CRITICAL(&s_rotation_pause_mux);
}

/* Per-tube software brightness scale (0-100).  Must be initialised to 100 in
 * display_init() because the linker zero-initialises static arrays, which would
 * render every pixel black.  Updated by display_apply_tube_brightness(). */
static uint8_t s_tube_brightness[LCD_COUNT];

/* Per-tube shadow lift (0-100, 0 = off). Zero-init is the correct default.
 * Updated by display_apply_tube_shadow_lift(). */
static uint8_t s_shadow_lift[LCD_COUNT];

/* Per-tube color balance (50-150 %, 100 = neutral) and black level (0-30).
 * Gains must start at 100 (display_init) — zero would blank the channel. */
static uint8_t s_gain_r[LCD_COUNT];
static uint8_t s_gain_g[LCD_COUNT];
static uint8_t s_gain_b[LCD_COUNT];
static uint8_t s_black_level[LCD_COUNT];

/* Per-channel gamma multiplier (50-200 %, 100 = neutral) and black pedestal
 * (0-30 %). The curve multipliers must start at 100 (display_init). */
static uint8_t s_curve_r[LCD_COUNT];
static uint8_t s_curve_g[LCD_COUNT];
static uint8_t s_curve_b[LCD_COUNT];
static uint8_t s_ped_r[LCD_COUNT];
static uint8_t s_ped_g[LCD_COUNT];
static uint8_t s_ped_b[LCD_COUNT];

/* Bumped on every LUT rebuild so the calibration test screen repaints the
 * moment a setting is applied instead of on its 2 s safety refresh. */
static volatile uint32_t s_lut_gen;

/* Calibration test screen pattern (0 = none). The test screen rides the
 * burn-in mask/timer, so every render path that already skips burn-in
 * tubes skips these too; this only selects what the display task paints. */
static volatile uint8_t s_testpat_id;

/* Per-tube VMCTR1 VCOM value (0x00–0x3F).  Must be initialised to 0x0E in
 * display_init().  Decoupled from the panel profile so users can fine-tune
 * contrast for their specific replacement panel batch without changing the
 * gamma curve.  Updated by display_apply_tube_vcom(). */
static uint8_t s_tube_vcom[LCD_COUNT];

/* ── Software gamma + brightness correction ──────────────────────────────────
 * Lookup tables mapping each R5/B5 (0-31) and G6 (0-63) value through
 * out = (in*br/100)^gamma. Brightness is folded into the same table as gamma
 * so the per-pixel hot path is one LUT lookup, not a divide (Xtensa has no
 * hardware integer divider) plus a LUT lookup — brightness/gamma only
 * change on a settings apply, so rebuilding the table then is cheap.
 * Gamma > 1.0 darkens midtones for washed/low-contrast panels; shadow lift
 * then brightens dark pixels only (see shadow_lift()).
 * s_gamma_lut_active short-circuits the table when br=100/gamma=1.0/lift=0 (no-op).
 * Rebuilt by rebuild_gamma_lut() on change, with the display task suspended
 * to avoid reading a partially-updated table. */
static float   s_gamma[LCD_COUNT];                  /* per-tube exponent; 1.0 = identity */
static bool    s_gamma_lut_active[LCD_COUNT];        /* false = LUT skipped (identity)    */
static uint8_t s_gamma_lut_5bit[LCD_COUNT][32];      /* R channel (5-bit, 0–31)           */
static uint8_t s_gamma_lut_5bit_b[LCD_COUNT][32];    /* B channel (5-bit, 0–31)           */
static uint8_t s_gamma_lut_6bit[LCD_COUNT][64];      /* G channel        (6-bit, 0–63)    */

/* Multiplicative boost that fades to nothing toward white: black stays black,
 * ratios between channels of a dim pixel are preserved (the orange glow stays
 * orange), and the curve stays monotonic up to the max gain of 4x at 100. */
static float shadow_lift(float y, float lift)
{
    float k = 1.0f - y;
    float v = y * (1.0f + 3.0f * lift * k * k * k);
    return v > 1.0f ? 1.0f : v;
}

/* One channel's table: brightness trim and gain scale the input, then gamma,
 * black level and shadow lift. Gain 100 keeps the original integer brightness
 * scaling so existing calibrations render exactly as before. */
static void build_channel_lut(uint8_t *out, int n, float g,
                              uint8_t br, uint8_t gain, float black, float lift, float pedestal)
{
    const int   mx = n - 1;
    const float fm = (float)mx;
    const bool  identity_gamma = fabsf(g - 1.0f) < 0.005f;
    for (int i = 0; i < n; i++) {
        float y;
        if (gain == 100) {
            uint32_t scaled = (br >= 100) ? (uint32_t)i : ((uint32_t)i * br) / 100u;
            y = (float)scaled / fm;
        } else {
            y = (float)i * (float)br * (float)gain / 10000.0f / fm;
            if (y > 1.0f) y = 1.0f;
        }
        if (!identity_gamma) y = powf(y, g);
        if (black > 0.0f) {
            y = (y - black) / (1.0f - black);
            if (y < 0.0f) y = 0.0f;
        }
        if (lift > 0.0f) y = shadow_lift(y, lift);
        if (pedestal > 0.0f) y = pedestal + (1.0f - pedestal) * y;   /* raises pure black too */
        float v = y * fm + 0.5f;
        out[i] = (v >= fm) ? (uint8_t)mx : (uint8_t)v;
    }
}

static void rebuild_gamma_lut(int tube)
{
    float   g  = s_gamma[tube];
    uint8_t br = s_tube_brightness[tube];
    float   lift  = (float)s_shadow_lift[tube] / 100.0f;
    float   black = (float)s_black_level[tube] / 100.0f;
    bool identity_gamma = fabsf(g - 1.0f) < 0.005f;
    bool identity = identity_gamma && br >= 100 && s_shadow_lift[tube] == 0 &&
                    s_black_level[tube] == 0 && s_gain_r[tube] == 100 &&
                    s_gain_g[tube] == 100 && s_gain_b[tube] == 100 &&
                    s_curve_r[tube] == 100 && s_curve_g[tube] == 100 && s_curve_b[tube] == 100 &&
                    s_ped_r[tube] == 0 && s_ped_g[tube] == 0 && s_ped_b[tube] == 0;
    s_lut_gen++;
    if (identity) {
        /* Identity — fill with pass-through values and disable the LUT path. */
        for (int i = 0; i < 32; i++) s_gamma_lut_5bit[tube][i] = s_gamma_lut_5bit_b[tube][i] = (uint8_t)i;
        for (int i = 0; i < 64; i++) s_gamma_lut_6bit[tube][i] = (uint8_t)i;
        s_gamma_lut_active[tube] = false;
        return;
    }
    build_channel_lut(s_gamma_lut_5bit[tube],   32, g * (float)s_curve_r[tube] / 100.0f, br, s_gain_r[tube], black, lift, (float)s_ped_r[tube] / 100.0f);
    build_channel_lut(s_gamma_lut_6bit[tube],   64, g * (float)s_curve_g[tube] / 100.0f, br, s_gain_g[tube], black, lift, (float)s_ped_g[tube] / 100.0f);
    build_channel_lut(s_gamma_lut_5bit_b[tube], 32, g * (float)s_curve_b[tube] / 100.0f, br, s_gain_b[tube], black, lift, (float)s_ped_b[tube] / 100.0f);
    s_gamma_lut_active[tube] = true;
}

/* Transmit a buffer over SPI — the ONLY way any code may talk to spi_dev.
 * Polling, not queued: queued transactions depend on the SPI completion
 * interrupt, which a concurrent flash write (e.g. a config save) can starve
 * for its whole duration — ESP32 flash writes disable interrupts and
 * suspend the other core, since the flash-mapped cache would otherwise be
 * inconsistent mid-write. That starves spi_device_get_trans_result()
 * regardless of portMAX_DELAY and can corrupt the driver's transaction
 * bookkeeping. Polling never waits on an interrupt — it busy-polls a
 * hardware status register in the calling task's own context — so it's
 * immune. */
static inline void spi_tx_sync(const void *buf, size_t len_bytes)
{
    spi_transaction_t t = { .length = len_bytes * 8, .tx_buffer = buf };
    spi_device_polling_transmit(spi_dev, &t);
}

static void lcd_cmd(uint8_t cmd)
{
    gpio_set_level(PIN_LCD_DC, 0);
    /* 1 byte: the queued API costs more per-call than polling did here, but
     * these run far less often than bulk pixel pushes — see spi_tx_sync. */
    spi_tx_sync(&cmd, 1);
}

static void lcd_data(const uint8_t *data, int len)
{
    if (len <= 0) return;
    gpio_set_level(PIN_LCD_DC, 1);
    spi_tx_sync(data, (size_t)len);   /* ≤8 bytes — see spi_tx_sync cost note above */
}

static void lcd_data_byte(uint8_t val) { lcd_data(&val, 1); }

static void select_tube(int i)
{
    for (int n = 0; n < LCD_COUNT; n++)
        gpio_set_level(cs_pins[n], (n == i) ? 0 : 1);
}

static void deselect_all(void)
{
    for (int i = 0; i < LCD_COUNT; i++) gpio_set_level(cs_pins[i], 1);
}

/* RST is shared across all 6 displays — call display_reset_all() ONCE
 * before looping over tubes.  This function only sends the init sequence
 * to the already-selected tube; it does NOT toggle RST. */
static void st7735_init_one(int tube)
{
    select_tube(tube);
    lcd_cmd(0x01); vTaskDelay(pdMS_TO_TICKS(150)); /* SWRESET */
    lcd_cmd(0x11); vTaskDelay(pdMS_TO_TICKS(120)); /* SLPOUT  */

    /* Power Control – common to all profiles */
    lcd_cmd(0xC0); uint8_t pc1[] = {0xA2, 0x02, 0x84}; lcd_data(pc1, 3);
    lcd_cmd(0xC1); uint8_t pc2[] = {0xC5};             lcd_data(pc2, 1);
    lcd_cmd(0xC2); uint8_t pc3[] = {0x0A, 0x00};       lcd_data(pc3, 2);
    lcd_cmd(0xC3); uint8_t pc4[] = {0x8A, 0x2A};       lcd_data(pc4, 2);
    lcd_cmd(0xC4); uint8_t pc5[] = {0x8A, 0xEE};       lcd_data(pc5, 2);

    /* VCOM + Gamma — VCOM from per-tube s_tube_vcom (user-tunable), gamma from
     * per-tube profile.  Keeping them separate lets the user dial contrast via
     * VCOM without having to change the gamma curve. */
    {
        uint8_t pidx = s_init_profiles[tube];
        if (pidx >= (uint8_t)PANEL_PROFILE_COUNT) pidx = 0;
        const panel_profile_t *p = &s_panel_profiles[pidx];
        lcd_cmd(0xC5); lcd_data(&s_tube_vcom[tube], 1);  /* VMCTR1 — per-tube VCOM */
        lcd_cmd(0xE0); lcd_data(p->gmp, 16);
        lcd_cmd(0xE1); lcd_data(p->gmn, 16);
    }

    lcd_cmd(0x3A); lcd_data_byte(0x05);            /* COLMOD  RGB565 */
    lcd_cmd(0x36); lcd_data_byte(0xC8);            /* MADCTL  MY|MX|BGR = 180° rotation */
    uint8_t fr[] = {0x01, 0x2C, 0x2D};
    lcd_cmd(0xB1); lcd_data(fr, 3);                /* FRMCTR1 */
    lcd_cmd(0x13); vTaskDelay(pdMS_TO_TICKS(10));  /* NORON   Normal Display Mode On
                                                     * Clears partial-display mode that
                                                     * can leave border pixels undriven
                                                     * on ST7735S variants. */
    lcd_cmd(0x29); vTaskDelay(pdMS_TO_TICKS(50));  /* DISPON  */
    deselect_all();
}

void display_init(void)
{
    ESP_LOGI(TAG, "Initialising 6x ST7735 displays");
    gpio_config_t io = { .mode = GPIO_MODE_OUTPUT };
    for (int i = 0; i < LCD_COUNT; i++) {
        io.pin_bit_mask = 1ULL << cs_pins[i]; gpio_config(&io); gpio_set_level(cs_pins[i], 1);
    }
    io.pin_bit_mask = (1ULL << PIN_LCD_DC);
#if PIN_LCD_RST >= 0
    io.pin_bit_mask |= (1ULL << PIN_LCD_RST);
#endif
    gpio_config(&io);

    spi_bus_config_t bus = {
        .mosi_io_num = PIN_LCD_MOSI, .miso_io_num = -1, .sclk_io_num = PIN_LCD_SCK,
        .quadwp_io_num = -1, .quadhd_io_num = -1, .max_transfer_sz = LCD_WIDTH*LCD_HEIGHT*2,
    };
    spi_bus_initialize(HSPI_HOST, &bus, SPI_DMA_CH_AUTO);
    spi_device_interface_config_t dev = {
        /* 26 MHz: max safe SPI speed when PSRAM is active on ESP32 (APB/3 = 26.666 MHz ceiling) */
        /* queue_size: unused by this driver — every transfer goes through
         * spi_device_polling_transmit(), not spi_device_queue_trans(), but
         * the ESP-IDF driver requires a nonzero value regardless. */
        .clock_speed_hz = 26*1000*1000, .mode = 0, .spics_io_num = -1, .queue_size = 1,
    };
    spi_bus_add_device(HSPI_HOST, &dev, &spi_dev);

    ledc_timer_config_t tmr = {
        .speed_mode = LEDC_LOW_SPEED_MODE, .duty_resolution = LEDC_TIMER_8_BIT,
        .timer_num = LEDC_TIMER_0, .freq_hz = 50000, .clk_cfg = LEDC_AUTO_CLK,
    };
    ledc_timer_config(&tmr);
    /* duty=255 (active-low — see display_set_brightness()'s own comment —
     * so this is fully OFF, not half-bright) keeps the shared backlight
     * line dark through the per-tube reset+init loop just below. Used to
     * start at 128 (~50% bright) immediately here, before any panel was
     * reset/initialised — so it was already lit while each tube's GRAM
     * still held reset garbage, reading as the backlight flashing per tube
     * as they popped to black one at a time. The display task's power-on
     * glow (display_set_brightness(), gated by boot_glow_done) is what's
     * meant to bring it up uniformly once real content is ready, so it
     * must start genuinely off here. */
    ledc_channel_config_t ch = {
        .gpio_num = PIN_LCD_BACKLIGHT, .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_0, .timer_sel = LEDC_TIMER_0, .duty = 255,
    };
    ledc_channel_config(&ch);

    /* Initialise per-tube brightness to 100 (full) — static arrays are
     * zero-initialised by the linker, which would otherwise make every tube black. */
    for (int i = 0; i < LCD_COUNT; i++) s_tube_brightness[i] = 100;
    for (int i = 0; i < LCD_COUNT; i++) s_gain_r[i] = s_gain_g[i] = s_gain_b[i] = 100;
    for (int i = 0; i < LCD_COUNT; i++) s_curve_r[i] = s_curve_g[i] = s_curve_b[i] = 100;
    /* Initialise per-tube VCOM to 0x0E (Standard / original panel value).
     * display_apply_tube_vcom() will override before the task starts if the
     * saved config has different values. */
    for (int i = 0; i < LCD_COUNT; i++) s_tube_vcom[i] = 0x0E;
    /* Initialise per-tube gamma LUT to identity (gamma = 1.0, no correction). */
    for (int i = 0; i < LCD_COUNT; i++) { s_gamma[i] = 1.0f; rebuild_gamma_lut(i); }

    /* Hardware reset: if RST is wired to a GPIO, pulse it once to reset all
     * 6 displays together.  If PIN_LCD_RST == -1 the RST line is tied to
     * 3.3 V on the PCB — ST7735 comes up in reset-released state and the
     * init sequence below is sufficient to bring every panel up cleanly. */
#if PIN_LCD_RST >= 0
    gpio_set_level(PIN_LCD_RST, 0); vTaskDelay(pdMS_TO_TICKS(50));
    gpio_set_level(PIN_LCD_RST, 1); vTaskDelay(pdMS_TO_TICKS(120));
#endif
    s_bi_bypass = true;
    for (int i = 0; i < LCD_COUNT; i++) { st7735_init_one(i); display_fill(i, 0x0000); }
    s_bi_bypass = false;
    /* display_apply_invert_mask(), display_apply_tube_offsets(), and
     * display_apply_tube_brightness() are called by app_main() after display_init()
     * once config_mgr has loaded the saved values. */

    /* Create mutexes here so any setter called before display_task_start()
     * (e.g. display_set_burnin_mask from a web handler) is safe. */
    if (!s_timer_mutex)   s_timer_mutex   = xSemaphoreCreateMutex();
    if (!s_cx_push_mutex) s_cx_push_mutex = xSemaphoreCreateMutex();

    /* Initialise U8g2 virtual display for H/T panel text rendering.
     * 128×64 full-framebuffer, no hardware I/O.  Buffer allocated internally
     * by U8g2 (static array inside u8g2_m_16_8_f).  Access via
     * u8g2_GetBufferPtr(&s_u8g2) after any draw call. */
    /* u8g2_Setup_bitmap_128x64_nodisp_f is not compiled into every U8g2 build.
     * Use the SH1106 128×64 variant instead — same full-framebuffer geometry,
     * identical tile-buffer layout; the SH1106 hardware callbacks are never
     * reached because ht_byte_cb / ht_gpio_cb are no-ops. */
    u8g2_Setup_sh1106_128x64_noname_f(&s_u8g2, U8G2_R0, ht_byte_cb, ht_gpio_cb);
    u8g2_InitDisplay(&s_u8g2);
    u8g2_SetPowerSave(&s_u8g2, 0);

    ESP_LOGI(TAG, "Displays ready");
}

void display_set_brightness(uint8_t pct)
{
    /* Backlight control is active-LOW: duty 0 = full bright, 255 = off.
     * Invert so pct=100 → full bright, pct=0 → off. */
    if (pct > 100) pct = 100;
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, ((100 - pct) * 255) / 100);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
}

/* Cached invert mask — persisted here so display_apply_init_profiles() can
 * re-apply INVON/INVOFF after a per-tube SWRESET without needing the config. */
static uint8_t s_invert_mask = 0;

void display_apply_invert_mask(uint8_t mask)
{
    s_invert_mask = mask & 0x3F;
    /* Called live from the web UI while the display task renders: transmitting
     * here without pausing would flip CS/DC lines mid-frame (garbled tube) and
     * race the display task's own SPI transactions on the same device handle.
     * Same cooperative pause as the VCOM/profile appliers; no-op cost at boot. */
    if (!display_pause_for_spi(5000)) {
        ESP_LOGW(TAG, "invert apply: display task did not pause — deferred to next reboot");
        return;   /* s_invert_mask is stored; boot / next reinit re-applies it */
    }
    for (int i = 0; i < LCD_COUNT; i++) {
        select_tube(i);
        lcd_cmd((s_invert_mask & (1u << i)) ? 0x21 : 0x20);  /* INVON : INVOFF */
    }
    deselect_all();
    display_unpause();
    ESP_LOGI(TAG, "lcd_invert_mask 0x%02X applied", s_invert_mask);
}

void display_wake(void)
{
    if (s_display_task_handle)
        xTaskAbortDelay(s_display_task_handle);
}

void display_invalidate(void)
{
    s_full_repaint_request = true;
    display_wake();
}

void display_apply_tube_offsets(const int8_t col_off[6], const int8_t row_off[6])
{
    for (int i = 0; i < LCD_COUNT; i++) {
        s_col_offsets[i] = col_off[i];
        s_row_offsets[i] = row_off[i];
    }
    ESP_LOGI(TAG, "tube col_offsets [%d,%d,%d,%d,%d,%d]  row_offsets [%d,%d,%d,%d,%d,%d]",
             col_off[0], col_off[1], col_off[2], col_off[3], col_off[4], col_off[5],
             row_off[0], row_off[1], row_off[2], row_off[3], row_off[4], row_off[5]);
    /* Signal the display task to force-repaint all tubes on the next tick so
     * the corrected window position takes effect immediately regardless of
     * whether tube content has changed (see s_full_repaint_request comment). */
    display_invalidate();
}

void display_apply_tube_brightness(const uint8_t br[6])
{
    /* Brightness is folded into the same LUT as gamma (see rebuild_gamma_lut)
     * — only rebuild the tubes whose value actually changed, same pattern as
     * display_apply_tube_gamma(). */
    bool tube_changed[LCD_COUNT] = {false};
    bool any = false;
    for (int i = 0; i < LCD_COUNT; i++) {
        uint8_t v = (br[i] > 100) ? 100 : br[i];
        if (s_tube_brightness[i] != v) {
            s_tube_brightness[i] = v;
            tube_changed[i]      = true;
            any                  = true;
        }
    }
    if (!any) return;

    if (s_display_task_handle) {
        vTaskSuspend(s_display_task_handle);
    }
    for (int i = 0; i < LCD_COUNT; i++) {
        if (tube_changed[i]) rebuild_gamma_lut(i);
    }
    if (s_display_task_handle) {
        vTaskResume(s_display_task_handle);
    }
    ESP_LOGI(TAG, "tube brightness [%u,%u,%u,%u,%u,%u]",
             s_tube_brightness[0], s_tube_brightness[1], s_tube_brightness[2],
             s_tube_brightness[3], s_tube_brightness[4], s_tube_brightness[5]);
}

void display_apply_tube_shadow_lift(const uint8_t lift[6])
{
    bool tube_changed[LCD_COUNT] = {false};
    bool any = false;
    for (int i = 0; i < LCD_COUNT; i++) {
        uint8_t v = (lift[i] > 100) ? 100 : lift[i];
        if (s_shadow_lift[i] != v) {
            s_shadow_lift[i] = v;
            tube_changed[i]  = true;
            any              = true;
        }
    }
    if (!any) return;

    if (s_display_task_handle) {
        vTaskSuspend(s_display_task_handle);
    }
    for (int i = 0; i < LCD_COUNT; i++) {
        if (tube_changed[i]) rebuild_gamma_lut(i);
    }
    if (s_display_task_handle) {
        vTaskResume(s_display_task_handle);
    }
    ESP_LOGI(TAG, "tube shadow lift [%u,%u,%u,%u,%u,%u]",
             s_shadow_lift[0], s_shadow_lift[1], s_shadow_lift[2],
             s_shadow_lift[3], s_shadow_lift[4], s_shadow_lift[5]);
}

void display_apply_tube_color(const uint8_t gain_r[6], const uint8_t gain_g[6],
                              const uint8_t gain_b[6], const uint8_t black[6])
{
    bool tube_changed[LCD_COUNT] = {false};
    bool any = false;
    for (int i = 0; i < LCD_COUNT; i++) {
        uint8_t r = gain_r[i] < 50 ? 50 : (gain_r[i] > 150 ? 150 : gain_r[i]);
        uint8_t g = gain_g[i] < 50 ? 50 : (gain_g[i] > 150 ? 150 : gain_g[i]);
        uint8_t b = gain_b[i] < 50 ? 50 : (gain_b[i] > 150 ? 150 : gain_b[i]);
        uint8_t k = black[i] > 30 ? 30 : black[i];
        if (s_gain_r[i] != r || s_gain_g[i] != g || s_gain_b[i] != b || s_black_level[i] != k) {
            s_gain_r[i] = r; s_gain_g[i] = g; s_gain_b[i] = b; s_black_level[i] = k;
            tube_changed[i] = true;
            any             = true;
        }
    }
    if (!any) return;

    if (s_display_task_handle) {
        vTaskSuspend(s_display_task_handle);
    }
    for (int i = 0; i < LCD_COUNT; i++) {
        if (tube_changed[i]) rebuild_gamma_lut(i);
    }
    if (s_display_task_handle) {
        vTaskResume(s_display_task_handle);
    }
    ESP_LOGI(TAG, "tube color gain R[%u,%u,%u,%u,%u,%u] G[%u,%u,%u,%u,%u,%u] B[%u,%u,%u,%u,%u,%u] black[%u,%u,%u,%u,%u,%u]",
             s_gain_r[0], s_gain_r[1], s_gain_r[2], s_gain_r[3], s_gain_r[4], s_gain_r[5],
             s_gain_g[0], s_gain_g[1], s_gain_g[2], s_gain_g[3], s_gain_g[4], s_gain_g[5],
             s_gain_b[0], s_gain_b[1], s_gain_b[2], s_gain_b[3], s_gain_b[4], s_gain_b[5],
             s_black_level[0], s_black_level[1], s_black_level[2],
             s_black_level[3], s_black_level[4], s_black_level[5]);
}

void display_apply_tube_channel_curves(const uint8_t curve_r[6], const uint8_t curve_g[6],
                                       const uint8_t curve_b[6], const uint8_t ped_r[6],
                                       const uint8_t ped_g[6], const uint8_t ped_b[6])
{
    bool tube_changed[LCD_COUNT] = {false};
    bool any = false;
    for (int i = 0; i < LCD_COUNT; i++) {
        uint8_t cr = curve_r[i] < 50 ? 50 : (curve_r[i] > 200 ? 200 : curve_r[i]);
        uint8_t cg = curve_g[i] < 50 ? 50 : (curve_g[i] > 200 ? 200 : curve_g[i]);
        uint8_t cb = curve_b[i] < 50 ? 50 : (curve_b[i] > 200 ? 200 : curve_b[i]);
        uint8_t pr = ped_r[i] > 30 ? 30 : ped_r[i];
        uint8_t pg = ped_g[i] > 30 ? 30 : ped_g[i];
        uint8_t pb = ped_b[i] > 30 ? 30 : ped_b[i];
        if (s_curve_r[i] != cr || s_curve_g[i] != cg || s_curve_b[i] != cb ||
            s_ped_r[i] != pr || s_ped_g[i] != pg || s_ped_b[i] != pb) {
            s_curve_r[i] = cr; s_curve_g[i] = cg; s_curve_b[i] = cb;
            s_ped_r[i] = pr;   s_ped_g[i] = pg;   s_ped_b[i] = pb;
            tube_changed[i] = true;
            any             = true;
        }
    }
    if (!any) return;

    if (s_display_task_handle) {
        vTaskSuspend(s_display_task_handle);
    }
    for (int i = 0; i < LCD_COUNT; i++) {
        if (tube_changed[i]) rebuild_gamma_lut(i);
    }
    if (s_display_task_handle) {
        vTaskResume(s_display_task_handle);
    }
    ESP_LOGI(TAG, "tube channel curves R[%u,%u,%u,%u,%u,%u] G[%u,%u,%u,%u,%u,%u] B[%u,%u,%u,%u,%u,%u] "
                  "pedestal R[%u,%u,%u,%u,%u,%u] G[%u,%u,%u,%u,%u,%u] B[%u,%u,%u,%u,%u,%u]",
             s_curve_r[0], s_curve_r[1], s_curve_r[2], s_curve_r[3], s_curve_r[4], s_curve_r[5],
             s_curve_g[0], s_curve_g[1], s_curve_g[2], s_curve_g[3], s_curve_g[4], s_curve_g[5],
             s_curve_b[0], s_curve_b[1], s_curve_b[2], s_curve_b[3], s_curve_b[4], s_curve_b[5],
             s_ped_r[0], s_ped_r[1], s_ped_r[2], s_ped_r[3], s_ped_r[4], s_ped_r[5],
             s_ped_g[0], s_ped_g[1], s_ped_g[2], s_ped_g[3], s_ped_g[4], s_ped_g[5],
             s_ped_b[0], s_ped_b[1], s_ped_b[2], s_ped_b[3], s_ped_b[4], s_ped_b[5]);
}

void display_apply_tube_vcom(const uint8_t vcom[6])
{
    bool tube_changed[LCD_COUNT] = {false};
    bool any = false;
    for (int i = 0; i < LCD_COUNT; i++) {
        uint8_t v = vcom[i] & 0x3F;   /* clamp to valid VMCTR1 range */
        if (s_tube_vcom[i] != v) {
            s_tube_vcom[i]  = v;
            tube_changed[i] = true;
            any             = true;
        }
    }
    if (!any) return;

    /* VMCTR1 is only latched during the SLPOUT→DISPON window — same constraint
     * as profile gamma registers.  Cooperatively pause the display task (it
     * self-suspends at its loop boundary, guaranteed outside any SPI
     * transaction) and do a per-tube SWRESET + reinit for each changed tube.
     * An outside vTaskSuspend here could land mid-transmit with the SPI bus
     * lock held → our first lcd_cmd would deadlock (see display_pause_for_spi). */
    if (!display_pause_for_spi(5000)) {
        ESP_LOGW(TAG, "VCOM apply: display task did not pause — deferred to next reboot");
        return;   /* s_tube_vcom[] is stored; boot-time apply will latch it */
    }
    for (int i = 0; i < LCD_COUNT; i++) {
        if (!tube_changed[i]) continue;
        ESP_LOGI(TAG, "tube %d: SWRESET + reinit (vcom 0x%02X)", i, s_tube_vcom[i]);
        st7735_init_one(i);
        select_tube(i);
        lcd_cmd((s_invert_mask & (1u << i)) ? 0x21 : 0x20);
        deselect_all();
        s_bi_bypass = true;
        display_fill(i, 0x0000);
        s_bi_bypass = false;
    }
    display_unpause();

    ESP_LOGI(TAG, "tube VCOM [0x%02X,0x%02X,0x%02X,0x%02X,0x%02X,0x%02X]",
             s_tube_vcom[0], s_tube_vcom[1], s_tube_vcom[2],
             s_tube_vcom[3], s_tube_vcom[4], s_tube_vcom[5]);
}

void display_apply_tube_gamma(const float gamma[6])
{
    /* First pass: clamp, detect changes, update s_gamma[]. */
    bool tube_changed[LCD_COUNT] = {false};
    bool any = false;
    for (int i = 0; i < LCD_COUNT; i++) {
        float g = gamma[i];
        if (g < 0.5f) g = 0.5f;
        if (g > 3.0f) g = 3.0f;
        if (fabsf(g - s_gamma[i]) > 0.005f) {
            s_gamma[i]      = g;
            tube_changed[i] = true;
            any             = true;
        }
    }
    if (!any) return;

    /* Suspend the display task so it cannot read a partially-updated LUT while
     * rebuild_gamma_lut() is writing table entries.  Each rebuild takes only a
     * few µs (96 powf calls on Xtensa LX6 at 240 MHz) so the task is paused
     * for well under one frame period even when all 6 tubes change at once. */
    if (s_display_task_handle) {
        vTaskSuspend(s_display_task_handle);
    }
    /* Second pass: rebuild only the tubes that changed. */
    for (int i = 0; i < LCD_COUNT; i++) {
        if (tube_changed[i]) rebuild_gamma_lut(i);
    }
    if (s_display_task_handle) {
        vTaskResume(s_display_task_handle);
    }
    ESP_LOGI(TAG, "tube gamma [%.2f,%.2f,%.2f,%.2f,%.2f,%.2f]",
             s_gamma[0], s_gamma[1], s_gamma[2],
             s_gamma[3], s_gamma[4], s_gamma[5]);
}

void display_apply_init_profiles(const uint8_t profiles[6])
{
    /* Determine which tubes actually changed profile. */
    bool tube_changed[LCD_COUNT] = {false};
    bool any = false;
    for (int i = 0; i < LCD_COUNT; i++) {
        uint8_t p = (profiles[i] < (uint8_t)PANEL_PROFILE_COUNT) ? profiles[i] : 0;
        if (s_init_profiles[i] != p) {
            s_init_profiles[i] = p;
            tube_changed[i]    = true;
            any                = true;
        }
    }
    if (!any) return;

    /* VCOM (0xC5) and gamma (0xE0/0xE1) are only latched during the SLPOUT →
     * DISPON init window on ST7735S variants — writes during normal
     * display-on mode are silently ignored, so changing them at runtime
     * needs a per-tube SWRESET + full init sequence. SWRESET is CS-gated,
     * so it doesn't affect the other five tubes. After reinit, s_invert_mask
     * must be re-applied since SWRESET resets INVON/INVOFF too.
     *
     * st7735_init_one() blocks for 150ms (SWRESET) + 120ms (SLPOUT) via
     * vTaskDelay while holding tube i selected — if display_task woke during
     * that window and selected/deselected a different tube, it would drive
     * tube i's CS HIGH mid-sequence and every register write after that
     * would land on a deselected bus and be ignored, leaving the panel
     * reset but never fully reinitialized. Pausing the display task for the
     * whole reinit loop gives exclusive SPI/CS ownership; it self-suspends
     * at its loop boundary, never mid-transaction (see
     * display_pause_for_spi()), and returns true immediately at boot before
     * the task exists. */
    if (!display_pause_for_spi(5000)) {
        ESP_LOGW(TAG, "profile apply: display task did not pause — deferred to next reboot");
        return;   /* s_init_profiles[] is stored; boot-time apply will latch it */
    }

    for (int i = 0; i < LCD_COUNT; i++) {
        if (!tube_changed[i]) continue;

        ESP_LOGI(TAG, "tube %d: SWRESET + reinit (profile %u)", i, s_init_profiles[i]);
        st7735_init_one(i);   /* SWRESET + full register reload; deselects_all on return */

        /* Re-apply color inversion — cleared by SWRESET. */
        select_tube(i);
        lcd_cmd((s_invert_mask & (1u << i)) ? 0x21 : 0x20);  /* INVON : INVOFF */
        deselect_all();

        /* Clear framebuffer; display task re-renders within one 200 ms tick. */
        s_bi_bypass = true;
        display_fill(i, 0x0000);
        s_bi_bypass = false;
    }

    display_unpause();

    /* Apply the profile-level GRAM window offsets for all changed tubes.
     * These are separate from user fine-tuning (s_col_offsets / s_row_offsets);
     * both layers are additive in every CASET/RASET call.
     * Update all tubes, not just tube_changed[], so that a profile applied at
     * boot (before the display task starts) correctly seeds all six values. */
    for (int i = 0; i < LCD_COUNT; i++) {
        const panel_profile_t *p = &s_panel_profiles[s_init_profiles[i]];
        s_profile_col_off[i] = p->col_off;
        s_profile_row_off[i] = p->row_off;
    }

    ESP_LOGI(TAG, "panel profiles [%u,%u,%u,%u,%u,%u] applied; "
             "profile col_off [%d,%d,%d,%d,%d,%d] row_off [%d,%d,%d,%d,%d,%d]",
             s_init_profiles[0], s_init_profiles[1], s_init_profiles[2],
             s_init_profiles[3], s_init_profiles[4], s_init_profiles[5],
             s_profile_col_off[0], s_profile_col_off[1], s_profile_col_off[2],
             s_profile_col_off[3], s_profile_col_off[4], s_profile_col_off[5],
             s_profile_row_off[0], s_profile_row_off[1], s_profile_row_off[2],
             s_profile_row_off[3], s_profile_row_off[4], s_profile_row_off[5]);
}

void display_debug_set_pwm(uint32_t freq_hz, uint8_t duty_pct)
{
    /* Clamp to safe LEDC range for 8-bit resolution.
     * LEDC_AUTO_CLK (80 MHz APB) minimum at 8-bit = 80e6/255 ≈ 314 kHz → cap at 80 kHz. */
    if (freq_hz < 1)      freq_hz = 1;
    if (freq_hz > 80000)  freq_hz = 80000;
    if (duty_pct > 100)   duty_pct = 100;

    ledc_set_freq(LEDC_LOW_SPEED_MODE, LEDC_TIMER_0, freq_hz);
    /* active-LOW: invert pct so 100 = full bright (duty=0), 0 = off (duty=255) */
    uint32_t duty = ((uint32_t)(100 - duty_pct) * 255) / 100;
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, duty);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
    ESP_LOGI(TAG, "debug PWM: %lu Hz  duty_pct=%u  register=%lu",
             (unsigned long)freq_hz, (unsigned)duty_pct, (unsigned long)duty);
}

void display_debug_restore_pwm(void)
{
    /* Restore timer frequency; the display task re-applies the correct duty
     * on its next render tick (≤200 ms) via display_set_brightness(). */
    ledc_set_freq(LEDC_LOW_SPEED_MODE, LEDC_TIMER_0, 50000);
    ESP_LOGI(TAG, "debug PWM: restored to 50 kHz (duty restored by display task)");
}

/* Open an ST7735 pixel-write window (CASET + RASET + RAMWR) and leave the
 * data/command line high so the caller can stream pixel bytes immediately.
 * ox/oy are the physical column/row start addresses in the panel's frame buffer
 * (LCD_OFFSET_X + per-tube corrections already applied by the caller). */
static inline void open_lcd_window(uint8_t ox, uint8_t oy, uint8_t w, uint8_t h)
{
    lcd_cmd(0x2A);
    uint8_t ca[] = {0, ox, 0, (uint8_t)(ox + w - 1)};
    lcd_data(ca, 4);
    lcd_cmd(0x2B);
    uint8_t ra[] = {0, oy, 0, (uint8_t)(oy + h - 1)};
    lcd_data(ra, 4);
    lcd_cmd(0x2C);
    gpio_set_level(PIN_LCD_DC, 1);
}

/* Transmit a DMA-capable (SRAM) pixel buffer — buf MUST be DMA-capable
 * (internal SRAM) — never a PSRAM pointer; the render path stages PSRAM
 * through the SRAM `chunk` buffer before sending. */
static inline void spi_tx_pixels(const void *buf, size_t len_bytes)
{
    spi_tx_sync(buf, len_bytes);
}

/* ── Screen capture (debug panel) ────────────────────────────────────────────────────────────────────────────────────────────────
 * Armed from the web server; each armed tube copies its next full-frame push (display_show_digit / display_fill / the dirty-row path hands over
 * the whole frame). Disarmed it costs one mask test per push. */
#define CAP_FRAME_BYTES  (LCD_WIDTH * LCD_HEIGHT * 2)
static uint8_t *s_cap_buf[LCD_COUNT];
static volatile uint8_t s_cap_pending;    /* armed and still waiting for a frame */
static volatile uint8_t s_cap_done;       /* frame captured */
static int64_t  s_cap_armed_us;
static portMUX_TYPE s_cap_mux = portMUX_INITIALIZER_UNLOCKED;   /* guards the buffer pointers, the masks and s_cap_readers */
static volatile uint8_t s_cap_readers;    /* web-task copies in progress (display_capture_read) */
static volatile bool s_cap_skip_fill;     /* set while the forced repaint blanks every tube, so the capture waits for the frame drawn after it */

static inline void cap_note_frame(int tube, const uint8_t *data, int w, int h)
{
    if (!(s_cap_pending & (1u << tube))) return;
    if (w != LCD_WIDTH || h != LCD_HEIGHT || !s_cap_buf[tube]) return;
    memcpy(s_cap_buf[tube], data, CAP_FRAME_BYTES);
    portENTER_CRITICAL(&s_cap_mux);
    if (s_cap_pending & (1u << tube)) {       /* still wanted (the web task may have released meanwhile) */
        s_cap_done    |= (uint8_t)(1u << tube);
        s_cap_pending &= (uint8_t)~(1u << tube);
    }
    portEXIT_CRITICAL(&s_cap_mux);
}
static inline void cap_note_fill(int tube, uint16_t color)
{
    if (s_cap_skip_fill || !(s_cap_pending & (1u << tube)) || !s_cap_buf[tube]) return;
    for (int i = 0; i < LCD_WIDTH * LCD_HEIGHT; i++) { s_cap_buf[tube][i * 2] = (uint8_t)(color >> 8); s_cap_buf[tube][i * 2 + 1] = (uint8_t)(color & 0xFF); }
    portENTER_CRITICAL(&s_cap_mux);
    if (s_cap_pending & (1u << tube)) {
        s_cap_done    |= (uint8_t)(1u << tube);
        s_cap_pending &= (uint8_t)~(1u << tube);
    }
    portEXIT_CRITICAL(&s_cap_mux);
}

void display_fill(int tube, uint16_t color)
{
    if (tube < 0 || tube >= LCD_COUNT) return;
    if (BURNIN_HELD(tube) && !s_bi_bypass) return;
    cap_note_fill(tube, color);
    select_tube(tube);
    /* Fill the whole ±BURNIN_SHIFT_MAX band in one window — solid color, so
     * simply widening the fill covers the shifted window AND every edge
     * column any glass alignment could expose (see wl_paint_edge_margin_full
     * for why the full band matters on the ST7735S replacement panels).
     * display_fill() is a state-transition/blank operation (mode switch,
     * error fallback, boot init), never called from the 20 Hz animated hot
     * path, so the extra ~4 columns here don't matter the way they did in
     * the per-frame WeatherLive/spectrum paths. */
    const int FILL_W = LCD_WIDTH + 2 * BURNIN_SHIFT_MAX;
    uint8_t ox = (uint8_t)((int)LCD_OFFSET_X - BURNIN_SHIFT_MAX + (int)s_col_offsets[tube] + (int)s_profile_col_off[tube]);
    uint8_t oy = (uint8_t)((int)LCD_OFFSET_Y                    + (int)s_row_offsets[tube] + (int)s_profile_row_off[tube]);
    open_lcd_window(ox, oy, (uint8_t)FILL_W, LCD_HEIGHT);
    uint8_t line[(LCD_WIDTH + 2 * BURNIN_SHIFT_MAX) * 2];
    for (int x = 0; x < FILL_W; x++) { line[x*2] = color>>8; line[x*2+1] = color&0xFF; }
    for (int y = 0; y < LCD_HEIGHT; y++) {
        spi_tx_sync(line, sizeof(line));
    }
    deselect_all();
}

/* Burn-in edge-margin source override.  When non-NULL, the push functions fill
 * the |shift|-px edge margin (the columns the shifted CASET window leaves
 * uncovered) from THIS buffer's edge column instead of the pushed frame's.
 * WeatherLive arms it with the smooth sky-gradient cache (wl_paint_background)
 * so a rain streak sitting on the edge column is not duplicated into a fat
 * 2–3 px band; plain image pushes leave it NULL and replicate the frame's own
 * edge column.  Consumed (cleared to NULL) by each push call. */
static const uint8_t *s_wl_edge_margin_src = NULL;

/* Apply this tube's combined brightness+gamma LUT (see rebuild_gamma_lut) to
 * one RGB565 pixel. Single definition shared by every push path so the
 * transform stays consistent — a missed copy is what made the burn-in
 * margin render lighter than adjacent gamma-corrected content once.
 * always_inline (not just "static inline", a hint gcc can ignore under -Os)
 * because this is called from ~9 sites including the busiest per-pixel loop
 * in the file — an out-of-line call/ret per pixel would be a real cost. */
static inline __attribute__((always_inline)) uint16_t wl_apply_px(uint16_t px, int tube, bool do_px)
{
    if (!do_px) return px;
    uint32_t r = (px >> 11) & 0x1Fu;
    uint32_t g = (px >>  5) & 0x3Fu;
    uint32_t b =  px        & 0x1Fu;
    r = s_gamma_lut_5bit[tube][r];
    g = s_gamma_lut_6bit[tube][g];
    b = s_gamma_lut_5bit_b[tube][b];
    return (uint16_t)((r << 11) | (g << 5) | b);
}

#define CAP_TIMEOUT_US  (120LL * 1000000LL)

/* Take the buffers out of the shared state in one step and free them, so two tasks can never free the same one. */
static void cap_detach_and_free(void)
{
    uint8_t *bufs[LCD_COUNT];
    portENTER_CRITICAL(&s_cap_mux);
    s_cap_pending = 0;
    s_cap_done = 0;
    for (int t = 0; t < LCD_COUNT; t++) { bufs[t] = s_cap_buf[t]; s_cap_buf[t] = NULL; }
    portEXIT_CRITICAL(&s_cap_mux);
    for (int t = 0; t < LCD_COUNT; t++) if (bufs[t]) heap_caps_free(bufs[t]);
}

/* Web task: stop capturing, let a copy the display task has already started finish, then free. */
void display_capture_release(void)
{
    portENTER_CRITICAL(&s_cap_mux);
    s_cap_pending = 0;
    s_cap_done = 0;
    portEXIT_CRITICAL(&s_cap_mux);
    vTaskDelay(pdMS_TO_TICKS(30));
    cap_detach_and_free();
}

/* Display task, once per tick: a capture nobody collected (page closed mid-way) gives its PSRAM back after two minutes. The display task
 * is the only writer of the frames, so it can free them directly unless the web task is in the middle of reading one. */
static void cap_timeout_tick(void)
{
    if (!(s_cap_pending | s_cap_done)) return;
    if (esp_timer_get_time() - s_cap_armed_us <= CAP_TIMEOUT_US) return;
    if (s_cap_readers) return;                 /* try again next tick */
    cap_detach_and_free();
    ESP_LOGI(TAG, "screen capture timed out - frames released");
}

bool display_capture_arm(uint8_t tube_mask)
{
    tube_mask &= (uint8_t)((1u << LCD_COUNT) - 1u);
    if (!tube_mask) return false;
    display_capture_release();
    uint8_t *bufs[LCD_COUNT] = {0};
    for (int t = 0; t < LCD_COUNT; t++) {
        if (!(tube_mask & (1u << t))) continue;
        bufs[t] = (uint8_t *)heap_caps_malloc(CAP_FRAME_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!bufs[t]) {
            for (int k = 0; k < LCD_COUNT; k++) if (bufs[k]) heap_caps_free(bufs[k]);
            return false;
        }
    }
    portENTER_CRITICAL(&s_cap_mux);
    for (int t = 0; t < LCD_COUNT; t++) s_cap_buf[t] = bufs[t];
    s_cap_armed_us = esp_timer_get_time();
    s_cap_done = 0;
    s_cap_pending = tube_mask;
    portEXIT_CRITICAL(&s_cap_mux);
    display_invalidate();                     /* every tube pushes a full frame on the next tick */
    return true;
}

uint8_t display_capture_done_mask(void)
{
    return s_cap_done;                        /* the two-minute timeout runs in the display task (cap_timeout_tick) */
}

bool display_capture_read(int tube, uint8_t *out, bool as_sent)
{
    if (tube < 0 || tube >= LCD_COUNT || !out) return false;
    portENTER_CRITICAL(&s_cap_mux);
    const uint8_t *src = (s_cap_done & (1u << tube)) ? s_cap_buf[tube] : NULL;
    if (src) s_cap_readers++;                 /* holds off the display task's timeout while this copy runs */
    portEXIT_CRITICAL(&s_cap_mux);
    if (!src) return false;
    if (!as_sent) {
        memcpy(out, src, CAP_FRAME_BYTES);
    } else {
        const bool lut = s_gamma_lut_active[tube];
        for (int i = 0; i < LCD_WIDTH * LCD_HEIGHT; i++) {
            uint16_t px = (uint16_t)(((uint16_t)src[i * 2] << 8) | src[i * 2 + 1]);
            px = wl_apply_px(px, tube, lut);
            out[i * 2] = (uint8_t)(px >> 8); out[i * 2 + 1] = (uint8_t)(px & 0xFF);
        }
    }
    portENTER_CRITICAL(&s_cap_mux);
    s_cap_readers--;
    portEXIT_CRITICAL(&s_cap_mux);
    return true;
}

/* Paint the burn-in edge BANDS — every GRAM column the shifted CASET window
 * can leave exposed on either side across the full shift range
 * (±BURNIN_SHIFT_MAX), refreshed from marg_src's edge columns with this
 * tube's brightness/gamma applied to match the main blit.
 *
 * Paints the FULL band, not just the |shift| columns at the nominal edge,
 * because ST7735S replacement panels' glass alignment varies (that's why
 * per-profile column offsets exist) — any visible column outside the
 * painted area keeps stale content, showing as a persistent bright line
 * that tracks the hourly shift. Painting [base-MAX, base+s) and
 * [base+s+80, base+80+MAX) makes this independent of true glass alignment;
 * off-glass GRAM writes are harmless.
 *
 * Expensive — up to 2 extra SPI window-opens + full-height transmits per
 * call. Use only at low-frequency correctness points (first frame, a shift
 * change), not the per-tick animated hot path — see
 * wl_paint_edge_margin_narrow for that. */
static void wl_paint_edge_margin_full(int tube, const uint8_t *marg_src,
                                      uint8_t oy, int h, bool do_px)
{
    int base = (int)LCD_OFFSET_X + (int)s_col_offsets[tube] + (int)s_profile_col_off[tube];
    int s    = (int)s_burnin_shift_x;

    const struct { int x0, w, edge_col; } band[2] = {
        { base - BURNIN_SHIFT_MAX,  s + BURNIN_SHIFT_MAX, 0 },             /* left  */
        { base + s + LCD_WIDTH,     BURNIN_SHIFT_MAX - s, LCD_WIDTH - 1 }, /* right */
    };
    uint8_t margbuf[(2 * BURNIN_SHIFT_MAX) * LCD_HEIGHT * 2];   /* ≤ 4 cols */

    for (int b = 0; b < 2; b++) {
        int w = band[b].w;
        if (w <= 0 || band[b].x0 < 0) continue;
        for (int r = 0; r < h; r++) {
            const uint8_t *src = marg_src + (r * LCD_WIDTH + band[b].edge_col) * 2;
            uint16_t px = ((uint16_t)src[0] << 8) | src[1];
            if (do_px) px = wl_apply_px(px, tube, do_px);
            uint8_t hi = (uint8_t)(px >> 8), lo = (uint8_t)(px & 0xFF);
            uint8_t *dst = margbuf + r * w * 2;
            for (int c = 0; c < w; c++) { dst[c*2] = hi; dst[c*2+1] = lo; }
        }
        open_lcd_window((uint8_t)band[b].x0, oy, (uint8_t)w, (uint8_t)h);
        spi_tx_pixels(margbuf, (size_t)(w * h * 2));
    }
}

/* Cheap per-frame margin refresh — paints ONLY the |shift| columns at the
 * single edge the CURRENT shift nominally exposes (the original, pre-full-
 * band behaviour), replicating marg_src's own edge column there so the
 * sliver stays in sync with the animated sky every tick.  Zero cost at
 * shift=0 (the common case — 1 of every 5 hours). This is what runs from
 * the animated hot path (display_show_digit_dirty, render_spectrum); the
 * wider wl_paint_edge_margin_full() only needs to run once per shift change
 * (see s_wl_prev_shift — a shift change already forces a full re-push) to
 * cover the ST7735S glass-misalignment case, not every frame in between. */
static void wl_paint_edge_margin_narrow(int tube, const uint8_t *marg_src,
                                        uint8_t oy, int h, bool do_px)
{
    int shift = (int)s_burnin_shift_x;
    int marg  = (shift >= 0) ? shift : -shift;
    if (marg <= 0) return;
    int edge_col   = (shift > 0) ? 0 : (LCD_WIDTH - 1);
    uint8_t marg_ox = (uint8_t)((int)LCD_OFFSET_X + (int)s_col_offsets[tube] + (int)s_profile_col_off[tube]
                                + ((shift > 0) ? 0 : (LCD_WIDTH - marg)));
    uint8_t margbuf[BURNIN_SHIFT_MAX * LCD_HEIGHT * 2];
    for (int r = 0; r < h; r++) {
        const uint8_t *src = marg_src + (r * LCD_WIDTH + edge_col) * 2;
        uint16_t px = ((uint16_t)src[0] << 8) | src[1];
        if (do_px) px = wl_apply_px(px, tube, do_px);
        uint8_t hi = (uint8_t)(px >> 8), lo = (uint8_t)(px & 0xFF);
        uint8_t *dst = margbuf + r * marg * 2;
        for (int c = 0; c < marg; c++) { dst[c*2] = hi; dst[c*2+1] = lo; }
    }
    open_lcd_window(marg_ox, oy, (uint8_t)marg, (uint8_t)h);
    spi_tx_pixels(margbuf, (size_t)(marg * h * 2));
}

/* Paint the 4-row red firmware-update indicator at the physical bottom of the
 * address window (oy + h - 4 .. oy + h - 1).  Tube must already be selected;
 * the SPI device stays selected so we just reissue CASET/RASET/RAMWR. */
static void stamp_update_indicator_bottom(uint8_t ox, uint8_t oy, int w, int h)
{
    uint8_t ca[] = {0, ox, 0, (uint8_t)(ox + w - 1)};
    lcd_cmd(0x2A); lcd_data(ca, 4);
    uint8_t ra[] = {0, (uint8_t)(oy + h - 4), 0, (uint8_t)(oy + h - 1)};
    lcd_cmd(0x2B); lcd_data(ra, 4);
    lcd_cmd(0x2C);
    gpio_set_level(PIN_LCD_DC, 1);
    uint8_t redline[LCD_WIDTH * 2];
    for (int x = 0; x < w; x++) { redline[x*2] = 0xF8; redline[x*2+1] = 0x00; }
    for (int row = 0; row < 4; row++) {
        spi_tx_sync(redline, (size_t)(w * 2));
    }
}

void display_show_digit(int tube, const uint8_t *data, int w, int h)
{
    if (tube < 0 || tube >= LCD_COUNT || !data) return;

    /* Consume any sky-cache margin source armed by wl_paint_background; NULL →
     * replicate the frame's own edge column (plain images). */
    const uint8_t *marg_src = s_wl_edge_margin_src ? s_wl_edge_margin_src : data;
    s_wl_edge_margin_src = NULL;
    if (BURNIN_HELD(tube) && !s_bi_bypass) return;
    cap_note_frame(tube, data, w, h);

    select_tube(tube);
    uint8_t ox = (uint8_t)((int)LCD_OFFSET_X + (int)s_burnin_shift_x + (int)s_col_offsets[tube] + (int)s_profile_col_off[tube]);
    uint8_t oy = (uint8_t)((int)LCD_OFFSET_Y                          + (int)s_row_offsets[tube] + (int)s_profile_row_off[tube]);
    open_lcd_window(ox, oy, (uint8_t)w, (uint8_t)h);
    /* `data` may be in PSRAM; ESP32 SPI DMA cannot access PSRAM directly.
     * Copy DISP_CHUNK_ROWS rows at a time into a stack SRAM chunk buffer,
     * optionally apply per-tube brightness/gamma per-pixel (integer math),
     * then send via polling transmit.  8 rows reduces transaction count
     * 160→20 per tube, cutting per-transaction overhead by ~8×. */
    uint8_t chunk[LCD_WIDTH * 2 * DISP_CHUNK_ROWS];  /* 1280 B — always SRAM */
    bool    do_px     = s_gamma_lut_active[tube];    /* brightness+gamma combined LUT */

    for (int y = 0; y < h; y += DISP_CHUNK_ROWS) {
        int rows = (y + DISP_CHUNK_ROWS <= h) ? DISP_CHUNK_ROWS : h - y;
        memcpy(chunk, data + y * w * 2, (size_t)(rows * w * 2));
        if (do_px) {
            int npx = rows * w;
            for (int j = 0; j < npx; j++) {
                uint16_t px = ((uint16_t)chunk[j * 2] << 8) | chunk[j * 2 + 1];
                px = wl_apply_px(px, tube, do_px);
                chunk[j * 2]     = (uint8_t)(px >> 8);
                chunk[j * 2 + 1] = (uint8_t)(px & 0xFF);
            }
        }
        spi_tx_pixels(chunk, (size_t)(rows * w * 2));
    }

    /* Refresh the burn-in edge bands on BOTH sides of the shifted window so
     * every potentially-visible edge column shows this frame's sky rather
     * than a stale sliver — regardless of the panel's true glass alignment
     * (see wl_paint_edge_margin_full).  This path is display_show_digit()
     * itself — the full/non-dirty push, called at most once per digit change
     * (≤1/s) or at a shift-change fallback, never the 20 Hz animated hot
     * path — so the extra cost of the wide paint is fine here. */
    if (w == LCD_WIDTH && h <= LCD_HEIGHT)
        wl_paint_edge_margin_full(tube, marg_src, oy, h, do_px);

    /* Firmware-update indicator: 4-row red bar at the physical bottom of tube 5. */
    if (tube == LCD_COUNT - 1 && s_update_indicator)
        stamp_update_indicator_bottom(ox, oy, w, h);

    deselect_all();
}

/* ── Update indicator API ────────────────────────────────────────────
 * Called by the web-server task via POST /api/update_notify.
 * s_update_indicator is declared near the top of this file so that
 * display_show_digit() (which runs in the display task) can read it. */
void display_set_update_indicator(bool active)
{
    s_update_indicator = active;
}

/* ── Mode-rotation pause API ───────────────────────────────────────────
 * Called by the web-server task via POST /api/rotation_pause. Runtime-only
 * (see s_rotation_pause_until_us above) — pausing/resuming here never
 * touches config_mgr or flash.
 *   paused == false            -> resume immediately (clears any pause)
 *   paused == true, duration_s == 0  -> pause indefinitely, until resumed
 *   paused == true, duration_s  > 0  -> pause for this many seconds, then
 *                                       auto-resume on its own */
void display_set_rotation_paused(bool paused, uint32_t duration_s)
{
    if (!paused)
        rotation_pause_set_until_us(0);
    else if (duration_s == 0)
        rotation_pause_set_until_us(INT64_MAX);
    else
        rotation_pause_set_until_us(esp_timer_get_time() + (int64_t)duration_s * 1000000LL);
}

/* Auto-clears an expired timed pause the moment it's checked — the display
 * task calls this every tick, so an expired pause is cleared (and rotation
 * resumes) within one tick of its deadline without any separate timer. */
bool display_rotation_is_paused(void)
{
    int64_t until = rotation_pause_until_us();
    if (until == 0) return false;
    if (until != INT64_MAX && esp_timer_get_time() >= until) {
        rotation_pause_set_until_us(0);
        return false;
    }
    return true;
}

/* For status reporting (POST /api/status): 0 = not paused, -1 = paused
 * indefinitely, N = seconds remaining until auto-resume. */
int32_t display_rotation_pause_remaining_s(void)
{
    int64_t until = rotation_pause_until_us();
    if (until == 0) return 0;
    if (until == INT64_MAX) return -1;
    int64_t rem_us = until - esp_timer_get_time();
    return rem_us > 0 ? (int32_t)(rem_us / 1000000) : 0;
}

/* ── Anti burn-in API ────────────────────────────────────────────────
 * display_set_burnin_mask() — select which tubes enter color-cycle mode.
 * mask bit N = tube N.  0x3F = all six tubes.  0x00 = restore all.
 * duration_s: 0 = run until manually stopped; otherwise auto-clears after
 *             that many seconds (use 3600/7200/10800/14400 for 1–4 h).     */
void display_set_burnin_mask(uint8_t mask, uint32_t duration_s)
{
    /* Take mutex so the two-field compound write is never observed as torn
     * by the display task's expiry check running on the other core. */
    if (s_timer_mutex) xSemaphoreTake(s_timer_mutex, portMAX_DELAY);
    s_burnin_mask   = mask & 0x3F;
    s_testpat_id    = 0;
    s_burnin_end_us = (mask && duration_s)
                    ? esp_timer_get_time() + (int64_t)duration_s * 1000000LL : 0;
    if (s_timer_mutex) xSemaphoreGive(s_timer_mutex);
    ESP_LOGI(TAG, "burn-in mask: 0x%02X  duration: %s",
             (unsigned)s_burnin_mask,
             duration_s ? "timed" : "manual");
}

bool display_start_burnin_if_idle(uint8_t mask, uint32_t duration_s)
{
    /* Check and set under one mutex hold so a scheduled session firing on
     * the display task in between can't be overwritten. */
    bool started = false;
    if (s_timer_mutex) xSemaphoreTake(s_timer_mutex, portMAX_DELAY);
    if (!s_burnin_mask && !s_snow_mask && (mask & 0x3F)) {
        s_burnin_mask   = mask & 0x3F;
        s_testpat_id    = 0;
        s_burnin_end_us = duration_s
                        ? esp_timer_get_time() + (int64_t)duration_s * 1000000LL : 0;
        started = true;
    }
    if (s_timer_mutex) xSemaphoreGive(s_timer_mutex);
    if (started)
        ESP_LOGI(TAG, "burn-in mask: 0x%02X  duration: %lus (start-if-idle)",
                 (unsigned)(mask & 0x3F), (unsigned long)duration_s);
    else
        ESP_LOGI(TAG, "burn-in start-if-idle skipped: session already active");
    return started;
}

bool display_burnin_status(uint32_t *remaining_s)
{
    bool active = false;
    int64_t end_us = 0;
    if (s_timer_mutex) xSemaphoreTake(s_timer_mutex, portMAX_DELAY);
    if (s_burnin_mask) { active = true; end_us = s_burnin_end_us; }
    if (s_snow_mask) {
        /* Either one untimed → the whole thing is untimed (0). */
        end_us = (active && (end_us == 0 || s_snow_end_us == 0)) ? 0
               : (s_snow_end_us > end_us ? s_snow_end_us : end_us);
        active = true;
    }
    if (s_timer_mutex) xSemaphoreGive(s_timer_mutex);
    if (remaining_s) {
        int64_t left = end_us ? end_us - esp_timer_get_time() : 0;
        *remaining_s = left > 0 ? (uint32_t)((left + 999999) / 1000000) : 0;
    }
    return active;
}

void display_stop_burnin(void)
{
    if (s_timer_mutex) xSemaphoreTake(s_timer_mutex, portMAX_DELAY);
    s_burnin_mask = 0;  s_burnin_end_us = 0;
    s_snow_mask   = 0;  s_snow_end_us   = 0;
    s_testpat_id  = 0;
    if (s_timer_mutex) xSemaphoreGive(s_timer_mutex);
    ESP_LOGI(TAG, "burn-in/snow stopped by request");
}

/* Fill one tube with a single frame of random RGB565 pixels — the core of
 * the static-snow burn-in.  One scan-line of random bytes is generated at a
 * time using the ESP32 hardware RNG (esp_fill_random) to keep stack usage
 * minimal (160 B) while ensuring every pixel is independently randomised.
 * The same s_burnin_shift_x hourly pixel-shift is applied to the CASET
 * window so snow co-operates with the column-drift anti-burn-in. */
static void display_fill_snow(int tube)
{
    if (tube < 0 || tube >= LCD_COUNT) return;
    select_tube(tube);
    uint8_t ox = (uint8_t)((int)LCD_OFFSET_X + (int)s_burnin_shift_x + (int)s_col_offsets[tube] + (int)s_profile_col_off[tube]);
    uint8_t oy = (uint8_t)((int)LCD_OFFSET_Y                          + (int)s_row_offsets[tube] + (int)s_profile_row_off[tube]);
    open_lcd_window(ox, oy, LCD_WIDTH, LCD_HEIGHT);
    uint8_t line[LCD_WIDTH * 2];   /* 160 B — always SRAM, within stack budget */
    for (int y = 0; y < LCD_HEIGHT; y++) {
        esp_fill_random(line, sizeof(line));
        spi_tx_sync(line, sizeof(line));
    }
    deselect_all();
}

void display_set_snow_mask(uint8_t mask, uint32_t duration_s)
{
    if (s_timer_mutex) xSemaphoreTake(s_timer_mutex, portMAX_DELAY);
    s_snow_mask   = mask & 0x3F;
    s_snow_end_us = (mask && duration_s)
                  ? esp_timer_get_time() + (int64_t)duration_s * 1000000LL : 0;
    if (s_timer_mutex) xSemaphoreGive(s_timer_mutex);
    ESP_LOGI(TAG, "snow mask: 0x%02X  duration: %s",
             (unsigned)s_snow_mask,
             duration_s ? "timed" : "manual");
}

/* Snow's counterpart to display_start_burnin_if_idle() — same check-and-set
 * under one mutex hold, so a scheduled snow session firing on the display
 * task can't silently clobber a session (either mode) a web/HA request just
 * started in between. display_set_snow_mask() itself stays unconditional,
 * for the manual/HA-triggered "just start it" callers that don't want the
 * idle check. */
bool display_start_snow_if_idle(uint8_t mask, uint32_t duration_s)
{
    bool started = false;
    if (s_timer_mutex) xSemaphoreTake(s_timer_mutex, portMAX_DELAY);
    if (!s_burnin_mask && !s_snow_mask && (mask & 0x3F)) {
        s_snow_mask   = mask & 0x3F;
        s_snow_end_us = duration_s
                      ? esp_timer_get_time() + (int64_t)duration_s * 1000000LL : 0;
        started = true;
    }
    if (s_timer_mutex) xSemaphoreGive(s_timer_mutex);
    if (started)
        ESP_LOGI(TAG, "snow mask: 0x%02X  duration: %lus (start-if-idle)",
                 (unsigned)(mask & 0x3F), (unsigned long)duration_s);
    else
        ESP_LOGI(TAG, "snow start-if-idle skipped: session already active");
    return started;
}

/* ════════════════════════════════════════════════════════════════════
 *  JPEG asset loader
 * ════════════════════════════════════════════════════════════════════ */
/* Forward declaration — flip_to_image() is defined after display_show_image()
 * but called from within it for FlipClock theme paths. */
static void flip_to_image(int tube, const uint8_t *new_buf, const char *path);

/* Allocate decode buffer from PSRAM so we don't exhaust DRAM. */
#define PSRAM_MALLOC(sz)  heap_caps_malloc((sz), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)

/* ── Calibration test screen ─────────────────────────────────────────────
 * Patterns are built as a full 80x160 frame and pushed with display_show_digit()
 * so they pass through the tube's whole correction chain (gamma, trim, gain,
 * black level, shadow lift) — that's the point: judge the settings by eye. */
static uint8_t *s_testpat_fb = NULL;   /* lazy PSRAM: only exists once the screen is used */

static void testpat_rows(uint8_t *fb, int y0, int y1, uint8_t r, uint8_t g, uint8_t b)
{
    uint16_t px = (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
    for (int y = y0; y < y1 && y < LCD_HEIGHT; y++) {
        uint8_t *row = fb + (size_t)y * LCD_WIDTH * 2;
        for (int x = 0; x < LCD_WIDTH; x++) {
            row[x * 2]     = (uint8_t)(px >> 8);
            row[x * 2 + 1] = (uint8_t)(px & 0xFF);
        }
    }
}

static void testpat_paint(int tube, uint8_t id)
{
    if (!s_testpat_fb) s_testpat_fb = PSRAM_MALLOC((size_t)LCD_WIDTH * LCD_HEIGHT * 2);
    uint8_t *fb = s_testpat_fb;
    if (!fb) return;
    memset(fb, 0, (size_t)LCD_WIDTH * LCD_HEIGHT * 2);

    switch (id) {
    case 1:   /* grey ramp: 16 bands, black -> white */
        for (int i = 0; i < 16; i++) {
            uint8_t v = (uint8_t)(i * 255 / 15);
            testpat_rows(fb, i * 10, i * 10 + 10, v, v, v);
        }
        break;
    case 2: { /* orange "digit" color, then the same orange at falling levels, then black */
        const uint8_t oc_r = 255, oc_g = 128, oc_b = 16;
        static const uint8_t pct[5] = { 40, 25, 15, 8, 4 };
        testpat_rows(fb, 0, 40, oc_r, oc_g, oc_b);
        for (int i = 0; i < 5; i++) {
            int y = 40 + i * 20;
            testpat_rows(fb, y, y + 20,
                         (uint8_t)(oc_r * pct[i] / 100), (uint8_t)(oc_g * pct[i] / 100),
                         (uint8_t)(oc_b * pct[i] / 100));
        }
        break;   /* last 20 rows stay black for reference */
    }
    case 3: { /* white, R, G, B, Y, C, M, 50 % grey */
        static const uint8_t bars[8][3] = {
            {255,255,255}, {255,0,0}, {0,255,0}, {0,0,255},
            {255,255,0}, {0,255,255}, {255,0,255}, {128,128,128} };
        for (int i = 0; i < 8; i++)
            testpat_rows(fb, i * 20, i * 20 + 20, bars[i][0], bars[i][1], bars[i][2]);
        break;
    }
    default:  /* 4: full white */
        testpat_rows(fb, 0, LCD_HEIGHT, 255, 255, 255);
        break;
    }
    s_bi_bypass = true;
    display_show_digit(tube, fb, LCD_WIDTH, LCD_HEIGHT);
    s_bi_bypass = false;
}

bool display_start_test_pattern(uint8_t mask, uint32_t duration_s, uint8_t pattern)
{
    bool ok = true;
    if (s_timer_mutex) xSemaphoreTake(s_timer_mutex, portMAX_DELAY);
    if (!(mask & 0x3F) || pattern == 0) {
        if (s_testpat_id) { s_burnin_mask = 0; s_burnin_end_us = 0; }
        s_testpat_id = 0;
    } else if ((s_burnin_mask && !s_testpat_id) || s_snow_mask) {
        ok = false;   /* a real burn-in/snow session is running — don't clobber it */
    } else {
        s_testpat_id    = pattern > 4 ? 4 : pattern;   /* before the mask, so no tick sees the mask without it */
        s_burnin_end_us = duration_s ? esp_timer_get_time() + (int64_t)duration_s * 1000000LL : 0;
        s_burnin_mask   = mask & 0x3F;
    }
    if (s_timer_mutex) xSemaphoreGive(s_timer_mutex);
    return ok;
}

bool display_test_pattern_active(void)
{
    return s_testpat_id != 0 && s_burnin_mask != 0;
}

/* TJpgDec workspace: ~3100 bytes for JD_FASTDECODE=0 – round up with margin. */
#define JPEG_WORK_BUF_SIZE   3200

/* Upper bound on a single JPEG asset read from LittleFS.  Files larger than
 * this are almost certainly corrupt or wrongly-placed; reject before malloc. */
#define MAX_JPEG_FILE_SIZE  200000

/* Display task tick periods and stack size. */
#define DISPLAY_TICK_MS_FAST    50   /* fast animated modes — 20 Hz */
#define DISPLAY_TICK_MS_SPECTRUM 20  /* spectrum mode — 50 Hz: only the bar segments that changed are redrawn (see render_spectrum) */
#define DISPLAY_TICK_MS_MED    100   /* WeatherLive sky w/o precip — 10 Hz */
#define DISPLAY_TICK_MS_SLOW   200   /* all other modes — 5 Hz */

/* Backlight brightness ramp durations — see the brt_ramp_* block for why.
 * BOOT_BRT_RAMP_MS was 1500 originally; doubled to smooth the power-on glow
 * out further (still a snap by NIGHT_BRT_RAMP_MS's standard, just less of one). */
#define BOOT_BRT_RAMP_MS  3000
#define NIGHT_BRT_RAMP_MS 45000

/* Hidden-debug-panel runtime override for animated WeatherLive's tick rate —
 * lets the FAST/MED split above be replaced with one experimental rate
 * (5-40 Hz) without a rebuild, to explore fluidity beyond the default 20 Hz
 * ceiling once real hardware measurements are in. 0 = disabled (use the
 * constants above unchanged). Deliberately does NOT affect Spectrum mode,
 * whose 20 Hz is synced to the LED task / WS2812 audible-noise threshold,
 * not display fluidity. Runtime only — NOT persisted, resets on reboot,
 * same convention as /api/debug/loglevel. See display_task's tick_ms
 * selection below for where this is applied. */
static volatile int s_debug_wl_fps = 0;

void display_set_debug_wl_fps(int fps)
{
    if (fps != 0 && (fps < 5 || fps > 40)) return;   /* reject out-of-range, keep prior value */
    s_debug_wl_fps = fps;
    if (fps) ESP_LOGW(TAG, "debug WeatherLive FPS override: %d Hz", fps);
    else     ESP_LOGW(TAG, "debug WeatherLive FPS override: disabled (using default FAST/MED rates)");
}

/* Weather panel indices — weather_panel local in display_task. */
#define WEATHER_PANEL_TEMP  0   /* temperature + icon */
#define WEATHER_PANEL_HUM   1   /* humidity */
#define WEATHER_PANEL_SUN   2   /* sunrise + sunset times */
#define WEATHER_PANEL_WIND  3   /* wind speed — procedural glyph + digits + unit */
#define WEATHER_PANEL_HILO  4   /* daily Hi / Lo — internal HI→LO sub-rotation */
#define WEATHER_PANEL_INTMP 5   /* indoor temperature (SHT30) — mirrors TEMP */
#define WEATHER_PANEL_INHUM 6   /* indoor humidity (SHT30) — mirrors HUM */
#define WEATHER_PANEL_RAIN  7   /* next 24 h rain / snow outlook — one bar chart across all six tubes */
#define WEATHER_PANEL_STATION 8 /* pressure + trend, wind direction + gust, rain today — three views of six tubes each */
#define WEATHER_STATION_VIEWS 3
/* How many screens a weather page steps through before the rotation moves on (the phase counter, hilo_phase, counts them). */
static inline int wx_phases(const nextube_config_t *cfg, int panel)
{
    if (panel == WEATHER_PANEL_STATION) return WEATHER_STATION_VIEWS;
    if (panel == WEATHER_PANEL_HILO || (panel == WEATHER_PANEL_SUN && cfg->weather_sun_split)) return 2;
    return 1;
}
/* Stack: config snapshot (~1900 B, moved to static cfg_snap in display_task
 * so it's off the stack) + JPEG decode call chain. 8 KB was too tight — the
 * panic handler couldn't print a backtrace. Measured peak across
 * WeatherLive, JPEG-asset themes, AP-PIN, Spectrum, and DotMatrix: 5704 B —
 * 12288 keeps a real ~53% margin over that while freeing 4096 B vs 16384. */
#define DISPLAY_STACK_SIZE   12288

/* ── Theme error tracking ────────────────────────────────────────────────
 * Holds the path of the last image that failed to decode (e.g. wrong size,
 * truncated JPEG).  Exposed via display_get_theme_error() → api/status →
 * web UI banner.  Cleared automatically when the theme changes. */
/* Buffer: IMG_CACHE_PATH_MAX (320) + " (65535x65535 decoded, need 80x160)" (~36) + NUL */
static char s_theme_error[384] = {0};

const char *display_get_theme_error(void)
{
    return s_theme_error[0] ? s_theme_error : NULL;
}

/* ── Image decode cache ─────────────────────────────────────────────────
 * LRU cache of decoded RGB565 frames in PSRAM.  Eliminates re-reading from
 * SPIFFS and re-decoding JPEG for images that have not changed since the
 * previous render tick (e.g. clock digits that stay the same, weather icon).
 *
 * Each slot permanently owns a 25 600-byte PSRAM output buffer — no malloc
 * on cache hit, no fragmentation from eviction.  Total PSRAM for the cache:
 *   IMG_CACHE_ENTRIES × 25 600 B = 512 KB  (affordable on 8 MB PSRAM)
 *
 * Access is single-threaded (display task only) so no mutex is needed. */
#define IMG_CACHE_ENTRIES  20
#define IMG_CACHE_PATH_MAX 320

typedef struct {
    char     path[IMG_CACHE_PATH_MAX]; /* SPIFFS path key (no "/spiffs" prefix) */
    uint8_t *data;      /* permanently owned PSRAM RGB565 buffer, or NULL       */
    int      w, h;      /* decoded image dimensions                              */
    uint32_t used_at;   /* monotonic stamp; higher = more recently used         */
} img_cache_entry_t;

static img_cache_entry_t s_img_cache[IMG_CACHE_ENTRIES]; /* zero-init at startup */
static uint32_t          s_cache_clock = 0;

/* Pre-allocated buffers reused across every JPEG decode (avoids per-call
 * malloc/free churn on the PSRAM allocator). */
static uint8_t *s_jpeg_work_buf  = NULL;   /* JPEG_WORK_BUF_SIZE bytes (PSRAM) */
static uint8_t *s_flip_frame_buf = NULL;   /* FLIP_FRAME_BYTES bytes (PSRAM)   */

/* Forward-declared here so img_cache_flush() (below) can invalidate the memo
 * without requiring the full definition to appear first.  Defined near
 * ht_sample_theme_color() further down in this file. */
static char     s_theme_color_memo_theme[32];
static uint16_t s_theme_color_memo_color;
static bool     s_theme_color_memo_light;   /* light background → a dark "ink" color */

/* Evict all cache entries (called on theme change so stale paths age out). */
static void img_cache_flush(void)
{
    for (int i = 0; i < IMG_CACHE_ENTRIES; i++) {
        s_img_cache[i].path[0] = '\0';
        s_img_cache[i].used_at = 0;
        /* Retain the data allocation — it will be overwritten on next use. */
    }
    s_cache_clock = 0;
    /* Invalidate the theme-color memo: '1.jpg' has been evicted so the
     * cached color no longer matches the new theme. */
    s_theme_color_memo_theme[0] = '\0';
    ESP_LOGI(TAG, "Image cache flushed");
}

/* ── img_cache_get ──────────────────────────────────────────────────────
 * Return a pointer to the decoded RGB565 frame for `path`.
 * On cache hit : stamp the entry as most-recently used and return immediately.
 * On cache miss: decode from SPIFFS into the LRU slot and return the pointer.
 * Returns NULL on decode failure; caller should display_fill(tube, 0x0000).
 * The returned pointer is valid until the next img_cache_flush() call or
 * until the same slot is evicted.  Callers must NOT free() the pointer. */
static const uint8_t *img_cache_get(const char *path, int *w_out, int *h_out)
{
    /* WeatherLive ships no JPEG assets.  display_show_image() already renders
     * those procedurally, but several callers hit the cache DIRECTLY for theme
     * metadata (theme-color sampling, blank.jpg backgrounds, FlipClock priming,
     * the colon diff box).  Return "absent" silently for any WeatherLive theme
     * path so those callers take their NULL/black fallback without flooding the
     * log with "Image not found" for every #.jpg / blank.jpg every frame. */
    if (strstr(path, "/themes/WeatherLive")) {
        if (w_out) *w_out = 0;
        if (h_out) *h_out = 0;
        return NULL;
    }
    /* "DotMatrix" ships no JPEG assets either, for the same reason — same
     * silent-absent treatment so its many indirect img_cache_get() callers
     * (ht_sample_theme_color's Numbers/0.jpg sampling, seed_fb_blank/
     * cx_load_text_bg's blank.jpg, colon_box_compute, flip_prime_blank, …)
     * take their NULL/black fallback without flooding the log. */
    if (strstr(path, "/themes/DotMatrix/")) {
        if (w_out) *w_out = 0;
        if (h_out) *h_out = 0;
        return NULL;
    }
    /* "Segments" ships no JPEG assets either — same silent-absent treatment. */
    if (strstr(path, "/themes/Segments/")) {
        if (w_out) *w_out = 0;
        if (h_out) *h_out = 0;
        return NULL;
    }

    /* ── Cache lookup ── */
    for (int i = 0; i < IMG_CACHE_ENTRIES; i++) {
        if (s_img_cache[i].data &&
            strncmp(s_img_cache[i].path, path, IMG_CACHE_PATH_MAX - 1) == 0) {
            s_img_cache[i].used_at = ++s_cache_clock;
            if (w_out) *w_out = s_img_cache[i].w;
            if (h_out) *h_out = s_img_cache[i].h;
            return s_img_cache[i].data;
        }
    }

    /* ── Cache miss: choose slot (prefer empty, then LRU) ── */
    int slot = 0;
    for (int i = 0; i < IMG_CACHE_ENTRIES; i++) {
        if (!s_img_cache[i].data) { slot = i; break; }
        if (s_img_cache[i].used_at < s_img_cache[slot].used_at) slot = i;
    }

    /* ── Decode from SPIFFS ── */
    char full[IMG_CACHE_PATH_MAX + 7];
    snprintf(full, sizeof(full), "/spiffs%s", path);
    FILE *f = fopen(full, "rb");
    if (!f) { ESP_LOGW(TAG, "Image not found: %s", full); return NULL; }

    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > MAX_JPEG_FILE_SIZE) {
        ESP_LOGW(TAG, "Image skipped: %s is %ld bytes (limit %d)", full, sz, MAX_JPEG_FILE_SIZE);
        fclose(f); return NULL;
    }

    uint8_t *jpeg_buf = PSRAM_MALLOC(sz);
    if (!jpeg_buf) { ESP_LOGW(TAG, "Image skipped, out of memory: %s", full); fclose(f); return NULL; }
    if (fread(jpeg_buf, 1, (size_t)sz, f) != (size_t)sz) {
        ESP_LOGW(TAG, "Truncated read: %s", full);
        fclose(f); free(jpeg_buf); return NULL;
    }
    fclose(f);

    /* Allocate output buffer on first use of this slot (kept forever). */
    if (!s_img_cache[slot].data) {
        s_img_cache[slot].data = PSRAM_MALLOC(LCD_WIDTH * LCD_HEIGHT * 2);
        if (!s_img_cache[slot].data) { ESP_LOGW(TAG, "Image skipped, out of memory: %s", full); free(jpeg_buf); return NULL; }
    }

    /* Ensure the work buffer is available (pre-allocated at init; lazy fallback). */
    if (!s_jpeg_work_buf)
        s_jpeg_work_buf = PSRAM_MALLOC(JPEG_WORK_BUF_SIZE);
    if (!s_jpeg_work_buf) { ESP_LOGW(TAG, "Image skipped, out of memory: %s", full); free(jpeg_buf); return NULL; }

    esp_jpeg_image_cfg_t dec_cfg = {0};
    dec_cfg.indata                       = jpeg_buf;
    dec_cfg.indata_size                  = (uint32_t)sz;
    dec_cfg.outbuf                       = s_img_cache[slot].data;
    dec_cfg.outbuf_size                  = LCD_WIDTH * LCD_HEIGHT * 2;
    dec_cfg.out_format                   = JPEG_IMAGE_FORMAT_RGB565;
    dec_cfg.out_scale                    = JPEG_IMAGE_SCALE_0;
    dec_cfg.flags.swap_color_bytes       = 1;   /* big-endian bytes for ST7735 */
    dec_cfg.advanced.working_buffer      = s_jpeg_work_buf;
    dec_cfg.advanced.working_buffer_size = JPEG_WORK_BUF_SIZE;

    esp_jpeg_image_output_t out_img = {0};
    esp_err_t err = esp_jpeg_decode(&dec_cfg, &out_img);
    /* A failed decode leaves out_img empty, so read the size from the header instead; it only understands baseline JPEGs, which also tells
     * a progressive / CMYK / damaged file apart from one that is simply too big. Must run before the file buffer is freed. */
    esp_jpeg_image_output_t info = {0};
    bool have_info = (err != ESP_OK) && esp_jpeg_get_image_info(&dec_cfg, &info) == ESP_OK;
    free(jpeg_buf);

    if (err != ESP_OK) {
        char why[96];
        if (!have_info)
            snprintf(why, sizeof(why), "not a baseline JPEG (progressive, CMYK or damaged)");
        else if (info.width > LCD_WIDTH || info.height > LCD_HEIGHT)
            snprintf(why, sizeof(why), "%ux%u is larger than the %dx%d tube", (unsigned)info.width, (unsigned)info.height, LCD_WIDTH, LCD_HEIGHT);
        else
            snprintf(why, sizeof(why), "decode error, %ux%u", (unsigned)info.width, (unsigned)info.height);
        ESP_LOGW(TAG, "JPEG decode failed (err=%d): %s: %s", err, full, why);
        /* Record for the web UI banner — strip the /spiffs prefix for brevity */
        const char *rel = (strncmp(full, "/spiffs", 7) == 0) ? full + 7 : full;
        snprintf(s_theme_error, sizeof(s_theme_error), "%.280s (%s)", rel, why);
        s_img_cache[slot].path[0] = '\0';   /* slot reusable; data buffer kept for next decode */
        return NULL;
    }

    strncpy(s_img_cache[slot].path, path, IMG_CACHE_PATH_MAX - 1);
    s_img_cache[slot].path[IMG_CACHE_PATH_MAX - 1] = '\0';
    s_img_cache[slot].w       = (int)out_img.width;
    s_img_cache[slot].h       = (int)out_img.height;
    s_img_cache[slot].used_at = ++s_cache_clock;
    if (w_out) *w_out = s_img_cache[slot].w;
    if (h_out) *h_out = s_img_cache[slot].h;
    return s_img_cache[slot].data;
}

/* Defined later (with the WeatherLive renderer): draws a theme asset
 * procedurally over black when the active theme ships no JPEG assets. */
static void wl_render_asset(int tube, const char *path);
/* Defined later (near wl_render_asset): the "DotMatrix" theme's analogous
 * procedural asset dispatcher — same idea, different (dot-matrix) glyphs. */
static void dm_render_asset(int tube, const char *path);
/* Defined later (with the Segments font block): the "Segments" theme's
 * analogous procedural asset dispatcher — 16-segment glyphs instead. */
static void seg_render_asset(int tube, const char *path);
/* Defined later (with the DotMatrix font block): auto-sizing multi-char
 * dot-matrix label, used by wl_text()'s dm branch. */
static void dm_draw_text(uint8_t *fb, int cx, int cy, const char *str,
                          int on_r, int on_g, int on_b, int off_r, int off_g, int off_b);
/* Defined later (with the DotMatrix font block): sunrise/sunset "HH:MM"
 * string drawn with the dedicated small "quarter panel" digit glyphs. */
static void dm_draw_hhmm(uint8_t *fb, int cx, int cy, const char *str, int cell, int gap,
                          int on_r, int on_g, int on_b, int off_r, int off_g, int off_b);
/* Defined later (with the DotMatrix font block): draws one glyph's 7x14
 * grid, used directly by render_cx_panel()'s sunrise/sunset arrows as well
 * as internally by dm_render_asset()/dm_draw_text_at(). */
static void dm_draw_glyph(uint8_t *fb, int cx, int cy, int cp, int cell, int gap,
                           bool clip_edges,
                           int on_r, int on_g, int on_b, int off_r, int off_g, int off_b);
/* Defined later (with the DotMatrix font block): tiles the whole 80x160
 * canvas with off-color cells at the given pitch, so every element drawn
 * on top (icons, text) at that same pitch shares one continuous dot grid
 * instead of floating on black at a mismatched density. */
static void dm_paint_grid_bg(uint8_t *fb, int cell, int gap, int off_r, int off_g, int off_b);
/* Defined later (with the DotMatrix font block): the pitch (2 or 1)
 * dm_draw_text() would auto-pick for `str` on its own — exposed so a
 * caller compositing several text elements (or text + an icon) into one
 * tube can compute each element's own required pitch and use the smallest
 * for all of them, rather than letting each pick independently. */
static int dm_fit_cell(const char *str);
/* Defined later (with the DotMatrix font block): like dm_draw_text() but
 * with an explicit pitch instead of auto-sizing per call — for the same
 * multi-element-sharing-one-tube case dm_fit_cell() is for. */
static void dm_draw_text_p(uint8_t *fb, int cx, int cy, const char *str, int cell,
                            int on_r, int on_g, int on_b, int off_r, int off_g, int off_b);
/* Defined later (with the DotMatrix font block): "on-only" counterparts to
 * dm_draw_glyph()/dm_draw_text_p()/dm_draw_text() — paint just the
 * on-color cells (off cells left untouched) with positions snapped to the
 * pitch grid, for use over a dm_paint_grid_bg() backdrop instead of
 * redundantly repainting the same off-color the background already shows. */
static void dm_draw_glyph_on(uint8_t *fb, int cx, int cy, int cp, int cell, int gap,
                              bool clip_edges, int on_r, int on_g, int on_b);
static void dm_draw_text_p_on(uint8_t *fb, int cx, int cy, const char *str, int cell,
                               int on_r, int on_g, int on_b);
static void dm_draw_text_on(uint8_t *fb, int cx, int cy, const char *str, int on_r, int on_g, int on_b);
/* Defined later (with the DotMatrix font block): like dm_draw_glyph_on()
 * but subdivides each of the glyph's 7x14 cells into a `scale` x `scale`
 * block of dots at the given (cell, gap) pitch, so a large icon (e.g. the
 * wind/humidity icons in a tube whose shared text pitch is much smaller)
 * keeps its own bigger footprint instead of shrinking to match. */
static void dm_draw_glyph_on_scaled(uint8_t *fb, int cx, int cy, int cp,
                                     int cell, int gap, int scale,
                                     bool clip_edges, int on_r, int on_g, int on_b);
/* Sentinel code points used before the full DM_CP_* block is defined
 * (with the rest of the DotMatrix font) — see that block for the others. */
#define DM_CP_ARROW_UP     0x2020
#define DM_CP_ARROW_DOWN   0x2021
#define DM_CP_ICON_SUNRISE 0x2024
#define DM_CP_ICON_SUNSET  0x2025
/* Defined later: lazy-allocated PSRAM scratch buffer shared by WL renderers. */
static uint8_t *wl_fb(void);
/* Defined later: WeatherLive helpers used by early render functions.
 * cx_is_wl_sky / wl_ensure_scene are declared after the mid-file includes
 * where nextube_config_t first becomes visible (see below). */
static void wl_tube_str(int tube, const uint8_t *font, const char *str, int by);

/* When set by display_show_ampm / display_show_number, used as a fallback
 * background for PNG compositing when same-directory blank.jpg is absent
 * (e.g. system-fallback PNGs, Numbers-directory PNGs). Cleared after use. */
static char s_png_bg_override[270] = "";

void display_show_image(int tube, const char *path)
{
    if (tube < 0 || tube >= LCD_COUNT || !path) return;
    /* WeatherLive themes have no JPEG assets — render any requested theme image
     * (digits, colon, °, %, AM/PM, K/M, …) as a procedural glyph over black so
     * every non-clock mode still works.  Clock mode never reaches here (it draws
     * its own animated tubes via render_weatherlive). */
    if (strstr(path, "/themes/WeatherLive")) {
        if ((s_burnin_mask | s_snow_mask) & (1u << tube)) return;
        wl_render_asset(tube, path);
        return;
    }
    /* "DotMatrix" theme — same idea as WeatherLive above: no on-disk assets,
     * every requested image is a procedural dot-matrix glyph instead. The
     * trailing slash keeps this an exact match, not a prefix match, in case
     * of any future theme sharing the "DotMatrix" name stem. */
    if (strstr(path, "/themes/DotMatrix/")) {
        if ((s_burnin_mask | s_snow_mask) & (1u << tube)) return;
        dm_render_asset(tube, path);
        return;
    }
    /* "Segments" theme — same idea again: no on-disk assets, every requested
     * image is a procedural 16-segment glyph instead. */
    if (strstr(path, "/themes/Segments/")) {
        if ((s_burnin_mask | s_snow_mask) & (1u << tube)) return;
        seg_render_asset(tube, path);
        return;
    }
    /* Skip any tube that is currently held by the color-cycle or snow burn-in.
     * Both modes overwrite the tube in the display task after normal rendering
     * completes, so writing a JPEG here would be immediately discarded.
     * Skipping avoids the image-cache lookup, JPEG decode (on miss), and the
     * full ~8 ms SPI frame write — for no visible benefit on the masked tube. */
    if ((s_burnin_mask | s_snow_mask) & (1u << tube)) return;

    /* PNG: composite over blank.jpg background (same dir), alpha-blend into fb. */
    {
        size_t plen = strlen(path);
        if (plen > 4 && strcmp(path + plen - 4, ".png") == 0) {
            uint8_t *fb = wl_fb();
            if (!fb) { display_fill(tube, 0x0000); return; }

            /* Seed fb with blank.jpg: prefer same directory, then the caller-supplied
             * override (e.g. theme AMPM/blank.jpg for system-path or Numbers PNGs).
             * /images/system/ is the one directory where the "same-dir blank.jpg"
             * convention never applies — it holds standalone platform icons
             * (youtube.png, wait.jpg, ...), not a themed asset set, and no
             * /images/system/blank.jpg exists or should exist. Probing for it
             * anyway logs a guaranteed-failing lookup on every system-icon PNG;
             * skip straight to the override (or black). */
            const char *sl = strrchr(path, '/');
            bool is_system_icon = (strstr(path, "/images/system/") == path);
            if (sl && !is_system_icon) {
                char blank[270];
                snprintf(blank, sizeof(blank), "%.*sblank.jpg", (int)(sl - path + 1), path);
                int bw = 0, bh = 0;
                const uint8_t *bg = img_cache_get(blank, &bw, &bh);
                if ((!bg || bw != LCD_WIDTH || bh != LCD_HEIGHT) && s_png_bg_override[0]) {
                    bw = 0; bh = 0;
                    bg = img_cache_get(s_png_bg_override, &bw, &bh);
                }
                if (bg && bw == LCD_WIDTH && bh == LCD_HEIGHT)
                    memcpy(fb, bg, LCD_WIDTH * LCD_HEIGHT * 2);
                else
                    memset(fb, 0, LCD_WIDTH * LCD_HEIGHT * 2);
            } else if (is_system_icon && s_png_bg_override[0]) {
                int bw = 0, bh = 0;
                const uint8_t *bg = img_cache_get(s_png_bg_override, &bw, &bh);
                if (bg && bw == LCD_WIDTH && bh == LCD_HEIGHT)
                    memcpy(fb, bg, LCD_WIDTH * LCD_HEIGHT * 2);
                else
                    memset(fb, 0, LCD_WIDTH * LCD_HEIGHT * 2);
            } else {
                memset(fb, 0, LCD_WIDTH * LCD_HEIGHT * 2);
            }

            unsigned char *rgba = NULL;
            unsigned pw = 0, ph = 0;
            char _spng[270]; snprintf(_spng, sizeof(_spng), "/spiffs%s", path);
            bool ok = (lodepng_decode32_file(&rgba, &pw, &ph, _spng) == 0
                       && pw == (unsigned)LCD_WIDTH && ph == (unsigned)LCD_HEIGHT);
            if (ok) {
                uint8_t *dst8 = fb;
                for (int i = 0; i < LCD_WIDTH * LCD_HEIGHT; i++) {
                    const unsigned char *s = rgba + i * 4;
                    uint8_t a = s[3];
                    if (a == 0) continue;
                    int idx = i * 2;
                    uint16_t px;
                    if (a == 255) {
                        px = ((uint16_t)(s[0] >> 3) << 11)
                           | ((uint16_t)(s[1] >> 2) << 5)
                           |  (uint16_t)(s[2] >> 3);
                    } else {
                        uint16_t bg16 = ((uint16_t)dst8[idx] << 8) | dst8[idx + 1];
                        int bg_r = ((bg16 >> 11) & 31) * 255 / 31;
                        int bg_g = ((bg16 >>  5) & 63) * 255 / 63;
                        int bg_b = ( bg16        & 31) * 255 / 31;
                        int out_r = (s[0] * a + bg_r * (255 - a)) / 255;
                        int out_g = (s[1] * a + bg_g * (255 - a)) / 255;
                        int out_b = (s[2] * a + bg_b * (255 - a)) / 255;
                        px = ((uint16_t)(out_r >> 3) << 11)
                           | ((uint16_t)(out_g >> 2) << 5)
                           |  (uint16_t)(out_b >> 3);
                    }
                    dst8[idx]     = (uint8_t)(px >> 8);
                    dst8[idx + 1] = (uint8_t)(px & 0xFF);
                }
            } else {
                ESP_LOGE(TAG, "PNG load failed: %s (%ux%u)", path, pw, ph);
            }
            free(rgba);
            display_show_digit(tube, fb, LCD_WIDTH, LCD_HEIGHT);
            return;
        }
    }

    int w = 0, h = 0;
    const uint8_t *rgb_buf = img_cache_get(path, &w, &h);
    if (!rgb_buf) { display_fill(tube, 0x0000); return; }

    /* Push RGB565 frame to LCD (with FlipClock animation) */
    if (w == LCD_WIDTH && h == LCD_HEIGHT &&
        strstr(path, "/FlipClock/") != NULL) {
        flip_to_image(tube, rgb_buf, path);
    } else {
        display_show_digit(tube, rgb_buf, w, h);
    }
    /* Cache owns the buffer — no free() here */
}

/* ── display_cx_push_image ────────────────────────────────────────────────────
 * Decode an externally-pushed JPG (from POST /api/cx_image) into the per-tube
 * push buffer for the 24H_CX "Pushed image" panel.  Runs in the httpd task, so
 * it uses its OWN JPEG work buffer (never the display task's s_jpeg_work_buf)
 * and serialises the buffer write against the display-task blit with
 * s_cx_push_mutex.  which: 0 = tube 5 (LCD 4), 1 = tube 6 (LCD 5).
 * The image must decode to exactly LCD_WIDTH×LCD_HEIGHT; returns false otherwise. */
bool display_cx_push_image(int which, const uint8_t *jpg, size_t len)
{
    static uint8_t *s_push_work = NULL;   /* dedicated decode scratch (httpd task) */
    if (which < 0 || which > 1 || !jpg || len == 0 || !s_cx_push_mutex) return false;

    xSemaphoreTake(s_cx_push_mutex, portMAX_DELAY);

    if (!s_cx_push_buf[which])
        s_cx_push_buf[which] = PSRAM_MALLOC(LCD_WIDTH * LCD_HEIGHT * 2);
    if (!s_push_work)
        s_push_work = PSRAM_MALLOC(JPEG_WORK_BUF_SIZE);
    if (!s_cx_push_buf[which] || !s_push_work) {
        xSemaphoreGive(s_cx_push_mutex);
        return false;
    }

    esp_jpeg_image_cfg_t cfg = {0};
    cfg.indata                       = (uint8_t *)jpg;
    cfg.indata_size                  = (uint32_t)len;
    cfg.outbuf                       = s_cx_push_buf[which];
    cfg.outbuf_size                  = LCD_WIDTH * LCD_HEIGHT * 2;
    cfg.out_format                   = JPEG_IMAGE_FORMAT_RGB565;
    cfg.out_scale                    = JPEG_IMAGE_SCALE_0;
    cfg.flags.swap_color_bytes       = 1;   /* big-endian bytes for ST7735 */
    cfg.advanced.working_buffer      = s_push_work;
    cfg.advanced.working_buffer_size = JPEG_WORK_BUF_SIZE;

    esp_jpeg_image_output_t out = {0};
    esp_err_t err = esp_jpeg_decode(&cfg, &out);
    bool ok = (err == ESP_OK && out.width == LCD_WIDTH && out.height == LCD_HEIGHT);
    s_cx_push_valid[which] = ok;
    if (ok) s_cx_push_seq++;     /* signal the display task to re-render */
    xSemaphoreGive(s_cx_push_mutex);

    if (!ok)
        ESP_LOGW(TAG, "cx_image: decode failed (err=%d, %ux%u, need %dx%d)",
                 err, out.width, out.height, LCD_WIDTH, LCD_HEIGHT);
    return ok;
}

/* ════════════════════════════════════════════════════════════════════
 *  FlipClock split-flap animation
 *
 *  Activated automatically whenever:
 *    • the image path contains "/FlipClock/"   (theme detection from path)
 *    • the decoded frame is exactly LCD_WIDTH × LCD_HEIGHT
 *    • the path differs from the last path shown on this tube  ← prevents
 *      static images (e.g. colon) from re-animating every render tick
 *    • a cached previous frame exists (first show is instant, no animation)
 *
 *  Algorithm – 8 intermediate frames, then caller pushes the final frame:
 *
 *    Phase 1 (steps 0-3): old digit top half "falls" toward viewer
 *      – visible rows: cos(22.5°)×80=74 → cos(45°)×80=57 → 31 → 0
 *      – top portion is vertically compressed (nearest-neighbour scale)
 *      – thin dark band simulates card-edge thickness
 *      – bottom half stays as old digit throughout phase 1
 *
 *    Phase 2 (steps 4-7): new digit top half "unfolds" away from viewer
 *      – visible rows: 0 → 31 → 57 → 74  (reverse of phase 1)
 *      – bottom half switches to new digit at the phase boundary
 *
 *    Final frame: pushed by display_show_image() after flip_to_image()
 *      returns → full new digit, 80 rows top + 80 rows bottom.
 *
 *  Timing: each display_show_digit() ≈ 8 ms SPI  →  8 × 8 ms ≈ 67 ms
 *  total animation, comfortably inside the 200 ms render tick.
 *
 *  Memory: 6 × 25 600 B ≈ 150 KB PSRAM for per-tube previous-frame cache
 *          +  25 600 B PSRAM temporary frame (allocated/freed per call)
 * ════════════════════════════════════════════════════════════════════ */

#define FLIP_FRAME_BYTES  (LCD_WIDTH * LCD_HEIGHT * 2)  /* 25 600 */
#define FLIP_ROW_BYTES    (LCD_WIDTH * 2)               /* 160    */
#define FLIP_HALF         (LCD_HEIGHT / 2)              /* 80     */
#define FLIP_STEPS        8                             /* animation frames */
#define FLIP_EDGE_ROWS    2                             /* card-edge px     */

/* Per-tube state -------------------------------------------------------- */
static uint8_t *s_flip_prev[LCD_COUNT];        /* cached last frame (PSRAM) */
static char     s_flip_path[LCD_COUNT][320];   /* last image path per tube  */

/* flip_build_frame -------------------------------------------------------
 * Fill `out` (FLIP_FRAME_BYTES) with one animation frame.
 *   step 0-3 : old top half folds away  (phase 1)
 *   step 4-7 : new top half unfolds      (phase 2)
 */
static void flip_build_frame(uint8_t       *out,
                              const uint8_t *old_buf,
                              const uint8_t *new_buf,
                              int            step)
{
    bool phase2    = (step >= FLIP_STEPS / 2);
    int  half_step = step % (FLIP_STEPS / 2);           /* 0 .. 3 */

    /* Cosine easing: map half_step → visible top-half row count.
     *   Phase 1: angle = (half_step+1) × π/8   →  cos ≈ 0.92, 0.71, 0.38, 0.0
     *   Phase 2: angle = (4-half_step)  × π/8   →  cos ≈ 0.0,  0.38, 0.71, 0.92
     * Both produce top_rows ∈ { 74, 57, 31, 0 } (falling) or { 0, 31, 57, 74 } (rising). */
    int   angle_n  = phase2 ? (FLIP_STEPS / 2 - half_step) : (half_step + 1);
    float angle    = (float)angle_n * (float)M_PI / (float)FLIP_STEPS;
    int   top_rows = (int)(FLIP_HALF * cosf(angle) + 0.5f);
    if (top_rows < 0)         top_rows = 0;
    if (top_rows > FLIP_HALF) top_rows = FLIP_HALF;

    /* Source buffer for the top and bottom regions */
    const uint8_t *top_src = phase2 ? new_buf : old_buf;
    const uint8_t *bot_src = phase2 ? new_buf : old_buf;

    /* ── Top portion: vertically compress FLIP_HALF src rows → top_rows ── */
    for (int dy = 0; dy < top_rows; dy++) {
        /* Nearest-neighbour downscale: map dst row → src row within top half */
        int sy = (top_rows > 1) ? (dy * (FLIP_HALF - 1) / (top_rows - 1)) : 0;
        memcpy(out + (size_t)dy * FLIP_ROW_BYTES,
               top_src + (size_t)sy * FLIP_ROW_BYTES,
               FLIP_ROW_BYTES);
    }

    /* ── Card-edge band: narrow dark strip just below the top portion ── */
    int edge_end = top_rows + FLIP_EDGE_ROWS;
    if (edge_end > FLIP_HALF) edge_end = FLIP_HALF;
    for (int dy = top_rows; dy < edge_end; dy++)
        memset(out + (size_t)dy * FLIP_ROW_BYTES, 0x10, FLIP_ROW_BYTES);

    /* ── Gap: rows between edge and hinge filled with black ── */
    for (int dy = edge_end; dy < FLIP_HALF; dy++)
        memset(out + (size_t)dy * FLIP_ROW_BYTES, 0x00, FLIP_ROW_BYTES);

    /* ── Bottom half: old during phase 1, new during phase 2 ── */
    memcpy(out  + (size_t)FLIP_HALF * FLIP_ROW_BYTES,
           bot_src + (size_t)FLIP_HALF * FLIP_ROW_BYTES,
           (size_t)FLIP_HALF * FLIP_ROW_BYTES);
}

/* flip_to_image ----------------------------------------------------------
 * Run the split-flap animation from the cached previous frame to new_buf,
 * push the final frame, then update the per-tube cache.
 * Called from display_show_image() when /FlipClock/ is detected.
 */
static void flip_to_image(int tube, const uint8_t *new_buf, const char *path)
{
    if (BURNIN_HELD(tube) && !s_bi_bypass) return;
    bool path_changed = (strncmp(path,
                                 s_flip_path[tube],
                                 sizeof(s_flip_path[tube]) - 1) != 0);

    if (path_changed && s_flip_prev[tube] != NULL && s_flip_frame_buf != NULL) {
        /* Use the pre-allocated shared frame buffer — no per-animation malloc. */
        for (int step = 0; step < FLIP_STEPS; step++) {
            flip_build_frame(s_flip_frame_buf, s_flip_prev[tube], new_buf, step);
            /* display_show_digit() SPI transmission (~8 ms) naturally
             * paces the animation — no extra vTaskDelay() needed. */
            display_show_digit(tube, s_flip_frame_buf, LCD_WIDTH, LCD_HEIGHT);
        }
    }
    /* If s_flip_frame_buf is NULL (pre-alloc failed): animation skipped;
     * final frame pushed below so the tube still shows the correct image. */

    /* Always push the final (complete) new frame */
    display_show_digit(tube, new_buf, LCD_WIDTH, LCD_HEIGHT);

    /* Update per-tube previous-frame cache */
    if (!s_flip_prev[tube])
        s_flip_prev[tube] = PSRAM_MALLOC(FLIP_FRAME_BYTES);
    if (s_flip_prev[tube])
        memcpy(s_flip_prev[tube], new_buf, FLIP_FRAME_BYTES);

    strncpy(s_flip_path[tube], path, sizeof(s_flip_path[tube]) - 1);
    s_flip_path[tube][sizeof(s_flip_path[tube]) - 1] = '\0';
}

/* flip_prime_blank -------------------------------------------------------
 * Silently prime the flip animation cache for `tube` with AMPM/blank.jpg,
 * WITHOUT displaying anything on screen.
 *
 * Purpose: when entering weather mode from clock mode (12H), the degree-
 * symbol tube may have last shown colon.jpg.  Without priming, the flip
 * animation would show "colon folding into degree-symbol", which looks wrong.
 * After priming, the animation is "blank folding into degree-symbol", which
 * is the visually correct split-flap behaviour.
 *
 * No-op when:
 *   • theme is not "FlipClock" (no animation for other themes)
 *   • cache already holds blank.jpg for this tube (already primed)
 *   • cache already holds a degree image (temp just changed, no reset needed)
 */
static void flip_prime_blank(int tube, const char *theme)
{
    if (!theme || strncmp(theme, "FlipClock", 9) != 0) return;

    /* Build the blank.jpg path we would prime with */
    char blank_path[320];
    snprintf(blank_path, sizeof(blank_path),
             "/images/themes/%s/AMPM/blank.jpg", theme);

    /* Skip if the cache already holds blank or a degree image —
     * animating from blank→blank or degree→degree looks wrong. */
    if (strstr(s_flip_path[tube], "/AMPM/blank.jpg")     != NULL) return;
    if (strstr(s_flip_path[tube], "/Temperature/degree") != NULL) return;

    /* Fetch blank.jpg via the image cache — free decode if it's cached. */
    int w = 0, h = 0;
    const uint8_t *frame = img_cache_get(blank_path, &w, &h);
    if (!frame || w != LCD_WIDTH || h != LCD_HEIGHT) return;

    /* Copy into the per-tube previous-frame buffer for the flip animation. */
    if (!s_flip_prev[tube])
        s_flip_prev[tube] = PSRAM_MALLOC(FLIP_FRAME_BYTES);
    if (s_flip_prev[tube]) {
        memcpy(s_flip_prev[tube], frame, FLIP_FRAME_BYTES);
        strncpy(s_flip_path[tube], blank_path, sizeof(s_flip_path[tube]) - 1);
        s_flip_path[tube][sizeof(s_flip_path[tube]) - 1] = '\0';
    }
}

/* Check whether a SPIFFS file exists given its logical path (no "/spiffs" prefix).
 * All img_cache / display_show_image paths omit the mount-point prefix; fopen
 * probes must add it themselves or they silently always fail.               */
static bool spiffs_file_exists(const char *path)
{
    char full[270];
    snprintf(full, sizeof(full), "/spiffs%s", path);
    FILE *f = fopen(full, "r");
    if (!f) return false;
    fclose(f);
    return true;
}

/* MultiInfo/MutiInfo folder-name fallback — the built-in themes and README
 * now use the corrected "MultiInfo" spelling (inherited "MutiInfo" typo from
 * the stock firmware), but existing user-uploaded custom themes may still
 * only have the original misspelled folder. Probe the corrected path for
 * the EXACT asset being requested (not a fixed canary file, since a custom
 * theme could legitimately be missing any single icon) and fall back to the
 * legacy name if it's not there. Cached per theme+asset — mirrors
 * theme_ampm_has_png's cache below — since these paths are looked up on
 * every render frame in WeatherLive/24H Custom. Reset by
 * display_theme_cache_flush() after a hotpatch/theme upload. */
#define MULTIINFO_CACHE_N 20
static struct { char key[40]; bool use_legacy; } s_multiinfo_cache[MULTIINFO_CACHE_N];
static int  s_multiinfo_cache_n         = 0;
static char s_multiinfo_cache_theme[64] = {0};

static const char *multiinfo_dir(const char *theme, const char *category, const char *name)
{
    if (strcmp(s_multiinfo_cache_theme, theme) != 0) {
        strlcpy(s_multiinfo_cache_theme, theme, sizeof(s_multiinfo_cache_theme));
        s_multiinfo_cache_n = 0;
    }
    char key[40];
    snprintf(key, sizeof(key), "%s/%s", category, name);
    for (int i = 0; i < s_multiinfo_cache_n; i++)
        if (strcmp(s_multiinfo_cache[i].key, key) == 0)
            return s_multiinfo_cache[i].use_legacy ? "MutiInfo" : "MultiInfo";
    char probe[256];
    snprintf(probe, sizeof(probe), "/images/themes/%s/MultiInfo/%s/%s.jpg", theme, category, name);
    bool use_legacy = !spiffs_file_exists(probe);
    if (s_multiinfo_cache_n < MULTIINFO_CACHE_N) {
        strlcpy(s_multiinfo_cache[s_multiinfo_cache_n].key, key, sizeof(s_multiinfo_cache[0].key));
        s_multiinfo_cache[s_multiinfo_cache_n].use_legacy = use_legacy;
        s_multiinfo_cache_n++;
    }
    return use_legacy ? "MutiInfo" : "MultiInfo";
}

/* ── Path builders ─────────────────────────────────────────────────── */
void display_path_number(char *buf, size_t n, const char *theme, int digit)
{ snprintf(buf, n, "/images/themes/%s/Numbers/%d.jpg", theme, digit); }

void display_path_ampm(char *buf, size_t n, const char *theme, const char *name)
{ snprintf(buf, n, "/images/themes/%s/AMPM/%s.jpg", theme, name); }

void display_path_weather(char *buf, size_t n, const char *theme, const char *cond)
{ snprintf(buf, n, "/images/themes/%s/%s/Weather/%s.jpg", theme, multiinfo_dir(theme, "Weather", cond), cond); }

void display_path_temperature(char *buf, size_t n, const char *theme, const char *name)
{ snprintf(buf, n, "/images/themes/%s/%s/Temperature/%s.jpg", theme, multiinfo_dir(theme, "Temperature", name), name); }

void display_path_humidity(char *buf, size_t n, const char *theme, const char *name)
{ snprintf(buf, n, "/images/themes/%s/%s/Humidity/%s.jpg", theme, multiinfo_dir(theme, "Humidity", name), name); }


/* ── High-level helpers ────────────────────────────────────────────── */

/* ── PNG format cache ────────────────────────────────────────────────────
 * spiffs_file_exists() costs one fopen()/fclose() per call.  In clock mode
 * it fires on every render frame (digits: 6 × 5 Hz ≈ 30/s; AMPM: ~5/s).
 * The helpers below cache the PNG-vs-JPG decision so the probe happens once
 * per theme-change instead of per-frame.
 * Call display_theme_cache_flush() after any hotpatch that adds/removes PNGs. */

#define SYS_ICON_CACHE_N 8
static struct { char name[24]; bool has_png; } s_sys_icon_cache[SYS_ICON_CACHE_N];
static int s_sys_icon_n = 0;

static bool sys_icon_has_png(const char *name)
{
    for (int i = 0; i < s_sys_icon_n; i++)
        if (strcmp(s_sys_icon_cache[i].name, name) == 0)
            return s_sys_icon_cache[i].has_png;
    char probe[256];
    snprintf(probe, sizeof(probe), "/images/system/%s.png", name);
    bool has = spiffs_file_exists(probe);
    if (s_sys_icon_n < SYS_ICON_CACHE_N) {
        strlcpy(s_sys_icon_cache[s_sys_icon_n].name, name, 24);
        s_sys_icon_cache[s_sys_icon_n].has_png = has;
        s_sys_icon_n++;
    }
    return has;
}

#define AMPM_CACHE_N 16
static struct { char key[88]; bool has_png; } s_ampm_cache[AMPM_CACHE_N];
static int  s_ampm_cache_n         = 0;
static char s_ampm_cache_theme[64] = {0};

static bool theme_ampm_has_png(const char *theme, const char *name)
{
    if (strcmp(s_ampm_cache_theme, theme) != 0) {
        strlcpy(s_ampm_cache_theme, theme, sizeof(s_ampm_cache_theme));
        s_ampm_cache_n = 0;
    }
    char key[88];
    snprintf(key, sizeof(key), "%s/%s", theme, name);
    for (int i = 0; i < s_ampm_cache_n; i++)
        if (strcmp(s_ampm_cache[i].key, key) == 0)
            return s_ampm_cache[i].has_png;
    char probe[256];
    snprintf(probe, sizeof(probe), "/images/themes/%s/AMPM/%s.png", theme, name);
    bool has = spiffs_file_exists(probe);
    if (s_ampm_cache_n < AMPM_CACHE_N) {
        strlcpy(s_ampm_cache[s_ampm_cache_n].key, key, sizeof(s_ampm_cache[0].key));
        s_ampm_cache[s_ampm_cache_n].has_png = has;
        s_ampm_cache_n++;
    }
    return has;
}

/* Set (to a nonzero ms timestamp) whenever theme art may have changed on disk;
 * the display task acts on it once writes have been quiet for
 * THEME_STALE_QUIET_MS, so a many-file upload refreshes once, not per file. */
#define THEME_STALE_QUIET_MS 1500u
static volatile uint32_t s_theme_stale_ms = 0;

void display_theme_cache_flush(void)
{
    s_ampm_cache_n = 0;
    s_ampm_cache_theme[0] = '\0';
    s_multiinfo_cache_n = 0;
    s_multiinfo_cache_theme[0] = '\0';
    s_theme_stale_ms = (uint32_t)(esp_timer_get_time() / 1000) | 1u;
}

/* Whether the active theme provides PNG digits: probed once per theme (checks
 * 0.png), which removes ~30 fopen/s in clock mode. File scope so
 * theme_derived_caches_reset() can force a re-probe. */
static char s_num_theme[64] = {0};

void display_show_number(int tube, int digit, const char *theme)
{
    static bool s_num_has_png   = false;
    if (strcmp(s_num_theme, theme) != 0) {
        strlcpy(s_num_theme, theme, sizeof(s_num_theme));
        char probe[256];
        snprintf(probe, sizeof(probe), "/images/themes/%s/Numbers/0.png", theme);
        s_num_has_png = spiffs_file_exists(probe);
    }
    char p[256];
    if (s_num_has_png)
        snprintf(p, sizeof(p), "/images/themes/%s/Numbers/%d.png", theme, digit);
    else
        display_path_number(p, sizeof(p), theme, digit);
    snprintf(s_png_bg_override, sizeof(s_png_bg_override),
             "/images/themes/%s/AMPM/blank.jpg", theme);
    display_show_image(tube, p);
    s_png_bg_override[0] = '\0';
}

void display_show_ampm(int tube, const char *name, const char *theme)
{
    char p[256]; display_path_ampm(p, sizeof(p), theme, name);
    /* WeatherLive ships no JPEG digit/symbol assets, so those are rendered
     * procedurally over black via display_show_image's interception.  The
     * platform/mode icons, however, exist as theme-independent system assets
     * (/images/system/{name}.jpg) and ARE safe to load — so for those we
     * substitute the system path, which display_show_image loads normally. */
    if (strstr(p, "/themes/WeatherLive")) {
        if (!strcmp(name, "youtube")   || !strcmp(name, "instagram") ||
            !strcmp(name, "tiktok")    || !strcmp(name, "mastodon")  ||
            !strcmp(name, "wait")) {
            if (sys_icon_has_png(name))
                snprintf(p, sizeof(p), "/images/system/%s.png", name);
            else
                snprintf(p, sizeof(p), "/images/system/%s.jpg", name);
        }
        display_show_image(tube, p);
        return;
    }
    /* "DotMatrix" ships no JPEG assets either (same reason as WeatherLive
     * above) — must return early with the ORIGINAL "/themes/DotMatrix/..."
     * path so display_show_image()'s intercept sees it. Falling through to
     * the img_cache_get() probe below would silently rewrite `p` to a
     * (nonexistent, for colon/dot/minus/etc.) /images/system/ path before
     * ever reaching the intercept — losing the glyph (e.g. the colon just
     * disappears) and spamming the log with cache-miss lookups every call. */
    if (strstr(p, "/themes/DotMatrix/")) {
        if (!strcmp(name, "youtube")   || !strcmp(name, "instagram") ||
            !strcmp(name, "tiktok")    || !strcmp(name, "mastodon")  ||
            !strcmp(name, "wait")) {
            if (sys_icon_has_png(name))
                snprintf(p, sizeof(p), "/images/system/%s.png", name);
            else
                snprintf(p, sizeof(p), "/images/system/%s.jpg", name);
        }
        display_show_image(tube, p);
        return;
    }
    /* "Segments" — same reasoning as the DotMatrix branch just above. */
    if (strstr(p, "/themes/Segments/")) {
        if (!strcmp(name, "youtube")   || !strcmp(name, "instagram") ||
            !strcmp(name, "tiktok")    || !strcmp(name, "mastodon")  ||
            !strcmp(name, "wait")) {
            if (sys_icon_has_png(name))
                snprintf(p, sizeof(p), "/images/system/%s.png", name);
            else
                snprintf(p, sizeof(p), "/images/system/%s.jpg", name);
        }
        display_show_image(tube, p);
        return;
    }
    /* Prefer PNG over JPG when the theme supplies one. */
    if (theme_ampm_has_png(theme, name)) {
        char png_p[256];
        snprintf(png_p, sizeof(png_p), "/images/themes/%s/AMPM/%s.png", theme, name);
        snprintf(s_png_bg_override, sizeof(s_png_bg_override),
                 "/images/themes/%s/AMPM/blank.jpg", theme);
        display_show_image(tube, png_p);
        s_png_bg_override[0] = '\0';
        return;
    }
    /* Fall back to /images/system/{name}.png (then .jpg) when the theme-specific
     * asset is absent (e.g. a custom theme that predates the social-media icons).
     * Supply the theme's AMPM blank as the compositing background so system-path
     * PNGs appear over the correct theme background instead of black.
     *
     * Only the platform icons have a theme-independent system counterpart —
     * "blank"/"colon"/digits/etc. do not (there is no /images/system/blank.jpg,
     * nor should there be one). Without this guard, a theme missing its own
     * AMPM/blank.jpg would fall through to a system path that can never exist,
     * logging a second, doomed "Image not found" on top of the first. */
    if (!img_cache_get(p, NULL, NULL) &&
        (!strcmp(name, "youtube") || !strcmp(name, "instagram") ||
         !strcmp(name, "tiktok")  || !strcmp(name, "mastodon")  ||
         !strcmp(name, "wait"))) {
        if (sys_icon_has_png(name))
            snprintf(p, sizeof(p), "/images/system/%s.png", name);
        else
            snprintf(p, sizeof(p), "/images/system/%s.jpg", name);
    }
    snprintf(s_png_bg_override, sizeof(s_png_bg_override),
             "/images/themes/%s/AMPM/blank.jpg", theme);
    display_show_image(tube, p);
    s_png_bg_override[0] = '\0';
}

/* ── Colon-blink partial update ──────────────────────────────────────────
 * The colon tube alternates colon.jpg / blank.jpg every second.  Those two
 * images differ ONLY in the small colon-dot region; the rest of the tube is
 * identical.  Pushing the full 80×160 tube every second is a large per-second
 * SPI burst that couples into the always-on amplifier (audible 1 Hz pulse).
 * Instead we push ONLY the bounding box of pixels that differ between the two
 * images, leaving the identical background untouched — slashing the per-second
 * SPI burst (and its coupled noise).  The diff box is computed once per theme. */
static char s_colon_box_theme[32] = {0};
static int  s_colon_box_state = 0;   /* 0=unknown, 1=valid, -1=unavailable */
static int  s_colon_bx0, s_colon_by0, s_colon_bw, s_colon_bh;

/* Everything derived from theme files on disk, apart from the decoded-image
 * cache (img_cache_flush). Display task only. */
static void theme_derived_caches_reset(void)
{
    s_ampm_cache_n = 0;         s_ampm_cache_theme[0] = '\0';
    s_multiinfo_cache_n = 0;    s_multiinfo_cache_theme[0] = '\0';
    s_sys_icon_n = 0;
    s_num_theme[0] = '\0';
    s_colon_box_state = 0;
}

static void colon_box_compute(const char *theme)
{
    if (s_colon_box_state != 0 && strcmp(theme, s_colon_box_theme) == 0)
        return;
    strncpy(s_colon_box_theme, theme, sizeof(s_colon_box_theme) - 1);
    s_colon_box_theme[sizeof(s_colon_box_theme) - 1] = '\0';
    s_colon_box_state = -1;

    char pc[256], pb[256];
    display_path_ampm(pc, sizeof(pc), theme, "colon");
    display_path_ampm(pb, sizeof(pb), theme, "blank");
    int wc = 0, hc = 0, wb = 0, hb = 0;
    const uint8_t *c = img_cache_get(pc, &wc, &hc);
    const uint8_t *b = img_cache_get(pb, &wb, &hb);
    if (!c || !b || wc != wb || hc != hb || wc <= 0 || hc <= 0) return;

    int x0 = wc, y0 = hc, x1 = -1, y1 = -1;
    for (int y = 0; y < hc; y++) {
        const uint8_t *cr = c + (size_t)y * wc * 2;
        const uint8_t *brow = b + (size_t)y * wc * 2;
        for (int x = 0; x < wc; x++) {
            if (cr[x*2] != brow[x*2] || cr[x*2+1] != brow[x*2+1]) {
                if (x < x0) x0 = x;
                if (x > x1) x1 = x;
                if (y < y0) y0 = y;
                if (y > y1) y1 = y;
            }
        }
    }
    if (x1 < 0) return;              /* identical → keep full-draw fallback */
    s_colon_bx0 = x0; s_colon_by0 = y0;
    s_colon_bw  = x1 - x0 + 1;
    s_colon_bh  = y1 - y0 + 1;
    s_colon_box_state = 1;
    ESP_LOGI(TAG, "Colon diff box '%s': x%d y%d %dx%d (was 80x160)",
             theme, x0, y0, s_colon_bw, s_colon_bh);
}

/* Per-second colon blink: push only the colon-dot diff box instead of the full
 * tube.  Falls back to a full display_show_ampm() if the box is unavailable.
 * Applies the same per-tube brightness/gamma as display_show_digit so the dots
 * match the digit color.  The non-box background is already on-screen from the
 * last full render (identical in both images), so it needs no repaint.
 *
 * Unlike display_show_image() (whose callers this bypasses on the fast diff-box
 * path below), this writes straight to the tube's SPI framebuffer, so it needs
 * its own burn-in/snow guard — without it, a classic asset theme's blinking
 * colon overwrites tube 2's color-cycle fill every second during a running
 * Anti Burn-in / LCD Refresh session (scheduled, manual or Quick Refresh).
 * DotMatrix/Segments/WeatherLive never hit the fast path (no JPEG colon
 * asset to diff), so they always fall back to the already-guarded
 * display_show_ampm() below regardless. */
static void display_show_colon_blink(int tube, const char *theme, bool show_colon)
{
    if ((s_burnin_mask | s_snow_mask) & (1u << tube)) return;
    colon_box_compute(theme);
    if (s_colon_box_state != 1) {
        display_show_ampm(tube, show_colon ? "colon" : "blank", theme);
        return;
    }
    char p[256];
    display_path_ampm(p, sizeof(p), theme, show_colon ? "colon" : "blank");
    int w = 0, h = 0;
    const uint8_t *img = img_cache_get(p, &w, &h);
    /* Re-validate the cached diff box against THIS image's dimensions: the
     * box is computed once per theme NAME, but a custom-theme re-upload can
     * replace the colon/blank files under the same name with smaller images —
     * indexing with the stale box would then read past the decode buffer. */
    if (!img || w <= 0 || h <= 0 ||
        s_colon_bx0 + s_colon_bw > w || s_colon_by0 + s_colon_bh > h) {
        display_show_ampm(tube, show_colon ? "colon" : "blank", theme);
        return;
    }

    bool    do_px  = s_gamma_lut_active[tube];    /* brightness+gamma combined LUT */

    select_tube(tube);
    uint8_t ox = (uint8_t)((int)LCD_OFFSET_X + (int)s_burnin_shift_x
                            + (int)s_col_offsets[tube] + (int)s_profile_col_off[tube] + s_colon_bx0);
    uint8_t oy = (uint8_t)((int)LCD_OFFSET_Y + (int)s_row_offsets[tube] + (int)s_profile_row_off[tube] + s_colon_by0);
    open_lcd_window(ox, oy, (uint8_t)s_colon_bw, (uint8_t)s_colon_bh);

    uint8_t line[LCD_WIDTH * 2];
    for (int yy = 0; yy < s_colon_bh; yy++) {
        const uint8_t *src = img + ((size_t)(s_colon_by0 + yy) * w + s_colon_bx0) * 2;
        if (do_px) {
            for (int xx = 0; xx < s_colon_bw; xx++) {
                uint16_t px = ((uint16_t)src[xx*2] << 8) | src[xx*2+1];
                px = wl_apply_px(px, tube, do_px);
                line[xx*2] = (uint8_t)(px >> 8); line[xx*2+1] = (uint8_t)(px & 0xFF);
            }
        } else {
            memcpy(line, src, (size_t)s_colon_bw * 2);
        }
        spi_tx_sync(line, (size_t)(s_colon_bw * 2));
    }
    deselect_all();
}

/* ════════════════════════════════════════════════════════════════════
 *  Display task – full mode renderer
 * ════════════════════════════════════════════════════════════════════ */
#include "config_mgr.h"
#include "ntp_time.h"
#include "weather.h"
#include "subscribers.h"
#include "microphone.h"
#include "freertos/semphr.h"

/* nextube_config_t is now visible (via config_mgr.h above).
 * Forward-declare WL helpers and state used by render_date and other early render funcs.
 * Definitions and explicit initialisers appear in the WeatherLive renderer section. */
static bool cx_is_wl_sky(const nextube_config_t *cfg);
static void wl_ensure_scene(const nextube_config_t *cfg);
static bool s_wl_scene_valid; /* tentative; defined with initialiser below */

/* ── Mode render helpers ────────────────────────────────────────────── */

/* Forward declaration: defined in the H/T helpers section below render_ap_pin. */
static uint16_t ht_sample_theme_color(const char *theme);
/* Forward declaration: defined with the rest of the WeatherLive helpers below —
 * needed early by ht_sample_theme_color()'s "Segments" shortcut. */
static uint16_t wl_rgb565(int r, int g, int b);
/* Forward declaration: defined with the "Segments" theme's other static state
 * below — needed early by ht_sample_theme_color()'s "Segments" shortcut. */
static uint8_t s_seg_on_r, s_seg_on_g, s_seg_on_b;

/* ── S1 — AP PIN renderer ────────────────────────────────────────────
 * Called from the display task whenever the setup AP is broadcasting and
 * no client is associated.  Shows the 8-digit PIN as a scrolling marquee
 * across the 6 tubes — the virtual tape is 3 blanks + 8 PIN digits (11
 * positions), advancing one step per second so all digits cycle past.
 *
 * Digits are rendered with the U8g2 logisoso42 embedded font — no theme
 * artwork required, so the PIN is always legible regardless of which theme
 * is active or whether any theme images have been cached yet.
 *
 * Color is auto-sampled from the theme's Numbers/0.jpg centre pixel
 * (falls back to white 0xFFFF when the image cache is cold, e.g. first
 * boot before any theme image has been decoded).
 *
 * Defined here (after nextube_config_t becomes visible) rather than next
 * to display_show_number.
 */

/* Draw one tube for the AP-PIN marquee using U8g2 embedded font.
 * ch = '0'..'9' → digit centred on the full 80×160 tube.
 * Any other value → fills tube black (blank marquee gap).
 *
 * The U8g2 buffer (128×64) is blitted with 2× pixel scaling in both axes
 * so each source pixel maps to a 2×2 block on the physical tube.
 *
 * Layout (single 160-row SPI window per tube):
 *   Rows   0– 15  : black  (top margin, (160 - 64×2)/2 = 16 px)
 *   Rows  16–143  : U8g2 logisoso42 digit, 2× pixel-scaled (128 rows)
 *   Rows 144–159  : black  (bottom margin, 16 px)
 *
 * Horizontal: source columns 0..39 (40 px) → output columns 0..79 (80 px, 2×).
 * The digit is centred in the 40-column virtual space before scaling.
 */
static void pin_draw_tube(int tube, char ch, uint16_t fg)
{
    if (ch < '0' || ch > '9') {
        display_fill(tube, 0x0000);
        return;
    }

    /* Render single digit into shared U8g2 buffer (128×64 px, 1 bpp). */
    char str[2] = { ch, '\0' };
    u8g2_ClearBuffer(&s_u8g2);
    u8g2_SetFont(&s_u8g2, u8g2_font_logisoso42_tf);

    /* 2× pixel-scale factor: each U8g2 source pixel → 2×2 output pixels.
     * Horizontal: centre the glyph in LCD_WIDTH/SCALE = 40 virtual columns.
     * The blit loop doubles these to fill the 80-px physical tube width.   */
    const int SCALE = 2;
    u8g2_uint_t glyph_w = u8g2_GetUTF8Width(&s_u8g2, str);
    int x = ((int)(LCD_WIDTH / SCALE) - (int)glyph_w) / 2;
    if (x < 0) x = 0;

    /* Vertically centre digit cap height (ascent) in the 64-row buffer.
     * Digits have no descenders so we anchor on ascent alone:
     *   y_baseline = (BUF_H + ascent) / 2
     * e.g. logisoso42 ascent≈42 → y = (64+42)/2 = 53,
     *   glyph rows 11–53, centred at row 32 = 64/2.                     */
    const int BUF_H = 64;
    int ascent = (int)u8g2_GetAscent(&s_u8g2);
    int y = (BUF_H + ascent) / 2;
    if (y < ascent) y = ascent;
    if (y > BUF_H)  y = BUF_H;

    u8g2_DrawUTF8(&s_u8g2, (u8g2_uint_t)x, (u8g2_uint_t)y, str);

    /* Get U8g2's internal 1-bpp tile buffer after the draw call.
     * The _f setup function allocates its own buffer via u8g2_m_16_8_f;
     * s_ht_buf no longer exists — this pointer is the canonical source. */
    const uint8_t *tile_buf = u8g2_GetBufferPtr(&s_u8g2);

    /* Apply per-tube brightness and gamma to fg once before the pixel loop
     * (bg is always 0x0000; scaling zero stays zero, no special case).   */
    fg = wl_apply_px(fg, tube, s_gamma_lut_active[tube]);
    uint8_t fg_hi = (uint8_t)(fg >> 8);
    uint8_t fg_lo = (uint8_t)(fg & 0xFF);

    /* Open one full-tube SPI window and stream all 160 rows in
     * DISP_CHUNK_ROWS-row batches (same strategy as display_show_digit). */
    const int BUF_W  = 128;
    const int OUT_H  = BUF_H * SCALE;              /* 64 × 2 = 128 output rows */
    const int MARGIN = (LCD_HEIGHT - OUT_H) / 2;   /* (160 - 128) / 2 = 16 rows */

    select_tube(tube);
    uint8_t ox = (uint8_t)((int)LCD_OFFSET_X + (int)s_burnin_shift_x
                            + (int)s_col_offsets[tube] + (int)s_profile_col_off[tube]);
    uint8_t oy = (uint8_t)((int)LCD_OFFSET_Y + (int)s_row_offsets[tube] + (int)s_profile_row_off[tube]);
    open_lcd_window(ox, oy, (uint8_t)LCD_WIDTH, (uint8_t)LCD_HEIGHT);

    uint8_t chunk[LCD_WIDTH * 2 * DISP_CHUNK_ROWS];   /* 1280 B — SRAM stack */

    /* ── Top black margin (16 rows) ── */
    memset(chunk, 0, sizeof(chunk));
    for (int r = 0; r < MARGIN; r += DISP_CHUNK_ROWS) {
        int rows = (r + DISP_CHUNK_ROWS <= MARGIN) ? DISP_CHUNK_ROWS : MARGIN - r;
        spi_tx_sync(chunk, (size_t)(rows * LCD_WIDTH * 2));
    }

    /* ── Text region: 2× pixel-scaled blit (128 output rows) ──────────
     * Each output row maps to src_row = out_row / SCALE.
     * Each output column maps to src_col = out_col / SCALE.
     * Source cols 0..(LCD_WIDTH/SCALE - 1) = 0..39 → output cols 0..79. */
    for (int out_row = 0; out_row < OUT_H; out_row += DISP_CHUNK_ROWS) {
        int rows = (out_row + DISP_CHUNK_ROWS <= OUT_H) ? DISP_CHUNK_ROWS
                                                        : OUT_H - out_row;
        for (int r = 0; r < rows; r++) {
            int src_row  = (out_row + r) / SCALE;
            int tile_row = src_row / 8;
            int bit      = src_row % 8;
            for (int src_col = 0; src_col < LCD_WIDTH / SCALE; src_col++) {
                bool    lit     = (tile_buf[tile_row * BUF_W + src_col] >> bit) & 1;
                uint8_t hi      = lit ? fg_hi : 0x00;
                uint8_t lo      = lit ? fg_lo : 0x00;
                int     out_col = src_col * SCALE;
                chunk[(r * LCD_WIDTH + out_col    ) * 2]     = hi;
                chunk[(r * LCD_WIDTH + out_col    ) * 2 + 1] = lo;
                chunk[(r * LCD_WIDTH + out_col + 1) * 2]     = hi;
                chunk[(r * LCD_WIDTH + out_col + 1) * 2 + 1] = lo;
            }
        }
        spi_tx_sync(chunk, (size_t)(rows * LCD_WIDTH * 2));
    }

    /* ── Bottom black margin (16 rows) ── */
    memset(chunk, 0, sizeof(chunk));
    int bot = LCD_HEIGHT - MARGIN - OUT_H;   /* 160 - 16 - 128 = 16 rows */
    for (int r = 0; r < bot; r += DISP_CHUNK_ROWS) {
        int rows = (r + DISP_CHUNK_ROWS <= bot) ? DISP_CHUNK_ROWS : bot - r;
        spi_tx_sync(chunk, (size_t)(rows * LCD_WIDTH * 2));
    }

    deselect_all();
}

/* Marquee change-detection: the display task ticks at 5 Hz during the PIN
 * phase but the scroll position only advances at 1 Hz, so 4 of 5 ticks would
 * repaint identical content.  Reset to -1 by the AP-PIN exit guard so a
 * later re-entry (force-AP) repaints from scratch. */
static int      s_pin_last_scroll = -1;
static uint16_t s_pin_last_fg     = 0;

static void render_ap_pin(const nextube_config_t *cfg)
{
    const char *pin = wifi_manager_get_ap_pin();
    if (!pin || strlen(pin) < 8) return;

    /* Scrolling marquee: 3 blanks + 8 digits = 11-position tape, 1 step/s.
     *   scroll=0 → tubes: [ ][ ][ ][d0][d1][d2]
     *   scroll=3 → tubes: [d0][d1][d2][d3][d4][d5]
     *   scroll=8 → tubes: [d5][d6][d7][ ][ ][ ]    */
    const int seq_len = 11;
    const int step_ms = 1000;

    int64_t now_ms = esp_timer_get_time() / 1000;
    int     scroll  = (int)((now_ms / step_ms) % seq_len);

    /* Sample theme color once; white fallback when cache is cold. */
    uint16_t fg = ht_sample_theme_color(cfg->theme);

    /* Skip the repaint when neither the scroll step nor the color changed
     * since the last tick — saves 6 full-tube SPI pushes on 4 of 5 ticks. */
    if (scroll == s_pin_last_scroll && fg == s_pin_last_fg) return;
    s_pin_last_scroll = scroll;
    s_pin_last_fg     = fg;

    /* Yield between tubes, same as every other back-to-back per-tube SPI
     * loop in this file (see WL_YIELD() in wl_ensure_scene()) — each
     * pin_draw_tube() call disables interrupts for its SPI transfers, and
     * six in a row with no gap can starve the interrupt watchdog if it
     * lands against WiFi's own interrupt needs (e.g. a client's association
     * handshake). */
    for (int tube = 0; tube < LCD_COUNT; tube++) {
        int  pos = (scroll + tube) % seq_len;
        char ch  = (pos < 3) ? '\0' : pin[pos - 3];
        pin_draw_tube(tube, ch, fg);
        vTaskDelay(1);
    }
}

/* Custom Clock: shows the current date as DD MM YY (or MM DD YY) across the
 * 6 tubes depending on the user's date_format setting.
 *   "DD/MM/YY" (default): [d1][d2][m1][m2][y1][y2]  e.g. 15 Mar 2026 → 150326
 *   "MM/DD/YY":           [m1][m2][d1][d2][y1][y2]  e.g. 15 Mar 2026 → 031526 */
static void render_date(const nextube_config_t *cfg, const struct tm *t)
{
    int d  = t->tm_mday;
    int mo = t->tm_mon + 1;
    int y  = t->tm_year % 100;
    int digits[6];
    if (strcmp(cfg->date_format, "MM/DD/YY") == 0) {
        digits[0] = mo/10; digits[1] = mo%10;
        digits[2] = d/10;  digits[3] = d%10;
    } else {
        digits[0] = d/10;  digits[1] = d%10;
        digits[2] = mo/10; digits[3] = mo%10;
    }
    digits[4] = y/10; digits[5] = y%10;
    bool wl = cx_is_wl_sky(cfg);
    if (wl) wl_ensure_scene(cfg);
    wl = wl && s_wl_scene_valid;
    for (int i = 0; i < 6; i++) {
        if (wl) {
            char ds[4]; snprintf(ds, sizeof(ds), "%d", digits[i]);
            wl_tube_str(i, u8g2_font_logisoso46_tf, ds, 100);
        } else {
            display_show_number(i, digits[i], cfg->theme);
        }
    }
}

/* ── H/T panel helpers (U8g2 embedded-font rendering for kind==2) ────────────
 * render_cx_panel's kind==2 renders temperature and humidity as text using the
 * U8g2 virtual frame buffer (s_u8g2, 128×64, configured in
 * display_init).  The three helpers below handle color sampling, pixel blitting,
 * and string rendering respectively.
 *
 * Tube half geometry:
 *   Physical half  : 80 × 80 px  (LCD_WIDTH × LCD_HEIGHT/2)
 *   U8g2 buffer    : 128 wide × 64 tall, 1 bpp column-major tiles
 *   Blit offset    : dst_y + 8 px → centres the 64-row block in each 80-row half
 */

/* Extract the theme's foreground text color from its '1' digit image.
 *
 * Strategy:
 *   1. Sample the background brightness from the four corner pixels of the
 *      image (corners are reliably background on any digit glyph).
 *   2. If the background is BRIGHT  → return the DARKEST  pixel in the image
 *      (the text stroke on a light-background theme).
 *      If the background is DARK    → return the BRIGHTEST pixel in the image
 *      (the accent color on a dark-background theme).
 *
 * This correctly handles both dark-bg/light-text and light-bg/dark-text themes
 * without any per-theme configuration.
 *
 * Luminance weights: 2r + g + 2b normalises RGB565's 5/6/5 bit depths so R,G,B
 * contribute roughly equally and no channel biases the bright/dark selection.
 *
 * Memoised by theme name — runs once per theme switch, not every render tick. */
/* Themes whose mid-tone background fools the bright/dark classifier.
 * Add entries here instead of fighting the heuristic.  Values are RGB565. */
static const struct { const char *theme; uint16_t color; bool light; } s_fg_overrides[] = {
    /* tan bg lum≈87 < threshold 93 → misclassified as dark; JPEG ringing picks white */
    { "RetroPaper", 0x30E2, true },   /* dark ink brown #321C11 from Numbers/1.jpg */
};

static uint16_t ht_sample_theme_color(const char *theme)
{
    if (theme && theme[0] && strcmp(theme, s_theme_color_memo_theme) == 0)
        return s_theme_color_memo_color;

    /* "Segments" has no Numbers/1.jpg to sample (no on-disk assets at all) —
     * use its own configured on-color directly instead of falling through
     * to the JPEG-sampling path below, which would return the "not cached
     * yet" 0xFFFF fallback and retry every single call forever (there is no
     * image that will ever arrive to cache). Also populates the memo, like
     * the JPEG path does (background is always black, so never "light") —
     * without this, ht_theme_is_light("Segments") always compared against a
     * stale memo_theme and returned false by accident, not by computing it. */
    if (theme && !strcmp(theme, "Segments")) {
        uint16_t color = wl_rgb565(s_seg_on_r, s_seg_on_g, s_seg_on_b);
        strncpy(s_theme_color_memo_theme, theme, sizeof(s_theme_color_memo_theme) - 1);
        s_theme_color_memo_theme[sizeof(s_theme_color_memo_theme) - 1] = '\0';
        s_theme_color_memo_color = color;
        s_theme_color_memo_light = false;
        return color;
    }

    for (size_t i = 0; i < sizeof(s_fg_overrides) / sizeof(s_fg_overrides[0]); i++) {
        if (theme && strcmp(theme, s_fg_overrides[i].theme) == 0)
            return s_fg_overrides[i].color;
    }

    char path[256];
    display_path_number(path, sizeof(path), theme, 1);
    int w = 0, h = 0;
    const uint8_t *px = img_cache_get(path, &w, &h);
    if (!px || w <= 0 || h <= 0)
        return 0xFFFF;   /* not cached yet — don't memoise, retry next tick */

    /* ── Step 1: background brightness from four corners ── */
    int corners[4] = {
        0,                          /* top-left     */
        (w - 1),                    /* top-right    */
        (h - 1) * w,                /* bottom-left  */
        (h - 1) * w + (w - 1),     /* bottom-right */
    };
    uint32_t bg_lum = 0;
    for (int i = 0; i < 4; i++) {
        int ci = corners[i];
        uint16_t c = ((uint16_t)px[ci * 2] << 8) | px[ci * 2 + 1];
        uint32_t r = (c >> 11) & 0x1Fu;
        uint32_t g = (c >>  5) & 0x3Fu;
        uint32_t b =  c        & 0x1Fu;
        bg_lum += (r << 1) + g + (b << 1);
    }
    bg_lum /= 4;   /* average corner luminance, 0..187 */

    /* Threshold: >93 (~50% of max) = bright background */
    bool bright_bg = (bg_lum > 93);

    /* ── Step 2: scan for brightest or darkest pixel ── */
    uint16_t best     = bright_bg ? 0xFFFF : 0x0000;
    uint32_t best_lum = bright_bg ? UINT32_MAX : 0;

    int n = w * h;
    for (int i = 0; i < n; i++) {
        uint16_t c = ((uint16_t)px[i * 2] << 8) | px[i * 2 + 1];
        uint32_t r = (c >> 11) & 0x1Fu;
        uint32_t g = (c >>  5) & 0x3Fu;
        uint32_t b =  c        & 0x1Fu;
        uint32_t lum = (r << 1) + g + (b << 1);
        if (bright_bg ? (lum < best_lum) : (lum > best_lum)) {
            best_lum = lum;
            best     = c;
        }
    }

    /* Sanity fallback: if the chosen color is too close to the background
     * (near-identical luminance), the image is essentially monochrome —
     * fall back to white on dark or black on light. */
    uint16_t color;
    if (bright_bg)
        color = (best_lum > 80) ? 0x0000 : best;   /* darkest too light → black */
    else
        color = (best_lum < 8)  ? 0xFFFF : best;   /* brightest too dark → white */

    strncpy(s_theme_color_memo_theme, theme ? theme : "",
            sizeof(s_theme_color_memo_theme) - 1);
    s_theme_color_memo_theme[sizeof(s_theme_color_memo_theme) - 1] = '\0';
    s_theme_color_memo_color = color;
    s_theme_color_memo_light = bright_bg;
    return color;
}

/* True when the theme's background is light, i.e. ht_sample_theme_color()
 * picks a dark "ink" color (not the same as a dark color: RedDigits' red
 * scores low on luminance but sits on a black background). False until
 * Numbers/1 is cached. */
static bool ht_theme_is_light(const char *theme)
{
    for (size_t i = 0; i < sizeof(s_fg_overrides) / sizeof(s_fg_overrides[0]); i++)
        if (theme && strcmp(theme, s_fg_overrides[i].theme) == 0)
            return s_fg_overrides[i].light;
    ht_sample_theme_color(theme);   /* memoises s_theme_color_memo_light */
    return theme && theme[0] && strcmp(theme, s_theme_color_memo_theme) == 0 &&
           s_theme_color_memo_light;
}

/* Blits exactly `rows` rows of the U8g2 1-bpp buffer to tube at absolute
 * tube row y_tube, without adding any centring margin.
 * Used by the label and region-text helpers that need arbitrary y positions.
 *
 * bg_rgb565: optional decoded RGB565 background image (LCD_WIDTH × LCD_HEIGHT,
 *            big-endian, as returned by img_cache_get).  When non-NULL each
 *            U8g2 zero-bit pixel is replaced by the corresponding background
 *            pixel from the source image rather than solid black.  Pass NULL
 *            for a solid-black background (original behaviour).              */
static void ht_blit_at(int tube, const uint8_t *tile_buf, int rows, int y_tube,
                        uint16_t fg, const uint8_t *bg_rgb565)
{
    /* Clamp to the physical tube height.  Without this, a blit that starts
     * near the bottom (e.g. HALF+23=103 with rows=64 → 167 > LCD_HEIGHT=160)
     * would (a) read past the end of the 80×160×2-byte bg_rgb565 buffer and
     * (b) send extra pixel data to the ST7735 after its window closes, which
     * some panel variants wrap to a visible row, producing a phantom color bar. */
    if (y_tube < 0 || y_tube >= LCD_HEIGHT) return;   /* no negative-index bg reads */
    if (BURNIN_HELD(tube) && !s_bi_bypass) return;
    if (rows > LCD_HEIGHT - y_tube) rows = LCD_HEIGHT - y_tube;

    fg = wl_apply_px(fg, tube, s_gamma_lut_active[tube]);
    uint8_t fg_hi = (uint8_t)(fg >> 8);
    uint8_t fg_lo = (uint8_t)(fg & 0xFF);
    const int BUF_W = 128;
    select_tube(tube);
    uint8_t ox = (uint8_t)((int)LCD_OFFSET_X + (int)s_burnin_shift_x
                            + (int)s_col_offsets[tube] + (int)s_profile_col_off[tube]);
    uint8_t oy = (uint8_t)((int)LCD_OFFSET_Y + (int)s_row_offsets[tube] + (int)s_profile_row_off[tube] + y_tube);
    open_lcd_window(ox, oy, (uint8_t)LCD_WIDTH, (uint8_t)rows);
    uint8_t line[LCD_WIDTH * 2];
    for (int row = 0; row < rows; row++) {
        int tile_row = row / 8;
        int bit      = row % 8;
        for (int col = 0; col < LCD_WIDTH; col++) {
            bool lit = (tile_buf[tile_row * BUF_W + col] >> bit) & 1;
            if (lit) {
                line[col * 2]     = fg_hi;
                line[col * 2 + 1] = fg_lo;
            } else if (bg_rgb565) {
                /* Sample the corresponding pixel from the background image.
                 * Layout: big-endian RGB565, stride = LCD_WIDTH pixels.     */
                int bg_idx = ((y_tube + row) * LCD_WIDTH + col) * 2;
                line[col * 2]     = bg_rgb565[bg_idx];
                line[col * 2 + 1] = bg_rgb565[bg_idx + 1];
            } else {
                line[col * 2]     = 0x00;
                line[col * 2 + 1] = 0x00;
            }
        }
        spi_tx_sync(line, sizeof(line));
    }
    deselect_all();
}

/* Height (rows) reserved for an "In" / "Out" label rendered with
 * u8g2_font_logisoso20_tf.  logisoso20: ascent=20, |descent|=4 → 24 rows.
 * Must match the blit_h computed inside ht_draw_label().                    */
#define HT_LABEL_H  24

/* Render a short label string (e.g. "In" / "Out") centred horizontally using
 * u8g2_font_logisoso20_tf (ascent=20, descent=−4, total glyph height=24 px).
 * y_tube: absolute tube row where the top of the label should appear.
 * bg: optional RGB565 background buffer (see ht_blit_at); NULL = solid black.*/
static void ht_draw_label(int tube, const char *str, int y_tube, uint16_t fg,
                           const uint8_t *bg)
{
    u8g2_ClearBuffer(&s_u8g2);
    u8g2_SetFont(&s_u8g2, u8g2_font_logisoso20_tf);
    int ascent  = (int)u8g2_GetAscent(&s_u8g2);
    int descent = (int)u8g2_GetDescent(&s_u8g2);   /* negative */
    int blit_h  = ascent - descent;                 /* = HT_LABEL_H */
    /* UTF-8 width/draw so localised labels with Latin-1 glyphs (e.g. the
     * Finnish "Sisä") render correctly — DrawStr would treat each byte as a
     * separate Latin-1 glyph and mangle multi-byte UTF-8 sequences. */
    u8g2_uint_t w = u8g2_GetUTF8Width(&s_u8g2, str);
    int x = ((int)LCD_WIDTH - (int)w) / 2;
    if (x < 0) x = 0;
    /* Place baseline at `ascent` so glyphs start at buffer row 0.           */
    u8g2_DrawUTF8(&s_u8g2, (u8g2_uint_t)x, (u8g2_uint_t)ascent, str);
    ht_blit_at(tube, u8g2_GetBufferPtr(&s_u8g2), blit_h, y_tube, fg, bg);
}

/* Render a UTF-8 string centred horizontally (within LCD_WIDTH=80 px) and
 * vertically within a band of `height` rows placed at absolute tube row y_tube.
 * font: pointer to any compiled-in U8g2 font constant.
 * Blits at most 64 rows (the U8g2 buffer height limit).
 * bg: optional RGB565 background buffer (see ht_blit_at); NULL = solid black.*/
static void ht_draw_str_at(int tube, const char *str, int y_tube, int height,
                            const uint8_t *font, uint16_t fg,
                            const uint8_t *bg)
{
    const int BUF_H = 64;
    int blit_h = (height < BUF_H) ? height : BUF_H;

    u8g2_ClearBuffer(&s_u8g2);
    u8g2_SetFont(&s_u8g2, font);

    u8g2_uint_t str_w = u8g2_GetUTF8Width(&s_u8g2, str);
    int x = ((int)LCD_WIDTH - (int)str_w) / 2;
    if (x < 0) x = 0;

    int ascent  = (int)u8g2_GetAscent(&s_u8g2);
    int descent = (int)u8g2_GetDescent(&s_u8g2);   /* negative */
    /* Vertical centre within blit_h. */
    int y = (blit_h + ascent + descent) / 2;
    if (y < ascent) y = ascent;
    if (y > BUF_H)  y = BUF_H;

    u8g2_DrawUTF8(&s_u8g2, (u8g2_uint_t)x, (u8g2_uint_t)y, str);
    ht_blit_at(tube, u8g2_GetBufferPtr(&s_u8g2), blit_h, y_tube, fg, bg);
}

/* ── Localised weekday abbreviation (tube-6 WEEKDATE panel) ───────────────
 * Returns a short (≤3-char) day-of-week label for the given ISO 639-1 language
 * code and tm_wday (0=Sunday … 6=Saturday).  Every glyph is ASCII or Latin-1
 * Supplement (é á í ì ç å ö ä ø æ), which u8g2_font_logisoso28_tf (_tf = full
 * glyph set, 0x20–0xFF) renders correctly through the UTF-8-aware
 * ht_draw_str_at().  Abbreviations are kept ≤3 chars so they fit the 80-px tube
 * at logisoso28.  Unknown or empty language codes fall back to English. */
static const char *weekday_abbrev(const char *lang, int wday)
{
    if (wday < 0 || wday > 6) wday = 1;   /* defensive: default to Monday */

    /* Index order matches tm_wday: 0=Sun, 1=Mon, … 6=Sat. */
    static const char *const en[7] = { "Sun","Mon","Tue","Wed","Thu","Fri","Sat" };
    static const char *const de[7] = { "So","Mo","Di","Mi","Do","Fr","Sa" };
    static const char *const fr[7] = { "Dim","Lun","Mar","Mer","Jeu","Ven","Sam" };
    static const char *const es[7] = { "Dom","Lun","Mar","Mié","Jue","Vie","Sáb" };
    static const char *const it[7] = { "Dom","Lun","Mar","Mer","Gio","Ven","Sab" };
    static const char *const pt[7] = { "Dom","Seg","Ter","Qua","Qui","Sex","Sáb" };
    static const char *const nl[7] = { "Zo","Ma","Di","Wo","Do","Vr","Za" };
    static const char *const sv[7] = { "Sön","Mån","Tis","Ons","Tor","Fre","Lör" };
    static const char *const no[7] = { "Søn","Man","Tir","Ons","Tor","Fre","Lør" };
    static const char *const da[7] = { "Søn","Man","Tir","Ons","Tor","Fre","Lør" };
    static const char *const fi[7] = { "Su","Ma","Ti","Ke","To","Pe","La" };
    static const char *const pl[7] = { "Nd","Pn","Wt","Sr","Cz","Pt","So" };   /* Sr = Śr: only Latin-1 glyphs exist in this font */

    if (lang && lang[0]) {
        if      (!strcmp(lang, "de")) return de[wday];
        else if (!strcmp(lang, "fr")) return fr[wday];
        else if (!strcmp(lang, "es")) return es[wday];
        else if (!strcmp(lang, "it")) return it[wday];
        else if (!strcmp(lang, "pt")) return pt[wday];
        else if (!strcmp(lang, "nl")) return nl[wday];
        else if (!strcmp(lang, "sv")) return sv[wday];
        else if (!strcmp(lang, "no")) return no[wday];
        else if (!strcmp(lang, "da")) return da[wday];
        else if (!strcmp(lang, "fi")) return fi[wday];
        else if (!strcmp(lang, "pl")) return pl[wday];
    }
    return en[wday];
}

/* ── Localised month abbreviation (tube-6 WeatherLive date panel) ─────────
 * 3-char month label for the given language code and tm_mon (0=Jan … 11=Dec).
 * Only ASCII and the accents already used by weekday_abbrev (ä é) appear, so
 * logisoso28_tf renders them; anything riskier (û) is spelled ASCII (Aou).
 * Unknown/empty language falls back to English. */
static const char *month_abbrev(const char *lang, int mon)
{
    if (mon < 0 || mon > 11) mon = 0;

    static const char *const en[12] = { "Jan","Feb","Mar","Apr","May","Jun","Jul","Aug","Sep","Oct","Nov","Dec" };
    static const char *const de[12] = { "Jan","Feb","Mär","Apr","Mai","Jun","Jul","Aug","Sep","Okt","Nov","Dez" };
    static const char *const fr[12] = { "Jan","Fév","Mar","Avr","Mai","Jun","Jul","Aou","Sep","Oct","Nov","Déc" };
    static const char *const es[12] = { "Ene","Feb","Mar","Abr","May","Jun","Jul","Ago","Sep","Oct","Nov","Dic" };
    static const char *const it[12] = { "Gen","Feb","Mar","Apr","Mag","Giu","Lug","Ago","Set","Ott","Nov","Dic" };
    static const char *const pt[12] = { "Jan","Fev","Mar","Abr","Mai","Jun","Jul","Ago","Set","Out","Nov","Dez" };
    static const char *const nl[12] = { "Jan","Feb","Mrt","Apr","Mei","Jun","Jul","Aug","Sep","Okt","Nov","Dec" };
    static const char *const sv[12] = { "Jan","Feb","Mar","Apr","Maj","Jun","Jul","Aug","Sep","Okt","Nov","Dec" };
    static const char *const no[12] = { "Jan","Feb","Mar","Apr","Mai","Jun","Jul","Aug","Sep","Okt","Nov","Des" };
    static const char *const da[12] = { "Jan","Feb","Mar","Apr","Maj","Jun","Jul","Aug","Sep","Okt","Nov","Dec" };
    static const char *const fi[12] = { "Tam","Hel","Maa","Huh","Tou","Kes","Hei","Elo","Syy","Lok","Mar","Jou" };
    static const char *const pl[12] = { "Sty","Lut","Mar","Kwi","Maj","Cze","Lip","Sie","Wrz","Paz","Lis","Gru" };   /* Paz = Paź (no Latin Extended glyphs) */

    if (lang && lang[0]) {
        if      (!strcmp(lang, "de")) return de[mon];
        else if (!strcmp(lang, "fr")) return fr[mon];
        else if (!strcmp(lang, "es")) return es[mon];
        else if (!strcmp(lang, "it")) return it[mon];
        else if (!strcmp(lang, "pt")) return pt[mon];
        else if (!strcmp(lang, "nl")) return nl[mon];
        else if (!strcmp(lang, "sv")) return sv[mon];
        else if (!strcmp(lang, "no")) return no[mon];
        else if (!strcmp(lang, "da")) return da[mon];
        else if (!strcmp(lang, "fi")) return fi[mon];
        else if (!strcmp(lang, "pl")) return pl[mon];
    }
    return en[mon];
}

/* ── Localised "Indoor"/"Outdoor" label (tube-6 H/T panels) ───────────────
 * Short label drawn above the indoor / outdoor temperature+humidity panels.
 * Kept ≤4 chars so it fits the 80-px tube at logisoso20.  Rendered through
 * ht_draw_label()'s UTF-8 path, so Latin-1 glyphs (ä) display correctly.
 * indoor=true → "In"-style, false → "Out"-style.  Unknown/empty language
 * falls back to English.  ß is deliberately avoided (spelled "ss"). */
static const char *inout_label(const char *lang, bool indoor)
{
    if (lang && lang[0]) {
        if      (!strcmp(lang, "de")) return indoor ? "Inn"  : "Auss";
        else if (!strcmp(lang, "fr")) return indoor ? "Int"  : "Ext";
        else if (!strcmp(lang, "es")) return indoor ? "Int"  : "Ext";
        else if (!strcmp(lang, "it")) return indoor ? "Int"  : "Est";
        else if (!strcmp(lang, "pt")) return indoor ? "Int"  : "Ext";
        else if (!strcmp(lang, "nl")) return indoor ? "Bin"  : "Bui";
        else if (!strcmp(lang, "sv")) return indoor ? "Inne" : "Ute";
        else if (!strcmp(lang, "no")) return indoor ? "Inne" : "Ute";
        else if (!strcmp(lang, "da")) return indoor ? "Inde" : "Ude";
        else if (!strcmp(lang, "fi")) return indoor ? "Sisä" : "Ulko";
        else if (!strcmp(lang, "pl")) return indoor ? "Wew"  : "Zew";
    }
    return indoor ? "In" : "Out";
}


/* ── NOAA solar calculator ───────────────────────────────────────────────────
 * Computes local sunrise and sunset as minutes past midnight (0–1439).
 * lat_deg / lon_deg: WGS-84 decimal degrees (N/E positive).
 * t: local struct tm for the desired date; uses tm_year/mon/mday/gmtoff.
 * Returns -1 for both outputs on polar day/night (sun never crosses horizon). */
/* ── cx_stamp_update_indicator ───────────────────────────────────────────────
 * Panels rendered via ht_blit_at (weekdate, H/T, sunrise/sunset) bypass
 * display_show_digit(), so they never trigger the 4-row red stripe that
 * display_show_digit() applies automatically.  Worse, the H/T humidity blit
 * and the weekdate date blit both extend to row 159, overwriting whatever
 * display_show_image() had drawn there.
 * Called from render_cx_panel() for whichever tube it just rendered — tube 5
 * in single-panel 24H-Custom mode, or tubes 4 AND 5 in dual-panel mode (one
 * call per tube, each after ALL blits for that tube are complete) — to
 * re-stamp the indicator when s_update_indicator is active.  No-op when
 * inactive.                                                                  */
static void cx_stamp_update_indicator(int tube)
{
    if (!s_update_indicator) return;
    if (BURNIN_HELD(tube) && !s_bi_bypass) return;
    select_tube(tube);
    uint8_t ox = (uint8_t)((int)LCD_OFFSET_X + (int)s_burnin_shift_x
                            + (int)s_col_offsets[tube] + (int)s_profile_col_off[tube]);
    uint8_t oy = (uint8_t)((int)LCD_OFFSET_Y + (int)s_row_offsets[tube] + (int)s_profile_row_off[tube]);
    open_lcd_window(ox, (uint8_t)(oy + LCD_HEIGHT - 4), (uint8_t)LCD_WIDTH, 4);
    uint8_t redline[LCD_WIDTH * 2];
    for (int x = 0; x < LCD_WIDTH; x++) { redline[x*2] = 0xF8; redline[x*2+1] = 0x00; }
    for (int row = 0; row < 4; row++) {
        spi_tx_sync(redline, sizeof(redline));
    }
    deselect_all();
}

/* ── render_cx_panel ─────────────────────────────────────────────────────────
 * Render the current 24H-Custom info panel onto the given tube — tube 5 (the
 * rightmost tube) in single-panel mode, or tube 4 as well in dual-panel mode.
 * Each panel occupies the full 80×160 display by compositing two 80×80 halves:
 *
 *   WEATHER  — Full tube (80×160) : current weather condition icon JPEG.
 *              Falls back to black when weather API has no data.
 *
 *   WEEKDATE — Rows   0– 79 : day name — "Sun" … "Sat"
 *                            U8g2 logisoso28, centred in 64-row band (rows 8–71)
 *                            composited over AMPM/blank.jpg background.
 *              Rows  80–159 : date "DDMM" or "MMDD" (no separator; follows date_format)
 *                            U8g2 logisoso28, centred in 64-row band (rows 88–151)
 *                            composited over AMPM/blank.jpg background.
 *              Color auto-sampled from Numbers/0.jpg centre pixel.
 *
 *   INDOOR   — Rows  10– 33 : "In" label   (logisoso20, HT_LABEL_H=24 px, +10 shift)
 *              Rows  34– 89 : indoor temperature   (logisoso28, 56-px band)
 *              Rows  90–153 : indoor humidity       (logisoso28, centred in 64-px blit)
 *              Color auto-sampled from the theme's Numbers/0.jpg centre pixel.
 *
 *   OUTDOOR H/T — Rows  10– 33 : "Out" label  (logisoso20, HT_LABEL_H=24 px, +10 shift)
 *              Rows  34– 89 : outdoor temperature  (logisoso28, 56-px band)
 *              Rows  90–153 : outdoor humidity     (logisoso28, centred in 64-px blit)
 *              Color auto-sampled from Numbers/0.jpg centre pixel.
 *              Falls back to black when weather API has no data.
 *
 * panel_id is an index into the ordered list [weather, weekdate, ht, temp,
 * sunrise, push]; the caller resolves which concrete panel this maps to.       */
/* Render one 24H-Custom info panel onto `lcd_tube` (5 = rightmost, 4 = the
 * 2nd-from-right in dual mode).  `enabled[CFG_CXP_COUNT]` is the caller's panel set
 * (tube6_panel_* or tube5_panel_*); `panel_id` indexes the enabled entries;
 * `*last_kind` tracks the previously drawn kind for that tube so backgrounds
 * are cleared only on a panel switch. */
/* Defined later (with the WeatherLive renderer): the shared 80×160 scratch
 * framebuffer and the temperature-panel drawing, reused here so the asset-theme
 * Outdoor Temperature panel renders identically to the WeatherLive one. */
static uint8_t *wl_fb(void);
static void wl_text(uint8_t *fb, int cx, int by, const uint8_t *font,
                    const char *str, int r, int g, int b, uint16_t ft_px);
static void wl_draw_temp_scaled(uint8_t *fb, int temp_disp, int zone_cy,
                                 int r, int g, int b,
                                 const int ft_px[4], const int u8_cap[4]);
static void wl_suntime(uint8_t *fb, int top, bool rising, const char *timestr,
                       int r, int g, int b);
static void wl_temp_panel(uint8_t *fb, int temp_disp, bool range_ok,
                          int dmin_disp, int dmax_disp);
static void wl_humidity_panel(uint8_t *fb, int hum);
static void wl_wind_panel(uint8_t *fb, int wind_kph, const char *unit, int r, int g, int b);
static void wl_aqi_panel(uint8_t *fb, int aqi, bool european, int fg_r, int fg_g, int fg_b);
static void wl_outdoor_ht_panel(uint8_t *fb, const char *lang, int temp_disp, int hum, bool valid,
                                int fg_r, int fg_g, int fg_b);
static void wl_station_panel(uint8_t *fb, const char *lang, const char *setting, const char *wind_unit, int fg_r, int fg_g, int fg_b);
static void wl_energy_panel(uint8_t *fb, bool show_solar, bool show_batt, int fg_r, int fg_g, int fg_b);
static void wl_outlook_panel(uint8_t *fb, int fg_r, int fg_g, int fg_b);
static void outlook_rect(uint8_t *fb, int x0, int y0, int w, int h, uint16_t c);

/* Per-frame render state set by render_weatherlive at the top of each frame.
 * Defaults reflect legacy WeatherLive behaviour (white glyphs, dark shadow). */
static bool    s_wl_is_custom  = false;
static uint8_t s_wl_glyph_r = 255, s_wl_glyph_g = 255, s_wl_glyph_b = 255;
static uint8_t s_wl_font_r  = 255, s_wl_font_g  = 255, s_wl_font_b  = 255;
static bool    s_wl_shadow   = true;
static uint8_t s_wl_shadow_r = 0,  s_wl_shadow_g = 0,  s_wl_shadow_b = 0;
/* "Ink" panels: set by render_cx_panel() on a light-background image theme
 * (e.g. RetroPaper), where text is dark ink on paper — wl_temp_panel() then
 * draws its normally-white temperature and pale lo/hi labels in s_wl_font. */
static bool    s_wl_ink      = false;
/* Shadow blur radius (1..4), independently of shadow color. Threaded into
 * every shadow-drawing path (wl_text's u8g2 blur, fr_draw_text/fr_draw_
 * glyph_centered's shared fr_blit) as `shadow_size`; 2 reproduces the fixed
 * blur every one of those paths hardcoded before this control existed. */
static uint8_t s_wl_shadow_size = 2;
/* Clock-digit-glyph shadow — independent of s_wl_shadow (font/text shadow,
 * above). Split so users can tune digit and font shadows separately (e.g. a
 * dark digit + dark shadow combo alongside a light font color, which would
 * otherwise be forced to share the dark shadow and read as low-contrast). */
static bool    s_wl_glyph_shadow   = true;
static uint8_t s_wl_glyph_shadow_r = 0,  s_wl_glyph_shadow_g = 0,  s_wl_glyph_shadow_b = 0;
static uint8_t s_wl_glyph_shadow_size = 2;  /* independent of s_wl_shadow_size, same 1..4 range */
static char    s_wl_bg_theme[32] = "";
static char    s_wl_bg_png_cached[256] = ""; /* path of last successfully decoded PNG bg */
static uint8_t *s_wl_bg_png_buf        = NULL; /* RGB565 cache in PSRAM for custom PNG bg */
/* Custom face "CustomColor" background: solid fill or one of a handful of
 * gradients, baked once into a PSRAM cache like the PNG background above,
 * rebaked only when the fill type/colors actually change. */
static char    s_wl_bg_fill[16] = "solid";
static uint8_t s_wl_bg_color1_r = 0, s_wl_bg_color1_g = 0, s_wl_bg_color1_b = 0;
static uint8_t s_wl_bg_color2_r = 60, s_wl_bg_color2_g = 60, s_wl_bg_color2_b = 120;
static char    s_wl_bg_color_cache_key[64] = ""; /* "fill:r,g,b:r,g,b" of the currently baked buffer */
static uint8_t *s_wl_bg_color_buf       = NULL;  /* RGB565 cache in PSRAM for solid/gradient bg */
/* FreeType face id for the active custom digit font; -1 = no custom font (u8g2 logisoso). */
static int s_ft_face_id = -1;      /* the INFO face: labels and info panels (everything that goes through wl_text and the fr_* text calls) */
static int s_ft_clock_id = -1;     /* the CLOCK face: the big clock digits only (wl_glyph) */

/* "DotMatrix" theme's configured on/off colors — refreshed unconditionally
 * once per display_task tick (regardless of app mode/theme) so they're
 * always current by the time display_show_image()'s DotMatrix intercept or
 * wl_text()'s dm branch reads them. Defaults match config_mgr's. */
static uint8_t s_dm_on_r = 255, s_dm_on_g = 255, s_dm_on_b = 255;
static uint8_t s_dm_off_r = 25, s_dm_off_g = 25, s_dm_off_b = 25;
/* True only when cfg->theme == "DotMatrix"; set at the top of render_cx_panel()
 * and gates wl_text()'s dm rendering branch (see wl_text()). */
static bool s_wl_dm_active = false;
/* "Segments" theme's configured on/off colors — same refresh convention as
 * s_dm_on_r/s_dm_off_r above. */
static uint8_t s_seg_on_r = 255, s_seg_on_g = 255, s_seg_on_b = 255;
static uint8_t s_seg_off_r = 25, s_seg_off_g = 25, s_seg_off_b = 25;

/* DotMatrix never wants soft-shadow bloom — every cell is already a hard-
 * edged on/off square, so a blurred drop shadow behind it makes no visual
 * sense. Used in place of a bare `s_wl_shadow` check anywhere that raw-pixel
 * icon drawing (range-track gauges, marker lumps, etc.) isn't already routed
 * through an explicit is_dm fork. */
static inline bool wl_shadow_on(void) { return s_wl_shadow && !s_wl_dm_active; }

/* Desired cap height (pixels) for full-tube clock-digit glyphs.
 * Passed as px_size to fr_draw_glyph_centered; the font_render layer
 * calibrates each loaded face so '0' renders at exactly this height. */
#define WL_FT_BIG_PX  FR_DIGIT_CAP_PX

/* Map a u8g2 font pointer to a target pixel-height for FreeType when wl_text()
 * is routed through font_render.  fr_draw_text applies norm_ratio on top, so
 * passing the u8g2 nominal size here produces the same rendered cap-height as
 * the logisoso bitmap font — the norm_ratio correction handles decorative fonts
 * (e.g. Jim Nightshade) automatically. */
static uint16_t ft_px_for_u8g2(const uint8_t *font)
{
    if (font == u8g2_font_logisoso42_tf) return 42;
    if (font == u8g2_font_logisoso28_tf) return 28;
    if (font == u8g2_font_logisoso24_tf) return 24;
    if (font == u8g2_font_logisoso20_tf) return 20;
    if (font == u8g2_font_logisoso16_tf) return 16;
    return 28;
}

/* Load or switch the TTF faces; flushes the glyph cache when either changes. The clock digits use cfg->custom_font. The info text uses
 * cfg->custom_info_font when a drawn clock face (WeatherLive / Custom) is on and one is set, otherwise the same font as the clock (on an asset theme custom_font
 * is the info font already, its digits being images). font_render keeps up to four faces and returns the same id for the same file. */
static void wl_refresh_ft_face(const nextube_config_t *cfg)
{
    const bool drawn_face = (cfg->clock_face[0] != '\0');   /* WeatherLive / Custom; an asset theme's digits are images */
    const char *clock_name = cfg->custom_font;
    const char *info_name  = (drawn_face && cfg->custom_info_font[0]) ? cfg->custom_info_font : cfg->custom_font;
    static char    s_seen_clock[64] = { 1 }, s_seen_info[64] = { 1 };   /* names resolved last time (1 = never) */
    static int64_t s_seen_retry_us;
    const bool want_info = info_name[0] && strcmp(info_name, "builtin") != 0;
    if (!strcmp(clock_name, s_seen_clock) && !strcmp(info_name, s_seen_info)) {
        const bool missing = (clock_name[0] && s_ft_clock_id < 0) || (want_info && s_ft_face_id < 0);
        if (!missing || esp_timer_get_time() < s_seen_retry_us) return;
    }
    snprintf(s_seen_clock, sizeof(s_seen_clock), "%s", clock_name);
    snprintf(s_seen_info,  sizeof(s_seen_info),  "%s", info_name);
    s_seen_retry_us = esp_timer_get_time() + 5000000;

    int cid = -1, iid = -1;
    char path[128];
    if (clock_name[0]) { snprintf(path, sizeof(path), "/spiffs/fonts/%s", clock_name); cid = fr_load_face(path); }
    if (info_name[0] && strcmp(info_name, "builtin") != 0) { snprintf(path, sizeof(path), "/spiffs/fonts/%s", info_name); iid = fr_load_face(path); }   /* "builtin" = Logisoso for the info text */
    if (cid == s_ft_clock_id && iid == s_ft_face_id) return;
    fr_cache_flush();
    if (s_ft_clock_id >= 0 && s_ft_clock_id != cid && s_ft_clock_id != iid) fr_unload_face(s_ft_clock_id);
    if (s_ft_face_id >= 0 && s_ft_face_id != iid && s_ft_face_id != cid) fr_unload_face(s_ft_face_id);
    s_ft_clock_id = cid;
    s_ft_face_id  = iid;
}

/* Forward declarations for WeatherLive types/functions needed by render_cx_panel,
 * which is defined above the full WeatherLive implementation block. */
typedef struct wl_scene_s wl_scene_t;
static uint16_t wl_rgb565(int r, int g, int b);
static void wl_paint_background(uint8_t *fb, int tube, const wl_scene_t *sc);
static void wl_tube_sky(int tube);
static void wl_tube_str(int tube, const uint8_t *font, const char *str, int by);

/* Cached scene from the last render_weatherlive() frame — lets render_cx_panel
 * repaint the live sky as the CX-panel background. Written once per frame by
 * render_weatherlive(). */
static wl_scene_t s_wl_last_scene;
static bool       s_wl_scene_valid = false;

/* Cached colon ON/OFF framebuffers for the static-custom-face fast blink path.
 * Populated by wl_render_colon_tube(); pushed by wl_show_colon_blink().        */
static uint8_t *s_wl_colon_on_buf      = NULL;
static uint8_t *s_wl_colon_off_buf     = NULL;
static int16_t  s_wl_colon_bx0        = 0, s_wl_colon_by0 = 0;
static int16_t  s_wl_colon_bw         = 0, s_wl_colon_bh  = 0;
static bool     s_wl_colon_cache_valid = false;

/* Returns true when the active clock face uses the WeatherLive animated sky as
 * its background, so CX panels can substitute the sky for blank.jpg / black. */
static bool cx_is_wl_sky(const nextube_config_t *cfg)
{
    /* True for WeatherLive theme and for the Custom clockface.
     * Custom always uses the WL renderer; its background may be a static
     * theme image (via s_wl_bg_theme) rather than the animated sky.        */
    return (strncmp(cfg->theme, "WeatherLive", 11) == 0) ||
           (strcmp(cfg->clock_face, "custom") == 0);
}

/* Seed a raw framebuffer: paint WL sky or copy/clear blank.jpg into fb. */
static void seed_fb_blank(uint8_t *fb, const char *path)
{
    int bw, bh;
    const uint8_t *br = img_cache_get(path, &bw, &bh);
    if (br && bw == LCD_WIDTH && bh == LCD_HEIGHT)
        memcpy(fb, br, (size_t)LCD_WIDTH * LCD_HEIGHT * 2);
    else
        memset(fb, 0, (size_t)LCD_WIDTH * LCD_HEIGHT * 2);
}

static void cx_seed_framebuf(uint8_t *fb, int tube, const nextube_config_t *cfg)
{
    if (cx_is_wl_sky(cfg) && s_wl_scene_valid) {
        wl_paint_background(fb, tube, &s_wl_last_scene);
    } else {
        char bg_path[256];
        snprintf(bg_path, sizeof(bg_path), "/images/themes/%s/AMPM/blank.jpg", cfg->theme);
        seed_fb_blank(fb, bg_path);
    }
}

/* Load text-panel background: returns pointer usable as anti-alias bg for
 * ht_draw_* calls. Returns NULL on failure; caller must handle the empty tube. */
static const uint8_t *cx_load_text_bg(int tube, const nextube_config_t *cfg)
{
    if (cx_is_wl_sky(cfg) && s_wl_scene_valid) {
        uint8_t *fb = wl_fb();
        if (fb) {
            wl_paint_background(fb, tube, &s_wl_last_scene);
            display_show_digit(tube, fb, LCD_WIDTH, LCD_HEIGHT);
            return fb;
        }
        return NULL;
    }
    char bg_path[256];
    snprintf(bg_path, sizeof(bg_path), "/images/themes/%s/AMPM/blank.jpg", cfg->theme);
    int bw = 0, bh = 0;
    const uint8_t *bg = img_cache_get(bg_path, &bw, &bh);
    if (bw != LCD_WIDTH || bh != LCD_HEIGHT) return NULL;
    display_show_image(tube, bg_path);
    return bg;
}

/* Unpack RGB565 color to 8-bit channels. */
static void rgb565_to_rgb8(uint16_t c, int *r, int *g, int *b)
{
    *r = ((c >> 11) & 31) * 255 / 31;
    *g = ((c >>  5) & 63) * 255 / 63;
    *b = ( c        & 31) * 255 / 31;
}

/* Foreground color as separate 8-bit RGB channels (used by wl_*_panel helpers). */
static void cx_fg_rgb8(const nextube_config_t *cfg, int *r, int *g, int *b)
{
    if (cx_is_wl_sky(cfg) && s_wl_scene_valid) {
        *r = s_wl_font_r; *g = s_wl_font_g; *b = s_wl_font_b;
    } else {
        rgb565_to_rgb8(ht_sample_theme_color(cfg->theme), r, g, b);
    }
}

/* Convert Celsius to the display unit. */
static float to_display_temp(float celsius, bool use_fahrenheit)
{
    return use_fahrenheit ? celsius * 9.0f / 5.0f + 32.0f : celsius;
}

static void render_cx_panel(const nextube_config_t *cfg, const struct tm *t,
                             int lcd_tube, const bool enabled[CFG_CXP_COUNT],
                             uint8_t panel_id, int8_t *last_kind)
{
    /* Same burn-in/snow guard as wl_draw_tube()/wl_draw_panel() — avoids a
     * push-then-immediately-overwrite flicker race. Unlike those, this
     * function pushes per-blit (ht_blit/ht_blit_at) rather than once at the
     * end, so the guard has to sit here at the top. */
    if ((s_burnin_mask | s_snow_mask) & (1u << lcd_tube)) return;

    /* Keep the active TTF face in sync with cfg->custom_font even though this
     * is an asset (non-Custom/WeatherLive) theme: the outdoor temp/humidity/
     * wind/AQI/combined-H-T panel kinds below reuse the SAME wl_text()-based
     * drawing code as the WeatherLive renderer, which is otherwise the only
     * caller of wl_refresh_ft_face().  Without this, s_ft_face_id would be a
     * stale leftover from whatever theme/clock-face was last active instead
     * of reflecting the current setting.  Cheap no-op when unchanged. */
    wl_refresh_ft_face(cfg);

    /* "DotMatrix" theme: gate wl_text()'s dot-matrix branch for the duration
     * of this render (kinds 3/6/7/8/9 below reuse wl_text() via the shared
     * wl_*_panel() functions). Kinds 1/2/4 use their own explicit is_dm
     * fork instead, since they don't go through wl_text() at all. */
    s_wl_dm_active = !strcmp(cfg->theme, "DotMatrix");

    /* Image themes: the WeatherLive-derived panels below (kinds 3/6/7/8/9)
     * otherwise inherit whatever text shadow/font state the WeatherLive or
     * Custom face last left behind. Pin it to the theme instead — white
     * text with the dark shadow over a dark theme, or, over a light one
     * (dark sampled "ink" color, e.g. RetroPaper), ink text with no shadow:
     * a dark halo around dark ink on paper only smudges it. Restored on
     * exit so WeatherLive's own state is untouched. */
    const bool    sv_shadow = s_wl_shadow, sv_ink = s_wl_ink;
    const uint8_t sv_sr = s_wl_shadow_r, sv_sg = s_wl_shadow_g, sv_sb = s_wl_shadow_b;
    const uint8_t sv_ss = s_wl_shadow_size;
    const uint8_t sv_fr = s_wl_font_r, sv_fg = s_wl_font_g, sv_fb = s_wl_font_b;
    if (!(cx_is_wl_sky(cfg) && s_wl_scene_valid)) {
        int ir, ig, ib;
        cx_fg_rgb8(cfg, &ir, &ig, &ib);
        s_wl_ink = ht_theme_is_light(cfg->theme);
        s_wl_shadow = !s_wl_ink;
        s_wl_shadow_r = s_wl_shadow_g = s_wl_shadow_b = 0;
        s_wl_shadow_size = 2;
        /* "Segments" (like DotMatrix above) has its own real, user-configured
         * accent color — cx_fg_rgb8() already resolved ir/ig/ib to it. The
         * ink/white choice below is a light-vs-dark-background heuristic
         * that always picks white for a dark background; not meaningful for
         * a theme with its own color, so use it outright instead of white. */
        bool is_seg = !strcmp(cfg->theme, "Segments");
        s_wl_font_r = (s_wl_ink || is_seg) ? (uint8_t)ir : 255;
        s_wl_font_g = (s_wl_ink || is_seg) ? (uint8_t)ig : 255;
        s_wl_font_b = (s_wl_ink || is_seg) ? (uint8_t)ib : 255;
    }

    /* Resolve panel_id → concrete panel kind by walking the caller's enabled[].
     * Order: 0=weather, 1=weekdate, 2=indoor H/T, 3=outdoor temp+Hi/Lo,
     * 4=sunrise, 5=externally-pushed image, 6=outdoor humidity, 7=wind,
     * 8=air quality, 9=outdoor H/T (combined), 10=rain / snow outlook, 11=station. */
    int kind = -1;
    int count = 0;
    for (int i = 0; i < CFG_CXP_COUNT; i++) {
        if (enabled[i]) {
            if (count == (int)panel_id) { kind = i; break; }
            count++;
        }
    }
    if (kind < 0) kind = 1;   /* fallback: weekdate */

    const int HALF = LCD_HEIGHT / 2;   /* 80 */
    const int push_idx = (lcd_tube == 5) ? 1 : 0;   /* tube6=LCD5→1, tube5=LCD4→0 */

    /* Weather-dependent panels (0 = icon, 3 = outdoor temp+Hi/Lo, 6 = humidity,
     * 7 = wind, 9 = outdoor H/T) with no data yet — cold boot: the first fetch
     * takes 10 s to minutes — render the weekdate panel in their slot instead
     * of a black tube. Day + date only need the RTC-seeded clock, valid from
     * the first tick. Self-healing: once weather_get() turns valid, the real
     * panel renders on its next rotation (and *last_kind tracking forces the
     * bg clear). */
    if (kind == 0 || kind == 3 || kind == 6 || kind == 7 || kind == 9) {
        const weather_data_t *w = weather_get();
        if (!w || !w->valid) kind = 1;
    }
    /* Pushed-image panel with nothing pushed yet → show weekdate until the first
     * /api/cx_image arrives, so an enabled-but-empty tube isn't a black slot. */
    if (kind == 5 && !s_cx_push_valid[push_idx]) kind = 1;

    /* Indoor H/T panel (2) depends on the SHT30 sensor rather than the
     * weather API, so it needs its own cold-boot/self-heal check here
     * instead of the weather_get() guard above: if the sensor read fails,
     * fall back to the weekdate panel so *last_kind still gets recorded
     * and the tube doesn't repaint on every tick while the sensor is
     * simply absent. */
    if (kind == 2) {
        sht30_reading_t s_probe;
        if (!sht30_get(&s_probe)) kind = 1;
    }

    if (kind == 0) {
        /* ── Weather icon panel ─────────────────────────────────────────────
         * Displays the current weather condition icon full-tube (80×160).   */
        const weather_data_t *w = weather_get();
        {
            const char *icon = (w && w->icon[0] != '\0') ? w->icon : "sun";
            char path[256];
            display_path_weather(path, sizeof(path), cfg->theme, icon);
            display_show_image(lcd_tube, path);
        }

    } else if (kind == 1) {
        /* ── Week/Date panel — three stacked lines over blank.jpg ────────────
         * Mirrors the WeatherLive weekdate layout:
         *   line 1 (rows   2– 52) : weekday abbrev — "Sun" … "Sat"
         *   line 2 (rows  55–105) : day-of-month OR localised month abbrev
         *   line 3 (rows 108–158) : the other of the two
         * The day/month stack ORDER follows Network › Date format:
         *   "MM/DD/YY" (US)   → month over day
         *   "DD/MM/YY" (intl) → day over month
         * DotMatrix theme: all three lines drawn as dot-matrix text into the
         * shared framebuffer instead (see is_dm below); otherwise U8g2
         * logisoso28.  Background: theme's AMPM/blank.jpg (rows between bands
         * keep the full theme image).  Color: auto-sampled from Numbers/0.jpg.
         * Fallback: solid black fill if blank.jpg absent. */
        const char *day = weekday_abbrev(cfg->language, t->tm_wday);
        const char *mon = month_abbrev(cfg->language, t->tm_mon);
        char dd[12];
        snprintf(dd, sizeof(dd), "%02d", t->tm_mday);

        /* US date format → month over day; international → day over month. */
        bool us_fmt = (strcmp(cfg->date_format, "MM/DD/YY") == 0);
        const char *line2 = us_fmt ? mon : dd;
        const char *line3 = us_fmt ? dd  : mon;

        if (s_wl_dm_active) {
            uint8_t *fb = wl_fb();
            if (!fb) { if (kind != *last_kind) display_fill(lcd_tube, 0x0000); goto cx_tube6_done; }
            memset(fb, 0, (size_t)LCD_WIDTH * LCD_HEIGHT * 2);
            /* Three lines share one tube — pick whichever needs the
             * tightest pitch (a long month/weekday name in some languages
             * may only fit at cell=1) and use that for all three, plus the
             * grid backdrop, so the whole tube reads as one dot density
             * instead of three independently-sized lines. */
            int cell = dm_fit_cell(day);
            if (dm_fit_cell(line2) < cell) cell = dm_fit_cell(line2);
            if (dm_fit_cell(line3) < cell) cell = dm_fit_cell(line3);
            dm_paint_grid_bg(fb, cell, 1, s_dm_off_r, s_dm_off_g, s_dm_off_b);
            dm_draw_text_p_on(fb, 40, 28,  day,   cell, s_dm_on_r, s_dm_on_g, s_dm_on_b);
            dm_draw_text_p_on(fb, 40, 80,  line2, cell, s_dm_on_r, s_dm_on_g, s_dm_on_b);
            dm_draw_text_p_on(fb, 40, 132, line3, cell, s_dm_on_r, s_dm_on_g, s_dm_on_b);
            display_show_digit(lcd_tube, fb, LCD_WIDTH, LCD_HEIGHT);
        } else {
            /* wl_text() — the SAME TTF-aware text drawing already used below
             * by kinds 3/6/7/8/9, and by wl_draw_panel()'s own WLP_WEEKDATE
             * (the WeatherLive-sky version of this exact panel) — instead of
             * ht_draw_str_at(), which always drew the fixed u8g2 bitmap font
             * (logisoso28) regardless of cfg->custom_font.
             *
             * Color: cx_fg_rgb8(), freshly resolved here — NOT s_wl_font_r/
             * g/b, which the top of this function pins to white for every
             * asset theme except a light "ink" one or Segments (the
             * white/shadow convention kinds 3/6/7/8/9 want, matching their
             * WeatherLive sky counterparts). ht_draw_str_at() never had that
             * forcing — every asset theme's Day & Date always showed the
             * theme's own sampled accent color (e.g. Nixie's amber glow),
             * same as cx_fg_rgb8() resolves via ht_sample_theme_color(),
             * which already carries its own Segments special case. Using
             * s_wl_font_r/g/b here silently turned that color white on
             * every non-Segments dark theme. Same fg_r/g/b pattern as kinds
             * 7 (wind) and 8 (AQI) below. */
            int fg_r, fg_g, fg_b;
            cx_fg_rgb8(cfg, &fg_r, &fg_g, &fg_b);

            uint8_t *fb = wl_fb();
            if (!fb) { if (kind != *last_kind) display_fill(lcd_tube, 0x0000); goto cx_tube6_done; }
            cx_seed_framebuf(fb, lcd_tube, cfg);

            int by1, by2, by3;
            if (s_ft_face_id >= 0) { by1 =  54; by2 = 108; by3 = 162; }
            else                   { by1 =  40; by2 =  94; by3 = 148; }
            wl_text(fb, 40, by1, u8g2_font_logisoso28_tf, day,   fg_r, fg_g, fg_b, 40);
            wl_text(fb, 40, by2, u8g2_font_logisoso28_tf, line2, fg_r, fg_g, fg_b, 40);
            wl_text(fb, 40, by3, u8g2_font_logisoso28_tf, line3, fg_r, fg_g, fg_b, 40);
            display_show_digit(lcd_tube, fb, LCD_WIDTH, LCD_HEIGHT);
        }

    } else if (kind == 2) {
        /* ── Indoor H/T panel — U8g2 embedded font ──────────────────────── */
        /* Rows  10– 33 : "In" label   (logisoso20, HT_LABEL_H=24 rows, +10 shift)
         * Rows  34– 89 : indoor temperature  (logisoso28, 56-row band)
         * Rows  90–153 : indoor humidity     (logisoso28, centred in 64-px blit)
         * Color auto-sampled from the theme's Numbers/0.jpg centre pixel.
         * The 60 *-sm.jpg symbol files previously required by this panel are
         * no longer needed and have been removed from the filesystem image.  */
        sht30_reading_t s;
        if (!sht30_get(&s)) {
            if (kind != *last_kind) display_fill(lcd_tube, 0x0000);
            goto cx_tube6_done;
        }

        bool use_f = (strcmp(cfg->temp_format, "Fahrenheit") == 0);
        int  temp  = (int)lroundf(to_display_temp(s.temp_c, use_f));
        if (temp >  99) temp =  99;
        if (temp < -99) temp = -99;
        int hum = (int)(s.humidity + 0.5f);
        if (hum > 99) hum = 99;
        if (hum <  0) hum = 0;
        char hbuf[8];
        snprintf(hbuf, sizeof(hbuf), "%d%%", hum);

        if (s_wl_dm_active) {
            uint8_t *fb = wl_fb();
            if (!fb) { if (kind != *last_kind) display_fill(lcd_tube, 0x0000); goto cx_tube6_done; }
            memset(fb, 0, (size_t)LCD_WIDTH * LCD_HEIGHT * 2);
            const char *label = inout_label(cfg->language, true);
            /* No "C"/"F" unit letter for this theme — just the number and
             * degree mark. Separate from the shared tbuf (which non-DM
             * themes still need the letter on). */
            char dm_tbuf[16];
            snprintf(dm_tbuf, sizeof(dm_tbuf), "%d\xc2\xb0", temp);
            int cell = dm_fit_cell(label);
            if (dm_fit_cell(dm_tbuf) < cell) cell = dm_fit_cell(dm_tbuf);
            if (dm_fit_cell(hbuf) < cell) cell = dm_fit_cell(hbuf);
            dm_paint_grid_bg(fb, cell, 1, s_dm_off_r, s_dm_off_g, s_dm_off_b);
            /* Evenly spaced: tube divided into 3 equal zones (160/3), each
             * element centred in its own zone, rather than the old
             * asymmetric 28/64/129 spacing. */
            dm_draw_text_p_on(fb, 40, 27, label, cell, s_dm_on_r, s_dm_on_g, s_dm_on_b);
            dm_draw_text_p_on(fb, 40, 80, dm_tbuf, cell, s_dm_on_r, s_dm_on_g, s_dm_on_b);
            dm_draw_text_p_on(fb, 40, 133, hbuf, cell, s_dm_on_r, s_dm_on_g, s_dm_on_b);
            display_show_digit(lcd_tube, fb, LCD_WIDTH, LCD_HEIGHT);
        } else {
            /* wl_text()/wl_draw_temp_scaled() — the SAME TTF-aware drawing
             * wl_draw_panel()'s WLP_INDOOR_HT uses, and the same freshly
             * resolved cx_fg_rgb8() color the WEEKDATE/wind/AQI panels use —
             * instead of ht_draw_label()/ht_draw_str_at(), the fixed u8g2
             * bitmap path, which ignored cfg->custom_font entirely. Drops
             * the "°F"/"°C" unit letter this panel used to show (just the
             * number + degree mark now), matching how the outdoor combined
             * H/T panel (kind 9) already renders — one convention instead
             * of two. */
            uint8_t *fb = wl_fb();
            if (!fb) { if (kind != *last_kind) display_fill(lcd_tube, 0x0000); goto cx_tube6_done; }
            cx_seed_framebuf(fb, lcd_tube, cfg);

            int fg_r, fg_g, fg_b;
            cx_fg_rgb8(cfg, &fg_r, &fg_g, &fg_b);

            wl_text(fb, 40, 28, u8g2_font_logisoso20_tf,
                    inout_label(cfg->language, true), fg_r, fg_g, fg_b, 20);
            static const int s_ht_ft_px[4]  = { 55, 55, 36, 28 };
            static const int s_ht_u8_cap[4] = { 42, 42, 28, 28 };
            wl_draw_temp_scaled(fb, temp, 64, fg_r, fg_g, fg_b, s_ht_ft_px, s_ht_u8_cap);
            int by_h = (s_ft_face_id >= 0) ? 129 + 7 * 32 / 10 : 129 + 14;
            wl_text(fb, 40, by_h, u8g2_font_logisoso28_tf, hbuf, fg_r, fg_g, fg_b, 32);

            display_show_digit(lcd_tube, fb, LCD_WIDTH, LCD_HEIGHT);
        }

    } else if (kind == 3) {
        /* ── Outdoor temperature panel — identical to the WeatherLive TEMP panel
         * (current temp + degree ring over today's Hi/Lo range track + marker +
         * lo/hi numbers), rendered into the shared framebuffer over the theme's
         * AMPM/blank.jpg background via the SAME wl_temp_panel() drawing code.
         * Validity ensured by the cold-boot guard above.                     */
        const weather_data_t *ow = weather_get();   /* validity ensured by guard above */
        {
            uint8_t *fb = wl_fb();
            if (!fb) { if (kind != *last_kind) display_fill(lcd_tube, 0x0000); goto cx_tube6_done; }

            cx_seed_framebuf(fb, lcd_tube, cfg);

            bool use_f     = (strcmp(cfg->temp_format, "Fahrenheit") == 0);
            int  temp_disp = (int)lroundf(to_display_temp(ow->temp_c,    use_f));
            int  dmin_disp = (int)lroundf(to_display_temp(ow->day_min_c, use_f));
            int  dmax_disp = (int)lroundf(to_display_temp(ow->day_max_c, use_f));

            wl_temp_panel(fb, temp_disp, ow->day_range_valid, dmin_disp, dmax_disp);
            display_show_digit(lcd_tube, fb, LCD_WIDTH, LCD_HEIGHT);
        }

    } else if (kind == 4) {
        /* ── Sunrise + Sunset combined panel ────────────────────────────────
         * Top half    : sunrise icon + local rise time "HH:MM"
         * Bottom half : sunset  icon + local set  time "HH:MM"
         * Solar times via NOAA algorithm from geocoded lat/lon; falls back to
         * "--:--" until the weather task has resolved the configured city.
         * Background: AMPM/blank.jpg.  Color: theme's Numbers/0 centre px.  */
        float lat = 0.0f, lon = 0.0f;
        bool have_loc = weather_get_location(&lat, &lon);

        char rise_str[8] = "--:--";
        char set_str[8]  = "--:--";
        if (have_loc) {
            int rise_min = 0, set_min = 0;
            sun_calc_solar(lat, lon, t, &rise_min, &set_min);
            if (rise_min >= 0)
                snprintf(rise_str, sizeof(rise_str), "%02d:%02d",
                         (rise_min / 60) % 24, rise_min % 60);
            if (set_min >= 0)
                snprintf(set_str, sizeof(set_str), "%02d:%02d",
                         (set_min / 60) % 24, set_min % 60);
        }

        if (s_wl_dm_active) {
            /* Dedicated sunrise/sunset icons (not the Hi/Lo panel's up/down
             * arrows — those are a separate glyph pair) above the time
             * string in each half. Whole tube gets a uniform dot-grid
             * backdrop at cell=1/gap=1 — the smallest pitch anything here
             * uses — and the icon (previously cell=2/gap=1, a visibly
             * coarser grid than the text next to it) is scaled down to
             * match, so the icon, the time, and the empty background all
             * read as one continuous grid instead of two dot densities
             * stitched together over black. Time is a single "HH:MM" line
             * (with colon) rather than the stacked hour/minute quad used
             * elsewhere — there's no separate icon-sharing constraint here
             * forcing that split, and a single line is more legible. */
            uint8_t *fb = wl_fb();
            if (!fb) { if (kind != *last_kind) display_fill(lcd_tube, 0x0000); goto cx_tube6_done; }
            memset(fb, 0, (size_t)LCD_WIDTH * LCD_HEIGHT * 2);
            dm_paint_grid_bg(fb, 1, 1, s_dm_off_r, s_dm_off_g, s_dm_off_b);
            /* Icons keep their own larger footprint (scale=2 → each of the
             * 7x14 cells becomes a 2x2 block of small dots) instead of
             * shrinking down to the time text's cell=1 pitch. */
            dm_draw_glyph_on_scaled(fb, 40, 27, DM_CP_ICON_SUNRISE, 1, 1, 2, true, s_dm_on_r, s_dm_on_g, s_dm_on_b);
            dm_draw_text_on(fb, 40, 68,  rise_str, s_dm_on_r, s_dm_on_g, s_dm_on_b);
            dm_draw_glyph_on_scaled(fb, 40, 107, DM_CP_ICON_SUNSET, 1, 1, 2, true, s_dm_on_r, s_dm_on_g, s_dm_on_b);
            dm_draw_text_on(fb, 40, 148, set_str,  s_dm_on_r, s_dm_on_g, s_dm_on_b);
            display_show_digit(lcd_tube, fb, LCD_WIDTH, LCD_HEIGHT);
        } else {
            /* wl_suntime() — icon + wl_text()-drawn time, the same TTF-aware
             * function wl_draw_panel()'s WLP_SUNRISE uses — instead of
             * ht_draw_suntime(), which baked the time string into a fixed
             * u8g2 bitmap alongside the icon with no cfg->custom_font
             * support at all. Same fresh cx_fg_rgb8() color kinds 1/2/7/8
             * use. Top half: sunrise (fb row 14), bottom half: sunset (fb
             * row HALF+14) — same rows ht_draw_suntime() used. */
            uint8_t *fb = wl_fb();
            if (!fb) { if (kind != *last_kind) display_fill(lcd_tube, 0x0000); goto cx_tube6_done; }
            cx_seed_framebuf(fb, lcd_tube, cfg);

            int fg_r, fg_g, fg_b;
            cx_fg_rgb8(cfg, &fg_r, &fg_g, &fg_b);

            wl_suntime(fb, 14,        /*rising=*/true,  rise_str, fg_r, fg_g, fg_b);
            wl_suntime(fb, HALF + 14, /*rising=*/false, set_str,  fg_r, fg_g, fg_b);
            display_show_digit(lcd_tube, fb, LCD_WIDTH, LCD_HEIGHT);
        }

    } else if (kind == 5) {
        /* ── Externally-pushed image (POST /api/cx_image?tube=5|6) ───────────
         * On WeatherLive sky face: composite the logo over the sky by keying out
         * near-black pixels (typical social-media icon black background).
         * On asset themes: blit the decoded 80×160 RGB565 push buffer directly. */
        if (cx_is_wl_sky(cfg) && s_wl_scene_valid) {
            uint8_t *fb = wl_fb();
            if (fb) {
                wl_paint_background(fb, lcd_tube, &s_wl_last_scene);
                if (s_cx_push_mutex) xSemaphoreTake(s_cx_push_mutex, portMAX_DELAY);
                if (s_cx_push_valid[push_idx] && s_cx_push_buf[push_idx]) {
                    const uint16_t *src = (const uint16_t *)s_cx_push_buf[push_idx];
                    uint16_t *dst = (uint16_t *)fb;
                    for (int i = 0; i < LCD_WIDTH * LCD_HEIGHT; i++) {
                        uint16_t px = src[i];
                        int r5 = (px >> 11) & 31, g6 = (px >> 5) & 63, b5 = px & 31;
                        if ((r5 + (g6 >> 1) + b5) > 8) dst[i] = px;
                    }
                }
                if (s_cx_push_mutex) xSemaphoreGive(s_cx_push_mutex);
                display_show_digit(lcd_tube, fb, LCD_WIDTH, LCD_HEIGHT);
            } else {
                if (s_cx_push_mutex) xSemaphoreTake(s_cx_push_mutex, portMAX_DELAY);
                if (s_cx_push_valid[push_idx] && s_cx_push_buf[push_idx])
                    display_show_digit(lcd_tube, s_cx_push_buf[push_idx], LCD_WIDTH, LCD_HEIGHT);
                else display_fill(lcd_tube, 0x0000);
                if (s_cx_push_mutex) xSemaphoreGive(s_cx_push_mutex);
            }
        } else {
            if (s_cx_push_mutex) xSemaphoreTake(s_cx_push_mutex, portMAX_DELAY);
            if (s_cx_push_valid[push_idx] && s_cx_push_buf[push_idx])
                display_show_digit(lcd_tube, s_cx_push_buf[push_idx], LCD_WIDTH, LCD_HEIGHT);
            else
                display_fill(lcd_tube, 0x0000);
            if (s_cx_push_mutex) xSemaphoreGive(s_cx_push_mutex);
        }

    } else if (kind == 6) {
        /* ── Outdoor humidity panel — identical to the WeatherLive HUMIDITY panel
         * (water-drop symbol with "%" over the value), rendered into the shared
         * framebuffer over the theme's AMPM/blank.jpg via the SAME
         * wl_humidity_panel() drawing code. */
        const weather_data_t *ow = weather_get();   /* validity ensured by guard above */
        uint8_t *fb = wl_fb();
        if (!fb) { if (kind != *last_kind) display_fill(lcd_tube, 0x0000); goto cx_tube6_done; }

        cx_seed_framebuf(fb, lcd_tube, cfg);

        int fg_r, fg_g, fg_b;
        cx_fg_rgb8(cfg, &fg_r, &fg_g, &fg_b);
        wl_humidity_panel(fb, ow ? (int)lroundf(ow->humidity) : 0);
        display_show_digit(lcd_tube, fb, LCD_WIDTH, LCD_HEIGHT);

    } else if (kind == 7) {
        /* ── Wind panel — identical to the WeatherLive WIND panel (wind symbol
         * over the speed value), rendered into the shared framebuffer over the
         * theme's AMPM/blank.jpg via the SAME wl_wind_panel() drawing code. */
        const weather_data_t *ow = weather_get();   /* validity ensured by guard above */
        uint8_t *fb = wl_fb();
        if (!fb) { if (kind != *last_kind) display_fill(lcd_tube, 0x0000); goto cx_tube6_done; }

        cx_seed_framebuf(fb, lcd_tube, cfg);

        int fg_r, fg_g, fg_b;
        cx_fg_rgb8(cfg, &fg_r, &fg_g, &fg_b);
        wl_wind_panel(fb, ow ? (int)lroundf(ow->wind_kph) : 0, cfg->wind_unit, fg_r, fg_g, fg_b);
        display_show_digit(lcd_tube, fb, LCD_WIDTH, LCD_HEIGHT);

    } else if (kind == 8) {
        /* ── Air-quality panel — identical to the WeatherLive AQI panel, rendered
         * into the shared framebuffer over the theme's AMPM/blank.jpg via the
         * SAME wl_aqi_panel() drawing code.  weather_get_aqi() returns -1 until
         * the first fetch, so the panel shows "--" rather than a stale value
         * (no weekdate cold-boot fallback needed — it self-heals). */
        uint8_t *fb = wl_fb();
        if (!fb) { if (kind != *last_kind) display_fill(lcd_tube, 0x0000); goto cx_tube6_done; }

        cx_seed_framebuf(fb, lcd_tube, cfg);

        int fg_r, fg_g, fg_b;
        cx_fg_rgb8(cfg, &fg_r, &fg_g, &fg_b);
        bool eu;
        int  aqi = weather_get_aqi(&eu);
        wl_aqi_panel(fb, aqi, eu, fg_r, fg_g, fg_b);
        display_show_digit(lcd_tube, fb, LCD_WIDTH, LCD_HEIGHT);

    } else if (kind == 9) {
        /* ── Outdoor H/T panel (combined) — identical to the WeatherLive
         * OUTDOOR_HT panel, rendered into the shared framebuffer over the
         * theme's AMPM/blank.jpg via the SAME wl_outdoor_ht_panel() drawing
         * code.  Validity ensured by the cold-boot guard above. */
        const weather_data_t *ow = weather_get();   /* validity ensured by guard above */
        uint8_t *fb = wl_fb();
        if (!fb) { if (kind != *last_kind) display_fill(lcd_tube, 0x0000); goto cx_tube6_done; }

        cx_seed_framebuf(fb, lcd_tube, cfg);

        int fg_r, fg_g, fg_b;
        cx_fg_rgb8(cfg, &fg_r, &fg_g, &fg_b);
        bool use_f     = (strcmp(cfg->temp_format, "Fahrenheit") == 0);
        int  temp_disp = ow ? (int)lroundf(to_display_temp(ow->temp_c, use_f)) : 0;
        int  hum       = ow ? (int)lroundf(ow->humidity) : 0;
        wl_outdoor_ht_panel(fb, cfg->language, temp_disp, hum, ow != NULL, fg_r, fg_g, fg_b);
        display_show_digit(lcd_tube, fb, LCD_WIDTH, LCD_HEIGHT);

    } else if (kind == 10) {
        /* ── Rain / snow outlook — the SAME wl_outlook_panel() drawing code as the WeatherLive panel, over the theme's AMPM/blank.jpg.
         * Its data (Open-Meteo hourly) does not depend on the current-conditions provider, so there is no cold-boot weekdate fallback:
         * until the first fetch the panel shows "--". */
        uint8_t *fb = wl_fb();
        if (!fb) { if (kind != *last_kind) display_fill(lcd_tube, 0x0000); goto cx_tube6_done; }

        cx_seed_framebuf(fb, lcd_tube, cfg);

        int fg_r, fg_g, fg_b;
        cx_fg_rgb8(cfg, &fg_r, &fg_g, &fg_b);
        wl_outlook_panel(fb, fg_r, fg_g, fg_b);
        display_show_digit(lcd_tube, fb, LCD_WIDTH, LCD_HEIGHT);

    } else if (kind == 12) {
        /* ── Energy: grid balance, solar and battery, one zone per source that is pushed. Needs no weather data, so no weekdate fallback. */
        uint8_t *fb = wl_fb();
        if (!fb) { if (kind != *last_kind) display_fill(lcd_tube, 0x0000); goto cx_tube6_done; }

        cx_seed_framebuf(fb, lcd_tube, cfg);

        int fg_r, fg_g, fg_b;
        cx_fg_rgb8(cfg, &fg_r, &fg_g, &fg_b);
        wl_energy_panel(fb, cfg->energy_show_solar, cfg->energy_show_battery, fg_r, fg_g, fg_b);
        display_show_digit(lcd_tube, fb, LCD_WIDTH, LCD_HEIGHT);

    } else if (kind == 11) {
        /* ── Station: pressure + trend, wind direction + gust, rain today. Its data (pushed, or Open-Meteo for pressure and wind) does not
         * need the current-conditions fetch to have succeeded, so there is no weekdate fallback: missing fields show "--". */
        uint8_t *fb = wl_fb();
        if (!fb) { if (kind != *last_kind) display_fill(lcd_tube, 0x0000); goto cx_tube6_done; }

        cx_seed_framebuf(fb, lcd_tube, cfg);

        int fg_r, fg_g, fg_b;
        cx_fg_rgb8(cfg, &fg_r, &fg_g, &fg_b);
        wl_station_panel(fb, cfg->language, cfg->weather_station_units, cfg->wind_unit, fg_r, fg_g, fg_b);
        display_show_digit(lcd_tube, fb, LCD_WIDTH, LCD_HEIGHT);
    }

    *last_kind = (int8_t)kind;   /* record which panel was just drawn */

cx_tube6_done:
    s_wl_shadow = sv_shadow;  s_wl_ink = sv_ink;
    s_wl_shadow_r = sv_sr;  s_wl_shadow_g = sv_sg;  s_wl_shadow_b = sv_sb;
    s_wl_shadow_size = sv_ss;
    s_wl_font_r = sv_fr;  s_wl_font_g = sv_fg;  s_wl_font_b = sv_fb;

    /* Re-stamp the update indicator after every panel render.
     * ht_blit_at paths overwrite the bottom rows; display_fill misses it
     * entirely.  cx_stamp_update_indicator() is a no-op when inactive. */
    cx_stamp_update_indicator(lcd_tube);
}

/* ──────────────────────────────────────────────────────────────────────────
 * WeatherLive — procedural animated weather theme
 *
 * Unlike the asset themes (folders of JPEGs), WeatherLive draws everything from
 * primitives into an 80×160 RGB565 framebuffer per tube, then hands it to
 * display_show_digit() (which copies from PSRAM, applies per-tube gamma /
 * brightness, and streams it).  No image files are used.
 *
 * Slice 1 (this commit): vertical sky gradient behind the HH:MM clock, with
 * each glyph composited on top and outlined for legibility against the bright
 * background.  This proves the compositing path and the 6-tube redraw budget.
 * Later slices add the animated panorama (sun/clouds/rain/snow, day-night),
 * the tube-6 day-date / temp-range panels, and forecast-driven sky colors.
 * ────────────────────────────────────────────────────────────────────────── */

static inline uint16_t wl_rgb565(int r, int g, int b)
{
    if (r < 0) r = 0; else if (r > 255) r = 255;
    if (g < 0) g = 0; else if (g > 255) g = 255;
    if (b < 0) b = 0; else if (b > 255) b = 255;
    return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

/* Physical panorama geometry.  Active glass = 80 px wide ≈ 10.9 mm on the
 * 0.96" 80×160 panels (pitch ≈ 0.136 mm/px).  Between two lit areas there is
 * 1.5 mm of inactive border on each panel plus 13 mm of inter-panel spacing →
 * ~16 mm dead ≈ 118 px.  The sun/moon arc is laid out on a virtual canvas that
 * includes these gaps and is only drawn where it lands on glass, so the disc
 * arcs across the real device width and disappears into the gaps as it would
 * physically.  Lower WL_GAP_PX to visually tighten the gaps if the disc spends
 * too long hidden for your taste. */
#define WL_PITCH_MM_PER_PX  0.136f
#define WL_GAP_MM           (1.5f + 13.0f + 1.5f)
#define WL_GAP_PX           ((int)(WL_GAP_MM / WL_PITCH_MM_PER_PX + 0.5f))  /* ≈118 */
#define WL_TUBE_STRIDE      (LCD_WIDTH + WL_GAP_PX)   /* active + dead per tube */

/* Stylised weather scene shared across the six tubes (a left→right panorama).
 * Computed once per render in render_weatherlive() and handed to each tube. */
typedef struct wl_scene_s {
    int   tr, tg, tb;   /* sky color at the top     */
    int   hr, hg, hb;   /* sky color at the horizon */
    bool  body_show;    /* draw a sun/moon disc?     */
    bool  body_is_moon; /* true = render lunar phase shape; false = solid sun   */
    float moon_term;    /* terminator param = cos(2π·phase)                    */
    bool  moon_waxing;  /* bright limb on the right (true) or left (false)      */
    int   body_x;       /* disc centre X across the whole 6-tube panorama (px) */
    int   body_y;       /* disc centre Y (row 0..159)                          */
    int   body_r;       /* disc radius (px)                                    */
    int   br, bg, bb;   /* disc core color                                    */
    float anim_t;       /* continuous animation clock (seconds)                */
    int   ncloud;       /* number of drifting cloud clusters (0 = clear)       */
    int   cr, cg, cb;   /* cloud color                                        */
    int   ca;           /* cloud peak opacity (0..255)                         */
    int   precip;       /* 0 none · 1 rain · 2 snow                            */
    float precip_intensity; /* 0..1 — fraction of the shared particle pool
                              * actively drawn each frame (see weather_data_t's
                              * precip_mm comment)                            */
    float wind;         /* normalised wind 0..1 (drives drift + rain slant)    */
    float flash;        /* lightning flash intensity this frame 0..1           */
    int   night;        /* night-sky darkness 0..255 (drives star visibility)  */
} wl_scene_t;

static void wl_lerp3(const int a[3], const int b[3], int t /*0..255*/, int out[3])
{
    for (int i = 0; i < 3; i++) out[i] = a[i] + (b[i] - a[i]) * t / 255;
}

/* Sky palette driven by the real geocoded sunrise/sunset (minutes-of-day).
 * Warm dawn/dusk peak AT sunrise/sunset; a ±TW twilight window blends to/from
 * night and day.  Full day naturally holds between sunrise+TW and sunset−TW, so
 * the "day" length tracks the season/location (long in summer, short in winter)
 * instead of fixed clock hours.  Fills top + horizon RGB. */
static void wl_sky_palette(int mins, int sunrise, int sunset, int top[3], int hor[3])
{
    static const int NIGHT[3]   = {  6,  10,  28}, H_NIGHT[3] = { 18,  22,  50};
    static const int DAWN[3]    = { 70,  70, 120}, H_DAWN[3]  = {245, 150,  95};
    static const int DAY[3]     = { 58, 120, 190}, H_DAY[3]   = {175, 208, 240};
    static const int DUSK[3]    = { 55,  45,  95}, H_DUSK[3]  = {250, 120,  70};
    const int TW = 55;   /* twilight half-window (minutes) around sun events */

    int srA = sunrise - TW, srB = sunrise + TW;
    int ssA = sunset  - TW, ssB = sunset  + TW;

    if (mins < srA || mins >= ssB) {                       /* night */
        wl_lerp3(NIGHT, NIGHT, 0, top); wl_lerp3(H_NIGHT, H_NIGHT, 0, hor);
    } else if (mins < sunrise) {                           /* night → dawn */
        int t = (mins - srA) * 255 / (sunrise - srA);
        wl_lerp3(NIGHT, DAWN, t, top); wl_lerp3(H_NIGHT, H_DAWN, t, hor);
    } else if (mins < srB) {                               /* dawn → day */
        int t = (mins - sunrise) * 255 / (srB - sunrise);
        wl_lerp3(DAWN, DAY, t, top); wl_lerp3(H_DAWN, H_DAY, t, hor);
    } else if (mins < ssA) {                               /* full day (held) */
        wl_lerp3(DAY, DAY, 0, top); wl_lerp3(H_DAY, H_DAY, 0, hor);
    } else if (mins < sunset) {                            /* day → dusk */
        int t = (mins - ssA) * 255 / (sunset - ssA);
        wl_lerp3(DAY, DUSK, t, top); wl_lerp3(H_DAY, H_DUSK, t, hor);
    } else {                                               /* dusk → night */
        int t = (mins - sunset) * 255 / (ssB - sunset);
        wl_lerp3(DUSK, NIGHT, t, top); wl_lerp3(H_DUSK, H_NIGHT, t, hor);
    }
}

/* Alpha-blend an RGB color over an existing big-endian RGB565 pixel. */
static inline void wl_blend_px(uint8_t *px, int r, int g, int b, int a /*0..255*/)
{
    if (a <= 0) return;
    if (a > 255) a = 255;
    uint16_t bgc = ((uint16_t)px[0] << 8) | px[1];
    int R5 = (bgc >> 11) & 0x1F, G6 = (bgc >> 5) & 0x3F, B5 = bgc & 0x1F;
    R5 += ((r >> 3) - R5) * a >> 8;
    G6 += ((g >> 2) - G6) * a >> 8;
    B5 += ((b >> 3) - B5) * a >> 8;
    uint16_t c = (uint16_t)((R5 << 11) | (G6 << 5) | B5);
    px[0] = (uint8_t)(c >> 8); px[1] = (uint8_t)(c & 0xFF);
}

/* Soft-edged filled disc (a cloud puff): opacity peaks at the centre and fades
 * to zero at the radius.  Clipped to the 80×160 framebuffer. */
static void wl_cloud_lump(uint8_t *fb, int cx, int cy, int R,
                          int r, int g, int b, int peak_a)
{
    if (R <= 0) return;
    int ro = R * R;
    /* Reciprocal of ro in 16.16 fixed point so the per-pixel alpha falloff is a
     * multiply+shift instead of an integer divide (~32-cycle DIV) per pixel.
     * peak_a*(ro-d2) ≤ peak_a*ro and inv_ro ≤ 65536/ro, so the product is
     * bounded by peak_a*65536 (≈16.7M) — no uint32 overflow. */
    uint32_t inv_ro = ((uint32_t)1 << 16) / (uint32_t)ro;
    for (int y = cy - R; y <= cy + R; y++) {
        if (y < 0 || y >= LCD_HEIGHT) continue;
        uint8_t *row = fb + y * LCD_WIDTH * 2;
        for (int x = cx - R; x <= cx + R; x++) {
            if (x < 0 || x >= LCD_WIDTH) continue;
            int dx = x - cx, dy = y - cy, d2 = dx * dx + dy * dy;
            if (d2 >= ro) continue;
            int a = (int)(((uint32_t)(peak_a * (ro - d2)) * inv_ro) >> 16);
            wl_blend_px(row + x * 2, r, g, b, a);
        }
    }
}

/* ── Shared scene-building core ──────────────────────────────────────────────
 * Sunrise/sunset resolution, the twilight-aware night factor, and the sun/moon
 * arc placement used to appear near-verbatim in render_weatherlive() and both
 * branches of wl_ensure_scene(). Factored here so a future change to this
 * model (new twilight window, different arc shape, …) can't silently diverge
 * between the animated-clock path and the two static-scene paths.
 *
 * `t`    : real local time — always the actual clock, even under WeatherLive
 *          Demo (used for sun_calc_solar/sun_calc_moon_phase, which need a
 *          real date; only the caller's `mins` may be a virtual/accelerated
 *          value in demo mode, so it is taken as a separate parameter rather
 *          than derived from `t` here).
 * `mins`  : minutes-of-day driving the sky gradient/night/arc position —
 *           normally t->tm_hour*60+t->tm_min, but render_weatherlive()
 *           substitutes an accelerated virtual value while in Demo mode.
 * `out`   : scene struct — tr/tg/tb, hr/hg/hb, night, and all body_* fields
 *           are populated; other fields (precip/cloud/wind/flash/anim_t) are
 *           untouched since callers derive those independently.
 * `out_sunrise`/`out_sunset` : resolved sunrise/sunset (minutes-of-day),
 *           optional — pass NULL if the caller doesn't need them back. */
/* Geocoded sunrise/sunset (minutes-of-day) for date `t`, with the 6:00/19:00
 * fallback until a location is known or on polar day/night. `lat` is 0 when
 * there's no location. Shared by the scene builder and
 * display_wl_sun_events() so the web UI preview can never disagree with it. */
static void wl_sun_events(const struct tm *t, int *sunrise, int *sunset, float *lat_out)
{
    int SUNRISE = 360, SUNSET = 1140;
    float lat = 0.0f, lon = 0.0f;
    if (weather_get_location(&lat, &lon)) {
        int rise = -1, set = -1;
        sun_calc_solar(lat, lon, t, &rise, &set);
        if (rise >= 0 && set >= 0 && set > rise) { SUNRISE = rise; SUNSET = set; }
    }
    *sunrise = SUNRISE; *sunset = SUNSET; *lat_out = lat;
}

void display_wl_sun_events(int *sunrise, int *sunset, bool *south)
{
    struct tm t;
    ntp_get_local(&t);
    float lat;
    wl_sun_events(&t, sunrise, sunset, &lat);
    *south = lat < 0.0f;
}

static void wl_build_scene_core(const struct tm *t, int mins, wl_scene_t *out,
                                 int *out_sunrise, int *out_sunset)
{
    int SUNRISE, SUNSET;
    float lat;
    wl_sun_events(t, &SUNRISE, &SUNSET, &lat);

    int top[3], hor[3];
    wl_sky_palette(mins, SUNRISE, SUNSET, top, hor);
    out->tr = top[0]; out->tg = top[1]; out->tb = top[2];
    out->hr = hor[0]; out->hg = hor[1]; out->hb = hor[2];

    /* Night factor (0..255) for the stars: fully dark outside the ±TW
     * twilight windows, ramping to 0 across dawn/dusk so stars fade in/out
     * with the sky. Mirrors wl_sky_palette's TW window. */
    {
        const int TW = 55;
        int srA = SUNRISE - TW, srB = SUNRISE + TW;
        int ssA = SUNSET  - TW, ssB = SUNSET  + TW;
        int night;
        if      (mins < srA || mins >= ssB) night = 255;          /* deep night */
        else if (mins < srB) night = 255 * (srB - mins) / (srB - srA);  /* dawn */
        else if (mins < ssA) night = 0;                           /* full day   */
        else                 night = 255 * (mins - ssA) / (ssB - ssA);  /* dusk */
        if (night < 0)   night = 0;
        if (night > 255) night = 255;
        out->night = night;
    }

    /* Sun/moon arc — same SUNRISE/SUNSET; X sweeps the 6-tube panorama, Y arcs
     * with a parabola (highest at mid-span); at night a moon traces the same
     * path.  Virtual canvas spans all six active areas + the five inter-tube
     * gaps, so the arc sweeps the true physical width. */
    const int PANO_W    = LCD_COUNT * LCD_WIDTH + (LCD_COUNT - 1) * WL_GAP_PX;
    const int HORIZON_Y = 118;                        /* arc baseline row       */

    out->body_show    = false;
    out->body_is_moon = false;
    out->body_r       = 15;

    if (mins >= SUNRISE && mins < SUNSET) {
        /* Daytime: the sun arcs from sunrise (left) to sunset (right). */
        float frac = (float)(mins - SUNRISE) / (float)(SUNSET - SUNRISE);
        int   arc  = (int)(80.0f * 4.0f * frac * (1.0f - frac));
        out->body_show = true;
        out->body_x = (int)(frac * PANO_W);
        out->body_y = HORIZON_Y - arc;
        out->br = 255; out->bg = 228; out->bb = 120;        /* warm sun */
    } else {
        /* Night: real moon phase, positioned by phase relative to the sun.
         * A full moon transits at solar midnight (opposite the sun); a new moon
         * transits near noon (so it's absent from the night sky); the quarters
         * transit near dusk/dawn.  Moonrise/set ≈ transit ± 6.2 h. */
        float phase = sun_calc_moon_phase(t);
        out->moon_term   = cosf(2.0f * (float)M_PI * phase);
        out->moon_waxing = (phase <= 0.5f);
        if (lat < 0.0f) out->moon_waxing = !out->moon_waxing;   /* S-hemisphere mirror */

        int solar_noon = (SUNRISE + SUNSET) / 2;
        int transit    = (solar_noon + (int)(phase * 1440.0f)) % 1440;
        const int HALF_UP = 372;                      /* ~6.2 h either side */
        int mrise = (transit - HALF_UP + 1440) % 1440;
        int since = (mins - mrise + 1440) % 1440;     /* minutes into the up-window */
        if (since < 2 * HALF_UP) {                    /* moon above the horizon */
            float mfrac = (float)since / (float)(2 * HALF_UP);
            int   arc   = (int)(80.0f * 4.0f * mfrac * (1.0f - mfrac));
            out->body_show    = true;
            out->body_is_moon = true;
            out->body_x = (int)(mfrac * PANO_W);
            out->body_y = HORIZON_Y - arc;
            out->br = 230; out->bg = 234; out->bb = 248;     /* pale moon */
        }
        /* else: moon below the horizon → empty night sky (e.g. around new moon) */
    }

    if (out_sunrise) *out_sunrise = SUNRISE;
    if (out_sunset)  *out_sunset  = SUNSET;
}

/* Weather-icon → cloud/precipitation scene parameters, shared by
 * render_weatherlive() and both wl_ensure_scene() branches so the mapping
 * table can't drift between the animated-clock path and the static-scene
 * path. Does NOT touch flash or wind — callers set those separately since
 * that behaviour genuinely differs between call sites (lightning strikes and
 * live wind only animate on the clock face; wl_ensure_scene's non-clock
 * paths always show a calm, flash-free sky). */
static void wl_scene_clouds_from_icon(const char *ic, wl_scene_t *out)
{
    out->precip = 0; out->ncloud = 1; out->ca = 110;             /* default: clear, one wisp */
    out->cr = 245; out->cg = 248; out->cb = 255;
    if      (!strcmp(ic, "fewClouds"))      { out->ncloud = 2; out->ca = 150; }
    else if (!strcmp(ic, "overcastClouds")) { out->ncloud = 6; out->ca = 200; out->cr = 200; out->cg = 205; out->cb = 215; }
    else if (!strcmp(ic, "fog"))            { out->ncloud = 6; out->ca = 150; out->cr = 205; out->cg = 208; out->cb = 214; }
    else if (!strcmp(ic, "rain"))           { out->ncloud = 5; out->ca = 190; out->cr = 170; out->cg = 178; out->cb = 190; out->precip = 1; }
    else if (!strcmp(ic, "squalls"))        { out->ncloud = 5; out->ca = 200; out->cr = 160; out->cg = 168; out->cb = 182; out->precip = 1; }
    else if (!strcmp(ic, "thunderstorm"))   { out->ncloud = 6; out->ca = 210; out->cr = 140; out->cg = 146; out->cb = 160; out->precip = 1; }
    else if (!strcmp(ic, "snow"))           { out->ncloud = 5; out->ca = 190; out->cr = 210; out->cg = 215; out->cb = 225; out->precip = 2; }
}

/* Layers live wind speed, cloud cover %, and precipitation rate onto a
 * scene already populated by wl_scene_clouds_from_icon() — separate since
 * only the animated clock face adds lightning flashes on top; every call
 * site here uses real wind/cloud/precip either way.
 *
 * cloud_cover_pct/precip_mm default to -1, not 0 like wind_kph (see
 * weather_data_t's field comments) — this only refines the icon's ncloud/ca
 * when real data is available, falling back to a mid-range guess for
 * precip_intensity so a known-rainy icon doesn't render an empty particle
 * field for the first ~10 minutes after boot. */
static void wl_apply_live_weather(wl_scene_t *out, const weather_data_t *w)
{
    out->wind = (w && w->valid) ? w->wind_kph / 50.0f : 0.0f;
    if      (out->wind < 0.0f) out->wind = 0.0f;
    else if (out->wind > 1.0f) out->wind = 1.0f;

    if (w && w->cloud_cover_pct >= 0.0f) {
        float cc = w->cloud_cover_pct;
        if (cc > 100.0f) cc = 100.0f;
        out->ncloud = 1 + (int)(cc / 100.0f * 5.0f + 0.5f);    /* 1..6   */
        out->ca     = 90 + (int)(cc / 100.0f * 130.0f + 0.5f); /* 90..220 */
    }

    out->precip_intensity = (w && w->precip_mm >= 0.0f)
        ? 0.4f + (w->precip_mm / 2.5f) * 0.6f
        : 0.6f;
    if (out->precip_intensity > 1.0f) out->precip_intensity = 1.0f;
}

/* Precipitation particle field, in gap-aware panorama coords (every particle is
 * spawned on a panel, never in a gap).  Updated once per frame in
 * render_weatherlive(); drawn per-tube in wl_draw_tube(). */
#define WL_NPART 56
static struct { float x, y, vy; int8_t drift; } s_wl_part[WL_NPART];
static bool    s_wl_part_init = false;
static int64_t s_wl_last_us   = 0;

/* Shared 80×160 RGB565 scratch framebuffer (big-endian byte pairs). */
static uint8_t *s_wl_fb = NULL;
static uint8_t *wl_fb(void)
{
    if (!s_wl_fb) s_wl_fb = PSRAM_MALLOC(LCD_WIDTH * LCD_HEIGHT * 2);
    return s_wl_fb;
}

/* Controlled-boot splash, painted identically on every tube while the
 * display task's boot-readiness gate waits for the active mode's data
 * (NTP/weather/social — see the gate further down). A shape pulses
 * large-to-dot-to-large while rotating continuously, cycling shape
 * (circle/square/triangle) and color only at the dot, never mid-morph.
 * Reuses wl_fb()'s shared scratch buffer — safe since this only runs
 * before any per-mode rendering (WeatherLive included) begins for this
 * boot. */
static void draw_boot_splash(void)
{
    uint8_t *fb = wl_fb();
    if (!fb) return;

    memset(fb, 0x00, (size_t)LCD_WIDTH * LCD_HEIGHT * 2);   /* solid black backdrop */

    float t = (float)esp_timer_get_time() / 1000000.0f;

    /* One pulse (large -> dot -> large) every ARC_S seconds: fabsf() turns a
     * plain sine into a repeating 0..1..0 bounce with no negative half, so
     * consecutive arcs are identical instead of alternating up/down. */
    const float ARC_S = 1.2f;
    float scale = fabsf(sinf((float)M_PI * t / ARC_S));
    const int R_MAX = 20, R_MIN = 2, R_AA = 2;
    int R = R_MIN + (int)((float)(R_MAX - R_MIN) * scale + 0.5f);
    if (R < R_AA + 1) R = R_AA + 1;   /* keep the AA band inside the shape */

    /* Cycles a whole arc at a time (never interpolated) so the switch lands
     * while the shape is smallest. Square/triangle are true sharp-cornered
     * polygons (half-plane-distance tests), not a rounded superellipse
     * approximation. Shape (period 3) and color (period 5) are coprime, so
     * the full pairing takes 15 arcs (18 s) to repeat instead of an
     * obviously short loop. */
    long arc_index  = (long)(t / ARC_S);
    int  shape_kind = (int)(arc_index % 3);   /* 0=circle 1=square 2=triangle */

    /* Color steps white -> red -> green -> blue -> yellow -> white..., one
     * step every arc. */
    static const uint8_t COLORS[5][3] = {
        { 255, 255, 255 },   /* white  */
        { 255,  80,  80 },   /* red    */
        {  80, 255, 120 },   /* green  */
        { 100, 140, 255 },   /* blue   */
        { 255, 220,  60 },   /* yellow */
    };
    const uint8_t *col = COLORS[arc_index % 5];

    /* Continuous rotation, one full turn every ROT_S seconds — sampling the
     * pixel grid rotated by -theta equals rotating the shape by +theta, with
     * no per-shape state needed. Invisible on the (rotationally symmetric)
     * circle; only square/triangle arcs visibly spin. */
    const float ROT_S = 3.0f;
    float theta = t * (2.0f * (float)M_PI / ROT_S);
    float cs = cosf(-theta), sn = sinf(-theta);

    /* Triangle uses 3 half-plane tests (normals 120° apart, not +/- pairs
     * like the square's, so no fabsf() folding). TRI_SCALE corrects its
     * vertex reach from 2x inradius (visibly bigger than circle/square at
     * the same R) down to ~1.25R, close to the square's ~1.41R diagonal. */
    const float TRI_SCALE = 1.6f;
    const float TRI_NX[3] = { 0.0f, -0.8660254f,  0.8660254f };
    const float TRI_NY[3] = { 1.0f, -0.5f,       -0.5f       };

    const int cx = LCD_WIDTH / 2, cy = LCD_HEIGHT / 2;

    for (int y = cy - R - R_AA; y <= cy + R + R_AA; y++) {
        if (y < 0 || y >= LCD_HEIGHT) continue;
        for (int x = cx - R - R_AA; x <= cx + R + R_AA; x++) {
            if (x < 0 || x >= LCD_WIDTH) continue;
            float ox = (float)(x - cx), oy = (float)(y - cy);
            float rx = ox * cs - oy * sn;
            float ry = ox * sn + oy * cs;
            float px = rx / (float)R, py = ry / (float)R;
            float d;
            if (shape_kind == 0) {
                d = px * px + py * py;                          /* circle */
            } else if (shape_kind == 1) {
                d = fmaxf(fabsf(px), fabsf(py));                /* square */
            } else {
                float d0 = TRI_NX[0] * px + TRI_NY[0] * py;
                float d1 = TRI_NX[1] * px + TRI_NY[1] * py;
                float d2 = TRI_NX[2] * px + TRI_NY[2] * py;
                d = TRI_SCALE * fmaxf(d0, fmaxf(d1, d2));       /* triangle */
            }
            if (d > 1.15f) continue;               /* outside the shape + AA band */
            int a = (d <= 1.0f) ? 255 : (int)(255.0f * (1.15f - d) / 0.15f);
            wl_blend_px(fb + (y * LCD_WIDTH + x) * 2, col[0], col[1], col[2], a);
        }
    }

    for (int i = 0; i < LCD_COUNT; i++)
        display_show_digit(i, fb, LCD_WIDTH, LCD_HEIGHT);
}

/* Dirty-row SPI optimisation: per-tube previous-frame buffers (PSRAM).
 * display_show_digit_dirty() compares the new frame row-by-row against the
 * stored previous frame and only issues CASET/RASET+pixel-data for contiguous
 * spans of changed rows, cutting SPI bandwidth by ~45% in clear-sky frames. */
static uint8_t *s_wl_prev_fb[LCD_COUNT];      /* 6 × 25 600 B PSRAM prev frames */
static bool     s_wl_prev_valid[LCD_COUNT];   /* true once prev buffer is seeded */
static int8_t   s_wl_prev_shift[LCD_COUNT];   /* s_burnin_shift_x at last seed   */
static bool     s_wl_prev_indicator;          /* s_update_indicator at last frame  */
static int64_t  s_wl_prev_call_us[LCD_COUNT]; /* esp_timer µs of last dirty call  */
/* If display_show_digit_dirty has not been called for a tube in more than this
 * many µs, treat prev buffer as stale (WeatherLive was inactive — mode switch).
 * 300 ms = 3 missed frames at 10 Hz; any real mode switch takes longer. */
#define WL_DIRTY_STALE_US 300000LL

/* Cached sky gradient (another 80×160 PSRAM slab).
 * The dither pattern is (x%4, y%4) — identical for every tube since all tubes
 * have x∈[0,79].  We bake the gradient once and memcpy it into each tube's fb,
 * recomputing only when the six sky-color channels actually change (at most once
 * per minute during dawn/dusk transitions). */
static uint8_t *s_wl_sky_cache = NULL;
static int s_wl_sky_key[6]; /* tr,tg,tb,hr,hg,hb from the last bake */

/* Integer avalanche hash (lowbias32) — strong bit mixing so independent inputs
 * yield uncorrelated outputs.  Used to scatter the stars; slicing one linear
 * hash for both X and Y produced visible row banding. */
static inline unsigned wl_hash(unsigned x)
{
    x ^= x >> 16; x *= 0x7feb352dU;
    x ^= x >> 15; x *= 0x846ca68bU;
    x ^= x >> 16;
    return x;
}

/* Bake the "CustomColor" Custom-face background into `buf` (RGB565, one
 * LCD_WIDTH x LCD_HEIGHT frame): a solid fill, or one of four gradients
 * between color1 and color2. `fill` is one of "solid", "linear_v"
 * (top->bottom), "linear_h" (left->right), "diagonal" (corner->corner), or
 * "radial" (centre->edge); anything else falls back to solid. */
static void wl_bake_color_bg(uint8_t *buf, const char *fill,
                              uint8_t r1, uint8_t g1, uint8_t b1,
                              uint8_t r2, uint8_t g2, uint8_t b2)
{
    const int w = LCD_WIDTH, h = LCD_HEIGHT;
    int mode = 0; /* 0=solid 1=linear_v 2=linear_h 3=diagonal 4=radial */
    if      (!strcmp(fill, "linear_v")) mode = 1;
    else if (!strcmp(fill, "linear_h")) mode = 2;
    else if (!strcmp(fill, "diagonal")) mode = 3;
    else if (!strcmp(fill, "radial"))   mode = 4;
    const float maxd = sqrtf((float)(w * w + h * h)) / 2.0f;
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            float t = 0.0f;
            switch (mode) {
                case 1: t = (float)y / (float)(h - 1); break;
                case 2: t = (float)x / (float)(w - 1); break;
                case 3: t = (float)(x + y) / (float)(w - 1 + h - 1); break;
                case 4: {
                    float dx = (float)x - w / 2.0f, dy = (float)y - h / 2.0f;
                    t = sqrtf(dx * dx + dy * dy) / maxd;
                    if (t > 1.0f) t = 1.0f;
                    break;
                }
                default: break;
            }
            uint8_t r = (uint8_t)((float)r1 + ((float)r2 - (float)r1) * t);
            uint8_t g = (uint8_t)((float)g1 + ((float)g2 - (float)g1) * t);
            uint8_t b = (uint8_t)((float)b1 + ((float)b2 - (float)b1) * t);
            uint16_t px = wl_rgb565(r, g, b);
            uint8_t *dst = buf + ((size_t)y * w + x) * 2;
            dst[0] = (uint8_t)(px >> 8);
            dst[1] = (uint8_t)(px & 0xFF);
        }
    }
}

/* Paint the animated sky panorama (gradient + sun/moon disc + drifting clouds +
 * precipitation) for one tube into its framebuffer.  Shared by the digit tubes
 * and the tube-6 info panel. */
static void wl_paint_background(uint8_t *fb, int tube, const wl_scene_t *sc)
{
    /* Default: no sky-cache margin override — a static custom background (or a
     * sky-cache alloc failure) leaves the push replicating the frame's own edge
     * column.  Re-armed to the gradient cache below when the procedural sky is
     * used, so the burn-in shift doesn't duplicate an edge rain streak. */
    s_wl_edge_margin_src = NULL;

    /* Custom background: solid color or gradient fill, baked once and
     * cached like the PNG/JPEG theme background below. Checked first since
     * "CustomColor" isn't a real theme name — the theme-image branch below
     * would otherwise try (and fail) to load
     * /images/themes/CustomColor/AMPM/blank.png. */
    if (strcmp(s_wl_bg_theme, "CustomColor") == 0) {
        char key[64];
        snprintf(key, sizeof(key), "%s:%d,%d,%d:%d,%d,%d", s_wl_bg_fill,
                 s_wl_bg_color1_r, s_wl_bg_color1_g, s_wl_bg_color1_b,
                 s_wl_bg_color2_r, s_wl_bg_color2_g, s_wl_bg_color2_b);
        if (!s_wl_bg_color_buf) s_wl_bg_color_buf = PSRAM_MALLOC((size_t)LCD_WIDTH * LCD_HEIGHT * 2);
        if (s_wl_bg_color_buf) {
            if (strcmp(s_wl_bg_color_cache_key, key) != 0) {
                wl_bake_color_bg(s_wl_bg_color_buf, s_wl_bg_fill,
                                  s_wl_bg_color1_r, s_wl_bg_color1_g, s_wl_bg_color1_b,
                                  s_wl_bg_color2_r, s_wl_bg_color2_g, s_wl_bg_color2_b);
                strncpy(s_wl_bg_color_cache_key, key, sizeof(s_wl_bg_color_cache_key) - 1);
                s_wl_bg_color_cache_key[sizeof(s_wl_bg_color_cache_key) - 1] = '\0';
            }
            memcpy(fb, s_wl_bg_color_buf, (size_t)LCD_WIDTH * LCD_HEIGHT * 2);
            return;
        }
        /* PSRAM alloc failed — fall through to procedural sky as a last resort. */
    }

    /* Custom background: load static blank image from the chosen theme (PNG preferred, JPG fallback). */
    if (s_wl_bg_theme[0] != '\0' && strncmp(s_wl_bg_theme, "WeatherLive", 11) != 0) {
        char bg_path[256];
        snprintf(bg_path, sizeof(bg_path), "/images/themes/%s/AMPM/blank.png", s_wl_bg_theme);
        if (theme_ampm_has_png(s_wl_bg_theme, "blank")) {
            /* Decode once into PSRAM cache; reuse on subsequent calls. */
            if (strcmp(s_wl_bg_png_cached, bg_path) != 0) {
                s_wl_bg_png_cached[0] = '\0';
                if (!s_wl_bg_png_buf)
                    s_wl_bg_png_buf = PSRAM_MALLOC(LCD_WIDTH * LCD_HEIGHT * 2);
                if (s_wl_bg_png_buf) {
                    unsigned char *rgba = NULL;
                    unsigned pw = 0, ph = 0;
                    char _sbg[270]; snprintf(_sbg, sizeof(_sbg), "/spiffs%s", bg_path);
                    if (lodepng_decode32_file(&rgba, &pw, &ph, _sbg) == 0
                            && pw == (unsigned)LCD_WIDTH && ph == (unsigned)LCD_HEIGHT) {
                        uint8_t *dst8 = s_wl_bg_png_buf;
                        const unsigned char *src = rgba;
                        for (int i = 0; i < LCD_WIDTH * LCD_HEIGHT; i++, src += 4) {
                            uint16_t px = ((uint16_t)(src[0] >> 3) << 11)
                                        | ((uint16_t)(src[1] >> 2) << 5)
                                        |  (uint16_t)(src[2] >> 3);
                            dst8[i * 2]     = (uint8_t)(px >> 8);
                            dst8[i * 2 + 1] = (uint8_t)(px & 0xFF);
                        }
                        strncpy(s_wl_bg_png_cached, bg_path, sizeof(s_wl_bg_png_cached) - 1);
                        s_wl_bg_png_cached[sizeof(s_wl_bg_png_cached) - 1] = '\0';
                    } else {
                        ESP_LOGE(TAG, "PNG load failed: %s (pw=%u ph=%u)", bg_path, pw, ph);
                    }
                    free(rgba);
                }
            }
            if (s_wl_bg_png_cached[0] != '\0') {
                memcpy(fb, s_wl_bg_png_buf, (size_t)LCD_WIDTH * LCD_HEIGHT * 2);
                return;
            }
            /* PNG present but decode failed — fall through to JPEG. */
        }
        snprintf(bg_path, sizeof(bg_path), "/images/themes/%s/AMPM/blank.jpg", s_wl_bg_theme);
        int bw = 0, bh = 0;
        const uint8_t *bg = img_cache_get(bg_path, &bw, &bh);
        if (bg && bw == LCD_WIDTH && bh == LCD_HEIGHT) {
            memcpy(fb, bg, (size_t)LCD_WIDTH * LCD_HEIGHT * 2);
            return;
        }
        /* Fall through to procedural sky if neither PNG nor JPEG available. */
    }
    /* 1. Vertical sky gradient with ordered (Bayer 4×4) dithering.
     *
     * Without dithering the gradient is computed once per ROW and the 8-bit
     * value is hard-quantised to RGB565 (5/6/5 bits).  At night the whole sky
     * spans a tiny color range (top {6,10,28} → horizon {18,22,50}), so many
     * adjacent rows collapse to the SAME RGB565 value — the top and bottom
     * extremes become flat ~10–20 px bands that read as a "mask" over the sky.
     * A static per-pixel Bayer offset (±½ quantisation step) spreads the
     * crossing so the bands dissolve into a smooth dither.  Static in (x,y) →
     * no frame-to-frame shimmer. */
    /* Sky gradient — computed once and cached; all 6 tubes share an identical
     * dither pattern (x%4, y%4 with x∈[0,79] for every tube), so the result
     * only changes when the six color channels do (at most once per minute). */
    static const uint8_t WL_BAYER4[4][4] = {
        {  0,  8,  2, 10 }, { 12,  4, 14,  6 },
        {  3, 11,  1,  9 }, { 15,  7, 13,  5 },
    };
    int sky_key[6] = { sc->tr, sc->tg, sc->tb, sc->hr, sc->hg, sc->hb };
    bool sky_dirty = !s_wl_sky_cache
        || sky_key[0] != s_wl_sky_key[0] || sky_key[1] != s_wl_sky_key[1]
        || sky_key[2] != s_wl_sky_key[2] || sky_key[3] != s_wl_sky_key[3]
        || sky_key[4] != s_wl_sky_key[4] || sky_key[5] != s_wl_sky_key[5];
    if (sky_dirty) {
        if (!s_wl_sky_cache)
            s_wl_sky_cache = PSRAM_MALLOC(LCD_WIDTH * LCD_HEIGHT * 2);
        uint8_t *dst = s_wl_sky_cache ? s_wl_sky_cache : fb;
        for (int y = 0; y < LCD_HEIGHT; y++) {
            int r = sc->tr + (sc->hr - sc->tr) * y / (LCD_HEIGHT - 1);
            int g = sc->tg + (sc->hg - sc->tg) * y / (LCD_HEIGHT - 1);
            int b = sc->tb + (sc->hb - sc->tb) * y / (LCD_HEIGHT - 1);
            const uint8_t *bz = WL_BAYER4[y & 3];
            uint8_t *row = dst + y * LCD_WIDTH * 2;
            for (int x = 0; x < LCD_WIDTH; x++) {
                int d  = (int)bz[x & 3] - 8;
                int rr = r + (d >> 1); if (rr < 0) rr = 0; else if (rr > 255) rr = 255;
                int gg = g + (d >> 2); if (gg < 0) gg = 0; else if (gg > 255) gg = 255;
                int bb = b + (d >> 1); if (bb < 0) bb = 0; else if (bb > 255) bb = 255;
                uint16_t c = wl_rgb565(rr, gg, bb);
                row[x * 2] = (uint8_t)(c >> 8); row[x * 2 + 1] = (uint8_t)(c & 0xFF);
            }
        }
        if (s_wl_sky_cache)
            memcpy(s_wl_sky_key, sky_key, sizeof(s_wl_sky_key));
    }
    if (s_wl_sky_cache) {
        memcpy(fb, s_wl_sky_cache, (size_t)LCD_WIDTH * LCD_HEIGHT * 2);
        /* Arm the burn-in edge margin to replicate this smooth gradient rather
         * than the final (rain-streaked) frame. */
        s_wl_edge_margin_src = s_wl_sky_cache;
    }

    /* 1b. Twinkling stars — fixed pseudo-random points in the upper sky that
     *     fade in through dusk and out through dawn (sc->night), each pulsing on
     *     its own phase.  Positions are panorama-absolute (hashed from the star
     *     index) so a star holds its place across the inter-tube gaps.  Drawn
     *     before the moon/clouds so those occlude it naturally. */
    if (sc->night > 0) {
        const int PANO_W = LCD_COUNT * LCD_WIDTH + (LCD_COUNT - 1) * WL_GAP_PX;
        const int NSTAR  = 90;
        for (int i = 0; i < NSTAR; i++) {
            /* Independent, well-mixed hashes for X, Y and per-star attributes so
             * the field scatters freely instead of banding into rows. */
            unsigned hx = wl_hash((unsigned)i * 2u + 1u);
            unsigned hy = wl_hash((unsigned)i * 2u + 2u);
            unsigned ha = wl_hash((unsigned)i + 0x9e3779b9u);
            int sxp = (int)(hx % (unsigned)PANO_W);
            int sy  = 2 + (int)(hy % 92u);                 /* rows 2..93 (upper sky) */
            int sx  = sxp - tube * WL_TUBE_STRIDE;
            if (sx < 0 || sx >= LCD_WIDTH) continue;
            /* Gentle in-place twinkle: each star stays lit and only modulates its
             * brightness on its own slow phase + rate, so it shimmers rather than
             * blinking fully on/off (which reads as flicker / shooting streaks).
             * tw stays in ~[0.40, 1.0] — never reaches zero. */
            float ph   = (float)(ha & 0x3FFu) * 0.006136f;            /* 0..2π   */
            float rate = 0.9f + (float)((ha >> 10) & 7u) * 0.17f;     /* 0.9..2.1 rad/s */
            float tw   = 0.70f + 0.30f * sinf(sc->anim_t * rate + ph);
            int base = 130 + (int)((ha >> 13) % 126u);     /* 130..255 per-star peak */
            int a    = (int)((float)(base * sc->night / 255) * tw);
            if (a < 6) continue;
            wl_blend_px(fb + (sy * LCD_WIDTH + sx) * 2, 255, 250, 235, a);
            /* Size variety: ~22% get soft orthogonal neighbours, ~8% also get
             * dimmer diagonals (a fatter star).  Neighbour alpha scales with the
             * core's current alpha so the whole star twinkles together — no
             * separately-blinking pixels.  Edge-guarded. */
            unsigned sz = (ha >> 20) % 100u;
            if (sz >= 70) {
                int an = a * 2 / 5;
                if (sx - 1 >= 0)         wl_blend_px(fb + (sy * LCD_WIDTH + sx - 1) * 2, 255, 250, 235, an);
                if (sx + 1 < LCD_WIDTH)  wl_blend_px(fb + (sy * LCD_WIDTH + sx + 1) * 2, 255, 250, 235, an);
                if (sy - 1 >= 0)         wl_blend_px(fb + ((sy - 1) * LCD_WIDTH + sx) * 2, 255, 250, 235, an);
                if (sy + 1 < LCD_HEIGHT) wl_blend_px(fb + ((sy + 1) * LCD_WIDTH + sx) * 2, 255, 250, 235, an);
            }
            if (sz >= 92) {
                int ad = a / 4;
                if (sx - 1 >= 0 && sy - 1 >= 0)                 wl_blend_px(fb + ((sy - 1) * LCD_WIDTH + sx - 1) * 2, 255, 250, 235, ad);
                if (sx + 1 < LCD_WIDTH && sy - 1 >= 0)          wl_blend_px(fb + ((sy - 1) * LCD_WIDTH + sx + 1) * 2, 255, 250, 235, ad);
                if (sx - 1 >= 0 && sy + 1 < LCD_HEIGHT)         wl_blend_px(fb + ((sy + 1) * LCD_WIDTH + sx - 1) * 2, 255, 250, 235, ad);
                if (sx + 1 < LCD_WIDTH && sy + 1 < LCD_HEIGHT)  wl_blend_px(fb + ((sy + 1) * LCD_WIDTH + sx + 1) * 2, 255, 250, 235, ad);
            }
        }
    }

    /* 2. Sun/moon disc (panorama-positioned).  The sun is a solid glowing disc;
     *    the moon carves the unlit portion with the real terminator so the phase
     *    (crescent → gibbous → full) shows, and has only a tight halo. */
    if (sc->body_show) {
        int cx = sc->body_x - tube * WL_TUBE_STRIDE;  /* centre in this tube's space */
        int cy = sc->body_y;
        int R  = sc->body_r;
        int GL = sc->body_is_moon ? 3 : (R + R / 2);  /* glow reach */
        if (cx > -(R + GL) && cx < LCD_WIDTH + (R + GL)) {
            int rr = R * R, ro = (R + GL) * (R + GL);
            int br5 = sc->br >> 3, bg6 = sc->bg >> 2, bb5 = sc->bb >> 3;
            for (int y = cy - (R + GL); y <= cy + (R + GL); y++) {
                if (y < 0 || y >= LCD_HEIGHT) continue;
                uint8_t *row = fb + y * LCD_WIDTH * 2;
                int dy = y - cy, dy2 = dy * dy;
                /* Terminator x-offset: depends only on dy, not dx — hoist out of
                 * the inner loop so sqrtf runs O(R) times per tube, not O(R²). */
                float moon_xt = 0.0f;
                if (sc->body_is_moon && dy2 < rr)
                    moon_xt = sc->moon_term * sqrtf((float)(rr - dy2));
                for (int x = cx - (R + GL); x <= cx + (R + GL); x++) {
                    if (x < 0 || x >= LCD_WIDTH) continue;
                    int dx = x - cx, d2 = dx * dx + dy2;
                    if (d2 > ro) continue;
                    uint8_t *px = row + x * 2;
                    if (d2 <= rr) {
                        if (sc->body_is_moon) {
                            bool lit = sc->moon_waxing ? ((float)dx >= moon_xt)
                                                       : ((float)dx <= -moon_xt);
                            uint16_t c = lit ? wl_rgb565(sc->br, sc->bg, sc->bb)
                                             : wl_rgb565(40, 44, 56);   /* earthshine-dark */
                            px[0] = (uint8_t)(c >> 8); px[1] = (uint8_t)(c & 0xFF);
                        } else {
                            uint16_t c = wl_rgb565(sc->br, sc->bg, sc->bb);
                            px[0] = (uint8_t)(c >> 8); px[1] = (uint8_t)(c & 0xFF);
                        }
                    } else {
                        int k = (ro - d2) * 200 / (ro - rr);   /* 0..200 glow */
                        uint16_t bgc = ((uint16_t)px[0] << 8) | px[1];
                        int R5 = (bgc >> 11) & 0x1F, G6 = (bgc >> 5) & 0x3F, B5 = bgc & 0x1F;
                        R5 += (br5 - R5) * k >> 8; G6 += (bg6 - G6) * k >> 8; B5 += (bb5 - B5) * k >> 8;
                        uint16_t c = (uint16_t)((R5 << 11) | (G6 << 5) | B5);
                        px[0] = (uint8_t)(c >> 8); px[1] = (uint8_t)(c & 0xFF);
                    }
                }
            }
        }
    }

    /* 2b. Drifting clouds — each cluster is three soft puffs, laid out on the
     *     gap-aware panorama and drawn only where it lands on this tube's glass.
     *
     * Trig hoist: cloud panorama-X (sinf gust + fmodf wrap) depends only on
     * anim_t and cloud index, not on tube — the same result was being computed
     * 6× per frame.  Cache it on the first tube each frame (anim_t change =
     * new frame) and reuse for the remaining 5 tubes. */
    static float s_cloud_gx[6];
    static float s_cloud_gx_t = -1e30f;
    if (sc->anim_t != s_cloud_gx_t) {
        const int   PANO_W = LCD_COUNT * LCD_WIDTH + (LCD_COUNT - 1) * WL_GAP_PX;
        const float span   = (float)(PANO_W + 160);
        for (int ci = 0; ci < sc->ncloud && ci < 6; ci++) {
            float base = 3.5f + (float)(ci % 3) + sc->wind * 18.0f;
            float gust = (6.0f + sc->wind * 14.0f) * sinf(sc->anim_t * 0.5f + (float)ci);
            s_cloud_gx[ci] = fmodf((float)ci * 167.0f + sc->anim_t * base + gust, span) - 80.0f;
        }
        s_cloud_gx_t = sc->anim_t;
    }
    for (int i = 0; i < sc->ncloud; i++) {
        int cy  = 26 + (i * 29) % 34;
        int cxl = (int)s_cloud_gx[i] - tube * WL_TUBE_STRIDE;
        if (cxl < -40 || cxl > LCD_WIDTH + 40) continue;
        wl_cloud_lump(fb, cxl,      cy,      16, sc->cr, sc->cg, sc->cb, sc->ca);
        wl_cloud_lump(fb, cxl - 14, cy + 4,  12, sc->cr, sc->cg, sc->cb, sc->ca);
        wl_cloud_lump(fb, cxl + 15, cy + 5,  13, sc->cr, sc->cg, sc->cb, sc->ca);
    }

    /* 2c. Precipitation — rain streaks or snow dots from the shared particle
     *     field; each belongs to exactly one tube's glass. precip_intensity
     *     (wl_apply_live_weather) gates how many of WL_NPART actively draw,
     *     so a light drizzle reads sparser than a downpour instead of one
     *     fixed density for every precip icon. */
    if (sc->precip) {
        int n_active = (int)(sc->precip_intensity * (float)WL_NPART);
        if (n_active > WL_NPART) n_active = WL_NPART;
        for (int i = 0; i < n_active; i++) {
            int cxl = (int)s_wl_part[i].x - tube * WL_TUBE_STRIDE;
            if (cxl < 0 || cxl >= LCD_WIDTH) continue;
            int py = (int)s_wl_part[i].y;
            if (sc->precip == 2) {                          /* snow: 2×2 soft dot */
                for (int dy = 0; dy < 2; dy++)
                    for (int dx = 0; dx < 2; dx++) {
                        int x = cxl + dx, y = py + dy;
                        if (x >= 0 && x < LCD_WIDTH && y >= 0 && y < LCD_HEIGHT)
                            wl_blend_px(fb + (y * LCD_WIDTH + x) * 2, 245, 248, 255, 230);
                    }
            } else {                                        /* rain: wind-slanted streak */
                int len = 7 + (int)(sc->wind * 6.0f);        /* longer in stronger wind */
                float slope = sc->wind * 1.3f;   /* loop-invariant across s — hoisted */
                for (int s = 0; s < len; s++) {
                    int y = py + s;
                    int x = cxl + (int)((float)s * slope);   /* lean downwind */
                    if (y < 0 || y >= LCD_HEIGHT) continue;
                    /* Bright, near-opaque 2-px-wide streak with a soft darker
                     * edge so it reads clearly over a light daytime sky. */
                    if (x >= 0 && x < LCD_WIDTH)
                        wl_blend_px(fb + (y * LCD_WIDTH + x) * 2, 225, 238, 255, 235);
                    if (x + 1 >= 0 && x + 1 < LCD_WIDTH)
                        wl_blend_px(fb + (y * LCD_WIDTH + x + 1) * 2, 150, 175, 205, 170);
                }
            }
        }
    }

    /* 2d. Lightning — wash the whole sky bright for the frame(s) of a flash. */
    if (sc->flash > 0.0f) {
        int a = (int)(sc->flash * 200.0f);
        if (a > 200) a = 200;
        for (int i = 0; i < LCD_WIDTH * LCD_HEIGHT; i++)
            wl_blend_px(fb + i * 2, 235, 242, 255, a);
    }
}

/* Render UTF-8 text centred horizontally at `cx`, baseline at `by`, into fb.
 * Two-pass: first blooms a 2px dark halo around every set pixel (inner d²≤2
 * alpha=180, outer d²≤5 alpha=90), then paints the glyph color on top so
 * text always sits above its own shadow.  Uses the shared U8g2 1-bpp buffer. */
/* ft_px: explicit TTF pixel size; 0 = derive from ft_px_for_u8g2(font).
 * Lets per-element panel code request a different TTF size than the u8g2
 * fallback would imply, without touching the u8g2 rendering path at all. */
static void wl_text(uint8_t *fb, int cx, int by, const uint8_t *font,
                    const char *str, int r, int g, int b, uint16_t ft_px)
{
    /* "DotMatrix" theme: every shared panel that calls wl_text() (outdoor
     * temp/humidity/wind/AQI/outdoor-H-T — kinds 3/6/7/8/9 in
     * render_cx_panel) becomes dot-matrix styled here, with zero changes to
     * those five panel functions. Uses the theme's configured on/off colors
     * rather than the caller's `r,g,b`, since that's whatever cx_fg_rgb8()
     * sampled for a JPEG theme — not meaningful for this one. `by` is treated
     * as the vertical centre rather than a true baseline: a pragmatic
     * approximation, since these call sites were tuned for u8g2/FreeType
     * baseline placement, not this fixed-height bitmap font. */
    if (s_wl_dm_active) {
        dm_draw_text(fb, cx, by, str, s_dm_on_r, s_dm_on_g, s_dm_on_b,
                     s_dm_off_r, s_dm_off_g, s_dm_off_b);
        return;
    }
    if (s_ft_face_id >= 0) {
        /* 1. Get requested size */
        uint16_t req_px = ft_px ? ft_px : ft_px_for_u8g2(font);
        
        /* 2. No inflation multiplier needed anymore. The font_render math 
         * guarantees "req_px" yields a visible letter of exactly req_px height. */
        uint16_t ttf_px = req_px;

        /* 3. Baseline Nudge. TTF fonts drop below the standard U8g2 baseline
         * due to descenders. We subtract ~20% of the size to lift it back to center. */
        int ttf_by = by - (req_px / 5);

        fr_draw_text(fb, LCD_WIDTH, LCD_HEIGHT, cx, ttf_by,
                     (uint8_t)s_ft_face_id, ttf_px,
                     str, (uint8_t)r, (uint8_t)g, (uint8_t)b,
                     s_wl_shadow, s_wl_shadow_r, s_wl_shadow_g, s_wl_shadow_b, s_wl_shadow_size);
        return;
    }

    const int BUF_W = 128, BUF_H = 64;
    u8g2_ClearBuffer(&s_u8g2);
    u8g2_SetFont(&s_u8g2, font);
    int w    = (int)u8g2_GetUTF8Width(&s_u8g2, str);
    int asc  = (int)u8g2_GetAscent(&s_u8g2);
    int desc = -(int)u8g2_GetDescent(&s_u8g2);            /* make positive */
    int x = cx - w / 2;
    if (x < 0) x = 0;
    if (x > BUF_W - 1) x = BUF_W - 1;
    u8g2_DrawUTF8(&s_u8g2, (u8g2_uint_t)x, (u8g2_uint_t)asc, str);
    const uint8_t *tile = u8g2_GetBufferPtr(&s_u8g2);
    int gh = asc + desc;
    if (gh > BUF_H) gh = BUF_H;
    int top = by - asc;                                   /* fb row of buffer row 0 */

    /* Pass 1: dark bloom — for every lit source pixel, paint shadow neighbours.
     * Same size generalisation as fr_blit(): s_wl_shadow_size==2 reproduces
     * the fixed ±2px/d²≤5 blur this loop used before the size control existed. */
    if (wl_shadow_on()) {
        const int ss = s_wl_shadow_size ? s_wl_shadow_size : 1;
        const int inner_d2 = ss;
        const int outer_d2 = 2 * ss + 1;
        for (int ry = 0; ry < gh; ry++) {
            int fy = top + ry;
            for (int rx = 0; rx < BUF_W && rx < LCD_WIDTH; rx++) {
                if (!((tile[(ry / 8) * BUF_W + rx] >> (ry % 8)) & 1)) continue;
                for (int dy = -ss; dy <= ss; dy++) {
                    int ny = fy + dy;
                    if (ny < 0 || ny >= LCD_HEIGHT) continue;
                    for (int dx = -ss; dx <= ss; dx++) {
                        int d2 = dx * dx + dy * dy;
                        if (d2 == 0 || d2 > outer_d2) continue;
                        int nx = rx + dx;
                        if (nx < 0 || nx >= LCD_WIDTH) continue;
                        int a = (d2 <= inner_d2) ? 180 : 90;
                        wl_blend_px(fb + (ny * LCD_WIDTH + nx) * 2, s_wl_shadow_r, s_wl_shadow_g, s_wl_shadow_b, a);
                    }
                }
            }
        }
    }
    /* Pass 2: glyph color on top so it always wins over the shadow */
    for (int ry = 0; ry < gh; ry++) {
        int fy = top + ry;
        if (fy < 0 || fy >= LCD_HEIGHT) continue;
        for (int rx = 0; rx < BUF_W && rx < LCD_WIDTH; rx++) {
            if (!((tile[(ry / 8) * BUF_W + rx] >> (ry % 8)) & 1)) continue;
            wl_blend_px(fb + (fy * LCD_WIDTH + rx) * 2, r, g, b, 255);
        }
    }
}

/* Return the pixel half-width of str at the chosen font/size for BOTH render
 * paths so label center positions are accurate regardless of whether a custom
 * TTF is loaded.  FT path uses fr_measure_text (norm_ratio + width-fit aware);
 * u8g2 path reads glyph metrics directly from the bitmap font.              */
static int wl_label_half_w(const char *str, const uint8_t *u8font, uint16_t ft_px)
{
    if (s_ft_face_id >= 0) {
        int adv = fr_measure_text(LCD_WIDTH, (uint8_t)s_ft_face_id, ft_px, str);
        return adv / 2;
    }
    u8g2_SetFont(&s_u8g2, u8font);
    return (int)u8g2_GetUTF8Width(&s_u8g2, str) / 2;
}

/* Small ring outline — the ° degree mark next to a temperature.
 * Draws a dark shadow annulus first, then the white ring on top. */
static void wl_degree(uint8_t *fb, int cx, int cy, int rad, int r, int g, int b)
{
    /* Shadow: dark ring just outside the white ring */
    if (wl_shadow_on()) {
        int si2 = rad * rad, so2 = (rad + 2) * (rad + 2);
        for (int y = cy - rad - 3; y <= cy + rad + 3; y++) {
            if (y < 0 || y >= LCD_HEIGHT) continue;
            for (int x = cx - rad - 3; x <= cx + rad + 3; x++) {
                if (x < 0 || x >= LCD_WIDTH) continue;
                int dx = x - cx, dy = y - cy, d2 = dx * dx + dy * dy;
                if (d2 >= si2 && d2 <= so2)
                    wl_blend_px(fb + (y * LCD_WIDTH + x) * 2, s_wl_shadow_r, s_wl_shadow_g, s_wl_shadow_b, 160);
            }
        }
    }
    /* White ring on top */
    int ri2 = (rad - 1) * (rad - 1), ro2 = (rad + 1) * (rad + 1);
    for (int y = cy - rad - 1; y <= cy + rad + 1; y++) {
        if (y < 0 || y >= LCD_HEIGHT) continue;
        for (int x = cx - rad - 1; x <= cx + rad + 1; x++) {
            if (x < 0 || x >= LCD_WIDTH) continue;
            int dx = x - cx, dy = y - cy, d2 = dx * dx + dy * dy;
            if (d2 >= ri2 && d2 <= ro2) wl_blend_px(fb + (y * LCD_WIDTH + x) * 2, r, g, b, 255);
        }
    }
}

/* ── U8g2 glyph coverage cache ───────────────────────────────────────────────
 * wl_glyph() composites the digit onto the animated sky every frame, so the
 * blend is inherently per-frame — but rasterising the glyph SHAPE (u8g2 draw +
 * bilinear AA + the 5×5 shadow-halo scan over every empty pixel) depends only
 * on the character, not the sky.  Cache the resulting per-pixel coverage
 * (glyph alpha + shadow-halo alpha) keyed by (ch, shadow, shadow_size) and
 * replay it each frame with cheap blends.  Color changes do NOT invalidate
 * the cache (coverage is shape-only); the font (logisoso42) and 2× scale are
 * constant on this path.  Applies to the u8g2 fallback only — the FreeType
 * path already caches rasterised bitmaps inside font_render. */
#define WL_GLYPH_PIXELS  (LCD_WIDTH * LCD_HEIGHT)
#define WL_GLYPH_CACHE_N 12
typedef struct {
    bool     valid;
    char     ch;
    bool     shadow;
    uint8_t  size;   /* shadow blur radius this coverage was rasterised at   */
    uint8_t *cov;    /* glyph alpha per pixel (0 where none)                  */
    uint8_t *halo;   /* shadow alpha per pixel (allocated only when shadow)   */
} wl_glyph_cache_t;
static wl_glyph_cache_t s_glyph_cache[WL_GLYPH_CACHE_N];
static int              s_glyph_cache_next = 0;

/* Rasterise glyph `ch` (logisoso42, 2× bilinear AA + soft shadow halo).
 * When cov_out != NULL: write coverage into cov_out[]/halo_out[] (cache build,
 *   fb unused).  When cov_out == NULL: blend directly onto `fb` (OOM fallback).
 * The two modes share one copy of the rasterisation math so they can never
 * drift apart. */
static void wl_glyph_render(uint8_t *fb, char ch, bool shadow, uint8_t shadow_size,
                            uint8_t *cov_out, uint8_t *halo_out)
{
    char s[2] = { ch, '\0' };
    const int BUF_W = 128, BUF_H = 64;
    const uint8_t *dfont = u8g2_font_logisoso42_tf;
    const int SCALE = 2;
    const int SRC_W   = LCD_WIDTH  / SCALE;              /* 40 @ 2× */
    /* Cap OUT_H to LCD_HEIGHT: BUF_H*4=256 would overflow the 160-px display. */
    const int OUT_H   = (BUF_H * SCALE <= LCD_HEIGHT) ? BUF_H * SCALE : LCD_HEIGHT;
    const int MARGIN  = (LCD_HEIGHT - OUT_H) / 2;        /* 16 @ 2× */
    const int VIS_SRC = OUT_H / SCALE;                   /* 64 @ 2× */

    u8g2_ClearBuffer(&s_u8g2);
    u8g2_SetFont(&s_u8g2, dfont);
    u8g2_uint_t gw = u8g2_GetUTF8Width(&s_u8g2, s);
    int gx = (SRC_W - (int)gw) / 2; if (gx < 0) gx = 0;
    int ascent = (int)u8g2_GetAscent(&s_u8g2);
    /* Centre baseline within the visible source rows, not the full BUF_H. */
    int gy = (VIS_SRC + ascent) / 2;
    if (gy < ascent) gy = ascent;
    if (gy > VIS_SRC) gy = VIS_SRC;
    u8g2_DrawUTF8(&s_u8g2, (u8g2_uint_t)gx, (u8g2_uint_t)gy, s);
    const uint8_t *tile = u8g2_GetBufferPtr(&s_u8g2);

    #define WL_SRC(sx, sy)  ( (sx) >= 0 && (sx) < SRC_W && (sy) >= 0 && (sy) < BUF_H && \
        ( ( tile[ (((sy) / 8) * BUF_W) + (sx) ] >> ((sy) % 8) ) & 1 ) )

    /* Bilinear AA: map each output pixel centre back to fractional source coords. */
    const float inv_scale = 1.0f / (float)SCALE;
    const float half_inv  = 0.5f * inv_scale;

    /* Same size generalisation as fr_blit()/wl_text(): shadow_size==2
     * reproduces the fixed halo_inner=2/halo_outer=5 this scan used before
     * the size control existed. Operates in pre-scale source-pixel space
     * (dm/dn below), same as the rest of this function's coordinate math. */
    const int ss = shadow_size ? shadow_size : 1;
    const int halo_inner = ss;
    const int halo_outer = 2 * ss + 1;

    for (int oy = 0; oy < OUT_H; oy++) {
        float fys = oy * inv_scale - half_inv;
        int   y0  = (int)floorf(fys);
        float ty  = fys - (float)y0;
        uint8_t *row = fb ? fb + (oy + MARGIN) * LCD_WIDTH * 2 : NULL;
        for (int ox = 0; ox < LCD_WIDTH; ox++) {
            float fxs = ox * inv_scale - half_inv;
            int   x0  = (int)floorf(fxs);
            float tx  = fxs - (float)x0;
            int s00 = WL_SRC(x0,     y0    ) ? 255 : 0;
            int s10 = WL_SRC(x0 + 1, y0    ) ? 255 : 0;
            int s01 = WL_SRC(x0,     y0 + 1) ? 255 : 0;
            int s11 = WL_SRC(x0 + 1, y0 + 1) ? 255 : 0;
            float topc = s00 + (s10 - s00) * tx;
            float botc = s01 + (s11 - s01) * tx;
            int   cov  = (int)(topc + (botc - topc) * ty + 0.5f);
            if      (cov <= 70)  cov = 0;
            else if (cov >= 188) cov = 255;
            else                 cov = (cov - 70) * 255 / 118;
            int idx = (oy + MARGIN) * LCD_WIDTH + ox;
            if (cov > 4) {
                if (cov_out) cov_out[idx] = (uint8_t)cov;
                else wl_blend_px(row + ox * 2, s_wl_glyph_r, s_wl_glyph_g, s_wl_glyph_b, cov);
            } else if (shadow) {
                int halo_a = 0;
                for (int dn = -ss; dn <= ss && halo_a < 200; dn++) {
                    for (int dm = -ss; dm <= ss && halo_a < 200; dm++) {
                        int d2 = dm * dm + dn * dn;
                        if (d2 == 0 || d2 > halo_outer) continue;
                        if (!WL_SRC(x0 + dm, y0 + dn)) continue;
                        int a = (d2 <= halo_inner) ? 200 : 100;
                        if (a > halo_a) halo_a = a;
                    }
                }
                if (halo_a > 0) {
                    if (cov_out) halo_out[idx] = (uint8_t)halo_a;
                    else wl_blend_px(row + ox * 2, s_wl_glyph_shadow_r, s_wl_glyph_shadow_g, s_wl_glyph_shadow_b, halo_a);
                }
            }
        }
    }
    #undef WL_SRC
}

/* Return a cached coverage map for (ch, shadow, shadow_size), building one on
 * miss. NULL only if the PSRAM maps could not be allocated (caller renders
 * direct). shadow_size only matters (and only varies the cache key) while
 * shadow is on — the size setting is a config-level knob, not a per-frame
 * value, so this ring cache re-keying on a size change is a one-time cost. */
static wl_glyph_cache_t *wl_glyph_cache_get(char ch, bool shadow, uint8_t shadow_size)
{
    for (int i = 0; i < WL_GLYPH_CACHE_N; i++) {
        wl_glyph_cache_t *e = &s_glyph_cache[i];
        if (e->valid && e->ch == ch && e->shadow == shadow &&
            (!shadow || e->size == shadow_size)) return e;
    }
    /* Miss — claim the next ring slot, reusing its buffers where possible. */
    wl_glyph_cache_t *e = &s_glyph_cache[s_glyph_cache_next];
    if (!e->cov) e->cov = PSRAM_MALLOC(WL_GLYPH_PIXELS);
    if (!e->cov) return NULL;
    if (shadow && !e->halo) e->halo = PSRAM_MALLOC(WL_GLYPH_PIXELS);
    if (shadow && !e->halo) return NULL;
    memset(e->cov, 0, WL_GLYPH_PIXELS);
    if (e->halo) memset(e->halo, 0, WL_GLYPH_PIXELS);
    wl_glyph_render(NULL, ch, shadow, shadow_size, e->cov, e->halo);
    e->ch = ch; e->shadow = shadow; e->size = shadow_size; e->valid = true;
    s_glyph_cache_next = (s_glyph_cache_next + 1) % WL_GLYPH_CACHE_N;
    return e;
}

/* Composite one big clock glyph (digit, ':', '.', '-', …) into `fb`, which must
 * already hold the desired background.  ' '/'\0' draw nothing.  TTF fonts go
 * through font_render's bitmap cache; the u8g2 path replays a cached coverage
 * map so the glyph shape is rasterised once per character, not once per frame. */
static void wl_glyph(uint8_t *fb, char ch)
{
    if (ch == ' ' || ch == '\0') return;

    /* FreeType fast-path: delegate to font_render when a TTF face is loaded. */
    if (s_ft_clock_id >= 0) {
        fr_draw_glyph_centered(fb, LCD_WIDTH, LCD_HEIGHT,
                               (uint8_t)s_ft_clock_id, (uint32_t)(unsigned char)ch,
                               WL_FT_BIG_PX,
                               s_wl_glyph_r, s_wl_glyph_g, s_wl_glyph_b,
                               s_wl_glyph_shadow, s_wl_glyph_shadow_r, s_wl_glyph_shadow_g, s_wl_glyph_shadow_b,
                               s_wl_glyph_shadow_size);
        return;
    }

    bool shadow = s_wl_glyph_shadow;
    wl_glyph_cache_t *e = wl_glyph_cache_get(ch, shadow, s_wl_glyph_shadow_size);
    if (!e) { wl_glyph_render(fb, ch, shadow, s_wl_glyph_shadow_size, NULL, NULL); return; }  /* OOM fallback */

    /* Replay cached coverage.  Colors are read live so glyph/shadow color
     * changes take effect with no rebuild (coverage is shape-only). */
    for (int i = 0; i < WL_GLYPH_PIXELS; i++) {
        if (e->cov[i] > 4)
            wl_blend_px(fb + i * 2, s_wl_glyph_r, s_wl_glyph_g, s_wl_glyph_b, e->cov[i]);
        else if (shadow && e->halo && e->halo[i] > 0)
            wl_blend_px(fb + i * 2, s_wl_glyph_shadow_r, s_wl_glyph_shadow_g, s_wl_glyph_shadow_b, e->halo[i]);
    }
}

/* ══════════════════════════════════════════════════════════════════════════
 * "DotMatrix" theme — procedural 7x14-cell dot-matrix font.
 *
 * Ships with NO on-disk assets (like WeatherLive): every glyph is drawn at
 * runtime from a 7-column x 14-row bit grid, one 9x9 (or smaller, for
 * multi-char labels) cell per bit, 2px (or 1px) gaps between cells. Unlike
 * wl_glyph()/wl_text(), EVERY cell is always painted — on-color where the
 * bit is set, off-color where it isn't — matching how a real dot-matrix /
 * scoreboard display always shows its full grid, lit or unlit, rather than
 * lit segments floating on a transparent background.
 *
 * Each row byte uses its low 7 bits: bit 6 = leftmost column (col 0) ..
 * bit 0 = rightmost column (col 6). Row 0 and row 13 are always 0 (blank) —
 * the actual letterform lives in rows 1-12 (7x12), keeping a permanent
 * 1-row top/bottom margin within the nominal 7x14 grid.
 *
 * Row data is rasterized (not hand-drawn) from the "MatrixType Display" TTF,
 * a dot-matrix-style monospaced face: each glyph rendered at its own fixed
 * cell, area-averaged down to a 7x12 grid, thresholded at ~35% coverage per
 * cell. Á and É aren't in that font (only Ä/Å/Ø are), so they're synthesized
 * — the base letter (A/E) compressed by one row with a small acute-accent
 * tick prepended.
 *
 * Coverage: digits, A-Z, colon/dot/minus/percent/slash/degree, and the 5
 * accented letters (Á Ä É Ø Å) actually used by weekday_abbrev()/
 * month_abbrev()/inout_label() (display.c) across the supported languages.
 * This is a fixed-width, constrained pixel font, not a proportional face —
 * lowercase input folds to uppercase (dm_glyph_bits) rather than having its
 * own letterforms. */
static const uint8_t dm_font_digit[10][14] = {
    { 0x00,0x00,0x00,0x1C,0x22,0x22,0x26,0x2A,0x32,0x22,0x22,0x1C,0x00,0x00 }, /* 0 */
    { 0x00,0x00,0x00,0x08,0x18,0x08,0x08,0x08,0x08,0x08,0x08,0x1C,0x00,0x00 }, /* 1 */
    { 0x00,0x00,0x00,0x1C,0x22,0x02,0x02,0x04,0x08,0x10,0x20,0x3E,0x00,0x00 }, /* 2 */
    { 0x00,0x00,0x00,0x3C,0x02,0x02,0x04,0x08,0x04,0x02,0x22,0x1C,0x00,0x00 }, /* 3 */
    { 0x00,0x00,0x00,0x04,0x0C,0x14,0x24,0x24,0x3E,0x04,0x04,0x04,0x00,0x00 }, /* 4 */
    { 0x00,0x00,0x00,0x3E,0x20,0x20,0x3C,0x02,0x02,0x02,0x22,0x1C,0x00,0x00 }, /* 5 */
    { 0x00,0x00,0x00,0x0C,0x10,0x20,0x20,0x3C,0x22,0x22,0x22,0x1C,0x00,0x00 }, /* 6 */
    { 0x00,0x00,0x00,0x3E,0x02,0x02,0x04,0x04,0x08,0x10,0x10,0x10,0x00,0x00 }, /* 7 */
    { 0x00,0x00,0x00,0x1C,0x22,0x22,0x22,0x1C,0x22,0x22,0x22,0x1C,0x00,0x00 }, /* 8 */
    { 0x00,0x00,0x00,0x1C,0x22,0x22,0x22,0x1E,0x02,0x02,0x04,0x18,0x00,0x00 }, /* 9 */
};

static const uint8_t dm_font_letter[26][14] = {
    { 0x00,0x00,0x00,0x1C,0x22,0x22,0x22,0x22,0x3E,0x22,0x22,0x22,0x00,0x00 }, /* A */
    { 0x00,0x00,0x00,0x3C,0x22,0x22,0x22,0x3C,0x22,0x22,0x22,0x3C,0x00,0x00 }, /* B */
    { 0x00,0x00,0x00,0x1C,0x22,0x20,0x20,0x20,0x20,0x20,0x22,0x1C,0x00,0x00 }, /* C */
    { 0x00,0x00,0x00,0x3C,0x12,0x12,0x12,0x12,0x12,0x12,0x12,0x3C,0x00,0x00 }, /* D */
    { 0x00,0x00,0x00,0x3E,0x20,0x20,0x20,0x3C,0x20,0x20,0x20,0x3E,0x00,0x00 }, /* E */
    { 0x00,0x00,0x00,0x3E,0x20,0x20,0x20,0x3C,0x20,0x20,0x20,0x20,0x00,0x00 }, /* F */
    { 0x00,0x00,0x00,0x1C,0x22,0x20,0x20,0x2E,0x22,0x22,0x22,0x1C,0x00,0x00 }, /* G */
    { 0x00,0x00,0x00,0x22,0x22,0x22,0x22,0x3E,0x22,0x22,0x22,0x22,0x00,0x00 }, /* H */
    { 0x00,0x00,0x00,0x3E,0x08,0x08,0x08,0x08,0x08,0x08,0x08,0x3E,0x00,0x00 }, /* I */
    { 0x00,0x00,0x00,0x0E,0x04,0x04,0x04,0x04,0x04,0x04,0x24,0x18,0x00,0x00 }, /* J */
    { 0x00,0x00,0x00,0x22,0x24,0x28,0x30,0x20,0x30,0x28,0x24,0x22,0x00,0x00 }, /* K */
    { 0x00,0x00,0x00,0x20,0x20,0x20,0x20,0x20,0x20,0x20,0x20,0x3E,0x00,0x00 }, /* L */
    { 0x00,0x00,0x00,0x22,0x36,0x2A,0x22,0x22,0x22,0x22,0x22,0x22,0x00,0x00 }, /* M */
    { 0x00,0x00,0x00,0x22,0x22,0x22,0x32,0x2A,0x26,0x22,0x22,0x22,0x00,0x00 }, /* N */
    { 0x00,0x00,0x00,0x1C,0x22,0x22,0x22,0x22,0x22,0x22,0x22,0x1C,0x00,0x00 }, /* O */
    { 0x00,0x00,0x00,0x3C,0x22,0x22,0x22,0x3C,0x20,0x20,0x20,0x20,0x00,0x00 }, /* P */
    { 0x00,0x00,0x00,0x1C,0x22,0x22,0x22,0x22,0x22,0x2A,0x24,0x1A,0x00,0x00 }, /* Q */
    { 0x00,0x00,0x00,0x1C,0x22,0x22,0x22,0x24,0x38,0x28,0x24,0x22,0x22,0x00 }, /* R */
    { 0x00,0x00,0x00,0x1E,0x20,0x20,0x20,0x1C,0x02,0x02,0x02,0x3C,0x00,0x00 }, /* S */
    { 0x00,0x00,0x00,0x3E,0x08,0x08,0x08,0x08,0x08,0x08,0x08,0x08,0x00,0x00 }, /* T */
    { 0x00,0x00,0x00,0x22,0x22,0x22,0x22,0x22,0x22,0x22,0x22,0x1C,0x00,0x00 }, /* U */
    { 0x00,0x00,0x00,0x22,0x22,0x22,0x22,0x22,0x22,0x22,0x14,0x08,0x00,0x00 }, /* V */
    { 0x00,0x00,0x00,0x22,0x22,0x22,0x22,0x22,0x22,0x2A,0x2A,0x14,0x00,0x00 }, /* W */
    { 0x00,0x00,0x00,0x22,0x22,0x22,0x14,0x08,0x08,0x14,0x22,0x22,0x22,0x00 }, /* X */
    { 0x00,0x00,0x00,0x22,0x22,0x22,0x14,0x08,0x08,0x08,0x08,0x08,0x08,0x00 }, /* Y */
    { 0x00,0x00,0x00,0x3E,0x02,0x02,0x04,0x08,0x10,0x20,0x20,0x3E,0x00,0x00 }, /* Z */
};

/* Accented letters. Ä/Å/Ø are real glyphs in the reference font (its
 * diacritics live within the same cell as the base letter, not above it —
 * matched here). Á/É aren't in that font: synthesized as the base letter
 * (A/E) compressed by one row with a small acute tick prepended. */
static const uint8_t dm_font_aacute[14] = {0x00,0x08,0x10,0x00,0x1C,0x22,0x22,0x22,0x3E,0x22,0x22,0x22,0x00,0x00}; /* Á á */
static const uint8_t dm_font_adiaer[14] = {0x00,0x00,0x14,0x00,0x1C,0x22,0x22,0x22,0x3E,0x22,0x22,0x22,0x00,0x00}; /* Ä ä */
static const uint8_t dm_font_aring [14] = {0x00,0x08,0x14,0x08,0x00,0x1C,0x22,0x22,0x3E,0x22,0x22,0x22,0x00,0x00}; /* Å å */
static const uint8_t dm_font_eacute[14] = {0x00,0x04,0x08,0x00,0x3E,0x20,0x20,0x3C,0x20,0x20,0x20,0x3E,0x00,0x00}; /* É é */
static const uint8_t dm_font_oslash[14] = {0x00,0x00,0x00,0x00,0x1F,0x22,0x26,0x2A,0x32,0x22,0x62,0x3C,0x00,0x00}; /* Ø ø */

static const uint8_t dm_font_colon  [14] = {0x00,0x00,0x00,0x00,0x08,0x08,0x00,0x00,0x00,0x08,0x08,0x00,0x00,0x00};
static const uint8_t dm_font_dot    [14] = { 0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x0C,0x0C,0x00,0x00 };
static const uint8_t dm_font_minus  [14] = {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x3E,0x00,0x00,0x00,0x00,0x00,0x00};
static const uint8_t dm_font_percent[14] = {0x00,0x00,0x00,0x00,0x00,0x30,0x32,0x04,0x08,0x10,0x26,0x06,0x00,0x00};
static const uint8_t dm_font_slash  [14] = {0x00,0x00,0x00,0x00,0x02,0x04,0x08,0x08,0x08,0x08,0x10,0x20,0x00,0x00};
static const uint8_t dm_font_degree [14] = {0x00,0x00,0x00,0x18,0x24,0x24,0x18,0x00,0x00,0x00,0x00,0x00,0x00,0x00};

/* Sentinel code points (well outside any real Unicode range this font
 * otherwise handles) for glyphs that aren't ordinary characters: the
 * decoupled AM/PM and temperature-unit glyphs, and the weather-condition
 * icons. dm_glyph_bits() below maps these the same way it maps a real
 * code point. */
#define DM_CP_AM               0x2000
#define DM_CP_PM               0x2002
#define DM_CP_DEGREEC          0x2004
#define DM_CP_DEGREEF          0x2005
#define DM_CP_TEMPMINUS        0x2006
#define DM_CP_ICON_SUN             0x2010
#define DM_CP_ICON_FEWCLOUDS       0x2011
#define DM_CP_ICON_OVERCASTCLOUDS  0x2012
#define DM_CP_ICON_FOG             0x2013
#define DM_CP_ICON_RAIN            0x2014
#define DM_CP_ICON_SQUALLS         0x2015
#define DM_CP_ICON_THUNDERSTORM    0x2016
#define DM_CP_ICON_SNOW            0x2017
#define DM_CP_ICON_TORNADO         0x2018
#define DM_CP_ICON_SAND            0x2019
#define DM_CP_ICON_VOLCANICASH     0x201A
/* DM_CP_ARROW_UP / DM_CP_ARROW_DOWN / DM_CP_ICON_SUNRISE / DM_CP_ICON_SUNSET
 * are defined earlier (near dm_draw_glyph's forward declaration) since
 * render_cx_panel() — defined before this whole font block — needs them too. */
#define DM_CP_ICON_HUMIDITY        0x2022
#define DM_CP_ICON_WIND            0x2023
#define DM_CP_UNIT_KMH             0x2026
#define DM_CP_UNIT_MPH             0x2027
#define DM_CP_UNIT_MS              0x2028
#define DM_CP_QTR_0                0x2030
#define DM_CP_QTR_1                0x2031
#define DM_CP_QTR_2                0x2032
#define DM_CP_QTR_3                0x2033
#define DM_CP_QTR_4                0x2034
#define DM_CP_QTR_5                0x2035
#define DM_CP_QTR_6                0x2036
#define DM_CP_QTR_7                0x2037
#define DM_CP_QTR_8                0x2038
#define DM_CP_QTR_9                0x2039

/* AM/PM — a single glyph each (not two stacked draws): "A"/"P" compressed
 * into the top 6 content rows, "M" compressed into the bottom 6, both at the
 * regular 7-column width. Decoupled from the regular A/M/P letters, editable
 * independently in the font editor tool. */
static const uint8_t dm_font_am[14] = {0x00,0x08,0x14,0x22,0x3E,0x22,0x22,0x00,0x36,0x2A,0x22,0x22,0x22,0x00};
static const uint8_t dm_font_pm[14] = {0x00,0x3E,0x22,0x3E,0x20,0x20,0x20,0x00,0x36,0x2A,0x22,0x22,0x22,0x00};

/* Temperature unit glyphs, decoupled from the regular C/F/- letters — a
 * compact degree mark (rows 1-2) stacked over the letter body (rows 3-11,
 * unchanged from the current C/F shapes). "minus" seeded from the current
 * dedicated minus glyph. */
static const uint8_t dm_font_degreec[14]   = {0x00,0x20,0x50,0x20,0x00,0x1C,0x22,0x20,0x20,0x20,0x22,0x1C,0x00,0x00};
static const uint8_t dm_font_degreef[14]   = {0x00,0x20,0x50,0x20,0x00,0x3C,0x20,0x20,0x38,0x20,0x20,0x20,0x00,0x00};
static const uint8_t dm_font_tempminus[14] = {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x3E,0x00,0x00,0x00,0x00,0x00,0x00};

/* Weather-condition icons (MultiInfo/Weather JPEG equivalents) — this theme
 * has no icon art on disk, so wl_render_asset's "leave black" precedent
 * would otherwise apply here too. Simple hand-drawn pictograms instead, a
 * first draft meant to be refined in the font editor tool like every other
 * glyph in this file. */
static const uint8_t dm_font_icon_sun[14]            = {0x00,0x00,0x08,0x08,0x49,0x22,0x1C,0x55,0x1C,0x22,0x49,0x08,0x00,0x00};
static const uint8_t dm_font_icon_fewclouds[14]       = {0x00,0x00,0x08,0x14,0x00,0x18,0x24,0x42,0x3F,0x00,0x00,0x00,0x00,0x00};
static const uint8_t dm_font_icon_overcastclouds[14]  = {0x00,0x18,0x24,0x42,0x41,0x3F,0x00,0x18,0x24,0x42,0x3F,0x00,0x00,0x00};
static const uint8_t dm_font_icon_fog[14]             = {0x00,0x00,0x00,0x3E,0x00,0x55,0x00,0x3E,0x00,0x55,0x00,0x00,0x00,0x00};
static const uint8_t dm_font_icon_rain[14]            = {0x00,0x18,0x24,0x42,0x3F,0x00,0x20,0x28,0x0A,0x02,0x20,0x28,0x0A,0x00};
static const uint8_t dm_font_icon_squalls[14]         = {0x00,0x04,0x02,0x3C,0x00,0x00,0x1F,0x00,0x1C,0x02,0x04,0x00,0x00,0x00};
static const uint8_t dm_font_icon_thunderstorm[14]    = {0x00,0x18,0x24,0x42,0x3F,0x00,0x04,0x08,0x10,0x3C,0x08,0x10,0x20,0x00};
static const uint8_t dm_font_icon_snow[14]            = {0x00,0x18,0x24,0x42,0x3F,0x00,0x2A,0x00,0x55,0x00,0x2A,0x00,0x00,0x00};
static const uint8_t dm_font_icon_tornado[14]         = {0x00,0x00,0x00,0x00,0x1C,0x7F,0x3C,0x1E,0x3C,0x18,0x18,0x30,0x40,0x00};
static const uint8_t dm_font_icon_sand[14]            = {0x00,0x00,0x49,0x24,0x12,0x49,0x24,0x12,0x49,0x24,0x12,0x00,0x00,0x00};
static const uint8_t dm_font_icon_volcanicash[14]     = {0x00,0x49,0x49,0x22,0x14,0x6B,0x14,0x22,0x00,0x1C,0x1C,0x3E,0x7F,0x00};

/* Rising/falling arrows — used by the sunrise/sunset panel (up = rise,
 * down = set) instead of the sun-icon-plus-caret other themes draw there. */
static const uint8_t dm_font_arrow_up[14]   = {0x00,0x00,0x08,0x1C,0x3E,0x49,0x08,0x08,0x08,0x08,0x08,0x08,0x00,0x00};
static const uint8_t dm_font_arrow_down[14] = {0x00,0x00,0x08,0x08,0x08,0x08,0x08,0x08,0x49,0x3E,0x1C,0x08,0x00,0x00};

/* Humidity-drop and wind icons — replace the raw-pixel-math droplet/streak
 * graphics wl_humidity_panel()/wl_wind_panel() otherwise draw regardless of
 * theme, so this theme's panels stay consistently blocky/dot-matrix instead
 * of mixing in smooth procedural icon art. */
static const uint8_t dm_font_icon_humiditydrop[14] = {0x00,0x08,0x08,0x14,0x14,0x22,0x32,0x51,0x41,0x22,0x22,0x1C,0x00,0x00};
static const uint8_t dm_font_icon_wind[14]         = {0x00,0x04,0x02,0x3C,0x00,0x00,0x1F,0x00,0x1C,0x02,0x04,0x00,0x00,0x00};

/* Dedicated sunrise/sunset icons — used by the sunrise/sunset panels
 * specifically (24H_CX kind 4, and the "Weather" service's sunrise/sunset
 * panel); the Hi/Lo panel's up/down arrows (dm_font_arrow_up/down) are a
 * separate, unrelated pair and are NOT affected by these. Same sun +
 * horizon silhouette as the other themes' sunrise/sunset icon (wl_suntime/
 * ht_draw_suntime): only the caret direction below the horizon differs. */
static const uint8_t dm_font_icon_sunrise[14] = {0x00,0x08,0x49,0x22,0x1C,0x3E,0x7F,0x7F,0x00,0x00,0x08,0x14,0x22,0x00};
static const uint8_t dm_font_icon_sunset[14]  = {0x00,0x08,0x49,0x22,0x1C,0x3E,0x7F,0x7F,0x00,0x00,0x22,0x14,0x08,0x00};

/* Wind-unit glyphs — each label ("km/h" / "mph" / "m/s") packed into a
 * single combined glyph (two compressed lines of letterforms, same idea as
 * dm_font_am/dm_font_pm) rather than composed from the regular alphabet at
 * a squeezed pitch, so the wind panel's unit label stays legible and is
 * independently editable. dm_draw_text() special-cases these three exact
 * strings to draw the matching glyph instead of looping per character. */
static const uint8_t dm_font_unit_kmh[14] = {0x00,0x24,0x28,0x30,0x28,0x24,0x00,0x00,0x75,0x55,0x77,0x45,0x45,0x00};
static const uint8_t dm_font_unit_mph[14] = {0x00,0x36,0x2A,0x2A,0x22,0x22,0x00,0x00,0x75,0x55,0x77,0x45,0x45,0x00};
static const uint8_t dm_font_unit_ms[14]  = {0x00,0x36,0x2A,0x2A,0x22,0x22,0x00,0x00,0x73,0x54,0x72,0x41,0x46,0x00};

/* Dedicated "quarter panel" digit set — only the top-left 3 cols x 6 rows
 * of the 14-byte grid are used (rows 6-13 and the rightmost 4 columns
 * always 0/off); the rest of the standard 7x14 layout is unused so the font
 * editor's grid still works unchanged. Used only by dm_draw_hhmm(), which
 * draws hours over minutes as a compact 2x2 block of these tiny digits (see
 * that function) instead of a horizontal "HH:MM" string — decoupled from
 * dm_font_digit, which is tuned for a full 9px-cell tube digit and loses
 * clarity at this much smaller scale. */
static const uint8_t dm_font_qtr_digit0[14] = {0x70,0x50,0x50,0x50,0x50,0x70,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00};
static const uint8_t dm_font_qtr_digit1[14] = {0x20,0x60,0x20,0x20,0x20,0x70,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00};
static const uint8_t dm_font_qtr_digit2[14] = {0x70,0x10,0x70,0x40,0x40,0x70,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00};
static const uint8_t dm_font_qtr_digit3[14] = {0x70,0x10,0x70,0x10,0x10,0x70,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00};
static const uint8_t dm_font_qtr_digit4[14] = {0x50,0x50,0x70,0x10,0x10,0x10,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00};
static const uint8_t dm_font_qtr_digit5[14] = {0x70,0x40,0x70,0x10,0x10,0x70,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00};
static const uint8_t dm_font_qtr_digit6[14] = {0x70,0x40,0x70,0x50,0x50,0x70,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00};
static const uint8_t dm_font_qtr_digit7[14] = {0x70,0x10,0x10,0x10,0x10,0x10,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00};
static const uint8_t dm_font_qtr_digit8[14] = {0x70,0x50,0x70,0x50,0x50,0x70,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00};
static const uint8_t dm_font_qtr_digit9[14] = {0x70,0x50,0x70,0x10,0x10,0x70,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00};

/* END DM FONT BLOCK — marker for tools/dm_font_editor.py; keep this comment
 * right after the last glyph table if you add more. */

/* Look up the 14-row bit grid for a Unicode code point (ASCII directly, or a
 * handful of Latin-1 Supplement accents/degree via dm_draw_text_at's UTF-8
 * decode). Returns NULL for space/unknown — dm_draw_glyph() already treats
 * that as "every cell off", which is exactly the desired blank/unknown-icon
 * look (a fully off-color-painted cell, not a transparent gap). */
static const uint8_t *dm_glyph_bits(int cp)
{
    if (cp >= '0' && cp <= '9') return dm_font_digit[cp - '0'];
    if (cp >= 'a' && cp <= 'z') cp = cp - 'a' + 'A';   /* fold to uppercase */
    if (cp >= 'A' && cp <= 'Z') return dm_font_letter[cp - 'A'];
    switch (cp) {
        case ':':    return dm_font_colon;
        case '.':    return dm_font_dot;
        case '-':    return dm_font_minus;
        case '%':    return dm_font_percent;
        case '/':    return dm_font_slash;
        case 0x00B0: return dm_font_degree;                         /* °   */
        case 0x00C1: case 0x00E1: return dm_font_aacute;            /* Á á */
        case 0x00C4: case 0x00E4: return dm_font_adiaer;            /* Ä ä */
        case 0x00C9: case 0x00E9: return dm_font_eacute;            /* É é */
        case 0x00D8: case 0x00F8: return dm_font_oslash;            /* Ø ø */
        case 0x00C5: case 0x00E5: return dm_font_aring;             /* Å å */
        case DM_CP_AM:              return dm_font_am;
        case DM_CP_PM:              return dm_font_pm;
        case DM_CP_DEGREEC:         return dm_font_degreec;
        case DM_CP_DEGREEF:         return dm_font_degreef;
        case DM_CP_TEMPMINUS:       return dm_font_tempminus;
        case DM_CP_ICON_SUN:            return dm_font_icon_sun;
        case DM_CP_ICON_FEWCLOUDS:      return dm_font_icon_fewclouds;
        case DM_CP_ICON_OVERCASTCLOUDS: return dm_font_icon_overcastclouds;
        case DM_CP_ICON_FOG:            return dm_font_icon_fog;
        case DM_CP_ICON_RAIN:           return dm_font_icon_rain;
        case DM_CP_ICON_SQUALLS:        return dm_font_icon_squalls;
        case DM_CP_ICON_THUNDERSTORM:   return dm_font_icon_thunderstorm;
        case DM_CP_ICON_SNOW:           return dm_font_icon_snow;
        case DM_CP_ICON_TORNADO:        return dm_font_icon_tornado;
        case DM_CP_ICON_SAND:           return dm_font_icon_sand;
        case DM_CP_ICON_VOLCANICASH:    return dm_font_icon_volcanicash;
        case DM_CP_ARROW_UP:            return dm_font_arrow_up;
        case DM_CP_ARROW_DOWN:          return dm_font_arrow_down;
        case DM_CP_ICON_HUMIDITY:       return dm_font_icon_humiditydrop;
        case DM_CP_ICON_WIND:           return dm_font_icon_wind;
        case DM_CP_ICON_SUNRISE:        return dm_font_icon_sunrise;
        case DM_CP_ICON_SUNSET:         return dm_font_icon_sunset;
        case DM_CP_UNIT_KMH:            return dm_font_unit_kmh;
        case DM_CP_UNIT_MPH:            return dm_font_unit_mph;
        case DM_CP_UNIT_MS:             return dm_font_unit_ms;
        case DM_CP_QTR_0:               return dm_font_qtr_digit0;
        case DM_CP_QTR_1:               return dm_font_qtr_digit1;
        case DM_CP_QTR_2:               return dm_font_qtr_digit2;
        case DM_CP_QTR_3:               return dm_font_qtr_digit3;
        case DM_CP_QTR_4:               return dm_font_qtr_digit4;
        case DM_CP_QTR_5:               return dm_font_qtr_digit5;
        case DM_CP_QTR_6:               return dm_font_qtr_digit6;
        case DM_CP_QTR_7:               return dm_font_qtr_digit7;
        case DM_CP_QTR_8:               return dm_font_qtr_digit8;
        case DM_CP_QTR_9:               return dm_font_qtr_digit9;
    }
    return NULL;
}

/* Decode one UTF-8 code point from `s`; returns the byte length consumed
 * (>=1) and writes the code point to *cp_out (-1 for anything beyond the
 * Latin-1 Supplement range, which dm_glyph_bits treats as blank). Handles
 * only what this font's callers actually produce: ASCII and 2-byte
 * sequences (U+0080-U+07FF, which covers all Latin-1 accents). */
static int dm_utf8_decode(const char *s, int *cp_out)
{
    unsigned char c0 = (unsigned char)s[0];
    if (c0 == 0)             { *cp_out = 0;  return 0; }
    if (c0 < 0x80)           { *cp_out = c0; return 1; }
    if ((c0 & 0xE0) == 0xC0 && s[1]) {
        *cp_out = ((c0 & 0x1F) << 6) | ((unsigned char)s[1] & 0x3F);
        return 2;
    }
    if ((c0 & 0xF0) == 0xE0 && s[1] && s[2]) { *cp_out = -1; return 3; }
    if ((c0 & 0xF8) == 0xF0 && s[1] && s[2] && s[3]) { *cp_out = -1; return 4; }
    *cp_out = -1; return 1;   /* stray continuation/invalid byte */
}

/* Paint one on/off-color cell (a `cell`x`cell` px square), bounds-checked
 * against the 80x160 tube framebuffer. Plain overwrite, not alpha blend —
 * dot-matrix cells are fully opaque. */
static void dm_paint_cell(uint8_t *fb, int x, int y, int cell, int r, int g, int b)
{
    uint16_t v = wl_rgb565(r, g, b);
    uint8_t hi = (uint8_t)(v >> 8), lo = (uint8_t)(v & 0xFF);
    for (int yy = y; yy < y + cell; yy++) {
        if (yy < 0 || yy >= LCD_HEIGHT) continue;
        for (int xx = x; xx < x + cell; xx++) {
            if (xx < 0 || xx >= LCD_WIDTH) continue;
            uint8_t *px = fb + ((size_t)yy * LCD_WIDTH + xx) * 2;
            px[0] = hi; px[1] = lo;
        }
    }
}

/* Tile the whole 80x160 canvas with off-color cells at (cell, gap) pitch —
 * a continuous "unlit grid" backdrop, not just the inside of one glyph's own
 * bounding box. Elements drawn on top at the same pitch (icons, text) then
 * share one uniform dot density with the background instead of looking like
 * a different-sized element floating on black. Grid is anchored at (0,0);
 * glyphs centred so their own cells land in phase with it read as part of
 * the same grid, a few pixels of phase drift elsewhere is not worth chasing. */
static void dm_paint_grid_bg(uint8_t *fb, int cell, int gap, int off_r, int off_g, int off_b)
{
    int pitch = cell + gap;
    for (int y = 0; y < LCD_HEIGHT; y += pitch)
        for (int x = 0; x < LCD_WIDTH; x += pitch)
            dm_paint_cell(fb, x, y, cell, off_r, off_g, off_b);
}

/* Draw one glyph's full 7x14 grid centred at (cx, cy), every cell painted
 * on-color or off-color. `cell`/`gap` select the pitch — 9/2 for a
 * full-tube digit, smaller for multi-char labels (see dm_draw_text).
 * `clip_edges`: force the top and bottom grid row always off, so the glyph
 * itself only ever occupies the inner 7x12 rows while the overall 7x14
 * bounding box (and its centring) is unchanged — used for full-tube clock
 * digits only; multi-char labels pass false. */
static void dm_draw_glyph(uint8_t *fb, int cx, int cy, int cp, int cell, int gap,
                           bool clip_edges,
                           int on_r, int on_g, int on_b, int off_r, int off_g, int off_b)
{
    const uint8_t *bits = dm_glyph_bits(cp);
    int pitch = cell + gap;
    int gw = 7 * cell + 6 * gap, gh = 14 * cell + 13 * gap;
    int x0 = cx - gw / 2, y0 = cy - gh / 2;
    for (int row = 0; row < 14; row++) {
        bool edge_row = clip_edges && (row == 0 || row == 13);
        uint8_t rb = (bits && !edge_row) ? bits[row] : 0;
        int y = y0 + row * pitch;
        for (int col = 0; col < 7; col++) {
            bool on = (rb >> (6 - col)) & 1;
            int x = x0 + col * pitch;
            dm_paint_cell(fb, x, y, cell,
                          on ? on_r : off_r, on ? on_g : off_g, on ? on_b : off_b);
        }
    }
}

/* Multi-character label at an explicit pitch, UTF-8 aware, centred
 * horizontally and vertically at (cx, cy). Used both directly (fixed pitch,
 * e.g. AM/PM) and via dm_draw_text()'s auto-sizing wrapper below. */
static void dm_draw_text_at(uint8_t *fb, int cx, int cy, const char *str,
                             int cell, int gap, int intergap,
                             int on_r, int on_g, int on_b, int off_r, int off_g, int off_b)
{
    int glyph_w = 7 * cell + 6 * gap;
    int n = 0;
    for (const char *p = str; *p; ) {
        int cp; int adv = dm_utf8_decode(p, &cp);
        if (adv <= 0) break;
        p += adv; n++;
    }
    if (n == 0) return;
    int total_w = n * glyph_w + (n - 1) * intergap;
    int x = cx - total_w / 2 + glyph_w / 2;   /* centre of the first glyph */
    for (const char *p = str; *p; ) {
        int cp; int adv = dm_utf8_decode(p, &cp);
        if (adv <= 0) break;
        p += adv;
        dm_draw_glyph(fb, x, cy, cp, cell, gap, false, on_r, on_g, on_b, off_r, off_g, off_b);
        x += glyph_w + intergap;
    }
}

/* Auto-sizing multi-char label: tries the roomier "small" pitch first, falls
 * back to a tighter one if the string (up to ~4 chars in some languages —
 * "Sisä", "Auss", "Søn") would overflow the 80px tube at that size. Same
 * self-adapting idea as u8g2's proportional-width centring, just quantised
 * to two discrete sizes instead of continuous — a concrete default, easy to
 * retune once it's visible on real hardware. */
/* Maps a wind-unit label string to its dedicated combined glyph's code
 * point (0 if `str` isn't one of the three known labels). Shared by
 * dm_draw_text()'s compact small-pitch fallback (used wherever this label
 * shares a tube with other content, e.g. wl_wind_panel's icon+value+label
 * tube) and render_weather_wind()'s tube-4 full-size draw (that tube is
 * dedicated solely to the label, so it uses the standard cell=9/gap=2
 * full-tube pitch directly instead of routing through dm_draw_text). */
static int dm_unit_codepoint(const char *str)
{
    if (!strcmp(str, "km/h")) return DM_CP_UNIT_KMH;
    if (!strcmp(str, "mph"))  return DM_CP_UNIT_MPH;
    if (!strcmp(str, "m/s"))  return DM_CP_UNIT_MS;
    return 0;
}

static int dm_fit_cell(const char *str)
{
    int cell = 2, gap = 1, intergap = 2;
    int n = 0;
    for (const char *p = str; *p; ) {
        int cp; int adv = dm_utf8_decode(p, &cp);
        if (adv <= 0) break;
        p += adv; n++;
    }
    if (n > 0) {
        int glyph_w = 7 * cell + 6 * gap;
        int total_w = n * glyph_w + (n - 1) * intergap;
        if (total_w > LCD_WIDTH - 4) return 1;
    }
    return 2;
}

static void dm_draw_text_p(uint8_t *fb, int cx, int cy, const char *str, int cell,
                            int on_r, int on_g, int on_b, int off_r, int off_g, int off_b)
{
    int gap = 1, intergap = (cell >= 2) ? 2 : 1;
    dm_draw_text_at(fb, cx, cy, str, cell, gap, intergap, on_r, on_g, on_b, off_r, off_g, off_b);
}

static void dm_draw_text(uint8_t *fb, int cx, int cy, const char *str,
                          int on_r, int on_g, int on_b, int off_r, int off_g, int off_b)
{
    /* Wind-unit labels get a single dedicated glyph instead of being
     * composed letter-by-letter — every caller that draws one of these
     * exact strings via this compact small-pitch path picks it up
     * automatically. This pitch is for contexts sharing a tube with other
     * content (e.g. wl_wind_panel's label line); a dedicated full tube for
     * just the label (render_weather_wind's tube 4) draws directly at the
     * standard cell=9/gap=2 pitch instead of coming through here. */
    int unit_cp = dm_unit_codepoint(str);
    if (unit_cp) {
        dm_draw_glyph(fb, cx, cy, unit_cp, 2, 1, false, on_r, on_g, on_b, off_r, off_g, off_b);
        return;
    }

    dm_draw_text_p(fb, cx, cy, str, dm_fit_cell(str), on_r, on_g, on_b, off_r, off_g, off_b);
}

/* Floor `v` to the nearest multiple of `pitch` (never negative-biased for
 * the positive coordinates these glyphs use) — used by the "_on" variants
 * below so a glyph's lit cells always land on the same lattice as
 * dm_paint_grid_bg()'s background, regardless of the glyph's own arbitrary
 * requested centre. */
static int dm_snap(int v, int pitch)
{
    int r = v % pitch;
    if (r < 0) r += pitch;
    return v - r;
}

/* Like dm_draw_glyph(), but paints ONLY the on-color cells — off cells are
 * left untouched, showing whatever's already there (meant to be drawn over
 * a dm_paint_grid_bg() backdrop, not as a standalone glyph, since nothing
 * paints the "unlit" look otherwise). x0/y0 are snapped to the pitch grid
 * so on-cells always align with the background's lattice. */
static void dm_draw_glyph_on(uint8_t *fb, int cx, int cy, int cp, int cell, int gap,
                              bool clip_edges, int on_r, int on_g, int on_b)
{
    const uint8_t *bits = dm_glyph_bits(cp);
    int pitch = cell + gap;
    int gw = 7 * cell + 6 * gap, gh = 14 * cell + 13 * gap;
    int x0 = dm_snap(cx - gw / 2, pitch);
    int y0 = dm_snap(cy - gh / 2, pitch);
    for (int row = 0; row < 14; row++) {
        bool edge_row = clip_edges && (row == 0 || row == 13);
        uint8_t rb = (bits && !edge_row) ? bits[row] : 0;
        int y = y0 + row * pitch;
        for (int col = 0; col < 7; col++) {
            if (!((rb >> (6 - col)) & 1)) continue;
            int x = x0 + col * pitch;
            dm_paint_cell(fb, x, y, cell, on_r, on_g, on_b);
        }
    }
}

/* Like dm_draw_glyph_on(), but keeps the glyph at its own larger, intended
 * footprint instead of shrinking to match the tube's shared (smaller) dot
 * pitch: each of the glyph's 7x14 cells is subdivided into a `scale` x
 * `scale` block of dots at that shared (cell, gap) pitch — e.g. scale=2
 * turns one original cell into a 2x2 block of 4 smaller dots — rather than
 * just drawing the same 7x14 grid smaller. Icon silhouette and overall size
 * stay put; only the dot density inside it changes to match everything else
 * sharing the tube. Positions still snap to the shared pitch grid. */
static void dm_draw_glyph_on_scaled(uint8_t *fb, int cx, int cy, int cp,
                                     int cell, int gap, int scale,
                                     bool clip_edges, int on_r, int on_g, int on_b)
{
    if (scale < 1) scale = 1;
    const uint8_t *bits = dm_glyph_bits(cp);
    int pitch = cell + gap;
    int cols = 7 * scale, rows = 14 * scale;
    int gw = cols * cell + (cols - 1) * gap;
    int gh = rows * cell + (rows - 1) * gap;
    int x0 = dm_snap(cx - gw / 2, pitch);
    int y0 = dm_snap(cy - gh / 2, pitch);
    for (int row = 0; row < rows; row++) {
        int orig_row = row / scale;
        bool edge_row = clip_edges && (orig_row == 0 || orig_row == 13);
        uint8_t rb = (bits && !edge_row) ? bits[orig_row] : 0;
        int y = y0 + row * pitch;
        for (int col = 0; col < cols; col++) {
            int orig_col = col / scale;
            if (!((rb >> (6 - orig_col)) & 1)) continue;
            int x = x0 + col * pitch;
            dm_paint_cell(fb, x, y, cell, on_r, on_g, on_b);
        }
    }
}

/* On-only counterpart to dm_draw_text_at(). */
static void dm_draw_text_at_on(uint8_t *fb, int cx, int cy, const char *str,
                                int cell, int gap, int intergap, int on_r, int on_g, int on_b)
{
    int glyph_w = 7 * cell + 6 * gap;
    int n = 0;
    for (const char *p = str; *p; ) {
        int cp; int adv = dm_utf8_decode(p, &cp);
        if (adv <= 0) break;
        p += adv; n++;
    }
    if (n == 0) return;
    int total_w = n * glyph_w + (n - 1) * intergap;
    int x = cx - total_w / 2 + glyph_w / 2;
    for (const char *p = str; *p; ) {
        int cp; int adv = dm_utf8_decode(p, &cp);
        if (adv <= 0) break;
        p += adv;
        dm_draw_glyph_on(fb, x, cy, cp, cell, gap, false, on_r, on_g, on_b);
        x += glyph_w + intergap;
    }
}

/* On-only counterpart to dm_draw_text_p() — explicit pitch, no auto-sizing. */
static void dm_draw_text_p_on(uint8_t *fb, int cx, int cy, const char *str, int cell,
                               int on_r, int on_g, int on_b)
{
    int gap = 1, intergap = (cell >= 2) ? 2 : 1;
    dm_draw_text_at_on(fb, cx, cy, str, cell, gap, intergap, on_r, on_g, on_b);
}

/* On-only counterpart to dm_draw_text() — auto-sizing, including the
 * wind-unit special case. */
static void dm_draw_text_on(uint8_t *fb, int cx, int cy, const char *str, int on_r, int on_g, int on_b)
{
    int unit_cp = dm_unit_codepoint(str);
    if (unit_cp) {
        dm_draw_glyph_on(fb, cx, cy, unit_cp, 2, 1, false, on_r, on_g, on_b);
        return;
    }
    dm_draw_text_p_on(fb, cx, cy, str, dm_fit_cell(str), on_r, on_g, on_b);
}

/* Sunrise/sunset time, drawn as a single composed 7x14 virtual grid — the
 * same overall footprint as any other glyph — built from four dedicated
 * "quarter panel" digits (dm_font_qtr_*, 3 cols x 6 rows each): hour digits
 * ("HH") in the top-left/top-right quadrant, minute digits ("MM") in the
 * bottom-left/bottom-right quadrant. Columns: 3 + 1(gap) + 3 = 7. Rows:
 * 6 + 2(gap) + 6 = 14 — a 2-row gap (not 1) is what makes the 2x2 block of
 * 6-row digits total exactly 14, matching a full-size glyph. No ':' glyph
 * is needed; the row gap itself reads as the separator. Same cell/gap/pitch
 * math as dm_draw_glyph(), so `cell`/`gap` are picked per call site exactly
 * like any other glyph — larger where this has a tube to itself, smaller
 * where it shares a half-tube with a sunrise/sunset icon. Expects the fixed
 * "%02d:%02d" (or "--:--") format both call sites use — str[0..1] = hours,
 * str[2] = ':' (skipped), str[3..4] = minutes; '-' falls back to a blank
 * cell, matching the no-data case. */
static void dm_draw_hhmm(uint8_t *fb, int cx, int cy, const char *str, int cell, int gap,
                          int on_r, int on_g, int on_b, int off_r, int off_g, int off_b)
{
    if (strlen(str) < 5) return;
    const uint8_t *h0 = (str[0] >= '0' && str[0] <= '9') ? dm_glyph_bits(DM_CP_QTR_0 + (str[0] - '0')) : NULL;
    const uint8_t *h1 = (str[1] >= '0' && str[1] <= '9') ? dm_glyph_bits(DM_CP_QTR_0 + (str[1] - '0')) : NULL;
    const uint8_t *m0 = (str[3] >= '0' && str[3] <= '9') ? dm_glyph_bits(DM_CP_QTR_0 + (str[3] - '0')) : NULL;
    const uint8_t *m1 = (str[4] >= '0' && str[4] <= '9') ? dm_glyph_bits(DM_CP_QTR_0 + (str[4] - '0')) : NULL;

    uint8_t grid[14] = {0};   /* rows 6-7 stay 0: the 2-row hour/minute gap */
    for (int i = 0; i < 6; i++) {
        grid[i]     = (h0 ? h0[i] : 0) | ((h1 ? h1[i] : 0) >> 4);
        grid[8 + i] = (m0 ? m0[i] : 0) | ((m1 ? m1[i] : 0) >> 4);
    }

    int pitch = cell + gap;
    int gw = 7 * cell + 6 * gap, gh = 14 * cell + 13 * gap;
    int x0 = cx - gw / 2, y0 = cy - gh / 2;
    for (int row = 0; row < 14; row++) {
        uint8_t rb = grid[row];
        int y = y0 + row * pitch;
        for (int col = 0; col < 7; col++) {
            bool on = (rb >> (6 - col)) & 1;
            int x = x0 + col * pitch;
            dm_paint_cell(fb, x, y, cell, on ? on_r : off_r, on ? on_g : off_g, on ? on_b : off_b);
        }
    }
}

static void wl_draw_tube(int tube, char ch, const wl_scene_t *sc);  /* forward */

/* Pre-renders both colon-ON and colon-OFF states for tube 2 into PSRAM,
 * computes the bounding box of pixels that differ (the glyph footprint), and
 * pushes the correct current state to the LCD.
 *
 * For animated WL or a pure-WL background (no static theme image) the cache
 * is not useful — falls back to an ordinary wl_draw_tube() call without
 * caching.  Called from render_weatherlive() at every full-render tick.       */
static void wl_render_colon_tube(const struct tm *t, const wl_scene_t *sc)
{
    bool need_cache = s_wl_is_custom && s_wl_bg_theme[0] != '\0' &&
                      strncmp(s_wl_bg_theme, "WeatherLive", 11) != 0;
    bool colon_on   = (t->tm_sec % 2 == 0);

    if (!need_cache) {
        s_wl_colon_cache_valid = false;
        wl_draw_tube(2, colon_on ? ':' : ' ', sc);
        return;
    }

    uint8_t *fb = wl_fb();
    if (!fb) {
        s_wl_colon_cache_valid = false;
        display_fill(2, wl_rgb565(sc->tr, sc->tg, sc->tb));
        return;
    }

    size_t frame_sz = (size_t)LCD_WIDTH * LCD_HEIGHT * 2;

    if (!s_wl_colon_on_buf)  s_wl_colon_on_buf  = PSRAM_MALLOC(frame_sz);
    if (!s_wl_colon_off_buf) s_wl_colon_off_buf = PSRAM_MALLOC(frame_sz);

    if (!s_wl_colon_on_buf || !s_wl_colon_off_buf) {
        s_wl_colon_cache_valid = false;
        wl_draw_tube(2, colon_on ? ':' : ' ', sc);
        return;
    }

    /* Cache hit: buffers and diff-box are current — skip the expensive repaint
     * and just copy the right frame into fb, then push it to the LCD.
     * Invalidated externally (s_wl_colon_cache_valid = false) on any config,
     * mode, or theme change so a rebuild happens on the next full render.     */
    if (s_wl_colon_cache_valid) {
        memcpy(fb, colon_on ? s_wl_colon_on_buf : s_wl_colon_off_buf, frame_sz);
        display_show_digit(2, fb, LCD_WIDTH, LCD_HEIGHT);
        return;
    }

    /* Render OFF state (background only) → save */
    wl_paint_background(fb, 2, sc);
    memcpy(s_wl_colon_off_buf, fb, frame_sz);

    /* Render ON state (background + colon glyph) → save; fb now holds ON */
    wl_glyph(fb, ':');
    memcpy(s_wl_colon_on_buf, fb, frame_sz);

    /* Compute diff-box: bounding rect of pixels that differ ON vs OFF */
    int bx0 = LCD_WIDTH, by0 = LCD_HEIGHT, bx1 = -1, by1 = -1;
    for (int y = 0; y < LCD_HEIGHT; y++) {
        const uint16_t *r_on  = (const uint16_t *)(s_wl_colon_on_buf  + y * LCD_WIDTH * 2);
        const uint16_t *r_off = (const uint16_t *)(s_wl_colon_off_buf + y * LCD_WIDTH * 2);
        for (int x = 0; x < LCD_WIDTH; x++) {
            if (r_on[x] != r_off[x]) {
                if (x < bx0) bx0 = x;
                if (x > bx1) bx1 = x;
                if (y < by0) by0 = y;
                if (y > by1) by1 = y;
            }
        }
    }
    if (bx1 < 0) { bx0 = 0; by0 = 0; bx1 = 1; by1 = 1; }  /* empty glyph guard */

    s_wl_colon_bx0 = (int16_t)bx0;
    s_wl_colon_by0 = (int16_t)by0;
    s_wl_colon_bw  = (int16_t)(bx1 - bx0 + 1);
    s_wl_colon_bh  = (int16_t)(by1 - by0 + 1);
    s_wl_colon_cache_valid = true;

    /* Push current state; fb already holds the ON frame after wl_glyph() */
    if (!colon_on) memcpy(fb, s_wl_colon_off_buf, frame_sz);
    display_show_digit(2, fb, LCD_WIDTH, LCD_HEIGHT);
}

/* Fast colon blink for the static-custom-face: pushes only the diff-box
 * region from the PSRAM-cached ON or OFF frame — same pixel-budget as
 * display_show_colon_blink() but uses the WL/TTF-rendered glyph instead of
 * a theme JPEG.  Falls back to wl_draw_tube() when the cache is not yet
 * populated.
 *
 * Needs its own burn-in/snow guard for the same reason as
 * display_show_colon_blink(): this writes straight to tube 2's SPI window,
 * bypassing wl_draw_tube()'s guard below (which only covers the
 * cache-not-yet-populated fallback), so without it a running Anti Burn-in /
 * LCD Refresh session would get its tube 2 fill overwritten by the colon
 * every second on a static custom/WeatherLive face. */
static void wl_show_colon_blink(bool show_colon)
{
    if ((s_burnin_mask | s_snow_mask) & (1u << 2)) return;
    if (!s_wl_colon_cache_valid) {
        if (s_wl_scene_valid)
            wl_draw_tube(2, show_colon ? ':' : ' ', &s_wl_last_scene);
        return;
    }

    const uint8_t *buf = show_colon ? s_wl_colon_on_buf : s_wl_colon_off_buf;

    bool    do_px  = s_gamma_lut_active[2];    /* brightness+gamma combined LUT */

    select_tube(2);
    /* Profile offsets INCLUDED — this was the one window computation in the
     * file missing them, so on panels with a non-zero profile offset (the
     * ST7735S replacements) the colon box landed displaced by 1-2 px,
     * smearing the colon and leaving a stale bright edge at the box border. */
    uint8_t ox = (uint8_t)((int)LCD_OFFSET_X + (int)s_burnin_shift_x
                            + (int)s_col_offsets[2] + (int)s_profile_col_off[2] + s_wl_colon_bx0);
    uint8_t oy = (uint8_t)((int)LCD_OFFSET_Y + (int)s_row_offsets[2] + (int)s_profile_row_off[2] + s_wl_colon_by0);
    open_lcd_window(ox, oy, (uint8_t)s_wl_colon_bw, (uint8_t)s_wl_colon_bh);

    uint8_t line[LCD_WIDTH * 2];
    for (int yy = 0; yy < s_wl_colon_bh; yy++) {
        const uint8_t *src = buf + ((size_t)(s_wl_colon_by0 + yy) * LCD_WIDTH
                                    + s_wl_colon_bx0) * 2;
        if (do_px) {
            for (int xx = 0; xx < s_wl_colon_bw; xx++) {
                uint16_t px = ((uint16_t)src[xx*2] << 8) | src[xx*2+1];
                px = wl_apply_px(px, 2, do_px);
                line[xx*2] = (uint8_t)(px >> 8); line[xx*2+1] = (uint8_t)(px & 0xFF);
            }
        } else {
            memcpy(line, src, (size_t)s_wl_colon_bw * 2);
        }
        spi_tx_pixels(line, (size_t)(s_wl_colon_bw * 2));
    }
    deselect_all();
}

/* Push a WeatherLive tube frame using dirty-row SPI optimisation.
 *
 * Compares `data` (raw RGB565, PSRAM) row-by-row against the stored previous
 * frame and only issues CASET/RASET+pixel-data for contiguous spans of changed
 * rows.  Unchanged rows are not transmitted — saves ~45% SPI bandwidth in
 * clear-sky animated frames (only cloud/star rows change).
 *
 * Falls back to a full display_show_digit() push on the first frame for each
 * tube (no prior state), when the burn-in column shift changes (window moved),
 * or when the prev buffer could not be allocated from PSRAM.
 *
 * Only call with w==LCD_WIDTH and h==LCD_HEIGHT (full-tube frames). */
static void display_show_digit_dirty(int tube, const uint8_t *data, int w, int h)
{
    if (tube < 0 || tube >= LCD_COUNT || !data) return;

    /* Consume the sky-cache margin source now (the full-push fallback's
     * display_show_digit would otherwise clear it first); re-arm before
     * delegating so the fallback paints the same sky margin. */
    const uint8_t *marg_src = s_wl_edge_margin_src ? s_wl_edge_margin_src : data;
    s_wl_edge_margin_src = NULL;
    if (BURNIN_HELD(tube) && !s_bi_bypass) { s_wl_prev_valid[tube] = false; return; }
    cap_note_frame(tube, data, w, h);

    const size_t tube_bytes = (size_t)w * h * 2;
    const int    row_bytes  = w * 2;

    /* Lazy-init per-tube previous-frame buffer from PSRAM. */
    if (!s_wl_prev_fb[tube])
        s_wl_prev_fb[tube] = (uint8_t *)heap_caps_malloc(tube_bytes, MALLOC_CAP_SPIRAM);

    /* If the burn-in column window moved, this is the first valid frame, or the
     * prev buffer is stale (WeatherLive was inactive — mode switch happened),
     * fall through to a full push so the entire panel is coherent, then seed
     * the previous-frame buffer for the next call. */
    int64_t now_us = esp_timer_get_time();
    bool shift_changed = (s_wl_prev_valid[tube] &&
                          s_wl_prev_shift[tube] != s_burnin_shift_x);
    bool stale = (s_wl_prev_valid[tube] &&
                  (now_us - s_wl_prev_call_us[tube]) > WL_DIRTY_STALE_US);
    if (!s_wl_prev_fb[tube] || !s_wl_prev_valid[tube] || shift_changed || stale) {
        s_wl_edge_margin_src = marg_src;   /* re-arm for the delegated full push */
        display_show_digit(tube, data, w, h);
        if (s_wl_prev_fb[tube]) {
            memcpy(s_wl_prev_fb[tube], data, tube_bytes);
            s_wl_prev_valid[tube] = true;
            s_wl_prev_shift[tube] = s_burnin_shift_x;
            s_wl_prev_call_us[tube] = now_us;
        }
        return;
    }
    s_wl_prev_call_us[tube] = now_us;

    uint8_t *prev = s_wl_prev_fb[tube];

    /* If the update-indicator state changed for tube 5, invalidate those 4
     * rows in the prev buffer so they are always resent on the transition
     * frame (indicator appears/disappears cleanly). */
    if (tube == LCD_COUNT - 1 &&
        (bool)s_update_indicator != s_wl_prev_indicator) {
        memset(prev + (h - 4) * row_bytes, 0xFF, (size_t)4 * row_bytes);
        s_wl_prev_indicator = s_update_indicator;
    }

    /* ── Dirty-row comparison ──────────────────────────────────────────── */
    /* Pre-compute window offsets (mirrors display_show_digit). */
    uint8_t ox = (uint8_t)((int)LCD_OFFSET_X + (int)s_burnin_shift_x + (int)s_col_offsets[tube] + (int)s_profile_col_off[tube]);
    uint8_t oy = (uint8_t)((int)LCD_OFFSET_Y                          + (int)s_row_offsets[tube] + (int)s_profile_row_off[tube]);

    bool    do_px   = s_gamma_lut_active[tube];    /* brightness+gamma combined LUT */

    bool  want_marg = (w == LCD_WIDTH && h <= LCD_HEIGHT);

    /* Static so it lives off the task stack (same reasoning as cfg_snap's
     * static local a few hundred lines down: this task's stack budget is
     * tight). */
    static uint8_t s_dd_chunk[LCD_WIDTH * 2 * DISP_CHUNK_ROWS];

    bool any_dirty = false;
    int  span_start = -1;

    /* select_tube must be called before the first open_lcd_window; deselect_all
     * must be called at the end.  We call select_tube once here even if no rows
     * turn out to be dirty — it is cheap, and deselect_all below handles it. */
    select_tube(tube);

    /* Iterate one row past the end (r == h) to flush the final open span. */
    for (int r = 0; r <= h; r++) {
        bool row_dirty = (r < h) &&
                         (memcmp(data + r * row_bytes,
                                 prev + r * row_bytes, (size_t)row_bytes) != 0);

        if (row_dirty && span_start < 0) {
            span_start = r;              /* begin a new contiguous span */
        } else if (!row_dirty && span_start >= 0) {
            /* Closed span [span_start, r) — issue window + pixel data. */
            int span_h = r - span_start;
            open_lcd_window(ox, (uint8_t)(oy + span_start), (uint8_t)w, (uint8_t)span_h);

            for (int y = 0; y < span_h; y += DISP_CHUNK_ROWS) {
                int rows    = (y + DISP_CHUNK_ROWS <= span_h) ? DISP_CHUNK_ROWS : span_h - y;
                int abs_row = span_start + y;
                size_t len  = (size_t)(rows * w * 2);

                memcpy(s_dd_chunk, data + abs_row * row_bytes, len);
                if (do_px) {
                    int npx = rows * w;
                    for (int j = 0; j < npx; j++) {
                        uint16_t px = ((uint16_t)s_dd_chunk[j * 2] << 8) | s_dd_chunk[j * 2 + 1];
                        px = wl_apply_px(px, tube, do_px);
                        s_dd_chunk[j * 2]     = (uint8_t)(px >> 8);
                        s_dd_chunk[j * 2 + 1] = (uint8_t)(px & 0xFF);
                    }
                }
                spi_tx_sync(s_dd_chunk, len);
            }

            /* Update prev for exactly this span.  Clean rows already equal data
             * (that is why they were not dirty), so copying only changed spans
             * keeps prev == data while skipping the unchanged-row PSRAM writes
             * that the old full-frame memcpy did every frame. */
            memcpy(prev + (size_t)span_start * row_bytes,
                   data + (size_t)span_start * row_bytes,
                   (size_t)span_h * row_bytes);

            any_dirty  = true;
            span_start = -1;
        }
    }

    if (any_dirty) {
        /* Repaint the burn-in edge margin from marg_src (the smooth sky-cache
         * column, not the rain-streaked frame) so a streak sitting on the edge
         * column isn't duplicated into a fat band.  NARROW on purpose: this is
         * the 20 Hz animated hot path, so it only touches the |shift| columns
         * the current shift nominally exposes (matching the original,
         * pre-full-band cost — zero at shift=0).  The wider correctness paint
         * that covers actual glass misalignment on the ST7735S replacements
         * already ran this hour via the shift_changed full-push fallback
         * above (see wl_paint_edge_margin_full in display_show_digit) — it
         * doesn't need to repeat every frame in between. */
        if (want_marg)
            wl_paint_edge_margin_narrow(tube, marg_src, oy, h, do_px);
        if (tube == LCD_COUNT - 1 && s_update_indicator)
            stamp_update_indicator_bottom(ox, oy, w, h);
    }

    deselect_all();
}

/* Render one clock glyph (digit, ':' or blank) onto `tube`, over the scene's
 * sky panorama. */
static void wl_draw_tube(int tube, char ch, const wl_scene_t *sc)
{
    /* Skip any tube held by the color-cycle or snow burn-in — it gets
     * overwritten by display_fill()/display_fill_snow() in the display task
     * right after normal rendering anyway (see the identical guard and
     * comment in display_show_image()). Avoids a push-then-immediately-
     * overwrite flicker race. */
    if ((s_burnin_mask | s_snow_mask) & (1u << tube)) return;
    uint8_t *fb = wl_fb();
    if (!fb) { display_fill(tube, wl_rgb565(sc->tr, sc->tg, sc->tb)); return; }
    wl_paint_background(fb, tube, sc);
    wl_glyph(fb, ch);
    display_show_digit_dirty(tube, fb, LCD_WIDTH, LCD_HEIGHT);
}

/* Extracts the filename stem (no directory, no extension) from an asset
 * path, e.g. "/images/themes/Foo/Numbers/5.jpg" -> "5". Shared by the three
 * procedural theme dispatchers below (wl_render_asset/dm_render_asset/
 * seg_render_asset), which each used to inline this identically. */
static void asset_basename(const char *path, char *name, size_t name_sz)
{
    const char *slash = strrchr(path, '/');
    const char *bp    = slash ? slash + 1 : path;       /* e.g. "5.jpg" */
    size_t i = 0;
    for (; bp[i] && bp[i] != '.' && i < name_sz - 1; i++) name[i] = bp[i];
    name[i] = '\0';
}

/* WeatherLive has no JPEG theme assets, so when a non-clock mode (weather,
 * follower counts, …) asks to show a theme image, we render
 * the requested asset procedurally as a glyph/number over a solid black
 * background instead.  `path` is the LittleFS asset path that was about to be
 * loaded; the basename selects the glyph.  Digits and the colon/dot/minus match
 * the clock's look; degree/percent/AM-PM/K-M get a sensible procedural stand-in;
 * weather-condition icons and mode logos (no glyph equivalent) draw black. */
static void wl_render_asset(int tube, const char *path)
{
    char name[32];
    asset_basename(path, name, sizeof(name));

    uint8_t *fb = wl_fb();
    if (!fb) { display_fill(tube, 0x0000); return; }
    memset(fb, 0, (size_t)LCD_WIDTH * LCD_HEIGHT * 2);   /* black fill */

    if (name[0] >= '0' && name[0] <= '9' && name[1] == '\0') {
        wl_glyph(fb, name[0]);                            /* single digit */
    } else if (!strcmp(name, "colon")) {
        wl_glyph(fb, ':');
    } else if (!strcmp(name, "dot")) {
        wl_glyph(fb, '.');
    } else if (!strcmp(name, "minus")) {
        wl_glyph(fb, '-');
    } else if (!strcmp(name, "blank")) {
        /* black only */
    } else if (!strcmp(name, "degreec") || !strcmp(name, "degreef")) {
        /* Full-tube upscaled letter in the selected font — matches digit tubes. */
        wl_glyph(fb, (name[6] == 'f') ? 'F' : 'C');
    } else if (!strcmp(name, "humidity")) {
        wl_glyph(fb, '%');
    } else if (!strcmp(name, "am")) {
        /* Two chars can't go through wl_glyph's single-char path; use wl_text
         * with the selected font so the typeface still matches. */
        wl_text(fb, 40, 96, u8g2_font_logisoso28_tf,
                "AM", s_wl_glyph_r, s_wl_glyph_g, s_wl_glyph_b, 0);
    } else if (!strcmp(name, "pm")) {
        wl_text(fb, 40, 96, u8g2_font_logisoso28_tf,
                "PM", s_wl_glyph_r, s_wl_glyph_g, s_wl_glyph_b, 0);
    } else if (!strcmp(name, "m-sub")) {
        wl_glyph(fb, 'M');
    } else if (!strcmp(name, "k-sub")) {
        wl_glyph(fb, 'K');
    }
    /* else: weather-condition icons / platform logos → leave black. */

    display_show_digit(tube, fb, LCD_WIDTH, LCD_HEIGHT);
}

/* "DotMatrix" theme's asset dispatcher — same filename-parsing and branch set
 * as wl_render_asset() above, but drawing dot-matrix glyphs (every cell
 * painted on/off-color) instead of the WeatherLive font. See the DotMatrix
 * font block above wl_draw_tube's forward declaration for the rendering
 * primitives. */
static void dm_render_asset(int tube, const char *path)
{
    char name[32];
    asset_basename(path, name, sizeof(name));

    uint8_t *fb = wl_fb();
    if (!fb) { display_fill(tube, 0x0000); return; }
    /* wl_fb() is a shared scratch buffer reused by every procedural render —
     * dm_paint_cell() only touches each cell's own pixels, never the 2px
     * gutter between cells, so without this the gutters (and anything
     * outside the glyph's bounding box) would keep showing whatever was
     * drawn into this buffer last (a previous digit, another tube's frame).
     * The background is always solid black, regardless of dm_off_color. */
    memset(fb, 0, (size_t)LCD_WIDTH * LCD_HEIGHT * 2);

    int on_r = s_dm_on_r, on_g = s_dm_on_g, on_b = s_dm_on_b;
    int off_r = s_dm_off_r, off_g = s_dm_off_g, off_b = s_dm_off_b;
    const int cx = LCD_WIDTH / 2, cy = LCD_HEIGHT / 2;   /* 40, 80 */

    if (name[0] >= '0' && name[0] <= '9' && name[1] == '\0') {
        dm_draw_glyph(fb, cx, cy, name[0], 9, 2, true, on_r, on_g, on_b, off_r, off_g, off_b);
    } else if (!strcmp(name, "colon")) {
        dm_draw_glyph(fb, cx, cy, ':', 9, 2, true, on_r, on_g, on_b, off_r, off_g, off_b);
    } else if (!strcmp(name, "dot")) {
        dm_draw_glyph(fb, cx, cy, '.', 9, 2, true, on_r, on_g, on_b, off_r, off_g, off_b);
    } else if (!strcmp(name, "minus")) {
        /* Only ever reached via display_path_temperature(..., "minus") — the
         * Temperature-panel minus sign — so this is safely its own dedicated
         * glyph, decoupled from the regular alphabet's '-'. */
        dm_draw_glyph(fb, cx, cy, DM_CP_TEMPMINUS, 9, 2, true, on_r, on_g, on_b, off_r, off_g, off_b);
    } else if (!strcmp(name, "degreec") || !strcmp(name, "degreef")) {
        dm_draw_glyph(fb, cx, cy, (name[6] == 'f') ? DM_CP_DEGREEF : DM_CP_DEGREEC,
                      9, 2, true, on_r, on_g, on_b, off_r, off_g, off_b);
    } else if (!strcmp(name, "humidity")) {
        /* Matches wl_render_asset's precedent: the "humidity" ASSET NAME is
         * the "%" unit symbol (e.g. tube 4 in render_weather()'s humidity
         * panel), not the droplet icon — those are two different things
         * that happen to share a confusingly similar name. The droplet is
         * DM_CP_ICON_HUMIDITY, wired up separately (wl_humidity_panel(),
         * and render_weather()'s own tube-0 droplet). */
        dm_draw_glyph(fb, cx, cy, '%', 9, 2, true, on_r, on_g, on_b, off_r, off_g, off_b);
    } else if (!strcmp(name, "am") || !strcmp(name, "pm")) {
        /* Single combined glyph (not two stacked draws) — same 9/2 full-tube
         * pitch as every other glyph here. Each glyph's own bitmap already
         * has the letter and "M" compressed into its top/bottom halves. */
        dm_draw_glyph(fb, cx, cy, (name[0] == 'a') ? DM_CP_AM : DM_CP_PM,
                      9, 2, true, on_r, on_g, on_b, off_r, off_g, off_b);
    } else if (!strcmp(name, "m-sub")) {
        dm_draw_glyph(fb, cx, cy, 'M', 9, 2, true, on_r, on_g, on_b, off_r, off_g, off_b);
    } else if (!strcmp(name, "k-sub")) {
        dm_draw_glyph(fb, cx, cy, 'K', 9, 2, true, on_r, on_g, on_b, off_r, off_g, off_b);
    } else if (!strcmp(name, "sun")) {
        dm_draw_glyph(fb, cx, cy, DM_CP_ICON_SUN, 9, 2, true, on_r, on_g, on_b, off_r, off_g, off_b);
    } else if (!strcmp(name, "fewClouds")) {
        dm_draw_glyph(fb, cx, cy, DM_CP_ICON_FEWCLOUDS, 9, 2, true, on_r, on_g, on_b, off_r, off_g, off_b);
    } else if (!strcmp(name, "overcastClouds")) {
        dm_draw_glyph(fb, cx, cy, DM_CP_ICON_OVERCASTCLOUDS, 9, 2, true, on_r, on_g, on_b, off_r, off_g, off_b);
    } else if (!strcmp(name, "fog")) {
        dm_draw_glyph(fb, cx, cy, DM_CP_ICON_FOG, 9, 2, true, on_r, on_g, on_b, off_r, off_g, off_b);
    } else if (!strcmp(name, "rain")) {
        dm_draw_glyph(fb, cx, cy, DM_CP_ICON_RAIN, 9, 2, true, on_r, on_g, on_b, off_r, off_g, off_b);
    } else if (!strcmp(name, "squalls")) {
        dm_draw_glyph(fb, cx, cy, DM_CP_ICON_SQUALLS, 9, 2, true, on_r, on_g, on_b, off_r, off_g, off_b);
    } else if (!strcmp(name, "thunderstorm")) {
        dm_draw_glyph(fb, cx, cy, DM_CP_ICON_THUNDERSTORM, 9, 2, true, on_r, on_g, on_b, off_r, off_g, off_b);
    } else if (!strcmp(name, "snow")) {
        dm_draw_glyph(fb, cx, cy, DM_CP_ICON_SNOW, 9, 2, true, on_r, on_g, on_b, off_r, off_g, off_b);
    } else if (!strcmp(name, "tornado")) {
        dm_draw_glyph(fb, cx, cy, DM_CP_ICON_TORNADO, 9, 2, true, on_r, on_g, on_b, off_r, off_g, off_b);
    } else if (!strcmp(name, "sand")) {
        dm_draw_glyph(fb, cx, cy, DM_CP_ICON_SAND, 9, 2, true, on_r, on_g, on_b, off_r, off_g, off_b);
    } else if (!strcmp(name, "volcanicAsh")) {
        dm_draw_glyph(fb, cx, cy, DM_CP_ICON_VOLCANICASH, 9, 2, true, on_r, on_g, on_b, off_r, off_g, off_b);
    } else {
        /* "blank", platform logos (youtube/instagram/etc.) → a full grid of
         * off-color cells (dm_glyph_bits returns NULL for an unmapped code
         * point, which dm_draw_glyph already paints as "every cell off") —
         * the dot-matrix equivalent of wl_render_asset's "leave black". */
        dm_draw_glyph(fb, cx, cy, ' ', 9, 2, true, on_r, on_g, on_b, off_r, off_g, off_b);
    }

    display_show_digit(tube, fb, LCD_WIDTH, LCD_HEIGHT);
}

/* ═══════════════════════════════════════════════════════════════════════
 * "Segments" theme — procedural 16-segment display font.
 *
 * Ships with NO on-disk assets (like DotMatrix/WeatherLive): every glyph is
 * drawn at runtime from the standard 16-segment topology — a1/a2 top,
 * b/c right verticals, d1/d2 bottom, e/f left verticals, g1/g2 middle,
 * h/i/j upper diagonals+vertical, k/l/m lower diagonals+vertical — each
 * segment a hexagon that tapers to a SHARP POINT at both ends (not a flat
 * chamfer), matching a real 16-segment display's construction — verified
 * against reference diagrams and a real part's traced vector art (see
 * seg_build_poly() and SEG_JOINTS below for what that verification changed).
 * Designed and iterated in a browser prototype alongside
 * tools/segments_font_editor.html, used to hand-tune the alphabet's harder
 * letters.
 *
 * Corner points are inset from the glyph's bounding box by exactly half
 * the segment thickness in both axes (not a fixed fraction) — this is what
 * keeps the b/c (and e/f) verticals dead straight instead of zigzagging.
 * Every segment always paints — on-color if lit, off-color if not — the
 * same "always paint the whole grid" convention DotMatrix uses, so unlit
 * segments read as a faint sleeping outline rather than nothing. */

typedef struct { float x, y; } seg_pt_t;

/* Skeleton (centerline) point names, in the order seg_corner_points() fills
 * them. TC/BC = top/bottom-center, C = dead center. */
enum { SP_TL, SP_TR, SP_BL, SP_BR, SP_ML, SP_MR, SP_TC, SP_BC, SP_C, SP_COUNT };

/* The 16 segments — each a (point,point) pair by index into the array
 * above. Matches the reference diagram exactly: h=TL-C, i=TC-C, j=TR-C,
 * k=C-BL, l=C-BC, m=C-BR. This order also fixes which bit each segment
 * gets in seg_lit_mask()'s uint16_t. */
enum { SS_A1, SS_A2, SS_B, SS_C, SS_D1, SS_D2, SS_E, SS_F,
       SS_G1, SS_G2, SS_H, SS_I, SS_J, SS_K, SS_L, SS_M, SS_COUNT };
#define SB(name) (1u << SS_##name)

static const uint8_t SEG_LINK[SS_COUNT][2] = {
    { SP_TL, SP_TC }, { SP_TC, SP_TR }, { SP_TR, SP_MR }, { SP_MR, SP_BR },
    { SP_BL, SP_BC }, { SP_BC, SP_BR }, { SP_ML, SP_BL }, { SP_TL, SP_ML },
    { SP_ML, SP_C  }, { SP_C,  SP_MR }, { SP_TL, SP_C  }, { SP_TC, SP_C  },
    { SP_TR, SP_C  }, { SP_C,  SP_BL }, { SP_C,  SP_BC }, { SP_C,  SP_BR },
};

/* Non-ASCII sentinels for the '°C'/'°F' composite (ring + a dedicated
 * half-lit letter, independently designed from the plain 'C'/'F' letters —
 * squeezed under the ring, a full letter reads too busy) and the bare
 * ring by itself (used for the AQI/weather panels' plain degree mark
 * elsewhere, though Segments doesn't wire those panels up yet). Kept out
 * of the printable-ASCII range so they can never collide with a real
 * character, same idea as DotMatrix's DM_CP_* sentinels. */
#define SEG_CH_DEGREE    0x2100
#define SEG_CH_DEGREE_C  0x2101
#define SEG_CH_DEGREE_F  0x2102
/* Daily Hi/Lo arrow (render_weather_hilo()'s tube-0 glyph): reuses two of
 * the 16 segments' own diagonals rather than a bespoke shape — K+M (the
 * two lower diagonals, meeting at center and spreading down to the bottom
 * corners) forms a "^" caret for HI, H+J (the two upper diagonals, meeting
 * at center from the top corners) forms a "v" chevron for LO. Keeps the
 * arrow built from the same segment vocabulary as every digit/letter this
 * theme draws, instead of a smooth procedural triangle. */
#define SEG_CH_ARROW_UP    0x2103
#define SEG_CH_ARROW_DOWN  0x2104

/* Compact px sizing tuned in the browser prototype at this exact tube
 * geometry (LCD_WIDTH=80, LCD_HEIGHT=160) — thickness/gap as a fraction of
 * segment thickness (~14% gap, ~50% taper) are structural to the "pointed"
 * look and live in seg_build_poly(), not here. */
#define SEG_PAD_X   10
#define SEG_PAD_TOP 6
#define SEG_BOX_W   (LCD_WIDTH  - 2 * SEG_PAD_X)
#define SEG_BOX_H   (LCD_HEIGHT - 2 * SEG_PAD_TOP)
#define SEG_THICK   9.0f
#define SEG_GAP     1.25f
/* The gap at a segment's C (dead-center) end is much tighter than
 * SEG_GAP — real 16-segment modules converge almost to a single point at
 * the busy 8-way center, but keep a wider, cleaner notch at the simple
 * 2-way elbow corners (TL/TR/BL/BR), which is what SEG_GAP still controls.
 * Confirmed against an actual 16-segment part's traced vector art: the 8
 * segments meeting at center sit within ~3% of digit width of each other,
 * vs. ~13% at a corner. */
#define SEG_GAP_CENTER 0.15f

static void seg_corner_points(seg_pt_t p[SP_COUNT], float w, float h, float thick)
{
    float ht = thick * 0.5f;
    p[SP_TL] = (seg_pt_t){ ht,     ht     };
    p[SP_TR] = (seg_pt_t){ w - ht, ht     };
    p[SP_BL] = (seg_pt_t){ ht,     h - ht };
    p[SP_BR] = (seg_pt_t){ w - ht, h - ht };
    p[SP_ML] = (seg_pt_t){ ht,     h * 0.5f };
    p[SP_MR] = (seg_pt_t){ w - ht, h * 0.5f };
    p[SP_TC] = (seg_pt_t){ w * 0.5f, ht     };
    p[SP_BC] = (seg_pt_t){ w * 0.5f, h - ht };
    p[SP_C]  = (seg_pt_t){ w * 0.5f, h * 0.5f };
}

/* Builds one segment's hexagon (p0->p1 at `thick` wide, tapering to a sharp
 * point `gap0`/`gap1` short of p0/p1 respectively, then a further half-
 * thickness taper before reaching the parallel-sided shaft) into out[6].
 * Returns false for a degenerate (zero-length) segment — nothing to draw.
 * The two gaps are independent (not just one `gap`) because a segment's
 * two ends often want different values — see SEG_GAP_CENTER's comment.
 *
 * At this tube's narrow ~60:148 aspect ratio, this taper alone isn't enough
 * at every joint: the angle between a side vertical and the diagonal
 * sharing its corner (e.g. F and H at TL) is only ~20°, as is the angle
 * between adjacent diagonal pairs converging on C (e.g. H and I) — two
 * segments that close together already overlap along a stretch of their
 * length before either one's taper finishes, seen as one bleeding into the
 * other instead of crossing at a point. seg_clip_sharp_joints() (called
 * after every segment's hexagon is built) fixes that separately, by
 * trimming each pair against the angle bisector between them, so this
 * function itself stays a plain symmetric-taper hexagon. */
static bool seg_build_poly(seg_pt_t p0, seg_pt_t p1, float thick, float gap0, float gap1, seg_pt_t out[6])
{
    float dx = p1.x - p0.x, dy = p1.y - p0.y;
    float len = sqrtf(dx * dx + dy * dy);
    if (len < 0.01f) return false;
    float ux = dx / len, uy = dy / len, nx = -uy, ny = ux;
    float tip = thick * 0.5f;
    float g0 = fminf(gap0, len * 0.45f), g1 = fminf(gap1, len * 0.45f);
    seg_pt_t a0 = { p0.x + ux * g0, p0.y + uy * g0 };
    seg_pt_t a1 = { p1.x - ux * g1, p1.y - uy * g1 };
    float segLen = fmaxf(0.0f, len - g0 - g1);
    float t = fminf(tip, segLen * 0.5f);
    seg_pt_t s0 = { a0.x + ux * t, a0.y + uy * t };
    seg_pt_t s1 = { a1.x - ux * t, a1.y - uy * t };
    float half = thick * 0.5f;
    out[0] = a0;
    out[1] = (seg_pt_t){ s0.x + nx * half, s0.y + ny * half };
    out[2] = (seg_pt_t){ s1.x + nx * half, s1.y + ny * half };
    out[3] = a1;
    out[4] = (seg_pt_t){ s1.x - nx * half, s1.y - ny * half };
    out[5] = (seg_pt_t){ s0.x - nx * half, s0.y - ny * half };
    return true;
}

/* Clips a convex polygon (`*n` points in `poly`, capacity 8) by the
 * half-plane {p : dot(p-P, N) >= 0}, keeping the side N points into.
 * Standard single-edge Sutherland-Hodgman; a hexagon can gain at most one
 * vertex per clip, and every polygon here is clipped at most twice (see
 * seg_clip_sharp_joints()), so 8 is always enough room. */
static void seg_clip_halfplane(seg_pt_t *poly, int *n, seg_pt_t P, seg_pt_t N)
{
    seg_pt_t out[8];
    int m = 0;
    for (int i = 0; i < *n; i++) {
        seg_pt_t curr = poly[i];
        seg_pt_t prev = poly[(i + *n - 1) % *n];
        float dCurr = (curr.x - P.x) * N.x + (curr.y - P.y) * N.y;
        float dPrev = (prev.x - P.x) * N.x + (prev.y - P.y) * N.y;
        bool currIn = dCurr >= 0.0f, prevIn = dPrev >= 0.0f;
        if (currIn != prevIn && m < 8) {
            float t = dPrev / (dPrev - dCurr);
            out[m++] = (seg_pt_t){ prev.x + t * (curr.x - prev.x), prev.y + t * (curr.y - prev.y) };
        }
        if (currIn && m < 8) out[m++] = curr;
    }
    *n = m;
    for (int i = 0; i < m; i++) poly[i] = out[i];
}

static seg_pt_t seg_dir(seg_pt_t from, seg_pt_t to)
{
    float dx = to.x - from.x, dy = to.y - from.y;
    float len = sqrtf(dx * dx + dy * dy);
    if (len < 0.0001f) return (seg_pt_t){ 0.0f, 0.0f };
    return (seg_pt_t){ dx / len, dy / len };
}

/* Given two unit directions out of a shared vertex, returns the pair of
 * opposing unit normals for the angle bisector between them: `*nA` points
 * into dirA's half, `*nB` (= -*nA) into dirB's half. Both zero on the
 * degenerate case (dirA opposite dirB) — never hit by SEG_JOINTS below. */
static void seg_bisector_normals(seg_pt_t dirA, seg_pt_t dirB, seg_pt_t *nA, seg_pt_t *nB)
{
    float bx = dirA.x + dirB.x, by = dirA.y + dirB.y;
    float blen = sqrtf(bx * bx + by * by);
    if (blen < 0.0001f) { *nA = (seg_pt_t){ 0, 0 }; *nB = (seg_pt_t){ 0, 0 }; return; }
    bx /= blen; by /= blen;
    seg_pt_t n = { -by, bx };
    if (n.x * dirA.x + n.y * dirA.y < 0.0f) { n.x = -n.x; n.y = -n.y; }
    *nA = n;
    *nB = (seg_pt_t){ -n.x, -n.y };
}

/* The 8 segment pairs that meet at a ~20° angle at this tube's narrow
 * aspect ratio — the four elbow corners (a side vertical vs. the diagonal
 * sharing it, e.g. F vs. H at TL) and the four analogous pairs of adjacent
 * diagonals converging on C (e.g. H vs. I) — identified by shared vertex
 * and each segment's OTHER endpoint (needed to get its direction out of
 * that vertex), plus whether segA also gets clipped. At an elbow, segA is
 * the straight side vertical (F/B/E/C) — it keeps its plain hexagon
 * untouched, full thickness right up to the corner; only the diagonal
 * (segB) gets mitered back to clear it. At C, both segA and segB are
 * diagonals with equal claim, so both get clipped. Every other joint in the
 * font (A1/A2 at TC, F/E at ML, the wide ~70°+ gaps elsewhere on C, …) is
 * comfortably clear at the plain thick*0.5 taper and needs no clipping. */
static const struct { uint8_t vertex, segA, otherA, segB, otherB; bool clip_a; } SEG_JOINTS[] = {
    { SP_TL, SS_F, SP_ML, SS_H, SP_C,  false },
    { SP_TR, SS_B, SP_MR, SS_J, SP_C,  false },
    { SP_BL, SS_E, SP_ML, SS_K, SP_C,  false },
    { SP_BR, SS_C, SP_MR, SS_M, SP_C,  false },
    { SP_C,  SS_H, SP_TL, SS_I, SP_TC, true  },
    { SP_C,  SS_I, SP_TC, SS_J, SP_TR, true  },
    { SP_C,  SS_K, SP_BL, SS_L, SP_BC, true  },
    { SP_C,  SS_L, SP_BC, SS_M, SP_BR, true  },
};

/* Trims each SEG_JOINTS pair against the bisector of the angle between
 * them, so neither hexagon crosses into the other's territory — the two
 * segments end in a flat, mitered facet at that end instead of overlapping
 * (see seg_build_poly()'s comment for why the taper alone can't do this;
 * see SEG_JOINTS' comment for why an elbow only mitres its diagonal side).
 * `polys`/`cnt` are indexed by SS_* segment index, already filled in with
 * each segment's un-clipped hexagon; `P` is seg_corner_points()'s output
 * (already offset to this glyph's tube position). */
static void seg_clip_sharp_joints(seg_pt_t polys[SS_COUNT][8], int cnt[SS_COUNT], const seg_pt_t P[SP_COUNT])
{
    for (size_t i = 0; i < sizeof(SEG_JOINTS) / sizeof(SEG_JOINTS[0]); i++) {
        seg_pt_t V = P[SEG_JOINTS[i].vertex];
        seg_pt_t dirA = seg_dir(V, P[SEG_JOINTS[i].otherA]);
        seg_pt_t dirB = seg_dir(V, P[SEG_JOINTS[i].otherB]);
        seg_pt_t nA, nB;
        seg_bisector_normals(dirA, dirB, &nA, &nB);
        if (nA.x == 0.0f && nA.y == 0.0f) continue;
        int segB = SEG_JOINTS[i].segB;
        if (SEG_JOINTS[i].clip_a) {
            int segA = SEG_JOINTS[i].segA;
            if (cnt[segA] >= 3) seg_clip_halfplane(polys[segA], &cnt[segA], V, nA);
        }
        if (cnt[segB] >= 3) seg_clip_halfplane(polys[segB], &cnt[segB], V, nB);
    }
}

/* Fills a small (6- to 8-point, after seg_clip_sharp_joints()) polygon with
 * a flat color via horizontal scanline spans — a real segment's edges read
 * crisp against its off-color neighbor, not anti-aliased, so a hard-edge
 * fill (no supersampling) is the correct look here, not a shortcut. */
static void seg_fill_poly(uint8_t *fb, const seg_pt_t *pts, int n, int r, int g, int b)
{
    if (n < 3) return;
    float miny = pts[0].y, maxy = pts[0].y;
    for (int i = 1; i < n; i++) {
        if (pts[i].y < miny) miny = pts[i].y;
        if (pts[i].y > maxy) maxy = pts[i].y;
    }
    int y0 = (int)floorf(miny), y1 = (int)ceilf(maxy);
    if (y0 < 0) y0 = 0;
    if (y1 > LCD_HEIGHT - 1) y1 = LCD_HEIGHT - 1;
    uint16_t col = wl_rgb565(r, g, b);
    uint8_t hi = (uint8_t)(col >> 8), lo = (uint8_t)(col & 0xFF);
    for (int y = y0; y <= y1; y++) {
        float fy = (float)y + 0.5f;
        float xs[8]; int nx = 0;
        for (int i = 0; i < n; i++) {
            seg_pt_t A = pts[i], B = pts[(i + 1) % n];
            if ((A.y <= fy && B.y > fy) || (B.y <= fy && A.y > fy)) {
                float t = (fy - A.y) / (B.y - A.y);
                if (nx < 8) xs[nx++] = A.x + t * (B.x - A.x);
            }
        }
        for (int i = 1; i < nx; i++) {   /* insertion sort — nx is tiny */
            float k = xs[i]; int j = i - 1;
            while (j >= 0 && xs[j] > k) { xs[j + 1] = xs[j]; j--; }
            xs[j + 1] = k;
        }
        for (int i = 0; i + 1 < nx; i += 2) {
            int xa = (int)ceilf(xs[i] - 0.5f), xb = (int)floorf(xs[i + 1] - 0.5f);
            if (xa < 0) xa = 0;
            if (xb > LCD_WIDTH - 1) xb = LCD_WIDTH - 1;
            for (int x = xa; x <= xb; x++) {
                uint8_t *px = fb + ((size_t)y * LCD_WIDTH + x) * 2;
                px[0] = hi; px[1] = lo;
            }
        }
    }
}
static void seg_fill_dot(uint8_t *fb, float cx, float cy, float r, int R, int G, int B)
{
    uint16_t col = wl_rgb565(R, G, B);
    uint8_t hi = (uint8_t)(col >> 8), lo = (uint8_t)(col & 0xFF);
    int x0 = (int)(cx - r), x1 = (int)(cx + r), y0 = (int)(cy - r), y1 = (int)(cy + r);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > LCD_WIDTH - 1) x1 = LCD_WIDTH - 1;
    if (y1 > LCD_HEIGHT - 1) y1 = LCD_HEIGHT - 1;
    float r2 = r * r;
    for (int y = y0; y <= y1; y++)
        for (int x = x0; x <= x1; x++) {
            float dx = x + 0.5f - cx, dy = y + 0.5f - cy;
            if (dx * dx + dy * dy <= r2) {
                uint8_t *px = fb + ((size_t)y * LCD_WIDTH + x) * 2;
                px[0] = hi; px[1] = lo;
            }
        }
}
static void seg_stroke_ring(uint8_t *fb, float cx, float cy, float r, float thick, int R, int G, int B)
{
    uint16_t col = wl_rgb565(R, G, B);
    uint8_t hi = (uint8_t)(col >> 8), lo = (uint8_t)(col & 0xFF);
    float ro = r + thick * 0.5f, ri = r - thick * 0.5f;
    int x0 = (int)(cx - ro), x1 = (int)(cx + ro), y0 = (int)(cy - ro), y1 = (int)(cy + ro);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > LCD_WIDTH - 1) x1 = LCD_WIDTH - 1;
    if (y1 > LCD_HEIGHT - 1) y1 = LCD_HEIGHT - 1;
    float ro2 = ro * ro, ri2 = ri * ri;
    for (int y = y0; y <= y1; y++)
        for (int x = x0; x <= x1; x++) {
            float dx = x + 0.5f - cx, dy = y + 0.5f - cy, d2 = dx * dx + dy * dy;
            if (d2 <= ro2 && d2 >= ri2) {
                uint8_t *px = fb + ((size_t)y * LCD_WIDTH + x) * 2;
                px[0] = hi; px[1] = lo;
            }
        }
}

/* Which of the 16 segments light up for `ch` (an ASCII char, folded to
 * uppercase, or one of the SEG_CH_* sentinels above). Digits are a clean
 * 7-seg subset; letters use the diagonals/verticals too — hand-designed
 * for this font (not a canonical reference), refined with
 * tools/segments_font_editor.html. Returns 0 (nothing lit) for space,
 * colon, dot, and the bare degree ring — those are drawn as non-segment
 * decorations by seg_draw_glyph() instead. */
static uint16_t seg_lit_mask(int ch)
{
    if (ch >= 'a' && ch <= 'z') ch = ch - 'a' + 'A';
    switch (ch) {
    case '0': return SB(A1)|SB(A2)|SB(B)|SB(C)|SB(D1)|SB(D2)|SB(E)|SB(F)|SB(J)|SB(K);
    case '1': return SB(B)|SB(C);
    case '2': return SB(A1)|SB(A2)|SB(B)|SB(D1)|SB(D2)|SB(E)|SB(G1)|SB(G2);
    case '3': return SB(A1)|SB(A2)|SB(B)|SB(C)|SB(D1)|SB(D2)|SB(G1)|SB(G2);
    case '4': return SB(B)|SB(C)|SB(F)|SB(G1)|SB(G2);
    case '5': return SB(A1)|SB(A2)|SB(C)|SB(D1)|SB(D2)|SB(F)|SB(G1)|SB(G2);
    case '6': return SB(A1)|SB(A2)|SB(C)|SB(D1)|SB(D2)|SB(E)|SB(F)|SB(G1)|SB(G2);
    case '7': return SB(A1)|SB(A2)|SB(B)|SB(C);
    case '8': return SB(A1)|SB(A2)|SB(B)|SB(C)|SB(D1)|SB(D2)|SB(E)|SB(F)|SB(G1)|SB(G2);
    case '9': return SB(A1)|SB(A2)|SB(B)|SB(C)|SB(D1)|SB(D2)|SB(F)|SB(G1)|SB(G2);
    case '-': return SB(G1)|SB(G2);
    case '%': return SB(J)|SB(K);
    case SEG_CH_DEGREE_C: return SB(A1)|SB(D1)|SB(E)|SB(F);
    case SEG_CH_DEGREE_F: return SB(A1)|SB(E)|SB(F)|SB(G1);
    case SEG_CH_ARROW_UP:   return SB(K)|SB(M);
    case SEG_CH_ARROW_DOWN: return SB(H)|SB(J);
    case 'A': return SB(A1)|SB(A2)|SB(B)|SB(C)|SB(E)|SB(F)|SB(G1)|SB(G2);
    case 'B': return SB(A1)|SB(A2)|SB(B)|SB(C)|SB(D1)|SB(D2)|SB(G2)|SB(I)|SB(L);
    case 'C': return SB(A1)|SB(A2)|SB(D1)|SB(D2)|SB(E)|SB(F);
    case 'D': return SB(A1)|SB(A2)|SB(B)|SB(C)|SB(D1)|SB(D2)|SB(I)|SB(L);
    case 'E': return SB(A1)|SB(A2)|SB(D1)|SB(D2)|SB(E)|SB(F)|SB(G1);
    case 'F': return SB(A1)|SB(A2)|SB(E)|SB(F)|SB(G1);
    case 'G': return SB(A1)|SB(A2)|SB(C)|SB(D1)|SB(D2)|SB(E)|SB(F)|SB(G2);
    case 'H': return SB(B)|SB(C)|SB(E)|SB(F)|SB(G1)|SB(G2);
    case 'I': return SB(A1)|SB(A2)|SB(D1)|SB(D2)|SB(I)|SB(L);
    case 'J': return SB(B)|SB(C)|SB(D1)|SB(D2)|SB(E);
    case 'K': return SB(E)|SB(F)|SB(G1)|SB(J)|SB(M);
    case 'L': return SB(D1)|SB(D2)|SB(E)|SB(F);
    case 'M': return SB(B)|SB(C)|SB(E)|SB(F)|SB(H)|SB(J);
    case 'N': return SB(B)|SB(C)|SB(E)|SB(F)|SB(H)|SB(M);
    case 'O': return SB(A1)|SB(A2)|SB(B)|SB(C)|SB(D1)|SB(D2)|SB(E)|SB(F);
    case 'P': return SB(A1)|SB(A2)|SB(B)|SB(E)|SB(F)|SB(G1)|SB(G2);
    case 'Q': return SB(A1)|SB(A2)|SB(B)|SB(C)|SB(D1)|SB(D2)|SB(E)|SB(F)|SB(M);
    case 'R': return SB(A1)|SB(A2)|SB(B)|SB(E)|SB(F)|SB(G1)|SB(G2)|SB(M);
    case 'S': return SB(A1)|SB(A2)|SB(C)|SB(D1)|SB(D2)|SB(F)|SB(G1)|SB(G2);
    case 'T': return SB(A1)|SB(A2)|SB(I)|SB(L);
    case 'U': return SB(B)|SB(C)|SB(D1)|SB(D2)|SB(E)|SB(F);
    case 'V': return SB(H)|SB(J)|SB(L);
    case 'W': return SB(B)|SB(C)|SB(E)|SB(F)|SB(K)|SB(M);
    case 'X': return SB(H)|SB(J)|SB(K)|SB(M);
    case 'Y': return SB(H)|SB(J)|SB(L);
    case 'Z': return SB(A1)|SB(A2)|SB(D1)|SB(D2)|SB(H)|SB(M);
    default:  return 0;   /* space, colon, dot, degree ring */
    }
}

/* Draws one 16-segment glyph into fb at (x0,y0)-(x0+w,y0+h). Every segment
 * is always painted — on-color if lit, off-color if not (see the file
 * banner comment above). `thick`/`gap` are in px; SEG_THICK/SEG_GAP are the
 * validated full-tube defaults. */
static void seg_draw_glyph(uint8_t *fb, int ch, int x0, int y0, int w, int h,
                           float thick, float gap,
                           int on_r, int on_g, int on_b, int off_r, int off_g, int off_b)
{
    float cx = x0 + w * 0.5f;
    if (ch == SEG_CH_DEGREE) {   /* the ring itself carries no segments */
        seg_stroke_ring(fb, cx, y0 + h * 0.17f, w * 0.15f, thick * 0.42f, on_r, on_g, on_b);
        return;
    }
    seg_pt_t P[SP_COUNT];
    seg_corner_points(P, (float)w, (float)h, thick);
    for (int i = 0; i < SP_COUNT; i++) { P[i].x += x0; P[i].y += y0; }
    uint16_t lit = seg_lit_mask(ch);

    /* Build every segment's plain hexagon first, then trim the sharp-angle
     * pairs against each other (seg_clip_sharp_joints()) — clipping needs
     * both hexagons in a pair on hand at once, so it can't happen inline in
     * a single build-and-fill pass. Plain stack locals, not static: ~1.1KB
     * is well inside what this task's stack already tolerates elsewhere
     * (e.g. display_fill_snow()'s 1280B line buffer) — no reason to spend
     * permanent DRAM on a buffer only needed while drawing one glyph. */
    seg_pt_t polys[SS_COUNT][8];
    int poly_n[SS_COUNT];
    for (int s = 0; s < SS_COUNT; s++) {
        seg_pt_t hex[6];
        uint8_t p0 = SEG_LINK[s][0], p1 = SEG_LINK[s][1];
        float gap0 = (p0 == SP_C) ? SEG_GAP_CENTER : gap;
        float gap1 = (p1 == SP_C) ? SEG_GAP_CENTER : gap;
        if (seg_build_poly(P[p0], P[p1], thick, gap0, gap1, hex)) {
            for (int i = 0; i < 6; i++) polys[s][i] = hex[i];
            poly_n[s] = 6;
        } else {
            poly_n[s] = 0;
        }
    }
    seg_clip_sharp_joints(polys, poly_n, P);
    for (int s = 0; s < SS_COUNT; s++) {
        if (poly_n[s] < 3) continue;
        bool on = (lit & (1u << s)) != 0;
        seg_fill_poly(fb, polys[s], poly_n[s], on ? on_r : off_r, on ? on_g : off_g, on ? on_b : off_b);
    }
    if (ch == ':') {
        seg_fill_dot(fb, cx, y0 + h * 0.275f, thick * 0.55f, on_r, on_g, on_b);
        seg_fill_dot(fb, cx, y0 + h * 0.725f, thick * 0.55f, on_r, on_g, on_b);
    } else if (ch == '.') {
        seg_fill_dot(fb, cx, y0 + h * 0.96f, thick * 0.55f, on_r, on_g, on_b);
    } else if (ch == '%') {
        seg_fill_dot(fb, x0 + w * 0.22f, y0 + h * 0.21f, thick * 0.5f, on_r, on_g, on_b);
        seg_fill_dot(fb, x0 + w * 0.78f, y0 + h * 0.79f, thick * 0.5f, on_r, on_g, on_b);
    }
}

/* ═══════════════════════════════════════════════════════════════════════
 * "Segments" weather icons — simple outline-only pictograms (LCD-weather-
 * station style), one per render_weather() condition name. User-supplied
 * SVG art (viewBox 0 0 60 48, stroke-only, M/L/H/V/A/Z — no curves),
 * flattened offline into polylines with a browser's own
 * SVGGeometryElement.getPointAtLength() (straight runs kept as their 2
 * endpoints, curves/arcs sampled every ~4.5 units) rather than hand-
 * transcribed or reimplementing an SVG arc renderer here. Mirrors
 * WEATHER_SVG in index.html and the browser prototype exactly — same
 * source path data, same flattened points. Single-color line art (no
 * on/off "ghost" pair like the segment font — these aren't segments). */
typedef struct { uint8_t x, y; } wx_pt_t;

/* Draws a `thick`-px-wide line with rounded caps from (x0,y0) to (x1,y1):
 * a filled rectangle for the straight run plus a filled circle at each
 * end, reusing seg_fill_poly()/seg_fill_dot() exactly like every other
 * filled shape in this file — just applied to an arbitrary line instead
 * of a segment hexagon. */
static void wx_stroke_line(uint8_t *fb, float x0, float y0, float x1, float y1,
                           float thick, int r, int g, int b)
{
    float dx = x1 - x0, dy = y1 - y0, len = sqrtf(dx * dx + dy * dy);
    float half = thick * 0.5f;
    if (len < 0.01f) { seg_fill_dot(fb, x0, y0, half, r, g, b); return; }
    float ux = dx / len, uy = dy / len, nx = -uy, ny = ux;
    seg_pt_t quad[4] = {
        { x0 + nx * half, y0 + ny * half }, { x1 + nx * half, y1 + ny * half },
        { x1 - nx * half, y1 - ny * half }, { x0 - nx * half, y0 - ny * half },
    };
    seg_fill_poly(fb, quad, 4, r, g, b);
    seg_fill_dot(fb, x0, y0, half, r, g, b);
    seg_fill_dot(fb, x1, y1, half, r, g, b);
}

/* Point streams below: subpaths separated by a {255,255} sentinel (never a
 * valid coordinate — the source viewBox tops out at 60), terminated by the
 * array's own end (no trailing sentinel needed, the caller has sizeof). */
static const wx_pt_t WX_SUN[] = { {30,14}, {26,15}, {22,18}, {20,22}, {20,26}, {22,30}, {26,33}, {30,34}, {34,33}, {38,30}, {40,26}, {40,22}, {38,18}, {34,15}, {30,14}, {255,255}, {30,4}, {30,10}, {255,255}, {30,38}, {30,44}, {255,255}, {10,24}, {16,24}, {255,255}, {44,24}, {50,24}, {255,255}, {16,10}, {20,14}, {255,255}, {40,34}, {44,38}, {255,255}, {20,34}, {16,38}, {255,255}, {40,14}, {44,10}, {255,255} };
static const wx_pt_t WX_FEWCLOUDS[] = { {20,38}, {16,36}, {14,33}, {15,28}, {19,26}, {21,23}, {23,19}, {27,17}, {31,16}, {35,17}, {38,21}, {40,25}, {43,27}, {46,30}, {45,35}, {42,38}, {38,38}, {33,38}, {29,38}, {24,38}, {20,38}, {255,255}, {31,14}, {27,13}, {22,14}, {19,17}, {17,21}, {17,25}, {255,255}, {23,3}, {23,0}, {255,255}, {15,7}, {12,4}, {255,255}, {10,15}, {13,15}, {255,255}, {31,7}, {34,4}, {255,255} };
static const wx_pt_t WX_OVERCASTCLOUDS[] = { {18,36}, {14,34}, {12,31}, {13,26}, {17,24}, {19,21}, {21,17}, {25,15}, {29,14}, {33,15}, {36,19}, {38,23}, {41,25}, {44,28}, {43,33}, {40,36}, {36,36}, {31,36}, {27,36}, {22,36}, {18,36}, {255,255}, {34,16}, {37,13}, {42,13}, {46,15}, {49,18}, {52,20}, {54,24}, {52,28}, {48,30}, {44,30}, {255,255} };
static const wx_pt_t WX_FOG[] = { {20,30}, {16,29}, {14,25}, {15,21}, {18,18}, {20,15}, {22,12}, {26,9}, {30,8}, {34,9}, {38,12}, {40,15}, {42,18}, {45,21}, {46,25}, {44,29}, {40,30}, {255,255}, {16,34}, {44,34}, {255,255}, {20,40}, {40,40}, {255,255} };
static const wx_pt_t WX_RAIN[] = { {20,32}, {16,30}, {14,27}, {15,22}, {19,20}, {21,17}, {23,13}, {27,11}, {31,10}, {35,11}, {38,15}, {40,19}, {43,21}, {46,24}, {45,29}, {42,32}, {38,32}, {33,32}, {29,32}, {24,32}, {20,32}, {255,255}, {22,36}, {18,44}, {255,255}, {30,36}, {26,44}, {255,255}, {38,36}, {34,44}, {255,255} };
/* Row 2 (middle streak) sits 10px right of paintWeatherIcon()'s own
 * coordinates — a deliberate balance tweak against rows 1/3, not a
 * transcription slip. Don't "fix" it back to match the source exactly. */
static const wx_pt_t WX_SQUALLS[] = { {12,12}, {14,12}, {255,255}, {18,12}, {22,12}, {27,12}, {31,12}, {35,12}, {39,10}, {40,6}, {36,4}, {32,4}, {255,255}, {18,24}, {20,24}, {255,255}, {24,24}, {29,24}, {34,24}, {39,24}, {45,24}, {50,24}, {53,22}, {54,18}, {50,16}, {44,16}, {255,255}, {12,36}, {14,36}, {255,255}, {18,36}, {22,36}, {27,36}, {31,36}, {35,36}, {39,36}, {42,39}, {40,43}, {36,44}, {32,44}, {255,255} };
/* The wind glyph (wind page full-tube, tube 5/6 wind panel): three streaks, the top and middle curling up, the bottom curling down.
 * Own 120x96 design space (twice the other icons'), drawn at WX_SCALE / 2, so the curls have enough points to stay round. */
static const wx_pt_t WX_WIND[] = {
    {18,34}, {66,34}, {69,33}, {71,32}, {73,31}, {75,29}, {76,27}, {76,25}, {76,23}, {76,20}, {75,18}, {74,16}, {72,15}, {70,14}, {67,13}, {65,13}, {63,14}, {60,15}, {59,17}, {57,19}, {255,255},
    {8,48}, {102,48}, {104,48}, {106,47}, {108,45}, {110,44}, {111,42}, {112,40}, {112,37}, {111,35}, {111,33}, {109,31}, {107,30}, {105,29}, {103,28}, {101,28}, {99,28}, {97,29}, {95,31}, {93,33}, {92,35}, {255,255},
    {31,63}, {74,63}, {77,63}, {79,64}, {81,65}, {82,67}, {83,69}, {84,71}, {84,73}, {84,75}, {83,77}, {82,79}, {80,81}, {78,82}, {76,83}, {74,83}, {72,82}, {70,82}, {68,80}, {66,79}, {65,77}, {255,255} };
static const wx_pt_t WX_THUNDERSTORM[] = { {20,32}, {16,30}, {14,27}, {15,22}, {19,20}, {21,17}, {23,13}, {27,11}, {31,10}, {35,11}, {38,15}, {40,19}, {43,21}, {46,24}, {45,29}, {42,32}, {38,32}, {33,32}, {29,32}, {24,32}, {20,32}, {255,255}, {30,32}, {27,35}, {25,39}, {27,40}, {29,41}, {27,45}, {27,47}, {30,44}, {33,41}, {36,38}, {32,38}, {31,36}, {34,32}, {30,32}, {255,255} };
static const wx_pt_t WX_SNOW[] = { {20,32}, {16,30}, {14,27}, {15,22}, {19,20}, {21,17}, {23,13}, {27,11}, {31,10}, {35,11}, {38,15}, {40,19}, {43,21}, {46,24}, {45,29}, {42,32}, {38,32}, {33,32}, {29,32}, {24,32}, {20,32}, {255,255}, {18,34}, {18,40}, {255,255}, {15,37}, {21,37}, {255,255}, {16,35}, {20,39}, {255,255}, {16,39}, {20,35}, {255,255}, {29,38}, {29,44}, {255,255}, {26,41}, {32,41}, {255,255}, {27,39}, {31,43}, {255,255}, {27,43}, {31,39}, {255,255}, {39,34}, {39,38}, {255,255}, {37,36}, {41,36}, {255,255}, {38,35}, {40,37}, {255,255}, {38,37}, {40,35}, {255,255} };
static const wx_pt_t WX_TORNADO[] = { {18,12}, {22,12}, {27,12}, {31,12}, {35,12}, {40,12}, {41,14}, {40,18}, {36,18}, {31,18}, {27,18}, {23,18}, {21,19}, {23,23}, {27,24}, {32,24}, {36,24}, {37,26}, {36,30}, {31,30}, {27,30}, {27,33}, {29,36}, {34,36}, {33,40}, {30,42}, {255,255} };
static const wx_pt_t WX_SAND[] = { {10,24}, {50,24}, {255,255}, {14,16}, {46,16}, {255,255}, {14,32}, {38,32}, {255,255}, {18,40}, {20,40}, {255,255}, {26,40}, {28,40}, {255,255}, {34,40}, {36,40}, {255,255}, {42,32}, {44,32}, {255,255}, {22,28}, {24,28}, {255,255}, {34,20}, {36,20}, {255,255} };
static const wx_pt_t WX_VOLCANICASH[] = { {14,44}, {16,40}, {18,37}, {21,33}, {23,29}, {25,25}, {29,24}, {33,24}, {36,27}, {38,31}, {40,34}, {42,38}, {45,42}, {44,44}, {40,44}, {36,44}, {31,44}, {27,44}, {23,44}, {18,44}, {14,44}, {255,255}, {26,24}, {24,20}, {22,16}, {20,12}, {24,14}, {26,15}, {28,10}, {29,6}, {31,6}, {32,10}, {34,15}, {36,14}, {40,12}, {38,16}, {36,20}, {34,24}, {255,255}, {14,12}, {16,14}, {255,255}, {44,12}, {42,14}, {255,255}, {22,4}, {24,6}, {255,255}, {36,4}, {34,6}, {255,255} };

/* Scales the icon's native 60x48 design space to fill the tube's width
 * edge-to-edge (this is already the max size that avoids clipping the
 * widest icons' outer points, e.g. sun's ray tips) and centers it
 * vertically — mirrors paintWeatherIcon() in index.html/the prototype
 * exactly, including the resulting stroke weight (source stroke-width 2,
 * scaled the same as the geometry). */
#define WX_SCALE   (LCD_WIDTH / 60.0f)
#define WX_Y0      ((LCD_HEIGHT - 48.0f * WX_SCALE) / 2.0f)
#define WX_THICK   2.88f   /* max(1.5, SEG_THICK*0.24) * WX_SCALE */

/* Draws one icon's point table at (0,y0), scaled by `scale`, at the given
 * stroke thickness — the shared primitive behind wx_draw_icon_ex() below
 * (every 60x48 weather icon, scale WX_SCALE) and the wind glyph (WX_WIND,
 * 120x96, scale WX_SCALE / 2): render_weather_wind()'s full-tube glyph and
 * wl_wind_panel()'s compact icon-above-value layout use the same table,
 * just placed differently, so the shape itself never drifts. */
static void wx_draw_icon_scaled(uint8_t *fb, const wx_pt_t *pts, size_t n,
                                 float y0, float scale, float thick, int r, int g, int b)
{
    bool have_prev = false;
    float px = 0, py = 0;
    for (size_t i = 0; i < n; i++) {
        if (pts[i].x == 255 && pts[i].y == 255) { have_prev = false; continue; }
        float x = pts[i].x * scale, y = y0 + pts[i].y * scale;
        if (have_prev) wx_stroke_line(fb, px, py, x, y, thick, r, g, b);
        px = x; py = y; have_prev = true;
    }
}

static void wx_draw_icon_ex(uint8_t *fb, const wx_pt_t *pts, size_t n,
                             float y0, float thick, int r, int g, int b)
{
    wx_draw_icon_scaled(fb, pts, n, y0, WX_SCALE, thick, r, g, b);
}

/* Draws one weather icon's point table at (0,WX_Y0), scaled by WX_SCALE. */
static void wx_draw_icon(uint8_t *fb, const wx_pt_t *pts, size_t n, int r, int g, int b)
{
    wx_draw_icon_ex(fb, pts, n, WX_Y0, WX_THICK, r, g, b);
}

/* name -> point table, shared by seg_render_asset() below. Order matches
 * render_weather()'s DEMO[] / DM_CP_ICON_* list (display.c's own weather-
 * icon precedent), not that it matters for a linear strcmp scan. */
static const struct { const char *name; const wx_pt_t *pts; size_t n; } WX_TABLE[] = {
    { "sun",            WX_SUN,            sizeof(WX_SUN)            / sizeof(WX_SUN[0])            },
    { "fewClouds",       WX_FEWCLOUDS,      sizeof(WX_FEWCLOUDS)      / sizeof(WX_FEWCLOUDS[0])      },
    { "overcastClouds",  WX_OVERCASTCLOUDS, sizeof(WX_OVERCASTCLOUDS) / sizeof(WX_OVERCASTCLOUDS[0]) },
    { "fog",             WX_FOG,            sizeof(WX_FOG)            / sizeof(WX_FOG[0])            },
    { "rain",            WX_RAIN,           sizeof(WX_RAIN)           / sizeof(WX_RAIN[0])           },
    { "squalls",         WX_SQUALLS,        sizeof(WX_SQUALLS)        / sizeof(WX_SQUALLS[0])        },
    { "thunderstorm",    WX_THUNDERSTORM,   sizeof(WX_THUNDERSTORM)   / sizeof(WX_THUNDERSTORM[0])   },
    { "snow",            WX_SNOW,           sizeof(WX_SNOW)           / sizeof(WX_SNOW[0])           },
    { "tornado",         WX_TORNADO,        sizeof(WX_TORNADO)        / sizeof(WX_TORNADO[0])        },
    { "sand",            WX_SAND,           sizeof(WX_SAND)           / sizeof(WX_SAND[0])           },
    { "volcanicAsh",     WX_VOLCANICASH,    sizeof(WX_VOLCANICASH)    / sizeof(WX_VOLCANICASH[0])    },
};

/* Draws the weather icon matching `name` and returns true, or returns
 * false (drawing nothing) if `name` isn't one of WX_TABLE's 11 — the
 * caller falls back to the blank grid for those, same as it already does
 * for "blank" and platform logos. */
static bool wx_draw_by_name(uint8_t *fb, const char *name, int r, int g, int b)
{
    for (size_t i = 0; i < sizeof(WX_TABLE) / sizeof(WX_TABLE[0]); i++) {
        if (!strcmp(name, WX_TABLE[i].name)) {
            wx_draw_icon(fb, WX_TABLE[i].pts, WX_TABLE[i].n, r, g, b);
            return true;
        }
    }
    return false;
}

/* "Segments" theme's asset dispatcher — same filename-parsing and branch
 * structure as dm_render_asset() above (see that function's comments);
 * differs only in drawing 16-segment glyphs instead of dot-matrix ones,
 * and in a handful of names that map to a plain letter rather than a
 * dedicated combined glyph: "am"/"pm"/"k-sub"/"m-sub" just draw a single
 * 'A'/'P'/'K'/'M' — simpler, and reads fine at full-tube size, so there's
 * no need for DotMatrix's compressed two-line combined glyphs here. */
static void seg_render_asset(int tube, const char *path)
{
    char name[32];
    asset_basename(path, name, sizeof(name));

    uint8_t *fb = wl_fb();
    if (!fb) { display_fill(tube, 0x0000); return; }
    memset(fb, 0, (size_t)LCD_WIDTH * LCD_HEIGHT * 2);

    int on_r = s_seg_on_r, on_g = s_seg_on_g, on_b = s_seg_on_b;
    int off_r = s_seg_off_r, off_g = s_seg_off_g, off_b = s_seg_off_b;
    const int x0 = SEG_PAD_X, y0 = SEG_PAD_TOP, w = SEG_BOX_W, h = SEG_BOX_H;

    if (name[0] >= '0' && name[0] <= '9' && name[1] == '\0') {
        seg_draw_glyph(fb, name[0], x0, y0, w, h, SEG_THICK, SEG_GAP, on_r, on_g, on_b, off_r, off_g, off_b);
    } else if (!strcmp(name, "colon")) {
        seg_draw_glyph(fb, ':', x0, y0, w, h, SEG_THICK, SEG_GAP, on_r, on_g, on_b, off_r, off_g, off_b);
    } else if (!strcmp(name, "dot")) {
        seg_draw_glyph(fb, '.', x0, y0, w, h, SEG_THICK, SEG_GAP, on_r, on_g, on_b, off_r, off_g, off_b);
    } else if (!strcmp(name, "minus")) {
        seg_draw_glyph(fb, '-', x0, y0, w, h, SEG_THICK, SEG_GAP, on_r, on_g, on_b, off_r, off_g, off_b);
    } else if (!strcmp(name, "degreec") || !strcmp(name, "degreef")) {
        /* Ring in the top zone, the independent (not shared with plain C/F)
         * half-lit letter pattern in the bottom zone — exact px layout
         * validated in the browser prototype for this tube geometry. */
        seg_draw_glyph(fb, SEG_CH_DEGREE, 10, 6, 60, 60, SEG_THICK, SEG_GAP, on_r, on_g, on_b, off_r, off_g, off_b);
        seg_draw_glyph(fb, (name[6] == 'f') ? SEG_CH_DEGREE_F : SEG_CH_DEGREE_C,
                       10, 86, 60, 68, SEG_THICK, SEG_GAP, on_r, on_g, on_b, off_r, off_g, off_b);
    } else if (!strcmp(name, "humidity")) {
        /* Same precedent as DotMatrix: the "humidity" ASSET NAME is the "%"
         * unit symbol, not the droplet icon. */
        seg_draw_glyph(fb, '%', x0, y0, w, h, SEG_THICK, SEG_GAP, on_r, on_g, on_b, off_r, off_g, off_b);
    } else if (!strcmp(name, "am")) {
        seg_draw_glyph(fb, 'A', x0, y0, w, h, SEG_THICK, SEG_GAP, on_r, on_g, on_b, off_r, off_g, off_b);
    } else if (!strcmp(name, "pm")) {
        seg_draw_glyph(fb, 'P', x0, y0, w, h, SEG_THICK, SEG_GAP, on_r, on_g, on_b, off_r, off_g, off_b);
    } else if (!strcmp(name, "m-sub")) {
        seg_draw_glyph(fb, 'M', x0, y0, w, h, SEG_THICK, SEG_GAP, on_r, on_g, on_b, off_r, off_g, off_b);
    } else if (!strcmp(name, "k-sub")) {
        seg_draw_glyph(fb, 'K', x0, y0, w, h, SEG_THICK, SEG_GAP, on_r, on_g, on_b, off_r, off_g, off_b);
    } else if (!wx_draw_by_name(fb, name, on_r, on_g, on_b)) {
        /* "blank", platform logos — nothing left in WX_TABLE recognizes
         * these; leave the sleeping (all-off) grid, the Segments
         * equivalent of DotMatrix's/wl_render_asset's "leave black"
         * precedent for anything not representable. */
        seg_draw_glyph(fb, ' ', x0, y0, w, h, SEG_THICK, SEG_GAP, on_r, on_g, on_b, off_r, off_g, off_b);
    }

    display_show_digit(tube, fb, LCD_WIDTH, LCD_HEIGHT);
}

/* Forward declaration — defined later, next to its other callers. See that
 * definition for the parameter doc. */
static void wx_blit_glow_bloom(uint8_t *fb, const uint8_t *tile, int y0,
                                int src_row_lo, int src_row_hi,
                                int dy_lo, int dy_hi, int ny_lo,
                                int r, int g, int b);

/* Draw the asset-theme sun glyph (filled upper semicircle + horizon line +
 * three rays + a rise/set caret) into the panorama framebuffer, composited
 * over the live sky with a 1-px drop shadow.  Mirrors ht_draw_suntime()'s
 * iconography so WeatherLive's Sunrise panel matches the JPEG asset themes.
 * `top` is the fb row of the icon block (56 rows). Icon only — the time
 * string used to be baked into this same u8g2 buffer via a raw DrawStr,
 * which could never pick up cfg->custom_font; wl_suntime() below now draws
 * it separately via wl_text(), which can. */
static void wl_sun_icon(uint8_t *fb, int top, bool rising, int r, int g, int b)
{
    const int BUF_W = 128;
    const int cx = 40, cy = 16, rr = 9;

    u8g2_ClearBuffer(&s_u8g2);
    /* Filled upper semicircle + horizon */
    u8g2_DrawDisc(&s_u8g2, (u8g2_uint_t)cx, (u8g2_uint_t)cy, (u8g2_uint_t)rr,
                  U8G2_DRAW_UPPER_RIGHT | U8G2_DRAW_UPPER_LEFT);
    u8g2_DrawHLine(&s_u8g2, (u8g2_uint_t)(cx - rr - 3), (u8g2_uint_t)cy,
                   (u8g2_uint_t)((rr + 3) * 2 + 1));
    /* Three rays above the arc */
    u8g2_DrawLine(&s_u8g2, (u8g2_uint_t)cx,        (u8g2_uint_t)(cy-rr-2),
                            (u8g2_uint_t)cx,        (u8g2_uint_t)(cy-rr-5));
    u8g2_DrawLine(&s_u8g2, (u8g2_uint_t)(cx-rr-1), (u8g2_uint_t)(cy-2),
                            (u8g2_uint_t)(cx-rr-4), (u8g2_uint_t)(cy-5));
    u8g2_DrawLine(&s_u8g2, (u8g2_uint_t)(cx+rr+1), (u8g2_uint_t)(cy-2),
                            (u8g2_uint_t)(cx+rr+4), (u8g2_uint_t)(cy-5));
    /* Direction caret just below the horizon (^ rise, v set) */
    if (rising) {
        u8g2_DrawLine(&s_u8g2, (u8g2_uint_t)(cx-4), (u8g2_uint_t)(cy+5),
                                (u8g2_uint_t)cx,     (u8g2_uint_t)(cy+2));
        u8g2_DrawLine(&s_u8g2, (u8g2_uint_t)(cx+4), (u8g2_uint_t)(cy+5),
                                (u8g2_uint_t)cx,     (u8g2_uint_t)(cy+2));
    } else {
        u8g2_DrawLine(&s_u8g2, (u8g2_uint_t)(cx-4), (u8g2_uint_t)(cy+2),
                                (u8g2_uint_t)cx,     (u8g2_uint_t)(cy+5));
        u8g2_DrawLine(&s_u8g2, (u8g2_uint_t)(cx+4), (u8g2_uint_t)(cy+2),
                                (u8g2_uint_t)cx,     (u8g2_uint_t)(cy+5));
    }

    /* Composite the 56-row icon block into fb at `top`.
     * Two-pass bloom — same approach as wl_text — so the shadow body is wide
     * enough to read against bright sky backgrounds. */
    const uint8_t *tile = u8g2_GetBufferPtr(&s_u8g2);
    /* Pass 1: dark bloom around every set pixel */
    if (wl_shadow_on())
        wx_blit_glow_bloom(fb, tile, top, 0, 56, -2, 2, 0,
                           s_wl_shadow_r, s_wl_shadow_g, s_wl_shadow_b);
    /* Pass 2: foreground color on top */
    for (int ry = 0; ry < 56; ry++) {
        int fy = top + ry;
        if (fy < 0 || fy >= LCD_HEIGHT) continue;
        for (int rx = 0; rx < BUF_W && rx < LCD_WIDTH; rx++) {
            if (!((tile[(ry / 8) * BUF_W + rx] >> (ry % 8)) & 1)) continue;
            wl_blend_px(fb + (fy * LCD_WIDTH + rx) * 2, r, g, b, 255);
        }
    }
}

/* Icon (wl_sun_icon()) + time string, the latter via wl_text() so it picks
 * up cfg->custom_font like every other CX text panel — the "56-row block"
 * layout (icon top, time baseline at row 50) is unchanged from when the
 * text was baked into the same u8g2 buffer as the icon. */
static void wl_suntime(uint8_t *fb, int top, bool rising, const char *timestr,
                       int r, int g, int b)
{
    wl_sun_icon(fb, top, rising, r, g, b);
    wl_text(fb, 40, top + 50, u8g2_font_logisoso20_tf, timestr, r, g, b, 20);
}

/* Render a temperature value auto-scaled to fit a vertical zone centred at
 * `zone_cy`.  ft_px[4] gives FreeType pixel heights for 1-/2-/3-/4+-char
 * values; u8_cap[4] gives the matching u8g2 cap heights (mapped to the
 * nearest logisoso font).  Horizontal centre is always 40 px (tube centre);
 * u8g2 path uses x=36 for text + x=64 for the degree ring. */
static void wl_draw_temp_scaled(uint8_t *fb, int temp_disp, int zone_cy,
                                 int r, int g, int b,
                                 const int ft_px[4], const int u8_cap[4])
{
    char bare[8]; snprintf(bare, sizeof(bare), "%d", temp_disp);
    int nc = (int)strlen(bare);
    if (temp_disp < 0) nc--;          /* don't count the minus sign */
    if (nc < 1) nc = 1;
    int idx = (nc <= 1) ? 0 : (nc <= 2) ? 1 : (nc <= 3) ? 2 : 3;

    if (s_ft_face_id >= 0) {
        uint16_t px = (uint16_t)ft_px[idx];
        int by = zone_cy + 7 * (int)px / 10;
        char tnum[16]; snprintf(tnum, sizeof(tnum), "%d\xc2\xb0", temp_disp);
        wl_text(fb, 40, by, u8g2_font_logisoso28_tf, tnum, r, g, b, px);
    } else {
        int cap = u8_cap[idx];
        const uint8_t *font =
            (cap >= 46) ? u8g2_font_logisoso46_tf :
            (cap >= 42) ? u8g2_font_logisoso42_tf :
            (cap >= 28) ? u8g2_font_logisoso28_tf :
                          u8g2_font_logisoso20_tf;
        int by = zone_cy + cap / 2;
        wl_text(fb, 36, by, font, bare, r, g, b, 0);
        wl_degree(fb, 64, by - cap + cap / 5, 3, r, g, b);
    }
}

/* Draw the temperature panel into `fb` (already holding the desired background —
 * the WeatherLive sky, or an asset theme's blank.jpg): current temperature on
 * top with a degree ring, over today's high/low range track with a current-temp
 * marker, and lo (left) / hi (right) numbers beneath.  Shared by the WeatherLive
 * TEMP panel and the asset-theme 24H_CX Outdoor Temperature panel so both render
 * identically.  Temperatures are already unit-converted by the caller. */
static void wl_temp_panel(uint8_t *fb, int temp_disp, bool range_ok,
                          int dmin_disp, int dmax_disp)
{
    if (s_wl_dm_active) {
        /* DotMatrix theme: current temp + lo/hi share this tube — pick
         * whichever needs the tightest pitch and use that for all of them,
         * plus a matching grid backdrop. The smooth hi/lo range track and
         * current-temp marker below (wl_cloud_lump/wl_blend_px, drawn
         * unconditionally regardless of theme) aren't block-controlled and
         * don't belong in this theme, so instead of that visual there's a
         * dot-matrix equivalent below: a horizontal progress bar built from
         * the same shared-pitch dots, filled left-to-right up to today's
         * temperature's position between the day's lo and hi. */
        char tnum[16];
        snprintf(tnum, sizeof(tnum), "%d\xc2\xb0", temp_disp);
        int cell = dm_fit_cell(tnum);
        bool show_range = range_ok && dmax_disp > dmin_disp;
        char lo[12] = "", hi[12] = "";
        if (show_range) {
            snprintf(lo, sizeof(lo), "%d", dmin_disp);
            snprintf(hi, sizeof(hi), "%d", dmax_disp);
            if (dm_fit_cell(lo) < cell) cell = dm_fit_cell(lo);
            if (dm_fit_cell(hi) < cell) cell = dm_fit_cell(hi);
        }
        memset(fb, 0, (size_t)LCD_WIDTH * LCD_HEIGHT * 2);
        dm_paint_grid_bg(fb, cell, 1, s_dm_off_r, s_dm_off_g, s_dm_off_b);
        dm_draw_text_p_on(fb, 40, 45, tnum, cell, s_dm_on_r, s_dm_on_g, s_dm_on_b);
        if (show_range) {
            /* Bar sits in the ~24px gap between the temp (ends ~65.5 at
             * cell=2) and the lo/hi numbers (start ~89.5) — one row of
             * on-color dots at the shared pitch, filled from the left up
             * to today's temp's proportional position in [lo, hi]. */
            int pitch = cell + 1;
            int bx0 = dm_snap(10, pitch), bx1 = dm_snap(70, pitch);
            int by  = dm_snap(78, pitch);
            int tt = temp_disp;
            if (tt < dmin_disp) tt = dmin_disp;
            if (tt > dmax_disp) tt = dmax_disp;
            int fill_x = bx0 + (bx1 - bx0) * (tt - dmin_disp) / (dmax_disp - dmin_disp);
            for (int x = bx0; x <= fill_x; x += pitch)
                dm_paint_cell(fb, x, by, cell, s_dm_on_r, s_dm_on_g, s_dm_on_b);
            dm_draw_text_p_on(fb, 20, 110, lo, cell, s_dm_on_r, s_dm_on_g, s_dm_on_b);
            dm_draw_text_p_on(fb, 60, 110, hi, cell, s_dm_on_r, s_dm_on_g, s_dm_on_b);
        }
        return;
    }
    static const int s_temp_ft_px[4]  = { 72, 56, 40, 32 };
    static const int s_temp_u8_cap[4] = { 46, 42, 28, 20 };
    const int ink_r = s_wl_ink ? s_wl_font_r : 255, ink_g = s_wl_ink ? s_wl_font_g : 255,
              ink_b = s_wl_ink ? s_wl_font_b : 255;
    wl_draw_temp_scaled(fb, temp_disp, 45, ink_r, ink_g, ink_b,
                        s_temp_ft_px, s_temp_u8_cap);
    if (range_ok && dmax_disp > dmin_disp) {
        const int bx0 = 12, bx1 = 68, by = 90;
        /* Shadow under the track — follows the global shadow setting. */
        if (wl_shadow_on()) {
            for (int x = bx0; x <= bx1; x++) {
                wl_blend_px(fb + ((by + 3) * LCD_WIDTH + x) * 2,
                            s_wl_shadow_r, s_wl_shadow_g, s_wl_shadow_b, 110);
                wl_blend_px(fb + ((by + 4) * LCD_WIDTH + x) * 2,
                            s_wl_shadow_r, s_wl_shadow_g, s_wl_shadow_b, 55);
            }
        }
        for (int x = bx0; x <= bx1; x++)               /* range track */
            for (int yy = by; yy < by + 3; yy++)
                wl_blend_px(fb + (yy * LCD_WIDTH + x) * 2,
                            s_wl_ink ? ink_r : 230, s_wl_ink ? ink_g : 235, s_wl_ink ? ink_b : 245, 90);
        int tt = temp_disp;
        if (tt < dmin_disp) tt = dmin_disp;
        if (tt > dmax_disp) tt = dmax_disp;
        int mx = bx0 + (bx1 - bx0) * (tt - dmin_disp) / (dmax_disp - dmin_disp);
        if (wl_shadow_on())
            wl_cloud_lump(fb, mx + 1, by + 2, 7,
                          s_wl_shadow_r, s_wl_shadow_g, s_wl_shadow_b, 180);
        wl_cloud_lump(fb, mx, by + 1, 6, 255, 225, 120, 255);   /* current-temp marker */
        char lo[12], hi[12];
        snprintf(lo, sizeof(lo), "%d", dmin_disp);
        snprintf(hi, sizeof(hi), "%d", dmax_disp);

        /* Label layout (font choice, measured half-widths via wl_label_half_w,
         * and the centred x positions) depends on dmin_disp/dmax_disp — which
         * change once per weather poll, not once per animated tick like this
         * panel redraws — AND on the active FreeType face (wl_label_half_w
         * measures real glyph metrics; the by-adjust differs between the FT
         * and u8g2 paths).  Cache keyed on all three so the glyph-metrics
         * walk only re-runs when the range or the font actually changes. */
        static int            s_lbl_dmin = -1000000, s_lbl_dmax = -1000000;
        static int            s_lbl_face = -1000000;   /* s_ft_face_id at cache time */
        static const uint8_t *s_lbl_font;
        static uint16_t       s_lbl_px;
        static int            s_lbl_cx_lo, s_lbl_cx_hi, s_lbl_by;
        if (dmin_disp != s_lbl_dmin || dmax_disp != s_lbl_dmax ||
            s_ft_face_id != s_lbl_face) {
            int lo_len = (int)strlen(lo);
            int hi_len = (int)strlen(hi);

            /* Downgrade font when either label needs 3 chars (negative two-digit).
             * FT by-adj = 7*px/10; u8g2 by-adj = ascent/2 (logisoso20≈10, logisoso16≈7). */
            const uint8_t *lbl_font;
            uint16_t       lbl_px;
            int            lbl_by_adj;
            if (lo_len >= 3 || hi_len >= 3) {
                lbl_font   = u8g2_font_logisoso16_tf;
                lbl_px     = 22;
                lbl_by_adj = s_ft_face_id >= 0 ? 15 : 7;
            } else {
                lbl_font   = u8g2_font_logisoso20_tf;
                lbl_px     = 24;
                lbl_by_adj = s_ft_face_id >= 0 ? 19 : 10;
            }

            /* Measure actual pixel half-widths for both render paths.
             * FT path accounts for norm_ratio and width-fit; u8g2 reads metrics
             * from the bitmap font directly.  Both are exact for the chosen font. */
            int hw_lo = wl_label_half_w(lo, lbl_font, lbl_px);
            int hw_hi = wl_label_half_w(hi, lbl_font, lbl_px);

            /* Centre the lo/hi pair on the tube with a fixed gap between labels.
             * The 6 px gap clears the ±2 px shadow bloom on both sides.
             * Right-edge clamp handles unusually wide fonts. */
            const int lbl_gap = 6;
            int pair_w = hw_lo * 2 + lbl_gap + hw_hi * 2;
            int left   = (LCD_WIDTH - pair_w) / 2;
            if (left < 1) left = 1;
            int cx_lo = left + hw_lo;
            int cx_hi = cx_lo + hw_lo + lbl_gap + hw_hi;
            if (cx_hi + hw_hi > LCD_WIDTH - 1)
                cx_hi = LCD_WIDTH - 1 - hw_hi;

            int _mid = (by + 5 + LCD_HEIGHT - 1) / 2;

            s_lbl_font  = lbl_font;
            s_lbl_px    = lbl_px;
            s_lbl_cx_lo = cx_lo;
            s_lbl_cx_hi = cx_hi;
            s_lbl_by    = _mid + lbl_by_adj;
            s_lbl_dmin  = dmin_disp;
            s_lbl_dmax  = dmax_disp;
            s_lbl_face  = s_ft_face_id;
        }
        if (s_wl_ink) {
            wl_text(fb, s_lbl_cx_lo, s_lbl_by, s_lbl_font, lo, ink_r, ink_g, ink_b, s_lbl_px);
            wl_text(fb, s_lbl_cx_hi, s_lbl_by, s_lbl_font, hi, ink_r, ink_g, ink_b, s_lbl_px);
        } else {
            wl_text(fb, s_lbl_cx_lo, s_lbl_by, s_lbl_font, lo, 200, 215, 235, s_lbl_px);
            wl_text(fb, s_lbl_cx_hi, s_lbl_by, s_lbl_font, hi, 235, 225, 150, s_lbl_px);
        }
    }
}

/* Draw the humidity panel into `fb` (already holding the desired background):
 * drop scaled to the top half of the tube (shadow lands at row 79), fill locked
 * to the panel-1 blue (80,160,255).  Value+% centred in the bottom half.
 * Shared by the WeatherLive HUMIDITY panel and the asset-theme 24H_CX Humidity
 * panel so both render identically.  `hum` is the relative humidity in whole %. */
static void wl_humidity_panel(uint8_t *fb, int hum)
{
    /* Panel-1 geometry scaled 0.86×, then shrunk another 25% (tip/bcy/rad ×0.75,
     * re-centred on the same vertical midpoint) so the droplet reads smaller
     * without shifting its visual centre in the top-half zone. */
    const int tip = 13, cx = 40, bcy = 54, rad = 14;
    const int SH = 2;

    /* Shadow half-width lookup: s_hum_sh_hw[i] = half-width at row bcy+i (circular cap).
     * Precomputed once from rad=14; SH outset added at use. */
    static int8_t s_hum_sh_hw[22];   /* indices 0..rad+SH = 0..16, sized for the old rad=19 */
    static bool   s_hum_sh_init;
    if (!s_hum_sh_init) {
        for (int i = 0; i <= rad + SH; i++) {
            float v = (float)(rad * rad) - (float)(i * i);
            s_hum_sh_hw[i] = (int8_t)((v > 0.0f) ? (int)(sqrtf(v) + 0.5f) : 0);
        }
        s_hum_sh_init = true;
    }
    if (s_wl_dm_active) {
        /* DotMatrix theme: dedicated drop glyph instead of the smooth
         * procedural droplet below, so this panel stays consistently
         * blocky. This panel only has the top-half zone (the "%" value
         * takes the bottom half), so the icon uses its own y=50 and
         * scale=2 footprint (dm_snap() still floors it to the nearest grid
         * pitch) rather than the old procedural droplet's centre/size,
         * which overflowed this zone. Grid backdrop matches the "%" value's
         * pitch (dm_fit_cell); the icon keeps its own larger footprint
         * instead of shrinking to match it. */
        char hum_str[8];
        snprintf(hum_str, sizeof(hum_str), "%d%%", hum);
        int cell = dm_fit_cell(hum_str);
        memset(fb, 0, (size_t)LCD_WIDTH * LCD_HEIGHT * 2);
        dm_paint_grid_bg(fb, cell, 1, s_dm_off_r, s_dm_off_g, s_dm_off_b);
        dm_draw_glyph_on_scaled(fb, cx, 50, DM_CP_ICON_HUMIDITY, cell, 1, 2, true, s_dm_on_r, s_dm_on_g, s_dm_on_b);
        dm_draw_text_p_on(fb, cx, 134, hum_str, cell, s_dm_on_r, s_dm_on_g, s_dm_on_b);
        return;
    } else {
    if (wl_shadow_on()) {
        for (int sy = tip - SH; sy <= bcy + rad + SH; sy++) {
            if (sy < 0 || sy >= LCD_HEIGHT) continue;
            int iw;
            if (sy < tip) {
                int dist = tip - sy;
                iw = (dist <= SH) ? (SH - dist) : 0;
            } else if (sy <= bcy) {
                float t = (float)(sy - tip) / (float)(bcy - tip);
                iw = (int)((float)rad * t * (2.0f - t) + 0.5f) + SH;
            } else {
                int di = sy - bcy;
                iw = (di <= rad + SH) ? (int)s_hum_sh_hw[di] + SH : 0;
            }
            for (int sx = cx - iw; sx <= cx + iw; sx++) {
                if (sx < 0 || sx >= LCD_WIDTH) continue;
                wl_blend_px(fb + (sy * LCD_WIDTH + sx) * 2,
                            s_wl_shadow_r, s_wl_shadow_g, s_wl_shadow_b, 160);
            }
        }
    }

    /* Droplet fill — panel-1 blue (80, 160, 255). */
    for (int y = tip; y <= bcy + rad; y++) {
        if (y < 0 || y >= LCD_HEIGHT) continue;
        int cone_hw = 0;
        if (y <= bcy) {
            float t = (float)(y - tip) / (float)(bcy - tip);
            cone_hw = (int)((float)rad * t * (2.0f - t) + 0.5f);
        }
        for (int x = cx - rad; x <= cx + rad; x++) {
            if (x < 0 || x >= LCD_WIDTH) continue;
            int dx = x - cx, dy = y - bcy;
            bool in_circle = (dx * dx + dy * dy <= rad * rad);
            bool in_cone   = (y <= bcy && (dx < 0 ? -dx : dx) <= cone_hw);
            if (in_circle || in_cone)
                wl_blend_px(fb + (y * LCD_WIDTH + x) * 2, 80, 160, 255, 255);
        }
    }

    /* Specular highlight — scaled proportionally to new bulb size. */
    for (int y = bcy - rad + 2; y <= bcy - rad + 8; y++) {
        if (y < 0 || y >= LCD_HEIGHT) continue;
        for (int x = cx - 8; x <= cx - 2; x++) {
            if (x < 0 || x >= LCD_WIDTH) continue;
            int dx = x - (cx - 5), dy = y - (bcy - rad + 5);
            if (dx * dx + dy * dy <= 7)
                wl_blend_px(fb + (y * LCD_WIDTH + x) * 2, 220, 240, 255, 180);
        }
    }
    }

    /* Humidity value with "%" — centred in bottom half (rows 80-159). */
    static int   s_hum_last = -1;
    static char  s_hum_str[8];
    if (hum != s_hum_last) { snprintf(s_hum_str, sizeof(s_hum_str), "%d%%", hum); s_hum_last = hum; }
    wl_text(fb, cx, 134, u8g2_font_logisoso28_tf, s_hum_str, s_wl_font_r, s_wl_font_g, s_wl_font_b, 28);
}

/* Draw the wind panel into `fb` (already holding the desired background): a wind
 * symbol — three horizontal streaks each ending in a curl (matching the supplied
 * wind icon) — over the wind speed value and a small unit label.  `wind_kph` is
 * the speed in km/h; `unit` ("km/h", "mph", or "m/s") selects the displayed
 * conversion + label.  Shared by the WeatherLive WIND panel and the asset-theme
 * 24H_CX Wind panel so both render identically. */
static void wl_wind_panel(uint8_t *fb, int wind_kph, const char *unit, int r, int g, int b)
{
    if (s_wl_dm_active) {
        /* DotMatrix theme: dedicated wind glyph instead of the curled-streak
         * icon below, so this panel stays consistently blocky. This panel
         * shares its tube with the wind-speed value below (no unit label in
         * this theme), which lands on cell=2 — the grid backdrop matches
         * that, but the icon keeps its own larger footprint (scale=2, each
         * 7x14 cell becomes a 2x2 block of cell=2 dots) filling the zone
         * above the value instead of shrinking down to cell=2 outright. */
        memset(fb, 0, (size_t)LCD_WIDTH * LCD_HEIGHT * 2);
        dm_paint_grid_bg(fb, 2, 1, s_dm_off_r, s_dm_off_g, s_dm_off_b);
        dm_draw_glyph_on_scaled(fb, 40, 41, DM_CP_ICON_WIND, 2, 1, 2, true, s_dm_on_r, s_dm_on_g, s_dm_on_b);
    } else {
        /* Same WX_WIND glyph as render_weather_wind() — placed higher (y0=8,
         * not the standard WX_Y0) since this tube shares space with the
         * value below it. */
        const size_t wn = sizeof(WX_WIND) / sizeof(WX_WIND[0]);
        const float  icon_y0 = 8.0f;
        if (wl_shadow_on())
            wx_draw_icon_scaled(fb, WX_WIND, wn, icon_y0, WX_SCALE / 2, WX_THICK + 4,
                                s_wl_shadow_r, s_wl_shadow_g, s_wl_shadow_b);
        wx_draw_icon_scaled(fb, WX_WIND, wn, icon_y0, WX_SCALE / 2, WX_THICK, r, g, b);
    }
    /* Convert km/h → the configured unit, then draw the value with a small
     * unit label beneath it.  wind_kph/unit only change on a weather poll
     * (minutes apart) — memoize the conversion + snprintf so the lroundf
     * and string formatting don't re-run on every animated tick this panel
     * is redrawn (up to 20 Hz). */
    static int  s_wind_last_kph = -1000000;
    static char s_wind_last_unit[8] = "";
    static int  s_wind_val;
    static char s_wind_v[12];
    static const char *s_wind_label = "km/h";
    if (wind_kph != s_wind_last_kph || strcmp(unit ? unit : "", s_wind_last_unit) != 0) {
        if (unit && strcmp(unit, "mph") == 0) {
            s_wind_val = (int)lroundf((float)wind_kph * 0.621371f); s_wind_label = "mph";
        } else if (unit && strcmp(unit, "m/s") == 0) {
            s_wind_val = (int)lroundf((float)wind_kph / 3.6f);       s_wind_label = "m/s";
        } else {
            s_wind_val = wind_kph;                                   s_wind_label = "km/h";
        }
        snprintf(s_wind_v, sizeof(s_wind_v), "%d", s_wind_val);
        s_wind_last_kph = wind_kph;
        strncpy(s_wind_last_unit, unit ? unit : "", sizeof(s_wind_last_unit) - 1);
        s_wind_last_unit[sizeof(s_wind_last_unit) - 1] = '\0';
    }
    int val = s_wind_val;
    const char *label = s_wind_label;
    char *v = s_wind_v;
    /* zone: streak shadow bottom ~row 72, unit label top ~row 134, centre 103 */
    if (s_wl_dm_active) {
        dm_draw_text_p_on(fb, 40, 103, v, 2, s_dm_on_r, s_dm_on_g, s_dm_on_b);
    } else {
        int nc = (val >= 100) ? 3 : (val >= 10) ? 2 : 1;
        if (s_ft_face_id >= 0) {
            uint16_t px = (nc <= 1) ? 44 : (nc <= 2) ? 36 : 24;
            int by = 103 + 7 * (int)px / 10;
            wl_text(fb, 40, by, u8g2_font_logisoso28_tf, v, r, g, b, px);
        } else {
            const uint8_t *font; int cap;
            if      (nc <= 1) { font = u8g2_font_logisoso38_tf; cap = 36; }
            else if (nc <= 2) { font = u8g2_font_logisoso26_tf; cap = 24; }
            else              { font = u8g2_font_logisoso20_tf; cap = 18; }
            wl_text(fb, 40, 103 + cap / 2, font, v, r, g, b, 0);
        }
    }
    if (s_wl_dm_active) {
        /* Unit label below the value (which itself sits below the wind
         * glyph). Value ends at ~123.5 (cell=2, gh=41 centred at 103),
         * leaving only ~35px before the tube's bottom edge — cell=2 (41
         * tall, dm_fit_cell's pick for "mph"/"m/s") wouldn't fit that zone
         * at all, so this is hardcoded to cell=1 (27 tall) regardless of
         * which unit string is configured, unlike dm_fit_cell's per-string
         * width-only decision. Drawn as normal horizontal text from the
         * regular letter/slash glyphs (bypassing dm_draw_text()'s unit
         * special case, which packs the whole label into one glyph as two
         * stacked half-height lines — reads as vertical, not intended here).
         * "km/h" is shown as "kph" in this theme (label only — the value is
         * still km/h, unconverted); other themes keep "km/h". */
        const char *dm_label = !strcmp(label, "km/h") ? "kph" : label;
        dm_draw_text_p_on(fb, 40, 138, dm_label, 1, s_dm_on_r, s_dm_on_g, s_dm_on_b);
    } else {
        wl_text(fb, 40, 150, u8g2_font_logisoso16_tf, label, r, g, b, 0);
    }
}

/* US EPA AQI category → display color (slightly muted so it reads over the
 * sky gradient).  Bands: 0-50 good, 51-100 moderate, 101-150 USG, 151-200
 * unhealthy, 201-300 very unhealthy, 301+ hazardous. */
static void wl_aqi_band_color(int aqi, int *r, int *g, int *b)
{
    if      (aqi <=  50) { *r =   0; *g = 190; *b =  70; }   /* green   */
    else if (aqi <= 100) { *r = 225; *g = 200; *b =   0; }   /* yellow  */
    else if (aqi <= 150) { *r = 255; *g = 126; *b =   0; }   /* orange  */
    else if (aqi <= 200) { *r = 240; *g =  45; *b =  45; }   /* red     */
    else if (aqi <= 300) { *r = 160; *g =  80; *b = 170; }   /* purple  */
    else                 { *r = 165; *g =  50; *b =  60; }   /* maroon  */
}

/* European AQI (EAQI, 0-100+) category → display color, per the CAMS/EEA scale.
 * Bands: 0-20 good, 20-40 fair, 40-60 moderate, 60-80 poor, 80-100 very poor,
 * 100+ extremely poor. */
static void wl_eaqi_band_color(int aqi, int *r, int *g, int *b)
{
    if      (aqi <=  20) { *r =  70; *g = 200; *b = 180; }   /* good — cyan/teal  */
    else if (aqi <=  40) { *r =  80; *g = 200; *b = 120; }   /* fair — green      */
    else if (aqi <=  60) { *r = 225; *g = 200; *b =   0; }   /* moderate — yellow */
    else if (aqi <=  80) { *r = 240; *g =  80; *b =  80; }   /* poor — red        */
    else if (aqi <= 100) { *r = 160; *g =  40; *b =  60; }   /* very poor — dk red */
    else                 { *r = 140; *g =  50; *b = 150; }   /* extreme — purple  */
}

/* Air-quality panel: an "AQI" label over the index, the number colored by its
 * category.  `european` selects the EAQI (0-100) scale + colors vs the US EPA
 * (0-500) scale.  aqi < 0 → no data yet → dashes in the foreground color.
 * Mirrors the humidity/wind panels; value is resolved by weather_get_aqi(). */
static void wl_aqi_panel(uint8_t *fb, int aqi, bool european, int fg_r, int fg_g, int fg_b)
{
    int r, g, b;
    if (european) wl_eaqi_band_color(aqi, &r, &g, &b);
    else          wl_aqi_band_color(aqi, &r, &g, &b);

    static int  s_aqi_last = -1000;
    static char s_aqi_str[12];
    if (aqi != s_aqi_last) {
        if (aqi < 0) snprintf(s_aqi_str, sizeof(s_aqi_str), "--");
        else         snprintf(s_aqi_str, sizeof(s_aqi_str), "%d", aqi);
        s_aqi_last = aqi;
    }
    if (aqi < 0) { r = fg_r; g = fg_g; b = fg_b; }

    if (s_wl_dm_active) {
        /* "AQI" label and the value share one tube — pick whichever needs
         * the tighter pitch (the value is normally 1-3 digits and fits
         * cell=2 same as "AQI", but an unclamped extreme reading could run
         * to 4 digits) and use that for both, plus a matching grid
         * backdrop, instead of each auto-sizing independently. */
        int cell = dm_fit_cell("AQI");
        if (dm_fit_cell(s_aqi_str) < cell) cell = dm_fit_cell(s_aqi_str);
        memset(fb, 0, (size_t)LCD_WIDTH * LCD_HEIGHT * 2);
        dm_paint_grid_bg(fb, cell, 1, s_dm_off_r, s_dm_off_g, s_dm_off_b);
        dm_draw_text_p_on(fb, 40, 48, "AQI", cell, s_dm_on_r, s_dm_on_g, s_dm_on_b);
        dm_draw_text_p_on(fb, 40, 100, s_aqi_str, cell, s_dm_on_r, s_dm_on_g, s_dm_on_b);
        return;
    }

    /* "AQI" label — ~2× the original (logisoso20 → logisoso42 / FT 40 px),
     * centred in the top zone. */
    wl_text(fb, 40, 48, u8g2_font_logisoso42_tf, "AQI", fg_r, fg_g, fg_b, 40);

    /* Scale the value so 1, 2 or 3 digits each sit comfortably centred in the
     * lower zone (AQI is 0-500 / EAQI 0-100+).  Indexed by digit count; the FT
     * path additionally width-caps to the tube inside fr_draw_text. */
    static const int aqi_ft_px[3]  = { 72, 60, 46 };   /* 1, 2, 3 digits (TTF)  */
    static const int aqi_u8_cap[3] = { 46, 42, 28 };   /* 1, 2, 3 digits (u8g2) */
    int nc  = (int)strlen(s_aqi_str);
    int idx = (nc <= 1) ? 0 : (nc <= 2) ? 1 : 2;
    const int zone_cy = 100;                            /* centre of value zone  */

    if (s_ft_face_id >= 0) {
        uint16_t px = (uint16_t)aqi_ft_px[idx];
        int by = zone_cy + 7 * (int)px / 10;
        wl_text(fb, 40, by, u8g2_font_logisoso28_tf, s_aqi_str, r, g, b, px);
    } else {
        int cap = aqi_u8_cap[idx];
        const uint8_t *font = (cap >= 46) ? u8g2_font_logisoso46_tf
                            : (cap >= 42) ? u8g2_font_logisoso42_tf
                            : (cap >= 28) ? u8g2_font_logisoso28_tf
                                          : u8g2_font_logisoso20_tf;
        int by = zone_cy + cap / 2;
        wl_text(fb, 40, by, font, s_aqi_str, r, g, b, 0);
    }
}

/* Outdoor temp (top zone) + outdoor humidity (bottom zone) — same layout as
 * WLP_INDOOR_HT but sourced from weather_get() and labelled "Out" instead of
 * "In".  Kept as an independent function (own static cache) rather than
 * sharing state with the indoor panel, since dual-panel mode can render both
 * simultaneously on different tubes. */
static void wl_outdoor_ht_panel(uint8_t *fb, const char *lang, int temp_disp, int hum, bool valid,
                                 int fg_r, int fg_g, int fg_b)
{
    if (s_wl_dm_active) {
        /* Label, temperature and humidity share this tube — pick whichever
         * needs the tightest pitch and use that for all three, plus a
         * matching grid backdrop, instead of each auto-sizing (and, for the
         * temperature, wl_draw_temp_scaled's own separate ft/non-ft
         * handling) independently. */
        const char *label = inout_label(lang, false);
        char tbuf[16], hbuf[8];
        if (valid) {
            snprintf(tbuf, sizeof(tbuf), "%d\xc2\xb0", temp_disp);
            snprintf(hbuf, sizeof(hbuf), "%d%%", hum);
        } else {
            snprintf(tbuf, sizeof(tbuf), "--");
            snprintf(hbuf, sizeof(hbuf), "--%%");
        }
        int cell = dm_fit_cell(label);
        if (dm_fit_cell(tbuf) < cell) cell = dm_fit_cell(tbuf);
        if (dm_fit_cell(hbuf) < cell) cell = dm_fit_cell(hbuf);
        memset(fb, 0, (size_t)LCD_WIDTH * LCD_HEIGHT * 2);
        dm_paint_grid_bg(fb, cell, 1, s_dm_off_r, s_dm_off_g, s_dm_off_b);
        /* Evenly spaced: tube divided into 3 equal zones (160/3), each
         * element centred in its own zone, rather than the old asymmetric
         * 28/64/129 spacing. */
        dm_draw_text_p_on(fb, 40, 27, label, cell, s_dm_on_r, s_dm_on_g, s_dm_on_b);
        dm_draw_text_p_on(fb, 40, 80, tbuf, cell, s_dm_on_r, s_dm_on_g, s_dm_on_b);
        dm_draw_text_p_on(fb, 40, 133, hbuf, cell, s_dm_on_r, s_dm_on_g, s_dm_on_b);
        return;
    }
    /* "Out" label — top zone rows 5-24. */
    wl_text(fb, 40, 28, u8g2_font_logisoso20_tf,
            inout_label(lang, false), fg_r, fg_g, fg_b, 20);

    if (valid) {
        /* Temperature — auto-scale into rows 32-97 (zone centre 64). */
        static const int s_oht_ft_px[4]  = { 55, 55, 36, 28 };
        static const int s_oht_u8_cap[4] = { 42, 42, 28, 28 };
        wl_draw_temp_scaled(fb, temp_disp, 64, fg_r, fg_g, fg_b,
                            s_oht_ft_px, s_oht_u8_cap);

        /* Humidity — centred in rows 103-155 (zone centre 129). */
        static int  s_oht_hum_last = -1;
        static char s_oht_hum_str[12];
        if (hum != s_oht_hum_last) {
            snprintf(s_oht_hum_str, sizeof(s_oht_hum_str), "%d%%", hum);
            s_oht_hum_last = hum;
        }
        int by_h = (s_ft_face_id >= 0) ? 129 + 7 * 32 / 10 : 129 + 14;
        wl_text(fb, 40, by_h, u8g2_font_logisoso28_tf, s_oht_hum_str,
                fg_r, fg_g, fg_b, 32);
    } else {
        /* Weather not yet valid — show dashes. */
        int by_t = (s_ft_face_id >= 0) ? 64 + 7 * 36 / 10 : 64 + 14;
        wl_text(fb, 40, by_t, u8g2_font_logisoso28_tf, "--",
                fg_r, fg_g, fg_b, 36);
        int by_h = (s_ft_face_id >= 0) ? 129 + 7 * 32 / 10 : 129 + 14;
        wl_text(fb, 40, by_h, u8g2_font_logisoso28_tf, "--%",
                fg_r, fg_g, fg_b, 32);
    }
}

/* ── Station panel: pressure + trend, wind direction + gust, rain today ─────────────────────────────────────────────────────────
 * One tube, three zones (rows 0-52, 56-106, 110-159). Shared by the WeatherLive / Custom info panel and the six-tube weather page. */

/* Anti-aliased shapes: coverage from a signed distance, blended over what is already in the framebuffer. */
typedef float (*st_sd_fn)(float x, float y, const float *p);
static float st_sd_disc(float x, float y, const float *p) { return hypotf(x - p[0], y - p[1]) - p[2]; }
static float st_sd_ring(float x, float y, const float *p) { return fabsf(hypotf(x - p[0], y - p[1]) - p[2]) - p[3]; }
static float st_sd_seg(float x, float y, const float *p)
{
    const float dx = p[2] - p[0], dy = p[3] - p[1];
    float t = ((x - p[0]) * dx + (y - p[1]) * dy) / (dx * dx + dy * dy + 1e-6f);
    t = t < 0.0f ? 0.0f : (t > 1.0f ? 1.0f : t);
    return hypotf(x - (p[0] + t * dx), y - (p[1] + t * dy)) - p[4];
}
static float st_sd_tri(float x, float y, const float *p)
{
    float d = 1e9f; bool in = true;
    for (int i = 0; i < 3; i++) {
        const float ax = p[i * 2], ay = p[i * 2 + 1], bx = p[((i + 1) % 3) * 2], by = p[((i + 1) % 3) * 2 + 1];
        const float ex = bx - ax, ey = by - ay;
        const float cross = ex * (y - ay) - ey * (x - ax);
        float t = ((x - ax) * ex + (y - ay) * ey) / (ex * ex + ey * ey + 1e-6f);
        t = t < 0.0f ? 0.0f : (t > 1.0f ? 1.0f : t);
        const float dist = hypotf(x - (ax + t * ex), y - (ay + t * ey));
        if (dist < d) d = dist;
        if (cross < 0.0f) in = false;       /* st_tri() orders the corners so that inside is on the positive side of every edge */
    }
    return in ? -d : d;
}
/* The shadow pass draws each glyph again first, grown by s_st_grow pixels, in the shadow colour at s_st_alpha (see the st_* wrappers below). */
static float s_st_grow = 0.0f;
static int   s_st_alpha = 255;
/* When set, shapes are written here as coverage (LCD_WIDTH x LCD_HEIGHT, 8-bit) instead of being blended into the framebuffer: the Station
 * panel bakes its glyphs once per data change and only blends the two maps per frame (the distance-field maths is far too slow for 20 Hz). */
static uint8_t *s_st_target = NULL;
static uint8_t *s_st_target_col = NULL;   /* with s_st_target: a palette index per pixel, so one map can hold several colours */
static uint8_t  s_st_pal[8][3];
static int      s_st_pal_n = 0;
static uint8_t st_pal_idx(int r, int g, int b)
{
    for (int i = 0; i < s_st_pal_n; i++) if (s_st_pal[i][0] == r && s_st_pal[i][1] == g && s_st_pal[i][2] == b) return (uint8_t)i;
    if (s_st_pal_n < 8) { s_st_pal[s_st_pal_n][0] = (uint8_t)r; s_st_pal[s_st_pal_n][1] = (uint8_t)g; s_st_pal[s_st_pal_n][2] = (uint8_t)b; return (uint8_t)s_st_pal_n++; }
    return 7;
}
static bool     s_st_skip_tick = false;   /* the red north tick is drawn per frame, not baked into the single-colour ink map */
static void st_shape(uint8_t *fb, st_sd_fn sd, const float *p, int bx0, int by0, int bx1, int by1, int r, int g, int b, int amax)
{
    const int gi = (int)ceilf(s_st_grow);
    bx0 -= gi; by0 -= gi; bx1 += gi; by1 += gi;
    amax = amax * s_st_alpha / 255;
    const uint8_t ci = (s_st_target && s_st_target_col) ? st_pal_idx(r, g, b) : 0;
    for (int y = by0; y <= by1; y++) {
        if (y < 0 || y >= LCD_HEIGHT) continue;
        for (int x = bx0; x <= bx1; x++) {
            if (x < 0 || x >= LCD_WIDTH) continue;
            float cov = 0.5f - (sd((float)x + 0.5f, (float)y + 0.5f, p) - s_st_grow);
            if (cov <= 0.0f) continue;
            if (cov > 1.0f) cov = 1.0f;
            const int a = (int)(cov * (float)amax);
            if (s_st_target) { uint8_t *t = s_st_target + y * LCD_WIDTH + x; if (a > *t) { *t = (uint8_t)a; if (s_st_target_col) s_st_target_col[y * LCD_WIDTH + x] = ci; } }
            else wl_blend_px(fb + (y * LCD_WIDTH + x) * 2, r, g, b, a);
        }
    }
}
static void st_disc(uint8_t *fb, float cx, float cy, float rad, int r, int g, int b)
{
    const float p[3] = { cx, cy, rad };
    st_shape(fb, st_sd_disc, p, (int)(cx - rad - 1), (int)(cy - rad - 1), (int)(cx + rad + 1), (int)(cy + rad + 1), r, g, b, 255);
}
static void st_ring(uint8_t *fb, float cx, float cy, float rad, float thick, int r, int g, int b, int a)
{
    const float p[4] = { cx, cy, rad, thick * 0.5f };
    st_shape(fb, st_sd_ring, p, (int)(cx - rad - 2), (int)(cy - rad - 2), (int)(cx + rad + 2), (int)(cy + rad + 2), r, g, b, a);
}
static void st_line(uint8_t *fb, float x0, float y0, float x1, float y1, float w, int r, int g, int b)
{
    const float p[5] = { x0, y0, x1, y1, w * 0.5f };
    const int m = (int)(w + 2.0f);
    st_shape(fb, st_sd_seg, p, (int)fminf(x0, x1) - m, (int)fminf(y0, y1) - m, (int)fmaxf(x0, x1) + m, (int)fmaxf(y0, y1) + m, r, g, b, 255);
}
static void st_tri(uint8_t *fb, float x0, float y0, float x1, float y1, float x2, float y2, int r, int g, int b)
{
    float p[6] = { x0, y0, x1, y1, x2, y2 };
    if ((x1 - x0) * (y2 - y0) - (y1 - y0) * (x2 - x0) < 0.0f) { p[2] = x2; p[3] = y2; p[4] = x1; p[5] = y1; }   /* inside = positive side of each edge */
    st_shape(fb, st_sd_tri, p, (int)fminf(x0, fminf(x1, x2)) - 1, (int)fminf(y0, fminf(y1, y2)) - 1,
             (int)fmaxf(x0, fmaxf(x1, x2)) + 1, (int)fmaxf(y0, fmaxf(y1, y2)) + 1, r, g, b, 255);
}

/* Rising / falling triangle or a steady bar, centred on (cx, cy); s = half-width. */
static void st_trend_raw(uint8_t *fb, float cx, float cy, float s, int trend, int r, int g, int b)
{
    if (trend > 0)      st_tri(fb, cx - s, cy + s * 0.9f, cx + s, cy + s * 0.9f, cx, cy - s * 0.9f, r, g, b);
    else if (trend < 0) st_tri(fb, cx - s, cy - s * 0.9f, cx + s, cy - s * 0.9f, cx, cy + s * 0.9f, r, g, b);
    else                st_line(fb, cx - s, cy, cx + s, cy, s * 0.7f, r, g, b);
}
static void st_drop_raw(uint8_t *fb, float cx, float cy, float s, int r, int g, int b)   /* cy = middle of the drop */
{
    st_disc(fb, cx, cy + s * 0.35f, s * 0.62f, r, g, b);
    st_tri(fb, cx, cy - s, cx - s * 0.58f, cy + s * 0.1f, cx + s * 0.58f, cy + s * 0.1f, r, g, b);
}
static void st_gust_raw(uint8_t *fb, float cx, float cy, float s, int r, int g, int b)   /* a zigzag */
{
    st_line(fb, cx - s, cy + s * 0.5f, cx - s * 0.3f, cy - s * 0.5f, 1.8f, r, g, b);
    st_line(fb, cx - s * 0.3f, cy - s * 0.5f, cx + s * 0.3f, cy + s * 0.5f, 1.8f, r, g, b);
    st_line(fb, cx + s * 0.3f, cy + s * 0.5f, cx + s, cy - s * 0.5f, 1.8f, r, g, b);
}
/* Compass: a ring with a north tick and a needle that points the way the wind blows (dir = where it comes FROM, -1 = unknown). */
static void st_compass_raw(uint8_t *fb, float cx, float cy, float rad, float dir_deg, bool calm, int r, int g, int b)
{
    st_ring(fb, cx, cy, rad, rad * 0.09f + 0.6f, r, g, b, 140);
    /* The north tick is red, except in the shadow pass (shadow colour) and in DotMatrix (one colour for everything). */
    const bool red = (s_st_grow <= 0.0f) && !s_wl_dm_active;
    if (!s_st_skip_tick)
        st_line(fb, cx, cy - rad - rad * 0.14f, cx, cy - rad + rad * 0.2f, rad * 0.09f + 0.8f, red ? 235 : r, red ? 55 : g, red ? 55 : b);
    if (calm) { st_disc(fb, cx, cy, rad * 0.18f, r, g, b); return; }
    if (dir_deg < 0.0f) return;
    const float a = (dir_deg + 180.0f) * 0.01745329f;
    const float ux = sinf(a), uy = -cosf(a), px = -uy, py = ux;
    const float tipx = cx + ux * rad * 0.78f, tipy = cy + uy * rad * 0.78f;
    st_line(fb, cx - ux * rad * 0.57f, cy - uy * rad * 0.57f, tipx, tipy, rad * 0.17f, r, g, b);
    st_tri(fb, tipx, tipy, tipx - ux * rad * 0.45f + px * rad * 0.36f, tipy - uy * rad * 0.45f + py * rad * 0.36f,
           tipx - ux * rad * 0.45f - px * rad * 0.36f, tipy - uy * rad * 0.45f - py * rad * 0.36f, r, g, b);
}

/* The glyphs get the same drop shadow as the other tube icons: a grown copy in the shadow colour underneath, then the glyph itself. */
static void st_shadow_begin(void) { s_st_grow = s_wl_shadow_size ? (float)s_wl_shadow_size : 2.0f; s_st_alpha = 160; }
static void st_shadow_end(void)   { s_st_grow = 0.0f; s_st_alpha = 255; }
static void st_trend(uint8_t *fb, float cx, float cy, float s, int trend, int r, int g, int b)
{
    if (wl_shadow_on()) { st_shadow_begin(); st_trend_raw(fb, cx, cy, s, trend, s_wl_shadow_r, s_wl_shadow_g, s_wl_shadow_b); st_shadow_end(); }
    st_trend_raw(fb, cx, cy, s, trend, r, g, b);
}
static void st_drop(uint8_t *fb, float cx, float cy, float s, int r, int g, int b)
{
    if (wl_shadow_on()) { st_shadow_begin(); st_drop_raw(fb, cx, cy, s, s_wl_shadow_r, s_wl_shadow_g, s_wl_shadow_b); st_shadow_end(); }
    st_drop_raw(fb, cx, cy, s, r, g, b);
}
static void st_gust(uint8_t *fb, float cx, float cy, float s, int r, int g, int b)
{
    if (wl_shadow_on()) { st_shadow_begin(); st_gust_raw(fb, cx, cy, s, s_wl_shadow_r, s_wl_shadow_g, s_wl_shadow_b); st_shadow_end(); }
    st_gust_raw(fb, cx, cy, s, r, g, b);
}
static void st_compass(uint8_t *fb, float cx, float cy, float rad, float dir_deg, bool calm, int r, int g, int b)
{
    if (wl_shadow_on()) { st_shadow_begin(); st_compass_raw(fb, cx, cy, rad, dir_deg, calm, s_wl_shadow_r, s_wl_shadow_g, s_wl_shadow_b); st_shadow_end(); }
    st_compass_raw(fb, cx, cy, rad, dir_deg, calm, r, g, b);
}

/* Text centred on (cx, cy) vertically. px = the TTF height wanted, fn = the u8g2 stand-in (16 / 20 / 28 / 42). */
static const uint8_t *st_font(int fn)
{
    return fn >= 42 ? u8g2_font_logisoso42_tf : fn >= 28 ? u8g2_font_logisoso28_tf : fn >= 20 ? u8g2_font_logisoso20_tf : u8g2_font_logisoso16_tf;
}
/* The real width of a string in the font the panel will draw it with (measured, not estimated). */
static int st_text_w(const char *s, int px, int fn)
{
    return 2 * wl_label_half_w(s, st_font(fn), (uint16_t)px);
}
static void st_text(uint8_t *fb, int cx, int cy, const char *s, int px, int fn, int r, int g, int b)
{
    if (s_ft_face_id >= 0) wl_text(fb, cx, cy + 7 * px / 10, u8g2_font_logisoso28_tf, s, r, g, b, (uint16_t)px);
    else                   wl_text(fb, cx, cy + fn / 2, st_font(fn), s, r, g, b, 0);
}
/* How wide a string runs, counted in digit widths (a point or colon is about half). */
static float st_ndig(const char *s)
{
    float n = 0.0f;
    for (; *s; s++) n += (*s == '.' || *s == ':' || *s == ' ') ? 0.5f : 1.0f;
    return n;
}
/* Largest TTF height and u8g2 stand-in that keep `s` inside maxw pixels. The digit-count guess is only the starting point: letters such as W and
 * M are far wider than a digit, so the result is then checked against the measured width and shrunk until it really fits. */
static void st_fit(const char *s, int maxw, int hi_px, int hi_fn, int *px, int *fn)
{
    const float n = st_ndig(s) < 1.0f ? 1.0f : st_ndig(s);
    int p = (int)((float)maxw / (0.6f * n));
    if (p > hi_px) p = hi_px;
    if (p < 9) p = 9;
    static const int fns[4] = { 42, 28, 20, 16 };
    int f = 16;
    if (s_ft_face_id >= 0) {                                   /* TTF face: only the pixel height matters */
        while (p > 9 && st_text_w(s, p, 16) > maxw) p--;
    } else {                                                   /* built-in font: only the stand-in size matters */
        for (int i = 0; i < 4; i++) if (fns[i] <= hi_fn && st_text_w(s, p, fns[i]) <= maxw) { f = fns[i]; break; }
    }
    *px = p; *fn = f;
}

/* The eight compass points, per language (north, then clockwise). Latin-1 letters only. */
static const char *st_cardinal(const char *lang, float deg)
{
    static const char *en[8] = { "N", "NE", "E", "SE", "S", "SW", "W", "NW" };
    static const char *de[8] = { "N", "NO", "O", "SO", "S", "SW", "W", "NW" };
    static const char *fr[8] = { "N", "NE", "E", "SE", "S", "SO", "O", "NO" };   /* also es, it */
    static const char *pt[8] = { "N", "NE", "L", "SE", "S", "SO", "O", "NO" };
    static const char *nl[8] = { "N", "NO", "O", "ZO", "Z", "ZW", "W", "NW" };
    static const char *sv[8] = { "N", "NO", "O", "SO", "S", "SV", "V", "NV" };
    static const char *da[8] = { "N", "N\xc3\x98", "\xc3\x98", "S\xc3\x98", "S", "SV", "V", "NV" };   /* also no */
    static const char *fi[8] = { "P", "KO", "I", "KA", "E", "LO", "L", "LU" };
    const char **t = en;
    if (lang && lang[0]) {
        if      (!strcmp(lang, "de")) t = de;
        else if (!strcmp(lang, "fr") || !strcmp(lang, "es") || !strcmp(lang, "it")) t = fr;
        else if (!strcmp(lang, "pt")) t = pt;
        else if (!strcmp(lang, "nl")) t = nl;
        else if (!strcmp(lang, "sv")) t = sv;
        else if (!strcmp(lang, "no") || !strcmp(lang, "da")) t = da;
        else if (!strcmp(lang, "fi")) t = fi;
    }
    int i = (int)lroundf(deg / 45.0f) % 8;
    if (i < 0) i += 8;
    return t[i];
}
static const char *st_calm_word(const char *lang)
{
    if (lang && lang[0]) {
        if      (!strcmp(lang, "de")) return "Ruhe";
        else if (!strcmp(lang, "fr")) return "calme";
        else if (!strcmp(lang, "es") || !strcmp(lang, "it") || !strcmp(lang, "pt")) return "calma";
        else if (!strcmp(lang, "nl")) return "stil";
        else if (!strcmp(lang, "sv")) return "lugn";
        else if (!strcmp(lang, "no") || !strcmp(lang, "da")) return "stille";
        else if (!strcmp(lang, "fi")) return "tyyni";
        else if (!strcmp(lang, "pl")) return "cisza";
    }
    return "calm";
}

/* Resolve the Station units: `setting` is the config value ("follow" / "metric" / "us"), `wind_unit` the Wind units setting. */
static bool station_use_us(const char *setting, const char *wind_unit)
{
    if (setting && !strcmp(setting, "us"))     return true;
    if (setting && !strcmp(setting, "metric")) return false;
    return wind_unit && !strcmp(wind_unit, "mph");
}
static bool station_use_kpa(const char *setting) { return setting && !strcmp(setting, "kpa"); }
static const char *station_gust_unit(bool us, const char *wind_unit)
{
    if (us) return "mph";
    return (wind_unit && !strcmp(wind_unit, "m/s")) ? "m/s" : "km/h";
}

/* Everything the panel and the page show, already formatted. A field that is not available is left blank and its have_* false. */
typedef struct {
    bool have_p;    char p[10];     const char *punit;  int trend;
    bool have_dir;  bool calm;      const char *card;   float dir;
    bool have_gust; char gust[8];   const char *gunit;
    bool have_rain; char rain[10];  const char *runit;
} st_vals_t;

static void st_fill(st_vals_t *v, const weather_data_t *w, const char *lang, bool us, bool kpa, const char *wind_unit)
{
    memset(v, 0, sizeof(*v));
    v->punit = us ? "inHg" : (kpa ? "kPa" : "hPa");
    v->runit = us ? "in" : "mm";
    v->gunit = station_gust_unit(us, wind_unit);
    if (!w || !w->valid) return;
    if (w->pressure_hpa > 0.0f) {
        v->have_p = true; v->trend = w->pressure_trend;
        if (us)       snprintf(v->p, sizeof(v->p), "%.2f", (double)(w->pressure_hpa * 0.029530f));
        else if (kpa) snprintf(v->p, sizeof(v->p), "%.1f", (double)(w->pressure_hpa * 0.1f));
        else          snprintf(v->p, sizeof(v->p), "%d", (int)lroundf(w->pressure_hpa));
    }
    const float peak = w->wind_gust_kph > w->wind_kph ? w->wind_gust_kph : w->wind_kph;
    if (w->wind_dir_deg >= 0.0f) {
        v->have_dir = true; v->dir = w->wind_dir_deg;
        v->calm = (peak < 2.0f);
        v->card = v->calm ? st_calm_word(lang) : st_cardinal(lang, w->wind_dir_deg);
    }
    if (w->wind_gust_kph >= 0.0f && !(v->have_dir && v->calm)) {
        float g = w->wind_gust_kph;
        if (us) g *= 0.621371f; else if (!strcmp(v->gunit, "m/s")) g /= 3.6f;
        v->have_gust = true;
        snprintf(v->gust, sizeof(v->gust), "%d", (int)lroundf(g));
    }
    if (w->rain_today_mm >= 0.0f) {
        v->have_rain = true;
        if (us)                            snprintf(v->rain, sizeof(v->rain), "%.2f", (double)(w->rain_today_mm / 25.4f));
        else if (w->rain_today_mm < 10.0f) snprintf(v->rain, sizeof(v->rain), "%.1f", (double)w->rain_today_mm);
        else                               snprintf(v->rain, sizeof(v->rain), "%d", (int)lroundf(w->rain_today_mm));
    }
}

/* What the panel showed last: the inputs it was built from, then everything derived from them (formatted values, measured layout, and
 * whether the baked glyph maps match). Rebuilt only when an input changes, so a 20 Hz redraw does no float formatting, text measuring
 * or distance-field maths. */
typedef struct {
    bool    ready, valid, us, kpa, shadow, maps_valid;
    uint8_t shadow_size;
    int8_t  trend;
    int     face;
    float   p_hpa, dir, gust, wind, rain;
    char    lang[4], wind_unit[8];
    st_vals_t v;
    int     p_px, p_fn, u1_gx, u1_tw;
    int     c_px, c_fn;
    char    gline[16];
    int     g_gx, g_gw;
    int     r_px, r_fn, u3_gx, u3_tw;
} st_memo_t;
static st_memo_t s_st_memo;
static uint8_t  *s_st_map_ink = NULL, *s_st_map_sh = NULL;   /* PSRAM, 12.8 KB each, allocated on first use */

static void st_memo_update(st_memo_t *m, const weather_data_t *w, const char *lang, bool us, bool kpa, const char *wind_unit)
{
    const bool valid = (w && w->valid);
    const bool shadow = wl_shadow_on();
    const float p = valid ? w->pressure_hpa : -1.0f, d = valid ? w->wind_dir_deg : -1.0f, gu = valid ? w->wind_gust_kph : -1.0f;
    const float wi = valid ? w->wind_kph : 0.0f, ra = valid ? w->rain_today_mm : -1.0f;
    const int8_t tr = valid ? w->pressure_trend : 0;
    if (m->ready && m->valid == valid && m->us == us && m->kpa == kpa && m->shadow == shadow && m->shadow_size == s_wl_shadow_size &&
        m->trend == tr && m->face == s_ft_face_id && m->p_hpa == p && m->dir == d && m->gust == gu && m->wind == wi && m->rain == ra &&
        !strncmp(m->lang, lang ? lang : "", sizeof(m->lang) - 1) && !strncmp(m->wind_unit, wind_unit ? wind_unit : "", sizeof(m->wind_unit) - 1))
        return;

    m->ready = true; m->valid = valid; m->us = us; m->kpa = kpa; m->shadow = shadow; m->shadow_size = s_wl_shadow_size;
    m->trend = tr; m->face = s_ft_face_id; m->p_hpa = p; m->dir = d; m->gust = gu; m->wind = wi; m->rain = ra;
    snprintf(m->lang, sizeof(m->lang), "%.3s", lang ? lang : "");
    snprintf(m->wind_unit, sizeof(m->wind_unit), "%.7s", wind_unit ? wind_unit : "");
    m->maps_valid = false;

    st_fill(&m->v, w, lang, us, kpa, wind_unit);
    const st_vals_t *v = &m->v;
    st_fit(v->have_p ? v->p : "--", 74, 32, 28, &m->p_px, &m->p_fn);
    m->u1_tw = st_text_w(v->punit, 14, 16);
    m->u1_gx = 40 - (9 + 4 + m->u1_tw) / 2;
    {
        const char *c = v->have_dir ? v->card : "--";
        st_fit(c, v->calm ? 44 : 40, 26, 28, &m->c_px, &m->c_fn);   /* right of the compass ring (which ends at x=34), inside the 80 px tube */
        if (strlen(c) >= 4) { if (m->c_px > 20) m->c_px = 20; if (m->c_fn > 20) m->c_fn = 20; }
    }
    m->gline[0] = '\0'; m->g_gw = 0; m->g_gx = 40;
    if (v->have_gust) {
        snprintf(m->gline, sizeof(m->gline), "%s %s", v->gust, v->gunit);
        m->g_gw = st_text_w(m->gline, 15, 16);
        if (9 + 4 + m->g_gw > 78) {                       /* the unit would run off the tube: show the number alone */
            snprintf(m->gline, sizeof(m->gline), "%s", v->gust);
            m->g_gw = st_text_w(m->gline, 15, 16);
        }
        m->g_gx = 40 - (9 + 4 + m->g_gw) / 2;
    }
    st_fit(v->have_rain ? v->rain : "--", 74, 30, 28, &m->r_px, &m->r_fn);
    m->u3_tw = st_text_w(v->runit, 14, 16);
    m->u3_gx = 40 - (8 + 4 + m->u3_tw) / 2;
}

/* The four glyphs at their panel positions, in one colour (the baking passes and the no-memory fallback share this). */
#define ST_PANEL_GLYPHS(sfx, m, r, g, b) do { \
        if ((m)->v.have_p)    st_trend##sfx(fb, (float)(m)->u1_gx + 4.5f, 44.0f, 4.5f, (m)->v.trend, r, g, b); \
        st_compass##sfx(fb, 21.0f, 74.0f, 13.0f, (m)->v.have_dir ? (m)->v.dir : -1.0f, (m)->v.calm, r, g, b); \
        if ((m)->v.have_gust) st_gust##sfx(fb, (float)(m)->g_gx + 4.5f, 97.0f, 4.5f, r, g, b); \
        if ((m)->v.have_rain) st_drop##sfx(fb, (float)(m)->u3_gx + 4.0f, 150.0f, 6.5f, r, g, b); \
    } while (0)

static void wl_station_panel(uint8_t *fb, const char *lang, const char *setting, const char *wind_unit, int fg_r, int fg_g, int fg_b)
{
    const bool us = station_use_us(setting, wind_unit);
    st_memo_t *m = &s_st_memo;
    st_memo_update(m, weather_get(), lang, us, station_use_kpa(setting), wind_unit);
    const st_vals_t *v = &m->v;
    const char *p = v->have_p ? v->p : "--", *rain = v->have_rain ? v->rain : "--";

    if (s_wl_dm_active) {
        /* DotMatrix: three rows of dot text on one shared pitch; the trend arrow sits left of the pressure, the compass is its letters. */
        char row2[16];
        if (!v->have_dir)       snprintf(row2, sizeof(row2), "--");
        else if (v->have_gust)  snprintf(row2, sizeof(row2), "%s %s", v->card, v->gust);
        else                    snprintf(row2, sizeof(row2), "%s", v->card);
        int cell = dm_fit_cell(p);
        if (dm_fit_cell(row2) < cell) cell = dm_fit_cell(row2);
        if (dm_fit_cell(rain) < cell) cell = dm_fit_cell(rain);
        memset(fb, 0, (size_t)LCD_WIDTH * LCD_HEIGHT * 2);
        dm_paint_grid_bg(fb, cell, 1, s_dm_off_r, s_dm_off_g, s_dm_off_b);
        const bool arrow = v->have_p && v->trend != 0;
        dm_draw_text_p_on(fb, arrow ? 46 : 40, 27, p, cell, s_dm_on_r, s_dm_on_g, s_dm_on_b);
        if (arrow)
            dm_draw_glyph_on_scaled(fb, 8, 27, v->trend > 0 ? DM_CP_ARROW_UP : DM_CP_ARROW_DOWN, 1, 1, 1, true, s_dm_on_r, s_dm_on_g, s_dm_on_b);
        dm_draw_text_p_on(fb, 40, 80, row2, cell, s_dm_on_r, s_dm_on_g, s_dm_on_b);
        dm_draw_text_p_on(fb, 40, 133, rain, cell, s_dm_on_r, s_dm_on_g, s_dm_on_b);
        return;
    }

    /* Hairlines between the zones. */
    for (int y = 54; y <= 108; y += 54)
        for (int x = 10; x < 70; x++) wl_blend_px(fb + (y * LCD_WIDTH + x) * 2, fg_r, fg_g, fg_b, 60);

    /* Glyphs: baked into two coverage maps (shadow, ink) when the data changes, blended from them every frame. */
    const size_t map_bytes = (size_t)LCD_WIDTH * LCD_HEIGHT;
    if (!s_st_map_ink) s_st_map_ink = (uint8_t *)heap_caps_malloc(map_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_st_map_sh)  s_st_map_sh  = (uint8_t *)heap_caps_malloc(map_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_st_map_ink && s_st_map_sh) {
        if (!m->maps_valid) {
            memset(s_st_map_ink, 0, map_bytes);
            memset(s_st_map_sh, 0, map_bytes);
            if (m->shadow) {
                s_st_target = s_st_map_sh;
                st_shadow_begin();
                ST_PANEL_GLYPHS(_raw, m, 0, 0, 0);
                st_shadow_end();
            }
            s_st_target = s_st_map_ink;
            s_st_skip_tick = true;
            ST_PANEL_GLYPHS(_raw, m, 0, 0, 0);
            s_st_skip_tick = false;
            s_st_target = NULL;
            m->maps_valid = true;
        }
        if (m->shadow) {
            const uint8_t *sh = s_st_map_sh;
            for (size_t i = 0; i < map_bytes; i++) if (sh[i]) wl_blend_px(fb + i * 2, s_wl_shadow_r, s_wl_shadow_g, s_wl_shadow_b, sh[i]);
        }
        const uint8_t *ink = s_st_map_ink;
        for (size_t i = 0; i < map_bytes; i++) if (ink[i]) wl_blend_px(fb + i * 2, fg_r, fg_g, fg_b, ink[i]);
        st_line(fb, 21.0f, 74.0f - 13.0f - 13.0f * 0.14f, 21.0f, 74.0f - 13.0f + 13.0f * 0.2f, 13.0f * 0.09f + 0.8f, 235, 55, 55);   /* red north tick */
    } else {
        ST_PANEL_GLYPHS(, m, fg_r, fg_g, fg_b);           /* no memory for the maps: draw directly (slow, but correct) */
    }

    /* Text, from the memoised strings and layout. */
    st_text(fb, 40, 18, p, m->p_px, m->p_fn, fg_r, fg_g, fg_b);
    st_text(fb, m->u1_gx + 9 + 4 + m->u1_tw / 2, 44, v->punit, 14, 16, fg_r, fg_g, fg_b);
    st_text(fb, 57, 74, v->have_dir ? v->card : "--", m->c_px, m->c_fn, fg_r, fg_g, fg_b);
    if (v->have_gust) st_text(fb, m->g_gx + 9 + 4 + m->g_gw / 2, 97, m->gline, 15, 16, fg_r, fg_g, fg_b);
    st_text(fb, 40, 123, rain, m->r_px, m->r_fn, fg_r, fg_g, fg_b);
    st_text(fb, m->u3_gx + 8 + 4 + m->u3_tw / 2, 150, v->runit, 14, 16, fg_r, fg_g, fg_b);
}

/* ── Energy panel: grid balance, solar and battery, one zone per source that is pushed ────────────────────────────────────────────
 * Shared by the WeatherLive / Custom info panel (baked glyph maps, like the Station panel) and the six-tube flow page (drawn directly: it only
 * redraws when the data changes). Sources that were never pushed are left out; a stale one reads "--". */
/* A filled rectangle from its own distance field. (Two triangles leave a faint diagonal seam where their anti-aliased edges meet.) */
static float st_sd_box(float x, float y, const float *p)
{
    const float dx = fmaxf(p[0] - x, x - p[2]), dy = fmaxf(p[1] - y, y - p[3]);
    return hypotf(fmaxf(dx, 0.0f), fmaxf(dy, 0.0f)) + fminf(fmaxf(dx, dy), 0.0f);
}
static void st_rect_fill(uint8_t *fb, float x0, float y0, float x1, float y1, int r, int g, int b)
{
    const float p[4] = { x0, y0, x1, y1 };
    st_shape(fb, st_sd_box, p, (int)x0 - 1, (int)y0 - 1, (int)x1 + 1, (int)y1 + 1, r, g, b, 255);
}
static void en_sun_raw(uint8_t *fb, float cx, float cy, float rad, int r, int g, int b)
{
    st_disc(fb, cx, cy, rad * 0.5f, r, g, b);
    for (int k = 0; k < 8; k++) {
        const float a = (float)k * 0.785398f;
        st_line(fb, cx + cosf(a) * rad * 0.72f, cy + sinf(a) * rad * 0.72f, cx + cosf(a) * rad, cy + sinf(a) * rad, rad * 0.16f + 0.8f, r, g, b);
    }
}
static void en_pylon_raw(uint8_t *fb, float cx, float cy, float s, int r, int g, int b)
{
    const float w = s * 0.13f + 0.7f;
    st_line(fb, cx - s * 0.55f, cy + s, cx, cy - s, w, r, g, b);
    st_line(fb, cx, cy - s, cx + s * 0.55f, cy + s, w, r, g, b);
    st_line(fb, cx - s * 0.72f, cy - s * 0.35f, cx + s * 0.72f, cy - s * 0.35f, w, r, g, b);
    st_line(fb, cx - s * 0.5f, cy + s * 0.25f, cx + s * 0.5f, cy + s * 0.25f, w, r, g, b);
    st_line(fb, cx - s * 0.55f, cy + s, cx + s * 0.5f, cy + s * 0.25f, w * 0.8f, r, g, b);
    st_line(fb, cx + s * 0.55f, cy + s, cx - s * 0.5f, cy + s * 0.25f, w * 0.8f, r, g, b);
}
static void en_house_raw(uint8_t *fb, float cx, float cy, float s, int r, int g, int b)
{
    st_tri(fb, cx - s, cy - s * 0.05f, cx, cy - s, cx + s, cy - s * 0.05f, r, g, b);
    st_rect_fill(fb, cx - s * 0.72f, cy - s * 0.2f, cx + s * 0.72f, cy + s * 0.85f, r, g, b);   /* starts inside the roof so the two merge */
}
/* Battery outline with a fill of `pct` percent; horizontal (terminal on the right) or upright (terminal on top). */
static void en_battery_raw(uint8_t *fb, float cx, float cy, float w, float h, int pct, bool horiz, int fr, int fg_, int fb_, int r, int g, int b)
{
    const float x0 = cx - w / 2, x1 = cx + w / 2, y0 = cy - h / 2, y1 = cy + h / 2, t = (horiz ? h : w) * 0.16f + 0.5f;
    st_line(fb, x0, y0, x1, y0, t, r, g, b); st_line(fb, x0, y1, x1, y1, t, r, g, b);
    st_line(fb, x0, y0, x0, y1, t, r, g, b); st_line(fb, x1, y0, x1, y1, t, r, g, b);
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    if (horiz) {
        st_rect_fill(fb, x1, cy - h * 0.22f, x1 + 2.0f, cy + h * 0.22f, r, g, b);
        const float fw = (x1 - x0 - 2.6f) * (float)pct / 100.0f;
        if (fw > 0.5f) st_rect_fill(fb, x0 + 1.3f, y0 + 1.3f, x0 + 1.3f + fw, y1 - 1.3f, fr, fg_, fb_);
    } else {
        st_rect_fill(fb, cx - w * 0.22f, y0 - 2.4f, cx + w * 0.22f, y0, r, g, b);
        const float fh = (y1 - y0 - 2.6f) * (float)pct / 100.0f;
        if (fh > 0.5f) st_rect_fill(fb, x0 + 1.3f, y1 - 1.3f - fh, x1 - 1.3f, y1 - 1.3f, fr, fg_, fb_);
    }
}
static void en_harrow_raw(uint8_t *fb, float cx, float cy, float len, float thick, int dir, int r, int g, int b)
{
    const float x0 = cx - (float)dir * len / 2, x1 = cx + (float)dir * len / 2, head = thick * 1.9f > 7.0f ? thick * 1.9f : 7.0f;
    st_line(fb, x0, cy, x1 - (float)dir * head * 0.6f, cy, thick, r, g, b);
    st_tri(fb, x1, cy, x1 - (float)dir * head, cy - head * 0.75f, x1 - (float)dir * head, cy + head * 0.75f, r, g, b);
}

static const uint8_t EN_GREEN[3] = { 95, 218, 130 }, EN_RED[3] = { 255, 108, 88 }, EN_AMBER[3] = { 255, 196, 72 }, EN_DIM[3] = { 150, 158, 176 };

typedef struct {
    uint8_t n, kind[3];            /* zones in order; kind 0 = grid, 1 = solar, 2 = battery */
    char    val[3][8];
    uint8_t vcol[3];               /* value colour: 0 font, 1 green, 2 red, 3 dim */
    int8_t  dir[3];                /* grid: +1 export, -1 import; solar: unused; battery: +1 charging, -1 discharging */
    bool    on[3];                 /* solar producing */
    uint8_t pct;                   /* battery level */
    char    bw[8];                 /* battery power, kW */
    int8_t  bdir;
    uint8_t fg[3];                 /* font colour the bake used */
    bool    shadow; uint8_t shadow_size; int face;
} en_vals_t;

static void en_kw(char *out, size_t n, float w)
{
    const float v = fabsf(w) / 1000.0f;
    if (v < 9.95f) snprintf(out, n, "%.1f", (double)v); else snprintf(out, n, "%d", (int)lroundf(v));
}
static void en_fill(en_vals_t *v, const energy_data_t *e, bool show_solar, bool show_batt, int fg_r, int fg_g, int fg_b)
{
    memset(v, 0, sizeof(*v));
    v->fg[0] = (uint8_t)fg_r; v->fg[1] = (uint8_t)fg_g; v->fg[2] = (uint8_t)fg_b;
    v->shadow = wl_shadow_on(); v->shadow_size = s_wl_shadow_size; v->face = s_ft_face_id;
    if (e->has_grid) {
        const int i = v->n++; v->kind[i] = 0;
        if (e->stale_grid) { snprintf(v->val[i], sizeof(v->val[i]), "--"); v->vcol[i] = 3; }
        else {
            en_kw(v->val[i], sizeof(v->val[i]), e->grid_w);
            v->dir[i] = e->grid_w < -50.0f ? 1 : (e->grid_w > 50.0f ? -1 : 0);
            v->vcol[i] = e->grid_w < -50.0f ? 1 : (e->grid_w > 50.0f ? 2 : 0);
        }
    }
    if (e->has_solar && show_solar) {
        const int i = v->n++; v->kind[i] = 1;
        if (e->stale_solar) { snprintf(v->val[i], sizeof(v->val[i]), "--"); v->vcol[i] = 3; }
        else { en_kw(v->val[i], sizeof(v->val[i]), e->solar_w); v->on[i] = e->solar_w > 50.0f; v->vcol[i] = v->on[i] ? 0 : 3; }
    }
    if (e->has_batt && show_batt) {
        const int i = v->n++; v->kind[i] = 2;
        if (e->stale_batt) { snprintf(v->val[i], sizeof(v->val[i]), "--"); v->vcol[i] = 3; }
        else {
            snprintf(v->val[i], sizeof(v->val[i]), "%d%%", (int)lroundf(e->batt_pct));
            v->pct = (uint8_t)lroundf(e->batt_pct);
            if (e->has_batt_w && fabsf(e->batt_w) > 50.0f) { v->bdir = e->batt_w > 0 ? 1 : -1; en_kw(v->bw, sizeof(v->bw), e->batt_w); }
        }
    }
}
static void en_set_col(int code, const en_vals_t *v, int *r, int *g, int *b)
{
    const uint8_t *c = code == 1 ? EN_GREEN : code == 2 ? EN_RED : code == 3 ? EN_DIM : v->fg;
    *r = c[0]; *g = c[1]; *b = c[2];
}
static void en_battery_col(int pct, int *r, int *g, int *b)
{
    const uint8_t *c = pct > 30 ? EN_GREEN : (pct > 15 ? EN_AMBER : EN_RED);
    *r = c[0]; *g = c[1]; *b = c[2];
}

/* Zone geometry. n = 3: three compact zones; n = 2: two half-height zones; n = 1: one full-height zone (bigger icon and number). */
typedef struct { float icon_x, icon_y, icon_s, tri_x, tri_y, val_x, val_y, cap_x, cap_y; int val_px, val_fn, val_maxw; } en_geo_t;
static en_geo_t en_geo(const en_vals_t *v, int i)
{
    const int n = v->n, kind = v->kind[i];
    en_geo_t g = {0};
    const float y0 = (n == 3) ? 0.0f : (n == 2 ? (float)i * 80.0f : 0.0f);
    if (n == 3) {
        if (kind == 0)      g = (en_geo_t){ 17, 44, 6.5f, 30, 44, 40, 18, 52, 44, 32, 28, 74 };
        else if (kind == 1) g = (en_geo_t){ 21, 76, 11, 0, 0, 57, 74, 57, 97, 32, 28, 40 };
        else                g = (en_geo_t){ 20, 150, 11, 39, 150, 40, 123, 58, 150, 32, 28, 74 };
    } else if (n == 2) {
        if (kind == 0)      g = (en_geo_t){ 17, y0 + 30, 8, 17, y0 + 55, 54, y0 + 34, 54, y0 + 62, 32, 28, 40 };
        else if (kind == 1) g = (en_geo_t){ 18, y0 + 36, 11, 0, 0, 56, y0 + 34, 56, y0 + 62, 32, 28, 40 };
        else                g = (en_geo_t){ 40, y0 + 14, 12, 20, y0 + 68, 40, y0 + 42, 52, y0 + 68, 32, 28, 74 };
    } else {
        if (kind == 0)      g = (en_geo_t){ 40, 34, 20, 22, 134, 40, 92, 50, 134, 48, 42, 74 };
        else if (kind == 1) g = (en_geo_t){ 40, 34, 20, 0, 0, 40, 92, 40, 134, 48, 42, 74 };
        else                g = (en_geo_t){ 40, 34, 20, 20, 134, 40, 92, 52, 134, 48, 42, 74 };
    }
    return g;
}

/* All glyphs of the panel, in the colours of the font (or, with `sh`, the shadow colour for the shadow pass). */
static void en_glyphs(uint8_t *fb, const en_vals_t *v, bool sh)
{
    for (int i = 0; i < v->n; i++) {
        const en_geo_t g = en_geo(v, i);
        const int kind = v->kind[i];
        int fr, fgc, fbc, vr, vg, vb;
        en_set_col(0, v, &fr, &fgc, &fbc);
        en_set_col(v->vcol[i], v, &vr, &vg, &vb);
        if (sh) { fr = s_wl_shadow_r; fgc = s_wl_shadow_g; fbc = s_wl_shadow_b; vr = fr; vg = fgc; vb = fbc; }
        if (kind == 0) {
            en_pylon_raw(fb, g.icon_x, g.icon_y, g.icon_s, fr, fgc, fbc);
            if (v->dir[i]) {
                const float s = v->n == 1 ? 6.0f : (v->n == 2 ? 4.5f : 4.2f), cx = g.tri_x, cy = g.tri_y;
                const bool up = v->dir[i] > 0;
                if (up) st_tri(fb, cx - s, cy + s * 0.85f, cx + s, cy + s * 0.85f, cx, cy - s * 0.85f, vr, vg, vb);
                else    st_tri(fb, cx - s, cy - s * 0.85f, cx + s, cy - s * 0.85f, cx, cy + s * 0.85f, vr, vg, vb);
            }
        } else if (kind == 1) {
            if (sh) en_sun_raw(fb, g.icon_x, g.icon_y, g.icon_s, fr, fgc, fbc);
            else    en_sun_raw(fb, g.icon_x, g.icon_y, g.icon_s, v->on[i] ? EN_AMBER[0] : EN_DIM[0], v->on[i] ? EN_AMBER[1] : EN_DIM[1], v->on[i] ? EN_AMBER[2] : EN_DIM[2]);
        } else {
            int pr, pg, pb;
            en_battery_col(v->pct, &pr, &pg, &pb);
            if (sh) { pr = fr; pg = fgc; pb = fbc; }
            const bool upright = (v->n == 1);
            if (v->n == 3)      en_battery_raw(fb, g.icon_x, g.icon_y, 22, 11, v->pct, true, pr, pg, pb, fr, fgc, fbc);
            else if (v->n == 2) en_battery_raw(fb, g.icon_x, g.icon_y, 26, 12, v->pct, true, pr, pg, pb, fr, fgc, fbc);
            else                en_battery_raw(fb, g.icon_x, g.icon_y, 26, 40, v->pct, !upright, pr, pg, pb, fr, fgc, fbc);
            if (v->bdir) {
                const float s = v->n == 1 ? 5.0f : 4.0f, cx = g.tri_x, cy = g.tri_y;
                int ar, ag, ab;
                const uint8_t *c = v->bdir > 0 ? EN_GREEN : EN_AMBER;
                ar = sh ? fr : c[0]; ag = sh ? fgc : c[1]; ab = sh ? fbc : c[2];
                if (v->bdir > 0) st_tri(fb, cx - s, cy + s * 0.85f, cx + s, cy + s * 0.85f, cx, cy - s * 0.85f, ar, ag, ab);
                else             st_tri(fb, cx - s, cy - s * 0.85f, cx + s, cy - s * 0.85f, cx, cy + s * 0.85f, ar, ag, ab);
            }
        }
    }
}
static void en_shadowed_glyphs(uint8_t *fb, const en_vals_t *v)
{
    if (v->shadow) { st_shadow_begin(); en_glyphs(fb, v, true); st_shadow_end(); }
    en_glyphs(fb, v, false);
}

static en_vals_t s_en_memo;
static bool      s_en_memo_ok;
static uint8_t   s_en_pal[8][3];
static uint8_t  *s_en_cov = NULL, *s_en_col = NULL, *s_en_sh = NULL;   /* PSRAM, 12.8 KB each, allocated on first use */
static bool      s_en_maps_ok;
static uint32_t  s_en_last_pal_n;

static void wl_energy_panel(uint8_t *fb, bool show_solar, bool show_batt, int fg_r, int fg_g, int fg_b)
{
    energy_data_t e;
    energy_get_copy(&e);
    en_vals_t v;
    en_fill(&v, &e, show_solar, show_batt, fg_r, fg_g, fg_b);
    if (!s_en_memo_ok || memcmp(&v, &s_en_memo, sizeof(v)) != 0) { s_en_memo = v; s_en_memo_ok = true; s_en_maps_ok = false; }
    const en_vals_t *m = &s_en_memo;

    if (s_wl_dm_active) {
        memset(fb, 0, (size_t)LCD_WIDTH * LCD_HEIGHT * 2);
        char rows[3][12]; int ny = m->n ? m->n : 1;
        if (!m->n) snprintf(rows[0], sizeof(rows[0]), "--");
        for (int i = 0; i < m->n; i++) snprintf(rows[i], sizeof(rows[i]), "%c %.7s", m->kind[i] == 0 ? 'G' : (m->kind[i] == 1 ? 'S' : 'B'), m->val[i]);
        int cell = dm_fit_cell(rows[0]);
        for (int i = 1; i < ny; i++) if (dm_fit_cell(rows[i]) < cell) cell = dm_fit_cell(rows[i]);
        dm_paint_grid_bg(fb, cell, 1, s_dm_off_r, s_dm_off_g, s_dm_off_b);
        for (int i = 0; i < ny; i++) dm_draw_text_p_on(fb, 40, (int)(160.0f * ((float)i + 0.5f) / (float)ny), rows[i], cell, s_dm_on_r, s_dm_on_g, s_dm_on_b);
        return;
    }
    if (!m->n) { st_text(fb, 40, 80, "--", 28, 28, EN_DIM[0], EN_DIM[1], EN_DIM[2]); return; }

    if (m->n > 1)
        for (int i = 1; i < m->n; i++) {
            const int y = (m->n == 3) ? (i == 1 ? 54 : 108) : 80;
            for (int x = 10; x < 70; x++) wl_blend_px(fb + (y * LCD_WIDTH + x) * 2, fg_r, fg_g, fg_b, 60);
        }

    /* Glyphs: baked into coverage + colour-index + shadow maps when the data changes, blended from them every frame. */
    const size_t mb = (size_t)LCD_WIDTH * LCD_HEIGHT;
    if (!s_en_cov) s_en_cov = (uint8_t *)heap_caps_malloc(mb, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_en_col) s_en_col = (uint8_t *)heap_caps_malloc(mb, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_en_sh)  s_en_sh  = (uint8_t *)heap_caps_malloc(mb, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_en_cov && s_en_col && s_en_sh) {
        if (!s_en_maps_ok) {
            memset(s_en_cov, 0, mb); memset(s_en_col, 0, mb); memset(s_en_sh, 0, mb);
            if (m->shadow) {
                s_st_target = s_en_sh; s_st_target_col = NULL;
                st_shadow_begin(); en_glyphs(fb, m, true); st_shadow_end();
            }
            s_st_pal_n = 0;
            s_st_target = s_en_cov; s_st_target_col = s_en_col;
            en_glyphs(fb, m, false);
            s_st_target = NULL; s_st_target_col = NULL;
            memcpy(s_en_pal, s_st_pal, sizeof(s_en_pal));
            s_en_last_pal_n = (uint32_t)s_st_pal_n;
            s_en_maps_ok = true;
        }
        if (m->shadow)
            for (size_t i = 0; i < mb; i++) if (s_en_sh[i]) wl_blend_px(fb + i * 2, s_wl_shadow_r, s_wl_shadow_g, s_wl_shadow_b, s_en_sh[i]);
        for (size_t i = 0; i < mb; i++)
            if (s_en_cov[i]) { const uint8_t *c = s_en_pal[s_en_col[i] & 7]; wl_blend_px(fb + i * 2, c[0], c[1], c[2], s_en_cov[i]); }
    } else {
        en_shadowed_glyphs(fb, m);                           /* no memory for the maps: draw directly (slow, but correct) */
    }

    /* Text, per frame. */
    for (int i = 0; i < m->n; i++) {
        const en_geo_t g = en_geo(m, i);
        int vr, vg, vb, px, fn;
        en_set_col(m->vcol[i], m, &vr, &vg, &vb);
        st_fit(m->val[i], g.val_maxw, g.val_px, g.val_fn, &px, &fn);
        st_text(fb, (int)g.val_x, (int)g.val_y, m->val[i], px, fn, vr, vg, vb);
        if (m->kind[i] != 2) {
            st_text(fb, (int)g.cap_x, (int)g.cap_y, "kW", 14, 16, fg_r, fg_g, fg_b);
        } else if (m->bdir) {
            st_text(fb, (int)g.cap_x, (int)g.cap_y, m->bw, 14, 16, fg_r, fg_g, fg_b);
        }
    }
}

/* Drawing helpers shared by the six-tube outlook page (render_weather_outlook) and the tube 5/6 outlook panel (wl_outlook_panel). */
#define OUTLOOK_TOP      54   /* chart row of 4 mm/h (the peak pill sits 21 rows above it) */
#define OUTLOOK_YMAX     135  /* chart row of a dry hour (the baseline sits right under it) */

static inline void ol_px(uint8_t *fb, int x, int y, int r, int g, int b)
{
    if (x < 0 || x >= LCD_WIDTH || y < 0 || y >= LCD_HEIGHT) return;
    const uint16_t c = (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
    uint8_t *px = fb + ((size_t)y * LCD_WIDTH + (size_t)x) * 2;
    px[0] = (uint8_t)(c >> 8);
    px[1] = (uint8_t)(c & 0xFF);
}

/* Blend over what is already there (the sky or theme background), alpha 0..255. */
static void ol_mix(uint8_t *fb, int x, int y, int r, int g, int b, int a)
{
    if (x < 0 || x >= LCD_WIDTH || y < 0 || y >= LCD_HEIGHT) return;
    wl_blend_px(fb + ((size_t)y * LCD_WIDTH + (size_t)x) * 2, r, g, b, a);
}

static void ol_dot(uint8_t *fb, int cx, int cy, int r, int g, int b)
{
    for (int dy = -3; dy <= 3; dy++)
        for (int dx = -3; dx <= 3; dx++)
            if (dx * dx + dy * dy <= 10) ol_px(fb, cx + dx, cy + dy, r, g, b);
}

/* 5x7 pixel glyphs for the peak pill and the hour labels: digits, '.', and the letters m n o w a p h. Too small for any of the real fonts, and the same on every theme. */
static const uint8_t ol_glyph[18][7] = {
    {0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}, {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E}, {0x0E,0x11,0x01,0x02,0x04,0x08,0x1F},
    {0x1E,0x01,0x01,0x0E,0x01,0x01,0x1E}, {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}, {0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E},
    {0x06,0x08,0x10,0x1E,0x11,0x11,0x0E}, {0x1F,0x01,0x02,0x04,0x08,0x08,0x08}, {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E},
    {0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C}, {0,0,0,0,0,0,0x10},                   {0,0,0x1A,0x15,0x15,0x15,0x15},
    {0,0,0x16,0x19,0x11,0x11,0x11},       {0,0,0x0E,0x11,0x11,0x11,0x0E},       {0,0,0x11,0x11,0x15,0x15,0x0A},   /* n o w */
    {0,0,0x0E,0x01,0x0F,0x11,0x0F},       {0,0,0x1E,0x11,0x11,0x1E,0x10},       {0x10,0x10,0x16,0x19,0x11,0x11,0x11},   /* a p h */
};

static int ol_tiny_idx(char ch)
{
    if (ch >= '0' && ch <= '9') return ch - '0';
    switch (ch) { case '.': return 10; case 'm': return 11; case 'n': return 12; case 'o': return 13; case 'w': return 14;
                  case 'a': return 15; case 'p': return 16; case 'h': return 17; default: return -1; }
}

/* The pixel font is drawn 25 % larger: every source pixel covers OL_S(n+1) - OL_S(n) output pixels (one or two), so the 5x7 glyph comes out
 * 6x9 and the strokes keep their shape. */
#define OL_S(v) (((v) * 5 + 2) / 4)

static int ol_tiny_width(const char *s)   /* scaled width in pixels */
{
    int w = 0;
    for (; *s; s++) w += (*s == '.' ? 1 : *s == ' ' ? 2 : 5) + 1;
    return w > 0 ? OL_S(w - 1) : 0;
}

static void ol_tiny(uint8_t *fb, int x, int y, const char *s, int r, int g, int b)
{
    int xu = 0;   /* cursor in unscaled pixels */
    for (; *s; s++) {
        const int gi = ol_tiny_idx(*s);
        const int gw = (*s == '.') ? 1 : 5;
        if (gi >= 0)
            for (int row = 0; row < 7; row++)
                for (int col = 0; col < gw; col++) {
                    if (!(ol_glyph[gi][row] & (gw == 1 ? 0x10 : (0x10 >> col)))) continue;
                    for (int py = OL_S(row); py < OL_S(row + 1); py++)
                        for (int px = OL_S(xu + col); px < OL_S(xu + col + 1); px++) ol_px(fb, x + px, y + py, r, g, b);
                }
        xu += (*s == ' ' ? 2 : gw) + 1;
    }
}

/* Filled rounded rectangle, corners cut 2 px on the outer row and 1 px on the next. */
static void ol_pill(uint8_t *fb, int x, int y, int w, int h, int r, int g, int b)
{
    for (int row = 0; row < h; row++) {
        const int edge = (row == 0 || row == h - 1) ? 2 : (row == 1 || row == h - 2) ? 1 : 0;
        for (int col = edge; col < w - edge; col++) ol_px(fb, x + col, y + row, r, g, b);
    }
}

/* Row of the curve at chart column x (0..479): flat before the first and after the last hour, spline in between. */
static float ol_curve(const float *yv, int x)
{
    if (x <= 10)  return yv[0];
    if (x >= 470) return yv[23];
    const float f = (float)(x - 10) / 20.0f;
    const int i = (int)f;
    const float t = f - (float)i;
    const float p0 = yv[i > 0 ? i - 1 : 0], p1 = yv[i], p2 = yv[i + 1], p3 = yv[i + 2 < 24 ? i + 2 : 23];
    return 0.5f * (2.0f * p1 + (p2 - p0) * t + (2.0f * p0 - 5.0f * p1 + 4.0f * p2 - p3) * t * t + (3.0f * (p1 - p2) + p3 - p0) * t * t * t);
}

static void outlook_rect(uint8_t *fb, int x0, int y0, int w, int h, uint16_t c)
{
    for (int y = y0; y < y0 + h; y++) {
        if (y < 0 || y >= LCD_HEIGHT) continue;
        for (int x = x0; x < x0 + w; x++) {
            if (x < 0 || x >= LCD_WIDTH) continue;
            uint8_t *px = fb + ((size_t)y * LCD_WIDTH + (size_t)x) * 2;
            px[0] = (uint8_t)(c >> 8);
            px[1] = (uint8_t)(c & 0xFF);
        }
    }
}

/* accent per kind: [light background][snow] */
static const uint8_t ol_acc_pal[2][2][3] = { { {70, 185, 255}, {190, 235, 255} }, { {5, 60, 150}, {15, 95, 150} } };

/* ── Shared by the six-tube page and the tube 5/6 panel: the curve, the guides, the peak marker and the time pills ───────────────────── */

/* The curve column by column: its row at each column (one extra for the last column's step) and whether that hour is snow. */
typedef struct { uint8_t y[LCD_WIDTH + 1]; bool snow[LCD_WIDTH]; } ol_cols_t;

static uint8_t ol_row(float y, int top, int ymax)
{
    if (y < (float)top)  y = (float)top;
    if (y > (float)ymax) y = (float)ymax;
    return (uint8_t)(y + 0.5f);
}

/* Fill under the curve (strongest at the top row, fading to the floor) and the line along it, over columns [x0, x1). The fill's opacity
 * only depends on the row, so it is worked out once, and each column then blends straight down its own bytes. */
static void ol_curve_fill(uint8_t *fb, const ol_cols_t *cols, int x0, int x1, int top, int ymax, bool light)
{
    const int a_top = light ? 170 : 192, a_bot = light ? 25 : 26;
    uint8_t arow[LCD_HEIGHT];
    for (int y = top; y <= ymax; y++) arow[y] = (uint8_t)(a_top - (a_top - a_bot) * (y - top) / (ymax - top));
    for (int x = x0; x < x1; x++) {
        const uint8_t *acc = ol_acc_pal[light][cols->snow[x]];
        const int ar = acc[0], ag = acc[1], ab = acc[2];
        const int ya = cols->y[x], yb = cols->y[x + 1];
        uint8_t *px = fb + ((size_t)ya * LCD_WIDTH + (size_t)x) * 2;
        for (int y = ya; y <= ymax; y++, px += LCD_WIDTH * 2) wl_blend_px(px, ar, ag, ab, arow[y]);
        const int lo = ya < yb ? ya : yb, hi = ya < yb ? yb : ya;   /* the line covers the whole step to the next column */
        for (int y = lo; y <= hi + 1 && y <= ymax + 1; y++) {
            if (light) ol_px(fb, x, y, ar * 7 / 10, ag * 7 / 10, ab * 7 / 10);
            else       ol_px(fb, x, y, ar + (255 - ar) * 35 / 100, ag + (255 - ag) * 35 / 100, ab);
        }
    }
}

/* A dotted horizontal guide: dashes of `len` px every `step` px from x0 to x1. */
static void ol_guide(uint8_t *fb, int y, int x0, int x1, int step, int len, int r, int g, int b)
{
    for (int x = x0; x < x1; x += step)
        for (int dx = 0; dx < len; dx++) ol_mix(fb, x + dx, y, r, g, b, 55);
}

/* The heaviest hour: a dot on the curve and a pill above it with the amount, kept inside the tube. The pill's text goes with its fill
 * (navy on the light one, white on the dark one), not with the page's ink. */
static void ol_peak(uint8_t *fb, int px, int py, float mm, bool snow, bool light, int ink_r, int ink_g, int ink_b)
{
    ol_dot(fb, px, py, ink_r, ink_g, ink_b);
    char pl[12];
    const unsigned mm10 = (unsigned)(mm * 10.0f + 0.5f);
    if (mm10 >= 100u) snprintf(pl, sizeof(pl), "%u mm", (mm10 / 10u) % 1000u);
    else              snprintf(pl, sizeof(pl), "%u.%u mm", (mm10 / 10u) % 10u, mm10 % 10u);
    const int pw = ol_tiny_width(pl) + 12, ph = 16;
    int pxl = px - pw / 2;
    if (pxl < 2) pxl = 2;
    if (pxl > LCD_WIDTH - 2 - pw) pxl = LCD_WIDTH - 2 - pw;
    const int pyt = py - 5 - ph;
    const uint8_t *acc = ol_acc_pal[light][snow];
    ol_pill(fb, pxl, pyt, pw, ph, acc[0], acc[1], acc[2]);
    if (light) ol_pill(fb, pxl + 1, pyt + 1, pw - 2, ph - 2, 244, 248, 255);
    else       ol_pill(fb, pxl + 1, pyt + 1, pw - 2, ph - 2, 20, 30, 52);
    ol_tiny(fb, pxl + 6, pyt + 3, pl, light ? 10 : 245, light ? 25 : 248, light ? 55 : 255);
}

/* A time label: white pill with black text on a light background, black pill with white text on a dark one. */
static int ol_time_pill_w(const char *text) { return ol_tiny_width(text) + 12; }
static void ol_time_pill(uint8_t *fb, int lx, int ly, const char *text, bool light)
{
    ol_pill(fb, lx, ly, ol_time_pill_w(text), 16, light ? 250 : 0, light ? 250 : 0, light ? 250 : 0);
    ol_tiny(fb, lx + 6, ly + 3, text, light ? 0 : 255, light ? 0 : 255, light ? 0 : 255);
}

/* WeatherLive info-panel kinds (the subset rendered procedurally over the sky).
 * Today's high/low is folded into the TEMP panel — there is no separate kind. */
/* DotMatrix version of the tube 5/6 outlook panel (see wl_outlook_panel below, which hands DotMatrix to this): the first wet spell in three
 * short lines (kind, time or NOW, heaviest hour in mm), and the next 24 hours as a strip of 24 pixel bars underneath, 3 px per hour so the
 * whole day fits the 80 px tube, in the theme's dot color on its dot grid, with the same square-root height scale as the six-tube page. */
static void wl_outlook_bars(uint8_t *fb, int fg_r, int fg_g, int fg_b)
{
    weather_outlook_t o;
    const bool ok = weather_get_outlook(&o);
    bool h12;
    config_lock();
    h12 = (strcmp(config_get()->time_type, "12H") == 0);
    config_unlock();

    char l1[12], l2[16], l3[12];
    l1[0] = l2[0] = l3[0] = '\0';
    int c1r = fg_r, c1g = fg_g, c1b = fg_b;
    if (!ok) {
        snprintf(l2, sizeof(l2), "--");
    } else if (!o.event) {
        snprintf(l1, sizeof(l1), "DRY");
        snprintf(l2, sizeof(l2), "%uH", (unsigned)o.hours % 100u);
    } else {
        snprintf(l1, sizeof(l1), "%s", o.snow_event ? "SNOW" : "RAIN");
        if (!s_wl_ink) {   /* a pale tint reads on dark themes and the sky; on paper keep the ink color */
            c1r = o.snow_event ? 190 : 90;  c1g = o.snow_event ? 230 : 170;  c1b = 255;
        }
        if (o.now) snprintf(l2, sizeof(l2), "NOW");
        else       outlook_fmt_hour(l2, sizeof(l2), o.start_hour, h12);
        unsigned mm10 = (o.peak_mm > 0.0f) ? (unsigned)(o.peak_mm * 10.0f + 0.5f) : 0u;
        mm10 %= 1000u;
        snprintf(l3, sizeof(l3), "%u.%umm", mm10 / 10u, mm10 % 10u);
    }

    const int base = 150, chart_h = 62;
    if (s_wl_dm_active) {
        memset(fb, 0, (size_t)LCD_WIDTH * LCD_HEIGHT * 2);
        dm_paint_grid_bg(fb, 2, 1, s_dm_off_r, s_dm_off_g, s_dm_off_b);
    }
    outlook_rect(fb, 3, base, 74, 1, 0x4208);   /* baseline */
    const uint16_t dm_on = wl_rgb565(s_dm_on_r, s_dm_on_g, s_dm_on_b);
    for (int h = 0; h < 24; h++) {
        const int x = 4 + h * 3;
        if (h % 6 == 0) outlook_rect(fb, x, base + 1, 1, 3, 0x4208);   /* a tick every 6 hours */
        if (!ok || h >= (int)o.hours) continue;
        const float mm = o.mm[h];
        if (mm > 0.04f) {
            const float r = sqrtf(fminf(mm, 4.0f) / 4.0f);
            const int bh = 2 + (int)(r * (float)(chart_h - 2));
            const uint16_t c = s_wl_dm_active ? dm_on : ((mm < 0.2f) ? 0x39E7 : (o.snow[h] ? 0xDFFF : 0x2D7F));
            outlook_rect(fb, x, base - bh, 2, bh, c);
        }
    }
    outlook_rect(fb, 4, base + 1, 2, 3, 0xFFE0);   /* this hour */

    /* Baselines for the u8g2 path; DotMatrix treats the same numbers as line centres. */
    const int y1 = s_wl_dm_active ? 18 : 26, y2 = s_wl_dm_active ? 46 : 54, y3 = s_wl_dm_active ? 70 : 78;
    if (l1[0]) wl_text(fb, 40, y1, u8g2_font_logisoso20_tf, l1, c1r, c1g, c1b, 24);
    if (l2[0]) wl_text(fb, 40, y2, u8g2_font_logisoso20_tf, l2, fg_r, fg_g, fg_b, 24);
    if (l3[0]) wl_text(fb, 40, y3, u8g2_font_logisoso16_tf, l3, fg_r, fg_g, fg_b, 20);
}


/* The tube 5/6 outlook panel, styled like the six-tube page 7: the first wet spell as three lines (kind in the accent color, the start time
 * large, "in 2h15" or "to 3 PM"), and under them the next 24 hours as a smooth gradient curve, 3 px per hour, with a dot on this hour and on
 * the heaviest hour, a pill with that amount, and "now" / "24h" labels. It paints over whatever background is already in fb (the sky or the
 * theme's blank image) and reads light or dark off that background: navy ink and deeper blues on a light one. DotMatrix keeps the dot-bar
 * strip (wl_outlook_bars), since a smooth curve does not fit its on/off grid. */
#define OLP_TOP   100   /* panel row of 4 mm/h */
#define OLP_YMAX  137   /* panel row of a dry hour */
static void wl_outlook_panel(uint8_t *fb, int fg_r, int fg_g, int fg_b)
{
    if (s_wl_dm_active) { wl_outlook_bars(fb, fg_r, fg_g, fg_b); return; }

    weather_outlook_t o;
    const bool ok = weather_get_outlook(&o);
    bool h12;
    config_lock();
    h12 = (strcmp(config_get()->time_type, "12H") == 0);
    config_unlock();

    /* Light or dark from the background itself; keep the panel's own ink unless it would not stand out from it. */
    int sum = 0, cnt = 0;
    for (int y = 100; y <= 138; y += 19)
        for (int x = 20; x <= 60; x += 40) {
            const uint8_t *px = fb + ((size_t)y * LCD_WIDTH + (size_t)x) * 2;
            const int v = (px[0] << 8) | px[1];
            sum += (((v >> 11) & 31) * 8 * 30 + ((v >> 5) & 63) * 4 * 59 + (v & 31) * 8 * 11) / 100;
            cnt++;
        }
    const int bgl = sum / cnt, fgl = (fg_r * 30 + fg_g * 59 + fg_b * 11) / 100;
    const bool light = bgl >= 120;
    int ink_r = fg_r, ink_g = fg_g, ink_b = fg_b;
    if (abs(bgl - fgl) < 110) { ink_r = light ? 10 : 255;  ink_g = light ? 25 : 255;  ink_b = light ? 55 : 255; }   /* ink of the chart's dots and guides; the text is white with a shadow */

    /* White text with a black 1 px shadow, day and night, whatever the theme or face uses elsewhere. Restored at the end. */
    const bool    sv_shadow = s_wl_shadow;
    const uint8_t sv_sr = s_wl_shadow_r, sv_sg = s_wl_shadow_g, sv_sb = s_wl_shadow_b, sv_ss = s_wl_shadow_size;
    s_wl_shadow = true;
    s_wl_shadow_r = s_wl_shadow_g = s_wl_shadow_b = 0;
    s_wl_shadow_size = 1;

    const bool snow_ev = ok && o.event && o.snow_event;
    char l1[12], l2[16], l3[16];
    l1[0] = l2[0] = l3[0] = '\0';
    if (!ok) {
        snprintf(l2, sizeof(l2), "--");
    } else if (!o.event) {
        snprintf(l1, sizeof(l1), "DRY");
        snprintf(l2, sizeof(l2), "next");
        snprintf(l3, sizeof(l3), "%uH", (unsigned)o.hours % 100u);
    } else {
        snprintf(l1, sizeof(l1), "%s", o.snow_event ? "SNOW" : "RAIN");
        if (o.now) {
            char hh[10];
            snprintf(l2, sizeof(l2), "NOW");
            outlook_fmt_hour(hh, sizeof(hh), o.start_hour + (int)o.duration_h, h12);
            snprintf(l3, sizeof(l3), "to %s", hh);
        } else {
            outlook_fmt_hour(l2, sizeof(l2), o.start_hour, h12);
            outlook_eta_text(l3, sizeof(l3), o.start_min);
        }
    }

    /* Row of every hourly point, and the heaviest hour. */
    float yv[24];
    int pk = -1;
    float pk_mm = 0.04f;
    const float span = (float)(OLP_YMAX - OLP_TOP);
    for (int h = 0; h < 24; h++) {
        const float mm = (ok && h < (int)o.hours) ? o.mm[h] : 0.0f;
        yv[h] = (float)OLP_YMAX - sqrtf(fminf(fmaxf(mm, 0.0f), 4.0f) / 4.0f) * span;
        if (mm > pk_mm) { pk_mm = mm; pk = h; }
    }
    ol_cols_t cols;
    for (int x = 0; x <= LCD_WIDTH; x++) {   /* hour h sits at column 5 + 3h; ol_curve() wants the six-tube page's 20 px per hour */
        cols.y[x] = ol_row(ol_curve(yv, 10 + (int)((float)(x - 5) * 20.0f / 3.0f)), OLP_TOP, OLP_YMAX);
        if (x < LCD_WIDTH) {
            int h = (x - 4) / 3;
            if (h < 0) h = 0;
            if (h > 23) h = 23;
            cols.snow[x] = ok && h < (int)o.hours && o.snow[h];
        }
    }

    ol_guide(fb, (int)((float)OLP_YMAX - 0.5f * span + 0.5f), 6, 76, 6, 2, ink_r, ink_g, ink_b);   /* 1 mm/h */
    for (int y = OLP_TOP - 4; y <= OLP_YMAX + 1; y++) ol_mix(fb, 5, y, ink_r, ink_g, ink_b, 110);   /* this hour */
    ol_curve_fill(fb, &cols, 4, 77, OLP_TOP, OLP_YMAX, light);
    ol_dot(fb, 5, cols.y[5], ink_r, ink_g, ink_b);
    if (pk >= 0) ol_peak(fb, 5 + 3 * pk, cols.y[5 + 3 * pk], pk_mm, ok && o.snow[pk], light, ink_r, ink_g, ink_b);

    /* Text. A custom TTF face is sized by the height of its digits and sits on a lifted baseline (see wl_text), so it gets its own sizes:
     * rows 4-24 kind, 28-54 time, 59-74 detail. */
    const bool ft = s_ft_face_id >= 0;
    if (l1[0]) wl_text(fb, 40, ft ? 24 + 20 / 5 : 24, u8g2_font_logisoso20_tf, l1, ol_acc_pal[0][snow_ev][0], ol_acc_pal[0][snow_ev][1], ol_acc_pal[0][snow_ev][2], 20);
    if (l2[0]) {
        const bool big = strlen(l2) <= 4;
        wl_text(fb, 40, ft ? (big ? 54 + 26 / 5 : 52 + 20 / 5) : (big ? 54 : 50), big ? u8g2_font_logisoso28_tf : u8g2_font_logisoso20_tf,
                l2, 255, 255, 255, ft ? (big ? 26 : 20) : (big ? 30 : 24));
    }
    if (l3[0]) wl_text(fb, 40, ft ? 74 + 15 / 5 : 74, u8g2_font_logisoso16_tf, l3, 255, 255, 255, ft ? 15 : 19);
    /* "now" and "24h" on pills, like the six-tube page. */
    ol_time_pill(fb, 20 - ol_time_pill_w("now") / 2, LCD_HEIGHT - 18, "now", light);
    ol_time_pill(fb, 60 - ol_time_pill_w("24h") / 2, LCD_HEIGHT - 18, "24h", light);
    s_wl_shadow = sv_shadow;
    s_wl_shadow_r = sv_sr;  s_wl_shadow_g = sv_sg;  s_wl_shadow_b = sv_sb;  s_wl_shadow_size = sv_ss;
}

enum { WLP_WEEKDATE = 0, WLP_TEMP, WLP_SUNRISE, WLP_HUMIDITY, WLP_WIND, WLP_INDOOR_HT, WLP_AQI, WLP_OUTDOOR_HT, WLP_OUTLOOK, WLP_STATION, WLP_ENERGY };
static bool s_wl_energy_solar = true, s_wl_energy_batt = true;   /* the Energy panel's Show solar / Show battery settings, loaded with the style */
static char s_wl_station_units[8] = "follow";   /* the Station units setting, loaded with the rest of the style by wl_load_style() */

/* Render one WeatherLive info panel (`kind`) over the sky panorama on `tube`.
 * Temperatures are already unit-converted by the caller; sunrise/sunset are
 * minutes-of-day. */
static void wl_draw_panel(int tube, const wl_scene_t *sc, const struct tm *t,
                          const char *lang, bool date_us, const char *wind_unit,
                          int kind, int temp_disp,
                          bool range_ok, int dmin_disp, int dmax_disp,
                          int sunrise, int sunset,
                          int indoor_temp_disp, int indoor_hum)
{
    /* Same burn-in/snow guard as wl_draw_tube() — avoids a push-then-
     * immediately-overwrite flicker race. Tube 5/6 info panels (weekday/
     * date, temp, humidity, wind, sunrise, AQI, indoor H/T) all funnel
     * through this one function, so a single guard here covers all of them. */
    if ((s_burnin_mask | s_snow_mask) & (1u << tube)) return;
    uint8_t *fb = wl_fb();
    if (!fb) { display_fill(tube, wl_rgb565(sc->tr, sc->tg, sc->tb)); return; }

    wl_paint_background(fb, tube, sc);

    /* Colors come from the per-frame render state set by render_weatherlive. */
    int fg_r = s_wl_font_r, fg_g = s_wl_font_g, fg_b = s_wl_font_b;

    if (kind == WLP_WEEKDATE) {
        /* Weekday, then day-of-month and localised month abbreviation stacked.
         * Order follows the Date format setting: US (MM/DD/YY) → month over day;
         * international (DD/MM/YY) → day over month. */
        char dd[12];
        snprintf(dd, sizeof(dd), "%02d", t->tm_mday);
        const char *mon = month_abbrev(lang, t->tm_mon);
        const char *line2 = date_us ? mon : dd;
        const char *line3 = date_us ? dd  : mon;
        /* 54px baseline interval, centred so top margin == bottom margin.
         * FT (ft_px=40): cap=40px, gap=14px, margin=6px  → by={54,108,162}
         *   cap_top = by - 6*40/5 = by-48; cap_bottom = by-8.
         * u8g2 logisoso28 (asc=28): gap=26px, margin=12px → by={40,94,148}
         *   Extra gap absorbs descender overflow from month abbreviations. */
        int _by1, _by2, _by3;
        if (s_ft_face_id >= 0) { _by1 =  54; _by2 = 108; _by3 = 162; }
        else                   { _by1 =  40; _by2 =  94; _by3 = 148; }
        wl_text(fb, 40, _by1, u8g2_font_logisoso28_tf, weekday_abbrev(lang, t->tm_wday), fg_r, fg_g, fg_b, 40);
        wl_text(fb, 40, _by2, u8g2_font_logisoso28_tf, line2, fg_r, fg_g, fg_b, 40);
        wl_text(fb, 40, _by3, u8g2_font_logisoso28_tf, line3, fg_r, fg_g, fg_b, 40);

    } else if (kind == WLP_TEMP) {
        wl_temp_panel(fb, temp_disp, range_ok, dmin_disp, dmax_disp);

    } else if (kind == WLP_HUMIDITY) {
        const weather_data_t *w = weather_get();
        wl_humidity_panel(fb, (w && w->valid) ? (int)lroundf(w->humidity) : 0);

    } else if (kind == WLP_WIND) {
        const weather_data_t *w = weather_get();
        wl_wind_panel(fb, (w && w->valid) ? (int)lroundf(w->wind_kph) : 0, wind_unit, fg_r, fg_g, fg_b);

    } else if (kind == WLP_INDOOR_HT) {
        /* "In" label — top zone rows 5-24. */
        wl_text(fb, 40, 28, u8g2_font_logisoso20_tf,
                inout_label(lang, true), fg_r, fg_g, fg_b, 20);

        if (indoor_hum >= 0) {
            /* Temperature — auto-scale into rows 32-97 (zone centre 64). */
            static const int s_ht_ft_px[4]  = { 55, 55, 36, 28 };
            static const int s_ht_u8_cap[4] = { 42, 42, 28, 28 };
            wl_draw_temp_scaled(fb, indoor_temp_disp, 64, fg_r, fg_g, fg_b,
                                s_ht_ft_px, s_ht_u8_cap);

            /* Humidity — centred in rows 103-155 (zone centre 129). */
            static int  s_iht_hum_last = -1;
            static char s_iht_hum_str[12];
            if (indoor_hum != s_iht_hum_last) {
                snprintf(s_iht_hum_str, sizeof(s_iht_hum_str), "%d%%", indoor_hum);
                s_iht_hum_last = indoor_hum;
            }
            int by_h = (s_ft_face_id >= 0) ? 129 + 7 * 32 / 10 : 129 + 14;
            wl_text(fb, 40, by_h, u8g2_font_logisoso28_tf, s_iht_hum_str,
                    fg_r, fg_g, fg_b, 32);
        } else {
            /* Sensor absent or not yet valid — show dashes. */
            int by_t = (s_ft_face_id >= 0) ? 64 + 7 * 36 / 10 : 64 + 14;
            wl_text(fb, 40, by_t, u8g2_font_logisoso28_tf, "--",
                    fg_r, fg_g, fg_b, 36);
            int by_h = (s_ft_face_id >= 0) ? 129 + 7 * 32 / 10 : 129 + 14;
            wl_text(fb, 40, by_h, u8g2_font_logisoso28_tf, "--%",
                    fg_r, fg_g, fg_b, 32);
        }

    } else if (kind == WLP_AQI) {
        bool eu;
        int  aqi = weather_get_aqi(&eu);
        wl_aqi_panel(fb, aqi, eu, fg_r, fg_g, fg_b);

    } else if (kind == WLP_OUTDOOR_HT) {
        const weather_data_t *w = weather_get();
        bool valid = (w && w->valid);
        int  hum   = valid ? (int)lroundf(w->humidity) : 0;
        wl_outdoor_ht_panel(fb, lang, temp_disp, hum, valid, fg_r, fg_g, fg_b);

    } else if (kind == WLP_OUTLOOK) {
        wl_outlook_panel(fb, fg_r, fg_g, fg_b);

    } else if (kind == WLP_ENERGY) {
        wl_energy_panel(fb, s_wl_energy_solar, s_wl_energy_batt, fg_r, fg_g, fg_b);

    } else if (kind == WLP_STATION) {
        wl_station_panel(fb, lang, s_wl_station_units, wind_unit, fg_r, fg_g, fg_b);

    } else { /* WLP_SUNRISE — asset-style sun glyphs: rise on top, set below. */
        char rs[8], ss[8];
        snprintf(rs, sizeof(rs), "%02d:%02d", (sunrise / 60) % 24, sunrise % 60);
        snprintf(ss, sizeof(ss), "%02d:%02d", (sunset  / 60) % 24, sunset  % 60);
        /* In Custom mode use the configured font color; in legacy WeatherLive
         * keep the warm-orange rise / cool-blue set tints. */
        int rr, rg, rb, sr2, sg, sb;
        if (s_wl_is_custom) {
            rr = fg_r; rg = fg_g; rb = fg_b;
            sr2 = fg_r; sg = fg_g; sb = fg_b;
        } else {
            rr = 255; rg = 235; rb = 200;
            sr2 = 210; sg = 220; sb = 240;
        }
        wl_suntime(fb, 8,  /*rising=*/true,  rs, rr,  rg,  rb);
        wl_suntime(fb, 84, /*rising=*/false, ss, sr2, sg,  sb);
    }

    display_show_digit(tube, fb, LCD_WIDTH, LCD_HEIGHT);
}

/* Build the ordered list of WeatherLive panel kinds enabled for a tube; returns
 * the count (≥1, falls back to weekday/date).  The TEMP panel already carries
 * today's high/low, so there is no separate Hi/Lo entry. */
static int wl_panel_list(bool wd, bool tp, bool sr, bool hm, bool wn, bool ht, bool aq, bool oht, bool ol, bool st, bool en, int out[11])
{
    int n = 0;
    if (wd) out[n++] = WLP_WEEKDATE;
    if (tp) out[n++] = WLP_TEMP;
    if (sr) out[n++] = WLP_SUNRISE;
    if (hm) out[n++] = WLP_HUMIDITY;
    if (wn) out[n++] = WLP_WIND;
    if (ht) out[n++] = WLP_INDOOR_HT;
    if (aq) out[n++] = WLP_AQI;
    if (oht) out[n++] = WLP_OUTDOOR_HT;
    if (ol) out[n++] = WLP_OUTLOOK;
    if (st) out[n++] = WLP_STATION;
    if (en) out[n++] = WLP_ENERGY;
    if (n == 0) out[n++] = WLP_WEEKDATE;
    return n;
}

/* Loads the WeatherLive style (day/night blended digit, font and shadow colours, shadow sizes, font face, and the Custom face
 * background) from the config into the s_wl_* render state. The weather panels draw with that same state, so they call it too: it used to be set only by
 * render_weatherlive(), which meant a colour changed while a weather panel was on screen was drawn with the old one until the
 * clock face next rendered. */
static void wl_load_style(const nextube_config_t *cfg)
{
    s_wl_is_custom = (strcmp(cfg->clock_face, "custom") == 0);
    snprintf(s_wl_station_units, sizeof(s_wl_station_units), "%s", cfg->weather_station_units);
    s_wl_energy_solar = cfg->energy_show_solar;
    s_wl_energy_batt  = cfg->energy_show_battery;
    /* Night color set (issue #73): crossfade day→night colors by the scene's
     * twilight-aware darkness (wl_scene_t.night, 0..255, driven by the real
     * geocoded sunrise/sunset — the same value that fades the stars in).
     * WL-sky background only — static theme-image / CustomColor backgrounds
     * keep the day set, which also keeps the colon-frame cache path (only
     * used for those backgrounds) free of time-varying colors. Uses the
     * PREVIOUS frame's scene; twilight spans ~55 min, so one frame of lag is
     * invisible. nt==0 (feature off / day / non-WL bg) makes every blend
     * below collapse to exactly the day values.
     *
     * "Drift" mode (custom_night_drift) swaps the sun-position source for a
     * continuous A-B-A triangle wave over custom_night_drift_period_s — an
     * alternative to sun-tracking, not a variant of it, so it always runs at
     * this function's own animated tick rate regardless of s_wl_scene_valid
     * (a static WL scene otherwise only redraws ~1x/min, which would make
     * the drift visibly step instead of glide). */
    {
        bool wl_sky_bg = !s_wl_is_custom ||
                         strncmp(cfg->custom_bg, "WeatherLive", 11) == 0;
        bool night_active = cfg->custom_night_colors && wl_sky_bg;
        int nt;
        if (night_active && cfg->custom_night_drift) {
            uint32_t period_ms = (uint32_t)(cfg->custom_night_drift_period_s
                                             ? cfg->custom_night_drift_period_s : 300) * 1000;
            uint32_t phase_ms  = (uint32_t)(esp_timer_get_time() / 1000) % period_ms;
            float x = (float)phase_ms / (float)period_ms;              /* 0..1 */
            float tri = (x < 0.5f) ? (x * 2.0f) : (2.0f - x * 2.0f);   /* 0->1->0 */
            nt = (int)(tri * 255.0f);
        } else {
            nt = (night_active && s_wl_scene_valid) ? s_wl_last_scene.night : 0;
        }
        int day[3], nite[3], out[3];
        for (int i = 0; i < 3; i++) { day[i] = cfg->custom_glyph_color[i];
                                      nite[i] = cfg->custom_glyph_color_night[i]; }
        wl_lerp3(day, nite, nt, out);
        s_wl_glyph_r = (uint8_t)out[0]; s_wl_glyph_g = (uint8_t)out[1]; s_wl_glyph_b = (uint8_t)out[2];
        for (int i = 0; i < 3; i++) { day[i] = cfg->custom_font_color[i];
                                      nite[i] = cfg->custom_font_color_night[i]; }
        wl_lerp3(day, nite, nt, out);
        s_wl_font_r = (uint8_t)out[0]; s_wl_font_g = (uint8_t)out[1]; s_wl_font_b = (uint8_t)out[2];
        for (int i = 0; i < 3; i++) { day[i] = cfg->custom_shadow_color[i];
                                      nite[i] = cfg->custom_shadow_color_night[i]; }
        wl_lerp3(day, nite, nt, out);
        s_wl_shadow_r = (uint8_t)out[0]; s_wl_shadow_g = (uint8_t)out[1]; s_wl_shadow_b = (uint8_t)out[2];
        /* Boolean can't blend — flip at mid-twilight. Skipped in Drift mode:
         * an A-B-A cycle would flip this twice per cycle (once rising, once
         * falling), reading as the shadow blinking on/off mid-drift instead
         * of a clean color blend — so Drift always keeps the day setting and
         * only blends the shadow's color, per the deliberate v1 scope. */
        s_wl_shadow = (!cfg->custom_night_drift && nt >= 128) ? cfg->custom_shadow_night : cfg->custom_shadow;
        for (int i = 0; i < 3; i++) { day[i] = cfg->custom_glyph_shadow_color[i];
                                      nite[i] = cfg->custom_glyph_shadow_color_night[i]; }
        wl_lerp3(day, nite, nt, out);
        s_wl_glyph_shadow_r = (uint8_t)out[0]; s_wl_glyph_shadow_g = (uint8_t)out[1]; s_wl_glyph_shadow_b = (uint8_t)out[2];
        s_wl_glyph_shadow = (!cfg->custom_night_drift && nt >= 128) ? cfg->custom_glyph_shadow_night : cfg->custom_glyph_shadow;
        /* Shadow size, like the on/off toggles above (not the colors, which
         * blend via wl_lerp3), flips rather than blends at mid-twilight —
         * a discrete 1-4 level has no meaningful halfway value. Same Drift
         * exemption: an A-B-A cycle flipping this twice per cycle would
         * read as the blur snapping in and out mid-drift, so Drift always
         * keeps the day size. */
        bool night_size = !cfg->custom_night_drift && nt >= 128;
        uint8_t shadow_sz       = night_size ? cfg->custom_shadow_size_night       : cfg->custom_shadow_size;
        uint8_t glyph_shadow_sz = night_size ? cfg->custom_glyph_shadow_size_night : cfg->custom_glyph_shadow_size;
        s_wl_shadow_size       = shadow_sz       ? shadow_sz       : 2;
        s_wl_glyph_shadow_size = glyph_shadow_sz ? glyph_shadow_sz : 2;
    }
    wl_refresh_ft_face(cfg);
    if (s_wl_is_custom) {
        strncpy(s_wl_bg_theme, cfg->custom_bg, sizeof(s_wl_bg_theme) - 1);
        s_wl_bg_theme[sizeof(s_wl_bg_theme) - 1] = '\0';
    } else {
        s_wl_bg_theme[0] = '\0';
    }
    strncpy(s_wl_bg_fill, cfg->custom_bg_fill[0] ? cfg->custom_bg_fill : "solid", sizeof(s_wl_bg_fill) - 1);
    s_wl_bg_fill[sizeof(s_wl_bg_fill) - 1] = '\0';
    s_wl_bg_color1_r = cfg->custom_bg_color1[0]; s_wl_bg_color1_g = cfg->custom_bg_color1[1]; s_wl_bg_color1_b = cfg->custom_bg_color1[2];
    s_wl_bg_color2_r = cfg->custom_bg_color2[0]; s_wl_bg_color2_g = cfg->custom_bg_color2[1]; s_wl_bg_color2_b = cfg->custom_bg_color2[2];
}

/* WeatherLive clock render: animated time-of-day sky panorama — sun/moon arc,
 * drifting clouds, and condition-driven rain/snow — with HH:MM on tubes 0–4 and
 * a rotating tube-6 panel (weekday+DD+MM ↔ current temp over today's high/low).
 * Runs at the fast (20 Hz) display tick. */
static void render_weatherlive(const nextube_config_t *cfg, const struct tm *t, bool demo)
{
    /* This path only ever runs for clock_face=="custom" or theme starting
     * "WeatherLive" — never "DotMatrix" — so wl_text()'s dot-matrix branch
     * must be off here regardless of whatever render_cx_panel() last set it
     * to (render_cx_panel() isn't called on the same tick as this function,
     * so nothing else would reset it back). */
    s_wl_dm_active = false;

    /* Safe loop exit for OTA / WebUI updaters: WeatherLive's realtime animation
     * keeps the display task hot every tick.  If a cooperative park has been
     * requested (display_show_wait → s_park_req), skip the whole heavy frame so
     * the task reaches its loop boundary and parks immediately, freeing the SPI
     * bus and CPU for the flash/serve path.  Mid-frame checks below bail out of
     * a frame already in progress.
     *
     * The same early-out also honours a short-lived busy hint (display_busy_hint)
     * raised around CPU/flash-bound web operations such as a config save, so the
     * httpd task on the same core isn't starved by this every-tick render. */
    if (s_park_req || esp_timer_get_time() < busy_until_us()) {
        /* Diagnostic for the "static custom face doesn't repaint until the
         * next minute" report: this early-return is the one place a forced
         * post-save redraw could be silently swallowed. Enable "display" at
         * DEBUG level (System → hidden debug panel → Logging) and reproduce
         * to see whether/how often this fires right after a settings save. */
        ESP_LOGD(TAG, "render_weatherlive: early-return (park=%d, busy_remaining_us=%lld)",
                 s_park_req, (long long)(busy_until_us() - esp_timer_get_time()));
        return;
    }

    /* Configure per-frame render state from cfg. Both WeatherLive and Custom
     * faces use the user's color/shadow prefs; only Custom can override the
     * background (WeatherLive always uses the animated sky). */
    s_wl_is_custom = (strcmp(cfg->clock_face, "custom") == 0);
    wl_load_style(cfg);

    int64_t now_us = esp_timer_get_time();
    int mins = t->tm_hour * 60 + t->tm_min;

    /* Demo mode: accelerate to a full day every 60 s and auto-cycle every
     * weather condition (10 s each) so the whole WeatherLive repertoire shows
     * unattended.  Selected via the "WeatherLive Demo" theme. */
    const char *demo_ic = NULL;
    if (demo) {
        float vday = fmodf((float)now_us / 1000000.0f / 60.0f, 1.0f);   /* 0..1 per 60 s */
        mins = (int)(vday * 1440.0f) % 1440;
        static const char *const DEMO[8] = {
            "sun", "fewClouds", "overcastClouds", "fog",
            "rain", "squalls", "thunderstorm", "snow" };
        demo_ic = DEMO[(int)((now_us / 10000000LL) % 8)];               /* 10 s each */
    }

    /* Static mode freezes the animation clock and precipitation so the scene is
     * a still snapshot, redrawn only when the clock changes (the display task
     * also drops to the slow tick).  Demo always animates. */
    bool animate = demo || cfg->wlive_animate;

    wl_scene_t sc;

    /* Geocoded sunrise/sunset (NOAA sun_calc_solar), fallback 6:00/19:00 until a
     * location is known or on polar day/night.  Drives BOTH the sky palette and
     * the sun/moon arc, so the day length tracks the real season/location.
     * (In demo mode `mins` is the accelerated virtual clock, but the sun events
     *  stay real, so the sky still cycles correctly across them.)
     * Shared with wl_ensure_scene()'s two branches via wl_build_scene_core() —
     * see that function for the sky/night/arc math itself. */
    int SUNRISE, SUNSET;
    wl_build_scene_core(t, mins, &sc, &SUNRISE, &SUNSET);

    /* ── Animation clock (continuous) + frame delta ──────────────────────── */
    float dt = (s_wl_last_us != 0) ? (now_us - s_wl_last_us) / 1000000.0f : 0.05f;
    if (dt < 0)     dt = 0.0f;
    if (dt > 0.25f) dt = 0.25f;        /* clamp after a suspend/pause */
    s_wl_last_us = now_us;
    sc.anim_t = animate ? (float)now_us / 1000000.0f : 0.0f;   /* frozen when static */

    /* ── Condition → cloud density + precipitation ───────────────────────── */
    const weather_data_t *w = weather_get();
    const char *ic = demo_ic ? demo_ic : ((w && w->valid) ? w->icon : "");
    wl_scene_clouds_from_icon(ic, &sc);

    /* ── Wind (≈50 km/h saturates) drives cloud drift/gusts/rain slant; cloud
     * cover % and precipitation rate refine density/intensity continuously ── */
    wl_apply_live_weather(&sc, w);

    /* ── Lightning: random flashes during thunderstorms ──────────────────── */
    sc.flash = 0.0f;
    {
        static int64_t s_flash_until = 0, s_next_flash = 0;
        if (!strcmp(ic, "thunderstorm")) {
            if (now_us >= s_next_flash) {                 /* schedule the next strike */
                s_flash_until = now_us + (60 + (int)(esp_random() % 140)) * 1000LL;   /* 60–200 ms */
                s_next_flash  = now_us + (2500 + (int)(esp_random() % 7000)) * 1000LL; /* 2.5–9.5 s */
            }
            if (now_us < s_flash_until) {
                float rem = (float)(s_flash_until - now_us) / 1000.0f;   /* ms left → fade out */
                sc.flash = rem / 180.0f;
                if (sc.flash > 1.0f) sc.flash = 1.0f;
            }
        } else {
            s_next_flash = 0;   /* reset so a fresh storm flashes promptly */
        }
    }

    /* Mirror the lightning flash onto the accent LEDs when the user has enabled
     * the weather override; always push 0 when disabled so toggling it off
     * (even mid-strike) restores the normal accent immediately. */
    leds_weather_flash(cfg->led_weather_override ? (uint8_t)(sc.flash * 255.0f) : 0);

    /* ── Particle field: spawn once, then advance once per frame ──────────── */
    if (!s_wl_part_init) {
        for (int i = 0; i < WL_NPART; i++) {
            int pt = esp_random() % LCD_COUNT;
            s_wl_part[i].x = (float)(pt * WL_TUBE_STRIDE + (int)(esp_random() % LCD_WIDTH));
            s_wl_part[i].y = (float)(esp_random() % LCD_HEIGHT);
            s_wl_part[i].vy = 0;
            s_wl_part[i].drift = (int8_t)((esp_random() % 3) - 1);
        }
        s_wl_part_init = true;
    }
    if (animate && sc.precip) {
        float vy = (sc.precip == 2) ? 32.0f : 165.0f;     /* snow slow, rain fast (px/s) */
        for (int i = 0; i < WL_NPART; i++) {
            s_wl_part[i].y += vy * dt;
            if (sc.precip == 2)                            /* snow blows sideways with wind */
                s_wl_part[i].x += ((float)s_wl_part[i].drift * 6.0f + sc.wind * 34.0f) * dt;
            if (s_wl_part[i].y >= LCD_HEIGHT) {            /* recycle onto a random panel top */
                int pt = esp_random() % LCD_COUNT;
                s_wl_part[i].x = (float)(pt * WL_TUBE_STRIDE + (int)(esp_random() % LCD_WIDTH));
                s_wl_part[i].y -= LCD_HEIGHT;
                s_wl_part[i].drift = (int8_t)((esp_random() % 3) - 1);
            }
        }
    }

    int h = t->tm_hour, m = t->tm_min;
    bool pm = (h >= 12);
    bool is_12h  = (strcmp(cfg->time_type, "12H")    == 0);
    bool is_24cx = (strcmp(cfg->time_type, "24H_CX") == 0);
    if (is_12h) { h %= 12; if (h == 0) h = 12; }

    /* Unit-converted temp + today's range for the info panels. */
    bool fahr = (strcmp(cfg->temp_format, "Fahrenheit") == 0);
    int  temp_disp = (int)lroundf(to_display_temp(w->temp_c,    fahr));
    int  dmin_disp = (int)lroundf(to_display_temp(w->day_min_c, fahr));
    int  dmax_disp = (int)lroundf(to_display_temp(w->day_max_c, fahr));

    /* Indoor sensor (SHT30) — pre-converted to match the outdoor unit.
     * indoor_hum = -1 signals absent or not-yet-valid sensor. */
    int indoor_temp_disp = 0, indoor_hum = -1;
    {
        sht30_reading_t sht;
        if (sht30_get(&sht)) {
            indoor_temp_disp = (int)lroundf(to_display_temp(sht.temp_c, fahr));
            indoor_hum = (int)lroundf(sht.humidity);
            if (indoor_hum > 99) indoor_hum = 99;
            if (indoor_hum < 0)  indoor_hum = 0;
        }
    }

    bool date_us = (strcmp(cfg->date_format, "MM/DD/YY") == 0);  /* month-over-day */
    const char *wind_unit = cfg->wind_unit;
    bool is_24   = !is_12h && !is_24cx && (strcmp(cfg->time_type, "24H") == 0);
    bool dual    = is_24cx && cfg->cx_dual_panel;
    int  rot_ms  = (cfg->tube6_panel_ms >= 1000) ? cfg->tube6_panel_ms : 5000;
    int64_t rot_us = (int64_t)rot_ms * 1000;

    char hi_digit = (h / 10) ? (char)('0' + h / 10)
                             : (cfg->leading_zero ? '0' : ' ');

    /* Tube-6 panel kinds for this device (WeatherLive subset).  Default layout
     * (non-CX) rotates weekday/date → temp → lo/hi on tube 6 every ~rot_ms. */
    /* Panel-list cache — only rebuilt when the config flags change. */
    static int  s_l6[11], s_n6, s_l5[11], s_n5;
    static bool s_f6[CFG_CXP_COUNT], s_f5[CFG_CXP_COUNT];
    static bool s_pl_init;
    bool f6[CFG_CXP_COUNT], f5[CFG_CXP_COUNT];
    config_cx_panels(cfg, 6, f6);
    config_cx_panels(cfg, 5, f5);
    if (!s_pl_init || memcmp(f6, s_f6, sizeof(f6)) != 0 || memcmp(f5, s_f5, sizeof(f5)) != 0) {
        s_n6 = is_24cx
            ? wl_panel_list(f6[CFG_CXP_WEEKDATE], f6[CFG_CXP_TEMP], f6[CFG_CXP_SUNRISE], f6[CFG_CXP_HUMIDITY], f6[CFG_CXP_WIND], f6[CFG_CXP_HT],
                            f6[CFG_CXP_AQI], f6[CFG_CXP_OUTDOOR_HT], f6[CFG_CXP_OUTLOOK], f6[CFG_CXP_STATION], f6[CFG_CXP_ENERGY], s_l6)
            : (s_l6[0] = WLP_WEEKDATE, s_l6[1] = WLP_TEMP, s_l6[2] = WLP_SUNRISE, 3);
        s_n5 = wl_panel_list(f5[CFG_CXP_WEEKDATE], f5[CFG_CXP_TEMP], f5[CFG_CXP_SUNRISE], f5[CFG_CXP_HUMIDITY], f5[CFG_CXP_WIND], f5[CFG_CXP_HT],
                             f5[CFG_CXP_AQI], f5[CFG_CXP_OUTDOOR_HT], f5[CFG_CXP_OUTLOOK], f5[CFG_CXP_STATION], f5[CFG_CXP_ENERGY], s_l5);
        memcpy(s_f6, f6, sizeof(f6));
        memcpy(s_f5, f5, sizeof(f5));
        s_pl_init = true;
    }
    int k6 = s_l6[(int)((now_us / rot_us) % s_n6)];

    /* Yield ~1 ms (FreeRTOS tick is 1 kHz) after each tube so httpd (which runs
     * below the display task on the same core) gets a window each frame instead
     * of being starved through the whole 6-tube push.  After each yield, bail
     * out immediately if a park was requested mid-frame (OTA / WebUI updater),
     * leaving the remaining tubes for the wait-screen — see s_park_req above. */
    s_wl_last_scene  = sc;
    s_wl_scene_valid = true;

    #define WL_YIELD()  do { vTaskDelay(1); if (s_park_req) return; } while (0)
    if (dual) {
        /* H H M M [p5][p6] — colon dropped, minutes shift left to tubes 2 & 3. */
        wl_draw_tube(0, hi_digit,             &sc);  WL_YIELD();
        wl_draw_tube(1, (char)('0' + h % 10), &sc);  WL_YIELD();
        wl_draw_tube(2, (char)('0' + m / 10), &sc);  WL_YIELD();
        wl_draw_tube(3, (char)('0' + m % 10), &sc);  WL_YIELD();
        int k5 = s_l5[(int)((now_us / rot_us) % s_n5)];
        wl_draw_panel(4, &sc, t, cfg->language, date_us, wind_unit, k5, temp_disp, w->day_range_valid,
                      dmin_disp, dmax_disp, SUNRISE, SUNSET, indoor_temp_disp, indoor_hum);  WL_YIELD();
        wl_draw_panel(5, &sc, t, cfg->language, date_us, wind_unit, k6, temp_disp, w->day_range_valid,
                      dmin_disp, dmax_disp, SUNRISE, SUNSET, indoor_temp_disp, indoor_hum);  WL_YIELD();
    } else if (is_12h) {
        /* H H : M M AM/PM */
        wl_draw_tube(0, hi_digit,                          &sc);  WL_YIELD();
        wl_draw_tube(1, (char)('0' + h % 10),              &sc);  WL_YIELD();
        wl_render_colon_tube(t, &sc);                              WL_YIELD();
        wl_draw_tube(3, (char)('0' + m / 10),              &sc);  WL_YIELD();
        wl_draw_tube(4, (char)('0' + m % 10),              &sc);  WL_YIELD();
        {
            uint8_t *fb = wl_fb();
            if (fb) {
                wl_paint_background(fb, 5, &sc);
                wl_text(fb, 40,  65, u8g2_font_logisoso28_tf, pm ? "P" : "A", s_wl_font_r, s_wl_font_g, s_wl_font_b, 0);
                wl_text(fb, 40, 119, u8g2_font_logisoso28_tf, "M",             s_wl_font_r, s_wl_font_g, s_wl_font_b, 0);
                display_show_digit(5, fb, LCD_WIDTH, LCD_HEIGHT);
            }
        }
        WL_YIELD();
    } else if (is_24) {
        /* H H M M S S — no colon, seconds on tubes 4 & 5, no panel */
        wl_draw_tube(0, hi_digit,                        &sc);  WL_YIELD();
        wl_draw_tube(1, (char)('0' + h % 10),            &sc);  WL_YIELD();
        wl_draw_tube(2, (char)('0' + m / 10),            &sc);  WL_YIELD();
        wl_draw_tube(3, (char)('0' + m % 10),            &sc);  WL_YIELD();
        wl_draw_tube(4, (char)('0' + t->tm_sec / 10),   &sc);  WL_YIELD();
        wl_draw_tube(5, (char)('0' + t->tm_sec % 10),   &sc);  WL_YIELD();
    } else {
        /* H H : M M [p6] — 24H_NS / 24H_CX single: single info panel on tube 6. */
        wl_draw_tube(0, hi_digit,                          &sc);  WL_YIELD();
        wl_draw_tube(1, (char)('0' + h % 10),              &sc);  WL_YIELD();
        wl_render_colon_tube(t, &sc);                              WL_YIELD();
        wl_draw_tube(3, (char)('0' + m / 10),              &sc);  WL_YIELD();
        wl_draw_tube(4, (char)('0' + m % 10),              &sc);  WL_YIELD();
        wl_draw_panel(5, &sc, t, cfg->language, date_us, wind_unit, k6, temp_disp, w->day_range_valid,
                      dmin_disp, dmax_disp, SUNRISE, SUNSET, indoor_temp_disp, indoor_hum);    WL_YIELD();
    }
    #undef WL_YIELD
}

static void render_clock(const nextube_config_t *cfg, const struct tm *t)
{
    if (strcmp(cfg->clock_face, "custom") == 0 ||
            strncmp(cfg->theme, "WeatherLive", 11) == 0) {
        bool demo = strcmp(cfg->theme, "WeatherLive Demo") == 0;
        render_weatherlive(cfg, t, demo);
        return;
    }

    bool is_12h  = (strcmp(cfg->time_type, "12H")    == 0);
    bool is_24ns = (strcmp(cfg->time_type, "24H_NS") == 0);
    bool is_24cx = (strcmp(cfg->time_type, "24H_CX") == 0);
    bool is_flip = (strcmp(cfg->theme, "FlipClock")  == 0);
    /* Colon blinks every other second on all themes except FlipClock,
     * which has its own flip animation and always shows a solid colon. */
    const char *colon_img = (is_flip || t->tm_sec % 2 == 0) ? "colon" : "blank";
    int h = t->tm_hour, m = t->tm_min, s = t->tm_sec;

    if (is_12h) {
        bool pm = (h >= 12);
        h = h % 12;
        if (h == 0) h = 12;
        /* tubes: H1  H2  colon  M1  M2  AM/PM  (no seconds in 12H) */
        if (h / 10 == 0) {
            if (cfg->leading_zero)
                display_show_number(0, 0,     cfg->theme);
            else
                display_show_ampm  (0, "blank", cfg->theme);
        } else {
            display_show_number(0, h / 10,    cfg->theme);
        }
        display_show_number(1, h % 10,        cfg->theme);
        display_show_ampm  (2, colon_img,     cfg->theme);
        display_show_number(3, m / 10,        cfg->theme);
        display_show_number(4, m % 10,        cfg->theme);
        display_show_ampm  (5, pm ? "pm" : "am", cfg->theme);
    } else if (is_24ns || is_24cx) {
        /* 24H Custom dual-panel: H1 H2 M1 M2 [p5][p6] — colon dropped, minutes
         * shift left to tubes 2 & 3, and tubes 4 & 5 are independent info panels
         * drawn by render_cx_panel().  Otherwise: H1 H2 : M1 M2 [tube5]. */
        bool dual_cx = is_24cx && cfg->cx_dual_panel;
        if (h / 10 == 0) {
            if (cfg->leading_zero)
                display_show_number(0, 0,     cfg->theme);
            else
                display_show_ampm  (0, "blank", cfg->theme);
        } else {
            display_show_number(0, h / 10,    cfg->theme);
        }
        display_show_number(1, h % 10,        cfg->theme);
        if (dual_cx) {
            display_show_number(2, m / 10,    cfg->theme);
            display_show_number(3, m % 10,    cfg->theme);
            /* tubes 4 & 5 handled by render_cx_panel() — leave alone */
        } else {
            display_show_ampm  (2, colon_img, cfg->theme);
            display_show_number(3, m / 10,    cfg->theme);
            display_show_number(4, m % 10,    cfg->theme);
            if (is_24ns) {
                if (strcmp(cfg->clock_tube5, "weather") == 0) {
                    const weather_data_t *w = weather_get();
                    if (w && w->valid && w->icon[0] != '\0') {
                        char path[128];
                        display_path_weather(path, sizeof(path), cfg->theme, w->icon);
                        display_show_image(5, path);
                    } else {
                        display_show_ampm(5, "blank", cfg->theme);
                    }
                } else {
                    display_show_ampm(5, "blank", cfg->theme);
                }
            }
            /* is_24cx single-panel: tube 5 handled by render_cx_panel() */
        }
    } else {
        /* 24H: all six tubes = H1 H2 M1 M2 S1 S2 (no colon tube) */
        if (!cfg->leading_zero && h / 10 == 0)
            display_show_ampm  (0, "blank", cfg->theme);
        else
            display_show_number(0, h / 10,  cfg->theme);
        display_show_number(1, h % 10,  cfg->theme);
        display_show_number(2, m / 10,  cfg->theme);
        display_show_number(3, m % 10,  cfg->theme);
        display_show_number(4, s / 10,  cfg->theme);
        display_show_number(5, s % 10,  cfg->theme);
    }
}

/* Build a static WeatherLive scene snapshot from the current time + weather
 * data.  Called by non-clock app modes (social media, etc.) that need the
 * animated sky background when render_weatherlive() is not running.
 * No-op if a valid scene is already cached. */
static void wl_ensure_scene(const nextube_config_t *cfg)
{
    wl_load_style(cfg);   /* the date / social / weather renderers draw with the user's colors, not whatever the clock face last loaded */
    if (s_wl_scene_valid) {
        /* Always advance anim_t so cloud/star animation stays smooth at full
         * frame rate regardless of how often the scene is rebuilt below. */
        if (cfg->wlive_animate)
            s_wl_last_scene.anim_t = (float)esp_timer_get_time() / 1000000.0f;

        /* Throttle the expensive rebuild (sun_calc_solar, sky palette, weather_get)
         * to 1 Hz.  Sky gradient, sun/moon position and cloud type all change on
         * minute timescales; rebuilding them at animation rate (10–20 Hz) wastes
         * CPU and repeatedly locks the weather-fetch mutex, stalling the HTTP
         * stack — visible as weather-data lag. */
        static int64_t s_ensure_slow_us = 0;
        int64_t s_now_us = esp_timer_get_time();
        if (s_now_us - s_ensure_slow_us < 1000000LL)
            return;
        s_ensure_slow_us = s_now_us;

        /* Refresh time-of-day fields (gradient, sun/moon arc, night factor) so
         * the sky tracks real time in non-clock modes — same logic as
         * render_weatherlive's per-frame rebuild.  Cloud layout stays fixed.
         * Shared via wl_build_scene_core() / wl_scene_clouds_from_icon() —
         * see those functions for the sky/night/arc/cloud math itself. */
        time_t now_sec = time(NULL);
        struct tm lt; localtime_r(&now_sec, &lt);
        int mins = lt.tm_hour * 60 + lt.tm_min;

        int SUNRISE, SUNSET;
        wl_build_scene_core(&lt, mins, &s_wl_last_scene, &SUNRISE, &SUNSET);

        {
            const weather_data_t *wdat = weather_get();
            const char *ic = (wdat && wdat->valid) ? wdat->icon : "";
            wl_scene_clouds_from_icon(ic, &s_wl_last_scene);
            s_wl_last_scene.flash = 0.0f;
            wl_apply_live_weather(&s_wl_last_scene, wdat);
        }
        return;
    }

    time_t now_sec = time(NULL);
    struct tm lt; localtime_r(&now_sec, &lt);
    int mins = lt.tm_hour * 60 + lt.tm_min;

    wl_scene_t sc; memset(&sc, 0, sizeof(sc));

    int SUNRISE, SUNSET;
    wl_build_scene_core(&lt, mins, &sc, &SUNRISE, &SUNSET);

    sc.anim_t = (float)esp_timer_get_time() / 1000000.0f;
    const weather_data_t *wdat = weather_get();
    const char *ic = (wdat && wdat->valid) ? wdat->icon : "";
    wl_scene_clouds_from_icon(ic, &sc);
    sc.flash = 0.0f;
    wl_apply_live_weather(&sc, wdat);

    s_wl_last_scene  = sc;
    s_wl_scene_valid = true;
}

/* Decoded-icon cache for png_composite_over_sky().  The platform/mode icon
 * composited over the live sky in wl_tube_icon() never changes within a mode,
 * but the sky beneath it animates every frame — so without a cache the PNG
 * would be inflated from SPIFFS flash 10–20×/second.  One decoded RGBA frame is
 * held, keyed by path; a mode switch (new path) replaces it.  Kept as RGBA so
 * the per-pixel alpha blend over the freshly painted sky is byte-identical to
 * the uncached path. */
static char           s_icon_cache_path[270] = "";
static unsigned char *s_icon_cache_rgba = NULL;   /* LCD_WIDTH*LCD_HEIGHT*4, PSRAM */

/* Decode a PNG from `path` and alpha-blend it into an already-painted sky fb.
 * Returns true on success. RGBA output from lodepng; proper per-pixel blend.
 * The decode is cached (see s_icon_cache_*): repeated calls with the same path
 * — i.e. every animated frame of one mode — skip the flash read and inflate. */
static bool png_composite_over_sky(uint8_t *fb, const char *path)
{
    const unsigned char *rgba = NULL;
    unsigned char *to_free = NULL;
    if (s_icon_cache_rgba && strcmp(s_icon_cache_path, path) == 0) {
        rgba = s_icon_cache_rgba;                 /* hit: no flash read / inflate */
    } else {
        unsigned char *dec = NULL;
        unsigned pw = 0, ph = 0;
        char _sp[270]; snprintf(_sp, sizeof(_sp), "/spiffs%s", path);
        if (lodepng_decode32_file(&dec, &pw, &ph, _sp) != 0
            || pw != (unsigned)LCD_WIDTH || ph != (unsigned)LCD_HEIGHT) {
            free(dec);
            return false;
        }
        if (!s_icon_cache_rgba)
            s_icon_cache_rgba = PSRAM_MALLOC((size_t)LCD_WIDTH * LCD_HEIGHT * 4);
        if (s_icon_cache_rgba) {
            memcpy(s_icon_cache_rgba, dec, (size_t)LCD_WIDTH * LCD_HEIGHT * 4);
            strncpy(s_icon_cache_path, path, sizeof(s_icon_cache_path) - 1);
            s_icon_cache_path[sizeof(s_icon_cache_path) - 1] = '\0';
            rgba = s_icon_cache_rgba;
            free(dec);
        } else {
            rgba = dec; to_free = dec;            /* alloc failed: use & free now */
        }
    }
    uint8_t *dst8 = fb;
    const unsigned char *src = rgba;
    for (int i = 0; i < LCD_WIDTH * LCD_HEIGHT; i++, src += 4) {
        uint8_t a = src[3];
        if (a == 0) continue;
        uint16_t px;
        if (a == 255) {
            px = ((uint16_t)(src[0] >> 3) << 11)
               | ((uint16_t)(src[1] >> 2) << 5)
               |  (uint16_t)(src[2] >> 3);
        } else {
            uint16_t bg16 = ((uint16_t)dst8[i * 2] << 8) | dst8[i * 2 + 1];
            int sky_r = ((bg16 >> 11) & 31) * 255 / 31;
            int sky_g = ((bg16 >>  5) & 63) * 255 / 63;
            int sky_b = ( bg16        & 31) * 255 / 31;
            int out_r = (src[0] * a + sky_r * (255 - a)) / 255;
            int out_g = (src[1] * a + sky_g * (255 - a)) / 255;
            int out_b = (src[2] * a + sky_b * (255 - a)) / 255;
            px = ((uint16_t)(out_r >> 3) << 11)
               | ((uint16_t)(out_g >> 2) << 5)
               |  (uint16_t)(out_b >> 3);
        }
        dst8[i * 2]     = (uint8_t)(px >> 8);
        dst8[i * 2 + 1] = (uint8_t)(px & 0xFF);
    }
    free(to_free);
    return true;
}

/* Paint sky for `tube`, then composite /images/system/{name}.png (with real
 * alpha) or fall back to .jpg black-key compositing if no PNG exists. */
static void wl_tube_icon(int tube, const char *name)
{
    /* Skip any tube held by the color-cycle or snow burn-in — it gets
     * overwritten by display_fill()/display_fill_snow() in the display task
     * right after normal rendering anyway (see the identical guard and
     * comment in display_show_image()). Avoids a push-then-immediately-
     * overwrite flicker race. */
    if ((s_burnin_mask | s_snow_mask) & (1u << tube)) return;
    if (!s_wl_scene_valid) { display_fill(tube, 0x0000); return; }
    uint8_t *fb = wl_fb();
    if (!fb) { display_fill(tube, 0x0000); return; }
    wl_paint_background(fb, tube, &s_wl_last_scene);

    char p[256];
    snprintf(p, sizeof(p), "/images/system/%s.png", name);
    if (!png_composite_over_sky(fb, p)) {
        /* PNG not present — fall back to JPEG with black-key compositing */
        snprintf(p, sizeof(p), "/images/system/%s.jpg", name);
        int iw = 0, ih = 0;
        const uint8_t *img = img_cache_get(p, &iw, &ih);
        if (img && iw == LCD_WIDTH && ih == LCD_HEIGHT) {
            const uint16_t *src = (const uint16_t *)img;
            uint16_t *dst = (uint16_t *)fb;
            for (int i = 0; i < LCD_WIDTH * LCD_HEIGHT; i++) {
                uint16_t px = src[i];
                int r5 = (px >> 11) & 31, g6 = (px >> 5) & 63, b5 = px & 31;
                if ((r5 + (g6 >> 1) + b5) > 8) dst[i] = px;
            }
        }
    }
    display_show_digit(tube, fb, LCD_WIDTH, LCD_HEIGHT);
}

static void render_number6(uint32_t value, const nextube_config_t *cfg,
                           const char *icon_tube0, const char *suffix_tube5)
{
    bool wl = cx_is_wl_sky(cfg) && s_wl_scene_valid;
    const char *theme = cfg->theme;
    char ds[8];

    /* Tube 0: mode icon  |  tubes 1-4: digits  |  tube 5: suffix/blank */
    if (icon_tube0) {
        if (wl) wl_tube_icon(0, icon_tube0);
        else display_show_ampm(0, icon_tube0, theme);
    } else {
        uint8_t d0 = (value / 100000) % 10;
        if (wl) { snprintf(ds, sizeof(ds), "%d", d0); wl_tube_str(0, u8g2_font_logisoso46_tf, ds, 100); }
        else display_show_number(0, d0, theme);
    }

    static const uint32_t div4[4] = { 10000, 1000, 100, 10 };
    bool leading = true;
    for (int i = 0; i < 4; i++) {
        uint8_t d = (value / div4[i]) % 10;
        if (leading && d == 0) {
            if (wl) wl_tube_sky(i + 1);
            else display_show_ampm(i + 1, "blank", theme);
        } else {
            if (wl) { snprintf(ds, sizeof(ds), "%d", d); wl_tube_str(i + 1, u8g2_font_logisoso46_tf, ds, 100); }
            else display_show_number(i + 1, d, theme);
            leading = false;
        }
    }

    /* Tube 5: suffix symbol or units digit */
    if (suffix_tube5) {
        if (wl) {
            const char *sym = strcmp(suffix_tube5, "k-sub") == 0 ? "K" :
                              strcmp(suffix_tube5, "m-sub") == 0 ? "M" : suffix_tube5;
            wl_tube_str(5, u8g2_font_logisoso46_tf, sym, 100);
        } else {
            display_show_ampm(5, suffix_tube5, theme);
        }
    } else {
        if (wl) { snprintf(ds, sizeof(ds), "%d", (int)(value % 10)); wl_tube_str(5, u8g2_font_logisoso46_tf, ds, 100); }
        else display_show_number(5, value % 10, theme);
    }
}

/* Generic follower/subscriber renderer.
 * icon: AMPM asset name for tube 0 (e.g. "youtube", "instagram", "tiktok").
 * count: the follower/subscriber count to display.
 *
 * Decimal logic for K/M ranges — only when the integer part is a single digit
 * (fits in 4 tubes 2-5 alongside the dot, decimal digit(s), and suffix):
 *
 *   dec2 != 0  → 2 decimals  "N.DD K/M"  T1=int  T2=dot  T3=d1  T4=d2  T5=suffix
 *   dec1 != 0  → 1 decimal   "_.N.D K/M" T1=blank T2=int T3=dot T4=d1  T5=suffix
 *   both zero  → no decimal  "_._._.N K/M"                T4=int T5=suffix (blanks)
 *
 * 2+ digit K/M integers have no room for a decimal alongside the suffix,
 * so they fall through to render_number6 (3 significant digits, no dot). */
/* Show platform icon + 5 blank tubes when the account is not configured. */
static void render_followers_blank(const nextube_config_t *cfg, const char *icon)
{
    bool wl = cx_is_wl_sky(cfg);
    if (wl) wl_ensure_scene(cfg);
    if (wl && s_wl_scene_valid) {
        wl_tube_icon(0, icon);
        for (int t = 1; t <= 5; t++) wl_tube_sky(t);
    } else {
        display_show_ampm(0, icon, cfg->theme);
        for (int t = 1; t <= 5; t++) display_show_ampm(t, "blank", cfg->theme);
    }
}

static void render_followers(const nextube_config_t *cfg,
                             uint32_t count, const char *icon)
{
    bool wl = cx_is_wl_sky(cfg);
    if (wl) wl_ensure_scene(cfg);
    wl = wl && s_wl_scene_valid;
    char ds[8];

#define WL_ICON(t)           do { if (wl) wl_tube_icon(t, icon);                                              else display_show_ampm  (t, icon,    cfg->theme); } while(0)
#define WL_BLANK(t)          do { if (wl) wl_tube_sky(t);                                                     else display_show_ampm  (t, "blank", cfg->theme); } while(0)
#define WL_DOT(t)            do { if (wl) wl_tube_str(t, u8g2_font_logisoso46_tf, ".", 100);                  else display_show_ampm  (t, "dot",   cfg->theme); } while(0)
#define WL_DIGIT(t, d)       do { if (wl) { snprintf(ds,sizeof(ds),"%d",(int)(d)); wl_tube_str(t, u8g2_font_logisoso46_tf, ds, 100); } else display_show_number(t, (d), cfg->theme); } while(0)
#define WL_SUFFIX(t, sym, n) do { if (wl) wl_tube_str(t, u8g2_font_logisoso46_tf, sym, 100);                 else display_show_ampm  (t, n,       cfg->theme); } while(0)

    if (count >= 1000000) {
        uint32_t int_m = count / 1000000;
        if (int_m < 10) {
            uint32_t dec1 = (count % 1000000) / 100000;
            uint32_t dec2 = (count % 100000)  / 10000;
            WL_ICON(0);
            if (dec2) {
                WL_DIGIT(1, int_m); WL_DOT(2); WL_DIGIT(3, dec1); WL_DIGIT(4, dec2);
            } else if (dec1) {
                WL_BLANK(1); WL_DIGIT(2, int_m); WL_DOT(3); WL_DIGIT(4, dec1);
            } else {
                WL_BLANK(1); WL_BLANK(2); WL_BLANK(3); WL_DIGIT(4, int_m);
            }
            WL_SUFFIX(5, "M", "m-sub");
        } else {
            render_number6(count / 100000, cfg, icon, "m-sub");
        }
    } else if (count >= 1000) {
        uint32_t int_k = count / 1000;
        if (int_k < 10) {
            uint32_t dec1 = (count % 1000) / 100;
            uint32_t dec2 = (count % 100)  / 10;
            WL_ICON(0);
            if (dec2) {
                WL_DIGIT(1, int_k); WL_DOT(2); WL_DIGIT(3, dec1); WL_DIGIT(4, dec2);
            } else if (dec1) {
                WL_BLANK(1); WL_DIGIT(2, int_k); WL_DOT(3); WL_DIGIT(4, dec1);
            } else {
                WL_BLANK(1); WL_BLANK(2); WL_BLANK(3); WL_DIGIT(4, int_k);
            }
            WL_SUFFIX(5, "K", "k-sub");
        } else {
            render_number6(count / 100, cfg, icon, "k-sub");
        }
    } else {
        /* Raw count < 1 K — use all five digit tubes, suppress leading zeros */
        WL_ICON(0);
        static const uint32_t div5[5] = { 10000, 1000, 100, 10, 1 };
        bool leading = true;
        for (int i = 0; i < 5; i++) {
            uint8_t d = (count / div5[i]) % 10;
            if (leading && d == 0 && i < 4) { WL_BLANK(i + 1); }
            else { WL_DIGIT(i + 1, d); leading = false; }
        }
    }

#undef WL_ICON
#undef WL_BLANK
#undef WL_DOT
#undef WL_DIGIT
#undef WL_SUFFIX
}



/* ── Spectrum bar visualiser ─────────────────────────────────────────── *
 *                                                                         *
 * Each of the 6 ST7735 displays shows 4 segmented mini-bars (one per     *
 * Goertzel band), side by side.  Layout (80 px wide, 160 px tall):       *
 *                                                                         *
 *   Width:  1px pad | 18px bar | 2px gap | ... × 4 | 1px pad = 80 ✓     *
 *   Height: 3px top + 13 × (10px seg + 2px gap) − 2px + 3px bot = 160 ✓ *
 *                                                                         *
 * Color: user-configurable single base color (spectrum_lcd_RGB config). *
 * Brightness ramp 0.75→1.00 bottom-to-top for visual depth.              *
 * Peak dot: user-configurable color (spectrum_peak_RGB, default white)   *
 * segment that holds then decays (~1 s at 20 Hz).                        *
 * Unlit segments: ~6% ghost so the full bar outline is always visible.    */
#define SPEC_SEGS           13   /* segments per bar                              */
#define SPEC_SEG_H          10   /* segment height (px)                           */
#define SPEC_GAP_H           2   /* gap between segments (px)                     */
#define SPEC_PAD_TOP         3   /* blank rows at top of screen                   */
#define SPEC_PAD_BOT         3   /* blank rows at bottom of screen                */
/* Total height: 3 + 13*(10+2) − 2 + 3 = 160 ✓ */

#define SPEC_BARS_PER_TUBE   4   /* mini-bars per tube                            */
#define SPEC_BAR_W          18   /* bar width (px)                                */
#define SPEC_BAR_GAP         2   /* horizontal gap between bars (px)              */
#define SPEC_BAR_PAD         1   /* outer left/right padding (px)                 */
/* Total width: 1 + (18+2)*4 − 2 + 1 = 80 ✓ */

_Static_assert(LCD_COUNT * SPEC_BARS_PER_TUBE == MIC_BAND_COUNT,
               "SPEC_BARS_PER_TUBE x LCD_COUNT must equal MIC_BAND_COUNT");

static float s_spec_peak[LCD_COUNT * SPEC_BARS_PER_TUBE];   /* visual peak hold per band */
static uint8_t s_spec_peak_hold[LCD_COUNT * SPEC_BARS_PER_TUBE];   /* display ticks the dot still waits before falling */
/* "Peak dot fall speed" 1..10 (default 3): seconds for the dot to fall from the top to the bottom. */
static const float SPEC_PEAK_FALL_S[10] = { 3.0f, 2.4f, 1.8f, 1.4f, 1.0f, 0.8f, 0.6f, 0.45f, 0.3f, 0.15f };

/* Segment color: user base color with brightness ramp, or ghost at ~6%. */
static void spec_seg_color(int s, bool lit,
                            uint8_t br, uint8_t bg, uint8_t bb,
                            uint8_t *r, uint8_t *g, uint8_t *b)
{
    if (lit) {
        /* Brightness ramp 0.75 -> 1.00 bottom-to-top for visual depth */
        float bright = 0.75f + 0.25f * ((float)s / (float)(SPEC_SEGS - 1));
        *r = (uint8_t)((float)br * bright);
        *g = (uint8_t)((float)bg * bright);
        *b = (uint8_t)((float)bb * bright);
    } else {
        /* Ghost: ~6% brightness so the full bar outline is always visible */
        *r = br >> 4;
        *g = bg >> 4;
        *b = bb >> 4;
    }
}

/* RGB565 of one segment (lit ramp / ghost / peak dot). */
static inline uint16_t spec_seg_565(int s, bool lit, bool is_dot,
                                    uint8_t br, uint8_t bg, uint8_t bb, uint8_t pr, uint8_t pg, uint8_t pb)
{
    uint8_t r, g, b;
    if (is_dot) { r = pr; g = pg; b = pb; }
    else        spec_seg_color(s, lit, br, bg, bb, &r, &g, &b);
    return (uint16_t)(((uint16_t)(r & 0xF8) << 8) | ((uint16_t)(g & 0xFC) << 3) | (b >> 3));
}

/* What each tube currently shows, so most frames only repaint the segments that changed (a full tube repaint is
 * 160 blocking SPI row writes; all six took ~29 ms, 58 % of a core, and capped the visualizer at 20 fps). A tube is
 * repainted in full on mode entry, after it was masked by a burn-in / snow / test-pattern session, when its pixel
 * offsets or the bar/peak colours change, and every SPEC_FULL_REFRESH_MS as a self-heal. */
#define SPEC_FULL_REFRESH_MS 5000
static uint8_t  s_spec_drawn_lit[LCD_COUNT * SPEC_BARS_PER_TUBE];
static int8_t   s_spec_drawn_dot[LCD_COUNT * SPEC_BARS_PER_TUBE];
static bool     s_spec_tube_valid[LCD_COUNT];
static uint8_t  s_spec_ox[LCD_COUNT], s_spec_oy[LCD_COUNT];
static uint32_t s_spec_color_sig;
static int64_t  s_spec_last_full_us;
static uint8_t  s_spec_seg_buf[SPEC_BAR_W * SPEC_SEG_H * 2];   /* one segment of one colour (360 B, internal RAM for DMA) */

/* Black-fill the burn-in edge bands on both sides of the (shifted) tube window; the tube must already be selected. */
static void spec_black_margins(int tube, uint8_t oy)
{
    if (BURNIN_HELD(tube) && !s_bi_bypass) return;
    int base = (int)LCD_OFFSET_X + (int)s_col_offsets[tube] + (int)s_profile_col_off[tube];
    int s    = (int)s_burnin_shift_x;
    const struct { int x0, w; } band[2] = {
        { base - BURNIN_SHIFT_MAX, s + BURNIN_SHIFT_MAX },   /* left  */
        { base + s + LCD_WIDTH,    BURNIN_SHIFT_MAX - s },   /* right */
    };
    uint8_t black[(2 * BURNIN_SHIFT_MAX) * 2] = {0};   /* \u2264 4 px wide */
    for (int b = 0; b < 2; b++) {
        if (band[b].w <= 0 || band[b].x0 < 0) continue;
        open_lcd_window((uint8_t)band[b].x0, oy, (uint8_t)band[b].w, LCD_HEIGHT);
        for (int y = 0; y < LCD_HEIGHT; y++) {
            spi_tx_sync(black, (size_t)(band[b].w * 2));
        }
    }
}

/* Oscilloscope style: one trace across all six tubes (480 columns, one 16 kHz sample per column = 30 ms), triggered on a
 * rising zero crossing so periodic sound holds still, scaled by a slowly falling peak envelope that never drops below
 * SCOPE_MIN_ENV (so noise stays small). Each tube repaints only the rows between the old and new trace extent. */
#define SCOPE_COLS      (LCD_COUNT * LCD_WIDTH)
#define SCOPE_MID       (LCD_HEIGHT / 2)
#define SCOPE_HALF_AMP  68      /* px of swing at the envelope peak (leaves room for the thickest line) */
#define SCOPE_MIN_ENV   80.0f   /* sample counts */
/* Sample copy and per-column trace extents: one 2.5 KB PSRAM block, allocated on first use (static internal RAM is scarce). */
static int16_t *s_scope_samp;
static uint8_t *s_scope_ymin, *s_scope_ymax;
static uint8_t  s_scope_row_lo[LCD_COUNT], s_scope_row_hi[LCD_COUNT];   /* rows holding trace pixels on each tube */
static bool     s_scope_valid[LCD_COUNT];
static uint8_t  s_scope_ox[LCD_COUNT], s_scope_oy[LCD_COUNT];
static uint32_t s_scope_color_sig;
static int64_t  s_scope_last_full_us;
static float    s_scope_env = SCOPE_MIN_ENV;

/* Split scope: each tube draws its own band-pass output (see mic_get_split_scope()), with its own time base (the low tubes show a
 * longer slice so a few cycles fit in 80 columns), its own trigger and its own envelope. A tube whose bands are gated off fades to a
 * flat line, so LED ripple and room noise stay quiet. */
_Static_assert(LCD_COUNT == MIC_SPLIT_TUBES, "one split-scope filter per tube");
#define SCOPE_SPLIT_MIN_ENV 25.0f   /* the band-pass outputs are smaller than the raw signal */
static const uint16_t SCOPE_SPLIT_WIN[LCD_COUNT] = { 288, 192, 128, 80, 56, 40 };   /* samples at 16 kHz shown per tube */
static int16_t *s_scope_split;
static float    s_split_env[LCD_COUNT], s_split_act[LCD_COUNT];

static void scope_fill_split(int thick)
{
    float bands[MIC_BAND_COUNT];
    mic_get_split_scope(s_scope_split);
    mic_get_bands(bands);
    for (int tube = 0; tube < LCD_COUNT; tube++) {
        const int16_t *x = s_scope_split + tube * MIC_SCOPE_SAMPLES;
        const int win = SCOPE_SPLIT_WIN[tube];
        float lvl = 0.0f;
        for (int b = 0; b < SPEC_BARS_PER_TUBE; b++)
            if (bands[tube * SPEC_BARS_PER_TUBE + b] > lvl) lvl = bands[tube * SPEC_BARS_PER_TUBE + b];
        s_split_act[tube] += ((lvl > 0.02f ? 1.0f : 0.0f) - s_split_act[tube]) * 0.3f;

        float pk = 0.0f;
        for (int i = 0; i < MIC_SCOPE_SAMPLES; i++) {
            const float a = (float)(x[i] < 0 ? -x[i] : x[i]);
            if (a > pk) pk = a;
        }
        float *env = &s_split_env[tube];
        if (*env < SCOPE_SPLIT_MIN_ENV) *env = SCOPE_SPLIT_MIN_ENV;
        if (pk > *env) *env = pk; else *env += 0.02f * (pk - *env);

        int start = 0;
        const int thr = (int)(*env * 0.05f);
        for (int i = 4; i < MIC_SCOPE_SAMPLES - win - 2; i++) {
            if (x[i - 1] < 0 && x[i] >= 0 && x[i - 4] < -thr) { start = i; break; }
        }
        const float scale = (float)SCOPE_HALF_AMP * s_split_act[tube] / *env;
        const float step = (float)win / (float)LCD_WIDTH;
        int yprev = SCOPE_MID;
        for (int c = 0; c < LCD_WIDTH; c++) {
            const float pos = (float)start + (float)c * step;
            const int i0 = (int)pos;
            const float v = (float)x[i0] + ((float)x[i0 + 1] - (float)x[i0]) * (pos - (float)i0);
            int y = SCOPE_MID - (int)(v * scale);
            if (y < 0) y = 0; else if (y > LCD_HEIGHT - 2) y = LCD_HEIGHT - 2;
            if (c == 0) yprev = y;
            int lo = y < yprev ? y : yprev, hi = y < yprev ? yprev : y;
            const int grow = thick - 1 - (hi - lo);
            if (grow > 0) { lo -= grow / 2; hi += grow - grow / 2; }
            if (lo < 0) { hi -= lo; lo = 0; }
            if (hi > LCD_HEIGHT - 1) hi = LCD_HEIGHT - 1;
            s_scope_ymin[tube * LCD_WIDTH + c] = (uint8_t)lo;
            s_scope_ymax[tube * LCD_WIDTH + c] = (uint8_t)hi;
            yprev = y;
        }
    }
}

static void render_scope(uint8_t br, uint8_t bg, uint8_t bb, int thick, bool split, bool force)
{
    if (!s_scope_samp) {
        uint8_t *mem = heap_caps_malloc(MIC_SCOPE_SAMPLES * sizeof(int16_t) + 2 * SCOPE_COLS, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!mem) return;
        s_scope_ymin = mem + MIC_SCOPE_SAMPLES * sizeof(int16_t);
        s_scope_ymax = s_scope_ymin + SCOPE_COLS;
        s_scope_samp = (int16_t *)mem;
    }
    if (split) {
        if (!s_scope_split) {
            s_scope_split = heap_caps_calloc(LCD_COUNT * MIC_SCOPE_SAMPLES, sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (!s_scope_split) return;
        }
        scope_fill_split(thick);
    } else {
        mic_get_scope(s_scope_samp);

        float pk = 0.0f;
        for (int i = 0; i < MIC_SCOPE_SAMPLES; i++) {
            const float a = (float)(s_scope_samp[i] < 0 ? -s_scope_samp[i] : s_scope_samp[i]);
            if (a > pk) pk = a;
        }
        if (pk > s_scope_env) s_scope_env = pk; else s_scope_env += 0.02f * (pk - s_scope_env);
        if (s_scope_env < SCOPE_MIN_ENV) s_scope_env = SCOPE_MIN_ENV;

        int start = 0;
        const int thr = (int)(s_scope_env * 0.05f);
        for (int i = 4; i < MIC_SCOPE_SAMPLES - SCOPE_COLS; i++) {
            if (s_scope_samp[i - 1] < 0 && s_scope_samp[i] >= 0 && s_scope_samp[i - 4] < -thr) { start = i; break; }
        }

        const float scale = (float)SCOPE_HALF_AMP / s_scope_env;
        int yprev = SCOPE_MID;
        for (int x = 0; x < SCOPE_COLS; x++) {
            int y = SCOPE_MID - (int)((float)s_scope_samp[start + x] * scale);
            if (y < 0) y = 0; else if (y > LCD_HEIGHT - 2) y = LCD_HEIGHT - 2;
            if (x == 0) yprev = y;
            int lo = y < yprev ? y : yprev, hi = y < yprev ? yprev : y;
            const int grow = thick - 1 - (hi - lo);   /* widen short steps to the chosen line thickness */
            if (grow > 0) { lo -= grow / 2; hi += grow - grow / 2; }
            if (lo < 0) { hi -= lo; lo = 0; }
            if (hi > LCD_HEIGHT - 1) hi = LCD_HEIGHT - 1;
            s_scope_ymin[x] = (uint8_t)lo; s_scope_ymax[x] = (uint8_t)hi;
            yprev = y;
        }
    }

    const uint16_t trace = (uint16_t)(((uint16_t)(br & 0xF8) << 8) | ((uint16_t)(bg & 0xFC) << 3) | (bb >> 3));
    const uint16_t axis  = (uint16_t)(((uint16_t)((br >> 2) & 0xF8) << 8) | ((uint16_t)((bg >> 2) & 0xFC) << 3) | ((bb >> 2) >> 3));
    const uint32_t color_sig = ((uint32_t)br << 16) ^ ((uint32_t)bg << 8) ^ (uint32_t)bb;
    const int64_t now_us = esp_timer_get_time();
    const bool heal = color_sig != s_scope_color_sig || (now_us - s_scope_last_full_us) > (int64_t)SPEC_FULL_REFRESH_MS * 1000;
    if (heal) { s_scope_color_sig = color_sig; s_scope_last_full_us = now_us; }

    uint8_t line[LCD_WIDTH * 2];
    for (int tube = 0; tube < LCD_COUNT; tube++) {
        if ((s_burnin_mask | s_snow_mask) & (1u << tube)) { s_scope_valid[tube] = false; continue; }

        const uint8_t dox = (uint8_t)((int)LCD_OFFSET_X + (int)s_burnin_shift_x + (int)s_col_offsets[tube] + (int)s_profile_col_off[tube]);
        const uint8_t doy = (uint8_t)((int)LCD_OFFSET_Y                          + (int)s_row_offsets[tube] + (int)s_profile_row_off[tube]);
        const bool new_layout = force || !s_scope_valid[tube] || dox != s_scope_ox[tube] || doy != s_scope_oy[tube];

        int lo = SCOPE_MID, hi = SCOPE_MID;
        for (int x = 0; x < LCD_WIDTH; x++) {
            const int c = tube * LCD_WIDTH + x;
            if (s_scope_ymin[c] < lo) lo = s_scope_ymin[c];
            if (s_scope_ymax[c] > hi) hi = s_scope_ymax[c];
        }
        int r0 = lo, r1 = hi;
        if (new_layout || heal) { r0 = 0; r1 = LCD_HEIGHT - 1; }
        else {
            if (s_scope_row_lo[tube] < r0) r0 = s_scope_row_lo[tube];
            if (s_scope_row_hi[tube] > r1) r1 = s_scope_row_hi[tube];
        }

        select_tube(tube);
        if (new_layout) spec_black_margins(tube, doy);
        open_lcd_window(dox, (uint8_t)(doy + r0), LCD_WIDTH, (uint8_t)(r1 - r0 + 1));
        for (int y = r0; y <= r1; y++) {
            uint8_t *px = line;
            for (int x = 0; x < LCD_WIDTH; x++) {
                const int c = tube * LCD_WIDTH + x;
                const uint16_t v = (y >= s_scope_ymin[c] && y <= s_scope_ymax[c]) ? trace : (y == SCOPE_MID ? axis : 0);
                *px++ = (uint8_t)(v >> 8); *px++ = (uint8_t)v;
            }
            spi_tx_sync(line, sizeof(line));
        }
        deselect_all();
        s_scope_row_lo[tube] = (uint8_t)lo; s_scope_row_hi[tube] = (uint8_t)hi;
        s_scope_ox[tube] = dox; s_scope_oy[tube] = doy; s_scope_valid[tube] = true;
    }
}

static void render_spectrum(const nextube_config_t *cfg, bool force_margin_repaint)
{
    float bands[LCD_COUNT * SPEC_BARS_PER_TUBE];
    mic_get_bands(bands);

    uint8_t br = cfg->spectrum_lcd_rgb[0];
    uint8_t bg = cfg->spectrum_lcd_rgb[1];
    uint8_t bb = cfg->spectrum_lcd_rgb[2];
    uint8_t pr = cfg->spectrum_peak_rgb[0];
    uint8_t pg = cfg->spectrum_peak_rgb[1];
    uint8_t pb = cfg->spectrum_peak_rgb[2];

    /* Optional: follow the WLED primary color (live).  Falls back to the
     * configured color when WLED Sync isn't running / hasn't received a
     * packet, when the strip is off, or when the received color is
     * near-black — palette effects (Rainbow, Fire, …) don't use col[0] and
     * WLED may leave it at (0,0,0), which would render invisible bars (the
     * same caveat the LED task handles via the fx field). */
    if (cfg->spectrum_lcd_wled) {
        wled_sync_state_t ws;
        if (wled_sync_get(&ws) && ws.on &&
            ((int)ws.r + (int)ws.g + (int)ws.b) >= 24) {
            br = ws.r; bg = ws.g; bb = ws.b;
        }
    }

    static uint8_t s_prev_style = 0xFF;
    const bool style_changed = cfg->spectrum_style != s_prev_style;
    s_prev_style = cfg->spectrum_style;
    if (cfg->spectrum_style >= 1) {
        render_scope(br, bg, bb, cfg->spectrum_scope_thick < 1 ? 1 : cfg->spectrum_scope_thick, cfg->spectrum_style == 2, force_margin_repaint || style_changed);
        return;
    }
    if (style_changed) force_margin_repaint = true;   /* the other style left its own pixels on the tubes */

    /* Update peak-hold and precompute lit segment count + peak dot for every band.
     * When mic_task has gated all bands to zero, decay the peak dots 5× faster
     * than normal so any "echo" (lingering peak dots from a suppressed noise blip)
     * clears in ~160 ms instead of ~700 ms. */
    bool bands_all_zero = true;
    for (int i = 0; i < LCD_COUNT * SPEC_BARS_PER_TUBE; i++)
        if (bands[i] > 0.0f) { bands_all_zero = false; break; }
    int   peak_fall_lv = cfg->spectrum_peak_fall < 1 ? 1 : (cfg->spectrum_peak_fall > 10 ? 10 : cfg->spectrum_peak_fall);
    float peak_decay_step = ((float)DISPLAY_TICK_MS_SPECTRUM / 1000.0f) / SPEC_PEAK_FALL_S[peak_fall_lv - 1];   /* default 1.8 s top to bottom */
    if (bands_all_zero) peak_decay_step *= 5.0f;
    const int peak_hold_ticks = ((int)cfg->spectrum_peak_hold_ms + DISPLAY_TICK_MS_SPECTRUM / 2) / DISPLAY_TICK_MS_SPECTRUM;

    int  lit_count[LCD_COUNT * SPEC_BARS_PER_TUBE];
    int  peak_dot [LCD_COUNT * SPEC_BARS_PER_TUBE];
    bool peak_vis [LCD_COUNT * SPEC_BARS_PER_TUBE];
    for (int i = 0; i < LCD_COUNT * SPEC_BARS_PER_TUBE; i++) {
        float e = bands[i];
        if (e < 0.0f) e = 0.0f; else if (e > 1.0f) e = 1.0f;
        if (e >= s_spec_peak[i]) {
            s_spec_peak[i] = e;
            s_spec_peak_hold[i] = (uint8_t)(peak_hold_ticks > 255 ? 255 : peak_hold_ticks);
        } else if (s_spec_peak_hold[i] > 0) {
            s_spec_peak_hold[i]--;   /* hold the dot at its peak */
        } else {
            s_spec_peak[i] -= peak_decay_step;
            if (s_spec_peak[i] < 0.0f) s_spec_peak[i] = 0.0f;
        }
        lit_count[i] = (int)(e              * (float)SPEC_SEGS       + 0.5f);
        if (lit_count[i] > SPEC_SEGS)  lit_count[i] = SPEC_SEGS;
        peak_dot [i] = (int)(s_spec_peak[i] * (float)(SPEC_SEGS - 1) + 0.5f);
        if (peak_dot[i] >= SPEC_SEGS)  peak_dot[i]  = SPEC_SEGS - 1;
        peak_vis [i] = (s_spec_peak[i] > 0.02f);
    }

    /* Row-driven render — no PSRAM framebuffer.
     *
     * PSRAM was: 6 tubes × memset(25 600 B) + pixel writes + memcpy-to-SPI
     *   ≈ 150 KB PSRAM writes + 150 KB PSRAM reads per frame → ~25 ms/frame.
     *
     * New path: for each tube, precompute the 52 (4 bars × 13 segs) RGB565
     * colors once, then fill a 160-byte SRAM line buffer per row and transmit
     * immediately.  No PSRAM touched; line buffer is always DMA-safe. */
    uint8_t line[LCD_WIDTH * 2];   /* 160 B SRAM line buffer */

    /* Burn-in edge-band margin cache: the margin is solid black and only
     * needs repainting when s_burnin_shift_x actually changes (or on a
     * tube's first visit) — NOT every 20 Hz frame, which was the previous
     * bug (always re-doing 2 extra SPI window-opens + full-height transmits
     * per tube even when nothing about the margin had changed).
     *
     * force_margin_repaint (true on mode entry, and on a forced full repaint
     * from display_apply_tube_offsets()/display_invalidate()) also clears
     * the cache. Without it, re-entering Spectrum mode after WeatherLive (or
     * any other mode) had painted over those same margin columns left them
     * showing the previous mode's stale content — invisible on a tube whose
     * offset tucks the margin behind the bezel, but a real left-edge bleed
     * on any tube whose col offset shifts the margin into visible glass. */
    static int  s_spec_margin_shift = 1000;   /* sentinel outside the real -2..2 range */
    static bool s_spec_margin_done[LCD_COUNT];
    if (s_burnin_shift_x != s_spec_margin_shift || force_margin_repaint) {
        memset(s_spec_margin_done, 0, sizeof(s_spec_margin_done));
        s_spec_margin_shift = s_burnin_shift_x;
    }

    /* Differential rendering: repaint everything on a forced repaint, a colour change, or the periodic self-heal. */
    const uint32_t color_sig = ((uint32_t)br << 24) ^ ((uint32_t)bg << 16) ^ ((uint32_t)bb << 8) ^
                               ((uint32_t)pr * 2654435761u) ^ ((uint32_t)pg * 40503u) ^ ((uint32_t)pb * 69069u);
    const int64_t now_us = esp_timer_get_time();
    const bool full_all = force_margin_repaint || color_sig != s_spec_color_sig ||
                          (now_us - s_spec_last_full_us) > (int64_t)SPEC_FULL_REFRESH_MS * 1000;
    if (full_all) { s_spec_color_sig = color_sig; s_spec_last_full_us = now_us; }

    for (int tube = 0; tube < LCD_COUNT; tube++) {

        /* Skip masked tubes — burn-in or snow will overwrite them immediately
         * after render_spectrum returns, so generating the spectrum frame and
         * pushing it over SPI would produce no visible output. They must be repainted in full afterwards. */
        if ((s_burnin_mask | s_snow_mask) & (1u << tube)) { s_spec_tube_valid[tube] = false; continue; }

        const uint8_t dox = (uint8_t)((int)LCD_OFFSET_X + (int)s_burnin_shift_x + (int)s_col_offsets[tube] + (int)s_profile_col_off[tube]);
        const uint8_t doy = (uint8_t)((int)LCD_OFFSET_Y                          + (int)s_row_offsets[tube] + (int)s_profile_row_off[tube]);
        if (!full_all && s_spec_tube_valid[tube] && dox == s_spec_ox[tube] && doy == s_spec_oy[tube]) {
            /* ── Differential path: repaint only the segments whose state changed ── */
            bool selected = false;
            for (int bar = 0; bar < SPEC_BARS_PER_TUBE; bar++) {
                const int bidx = tube * SPEC_BARS_PER_TUBE + bar;
                const int L0 = s_spec_drawn_lit[bidx], L1 = lit_count[bidx];
                const int D0 = s_spec_drawn_dot[bidx], D1 = peak_vis[bidx] ? peak_dot[bidx] : -1;
                uint32_t mask = 0;
                if (L0 != L1) {
                    const int lo = L0 < L1 ? L0 : L1, hi = L0 < L1 ? L1 : L0;
                    for (int sg = lo; sg < hi; sg++) mask |= 1u << sg;
                }
                if (D0 != D1) {
                    if (D0 >= 0) mask |= 1u << D0;
                    if (D1 >= 0) mask |= 1u << D1;
                }
                if (!mask) continue;
                if (!selected) { select_tube(tube); selected = true; }
                const uint8_t x0 = (uint8_t)(dox + SPEC_BAR_PAD + bar * (SPEC_BAR_W + SPEC_BAR_GAP));
                for (int sg = 0; sg < SPEC_SEGS; sg++) {
                    if (!(mask & (1u << sg))) continue;
                    const uint16_t c = spec_seg_565(sg, sg < L1, peak_vis[bidx] && sg == peak_dot[bidx], br, bg, bb, pr, pg, pb);
                    const uint8_t hi = (uint8_t)(c >> 8), lo8 = (uint8_t)c;
                    for (int i = 0; i < SPEC_BAR_W * SPEC_SEG_H; i++) { s_spec_seg_buf[2 * i] = hi; s_spec_seg_buf[2 * i + 1] = lo8; }
                    /* segment sg covers rows (SPEC_PAD_TOP + (SPEC_SEGS-1-sg)*12) .. +9, i.e. its bottom pixel is dist = sg*12 */
                    const int y_top = (LCD_HEIGHT - SPEC_PAD_BOT - 1) - (sg * (SPEC_SEG_H + SPEC_GAP_H) + SPEC_SEG_H - 1);
                    open_lcd_window(x0, (uint8_t)(doy + y_top), SPEC_BAR_W, SPEC_SEG_H);
                    spi_tx_sync(s_spec_seg_buf, sizeof(s_spec_seg_buf));
                }
                s_spec_drawn_lit[bidx] = (uint8_t)L1;
                s_spec_drawn_dot[bidx] = (int8_t)D1;
            }
            if (selected) deselect_all();
            continue;
        }

        /* Precompute RGB565 color for every (bar, segment) on this tube.
         * 52 spec_seg_color() calls here replace 640 calls inside the row loop. */
        uint16_t seg_color[SPEC_BARS_PER_TUBE][SPEC_SEGS];
        for (int bar = 0; bar < SPEC_BARS_PER_TUBE; bar++) {
            int bidx = tube * SPEC_BARS_PER_TUBE + bar;
            for (int s = 0; s < SPEC_SEGS; s++) {
                uint8_t r, g, b;
                if (peak_vis[bidx] && s == peak_dot[bidx]) {
                    r = pr; g = pg; b = pb;
                } else {
                    spec_seg_color(s, s < lit_count[bidx], br, bg, bb, &r, &g, &b);
                }
                seg_color[bar][s] = ((uint16_t)(r & 0xF8) << 8)
                                  | ((uint16_t)(g & 0xFC) << 3)
                                  |             (b >> 3);
            }
        }

        select_tube(tube);
        uint8_t ox = (uint8_t)((int)LCD_OFFSET_X + (int)s_burnin_shift_x + (int)s_col_offsets[tube] + (int)s_profile_col_off[tube]);
        uint8_t oy = (uint8_t)((int)LCD_OFFSET_Y                          + (int)s_row_offsets[tube] + (int)s_profile_row_off[tube]);
        open_lcd_window(ox, oy, LCD_WIDTH, LCD_HEIGHT);

        for (int y = 0; y < LCD_HEIGHT; y++) {
            /* Map row y → segment index (or -1 for a black gap/pad row).
             *
             * dist=0 is the bottom pixel of segment 0; increases going up.
             * Each 12-pixel cycle = SPEC_SEG_H(10) pixels + SPEC_GAP_H(2) gap.
             * Segments with seg_index ≥ SPEC_SEGS, or gap positions, → black. */
            int dist      = (LCD_HEIGHT - SPEC_PAD_BOT - 1) - y;   /* 156 − y */
            int seg_index = -1;
            if (dist >= 0) {
                int s   = dist / (SPEC_SEG_H + SPEC_GAP_H);
                int pos = dist % (SPEC_SEG_H + SPEC_GAP_H);
                if (s < SPEC_SEGS && pos < SPEC_SEG_H) seg_index = s;
            }

            /* Fill 80-pixel line:
             *   [1 pad][18 bar0][2 gap][18 bar1][2 gap][18 bar2][2 gap][18 bar3][1 trail]
             * Total: 1 + (18+2)×3 + 18 + 1 = 80 ✓ */
            uint8_t *px = line;
            *px++ = 0; *px++ = 0;                            /* left pad */
            for (int bar = 0; bar < SPEC_BARS_PER_TUBE; bar++) {
                uint8_t hi = 0, lo = 0;
                if (seg_index >= 0) {
                    uint16_t c = seg_color[bar][seg_index];
                    hi = (uint8_t)(c >> 8);
                    lo = (uint8_t)(c);
                }
                for (int x = 0; x < SPEC_BAR_W; x++) { *px++ = hi; *px++ = lo; }
                if (bar < SPEC_BARS_PER_TUBE - 1) {
                    *px++ = 0; *px++ = 0;                    /* inter-bar gap (first byte) */
                    *px++ = 0; *px++ = 0;                    /* inter-bar gap (second byte) */
                }
            }
            *px++ = 0; *px++ = 0;                            /* trailing pad */

            spi_tx_sync(line, (size_t)LCD_WIDTH * 2);
        }

        /* Black-fill the burn-in edge bands on BOTH sides of the shifted
         * window so no edge column — wherever the glass actually sits — keeps
         * showing stale content from a previous mode/frame (see
         * wl_paint_edge_margin_full for the full-band rationale).  The
         * spectrum layout's true edge columns are black padding anyway.
         * Only needed once per shift value per tube — see s_spec_margin_done
         * above; black doesn't go stale like an animated sky would. */
        if (!s_spec_margin_done[tube]) {
            spec_black_margins(tube, oy);
            s_spec_margin_done[tube] = true;
        }
        deselect_all();
        for (int bar = 0; bar < SPEC_BARS_PER_TUBE; bar++) {
            const int bidx = tube * SPEC_BARS_PER_TUBE + bar;
            s_spec_drawn_lit[bidx] = (uint8_t)lit_count[bidx];
            s_spec_drawn_dot[bidx] = (int8_t)(peak_vis[bidx] ? peak_dot[bidx] : -1);
        }
        s_spec_ox[tube] = dox; s_spec_oy[tube] = doy; s_spec_tube_valid[tube] = true;
    }
}

/* Album: cycle through /images/album/ (jpg) files */
#include "dirent.h"
#define MAX_ALBUM      64
#define MAX_ALBUM_PATH 280   /* "/images/album/" (14) + d_name (255) + NUL */
static char (*s_album_files)[MAX_ALBUM_PATH] = NULL;   /* MAX_ALBUM rows in PSRAM (17.9 KB), allocated on first use; was a static array */
static int  s_album_count  = 0;
static int  s_album_index  = 0;
static bool s_album_loaded = false;

void display_album_invalidate(void)
{
    s_album_loaded = false;
    s_album_index  = 0;
}

static void album_load_list(bool shuffle)
{
    if (s_album_loaded) return;
    s_album_count = 0;
    if (!s_album_files) {
        s_album_files = heap_caps_calloc(MAX_ALBUM, MAX_ALBUM_PATH, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_album_files) {
            ESP_LOGE(TAG, "Album: no memory for the picture list");
            s_album_loaded = true;            /* shows "no pictures"; display_album_invalidate() lets it try again */
            return;
        }
    }
    DIR *dp = opendir("/spiffs/images/album");
    if (dp) {
        struct dirent *e;
        while ((e = readdir(dp))) {
            if (e->d_name[0] == '.') continue;
            char *ext = strrchr(e->d_name, '.');
            if (!ext || strcasecmp(ext, ".jpg") != 0) {
                ESP_LOGW(TAG, "Album: ignoring %s (only .jpg files are used)", e->d_name);
            } else if (s_album_count >= MAX_ALBUM) {
                ESP_LOGW(TAG, "Album: ignoring %s (limit of %d pictures)", e->d_name, MAX_ALBUM);
            } else {
                snprintf(s_album_files[s_album_count], MAX_ALBUM_PATH,
                         "/images/album/%s", e->d_name);
                s_album_count++;
            }
        }
        closedir(dp);
    }
    ESP_LOGI(TAG, "Album: %d picture(s)", s_album_count);
    /* Fisher-Yates shuffle when requested */
    if (shuffle && s_album_count > 1) {
        for (int i = (int)s_album_count - 1; i > 0; i--) {
            int j = (int)(esp_random() % (uint32_t)(i + 1));
            char tmp[MAX_ALBUM_PATH];
            memcpy(tmp,                  s_album_files[j], MAX_ALBUM_PATH);
            memcpy(s_album_files[j],     s_album_files[i], MAX_ALBUM_PATH);
            memcpy(s_album_files[i],     tmp,              MAX_ALBUM_PATH);
        }
    }
    s_album_loaded = true;
}

/* Scan /spiffs/images/themes/, build a sorted rotation pool (filtered to the
 * user's selection when sel_count > 0), then advance cfg->theme to the next
 * entry.  Called at most once per theme_rotation_interval_s — the SPIFFS scan
 * cost is negligible at that frequency.  No mutex needed: called only from
 * the display task; config_set_theme() handles its own mutex for the write. */
#define MAX_THEMES_ROT     48
#define THEME_NAME_MAX_ROT 32

static void advance_theme(const char *current_theme,
                          uint8_t sel_count,
                          const char sel[][THEME_NAME_MAX_ROT])
{
    /* 1. Collect all installed theme directory names */
    char all[MAX_THEMES_ROT][THEME_NAME_MAX_ROT];
    int  total = 0;
    /* Built-in procedural themes ship with no /images/themes/ asset folder —
     * same special-case list api_themes() in web_server.c injects for the
     * web UI's theme dropdown. Without this, one of these could be checked
     * in Theme Rotation but never actually reached: the pool below is built
     * by intersecting the user's selection against this disk scan, so a
     * theme absent from the scan can never appear in the pool regardless of
     * what's selected. "WeatherLive Demo" is deliberately NOT included here
     * — it's a showcase-only theme (accelerated day/night, auto-cycles every
     * weather condition), never meant for real-world rotation, and this is
     * also what the sel_count==0 ("rotate all installed themes") branch
     * below draws from, so leaving it out here keeps it out of that case too. */
    strncpy(all[total], "WeatherLive", THEME_NAME_MAX_ROT - 1);
    all[total][THEME_NAME_MAX_ROT - 1] = '\0'; total++;
    strncpy(all[total], "DotMatrix", THEME_NAME_MAX_ROT - 1);
    all[total][THEME_NAME_MAX_ROT - 1] = '\0'; total++;
    strncpy(all[total], "Segments", THEME_NAME_MAX_ROT - 1);
    all[total][THEME_NAME_MAX_ROT - 1] = '\0'; total++;
    DIR *dp = opendir("/spiffs/images/themes");
    if (dp) {
        struct dirent *e;
        while ((e = readdir(dp)) && total < MAX_THEMES_ROT) {
            if (e->d_type == DT_DIR && e->d_name[0] != '.') {
                strncpy(all[total], e->d_name, THEME_NAME_MAX_ROT - 1);
                all[total][THEME_NAME_MAX_ROT - 1] = '\0';
                total++;
            }
        }
        closedir(dp);
    }
    /* 2. Insertion sort (matches api_themes() in web_server.c) */
    for (int i = 1; i < total; i++) {
        char tmp[THEME_NAME_MAX_ROT];
        strncpy(tmp, all[i], THEME_NAME_MAX_ROT);
        int j = i - 1;
        while (j >= 0 && strcmp(all[j], tmp) > 0) {
            strncpy(all[j + 1], all[j], THEME_NAME_MAX_ROT);
            j--;
        }
        strncpy(all[j + 1], tmp, THEME_NAME_MAX_ROT);
    }
    /* 3. Build rotation pool */
    char pool[MAX_THEMES_ROT][THEME_NAME_MAX_ROT];
    int  pool_count = 0;
    if (sel_count == 0) {
        /* All installed themes */
        for (int i = 0; i < total; i++) {
            strncpy(pool[pool_count], all[i], THEME_NAME_MAX_ROT - 1);
            pool[pool_count][THEME_NAME_MAX_ROT - 1] = '\0';
            pool_count++;
        }
    } else {
        /* Intersection: only selected themes that are actually installed */
        for (int i = 0; i < total; i++) {
            for (int s = 0; s < sel_count; s++) {
                if (strcmp(all[i], sel[s]) == 0) {
                    strncpy(pool[pool_count], all[i], THEME_NAME_MAX_ROT - 1);
                    pool[pool_count][THEME_NAME_MAX_ROT - 1] = '\0';
                    pool_count++;
                    break;
                }
            }
        }
    }
    if (pool_count <= 1) return;  /* nothing to cycle */

    /* 4. Find current theme; advance with wrap-around */
    int cur = -1;
    for (int i = 0; i < pool_count; i++) {
        if (strcmp(pool[i], current_theme) == 0) { cur = i; break; }
    }
    int next = (cur < 0) ? 0 : (cur + 1) % pool_count;
    config_set_theme(pool[next]);
    ESP_LOGI(TAG, "Theme rotation: \"%s\"", pool[next]);
}

static void render_album(const nextube_config_t *cfg,
                         TickType_t *last_switch, bool force)
{
    album_load_list(cfg->album_shuffle);
    if (s_album_count == 0) {
        for (int i = 0; i < LCD_COUNT; i++) {
            /* Skip masked tubes — burn-in/snow will cover them anyway. */
            if (!((s_burnin_mask | s_snow_mask) & (1u << i)))
                display_fill(i, 0x0000);
        }
        return;
    }
    uint32_t interval_ms = cfg->album_switch_ms ? cfg->album_switch_ms : 2000;
    TickType_t now = xTaskGetTickCount();
    if (force || (now - *last_switch) >= pdMS_TO_TICKS(interval_ms)) {
        *last_switch = now;
        /* Each tube shows a different image offset by its position, creating a
         * sliding-window effect.  With fewer images than tubes the list wraps
         * naturally so some images repeat — no special-casing needed. */
        for (int i = 0; i < LCD_COUNT; i++) {
            const char *f = s_album_files[(s_album_index + i) % s_album_count];
            ESP_LOGD(TAG, "Album: tube %d shows %s", i + 1, f);
            display_show_image(i, f);
        }
        s_album_index = (s_album_index + 1) % s_album_count;
    }
}

/* ── Weather mode ───────────────────────────────────────────────────── */
/*
 * Layout: [TT][TT][unit][HH][HH][icon]
 *   Layout (see render_weather() for full table):
 *     positive 1-digit      : [blank][blank][units][C/F][icon]
 *     positive 2-digit      : [blank][tens][units][C/F][icon]
 *     negative 1-digit      : [blank][-][units][C/F][icon]
 *     negative 2-digit      : [-][tens][units][C/F][icon]
 *   Leading zeros are blank.  Negative temps suppress humidity entirely.
 *   All blank slots use AMPM/blank.jpg for a theme-consistent appearance.
 *   Unit: AMPM/blank.jpg OR-composited with Temperature/degreec.jpg or degreef.jpg
 *   tube  5   : weather icon from MultiInfo/Weather/{icon}.jpg
 *
 * Actual SPIFFS filenames (must match exactly):
 *   Temperature/ : degreec  degreef  minus
 *   AMPM/        : blank  (used as base layer; degreec/f OR-composited on top)
 *   Weather/     : sun  fewClouds  overcastClouds  fog
 *                  rain  snow  squalls  thunderstorm
 *                  sand  tornado  volcanicAsh
 */
/* ── Sun animation shared state ─────────────────────────────────────────────
 * File-scope so wx_sun_anim_frame (LCD path) and wx_sun_anim_frame_buf
 * (WL buffer path) advance the same counter without double-stepping.        */
static float s_sun_pos = 30.0f;  /* sun starts at horizon — visible from first frame */
static int   s_sun_ph  = 0;
static int   s_sun_cnt = 0;
static bool  s_sun_solo = false;   /* split sunrise / sunset screens: one sun on screen, so advance on its own call */

/* Restarts the rise from the horizon. Called whenever the Sun panel becomes
 * newly visible — this animation's state only advances while the panel is
 * on screen and otherwise carries over untouched, so without a reset a
 * visit can begin mid-way through its ~2s pause at the top of the rise,
 * looking like the disc is frozen on arrival. */
static void wx_sun_anim_reset(void)
{
    s_sun_pos = 30.0f;
    s_sun_ph  = 0;
    s_sun_cnt = 0;
}

/* Composite a u8g2 tile buffer into an RGB565 framebuffer in place.
 * Lit bits (1) write fg color; unlit bits leave the background pixel
 * already in fb unchanged.  fg is raw RGB565 — display_show_digit applies
 * per-tube brightness/gamma when the complete buffer is sent to the LCD.
 * Buffer layout: tile[(row/8)*128 + col], bit = row%8 (u8g2 vertical 1bpp). */
static void wl_blit_tile_into_fb(uint8_t *fb, const uint8_t *tile,
                                  int rows, int y0, uint16_t fg)
{
    const int BUF_W = 128;
    uint8_t fh = (uint8_t)(fg >> 8), fl = (uint8_t)(fg & 0xFF);
    for (int row = 0; row < rows; row++) {
        int ay = y0 + row;
        if (ay < 0 || ay >= LCD_HEIGHT) continue;
        for (int col = 0; col < LCD_WIDTH; col++) {
            if ((tile[(row / 8) * BUF_W + col] >> (row % 8)) & 1) {
                int idx = (ay * LCD_WIDTH + col) * 2;
                fb[idx]     = fh;
                fb[idx + 1] = fl;
            }
        }
    }
}

/* Soft "glow" bloom around a u8g2 tile's lit pixels, blended into fb before
 * the crisp foreground is drawn over it — shared by the sun/ray, mountain,
 * and time-text blooms (wx_sun_anim_frame_buf(), wx_sun_draw_time_buf(),
 * wl_sun_icon()). Same 5x5 falloff everywhere; callers differ only in which
 * tile rows to scan and how far the blur reaches.
 *
 * src_row_lo/hi: tile row range (relative to y0) to scan for lit pixels —
 *   lets a caller bloom just one zone of a shared tile (e.g. sky vs mountain).
 * dy_lo/hi: vertical blur reach in px (asymmetric -1..2 for the mountain
 *   bloom — see that call site).
 * ny_lo: lowest absolute fb row the blur may touch — y0 for a windowed
 *   multi-pass render (don't bleed into an already-blitted earlier pass),
 *   0 for a single-shot render like the time text.
 *
 * Skips a neighbor already lit in the tile: the foreground pass right after
 * this overwrites every lit pixel anyway, so blooming onto one is wasted
 * work — for a filled disc or triangle this cuts blends to roughly the
 * boundary ring. Only applied when safely in range (tile rows are always
 * freshly cleared, so out-of-range just falls back to blending regardless —
 * never wrong, just occasionally less optimal at a tile's edge). */
static void wx_blit_glow_bloom(uint8_t *fb, const uint8_t *tile, int y0,
                                int src_row_lo, int src_row_hi,
                                int dy_lo, int dy_hi, int ny_lo,
                                int r, int g, int b)
{
    const int BUF_W = 128;
    for (int ry = src_row_lo; ry < src_row_hi; ry++) {
        int fy = y0 + ry;
        if (fy < 0 || fy >= LCD_HEIGHT) continue;
        for (int rx = 0; rx < LCD_WIDTH; rx++) {
            if (!((tile[(ry / 8) * BUF_W + rx] >> (ry % 8)) & 1)) continue;
            for (int dy = dy_lo; dy <= dy_hi; dy++) {
                int ny = fy + dy;
                if (ny < ny_lo || ny >= LCD_HEIGHT) continue;
                int ty = ry + dy;
                for (int dx = -2; dx <= 2; dx++) {
                    int d2 = dx * dx + dy * dy;
                    if (d2 == 0 || d2 > 5) continue;
                    int nx = rx + dx;
                    if (nx < 0 || nx >= LCD_WIDTH) continue;
                    if (ty >= 0 && ty < 64 &&
                        ((tile[(ty / 8) * BUF_W + nx] >> (ty % 8)) & 1))
                        continue;   /* overwritten by the fg blit anyway */
                    wl_blend_px(fb + (ny * LCD_WIDTH + nx) * 2, r, g, b,
                                (d2 <= 2) ? 180 : 90);
                }
            }
        }
    }
}

/* Advances the shared sun-animation position (once per frame, on the
 * rising=true call only) and returns this tube's current sun Y position.
 * Shared by wx_sun_anim_frame() (tube-direct) and wx_sun_anim_frame_buf()
 * (fb-direct, WeatherLive sky) — both drive the same two-tube animation
 * from one shared s_sun_pos/s_sun_ph/s_sun_cnt state so it's never
 * double-advanced (see wx_sun_anim_frame's doc comment for the full
 * rise/set travel-distance explanation). */
static float wx_sun_advance(bool rising)
{
    if (rising || s_sun_solo) {
        if (s_sun_ph == 0) {
            s_sun_pos += 2.25f;
            if (s_sun_pos >= 110.0f) { s_sun_pos = 110.0f; s_sun_ph = 1; s_sun_cnt = 0; }
        } else {
            if (++s_sun_cnt >= 40) { s_sun_ph = 0; s_sun_pos = 30.0f; }
        }
    }
    return rising ? (150.0f - s_sun_pos) : (40.0f + s_sun_pos);
}

/* Draws one pass's disc + rays + horizon-mask + horizon-line into s_u8g2 —
 * steps 1-4 of wx_sun_anim_frame()'s 5-step layout (see its doc comment),
 * byte-identical between the tube-direct and fb-direct render paths.
 * Step 5 (mountains) and the final blit are left to each caller: the
 * fb-direct path interleaves a shadow-bloom pass with the mountain draw
 * order (sun glow behind mountains) that the tube-direct path doesn't have,
 * so unlike steps 1-4 they aren't safe to share without either duplicating
 * that ordering dependency here or forcing it onto the tube-direct path
 * too. Neither caller needs bSun/bHor past this point, so they're kept
 * local rather than returned. */
static void wx_sun_anim_pass_core(int y0, int nrow, float sy, int HY, int SR)
{
    int bSun = (int)sy - y0;
    int bHor = HY      - y0;

    u8g2_ClearBuffer(&s_u8g2);
    u8g2_SetDrawColor(&s_u8g2, 1);

    if (bSun >= 0) {
        u8g2_DrawDisc(&s_u8g2, 40, (u8g2_uint_t)bSun, (u8g2_uint_t)SR,
                      U8G2_DRAW_ALL);
    } else if (bSun > -SR) {
        int visible = bSun + SR;
        for (int row = 0; row < visible; row++) {
            int dy = row - bSun;
            int hw = (int)sqrtf((float)(SR * SR - dy * dy));
            u8g2_DrawHLine(&s_u8g2, (u8g2_uint_t)(40 - hw), (u8g2_uint_t)row,
                           (u8g2_uint_t)(2 * hw + 1));
        }
    }

    if (bSun >= 0) {
        /* i=1..5: skip horizontal rays (i=0 left, i=6 right) — see
         * wx_sun_anim_frame's comment for why. */
        for (int i = 1; i < 6; i++) {
            float ang = (float)M_PI + (float)i * ((float)M_PI / 6.0f);
            float ca  = cosf(ang), sa = sinf(ang);
            int rx0 = 40   + (int)(ca * (float)(SR + 3));
            int ry0 = bSun + (int)(sa * (float)(SR + 3));
            int rx1 = 40   + (int)(ca * (float)(SR + 11));
            int ry1 = bSun + (int)(sa * (float)(SR + 11));
            if ((ry0 < 0 && ry1 < 0) || (ry0 >= nrow && ry1 >= nrow)) continue;
            if (ry0 < 0) ry0 = 0;
            if (ry1 < 0) ry1 = 0;
            u8g2_DrawLine(&s_u8g2, (u8g2_uint_t)rx0, (u8g2_uint_t)ry0,
                          (u8g2_uint_t)rx1, (u8g2_uint_t)ry1);
        }
    }

    u8g2_SetDrawColor(&s_u8g2, 0);
    if (bHor < 0) {
        u8g2_DrawBox(&s_u8g2, 0, 0, 80, (u8g2_uint_t)nrow);
    } else if (bHor < nrow) {
        int mask_h = nrow - bHor - 1;
        if (mask_h > 0)
            u8g2_DrawBox(&s_u8g2, 0, (u8g2_uint_t)(bHor + 1),
                         80, (u8g2_uint_t)mask_h);
    }
    u8g2_SetDrawColor(&s_u8g2, 1);

    if (bHor >= 0 && bHor < nrow)
        u8g2_DrawHLine(&s_u8g2, 0, (u8g2_uint_t)bHor, 80);
}

/* ── wx_sun_anim_frame ───────────────────────────────────────────────────────
 * Animated sunrise/sunset for Weather Panel 2.
 *   tube 0 (rising=true)  — sun rises from below horizon, pauses at top, loops
 *   tube 4 (rising=false) — sun holds briefly at top then descends, loops
 *
 * The U8g2 frame buffer is 128×64 rows; the tube LCD is 80×160.  Three passes
 * cover the full tube height; each pass translates tube-absolute coordinates
 * into buffer coordinates by subtracting the pass start row (y0).  U8g2 clips
 * any disc/ray pixel whose buffer coord falls outside the window.
 *
 * Rendering layers per pass (matching the user's Arduino/U8g2 sketch):
 *   1. Full sun disc (U8G2_DRAW_ALL) — clipped when outside this pass window
 *   2. Seven rays at π … 2π (left → up → right)
 *   3. Black mask erasing everything below the horizon line
 *   4. Horizon line
 *   5. Two mountain triangles (pass 1 only — tube rows 64–127 contain them)
 *
 * fg: theme foreground color (sun disc, rays, horizon, mountains).
 * bg: theme blank.jpg decoded RGB565 image (or NULL → solid black).  Passed
 *     through to ht_blit_at(); where U8g2 bit=0 the background image pixel is
 *     shown, giving the sky area the theme's texture.                         */
static void wx_sun_anim_frame(int tube, bool rising, uint16_t fg,
                               const uint8_t *bg)
{
    /* ── Shared animation state — both tubes driven by a single position ────
     *
     * s_pos is the distance (px) the suns have travelled from their start:
     *   Sunrise (tube 0): sy = 150 − s_pos   (bottom → top as s_pos grows)
     *   Sunset  (tube 4): sy =  40 + s_pos   (top → bottom as s_pos grows)
     *
     * At any frame: rise_y + set_y = 190 — the two suns are always at
     * complementary heights.  They cross the horizon (HY=110) simultaneously
     * at s_pos ≈ 40, so one sun emerges from the mountains exactly as the
     * other disappears behind them.
     *
     * State is advanced only on the rising=true call (tube 0) so that both
     * tubes read the same s_pos within the same render frame — see
     * wx_sun_advance(). */
    const int HY = 110;      /* tube-absolute Y of horizon line */
    const int SR = 10;       /* sun disc radius                 */
    float sy = wx_sun_advance(rising);

    /* ── 3-pass render covering the full 160-px tube ── */
    static const int STARTS[3] = {0,  64, 128};
    static const int ROWS  [3] = {64, 64,  32};

    for (int p = 0; p < 3; p++) {
        int y0   = STARTS[p];
        int nrow = ROWS[p];

        /* Steps 1-4 (disc/rays/mask/horizon) — see wx_sun_anim_pass_core()
         * for the negative-bSun cast pitfall ("downward lines" artifact)
         * and the horizontal-ray skip ("shadow line" artifact) this guards
         * against. */
        wx_sun_anim_pass_core(y0, nrow, sy, HY, SR);

        /* ── 5. Mountain silhouettes — only in pass 1 (tube rows 64–127) ──
         * Mountain left:  vertices (5,110)(20,90)(35,110) → buf (5,46)(20,26)(35,46)
         * Mountain right: vertices (40,110)(60,95)(80,110) → buf (40,46)(60,31)(80,46)
         * Bases coincide with the horizon line (buffer row 46 in pass 1).     */
        if (p == 1) {
            u8g2_DrawTriangle(&s_u8g2,
                               5,  (int16_t)(110 - y0),
                              20,  (int16_t)( 90 - y0),
                              35,  (int16_t)(110 - y0));
            u8g2_DrawTriangle(&s_u8g2,
                              40,  (int16_t)(110 - y0),
                              60,  (int16_t)( 95 - y0),
                              80,  (int16_t)(110 - y0));
        }

        /* Blit: fg-color where U8g2 bit=1, bg image where bit=0 (bg=NULL → black) */
        ht_blit_at(tube, u8g2_GetBufferPtr(&s_u8g2), nrow, y0, fg, bg);
    }
}

/* Buffer-path variant of wx_sun_anim_frame for the WeatherLive sky case.
 * Runs the same 3-pass draw loop but composites directly into fb (RGB565)
 * instead of issuing 3 partial LCD window writes.  Shares s_sun_pos/s_sun_ph/
 * s_sun_cnt with wx_sun_anim_frame (via wx_sun_advance()) so state is never
 * double-advanced. Caller must call display_show_digit() for the single
 * SPI blit. Same bSun negative-cast guards and horizontal-ray skip as
 * wx_sun_anim_frame (shared via wx_sun_anim_pass_core()) — see that
 * function's comments for why they're needed. */
static void wx_sun_anim_frame_buf(uint8_t *fb, bool rising, uint16_t fg)
{
    const int HY = 110;
    const int SR = 10;
    float sy = wx_sun_advance(rising);

    static const int STARTS[3] = {0,  64, 128};
    static const int ROWS  [3] = {64, 64,  32};

    for (int p = 0; p < 3; p++) {
        int y0   = STARTS[p];
        int nrow = ROWS[p];

        wx_sun_anim_pass_core(y0, nrow, sy, HY, SR);

        /* Shadow bloom #1 — sun disc + rays only (mountains not drawn yet).
         * Covers the sky zone (fy < HY-20) with full 360° bloom.
         * ny < y0 clip prevents shadow from bleeding backward into a previous
         * pass's already-blitted fb region (fixes the visible "shadow line"
         * that appeared each time the disc crossed the pass-0/pass-1 boundary
         * at tube y=64). */
        if (wl_shadow_on()) {
            /* Sky zone only (fy < HY-20); mountain zone handled below. */
            int hi = HY - 20 - y0;
            if (hi > nrow) hi = nrow;
            if (hi > 0)
                wx_blit_glow_bloom(fb, u8g2_GetBufferPtr(&s_u8g2), y0, 0, hi,
                                   -2, 2, y0,
                                   s_wl_shadow_r, s_wl_shadow_g, s_wl_shadow_b);
        }

        /* Draw mountains after sun shadow so the mountain fill sits on top of
         * the sun's glow (correct z-order: sun glow behind mountains). */
        if (p == 1) {
            u8g2_DrawTriangle(&s_u8g2,
                               5,  (int16_t)(110 - y0),
                              20,  (int16_t)( 90 - y0),
                              35,  (int16_t)(110 - y0));
            u8g2_DrawTriangle(&s_u8g2,
                              40,  (int16_t)(110 - y0),
                              60,  (int16_t)( 95 - y0),
                              80,  (int16_t)(110 - y0));
        }

        /* Shadow bloom #2 — mountain zone (fy >= HY-20, fy < HY), pass 1 only.
         * dy starts at -1 (1px upward) to give the peaks a thin outline shadow
         * without pushing a visible band high into the open sky. */
        if (wl_shadow_on() && p == 1) {
            int mry0 = HY - 20 - y0;
            if (mry0 < 0) mry0 = 0;
            int mry1 = HY - y0;
            if (mry1 > nrow) mry1 = nrow;
            if (mry1 > mry0)
                wx_blit_glow_bloom(fb, u8g2_GetBufferPtr(&s_u8g2), y0, mry0, mry1,
                                   -1, 2, y0,
                                   s_wl_shadow_r, s_wl_shadow_g, s_wl_shadow_b);
        }

        wl_blit_tile_into_fb(fb, u8g2_GetBufferPtr(&s_u8g2), nrow, y0, fg);
    }
}

/* Renders "HH:MM" into s_u8g2 (logisoso24, centred horizontally) — shared
 * by wx_sun_draw_time() (tube-direct) and wx_sun_draw_time_buf() (fb-direct,
 * WeatherLive sky), which need the identical text layout and differ only
 * in the final blit (and the buf path's added shadow bloom). Returns
 * glyph_h (ascent - descent), the row count the caller should blit. */
static int wx_sun_text_layout(const char *timestr)
{
    u8g2_ClearBuffer(&s_u8g2);
    u8g2_SetFont(&s_u8g2, u8g2_font_logisoso24_tf);
    int ascent  = (int)u8g2_GetAscent(&s_u8g2);
    int descent = (int)u8g2_GetDescent(&s_u8g2);   /* negative */
    int glyph_h = ascent - descent;
    u8g2_uint_t tw = u8g2_GetStrWidth(&s_u8g2, timestr);
    int tx = ((int)LCD_WIDTH - (int)tw) / 2;
    if (tx < 0) tx = 0;
    u8g2_DrawStr(&s_u8g2, (u8g2_uint_t)tx, (u8g2_uint_t)ascent, timestr);
    return glyph_h;
}

/* ── wx_sun_draw_time ────────────────────────────────────────────────────────
 * Render "HH:MM" time centred both axes in a full 80×160 tube (logisoso28).
 * bg: decoded RGB565 background (LCD_WIDTH × LCD_HEIGHT); NULL = solid black. */
static void wx_sun_draw_time(int tube, const char *timestr, uint16_t fg,
                              const uint8_t *bg)
{
    int glyph_h = wx_sun_text_layout(timestr);
    int y_tube = (LCD_HEIGHT - glyph_h) / 2;
    ht_blit_at(tube, u8g2_GetBufferPtr(&s_u8g2), glyph_h, y_tube, fg, bg);
}

/* Buffer-path variant of wx_sun_draw_time for the WeatherLive sky case.
 * Composites the time string into fb so the caller can do a single
 * display_show_digit() instead of the double-write (full sky then text
 * overlay) that causes text to flicker at 20 Hz over an animated sky.     */
static void wx_sun_draw_time_buf(uint8_t *fb, const char *timestr, uint16_t fg)
{
    int glyph_h = wx_sun_text_layout(timestr);
    int y0_t = (LCD_HEIGHT - glyph_h) / 2;
    if (wl_shadow_on()) {
        wx_blit_glow_bloom(fb, u8g2_GetBufferPtr(&s_u8g2), y0_t, 0, glyph_h,
                           -2, 2, 0,
                           s_wl_shadow_r, s_wl_shadow_g, s_wl_shadow_b);
    }
    wl_blit_tile_into_fb(fb, u8g2_GetBufferPtr(&s_u8g2), glyph_h, y0_t, fg);
}

/* ── render_weather_sun ──────────────────────────────────────────────────────
 * Weather panel 2 — Sunrise & Sunset:
 *   tube 0 : animated sunrise (sun rises from mountains, loops)
 *   tube 1 : sunrise time "HH:MM"
 *   tube 2 : blank
 *   tube 3 : blank
 *   tube 4 : animated sunset  (sun descends into mountains, loops)
 *   tube 5 : sunset  time "HH:MM"
 *
 * anim_only=false (full redraw): renders all 6 tubes.  Called on first draw,
 *   mode/theme/time changes, or panel switch.
 * anim_only=true  (animation tick): only advances and blits tubes 0 and 4.
 *   Called every 50 ms tick while the sun panel is active, keeping the static
 *   tubes (1, 2, 3, 5) stable without unnecessary SPI writes.
 *
 * Solar times from NOAA algorithm; "--:--" fallback while geocoding pending.  */

/* WeatherLive background helpers for weather-mode panels.
 * Paint the live sky into wl_fb() for the given tube and blit to the LCD.
 * wl_tube_sky  → sky only (blank slot replacement).
 * wl_tube_str  → sky + centred text in the current WL font color (digit/symbol replacement). */
static void wl_tube_sky(int tube)
{
    /* Skip any tube held by the color-cycle or snow burn-in — it gets
     * overwritten by display_fill()/display_fill_snow() in the display task
     * right after normal rendering anyway (see the identical guard and
     * comment in display_show_image()). Avoids a push-then-immediately-
     * overwrite flicker race. */
    if ((s_burnin_mask | s_snow_mask) & (1u << tube)) return;
    if (!s_wl_scene_valid) { display_fill(tube, 0x0000); return; }
    uint8_t *fb = wl_fb();
    if (!fb) { display_fill(tube, 0x0000); return; }
    wl_paint_background(fb, tube, &s_wl_last_scene);
    display_show_digit(tube, fb, LCD_WIDTH, LCD_HEIGHT);
}
static void wl_tube_str(int tube, const uint8_t *font, const char *str, int by)
{
    /* Skip any tube held by the color-cycle or snow burn-in — it gets
     * overwritten by display_fill()/display_fill_snow() in the display task
     * right after normal rendering anyway (see the identical guard and
     * comment in display_show_image()). Avoids a push-then-immediately-
     * overwrite flicker race. */
    if ((s_burnin_mask | s_snow_mask) & (1u << tube)) return;
    if (!s_wl_scene_valid) { display_fill(tube, 0x0000); return; }
    uint8_t *fb = wl_fb();
    if (!fb) { display_fill(tube, 0x0000); return; }
    wl_paint_background(fb, tube, &s_wl_last_scene);
    /* Single ASCII characters use the same 2× bilinear glyph path as the clock,
     * so digits/symbols in additional modes match the clock's visual scale.
     * Multi-byte or multi-char strings (e.g. "°C") use the 1× text path. */
    if (str[0] != '\0' && str[1] == '\0')
        wl_glyph(fb, str[0]);
    else
        wl_text(fb, 40, by, font, str, s_wl_font_r, s_wl_font_g, s_wl_font_b, 0);
    display_show_digit(tube, fb, LCD_WIDTH, LCD_HEIGHT);
}

/* When Custom clock face is active with a real theme background, assets such as
 * blank.jpg, digit images, and icons are loaded from custom_bg instead of theme. */
static const char *effective_bg_theme(const nextube_config_t *cfg)
{
    if (cfg->clock_face[0] != '\0' &&
        strcmp(cfg->clock_face, "custom") == 0 &&
        cfg->custom_bg[0] != '\0' &&
        strncmp(cfg->custom_bg, "WeatherLive", 11) != 0 &&
        strcmp(cfg->custom_bg, "CustomColor") != 0)
        return cfg->custom_bg;
    return cfg->theme;
}

/* Resolves the effective background theme AND scopes wl_text()'s DotMatrix
 * branch to it — every Weather Mode panel renderer below needs both of
 * these together as its first step, and each used to do so with its own
 * copy of this same two-line preamble. */
static const char *wx_panel_prep(const nextube_config_t *cfg)
{
    const char *th = effective_bg_theme(cfg);
    s_wl_dm_active = !strcmp(th, "DotMatrix");   /* scope wl_text()'s dm branch to this frame */
    return th;
}

/* Sunrise and sunset as minutes of the day, for the weather pages. The NOAA calculation depends only on the date and the location, and these
 * pages redraw up to 20 times a second on an animated sky, so it is worked out once per day (or when the location or the DST state changes). Returns false
 * until a location is known. */
static bool wx_sun_times(const struct tm *t, int *rise_min, int *set_min)
{
    static int   s_year = -1, s_yday = -1, s_dst = -1, s_rise, s_set;
    static float s_lat, s_lon;
    float lat, lon;
    if (!weather_get_location(&lat, &lon)) return false;
    if (s_year != t->tm_year || s_yday != t->tm_yday || s_dst != t->tm_isdst || lat != s_lat || lon != s_lon) {
        sun_calc_solar(lat, lon, t, &s_rise, &s_set);
        s_year = t->tm_year;  s_yday = t->tm_yday;  s_dst = t->tm_isdst;  s_lat = lat;  s_lon = lon;
    }
    *rise_min = s_rise;
    *set_min  = s_set;
    return true;
}

/* ── Large sunrise / sunset (option "weather_sun_split") ─────────────────────────────────────────────────────────────
 * Two screens instead of one small-text screen: the sunrise time, then the sunset time (the Hi / Lo sub-rotation of panel 4). Laid out
 * like the clock, so it reads from across the room: [animated sun] [H] [H] [:] [M] [M], on every theme. 12H drops AM / PM, the icon
 * says which time it is. */
static void wx_show_glyph(int tube, int code, const char *th, bool wl_sky)   /* 0-9 digit, -1 blank, -2 colon, -3 minus */
{
    char path[128], ds[4];
    if (wl_sky) {
        if (code == -1) { wl_tube_sky(tube); return; }
        if (code >= 0) snprintf(ds, sizeof(ds), "%d", code % 10);
        else           snprintf(ds, sizeof(ds), "%s", code == -2 ? ":" : "-");
        wl_tube_str(tube, u8g2_font_logisoso46_tf, ds, 100);
        return;
    }
    if (code == -1)      display_show_ampm(tube, "blank", th);
    else if (code == -2) display_show_ampm(tube, "colon", th);
    else if (code == -3) { display_path_temperature(path, sizeof(path), th, "minus"); display_show_image(tube, path); }
    else                 { display_path_number(path, sizeof(path), th, code % 10); display_show_image(tube, path); }
}

static void wx_sun_split(const nextube_config_t *cfg, const struct tm *t, bool anim_only, bool sunset, const char *th,
                         bool wl_sky, uint8_t *wl_bgfb, uint16_t fg, const uint8_t *bg)
{
    if (!anim_only) {
        int mins = -1;
        int rise_min = 0, set_min = 0;
        if (wx_sun_times(t, &rise_min, &set_min)) mins = sunset ? set_min : rise_min;
        int d[4] = { -3, -3, -3, -3 };   /* no time yet (no location, or no sunrise / sunset today): dashes */
        if (mins >= 0) {
            int h = (mins / 60) % 24;
            if (strcmp(cfg->time_type, "12H") == 0) { h %= 12; if (h == 0) h = 12; }
            d[0] = (h / 10 == 0 && !cfg->leading_zero) ? -1 : h / 10;
            d[1] = h % 10;
            d[2] = (mins % 60) / 10;
            d[3] = mins % 10;
        }
        wx_show_glyph(1, d[0], th, wl_sky);
        wx_show_glyph(2, d[1], th, wl_sky);
        wx_show_glyph(3, -2,   th, wl_sky);
        wx_show_glyph(4, d[2], th, wl_sky);
        wx_show_glyph(5, d[3], th, wl_sky);
    }

    /* Tube 0: the sun, every frame. DotMatrix gets the same static arrow as the other sunrise / sunset panels. */
    if (s_wl_dm_active) {
        uint8_t *fb = wl_fb();
        if (!fb) return;
        memset(fb, 0, (size_t)LCD_WIDTH * LCD_HEIGHT * 2);
        dm_draw_glyph(fb, 40, 80, sunset ? DM_CP_ICON_SUNSET : DM_CP_ICON_SUNRISE, 9, 2, true,
                      s_dm_on_r, s_dm_on_g, s_dm_on_b, s_dm_off_r, s_dm_off_g, s_dm_off_b);
        display_show_digit(0, fb, LCD_WIDTH, LCD_HEIGHT);
    } else if (wl_sky && wl_bgfb) {
        wl_paint_background(wl_bgfb, 0, &s_wl_last_scene);
        wx_sun_anim_frame_buf(wl_bgfb, !sunset, fg);
        display_show_digit(0, wl_bgfb, LCD_WIDTH, LCD_HEIGHT);
    } else {
        wx_sun_anim_frame(0, !sunset, fg, bg);
    }
}

static void render_weather_sun(const nextube_config_t *cfg, const struct tm *t,
                                bool anim_only, int phase)
{
    s_sun_solo = cfg->weather_sun_split;
    const char *th = wx_panel_prep(cfg);
    bool wl_sky = cx_is_wl_sky(cfg) && s_wl_scene_valid;
    uint8_t *wl_bgfb = wl_sky ? wl_fb() : NULL;

    uint16_t fg;
    const uint8_t *bg = NULL;
    char bg_path[256];
    if (wl_sky) {
        fg = wl_rgb565(s_wl_font_r, s_wl_font_g, s_wl_font_b);
    } else {
        /* DotMatrix has no Numbers/1.jpg to sample — ht_sample_theme_color()
         * would silently fall back to hardcoded white instead of the
         * configured dot color (on). */
        fg = s_wl_dm_active ? wl_rgb565(s_dm_on_r, s_dm_on_g, s_dm_on_b)
                             : ht_sample_theme_color(th);
        snprintf(bg_path, sizeof(bg_path), "/images/themes/%s/AMPM/blank.jpg", th);
        int bg_w = 0, bg_h = 0;
        bg = img_cache_get(bg_path, &bg_w, &bg_h);
        if (bg_w != LCD_WIDTH || bg_h != LCD_HEIGHT) bg = NULL;
    }

    if (cfg->weather_sun_split) {   /* phase 0 = sunrise, 1 = sunset */
        wx_sun_split(cfg, t, anim_only, phase == 1, th, wl_sky, wl_bgfb, fg, bg);
        return;
    }

    if (s_wl_dm_active) {
        /* wx_sun_draw_time()/wx_sun_draw_time_buf() draw with raw u8g2 calls
         * (not wl_text()), so they don't get dot-matrix text for free like
         * most of this file's shared panels — needs its own branch here.
         * The animation is replaced with a static up/down arrow (same as
         * the 24H_CX sunrise/sunset panel): a continuously-moving smooth
         * disc doesn't fit a blocky on/off grid, and animating it that way
         * would be a much bigger undertaking for a slowly-crossing sun. */
        uint8_t *fb = wl_fb();
        if (!anim_only) {
            char rise_str[8] = "--:--";
            char set_str[8]  = "--:--";
            int rise_min = 0, set_min = 0;
            if (wx_sun_times(t, &rise_min, &set_min)) {
                if (rise_min >= 0)
                    snprintf(rise_str, sizeof(rise_str), "%02d:%02d",
                             (rise_min / 60) % 24, rise_min % 60);
                if (set_min >= 0)
                    snprintf(set_str, sizeof(set_str), "%02d:%02d",
                             (set_min / 60) % 24, set_min % 60);
            }
            if (fb) {
                memset(fb, 0, (size_t)LCD_WIDTH * LCD_HEIGHT * 2);
                /* This tube is dedicated entirely to the time (the icon
                 * lives on its own tube 0/4) — the 7x14 grid always maps to
                 * a full tube at the standard cell=9/gap=2 pitch, same as
                 * every other full-tube glyph. */
                dm_draw_hhmm(fb, 40, 80, rise_str, 9, 2, s_dm_on_r, s_dm_on_g, s_dm_on_b, s_dm_off_r, s_dm_off_g, s_dm_off_b);
                display_show_digit(1, fb, LCD_WIDTH, LCD_HEIGHT);
            }
            /* Full grid of off-color cells, not a solid fill — same
             * "blank" pattern dm_render_asset() uses (a space character,
             * which dm_glyph_bits() maps to NULL/all-off), so these tubes
             * show individual unlit dots like every other DotMatrix glyph
             * instead of one flat rectangle. */
            if (fb) {
                memset(fb, 0, (size_t)LCD_WIDTH * LCD_HEIGHT * 2);
                dm_draw_glyph(fb, 40, 80, ' ', 9, 2, true,
                              s_dm_on_r, s_dm_on_g, s_dm_on_b, s_dm_off_r, s_dm_off_g, s_dm_off_b);
                display_show_digit(2, fb, LCD_WIDTH, LCD_HEIGHT);
                memset(fb, 0, (size_t)LCD_WIDTH * LCD_HEIGHT * 2);
                dm_draw_glyph(fb, 40, 80, ' ', 9, 2, true,
                              s_dm_on_r, s_dm_on_g, s_dm_on_b, s_dm_off_r, s_dm_off_g, s_dm_off_b);
                display_show_digit(3, fb, LCD_WIDTH, LCD_HEIGHT);
            } else {
                display_fill(2, wl_rgb565(s_dm_off_r, s_dm_off_g, s_dm_off_b));
                display_fill(3, wl_rgb565(s_dm_off_r, s_dm_off_g, s_dm_off_b));
            }
            if (fb) {
                memset(fb, 0, (size_t)LCD_WIDTH * LCD_HEIGHT * 2);
                dm_draw_hhmm(fb, 40, 80, set_str, 9, 2, s_dm_on_r, s_dm_on_g, s_dm_on_b, s_dm_off_r, s_dm_off_g, s_dm_off_b);
                display_show_digit(5, fb, LCD_WIDTH, LCD_HEIGHT);
            }
        }
        if (fb) {
            /* Dedicated sunrise/sunset icons, not the Hi/Lo panel's up/down
             * arrows — those are a separate, unrelated glyph pair. */
            memset(fb, 0, (size_t)LCD_WIDTH * LCD_HEIGHT * 2);
            dm_draw_glyph(fb, 40, 80, DM_CP_ICON_SUNRISE, 9, 2, true, s_dm_on_r, s_dm_on_g, s_dm_on_b, s_dm_off_r, s_dm_off_g, s_dm_off_b);
            display_show_digit(0, fb, LCD_WIDTH, LCD_HEIGHT);
            memset(fb, 0, (size_t)LCD_WIDTH * LCD_HEIGHT * 2);
            dm_draw_glyph(fb, 40, 80, DM_CP_ICON_SUNSET, 9, 2, true, s_dm_on_r, s_dm_on_g, s_dm_on_b, s_dm_off_r, s_dm_off_g, s_dm_off_b);
            display_show_digit(4, fb, LCD_WIDTH, LCD_HEIGHT);
        }
        return;
    }

    if (!anim_only) {
        char rise_str[8] = "--:--";
        char set_str[8]  = "--:--";

        int rise_min = 0, set_min = 0;
        if (wx_sun_times(t, &rise_min, &set_min)) {
            if (rise_min >= 0)
                snprintf(rise_str, sizeof(rise_str), "%02d:%02d",
                         (rise_min / 60) % 24, rise_min % 60);
            if (set_min >= 0)
                snprintf(set_str, sizeof(set_str), "%02d:%02d",
                         (set_min / 60) % 24, set_min % 60);
        }

        if (wl_sky && wl_bgfb) {
            /* Single LCD write per tube: composite text into buffer first,
             * then push sky+text in one shot — no 20 Hz text flicker.      */
            wl_paint_background(wl_bgfb, 1, &s_wl_last_scene);
            wx_sun_draw_time_buf(wl_bgfb, rise_str, fg);
            display_show_digit(1, wl_bgfb, LCD_WIDTH, LCD_HEIGHT);
            wl_tube_sky(2);
            wl_tube_sky(3);
            wl_paint_background(wl_bgfb, 5, &s_wl_last_scene);
            wx_sun_draw_time_buf(wl_bgfb, set_str, fg);
            display_show_digit(5, wl_bgfb, LCD_WIDTH, LCD_HEIGHT);
        } else {
            if (bg) {
                display_show_image(1, bg_path);
                display_show_image(5, bg_path);
            } else {
                display_fill(1, 0x0000);
                display_fill(5, 0x0000);
            }
            wx_sun_draw_time(1, rise_str, fg, bg);
            display_show_ampm(2, "blank", th);
            display_show_ampm(3, "blank", th);
            wx_sun_draw_time(5, set_str,  fg, bg);
        }
    }

    /* ── Animation tubes — rendered on every frame regardless of anim_only ── */
    if (wl_sky && wl_bgfb) {
        /* Pre-composite all 3 passes into the sky buffer, then one LCD write
         * per tube — eliminates 3 partial SPI windows and rolling-tear artefact. */
        wl_paint_background(wl_bgfb, 0, &s_wl_last_scene);
        wx_sun_anim_frame_buf(wl_bgfb, /*rising=*/true,  fg);
        display_show_digit(0, wl_bgfb, LCD_WIDTH, LCD_HEIGHT);
        wl_paint_background(wl_bgfb, 4, &s_wl_last_scene);
        wx_sun_anim_frame_buf(wl_bgfb, /*rising=*/false, fg);
        display_show_digit(4, wl_bgfb, LCD_WIDTH, LCD_HEIGHT);
    } else {
        wx_sun_anim_frame(0, /*rising=*/true,  fg, bg);
        wx_sun_anim_frame(4, /*rising=*/false, fg, bg);
    }
}

/* render_weather_wind – panel 3: wind speed.
 *
 * 2-digit layout (val < 100):
 *   [blank][wind-glyph][tens/blank][units][unit-label][blank]
 *      0        1           2         3        4          5
 *
 * 3-digit layout (val >= 100) — glyph shifts left to tube 0:
 *   [wind-glyph][hundreds][tens][units][unit-label][blank]
 *        0          1        2     3        4          5
 *
 * Glyph (tube 0 or 1) and unit-label (tube 4) are rendered procedurally into
 * the shared PSRAM framebuffer; digit tubes use standard theme images. */
static void render_weather_wind(const nextube_config_t *cfg)
{
    const char *th = wx_panel_prep(cfg);
    const weather_data_t *w = weather_get();
    int wind_kph = (w && w->valid) ? (int)lroundf(w->wind_kph) : 0;
    const char *unit = cfg->wind_unit[0] ? cfg->wind_unit : "km/h";

    int val; const char *label;
    if (strcmp(unit, "mph") == 0) {
        val = (int)lroundf((float)wind_kph * 0.621371f); label = "mph";
    } else if (strcmp(unit, "m/s") == 0) {
        val = (int)lroundf((float)wind_kph / 3.6f);       label = "m/s";
    } else {
        val = wind_kph;                                   label = "km/h";
    }
    if (val > 999) val = 999;

    bool three_digit = (val >= 100);
    int  glyph_tube  = three_digit ? 0 : 1;
    char path[128];
    bool wl_sky = cx_is_wl_sky(cfg) && s_wl_scene_valid;

    /* "Segments" has its own configured accent color (same as every other
     * Segments-drawn element — digits via seg_render_asset(), weather
     * icons, the CX wind panel's wl_wind_panel() call) — unlike every other
     * asset theme, where the streak glyph and unit label below are
     * deliberately plain white/pale-blue regardless of theme, same as the
     * humidity droplet's fixed blue. Without this, both ignored the user's
     * on-color entirely. */
    int wind_r = 255, wind_g = 255, wind_b = 255;
    int lbl_r = 210, lbl_g = 220, lbl_b = 235;   /* label's own original pale blue-white */
    if (!strcmp(th, "Segments")) {
        wind_r = lbl_r = s_seg_on_r; wind_g = lbl_g = s_seg_on_g; wind_b = lbl_b = s_seg_on_b;
    }

    /* Tube 0: blank (2-digit only) */
    if (!three_digit) {
        if (wl_sky) wl_tube_sky(0);
        else display_show_ampm(0, "blank", th);
    }

    /* Wind glyph — the same WX_WIND design as wl_wind_panel()'s tube 5/6 info
     * panel, at its standard full-tube placement (WX_Y0), so both wind
     * displays are visibly the same design. Pushed to tube 0 on 3-digit
     * values. */
    uint8_t *fb = wl_fb();
    if (fb) {
        if (wl_sky) {
            wl_paint_background(fb, glyph_tube, &s_wl_last_scene);
        } else {
            display_path_ampm(path, sizeof(path), th, "blank");
            seed_fb_blank(fb, path);
        }
        if (s_wl_dm_active) {
            /* Same dedicated wind glyph as wl_wind_panel()'s DotMatrix
             * branch, so both wind displays match. */
            dm_draw_glyph(fb, 40, 80, DM_CP_ICON_WIND, 9, 2, true,
                          s_dm_on_r, s_dm_on_g, s_dm_on_b, s_dm_off_r, s_dm_off_g, s_dm_off_b);
        } else {
            const size_t wn = sizeof(WX_WIND) / sizeof(WX_WIND[0]);
            /* Shadow pass: same icon, thicker stroke, shadow color, drawn
             * first so only its edges peek out from under the real glyph. */
            if (wl_shadow_on())
                wx_draw_icon_scaled(fb, WX_WIND, wn, WX_Y0, WX_SCALE / 2, WX_THICK + 4,
                                    s_wl_shadow_r, s_wl_shadow_g, s_wl_shadow_b);
            wx_draw_icon_scaled(fb, WX_WIND, wn, WX_Y0, WX_SCALE / 2, WX_THICK, wind_r, wind_g, wind_b);
        }
        display_show_digit(glyph_tube, fb, LCD_WIDTH, LCD_HEIGHT);
    } else {
        if (wl_sky) wl_tube_sky(glyph_tube);
        else display_show_ampm(glyph_tube, "blank", th);
    }

    /* Digits — 3-digit: hundreds on tube 1, tens on tube 2.
     *           2-digit: tens (or blank) on tube 2, units on tube 3. */
    if (wl_sky) {
        char ds[8];
        if (three_digit) {
            snprintf(ds, sizeof(ds), "%d", val / 100);
            wl_tube_str(1, u8g2_font_logisoso46_tf, ds, 100);
            snprintf(ds, sizeof(ds), "%d", (val / 10) % 10);
            wl_tube_str(2, u8g2_font_logisoso46_tf, ds, 100);
        } else {
            if (val < 10) wl_tube_sky(2);
            else { snprintf(ds, sizeof(ds), "%d", val / 10); wl_tube_str(2, u8g2_font_logisoso46_tf, ds, 100); }
        }
        snprintf(ds, sizeof(ds), "%d", val % 10);
        wl_tube_str(3, u8g2_font_logisoso46_tf, ds, 100);
    } else {
        if (three_digit) {
            display_path_number(path, sizeof(path), th, val / 100);
            display_show_image(1, path);
            display_path_number(path, sizeof(path), th, (val / 10) % 10);
            display_show_image(2, path);
        } else {
            if (val < 10) {
                display_show_ampm(2, "blank", th);
            } else {
                display_path_number(path, sizeof(path), th, val / 10);
                display_show_image(2, path);
            }
        }
        display_path_number(path, sizeof(path), th, val % 10);
        display_show_image(3, path);
    }

    /* Tube 4: unit label (km/h · mph · m/s) */
    if (fb) {
        if (wl_sky) {
            wl_paint_background(fb, 4, &s_wl_last_scene);
        } else {
            display_path_ampm(path, sizeof(path), th, "blank");
            seed_fb_blank(fb, path);
        }
        if (s_wl_dm_active) {
            /* This tube is dedicated solely to the label — the 7x14 glyph
             * grid always maps to a full tube at the standard cell=9/gap=2
             * pitch, drawn directly here rather than through wl_text()'s
             * dm_draw_text() path, which uses a smaller pitch meant for
             * labels sharing a tube with other content (wl_wind_panel's
             * icon+value+label tube). */
            int unit_cp = dm_unit_codepoint(label);
            dm_draw_glyph(fb, 40, 80, unit_cp, 9, 2, false,
                          s_dm_on_r, s_dm_on_g, s_dm_on_b, s_dm_off_r, s_dm_off_g, s_dm_off_b);
        } else {
            wl_text(fb, 40, 88, u8g2_font_logisoso20_tf, label, lbl_r, lbl_g, lbl_b, 0);
        }
        display_show_digit(4, fb, LCD_WIDTH, LCD_HEIGHT);
    } else {
        if (wl_sky) wl_tube_sky(4);
        else display_show_ampm(4, "blank", th);
    }

    /* Tube 5: blank */
    if (wl_sky) wl_tube_sky(5);
    else display_show_ampm(5, "blank", th);
}

/* render_weather_station – panel 8: the Station page. Three views, each held for the rotation time: 0 = pressure, 1 = wind direction + gust,
 * 2 = rain today. Digits use the theme's number images like the wind page; the glyph and label tubes are drawn into the shared framebuffer.
 *
 *   view 0:  [digits, right-aligned in tubes 0-4]  [trend mark + hPa / inHg]
 *   view 1:  [compass] [cardinal or calm word] [blank] [gust digits, tubes 2-4]  [zigzag + unit]
 *   view 2:  [drop] [rain digits, right-aligned in tubes 1-4]  [mm / in] */
static void wxs_blank(int tube, const char *th, bool wl_sky)
{
    if (wl_sky) wl_tube_sky(tube); else display_show_ampm(tube, "blank", th);
}

/* A tube drawn into the framebuffer over the theme's blank (or the sky); NULL when no framebuffer is free, in which case it shows blank. */
static uint8_t *wxs_begin(int tube, const char *th, bool wl_sky)
{
    uint8_t *fb = wl_fb();
    if (!fb) { wxs_blank(tube, th, wl_sky); return NULL; }
    if (wl_sky) {
        wl_paint_background(fb, tube, &s_wl_last_scene);
    } else {
        char path[128];
        display_path_ampm(path, sizeof(path), th, "blank");
        seed_fb_blank(fb, path);
    }
    if (s_wl_dm_active) {
        memset(fb, 0, (size_t)LCD_WIDTH * LCD_HEIGHT * 2);
        dm_paint_grid_bg(fb, 2, 1, s_dm_off_r, s_dm_off_g, s_dm_off_b);
    }
    return fb;
}

static void wxs_char(int tube, char ch, const char *th, bool wl_sky)
{
    if (ch == ' ') { wxs_blank(tube, th, wl_sky); return; }
    if (wl_sky) {
        char ds[2] = { ch, '\0' };
        wl_tube_str(tube, u8g2_font_logisoso46_tf, ds, 100);
        return;
    }
    if (ch == '.') {
        display_show_ampm(tube, "dot", th);
    } else if (ch >= '0' && ch <= '9') {
        char path[128];
        display_path_number(path, sizeof(path), th, ch - '0');
        display_show_image(tube, path);
    } else {
        wxs_blank(tube, th, wl_sky);
    }
}

/* `s` right-aligned over tubes first..last; the tubes left of it are blank. */
static void wxs_digits(int first, int last, const char *s, const char *th, bool wl_sky)
{
    const int n = (int)strlen(s), slots = last - first + 1;
    for (int t = first; t <= last; t++) {
        const int k = n - (last - t) - 1;     /* index into s for this tube */
        if (k >= 0 && k < n && n <= slots) wxs_char(t, s[k], th, wl_sky);
        else wxs_blank(t, th, wl_sky);
    }
}

static void wxs_text_tube(int tube, const char *th, bool wl_sky, const char *s, int hi_px, int hi_fn, int r, int g, int b)
{
    uint8_t *fb = wxs_begin(tube, th, wl_sky);
    if (!fb) return;
    int px, fn;
    st_fit(s, 74, hi_px, hi_fn, &px, &fn);
    st_text(fb, 40, 80, s, px, fn, r, g, b);
    display_show_digit(tube, fb, LCD_WIDTH, LCD_HEIGHT);
}

/* The last tube of a view: a glyph (trend mark / gust zigzag, glyph 0 = none, 1 = rising, 2 = falling, 3 = steady, 4 = zigzag) over a unit label. */
static void wxs_unit_tube(int tube, const char *th, bool wl_sky, int glyph, const char *unit, int r, int g, int b, int lr, int lg, int lb)
{
    uint8_t *fb = wxs_begin(tube, th, wl_sky);
    if (!fb) return;
    if (glyph == 4) {
        st_gust(fb, 40.0f, 50.0f, 14.0f, r, g, b);
    } else if (glyph >= 1 && glyph <= 3) {
        if (s_wl_dm_active) {
            if (glyph != 3)
                dm_draw_glyph_on_scaled(fb, 40, 50, glyph == 1 ? DM_CP_ARROW_UP : DM_CP_ARROW_DOWN, 2, 1, 1, true, s_dm_on_r, s_dm_on_g, s_dm_on_b);
        } else {
            st_trend(fb, 40.0f, 50.0f, 15.0f, glyph == 1 ? 1 : (glyph == 2 ? -1 : 0), r, g, b);
        }
    }
    int px, fn;
    st_fit(unit, 72, 28, 20, &px, &fn);
    st_text(fb, 40, glyph ? 104 : 80, unit, px, fn, lr, lg, lb);
    display_show_digit(tube, fb, LCD_WIDTH, LCD_HEIGHT);
}

static void render_weather_station(const nextube_config_t *cfg, int view)
{
    const char *th = wx_panel_prep(cfg);
    const weather_data_t *w = weather_get();
    const bool wl_sky = cx_is_wl_sky(cfg) && s_wl_scene_valid;
    const bool us = station_use_us(cfg->weather_station_units, cfg->wind_unit);
    st_vals_t v;
    st_fill(&v, w, cfg->language, us, station_use_kpa(cfg->weather_station_units), cfg->wind_unit);

    /* Same colour rule as the wind page: white glyphs and a pale label, or the theme's own colours for Segments and DotMatrix. */
    int r = 255, g = 255, b = 255, lr = 210, lg = 220, lb = 235;
    if (!strcmp(th, "Segments")) { r = lr = s_seg_on_r; g = lg = s_seg_on_g; b = lb = s_seg_on_b; }
    if (s_wl_dm_active)          { r = lr = s_dm_on_r;  g = lg = s_dm_on_g;  b = lb = s_dm_on_b; }

    if (view == 0) {
        if (v.have_p) {
            wxs_digits(0, 4, v.p, th, wl_sky);
            wxs_unit_tube(5, th, wl_sky, v.trend > 0 ? 1 : (v.trend < 0 ? 2 : 3), v.punit, r, g, b, lr, lg, lb);
        } else {
            for (int t = 0; t < 6; t++) wxs_blank(t, th, wl_sky);
            wxs_text_tube(2, th, wl_sky, "--", 44, 42, r, g, b);
        }
    } else if (view == 1) {
        uint8_t *fb = wxs_begin(0, th, wl_sky);
        if (fb) {
            st_compass(fb, 40.0f, 80.0f, 30.0f, v.have_dir ? v.dir : -1.0f, v.calm, r, g, b);
            display_show_digit(0, fb, LCD_WIDTH, LCD_HEIGHT);
        }
        wxs_text_tube(1, th, wl_sky, v.have_dir ? v.card : "--", 44, 42, r, g, b);
        wxs_blank(2, th, wl_sky);
        if (v.have_gust) {
            wxs_digits(2, 4, v.gust, th, wl_sky);
            wxs_unit_tube(5, th, wl_sky, 4, v.gunit, r, g, b, lr, lg, lb);
        } else {
            wxs_blank(3, th, wl_sky); wxs_blank(4, th, wl_sky); wxs_blank(5, th, wl_sky);
        }
    } else {
        uint8_t *fb = wxs_begin(0, th, wl_sky);
        if (fb) {
            if (v.have_rain) st_drop(fb, 40.0f, 80.0f, 28.0f, r, g, b);
            display_show_digit(0, fb, LCD_WIDTH, LCD_HEIGHT);
        }
        if (v.have_rain) {
            wxs_digits(1, 4, v.rain, th, wl_sky);
            wxs_unit_tube(5, th, wl_sky, 0, v.runit, r, g, b, lr, lg, lb);
        } else {
            wxs_blank(1, th, wl_sky); wxs_blank(2, th, wl_sky); wxs_blank(4, th, wl_sky); wxs_blank(5, th, wl_sky);
            wxs_text_tube(3, th, wl_sky, "--", 44, 42, r, g, b);
        }
    }
}

/* render_weather_energy – panel 9: the energy flow page across all six tubes:
 *   [solar] [flow →] [home] [← flow] [grid] [battery]
 * A tube for a source that is not pushed stays dark, and so does its arrow. Arrow thickness follows the power; its colour is the grid's
 * (green = exporting, red = importing) or solar's amber. Drawn directly (no baking): it only redraws when the data changes. */
static void en_flow_tube(uint8_t *fb, int tube, const energy_data_t *e, const en_vals_t *v, float home_w, bool have_home, bool sh,
                         int fg_r, int fg_g, int fg_b)
{
    const int sr = s_wl_shadow_r, sg = s_wl_shadow_g, sb = s_wl_shadow_b;
    const bool grid_ok = e->has_grid && !e->stale_grid, solar_ok = e->has_solar && !e->stale_solar;
    #define COL(c, rr, gg, bb) (sh ? sr : (c)[0]), (sh ? sg : (c)[1]), (sh ? sb : (c)[2])
    float thick = 0.0f;
    switch (tube) {
    case 0:
        en_sun_raw(fb, 40, 52, 22, COL(solar_ok && e->solar_w > 50.0f ? EN_AMBER : EN_DIM, 0, 0, 0)); break;
    case 1:
        if (solar_ok && e->solar_w > 50.0f) {
            const float cap = have_home ? home_w + (e->has_grid && e->grid_w < 0 ? -e->grid_w : 0.0f) : e->solar_w;
            thick = 2.0f + 9.0f * fminf(5000.0f, fminf(e->solar_w, cap > 50.0f ? cap : e->solar_w)) / 5000.0f;
            en_harrow_raw(fb, 40, 80, 64, thick, 1, COL(EN_AMBER, 0, 0, 0));
        }
        break;
    case 2:
        en_house_raw(fb, 40, 52, 22, sh ? sr : fg_r, sh ? sg : fg_g, sh ? sb : fg_b); break;
    case 3:
        if (grid_ok && fabsf(e->grid_w) > 50.0f) {
            thick = 2.0f + 9.0f * fminf(5000.0f, fabsf(e->grid_w)) / 5000.0f;
            en_harrow_raw(fb, 40, 80, 64, thick, e->grid_w > 0 ? -1 : 1, COL(e->grid_w > 0 ? EN_RED : EN_GREEN, 0, 0, 0));
        }
        break;
    case 4:
        en_pylon_raw(fb, 40, 52, 22, sh ? sr : fg_r, sh ? sg : fg_g, sh ? sb : fg_b);
        if (grid_ok && fabsf(e->grid_w) > 50.0f) {
            const bool up = e->grid_w < 0; const float s = 5.0f, cx = 16.0f, cy = 136.0f;
            const uint8_t *c = up ? EN_GREEN : EN_RED;
            const int r = sh ? sr : c[0], g = sh ? sg : c[1], b = sh ? sb : c[2];
            if (up) st_tri(fb, cx - s, cy + s * 0.85f, cx + s, cy + s * 0.85f, cx, cy - s * 0.85f, r, g, b);
            else    st_tri(fb, cx - s, cy - s * 0.85f, cx + s, cy - s * 0.85f, cx, cy + s * 0.85f, r, g, b);
        }
        break;
    default: {
        int pr, pg, pb;
        en_battery_col((int)lroundf(e->batt_pct), &pr, &pg, &pb);
        en_battery_raw(fb, 40, 52, 30, 46, (int)lroundf(e->batt_pct), false, sh ? sr : pr, sh ? sg : pg, sh ? sb : pb, sh ? sr : fg_r, sh ? sg : fg_g, sh ? sb : fg_b);
        if (e->has_batt_w && fabsf(e->batt_w) > 50.0f) {
            const bool up = e->batt_w > 0; const float s = 5.0f, cx = 14.0f, cy = 136.0f;
            const uint8_t *c = up ? EN_GREEN : EN_AMBER;
            const int r = sh ? sr : c[0], g = sh ? sg : c[1], b = sh ? sb : c[2];
            if (up) st_tri(fb, cx - s, cy + s * 0.85f, cx + s, cy + s * 0.85f, cx, cy - s * 0.85f, r, g, b);
            else    st_tri(fb, cx - s, cy - s * 0.85f, cx + s, cy - s * 0.85f, cx, cy + s * 0.85f, r, g, b);
        }
        break; }
    }
    #undef COL
    (void)v;
}

/* Baked glyph maps for the six tubes (coverage, palette index, shadow: 12.8 KB each per tube, PSRAM, allocated on first use). */
static uint8_t *s_enf_cov[6], *s_enf_col[6], *s_enf_sh[6];
static uint8_t  s_enf_pal[6][8][3];
typedef struct {
    energy_data_t e;
    float   home_w;
    bool    have_home, show_solar, show_batt, shadow;
    uint8_t fg[3], shadow_size;
    int     face;
} enf_key_t;
static bool      s_enp_baked;
static enf_key_t s_enf_key;
static bool      s_enf_baked;
static int       s_enf_owner = -1;        /* which page type the baked maps belong to: 0 flow, 1 pairs */
static int64_t   s_enf_last_use_us;

static bool enf_maps_ready(void)
{
    const size_t mb = (size_t)LCD_WIDTH * LCD_HEIGHT;
    for (int t = 0; t < 6; t++) {
        if (!s_enf_cov[t]) s_enf_cov[t] = (uint8_t *)heap_caps_malloc(mb, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_enf_col[t]) s_enf_col[t] = (uint8_t *)heap_caps_malloc(mb, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_enf_sh[t])  s_enf_sh[t]  = (uint8_t *)heap_caps_malloc(mb, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_enf_cov[t] || !s_enf_col[t] || !s_enf_sh[t]) return false;
    }
    return true;
}

static void render_weather_energy(const nextube_config_t *cfg)
{
    const char *th = wx_panel_prep(cfg);
    const bool wl_sky = cx_is_wl_sky(cfg) && s_wl_scene_valid;
    energy_data_t e;
    energy_get_copy(&e);
    int r = 255, g = 255, b = 255;
    if (!strcmp(th, "Segments")) { r = s_seg_on_r; g = s_seg_on_g; b = s_seg_on_b; }
    if (s_wl_dm_active)          { r = s_dm_on_r;  g = s_dm_on_g;  b = s_dm_on_b; }

    const bool show_solar = e.has_solar && cfg->energy_show_solar, show_batt = e.has_batt && cfg->energy_show_battery;
    /* Home consumption: pushed, or worked out from the others (solar + grid import + battery discharge). */
    float home_w = 0.0f; bool have_home = false;
    if (e.has_home && !e.stale_home) { home_w = e.home_w; have_home = true; }
    else if (e.has_grid || e.has_solar) {
        home_w = (e.has_solar ? e.solar_w : 0.0f) + (e.has_grid ? e.grid_w : 0.0f) - (e.has_batt_w ? e.batt_w : 0.0f);
        if (home_w < 0.0f) home_w = 0.0f;
        have_home = true;
    }
    en_vals_t v;
    en_fill(&v, &e, true, true, r, g, b);

    /* Bake the glyphs when the data or the style changed. */
    const bool maps = enf_maps_ready();
    if (maps) {
        enf_key_t key;
        memset(&key, 0, sizeof(key));
        key.e = e; key.home_w = home_w; key.have_home = have_home; key.show_solar = show_solar; key.show_batt = show_batt;
        key.shadow = wl_shadow_on(); key.shadow_size = s_wl_shadow_size; key.fg[0] = (uint8_t)r; key.fg[1] = (uint8_t)g; key.fg[2] = (uint8_t)b; key.face = s_ft_face_id;
        if (s_enf_owner != 0 || !s_enf_baked || memcmp(&key, &s_enf_key, sizeof(key)) != 0) {
            const size_t mb = (size_t)LCD_WIDTH * LCD_HEIGHT;
            for (int t = 0; t < 6; t++) {
                memset(s_enf_cov[t], 0, mb); memset(s_enf_col[t], 0, mb); memset(s_enf_sh[t], 0, mb);
                if (key.shadow) {
                    s_st_target = s_enf_sh[t]; s_st_target_col = NULL;
                    st_shadow_begin(); en_flow_tube(NULL, t, &e, &v, home_w, have_home, true, r, g, b); st_shadow_end();
                }
                s_st_pal_n = 0;
                s_st_target = s_enf_cov[t]; s_st_target_col = s_enf_col[t];
                en_flow_tube(NULL, t, &e, &v, home_w, have_home, false, r, g, b);
                s_st_target = NULL; s_st_target_col = NULL;
                memcpy(s_enf_pal[t], s_st_pal, sizeof(s_enf_pal[t]));
            }
            s_enf_key = key; s_enf_baked = true; s_enf_owner = 0; s_enp_baked = false;
        }
    }

    for (int t = 0; t < 6; t++) {
        const bool present = (t == 0) ? show_solar : (t == 1) ? show_solar : (t == 2) ? have_home : (t == 3) ? e.has_grid : (t == 4) ? e.has_grid : show_batt;
        if (!present) {
            if (t == 2 && !e.has_grid && !e.has_solar && !e.has_batt) { wxs_text_tube(2, th, wl_sky, "--", 44, 42, r, g, b); continue; }
            wxs_blank(t, th, wl_sky); continue;
        }
        uint8_t *fb = wxs_begin(t, th, wl_sky);
        if (!fb) continue;
        char val[12] = "", cap[12] = "kW";
        int vr = r, vg = g, vb = b, cy_cap = 136, cap_x = 40;
        if (t == 0)      { if (e.stale_solar) snprintf(val, sizeof(val), "--"); else en_kw(val, sizeof(val), e.solar_w);
                           if (!(e.solar_w > 50.0f) || e.stale_solar) { vr = EN_DIM[0]; vg = EN_DIM[1]; vb = EN_DIM[2]; } }
        else if (t == 2) { en_kw(val, sizeof(val), home_w); }
        else if (t == 4) { if (e.stale_grid) { snprintf(val, sizeof(val), "--"); vr = EN_DIM[0]; vg = EN_DIM[1]; vb = EN_DIM[2]; }
                           else { en_kw(val, sizeof(val), e.grid_w); const uint8_t *c = e.grid_w < -50.0f ? EN_GREEN : (e.grid_w > 50.0f ? EN_RED : NULL); if (c) { vr = c[0]; vg = c[1]; vb = c[2]; } }
                           cap_x = 48; }
        else if (t == 5) { if (e.stale_batt) snprintf(val, sizeof(val), "--"); else snprintf(val, sizeof(val), "%d%%", (int)lroundf(e.batt_pct));
                           cap[0] = '\0'; if (e.has_batt_w && fabsf(e.batt_w) > 50.0f && !e.stale_batt) { en_kw(cap, sizeof(cap), e.batt_w); strncat(cap, " kW", sizeof(cap) - strlen(cap) - 1); }
                           cap_x = 46; }
        if (t == 1 || t == 3) val[0] = '\0';
        if (s_wl_dm_active) {
            memset(fb, 0, (size_t)LCD_WIDTH * LCD_HEIGHT * 2);
            dm_paint_grid_bg(fb, 2, 1, s_dm_off_r, s_dm_off_g, s_dm_off_b);
        }
        if (maps && s_enf_baked && s_enf_owner == 0) {
            const size_t mb = (size_t)LCD_WIDTH * LCD_HEIGHT;
            if (s_enf_key.shadow)
                for (size_t i = 0; i < mb; i++) if (s_enf_sh[t][i]) wl_blend_px(fb + i * 2, s_wl_shadow_r, s_wl_shadow_g, s_wl_shadow_b, s_enf_sh[t][i]);
            for (size_t i = 0; i < mb; i++)
                if (s_enf_cov[t][i]) { const uint8_t *c = s_enf_pal[t][s_enf_col[t][i] & 7]; wl_blend_px(fb + i * 2, c[0], c[1], c[2], s_enf_cov[t][i]); }
        } else {
            if (wl_shadow_on()) { st_shadow_begin(); en_flow_tube(fb, t, &e, &v, home_w, have_home, true, r, g, b); st_shadow_end(); }
            en_flow_tube(fb, t, &e, &v, home_w, have_home, false, r, g, b);
        }
        if (val[0]) { int px, fn; st_fit(val, 74, 34, 28, &px, &fn); st_text(fb, 40, 108, val, px, fn, vr, vg, vb); }
        if (t != 1 && t != 3 && cap[0]) st_text(fb, cap_x, cy_cap, cap, 14, 16, r, g, b);
        display_show_digit(t, fb, LCD_WIDTH, LCD_HEIGHT);
    }
}

/* ── Energy mode: pages ──────────────────────────────────────────────────────────────────────────────────────────────────────────────
 * Page 0 is the flow diagram above. Pages 1-3 are "pairs": an icon tube followed by a value tube for each source, centred on the six tubes.
 *   1 Now:   grid, solar, battery power            2 Today: solar produced, grid import, grid export (kWh)
 *   3 Home:  home used today (kWh) and the share of it that was not bought from the grid
 * A page whose data was never pushed is skipped by the rotation. */
typedef struct {
    uint8_t glyph;                 /* 0 none, 1 sun, 2 pylon, 3 battery, 4 house */
    uint8_t gcol;                  /* sun colour: 3 dim, 4 amber */
    uint8_t pct;                   /* battery fill */
    int8_t  tri;                   /* +1 up, -1 down, 0 none */
    uint8_t tcol;                  /* triangle colour code */
    char    val[10];
    uint8_t vcol;                  /* 0 font, 1 green, 2 red, 3 dim */
    char    cap[14];
} en_tspec_t;

static void en_rgb(int code, const uint8_t fg[3], int *r, int *g, int *b)
{
    const uint8_t *c = code == 1 ? EN_GREEN : code == 2 ? EN_RED : code == 3 ? EN_DIM : code == 4 ? EN_AMBER : fg;
    *r = c[0]; *g = c[1]; *b = c[2];
}
static void en_kwh(char *out, size_t n, float v)
{
    if (v < 99.95f) snprintf(out, n, "%.1f", (double)v); else snprintf(out, n, "%d", (int)lroundf(v));
}

/* Which pages have something to show. */
static void en_pages_available(const nextube_config_t *cfg, const energy_data_t *e, bool out[4])
{
    const bool power = e->has_grid || (e->has_solar && cfg->energy_show_solar) || (e->has_batt && cfg->energy_show_battery);
    out[0] = cfg->energy_page_flow  && (power || e->has_home);
    out[1] = cfg->energy_page_now   && power;
    out[2] = cfg->energy_page_today && (e->has_tot[0] || e->has_tot[1] || e->has_tot[2]);
    out[3] = cfg->energy_page_home  && e->has_tot[3];
}

/* Fill the six tube specs for a pair page; returns the number of pairs (0 = nothing to show). */
static int en_pairs(en_tspec_t t[6], int page, const nextube_config_t *cfg, const energy_data_t *e)
{
    en_tspec_t ic[3], va[3];
    memset(ic, 0, sizeof(ic)); memset(va, 0, sizeof(va)); memset(t, 0, 6 * sizeof(en_tspec_t));
    int n = 0;
    if (page == 1) {
        if (e->has_grid) {
            ic[n].glyph = 2; va[n].vcol = 0;
            if (e->stale_grid) { snprintf(va[n].val, sizeof(va[n].val), "--"); va[n].vcol = 3; }
            else {
                en_kw(va[n].val, sizeof(va[n].val), e->grid_w);
                if (e->grid_w < -50.0f) { ic[n].tri = 1; ic[n].tcol = 1; va[n].vcol = 1; }
                else if (e->grid_w > 50.0f) { ic[n].tri = -1; ic[n].tcol = 2; va[n].vcol = 2; }
            }
            snprintf(va[n].cap, sizeof(va[n].cap), "kW"); n++;
        }
        if (e->has_solar && cfg->energy_show_solar) {
            ic[n].glyph = 1; ic[n].gcol = 3;
            if (e->stale_solar) { snprintf(va[n].val, sizeof(va[n].val), "--"); va[n].vcol = 3; }
            else { en_kw(va[n].val, sizeof(va[n].val), e->solar_w); if (e->solar_w > 50.0f) ic[n].gcol = 4; else va[n].vcol = 3; }
            snprintf(va[n].cap, sizeof(va[n].cap), "kW"); n++;
        }
        if (e->has_batt && cfg->energy_show_battery) {
            ic[n].glyph = 3;
            if (e->stale_batt) { snprintf(va[n].val, sizeof(va[n].val), "--"); va[n].vcol = 3; }
            else {
                snprintf(va[n].val, sizeof(va[n].val), "%d%%", (int)lroundf(e->batt_pct)); ic[n].pct = (uint8_t)lroundf(e->batt_pct);
                if (e->has_batt_w && fabsf(e->batt_w) > 50.0f) {
                    ic[n].tri = e->batt_w > 0 ? 1 : -1; ic[n].tcol = e->batt_w > 0 ? 1 : 4;
                    char kw[8]; en_kw(kw, sizeof(kw), e->batt_w); snprintf(va[n].cap, sizeof(va[n].cap), "%.5s kW", kw);
                }
            }
            n++;
        }
    } else if (page == 2) {
        const int idx[3] = { 0, 1, 2 };
        for (int k = 0; k < 3; k++) {
            const int i = idx[k];
            if (!e->has_tot[i]) continue;
            ic[n].glyph = (i == 0) ? 1 : 2;
            if (i == 0) ic[n].gcol = 4; else { ic[n].tri = (i == 2) ? 1 : -1; ic[n].tcol = (i == 2) ? 1 : 2; }
            if (e->stale_tot[i]) { snprintf(va[n].val, sizeof(va[n].val), "--"); va[n].vcol = 3; }
            else en_kwh(va[n].val, sizeof(va[n].val), e->tot_kwh[i]);
            snprintf(va[n].cap, sizeof(va[n].cap), "kWh"); n++;
        }
    } else if (page == 3 && e->has_tot[3]) {
        ic[n].glyph = 4;
        if (e->stale_tot[3]) { snprintf(va[n].val, sizeof(va[n].val), "--"); va[n].vcol = 3; }
        else en_kwh(va[n].val, sizeof(va[n].val), e->tot_kwh[3]);
        snprintf(va[n].cap, sizeof(va[n].cap), "kWh"); n++;
        if (e->has_tot[1] && !e->stale_tot[1] && !e->stale_tot[3] && e->tot_kwh[3] > 0.1f) {     /* share not bought from the grid */
            float share = 100.0f * (e->tot_kwh[3] - e->tot_kwh[1]) / e->tot_kwh[3];
            if (share < 0.0f) share = 0.0f;
            if (share > 100.0f) share = 100.0f;
            ic[n].glyph = 1; ic[n].gcol = 4;
            snprintf(va[n].val, sizeof(va[n].val), "%d%%", (int)lroundf(share)); va[n].vcol = 1;
            n++;
        }
    }
    const int first = (6 - 2 * n) / 2;
    for (int k = 0; k < n; k++) { t[first + 2 * k] = ic[k]; t[first + 2 * k + 1] = va[k]; }
    return n;
}

static void en_spec_glyph(uint8_t *fb, const en_tspec_t *sp, bool sh, const uint8_t fg[3])
{
    int fr, fgc, fb_, ar, ag, ab;
    en_rgb(0, fg, &fr, &fgc, &fb_);
    en_rgb(sp->gcol, fg, &ar, &ag, &ab);
    if (sh) { fr = s_wl_shadow_r; fgc = s_wl_shadow_g; fb_ = s_wl_shadow_b; ar = fr; ag = fgc; ab = fb_; }
    switch (sp->glyph) {
    case 1: en_sun_raw(fb, 40, 64, 24, ar, ag, ab); break;
    case 2: en_pylon_raw(fb, 40, 64, 24, fr, fgc, fb_); break;
    case 3: { int pr, pg, pb; en_battery_col(sp->pct, &pr, &pg, &pb);
              en_battery_raw(fb, 40, 64, 30, 46, sp->pct, false, sh ? fr : pr, sh ? fgc : pg, sh ? fb_ : pb, fr, fgc, fb_); break; }
    case 4: en_house_raw(fb, 40, 64, 24, fr, fgc, fb_); break;
    default: break;
    }
    if (sp->tri) {
        int tr, tg, tb;
        en_rgb(sp->tcol, fg, &tr, &tg, &tb);
        if (sh) { tr = fr; tg = fgc; tb = fb_; }
        const float s = 6.0f, cx = 40.0f, cy = 124.0f;
        if (sp->tri > 0) st_tri(fb, cx - s, cy + s * 0.85f, cx + s, cy + s * 0.85f, cx, cy - s * 0.85f, tr, tg, tb);
        else             st_tri(fb, cx - s, cy - s * 0.85f, cx + s, cy - s * 0.85f, cx, cy + s * 0.85f, tr, tg, tb);
    }
}

typedef struct { en_tspec_t t[6]; int page; uint8_t fg[3], shadow_size; bool shadow; int face; } enp_key_t;
static enp_key_t s_enp_key;

static void render_energy_pairs(const nextube_config_t *cfg, int page)
{
    const char *th = wx_panel_prep(cfg);
    const bool wl_sky = cx_is_wl_sky(cfg) && s_wl_scene_valid;
    energy_data_t e;
    energy_get_copy(&e);
    uint8_t fg[3] = { 255, 255, 255 };
    if (!strcmp(th, "Segments")) { fg[0] = s_seg_on_r; fg[1] = s_seg_on_g; fg[2] = s_seg_on_b; }
    if (s_wl_dm_active)          { fg[0] = s_dm_on_r;  fg[1] = s_dm_on_g;  fg[2] = s_dm_on_b; }

    enp_key_t key;
    memset(&key, 0, sizeof(key));
    key.page = page; key.fg[0] = fg[0]; key.fg[1] = fg[1]; key.fg[2] = fg[2]; key.shadow = wl_shadow_on(); key.shadow_size = s_wl_shadow_size; key.face = s_ft_face_id;
    const int pairs = en_pairs(key.t, page, cfg, &e);
    if (pairs == 0) { for (int t = 0; t < 6; t++) wxs_blank(t, th, wl_sky); wxs_text_tube(2, th, wl_sky, "--", 44, 42, fg[0], fg[1], fg[2]); return; }

    const bool maps = enf_maps_ready();
    if (maps) {
        if (s_enf_owner != 1 || !s_enp_baked || memcmp(&key, &s_enp_key, sizeof(key)) != 0) {
            const size_t mb = (size_t)LCD_WIDTH * LCD_HEIGHT;
            for (int t = 0; t < 6; t++) {
                memset(s_enf_cov[t], 0, mb); memset(s_enf_col[t], 0, mb); memset(s_enf_sh[t], 0, mb);
                if (!key.t[t].glyph && !key.t[t].tri) continue;
                if (key.shadow) { s_st_target = s_enf_sh[t]; s_st_target_col = NULL; st_shadow_begin(); en_spec_glyph(NULL, &key.t[t], true, fg); st_shadow_end(); }
                s_st_pal_n = 0; s_st_target = s_enf_cov[t]; s_st_target_col = s_enf_col[t];
                en_spec_glyph(NULL, &key.t[t], false, fg);
                s_st_target = NULL; s_st_target_col = NULL;
                memcpy(s_enf_pal[t], s_st_pal, sizeof(s_enf_pal[t]));
            }
            s_enp_key = key; s_enp_baked = true; s_enf_owner = 1; s_enf_baked = false;
        }
    }
    for (int t = 0; t < 6; t++) {
        const en_tspec_t *sp = &key.t[t];
        if (!sp->glyph && !sp->tri && !sp->val[0]) { wxs_blank(t, th, wl_sky); continue; }
        uint8_t *fb = wxs_begin(t, th, wl_sky);
        if (!fb) continue;
        if (s_wl_dm_active) { memset(fb, 0, (size_t)LCD_WIDTH * LCD_HEIGHT * 2); dm_paint_grid_bg(fb, 2, 1, s_dm_off_r, s_dm_off_g, s_dm_off_b); }
        if (sp->glyph || sp->tri) {
            if (maps && s_enf_owner == 1) {
                const size_t mb = (size_t)LCD_WIDTH * LCD_HEIGHT;
                if (key.shadow) for (size_t i = 0; i < mb; i++) if (s_enf_sh[t][i]) wl_blend_px(fb + i * 2, s_wl_shadow_r, s_wl_shadow_g, s_wl_shadow_b, s_enf_sh[t][i]);
                for (size_t i = 0; i < mb; i++)
                    if (s_enf_cov[t][i]) { const uint8_t *c = s_enf_pal[t][s_enf_col[t][i] & 7]; wl_blend_px(fb + i * 2, c[0], c[1], c[2], s_enf_cov[t][i]); }
            } else {
                if (key.shadow) { st_shadow_begin(); en_spec_glyph(fb, sp, true, fg); st_shadow_end(); }
                en_spec_glyph(fb, sp, false, fg);
            }
        }
        if (sp->val[0]) {
            int vr, vg, vb, px, fn;
            en_rgb(sp->vcol, fg, &vr, &vg, &vb);
            st_fit(sp->val, 74, 40, 28, &px, &fn);
            st_text(fb, 40, 70, sp->val, px, fn, vr, vg, vb);
            if (sp->cap[0]) st_text(fb, 40, 112, sp->cap, 14, 16, fg[0], fg[1], fg[2]);
        }
        display_show_digit(t, fb, LCD_WIDTH, LCD_HEIGHT);
    }
}

/* One page of the Energy mode. */
static void render_energy_page(const nextube_config_t *cfg, int page)
{
    wl_load_style(cfg);
    if (cx_is_wl_sky(cfg)) wl_ensure_scene(cfg);          /* keeps the live sky's animation clock moving, as every other page does */
    s_enf_last_use_us = esp_timer_get_time();
    if (page == 0) render_weather_energy(cfg);
    else           render_energy_pairs(cfg, page);
}

/* The six-tube maps (230 KB of PSRAM) are given back once the Energy mode has not been shown for two minutes. */
static void enf_release_if_idle(void)
{
    if (!s_enf_cov[0] || esp_timer_get_time() - s_enf_last_use_us < 120LL * 1000000LL) return;
    for (int t = 0; t < 6; t++) {
        if (s_enf_cov[t]) { heap_caps_free(s_enf_cov[t]); s_enf_cov[t] = NULL; }
        if (s_enf_col[t]) { heap_caps_free(s_enf_col[t]); s_enf_col[t] = NULL; }
        if (s_enf_sh[t])  { heap_caps_free(s_enf_sh[t]);  s_enf_sh[t]  = NULL; }
    }
    s_enf_baked = s_enp_baked = false;
    s_enf_owner = -1;
}

/* render_weather_hilo – panel 4: daily Hi (show_hi=true) or Lo (false).
 *
 * Layout mirrors the temperature panel — tube 0 is replaced by a procedural
 * colored arrow instead of a blank, tubes 1-4 carry sign/digits/degree:
 *
 *   positive 1-digit:  [arrow] [blank] [blank]  [units] [°C/F] [blank]
 *   positive 2-digit:  [arrow] [blank] [tens]   [units] [°C/F] [blank]
 *   negative 1-digit:  [arrow] [blank] [minus]  [units] [°C/F] [blank]
 *   negative 2-digit:  [arrow] [minus] [tens]   [units] [°C/F] [blank]
 *
 * Red ↑ for HI, blue ↓ for LO.  Caps at ±99° (no real temperature exceeds this). */
typedef struct { bool negative; int value; } temp_val_t;
static temp_val_t temp_sign_magnitude(float celsius, bool use_fahrenheit)
{
    float f = to_display_temp(celsius, use_fahrenheit);
    bool neg = (f < -0.5f);
    int  v   = (int)(neg ? -f + 0.5f : f + 0.5f);
    if (v > 99) v = 99;
    return (temp_val_t){ .negative = neg, .value = v };
}

static void render_weather_hilo(const nextube_config_t *cfg, bool show_hi)
{
    const char *th = wx_panel_prep(cfg);
    const weather_data_t *w = weather_get();
    char path[128];

    bool wl_sky = cx_is_wl_sky(cfg) && s_wl_scene_valid;

    if (!w || !w->valid || !w->day_range_valid) {
        for (int i = 0; i < LCD_COUNT; i++) {
            if (wl_sky) wl_tube_sky(i);
            else display_show_ampm(i, "blank", th);
        }
        return;
    }

    bool fahrenheit = (strncmp(cfg->temp_format, "Fahrenheit", 10) == 0);
    float raw_c = show_hi ? w->day_max_c : w->day_min_c;
    temp_val_t tv = temp_sign_magnitude(raw_c, fahrenheit);
    bool negative     = tv.negative;
    int  val          = tv.value;
    bool single_digit = (val < 10);
    const char *unit = fahrenheit ? "degreef" : "degreec";

    /* Tube 0: procedural arrow — red ↑ (HI) or blue ↓ (LO), centred in 80×160. */
    uint8_t *fb = wl_fb();
    if (fb) {
        if (wl_sky) {
            wl_paint_background(fb, 0, &s_wl_last_scene);
        } else {
            display_path_ampm(path, sizeof(path), th, "blank");
            seed_fb_blank(fb, path);
        }
        uint8_t ar = show_hi ? 255 : 80,
                ag = show_hi ?  70 : 140,
                ab = show_hi ?  70 : 255;
        if (s_wl_dm_active) {
            /* Same dedicated up/down arrows as the sunrise/sunset panel —
             * dot color (on) for both HI and LO, not the semantic red/blue
             * every other theme uses (that's the point of "everything in
             * this theme uses dot color"; shape alone still tells HI/LO
             * apart). */
            dm_draw_glyph(fb, 40, 80, show_hi ? DM_CP_ARROW_UP : DM_CP_ARROW_DOWN, 9, 2, true,
                          s_dm_on_r, s_dm_on_g, s_dm_on_b, s_dm_off_r, s_dm_off_g, s_dm_off_b);
        } else if (!strcmp(th, "Segments")) {
            /* Same idea as the DotMatrix branch above — a dedicated glyph in
             * the theme's own on/off colors instead of the semantic
             * red/blue every other theme uses below. Here that glyph is
             * built from two of the font's own 16 segments rather than a
             * separate icon: K+M (the lower diagonals, spreading from
             * center down to the bottom corners) reads as a "^" caret for
             * HI; H+J (the upper diagonals, meeting at center from the top
             * corners) reads as a "v" chevron for LO. Drawn through the
             * normal seg_draw_glyph() full-box path, so it shows the same
             * lit-segments-over-a-ghost-frame look as every digit. */
            seg_draw_glyph(fb, show_hi ? SEG_CH_ARROW_UP : SEG_CH_ARROW_DOWN,
                          SEG_PAD_X, SEG_PAD_TOP, SEG_BOX_W, SEG_BOX_H, SEG_THICK, SEG_GAP,
                          s_seg_on_r, s_seg_on_g, s_seg_on_b, s_seg_off_r, s_seg_off_g, s_seg_off_b);
        } else {
        /* Arrow geometry: total height 80 px centred in 160 px (y=40..120).
         * Head = 40 px tall, max half-width 20 px.  Shaft = 40 px, half-width 7 px. */
        /* Shadow pass: same arrow geometry expanded 2 px all round. */
        if (wl_shadow_on()) {
            if (show_hi) {
                /* UP: shadow head rows 38..82, then shadow shaft rows 78..122. */
                for (int row = 38; row <= 82; row++) {
                    if (row < 0 || row >= LCD_HEIGHT) continue;
                    float frac = (float)(row - 40) / 40.0f;
                    if (frac < 0.0f) frac = 0.0f;
                    if (frac > 1.0f) frac = 1.0f;
                    int hw = (int)(frac * 20.0f + 2.5f);
                    for (int x = 40 - hw; x <= 40 + hw; x++)
                        if (x >= 0 && x < LCD_WIDTH)
                            wl_blend_px(fb + (row * LCD_WIDTH + x) * 2,
                                        s_wl_shadow_r, s_wl_shadow_g, s_wl_shadow_b, 150);
                }
                for (int row = 78; row <= 122; row++) {
                    if (row < 0 || row >= LCD_HEIGHT) continue;
                    for (int x = 31; x <= 49; x++)
                        if (x >= 0 && x < LCD_WIDTH)
                            wl_blend_px(fb + (row * LCD_WIDTH + x) * 2,
                                        s_wl_shadow_r, s_wl_shadow_g, s_wl_shadow_b, 150);
                }
            } else {
                /* DOWN: shadow shaft rows 38..82, then shadow head rows 78..122. */
                for (int row = 38; row <= 82; row++) {
                    if (row < 0 || row >= LCD_HEIGHT) continue;
                    for (int x = 31; x <= 49; x++)
                        if (x >= 0 && x < LCD_WIDTH)
                            wl_blend_px(fb + (row * LCD_WIDTH + x) * 2,
                                        s_wl_shadow_r, s_wl_shadow_g, s_wl_shadow_b, 150);
                }
                for (int row = 78; row <= 122; row++) {
                    if (row < 0 || row >= LCD_HEIGHT) continue;
                    float frac = (float)(120 - row) / 40.0f;
                    if (frac < 0.0f) frac = 0.0f;
                    if (frac > 1.0f) frac = 1.0f;
                    int hw = (int)(frac * 20.0f + 2.5f);
                    for (int x = 40 - hw; x <= 40 + hw; x++)
                        if (x >= 0 && x < LCD_WIDTH)
                            wl_blend_px(fb + (row * LCD_WIDTH + x) * 2,
                                        s_wl_shadow_r, s_wl_shadow_g, s_wl_shadow_b, 150);
                }
            }
        }
        if (show_hi) {
            /* UP: head at top (y 40-80), shaft below (y 80-120). */
            for (int row = 40; row <= 80; row++) {
                float frac = (float)(row - 40) / 40.0f;
                int hw = (int)(frac * 20.0f + 0.5f);
                for (int x = 40 - hw; x <= 40 + hw; x++)
                    if (x >= 0 && x < LCD_WIDTH)
                        wl_blend_px(fb + (row * LCD_WIDTH + x) * 2, ar, ag, ab, 255);
            }
            for (int row = 80; row <= 120; row++)
                for (int x = 33; x <= 47; x++)
                    wl_blend_px(fb + (row * LCD_WIDTH + x) * 2, ar, ag, ab, 255);
        } else {
            /* DOWN: shaft at top (y 40-80), head below (y 80-120). */
            for (int row = 40; row <= 80; row++)
                for (int x = 33; x <= 47; x++)
                    wl_blend_px(fb + (row * LCD_WIDTH + x) * 2, ar, ag, ab, 255);
            for (int row = 80; row <= 120; row++) {
                float frac = (float)(120 - row) / 40.0f;
                int hw = (int)(frac * 20.0f + 0.5f);
                for (int x = 40 - hw; x <= 40 + hw; x++)
                    if (x >= 0 && x < LCD_WIDTH)
                        wl_blend_px(fb + (row * LCD_WIDTH + x) * 2, ar, ag, ab, 255);
            }
        }
        }
        display_show_digit(0, fb, LCD_WIDTH, LCD_HEIGHT);
    } else {
        if (wl_sky) wl_tube_sky(0);
        else display_show_ampm(0, "blank", th);
    }

    char ds[16];

    /* Tube 1: minus (2-digit negative) or blank */
    if (negative && !single_digit) {
        if (wl_sky) wl_tube_str(1, u8g2_font_logisoso46_tf, "-", 100);
        else { display_path_temperature(path, sizeof(path), th, "minus"); display_show_image(1, path); }
    } else {
        if (wl_sky) wl_tube_sky(1);
        else display_show_ampm(1, "blank", th);
    }

    /* Tube 2: minus (1-digit negative), tens digit (2-digit positive), or blank */
    if (negative && single_digit) {
        if (wl_sky) wl_tube_str(2, u8g2_font_logisoso46_tf, "-", 100);
        else { display_path_temperature(path, sizeof(path), th, "minus"); display_show_image(2, path); }
    } else if (!single_digit) {
        if (wl_sky) { snprintf(ds, sizeof(ds), "%d", val / 10); wl_tube_str(2, u8g2_font_logisoso46_tf, ds, 100); }
        else { display_path_number(path, sizeof(path), th, val / 10); display_show_image(2, path); }
    } else {
        if (wl_sky) wl_tube_sky(2);
        else display_show_ampm(2, "blank", th);
    }

    /* Tube 3: units digit */
    if (wl_sky) { snprintf(ds, sizeof(ds), "%d", val % 10); wl_tube_str(3, u8g2_font_logisoso46_tf, ds, 100); }
    else { display_path_number(path, sizeof(path), th, val % 10); display_show_image(3, path); }

    /* Tube 4: °C / °F symbol */
    if (wl_sky) {
        wl_tube_str(4, u8g2_font_logisoso28_tf, fahrenheit ? "\xc2\xb0""F" : "\xc2\xb0""C", 91);
    } else {
        display_path_temperature(path, sizeof(path), th, unit);
        display_show_image(4, path);
    }

    /* Tube 5: blank */
    if (wl_sky) wl_tube_sky(5);
    else display_show_ampm(5, "blank", th);
}

/* ── Shared weather-panel tube renderers ─────────────────────────────────
 * Tubes 0-4 of a temperature/humidity panel look identical whether the
 * value came from outdoor weather_get() or the indoor SHT30 — only the
 * number differs. Factored out of render_weather() so the Indoor
 * Temperature/Humidity panels (5/6) below reuse the exact same digit/glyph
 * code as their outdoor counterparts instead of duplicating ~150 lines of
 * per-pixel droplet/digit compositing. */

/* Draws an "In"/"Out" label in the upper zone of `tube`, so the two are
 * never mistaken for each other at a glance — shared with whatever `tube`
 * would otherwise show alone in the lower zone: a minus sign (temperature
 * panels, tube 1, only for a 2-digit negative value) or nothing (humidity
 * panels, tube 1, which has no minus-sign concept — center_glyph is always
 * NULL there).
 *
 * This used to live on tube 5, replacing (Indoor) or overlaying (Outdoor)
 * the weather-condition icon there — reported to visibly conflict with the
 * real icon on asset/DotMatrix themes for the Outdoor panels. Tube 1 is
 * free on every theme (it's blank except for that one 2-digit-negative
 * case, which is exactly the thing being shared here, not a separate asset
 * to protect), so this sidesteps that entirely and also makes Indoor/
 * Outdoor consistent — both always show their label in the same spot
 * instead of only one of them needing special handling.
 *
 * Combining two elements on one tube means stepping away from the theme's
 * own full-tube minus/digit JPEG assets for center_glyph — same reason the
 * existing classic-theme Indoor H/T panel (render_cx_panel() kind==2)
 * renders its own temp/humidity as generic text instead of the theme's
 * number JPEGs, once more than one thing has to share the tube.
 *
 * label: NULL when the matching Indoor/Outdoor panel of the same kind isn't
 * enabled — with only one side in the rotation there's nothing to
 * disambiguate, so the tube falls back to blank-or-minus-sign content.
 * center_glyph: "-" (temperature, 2-digit negative) or NULL (every other
 * case — humidity never passes anything here). Called by
 * wx_draw_temp_digits()/wx_draw_humidity_digits() below, defined first
 * since C requires it declared before those use it. */
static void wx_draw_label_tube_shared(const nextube_config_t *cfg, const char *th,
                                  bool wl_sky, int tube, const char *label,
                                  const char *center_glyph)
{
    (void)th;
    if (s_wl_dm_active) {
        /* Same shared-cell convention as the existing DotMatrix Indoor H/T
         * panel (render_cx_panel() kind==2): one cell size fits every
         * string shown together on the tube, not each string picking its
         * own — otherwise the label and the glyph below it would be drawn
         * at two different, visually inconsistent dot pitches. */
        uint8_t *fb = wl_fb();
        if (!fb) return;
        memset(fb, 0, (size_t)LCD_WIDTH * LCD_HEIGHT * 2);
        int cell = label ? dm_fit_cell(label) : 9;   /* 9 = standard full-tube glyph pitch */
        if (center_glyph) {
            int c2 = dm_fit_cell(center_glyph);
            if (c2 < cell) cell = c2;
        }
        dm_paint_grid_bg(fb, cell, 1, s_dm_off_r, s_dm_off_g, s_dm_off_b);
        if (label)
            dm_draw_text_p_on(fb, 40, 40, label, cell, s_dm_on_r, s_dm_on_g, s_dm_on_b);
        if (center_glyph)
            dm_draw_text_p_on(fb, 40, 116, center_glyph, cell, s_dm_on_r, s_dm_on_g, s_dm_on_b);
        display_show_digit(tube, fb, LCD_WIDTH, LCD_HEIGHT);
        return;
    }

    if (wl_sky) {
        uint8_t *fb = wl_fb();
        if (!fb) { wl_tube_sky(tube); return; }
        wl_paint_background(fb, tube, &s_wl_last_scene);

        /* Label — upper zone. Smaller than a full-tube label since it now
         * shares the tube. Fit against "Out" (the wider of the two words)
         * regardless of which one is actually being drawn here, same
         * reasoning as before this moved off tube 5: fr_draw_text()'s
         * per-string auto-fit would otherwise size "In" and "Out"
         * differently just because one has a letter less. */
        if (label) {
            const int REQ_PX = 20;
            int label_by = (s_ft_face_id >= 0) ? 54 : 47;
            if (s_ft_face_id >= 0) {
                uint16_t fit_px = fr_fit_px_size(LCD_WIDTH, (uint8_t)s_ft_face_id,
                                                  REQ_PX, inout_label(cfg->language, false));
                int ttf_by = label_by - (int)(fit_px / 5);   /* same nudge wl_text() applies */
                fr_draw_text_exact(fb, LCD_WIDTH, LCD_HEIGHT, 40, ttf_by,
                                   (uint8_t)s_ft_face_id, fit_px, label,
                                   (uint8_t)s_wl_font_r, (uint8_t)s_wl_font_g, (uint8_t)s_wl_font_b,
                                   s_wl_shadow, s_wl_shadow_r, s_wl_shadow_g, s_wl_shadow_b,
                                   s_wl_shadow_size);
            } else {
                wl_text(fb, 40, label_by, u8g2_font_logisoso20_tf, label,
                        s_wl_font_r, s_wl_font_g, s_wl_font_b, REQ_PX);
            }
        }

        /* center_glyph — lower zone. */
        if (center_glyph)
            wl_text(fb, 40, 134, u8g2_font_logisoso42_tf, center_glyph,
                    s_wl_font_r, s_wl_font_g, s_wl_font_b, 40);

        display_show_digit(tube, fb, LCD_WIDTH, LCD_HEIGHT);
        return;
    }

    /* Classic asset themes. */
    const uint8_t *bg = cx_load_text_bg(tube, cfg);
    if (!bg) display_fill(tube, 0x0000);
    uint16_t fg = ht_sample_theme_color(cfg->theme);
    if (label)
        ht_draw_label(tube, label, 12, fg, bg);
    if (center_glyph)
        ht_draw_str_at(tube, center_glyph, HT_LABEL_H + 12, 90, u8g2_font_logisoso42_tf, fg, bg);
}

/* Tubes 0-4 of a temperature panel (outdoor Temp, or Indoor Temperature). */
static void wx_draw_temp_digits(int temp, bool negative, bool fahrenheit,
                                 const char *th, bool wl_sky,
                                 const nextube_config_t *cfg, const char *label)
{
    char path[128];
    char ds[16];

    if (!wl_sky) flip_prime_blank(4, th);

    bool single_digit = (temp < 10);

    /* Tube 0: always blank */
    if (wl_sky) wl_tube_sky(0);
    else display_show_ampm(0, "blank", th);

    /* Tube 1: "In"/"Out" label, shared with a minus sign when the 2-digit-
     * negative case puts one here — otherwise just the label alone. See
     * wx_draw_label_tube_shared(). */
    const char *center = (negative && !single_digit) ? "-" : NULL;
    wx_draw_label_tube_shared(cfg, th, wl_sky, 1, label, center);

    /* Tube 2: minus (1-digit negative), tens digit (2-digit), or blank —
     * unrelated to the label, which lives on tube 1 above. */
    if (negative && single_digit) {
        if (wl_sky) wl_tube_str(2, u8g2_font_logisoso46_tf, "-", 100);
        else { display_path_temperature(path, sizeof(path), th, "minus"); display_show_image(2, path); }
    } else if (!single_digit) {
        if (wl_sky) { snprintf(ds, sizeof(ds), "%d", temp / 10); wl_tube_str(2, u8g2_font_logisoso46_tf, ds, 100); }
        else { display_path_number(path, sizeof(path), th, temp / 10); display_show_image(2, path); }
    } else {
        if (wl_sky) wl_tube_sky(2);
        else display_show_ampm(2, "blank", th);
    }

    /* Tube 3: units digit */
    if (wl_sky) { snprintf(ds, sizeof(ds), "%d", temp % 10); wl_tube_str(3, u8g2_font_logisoso46_tf, ds, 100); }
    else { display_path_number(path, sizeof(path), th, temp % 10); display_show_image(3, path); }

    /* Tube 4: °C / °F symbol */
    if (wl_sky) wl_tube_str(4, u8g2_font_logisoso28_tf, fahrenheit ? "\xc2\xb0""F" : "\xc2\xb0""C", 91);
    else { display_path_temperature(path, sizeof(path), th, fahrenheit ? "degreef" : "degreec"); display_show_image(4, path); }
}

/* Tube 0 of a humidity panel — the procedural water-droplet glyph, drawn
 * into the shared framebuffer over the theme's blank tile (or the
 * WeatherLive sky) and pushed once.  Same for indoor and outdoor. */
static void wx_draw_humidity_droplet(const char *th, bool wl_sky)
{
    char path[128];
    uint8_t *fb = wl_fb();
    if (fb) {
        if (wl_sky) {
            wl_paint_background(fb, 0, &s_wl_last_scene);
        } else {
            display_path_ampm(path, sizeof(path), th, "blank");
            seed_fb_blank(fb, path);
        }

        const int tip = 36;
        const int cx  = 40;
        const int bcy = 100;
        const int rad = 22;

        if (s_wl_dm_active) {
            /* This icon has a whole tube to itself (value/% live on
             * tubes 2-4) — the 7x14 glyph grid always maps to a full
             * tube, at the same cell=9/gap=2 pitch every other
             * full-tube glyph in this theme uses (digits, AM/PM,
             * sunrise/sunset, arrows); don't scale it down to chase
             * the non-DM procedural droplet's particular geometry.
             * Centred on the tube itself (80), not tip/bcy/rad —
             * those describe the smooth droplet shape this glyph
             * replaces, not this glyph's own placement. */
            dm_draw_glyph(fb, cx, 80, DM_CP_ICON_HUMIDITY, 9, 2, true,
                          s_dm_on_r, s_dm_on_g, s_dm_on_b, s_dm_off_r, s_dm_off_g, s_dm_off_b);
        } else {
        /* Shadow pass: same droplet shape expanded 2 px all round. */
        if (wl_shadow_on()) {
            const int SH = 2;
            for (int sy = tip - SH; sy <= bcy + rad + SH; sy++) {
                if (sy < 0 || sy >= LCD_HEIGHT) continue;
                float w;
                if (sy < tip) {
                    float dist = (float)(tip - sy);
                    w = (dist <= (float)SH) ? ((float)SH - dist) : 0.0f;
                } else if (sy <= bcy) {
                    float t = (float)(sy - tip) / (float)(bcy - tip);
                    w = (float)rad * t * (2.0f - t) + (float)SH;
                } else {
                    float dsy = (float)(sy - bcy);
                    float v   = (float)(rad * rad) - dsy * dsy;
                    w = (v > 0.0f) ? sqrtf(v) + (float)SH : 0.0f;
                }
                int iw = (int)(w + 0.5f);
                for (int sx = cx - iw; sx <= cx + iw; sx++) {
                    if (sx < 0 || sx >= LCD_WIDTH) continue;
                    wl_blend_px(fb + (sy * LCD_WIDTH + sx) * 2,
                                s_wl_shadow_r, s_wl_shadow_g, s_wl_shadow_b, 160);
                }
            }
        }
        for (int y = tip; y <= bcy + rad; y++) {
            if (y < 0 || y >= LCD_HEIGHT) continue;
            int cone_hw = 0;
            if (y <= bcy) {
                float t = (float)(y - tip) / (float)(bcy - tip);
                cone_hw = (int)((float)rad * t * (2.0f - t) + 0.5f);
            }
            for (int x = cx - rad; x <= cx + rad; x++) {
                if (x < 0 || x >= LCD_WIDTH) continue;
                int dx = x - cx, dy = y - bcy;
                bool in_circle = (dx * dx + dy * dy <= rad * rad);
                bool in_cone   = (y <= bcy && (dx < 0 ? -dx : dx) <= cone_hw);
                if (in_circle || in_cone)
                    wl_blend_px(fb + (y * LCD_WIDTH + x) * 2, 80, 160, 255, 255);
            }
        }
        for (int y = bcy - rad + 4; y <= bcy - rad + 12; y++) {
            if (y < 0 || y >= LCD_HEIGHT) continue;
            for (int x = cx - 12; x <= cx - 2; x++) {
                if (x < 0 || x >= LCD_WIDTH) continue;
                int dx = x - (cx - 7), dy = y - (bcy - rad + 8);
                if (dx * dx + dy * dy <= 16)
                    wl_blend_px(fb + (y * LCD_WIDTH + x) * 2, 220, 240, 255, 180);
            }
        }
        }
        display_show_digit(0, fb, LCD_WIDTH, LCD_HEIGHT);
    } else {
        if (wl_sky) wl_tube_sky(0);
        else display_show_ampm(0, "blank", th);
    }
}

/* Tubes 1-4 of a humidity panel: "In"/"Out" label, tens digit, units digit,
 * % symbol. */
static void wx_draw_humidity_digits(int hum, const char *th, bool wl_sky,
                                     const nextube_config_t *cfg, const char *label)
{
    char path[128];
    char ds[16];

    /* Tube 1: "In"/"Out" label — humidity has no minus sign, so this tube
     * never has anything else to share with. See wx_draw_label_tube_shared(). */
    wx_draw_label_tube_shared(cfg, th, wl_sky, 1, label, NULL);

    /* Tube 2: tens digit of humidity (blank if < 10) */
    if (wl_sky) {
        if (hum / 10 == 0) wl_tube_sky(2);
        else { snprintf(ds, sizeof(ds), "%d", hum / 10); wl_tube_str(2, u8g2_font_logisoso46_tf, ds, 100); }
    } else {
        if (hum / 10 == 0) display_show_ampm(2, "blank", th);
        else { display_path_number(path, sizeof(path), th, hum / 10); display_show_image(2, path); }
    }

    /* Tube 3: units digit of humidity */
    if (wl_sky) { snprintf(ds, sizeof(ds), "%d", hum % 10); wl_tube_str(3, u8g2_font_logisoso46_tf, ds, 100); }
    else { display_path_number(path, sizeof(path), th, hum % 10); display_show_image(3, path); }

    /* Tube 4: humidity % symbol.
     * Single char → wl_tube_str would route through wl_glyph (2× full-tube
     * scale, logisoso42 hardcoded), making % fill the tube like a digit.
     * Use wl_text directly for the correct 1× accent-sized rendering.       */
    if (wl_sky) {
        uint8_t *pfb = wl_fb();
        if (pfb) {
            wl_paint_background(pfb, 4, &s_wl_last_scene);
            wl_text(pfb, 40, 91, u8g2_font_logisoso28_tf, "%",
                    s_wl_font_r, s_wl_font_g, s_wl_font_b, 0);
            display_show_digit(4, pfb, LCD_WIDTH, LCD_HEIGHT);
        } else {
            wl_tube_sky(4);
        }
    } else { display_path_humidity(path, sizeof(path), th, "humidity"); display_show_image(4, path); }
}

/* Shared prep for the two indoor SHT30 panels below: resolves th/wl_sky and
 * reads the sensor. On failure (absent or not yet valid) draws the same
 * "no data" dot pattern render_weather() shows before the first outdoor
 * fetch succeeds and returns false — the caller just returns immediately. */
static bool wx_indoor_prep(const nextube_config_t *cfg, const char **th_out,
                           bool *wl_sky_out, sht30_reading_t *s)
{
    if (cx_is_wl_sky(cfg)) wl_ensure_scene(cfg);
    const char *th = wx_panel_prep(cfg);
    bool wl_sky = cx_is_wl_sky(cfg) && s_wl_scene_valid;
    *th_out = th;
    *wl_sky_out = wl_sky;

    if (sht30_get(s)) return true;
    for (int i = 0; i < LCD_COUNT; i++) {
        if (wl_sky) wl_tube_str(i, u8g2_font_logisoso46_tf, ".", 100);
        else display_show_ampm(i, "dot", th);
    }
    return false;
}

/* Blanks tube 5 — neither indoor panel has a weather icon to show there. */
static void wx_tube5_blank(bool wl_sky, const char *th)
{
    if (wl_sky) wl_tube_sky(5);
    else display_show_ampm(5, "blank", th);
}

/* Panel 5 — Indoor Temperature (SHT30). Same tube layout as the outdoor
 * Temperature panel (wx_draw_temp_digits, including the "In" label shared
 * on tube 1 — see wx_draw_label_tube_shared()); tube 5 is plain blank, since
 * Indoor has no weather icon to show there either way. Independent of
 * weather_get()'s outdoor data, so it still renders correctly even if the
 * outdoor fetch has never succeeded. */
static void render_weather_indoor_temp(const nextube_config_t *cfg)
{
    const char *th; bool wl_sky; sht30_reading_t s;
    if (!wx_indoor_prep(cfg, &th, &wl_sky, &s)) return;

    bool fahrenheit = (strncmp(cfg->temp_format, "Fahrenheit", 10) == 0);
    temp_val_t tv = temp_sign_magnitude(s.temp_c, fahrenheit);
    /* Only label "In" when Outdoor Temp is also enabled — see
     * wx_draw_label_tube_shared(). */
    wx_draw_temp_digits(tv.value, tv.negative, fahrenheit, th, wl_sky, cfg,
                        cfg->weather_panel0_en ? inout_label(cfg->language, true) : NULL);
    wx_tube5_blank(wl_sky, th);
}

/* Panel 6 — Indoor Humidity (SHT30). Same tube layout as the outdoor
 * Humidity panel (droplet on tube 0, unchanged, "In" label on tube 1 — see
 * wx_draw_label_tube_shared()); tube 5 is plain blank. */
static void render_weather_indoor_hum(const nextube_config_t *cfg)
{
    const char *th; bool wl_sky; sht30_reading_t s;
    if (!wx_indoor_prep(cfg, &th, &wl_sky, &s)) return;

    int hum = (int)(s.humidity + 0.5f);
    if (hum < 0)  hum = 0;
    if (hum > 99) hum = 99;

    wx_draw_humidity_droplet(th, wl_sky);
    /* Only label "In" when Outdoor Humidity is also enabled — see above. */
    wx_draw_humidity_digits(hum, th, wl_sky, cfg,
                        cfg->weather_panel1_en ? inout_label(cfg->language, true) : NULL);
    wx_tube5_blank(wl_sky, th);
}

/* ── Weather page 7: rain / snow outlook ──────────────────────────────────────────────────────────────────────────────
 * The next 24 hours of precipitation as one smooth area chart across the six tubes (an hour is 20 px, four per tube; the curve is a
 * Catmull-Rom spline through the hourly points, filled with a fade into the background). It is drawn over the same background as the
 * other weather pages (the live sky on WeatherLive, the theme's blank image otherwise), in light ink with a blue accent on a dark
 * background and navy ink with a deeper blue on a light one (read off the background itself). With WeatherLive animation on, the sky
 * keeps moving behind it: the chart is built once as an overlay and laid over each repainted sky frame (see ol_overlay_*). Height grows with the square root of the hourly amount
 * (full height at 4 mm/h), so drizzle is still visible; blue for rain, light cyan for snow. A white dot marks this hour and the heaviest
 * hour, dotted guides sit at 1 and 2.5 mm/h. Above it, one headline row, one cell per tube: kind, start, in how long (or NOW to when),
 * peak per hour, chance, duration.  Below it, one time pill per tube, with a tick up to its hour. */

/* Everything one frame of the page is drawn from, worked out once per redraw. */
typedef struct {
    weather_outlook_t o;
    bool     ok, light, dm, ft, h12;
    int      h0, pk, ink_r, ink_g, ink_b;
    float    pk_mm;
    float    yv[24];
    char     txt[LCD_COUNT][16];
    int      cr[LCD_COUNT], cg[LCD_COUNT], cb[LCD_COUNT];
} ol_ctx_t;

/* The page's own state, in one place. Without live animation the page does not move, so it is drawn only when what it shows changed
 * (sig) or when it has not been drawn for a while (last_us: another page, or a burn-in session, has had the tubes since). With it, the
 * chart and text are kept as a premultiplied overlay in PSRAM (px, a) that is laid over each repainted sky frame. */
typedef struct {
    ol_ctx_t c;                                  /* what the last frame was drawn from (file-scope, not the display task's stack) */
    uint32_t sig;
    int64_t  last_us;
    bool     light;                              /* light background: dark ink, deeper blue; read once per visit */
    uint8_t *px, *a;                             /* overlay: LCD_COUNT x RGB565 over black, LCD_COUNT x opacity 0..255, then LCD_COUNT x LCD_HEIGHT row flags */
    bool     ov_valid;
    int64_t  ov_used_us;
} ol_state_t;
static ol_state_t s_ol;

/* Draws tube t of the page (chart, markers, pills, headline) over whatever is already in fb. */
static void ol_draw_tube(uint8_t *fb, int t, const ol_ctx_t *c)
{
    const weather_outlook_t *o = &c->o;
    const bool ok = c->ok, light = c->light, dm = c->dm, ft = c->ft;
    const int ink_r = c->ink_r, ink_g = c->ink_g, ink_b = c->ink_b;
    const float span = (float)(OUTLOOK_YMAX - OUTLOOK_TOP);

    ol_cols_t cols;   /* the slice of the 480-px-wide curve that falls in this tube */
    for (int x = 0; x <= LCD_WIDTH; x++) cols.y[x] = ol_row(ol_curve(c->yv, t * LCD_WIDTH + x), OUTLOOK_TOP, OUTLOOK_YMAX);
    for (int x = 0; x < LCD_WIDTH; x++) {
        const int h = (t * LCD_WIDTH + x) / 20;
        cols.snow[x] = ok && h < (int)o->hours && o->snow[h];
    }

    /* dotted guides at 1 and 2.5 mm/h, then a thin vertical at the hour each tube's time pill names ("now" on the first), down to the pill */
    ol_guide(fb, (int)((float)OUTLOOK_YMAX - 0.5f * span + 0.5f), 8, LCD_WIDTH, 8, 3, ink_r, ink_g, ink_b);                  /* 1 mm/h */
    ol_guide(fb, (int)((float)OUTLOOK_YMAX - sqrtf(2.5f / 4.0f) * span + 0.5f), 8, LCD_WIDTH, 8, 3, ink_r, ink_g, ink_b);   /* 2.5 mm/h */
    for (int y = OUTLOOK_TOP - 4; y < LCD_HEIGHT - 18; y++) ol_mix(fb, 10, y, ink_r, ink_g, ink_b, 110);

    ol_curve_fill(fb, &cols, 0, LCD_WIDTH, OUTLOOK_TOP, OUTLOOK_YMAX, light);
    ol_dot(fb, 10, cols.y[10], ink_r, ink_g, ink_b);   /* a dot on the curve at each time pill's hour, like the one at "now" */
    if (c->pk >= 0 && c->pk / 4 == t) {
        const int px = (c->pk % 4) * 20 + 10;
        ol_peak(fb, px, cols.y[px], c->pk_mm, ok && o->snow[c->pk], light, ink_r, ink_g, ink_b);
    }

    /* One time label per tube, for the hour the tube starts at ("now" on the first), on a pill so it reads on any sky, joined to its dot on the
     * curve by the vertical line above. They use the pixel font, so they look the same with every theme and font. */
    {
        const int hoff = t * 4;   /* this tube holds hours hoff .. hoff + 3; the first one sits at column 10 */
        char lab[8];
        const unsigned hr = (unsigned)((c->h0 + hoff) % 24);
        if (hoff == 0)    snprintf(lab, sizeof(lab), "now");
        else if (c->h12)  snprintf(lab, sizeof(lab), "%u%c", (hr % 12u ? hr % 12u : 12u) % 100u, hr < 12u ? 'a' : 'p');
        else              snprintf(lab, sizeof(lab), "%02u", hr % 100u);
        const int pw = ol_time_pill_w(lab);
        int lx = 10 - pw / 2;
        if (lx < 2) lx = 2;
        if (lx > LCD_WIDTH - 2 - pw) lx = LCD_WIDTH - 2 - pw;
        const int ly = LCD_HEIGHT - 18;
        ol_time_pill(fb, lx, ly, lab, light);
    }

    /* Headline cell: each cell takes the largest size that fits the tube (up to 28 px high), centred on row 16. DotMatrix treats the baseline
     * as the line centre. */
    const char *str = c->txt[t];
    if (str[0]) {
        if (dm) {
            wl_text(fb, 40, 16, u8g2_font_logisoso20_tf, str, c->cr[t], c->cg[t], c->cb[t], 24);
        } else if (ft) {
            /* fit to 72 px (fr_fit_px_size leaves a 10 px margin on each side of the width it is given) and draw at exactly that size */
            const uint16_t px   = fr_fit_px_size(LCD_WIDTH + 12, (uint8_t)s_ft_face_id, 28, str);
            const uint16_t px_free = fr_fit_px_size(1000, (uint8_t)s_ft_face_id, 28, str);
            const int cap = px_free ? (int)(28u * px / px_free) : 28;   /* glyph height after the width shrink */
            fr_draw_text_exact(fb, LCD_WIDTH, LCD_HEIGHT, 40, 16 + cap / 2, (uint8_t)s_ft_face_id, px, str,
                               (uint8_t)c->cr[t], (uint8_t)c->cg[t], (uint8_t)c->cb[t],
                               s_wl_shadow, s_wl_shadow_r, s_wl_shadow_g, s_wl_shadow_b, s_wl_shadow_size);
        } else {
            static const uint8_t *const fonts[4] = { u8g2_font_logisoso28_tf, u8g2_font_logisoso24_tf, u8g2_font_logisoso20_tf, u8g2_font_logisoso16_tf };
            static const int heights[4] = { 28, 24, 20, 16 };
            int pick = 3;
            for (int i = 0; i < 3; i++) {
                u8g2_SetFont(&s_u8g2, fonts[i]);
                if ((int)u8g2_GetUTF8Width(&s_u8g2, str) <= 74) { pick = i; break; }
            }
            wl_text(fb, 40, 16 + heights[pick] / 2, fonts[pick], str, c->cr[t], c->cg[t], c->cb[t], 0);
        }
    }
}

/* Live sky behind the page: the chart and text are drawn once onto black and once onto white, which gives every pixel its colour and its
 * opacity, so each animation tick only has to repaint the sky and lay that over it, one write per tube. The overlay is about 230 KB of
 * PSRAM, taken on first use and given back after five minutes without the page. */
#define OL_PIX ((size_t)LCD_WIDTH * LCD_HEIGHT)
#define OL_ROWS(t) (s_ol.a + OL_PIX * LCD_COUNT + (size_t)(t) * LCD_HEIGHT)   /* per tube: 1 for a row that holds anything (most of a tube is empty) */

static bool ol_overlay_alloc(void)
{
    if (!s_ol.px) s_ol.px = PSRAM_MALLOC(OL_PIX * 2 * LCD_COUNT);
    if (!s_ol.a)  s_ol.a  = PSRAM_MALLOC(OL_PIX * LCD_COUNT + (size_t)LCD_COUNT * LCD_HEIGHT);
    return s_ol.px && s_ol.a;
}

/* Called from the other weather pages: frees the overlay once panel 7 has been away for a while. */
static void ol_overlay_release_if_idle(void)
{
    if (!s_ol.px || esp_timer_get_time() - s_ol.ov_used_us < 300LL * 1000000LL) return;
    free(s_ol.px);
    free(s_ol.a);
    s_ol.px = s_ol.a = NULL;
    s_ol.ov_valid = false;
}

static void ol_overlay_build(uint8_t *fb, const ol_ctx_t *c)
{
    for (int t = 0; t < LCD_COUNT; t++) {
        uint8_t *op = s_ol.px + (size_t)t * OL_PIX * 2;
        uint8_t *oa = s_ol.a + (size_t)t * OL_PIX;
        memset(fb, 0x00, OL_PIX * 2);
        ol_draw_tube(fb, t, c);
        memcpy(op, fb, OL_PIX * 2);
        memset(fb, 0xFF, OL_PIX * 2);
        ol_draw_tube(fb, t, c);
        uint8_t *rows = OL_ROWS(t);
        memset(rows, 0, LCD_HEIGHT);
        for (size_t i = 0; i < OL_PIX; i++) {
            const int b = (op[i * 2] << 8) | op[i * 2 + 1], w = (fb[i * 2] << 8) | fb[i * 2 + 1];
            int dr = ((w >> 11) & 31) - ((b >> 11) & 31), dg = ((w >> 5) & 63) - ((b >> 5) & 63), db = (w & 31) - (b & 31);
            if (dr < 0) dr = 0;
            if (dg < 0) dg = 0;
            if (db < 0) db = 0;
            int a = 255 - (dr * 255 / 31 + dg * 255 / 63 + db * 255 / 31) / 3;   /* white shows through by (1 - opacity) */
            if (a < 6)        { a = 0; op[i * 2] = op[i * 2 + 1] = 0; }
            else if (a > 249) a = 255;
            oa[i] = (uint8_t)a;
            if (a) rows[i / LCD_WIDTH] = 1;
        }
    }
    s_ol.ov_valid = true;
}

static void ol_overlay_apply(uint8_t *fb, int t)
{
    const uint8_t *op = s_ol.px + (size_t)t * OL_PIX * 2;
    const uint8_t *oa = s_ol.a + (size_t)t * OL_PIX;
    for (int y = 0; y < LCD_HEIGHT; y++) {
        if (!OL_ROWS(t)[y]) continue;   /* a transparent row: the sky shows through untouched, nothing to read */
        for (size_t i = (size_t)y * LCD_WIDTH, end = i + LCD_WIDTH; i < end; i++) {
            const int a = oa[i];
            if (!a) continue;
            uint8_t *d = fb + i * 2;
            if (a == 255) { d[0] = op[i * 2]; d[1] = op[i * 2 + 1]; continue; }
            const int bg = (d[0] << 8) | d[1], ov = (op[i * 2] << 8) | op[i * 2 + 1], k = 255 - a;
            int r = ((ov >> 11) & 31) + ((((bg >> 11) & 31) * k) >> 8);
            int g = ((ov >> 5) & 63)  + ((((bg >> 5) & 63) * k) >> 8);
            int b = (ov & 31)         + (((bg & 31) * k) >> 8);
            if (r > 31) r = 31;
            if (g > 63) g = 63;
            if (b > 31) b = 31;
            const int px = (r << 11) | (g << 5) | b;
            d[0] = (uint8_t)(px >> 8);
            d[1] = (uint8_t)(px & 0xFF);
        }
    }
}

/* Brightness of the background behind the chart (0..255), sampled at three rows. On the procedural sky it comes straight from the scene's
 * top and horizon colours; on a theme image or a custom background the tube is painted into fb and read back. */
static int ol_background_luma(uint8_t *fb, bool wl_sky, bool sky_procedural, const char *bg_path)
{
    int sum = 0, n = 0;
    if (wl_sky && sky_procedural) {
        for (int y = 70; y <= 130; y += 30) {
            const int tt = y * 255 / (LCD_HEIGHT - 1);
            const int r = s_wl_last_scene.tr + (s_wl_last_scene.hr - s_wl_last_scene.tr) * tt / 255;
            const int g = s_wl_last_scene.tg + (s_wl_last_scene.hg - s_wl_last_scene.tg) * tt / 255;
            const int b = s_wl_last_scene.tb + (s_wl_last_scene.hb - s_wl_last_scene.tb) * tt / 255;
            sum += (r * 30 + g * 59 + b * 11) / 100;
            n++;
        }
        return sum / n;
    }
    for (int tt = 0; tt < 2; tt++) {
        if (wl_sky) wl_paint_background(fb, tt * 3, &s_wl_last_scene);
        else        seed_fb_blank(fb, bg_path);
        for (int y = 70; y <= 130; y += 30)
            for (int x = 20; x <= 60; x += 40) {
                const uint8_t *px = fb + ((size_t)y * LCD_WIDTH + (size_t)x) * 2;
                const int v = (px[0] << 8) | px[1];
                sum += (((v >> 11) & 31) * 8 * 30 + ((v >> 5) & 63) * 4 * 59 + (v & 31) * 8 * 11) / 100;
                n++;
            }
    }
    return sum / n;
}

static void render_weather_outlook(const nextube_config_t *cfg)
{
    ol_ctx_t *c = &s_ol.c;
    c->ok = weather_get_outlook(&c->o);
    const weather_outlook_t *o = &c->o;
    uint8_t *fb = wl_fb();
    if (!fb) return;
    c->h12 = (strcmp(cfg->time_type, "12H") == 0);
    time_t now_t = time(NULL);
    struct tm lt;
    localtime_r(&now_t, &lt);
    c->h0 = lt.tm_hour;   /* hour of slot 0 */

    /* Background: the live sky (WeatherLive / Custom) or the theme's blank image, like the other weather pages. */
    const char *th = wx_panel_prep(cfg);
    if (cx_is_wl_sky(cfg)) wl_ensure_scene(cfg);
    const bool wl_sky = cx_is_wl_sky(cfg) && s_wl_scene_valid;
    char bg_path[160];
    snprintf(bg_path, sizeof(bg_path), "/images/themes/%.60s/AMPM/blank.jpg", th);
    /* The sky is the procedural one, not a fixed theme image or a custom background. */
    const bool sky_procedural = !(s_wl_is_custom && s_wl_bg_theme[0] != '\0' && strncmp(s_wl_bg_theme, "WeatherLive", 11) != 0);
    /* Same test as the display task's wl_anim_tick: the sky only moves when WeatherLive animation (or night-colour drift) is on. */
    const bool animated = wl_sky && sky_procedural && (cfg->wlive_animate || (cfg->custom_night_colors && cfg->custom_night_drift));

    const int64_t now_us = esp_timer_get_time();
    const bool reentry = (now_us - s_ol.last_us >= 1500000);

    /* Light or dark is read off the background itself (the sky brightens and darkens through the day), once per visit, so the palette never
     * flips mid-screen. */
    if (reentry) s_ol.light = ol_background_luma(fb, wl_sky, sky_procedural, bg_path) >= 120;
    c->light = s_ol.light;
    c->ink_r = c->light ? 10 : 255;  c->ink_g = c->light ? 25 : 255;  c->ink_b = c->light ? 55 : 255;
    c->dm = s_wl_dm_active;
    c->ft = !c->dm && s_ft_face_id >= 0;

    /* One headline cell per tube. Numbers are masked to a known width so the compiler can see every snprintf fits. */
    memset(c->txt, 0, sizeof(c->txt));
    for (int t = 0; t < LCD_COUNT; t++) { c->cr[t] = c->cg[t] = c->cb[t] = 255; }   /* text: white with a black shadow, day and night, like the clock face */
    const bool snow_ev = c->ok && o->event && o->snow_event;
    if (!c->ok) {
        snprintf(c->txt[2], sizeof(c->txt[2]), "--");
    } else if (!o->event) {
        snprintf(c->txt[1], sizeof(c->txt[1]), "DRY");
        snprintf(c->txt[2], sizeof(c->txt[2]), "next");
        snprintf(c->txt[3], sizeof(c->txt[3]), "%uH", (unsigned)o->hours % 100u);
    } else {
        snprintf(c->txt[0], sizeof(c->txt[0]), "%s", o->snow_event ? "SNOW" : "RAIN");
        c->cr[0] = ol_acc_pal[0][snow_ev][0];  c->cg[0] = ol_acc_pal[0][snow_ev][1];  c->cb[0] = ol_acc_pal[0][snow_ev][2];   /* pale accent; the shadow carries it */
        char hh[10];
        if (o->now) {
            snprintf(c->txt[1], sizeof(c->txt[1]), "NOW");
            outlook_fmt_hour(hh, sizeof(hh), o->start_hour + (int)o->duration_h, c->h12);
            snprintf(c->txt[2], sizeof(c->txt[2]), "to %s", hh);
        } else {
            outlook_fmt_hour(c->txt[1], sizeof(c->txt[1]), o->start_hour, c->h12);
            outlook_eta_text(c->txt[2], sizeof(c->txt[2]), o->start_min);
        }
        unsigned mm10 = (o->peak_mm > 0.0f) ? (unsigned)(o->peak_mm * 10.0f + 0.5f) : 0u;
        mm10 %= 100u;
        snprintf(c->txt[3], sizeof(c->txt[3]), "%u.%umm", mm10 / 10u, mm10 % 10u);
        snprintf(c->txt[4], sizeof(c->txt[4]), "%u%%", (unsigned)o->chance_pct % 1000u);
        snprintf(c->txt[5], sizeof(c->txt[5]), "for %uh", (unsigned)o->duration_h % 100u);
    }

    uint32_t sig = 2166136261u;
#define OUTLOOK_MIX(v) do { sig ^= (uint32_t)(v); sig *= 16777619u; } while (0)
    OUTLOOK_MIX(c->ok);
    OUTLOOK_MIX(o->hours);
    OUTLOOK_MIX(c->h0);
    OUTLOOK_MIX(c->h12);
    OUTLOOK_MIX(c->light);
    OUTLOOK_MIX(wl_sky);
    OUTLOOK_MIX(c->ft);
    OUTLOOK_MIX(c->dm);
    OUTLOOK_MIX(s_ft_face_id);
    for (const char *ch = cfg->custom_info_font; *ch; ch++) OUTLOOK_MIX((uint8_t)*ch);
    for (const char *ch = cfg->custom_font; *ch; ch++) OUTLOOK_MIX((uint8_t)*ch);   /* a changed font must rebuild the text (and the live-sky overlay) */
    OUTLOOK_MIX((uint32_t)(int32_t)s_burnin_shift_x);
    OUTLOOK_MIX(s_lut_gen);
    for (int h = 0; h < (int)o->hours; h++) { OUTLOOK_MIX((unsigned)(fminf(o->mm[h], 200.0f) * 20.0f)); OUTLOOK_MIX(o->snow[h]); }
    for (int t = 0; t < LCD_COUNT; t++) {
        OUTLOOK_MIX(c->cr[t]); OUTLOOK_MIX(c->cg[t]); OUTLOOK_MIX(c->cb[t]);
        for (const char *ch = c->txt[t]; *ch; ch++) OUTLOOK_MIX((uint8_t)*ch);
    }
#undef OUTLOOK_MIX
    const bool changed = (sig != s_ol.sig);
    s_ol.last_us = now_us;
    s_ol.sig     = sig;
    const bool live = animated && ol_overlay_alloc();
    if (!live && !changed && !reentry) return;

    /* Row of every hourly point, then the heaviest hour (it gets a dot). */
    c->pk = -1;
    c->pk_mm = 0.04f;
    const float span = (float)(OUTLOOK_YMAX - OUTLOOK_TOP);
    for (int h = 0; h < 24; h++) {
        const float mm = (c->ok && h < (int)o->hours) ? o->mm[h] : 0.0f;
        c->yv[h] = (float)OUTLOOK_YMAX - sqrtf(fminf(fmaxf(mm, 0.0f), 4.0f) / 4.0f) * span;
        if (mm > c->pk_mm) { c->pk_mm = mm; c->pk = h; }
    }

    /* A black 1 px shadow behind the white text, whatever the other pages use. Restored afterwards. */
    const bool    sv_shadow = s_wl_shadow;
    const uint8_t sv_sr = s_wl_shadow_r, sv_sg = s_wl_shadow_g, sv_sb = s_wl_shadow_b, sv_ss = s_wl_shadow_size;
    s_wl_shadow = true;
    s_wl_shadow_r = s_wl_shadow_g = s_wl_shadow_b = 0;
    s_wl_shadow_size = 1;

    if (live) {
        s_ol.ov_used_us = now_us;
        if (changed || !s_ol.ov_valid) ol_overlay_build(fb, c);
    }
    for (int t = 0; t < LCD_COUNT; t++) {
        if (wl_sky) wl_paint_background(fb, t, &s_wl_last_scene);
        else        seed_fb_blank(fb, bg_path);
        if (live) ol_overlay_apply(fb, t);
        else      ol_draw_tube(fb, t, c);
        display_show_digit(t, fb, LCD_WIDTH, LCD_HEIGHT);   /* one write per tube */
    }
    s_wl_shadow = sv_shadow;
    s_wl_shadow_r = sv_sr;  s_wl_shadow_g = sv_sg;  s_wl_shadow_b = sv_sb;  s_wl_shadow_size = sv_ss;
}

/* render_weather – panel 0 = temperature + icon, panel 1 = humidity + icon,
 *                  panel 2 = sunrise + sunset times, panels 5/6 = indoor
 *                  temperature/humidity (SHT30, dedicated renderers above).
 *
 * Panel layout (auto-cycles in the display task):
 *
 *  Panel 0 — temperature (tubes 0-indexed). Tube 1 carries the "Out" label
 *  only when the matching Indoor Temp panel is also enabled (SHT30 present);
 *  otherwise blank except for a 2-digit-negative minus sign, which shares
 *  the tube with it (see wx_draw_label_tube_shared()). Tube 2 is unaffected
 *  by the label — same minus/tens/blank content:
 *    positive 1-digit:  0=blank  1=Out       2=blank  3=units  4=°C/°F
 *    positive 2-digit:  0=blank  1=Out       2=tens   3=units  4=°C/°F
 *    negative 1-digit:  0=blank  1=Out       2=minus  3=units  4=°C/°F
 *    negative 2-digit:  0=blank  1=Out+minus 2=tens   3=units  4=°C/°F
 *                     tube 5 = weather icon (untouched by the label)
 *
 *  Panel 1 — humidity (tube 1 = "Out", same enabled-Indoor-Hum condition as
 *  above; humidity has no minus sign):
 *    [droplet glyph] [Out] [hum_tens/blank] [hum_units] [%] [icon]
 *
 *  Panel 2 — sunrise + sunset:
 *    [rise_icon] [rise_time] [blank] [blank] [set_icon] [set_time]
 *
 *  Panels 5/6 — indoor temp/humidity: identical layout to 0/1 but with "In"
 *    on tube 1 (shown only when the matching Outdoor panel is also enabled)
 *    and tube 5 plain blank (render_weather_indoor_*() above, dispatched
 *    before this function's outdoor-weather validity check).
 */
static void render_weather(const nextube_config_t *cfg, int panel, bool anim_only,
                           int hilo_phase)
{
    /* Panels 5/6 — indoor temperature/humidity (SHT30) — dispatch first,
     * before the outdoor weather_get() validity check below: indoor
     * readings are independent of the outdoor fetch, so an outdoor-fetch
     * failure shouldn't blank an otherwise-valid indoor panel. */
    wl_load_style(cfg);
    if (panel != WEATHER_PANEL_RAIN) ol_overlay_release_if_idle();   /* panel 7's live-sky overlay, once it has been away for a while */
    if (panel == WEATHER_PANEL_INTMP) { render_weather_indoor_temp(cfg); return; }
    if (panel == WEATHER_PANEL_INHUM) { render_weather_indoor_hum(cfg);  return; }
    if (panel == WEATHER_PANEL_RAIN)  { render_weather_outlook(cfg);     return; }   /* its own data source, like the indoor panels */

    if (cx_is_wl_sky(cfg)) wl_ensure_scene(cfg);   /* keep anim_t current */
    const char *th = wx_panel_prep(cfg);
    const weather_data_t *w = weather_get();
    bool wl_sky = cx_is_wl_sky(cfg) && s_wl_scene_valid;
    char path[128];

    if (!w || !w->valid) {
        for (int i = 0; i < LCD_COUNT; i++) {
            if (wl_sky) wl_tube_str(i, u8g2_font_logisoso46_tf, ".", 100);
            else display_show_ampm(i, "dot", th);
        }
        return;
    }

    /* Panel 4 — Hi/Lo — dedicated renderer; hilo_phase 0 = HI, 1 = LO */
    if (panel == WEATHER_PANEL_HILO) {
        render_weather_hilo(cfg, hilo_phase == 0);
        return;
    }

    /* Panel 8 — Station — three views, phase = which one */
    if (panel == WEATHER_PANEL_STATION) {
        render_weather_station(cfg, hilo_phase);
        return;
    }

    /* Panel 3 — wind speed — handled by a dedicated renderer */
    if (panel == WEATHER_PANEL_WIND) {
        render_weather_wind(cfg);
        return;
    }

    /* Panel 2 — sunrise/sunset — handled by a dedicated renderer */
    if (panel == WEATHER_PANEL_SUN) {
        time_t now = time(NULL);
        struct tm lt;
        localtime_r(&now, &lt);
        render_weather_sun(cfg, &lt, anim_only, hilo_phase);
        return;
    }

    /* Temperature in the configured unit */
    bool fahrenheit = (strncmp(cfg->temp_format, "Fahrenheit", 10) == 0);
    temp_val_t tv = temp_sign_magnitude(w->temp_c, fahrenheit);
    bool negative = tv.negative;
    int  temp     = tv.value;

    int hum = (int)(w->humidity + 0.5f);
    if (hum < 0)  hum = 0;
    if (hum > 99) hum = 99;

    const char *icon = (w->icon[0] != '\0') ? w->icon : "sun";

    /* Tube 5 (weather icon) — sky fill for WeatherLive (no icon assets).
     * Untouched by the "Out" label, which lives on tube 1 now (see
     * wx_draw_label_tube_shared()). */
    if (wl_sky) {
        wl_tube_sky(5);
    } else {
        display_path_weather(path, sizeof(path), th, icon);
        display_show_image(5, path);
    }

    /* "Out" only shows when the matching Indoor panel is also enabled and
     * the sensor is present — mirrors the check in render_weather_indoor_*(). */
    bool sht_present = sht30_is_present();

    /* ── Panel 1: humidity ─────────────────────────────────────────── */
    /* Layout: 0=droplet glyph  1=label  2=tens/blank  3=units  4=%  5=icon */
    if (panel == 1) {
        wx_draw_humidity_droplet(th, wl_sky);
        wx_draw_humidity_digits(hum, th, wl_sky, cfg,
                            (cfg->weather_panel6_en && sht_present) ? inout_label(cfg->language, false) : NULL);
        return;
    }

    /* ── Panel 0: temperature ──────────────────────────────────────── */
    wx_draw_temp_digits(temp, negative, fahrenheit, th, wl_sky, cfg,
                        (cfg->weather_panel5_en && sht_present) ? inout_label(cfg->language, false) : NULL);
}


/* ── render_ticker ───────────────────────────────────────────────────
 * Called once per 200 ms tick while an MQTT ticker is active.
 *
 * The text scrolls right-to-left across all 6 tubes using logisoso28.
 * For tube i, the text is drawn at x = s_ticker_state.x_start − i×80
 * in the U8g2 local coordinate space.  With U8G2_16BIT, negative values
 * cause U8g2 to clip correctly: glyphs whose right edge ≤ 0 are skipped,
 * and glyphs that straddle x=0 are rendered with their left columns
 * clipped — exactly the "partial entry from left" behaviour required.
 * ht_blit_at reads only columns 0..79 from the 128-wide U8g2 buffer, so
 * text drawn beyond column 79 is automatically invisible on that tube.
 *
 * Vertical layout: logisoso28 ascent ≈28 descent ≈−6 → text band ~34 px.
 * The buffer (64 rows) is centred in the 160-row tube at y_tube = 48. */
/* 2× pixel-scaled blit of the ticker text band for one tube.
 * Reads LCD_WIDTH/TICKER_SCALE = 40 source columns and 64 source rows from the
 * U8g2 buffer and scales each pixel to a 2×2 block → 80×128 output, written at
 * a TICKER_Y_MARGIN-row top offset.  Non-lit pixels are solid black; the 16-row
 * top/bottom margins are left untouched (blanked once at ticker start), so the
 * band stays centred in the 160-row tube without repainting the margins each
 * tick.  Mirrors the scaling loop in pin_draw_tube(). */
static void ht_blit_ticker_2x(int tube, const uint8_t *tile_buf, uint16_t fg)
{
    /* Per-tube brightness + gamma on fg (bg is always black → stays black). */
    fg = wl_apply_px(fg, tube, s_gamma_lut_active[tube]);
    uint8_t fg_hi = (uint8_t)(fg >> 8);
    uint8_t fg_lo = (uint8_t)(fg & 0xFF);
    const int BUF_W = 128;

    select_tube(tube);
    uint8_t ox = (uint8_t)((int)LCD_OFFSET_X + (int)s_burnin_shift_x
                            + (int)s_col_offsets[tube] + (int)s_profile_col_off[tube]);
    uint8_t oy = (uint8_t)((int)LCD_OFFSET_Y + (int)s_row_offsets[tube] + (int)s_profile_row_off[tube]
                            + TICKER_Y_MARGIN);
    open_lcd_window(ox, oy, (uint8_t)LCD_WIDTH, (uint8_t)TICKER_OUT_H);

    uint8_t chunk[LCD_WIDTH * 2 * DISP_CHUNK_ROWS];   /* 1280 B — SRAM stack */
    for (int out_row = 0; out_row < TICKER_OUT_H; out_row += DISP_CHUNK_ROWS) {
        int rows = (out_row + DISP_CHUNK_ROWS <= TICKER_OUT_H) ? DISP_CHUNK_ROWS
                                                               : TICKER_OUT_H - out_row;
        for (int r = 0; r < rows; r++) {
            int src_row  = (out_row + r) / TICKER_SCALE;
            int tile_row = src_row / 8;
            int bit      = src_row % 8;
            for (int src_col = 0; src_col < LCD_WIDTH / TICKER_SCALE; src_col++) {
                bool    lit = (tile_buf[tile_row * BUF_W + src_col] >> bit) & 1;
                uint8_t hi  = lit ? fg_hi : 0x00;
                uint8_t lo  = lit ? fg_lo : 0x00;
                int     oc  = src_col * TICKER_SCALE;
                chunk[(r * LCD_WIDTH + oc    ) * 2]     = hi;
                chunk[(r * LCD_WIDTH + oc    ) * 2 + 1] = lo;
                chunk[(r * LCD_WIDTH + oc + 1) * 2]     = hi;
                chunk[(r * LCD_WIDTH + oc + 1) * 2 + 1] = lo;
            }
        }
        spi_tx_sync(chunk, (size_t)(rows * LCD_WIDTH * 2));
    }
    deselect_all();
}

static void render_ticker(const nextube_config_t *cfg)
{
    uint16_t fg = ht_sample_theme_color(cfg->theme);

    u8g2_SetFont(&s_u8g2, u8g2_font_logisoso28_tf);
    int ascent  = (int)u8g2_GetAscent(&s_u8g2);
    int descent = (int)u8g2_GetDescent(&s_u8g2);
    /* Baseline that centres the glyph band in the 64-row buffer; the 2× blit
     * then doubles it into the 128-row output band. */
    int y_base = (64 + ascent + descent) / 2;
    if (y_base < ascent) y_base = ascent;
    if (y_base > 63)     y_base = 63;

    for (int tube = 0; tube < LCD_COUNT; tube++) {
        u8g2_ClearBuffer(&s_u8g2);
        /* The U8g2 buffer is half the on-screen resolution (each buffer pixel
         * becomes a 2×2 on-screen block), so the per-tube draw offset is the
         * on-screen offset divided by TICKER_SCALE.  (x_start - tube*80) is
         * always a multiple of 4, so the /2 is exact even when negative.
         * Negative x_draw lets U8g2 clip glyphs scrolling off the left edge. */
        int x_draw = (s_ticker_state.x_start - tube * LCD_WIDTH) / TICKER_SCALE;
        u8g2_DrawUTF8(&s_u8g2, (u8g2_uint_t)x_draw,
                      (u8g2_uint_t)y_base,
                      s_ticker_state.text);
        ht_blit_ticker_2x(tube, u8g2_GetBufferPtr(&s_u8g2), fg);
    }

    /* Advance scroll position (on-screen pixels; speed set via HA MQTT) */
    s_ticker_state.x_start -= s_ticker_scroll_px;

    /* Finished when the text's right edge has scrolled past tube 0's left edge.
     * text_px_w is the on-screen width (2× the native glyph width). */
    if (s_ticker_state.x_start + s_ticker_state.text_px_w < 0) {
        s_ticker_state.running = false;
        ha_mqtt_ticker_clear();
        /* Blank all tubes so the normal mode gets a clean canvas on the next tick */
        for (int _t = 0; _t < LCD_COUNT; _t++) display_fill(_t, 0x0000);
        ESP_LOGI(TAG, "Ticker scroll complete");
    }
}

/* ── Ticker speed API ────────────────────────────────────────────────
 * Set/get the marquee scroll speed in on-screen pixels per 200 ms tick.
 * Driven by the Home Assistant MQTT "Ticker Speed" number entity.
 * A plain int read/write is atomic on the ESP32, so no lock is needed:
 * the display task reads s_ticker_scroll_px once per tick and the MQTT
 * task writes it from the event handler. */
void display_set_ticker_speed(int px)
{
    if (px < TICKER_SCROLL_MIN) px = TICKER_SCROLL_MIN;
    if (px > TICKER_SCROLL_MAX) px = TICKER_SCROLL_MAX;
    s_ticker_scroll_px = px;
    ESP_LOGI(TAG, "Ticker speed set to %d px/tick", px);
}

int display_get_ticker_speed(void)
{
    return s_ticker_scroll_px;
}

/* ── Main display task ──────────────────────────────────────────────── */
static void display_task(void *arg)
{
    /* Mutexes created in display_init(); only allocate here if somehow missed. */
    if (!s_timer_mutex)   s_timer_mutex   = xSemaphoreCreateMutex();
    if (!s_cx_push_mutex) s_cx_push_mutex = xSemaphoreCreateMutex();

    /* Pre-allocate shared PSRAM buffers used by the image cache and flip
     * animation.  Doing this here (rather than in display_init) so the
     * macros and statics are already in scope. */
    s_jpeg_work_buf  = PSRAM_MALLOC(JPEG_WORK_BUF_SIZE);
    s_flip_frame_buf = PSRAM_MALLOC(FLIP_FRAME_BYTES);
    if (!s_jpeg_work_buf || !s_flip_frame_buf)
        ESP_LOGW(TAG, "Failed to pre-allocate decode buffers — performance degraded");

    /* Boot splash: show wait screen on all tubes while the rest of the system
     * initialises (WiFi, NTP, weather, etc.).  The first normal render cycle
     * (first = true) overwrites this as soon as real content is ready. */
    for (int _i = 0; _i < LCD_COUNT; _i++) {
        display_show_image(_i, "/images/system/wait.jpg");
    }

    /* Per-render state for change detection */
    struct tm     last_t        = {0};
    time_t        last_display_epoch = 0;   /* time_t of the last rendered clock second;
                                             * used to clamp per-tick advance so large NTP
                                             * jumps animate rather than teleport. */
    app_mode_t    last_mode     = (app_mode_t)-1;
    char          last_theme[32]      = {0};
    char          last_clock_face[32] = {0};   /* track clockface changes alongside theme */
    /* Custom-face settings — checked independently of theme so color / font /
     * background changes apply immediately without a mode or theme switch. */
    char          last_custom_bg[32]          = {0};
    uint8_t       last_custom_glyph_color[3]  = {0};
    uint8_t       last_custom_font_color[3]   = {0};
    bool          last_custom_shadow          = false;
    uint8_t       last_custom_shadow_color[3] = {0};
    uint8_t       last_custom_shadow_size       = 0;   /* 0 = sentinel, forces first-tick sync (valid range 1-4) */
    uint8_t       last_custom_glyph_shadow_size = 0;
    char          last_custom_font[64]        = {0};
    char          last_custom_info_font[64]   = {0};
    /* Night color set (issue #73) — tracked separately so custom_changed
     * fires immediately for these too, not just the day-set fields above. */
    uint8_t       last_custom_glyph_color_night[3]  = {0};
    uint8_t       last_custom_font_color_night[3]   = {0};
    bool          last_custom_shadow_night          = false;
    uint8_t       last_custom_shadow_color_night[3] = {0};
    uint8_t       last_custom_shadow_size_night       = 0;   /* 0 = sentinel, forces first-tick sync */
    uint8_t       last_custom_glyph_shadow_size_night = 0;
    bool          last_custom_night_colors          = false;
    char          last_time_type[8]   = {0};
    uint32_t      last_subs     = UINT32_MAX;
    uint32_t      last_insta    = UINT32_MAX;
    uint32_t      last_tiktok   = UINT32_MAX;
    uint32_t      last_mastodon = UINT32_MAX;
    float         last_temp_c   = -9999.0f;   /* weather change detection */
    float         last_hum      = -1.0f;
    bool          last_wx_valid = false;       /* detect when data first arrives */
    int           last_wx_min   = -1;          /* solar time change detection (minute) */
    float         last_indoor_temp_c = -9999.0f;   /* indoor (SHT30) change detection —
                                                      * Weather Mode panels 5/6 */
    float         last_indoor_hum    = -1.0f;
    bool          last_indoor_valid  = false;
    bool          last_leading_zero = false;    /* leading-zero change detection */
    bool          last_cx_dual  = false;       /* 24H_CX dual-panel toggle change detection */
    bool          last_bl_on    = true;        /* backlight on/off tracking */
    uint8_t       last_bl_brt   = 255;         /* sentinel: force-apply on first tick */
    uint8_t       last_lcd_brightness   = 0;   /* previous cfg->lcd_brightness/night_brightness,
                                                 * to tell a deliberate value edit (WebUI/HA) apart
                                                 * from an automatic night/day boundary crossing —
                                                 * see brt_setting_changed below */
    uint8_t       last_night_brightness = 0;
    /* Backlight brightness ramp state (boot power-on glow + Night Mode
     * boundary glide) — see the ramp block below. */
    uint8_t       brt_ramp_from   = 255;
    uint8_t       brt_ramp_cur    = 255;       /* last value actually written to the LEDC duty */
    int64_t       brt_ramp_start_us = 0;
    int32_t       brt_ramp_duration_ms = 0;
    bool          brt_ramp_active  = false;
    TickType_t    album_switch        = 0;
    TickType_t    rotation_tick       = 0;     /* tick when current mode started */
    TickType_t    theme_rotation_tick = 0;     /* tick when current theme started */
    bool          last_mode_rot_en    = false; /* mode-rotation enable edge tracker  */
    bool          last_theme_rot_en   = false; /* theme-rotation enable edge tracker */
    bool          last_rotation_paused = false; /* rotation-pause edge tracker (see s_rotation_paused) */
    int           weather_panel      = WEATHER_PANEL_TEMP;
    TickType_t    weather_panel_tick = 0;      /* tick of last panel switch */
    int           hilo_phase        = 0;       /* 0 = show HI, 1 = show LO (panel 4 only) */
    int           energy_page       = 0;       /* Energy mode: the page on show (0 flow, 1 now, 2 today, 3 home) */
    TickType_t    energy_page_tick  = 0;       /* tick of the last page switch */
    uint32_t      energy_last_seq   = UINT32_MAX;
    int           energy_last_min   = -1;
    bool          first              = true;
    bool          mic_test_blanked   = false;  /* tubes blanked for the mic test mode */
    int           last_hour             = -1;  /* for hourly burn-in shift update */
    int32_t       burnin_note_key       = -1;  /* schedule slot a skip/wait was last logged for */
    int64_t       burnin_sched_start_us = 0;   /* running scheduled session's start; 0 = none */
    uint8_t       burnin_painted_mask   = 0;   /* color-cycle: tubes/color/time last painted */
    uint16_t      burnin_painted_col    = 0;
    int64_t       burnin_painted_us     = 0;
    /* AP PIN exit guard: set true each AP-PIN tick so the FIRST normal-mode
     * tick after a client connects does a blank fill instead of a JPEG read.
     * Reason: WPA2 4-way handshake runs AES ops on Core 0 at a high interrupt
     * level; if Core 1 issues a SPI flash IPC at that moment Core 0 can't ACK
     * it in time and the IWDT fires.  One 500 ms blank tick is enough for the
     * handshake to complete before the first colon/ampm JPEG is loaded. */
    bool          ap_pin_transition     = false;
    uint8_t       last_burnin_snap      = 0;    /* (s_burnin_mask|s_snow_mask) on previous tick */
    bool          last_ntp_synced       = false; /* detect boot-NTP sync transition; reset clamp */
    bool          last_time_valid       = false; /* detect invalid→valid time transition (RTC or NTP) */

    /* Controlled-boot gate state — see the gate itself, below, for the full
     * explanation. boot_glow_done tracks whether the power-on glow has
     * fired yet, separately from `first`: it must fire once for whichever
     * comes first (boot splash, or real content on modes that never wait)
     * and never twice — see the backlight-ramp block. */
    bool          boot_ready           = false;
    bool          boot_glow_done       = false;
    bool          boot_data_timeout_logged = false;   /* one-shot guard for the warning below */
    /* Diagnostic only, debug-level — see the heartbeat log in the wait
     * branch below. */
    int64_t       boot_heartbeat_us    = 0;
    /* Diagnostic only, debug-level — stall detector: logs the gap between
     * consecutive wait-loop iterations when wider than expected, for
     * correlating against other tasks' own boot log timestamps. Unthrottled
     * (unlike the heartbeat above) since stalls are rare one-off events. */
    int64_t       boot_last_iter_us    = 0;

    TickType_t wake = xTaskGetTickCount();
    rotation_tick       = wake;
    theme_rotation_tick = wake;
    const int64_t boot_wait_start_us = esp_timer_get_time();   /* for BOOT_DATA_TIMEOUT_MS below */

    /* Config snapshot — static so it lives in BSS rather than on the task
     * stack.  nextube_config_t is ~1900 bytes; keeping it on the stack
     * consumed nearly a quarter of the 12 KB budget and pushed the total
     * frame depth (cfg_snap + JPEG decode call chain) over the limit,
     * producing a truncated panic with no backtrace.  The display task is
     * single-instance and single-threaded, so a static local is safe. */
    static nextube_config_t cfg_snap;
    if (s_burnin_sched_magic != BURNIN_SCHED_MAGIC) {   /* power-on: RTC memory is garbage */
        s_burnin_sched_magic = BURNIN_SCHED_MAGIC;
        s_burnin_sched_slot  = -1;
    }
    while (1) {
        /* OTA park request — honour it here, at the loop boundary, where no
         * SPI transaction is open and no buffers are mid-render.  The task
         * stays suspended until reboot (OTA always restarts). */
        if (s_park_req) {
            s_parked = true;
            vTaskSuspend(NULL);
        }

        config_lock();
        cfg_snap = *config_get();
        config_unlock();
        const nextube_config_t *cfg = &cfg_snap;
        /* Keep the DotMatrix on/off colors current for every app mode, not
         * just Clock — display_show_image()'s DotMatrix intercept runs from
         * many call sites (weather/timer/follower-count panels too) that
         * don't have direct access to cfg. Cheap unconditional copy. */
        s_dm_on_r  = cfg->dm_on_color[0];  s_dm_on_g  = cfg->dm_on_color[1];  s_dm_on_b  = cfg->dm_on_color[2];
        s_dm_off_r = cfg->dm_off_color[0]; s_dm_off_g = cfg->dm_off_color[1]; s_dm_off_b = cfg->dm_off_color[2];
        /* Same reasoning as the DotMatrix refresh above, for "Segments". */
        s_seg_on_r  = cfg->seg_on_color[0];  s_seg_on_g  = cfg->seg_on_color[1];  s_seg_on_b  = cfg->seg_on_color[2];
        s_seg_off_r = cfg->seg_off_color[0]; s_seg_off_g = cfg->seg_off_color[1]; s_seg_off_b = cfg->seg_off_color[2];
        app_mode_t mode = cfg->current_mode;

        /* ── Controlled-boot gate ─────────────────────────────────────────
         * Holds off the first real content render until the active mode's
         * data is actually available, showing draw_boot_splash() meanwhile
         * instead of dashes/wrong placeholder content. ntp_has_valid_time()
         * is satisfied by the RTC seed alone, so Clock/Date/Album/Spectrum
         * resolve near-instantly; only Weather mode, a WeatherLive/
         * Custom-face sky, or a configured social mode with data still in
         * flight actually wait.
         *
         * That wait is capped at BOOT_DATA_TIMEOUT_MS (below) rather than
         * open-ended: a device with valid-but-currently-unreachable WiFi
         * credentials (router down, wrong password, out of range) never
         * triggers the AP-PIN bail-out below, since that only fires for a
         * device with no credentials at all — without this timeout, such a
         * device would animate the splash forever with no way to tell it
         * isn't stuck. NTP time itself has no timeout — a real RTC/NTP
         * failure is rarer and out of scope here.
         *
         * One mandatory bail-out: AP-PIN setup (wifi_manager_ap_pin_visible(),
         * rendered further down this loop). A freshly-reset device can't get
         * WiFi without that screen, so this gate must never block it.
         *
         * Runs once per boot: `continue` re-enters the loop above the OTA
         * park check, so parking for a flash write still works during the
         * wait. */
        if (!boot_ready) {
            bool needs_weather = (mode == APP_MODE_WEATHER) || cx_is_wl_sky(cfg);
            bool weather_ok    = !needs_weather || weather_get()->valid;
            /* Spectrum runs the mic analysis and redraws at 50 Hz, which would fight Wi-Fi / NTP start-up for the CPU
             * and lag until boot finishes, so it waits for the network like the weather modes wait for data. */
            bool net_ok        = (mode != APP_MODE_SPECTRUM) || (wifi_manager_is_connected() && ntp_time_synced());
            mic_hold_capture(mode == APP_MODE_SPECTRUM);

            bool social_ok = true;
            switch (mode) {
                case APP_MODE_YOUTUBE:
                    social_ok = (cfg->youtube_id[0] == '\0') || subscribers_get()->valid;
                    break;
                case APP_MODE_INSTAGRAM:
                    social_ok = (cfg->instagram_user[0] == '\0') || instagram_get()->valid;
                    break;
                case APP_MODE_TIKTOK:
                    social_ok = (cfg->tiktok_user[0] == '\0') || tiktok_get()->valid;
                    break;
                case APP_MODE_MASTODON:
                    social_ok = (cfg->mastodon_user[0] == '\0' ||
                                 cfg->mastodon_instance[0] == '\0') || mastodon_get()->valid;
                    break;
                default: break;
            }

            if ((!weather_ok || !social_ok || !net_ok) &&
                esp_timer_get_time() - boot_wait_start_us >= (int64_t)BOOT_DATA_TIMEOUT_MS * 1000) {
                if (!boot_data_timeout_logged) {
                    boot_data_timeout_logged = true;
                    ESP_LOGW(TAG, "boot-wait: %d s elapsed with weather_ok=%d social_ok=%d net_ok=%d — "
                                  "giving up and rendering with whatever data is available",
                             BOOT_DATA_TIMEOUT_MS / 1000, (int)weather_ok, (int)social_ok, (int)net_ok);
                }
                weather_ok = true;
                social_ok  = true;
                net_ok     = true;
            }

            bool time_ok      = ntp_has_valid_time();
            bool setup_active = wifi_manager_ap_pin_visible();

            if (setup_active || (time_ok && weather_ok && social_ok && net_ok)) {
                boot_ready             = true;   /* fall through — this tick renders real content */
                mic_hold_capture(false);
                s_boot_wait_active     = false;
                s_boot_settle_until_us = esp_timer_get_time() + (int64_t)BOOT_SETTLE_MS * 1000;
            } else {
                /* Diagnostic only, debug-level — confirms this loop is still
                 * iterating when a boot-wait runs long; at most once a
                 * second. Kept at debug rather than removed since the
                 * MQTT-discovery stall it was added to chase (see CHANGELOG)
                 * is understood but not eliminated. */
                int64_t hb_now_us = esp_timer_get_time();
                if (hb_now_us - boot_heartbeat_us >= 1000000) {
                    boot_heartbeat_us = hb_now_us;
                    ESP_LOGD(TAG, "boot-wait heartbeat: mode=%d time_ok=%d weather_ok=%d social_ok=%d",
                             (int)mode, (int)time_ok, (int)weather_ok, (int)social_ok);
                }
                /* Diagnostic only, debug-level — stall detector, see its
                 * declaration comment up top. Unthrottled: fires immediately
                 * any time this loop takes noticeably longer than its own
                 * ~66 ms vTaskDelay to come back around. */
                if (boot_last_iter_us != 0) {
                    int64_t gap_ms = (hb_now_us - boot_last_iter_us) / 1000;
                    if (gap_ms > 150)
                        ESP_LOGD(TAG, "boot-wait stall: %lld ms since previous iteration (expected ~66 ms)",
                                 (long long)gap_ms);
                }
                boot_last_iter_us = hb_now_us;
                if (cfg->backlight_on && !boot_glow_done) {
                    /* Mirrors the target-brightness logic in the ramp block
                     * further down (night-mode override) — duplicated
                     * rather than restructured, since the boot splash needs
                     * a brightness before that block runs. */
                    uint8_t splash_brt = cfg->lcd_brightness;
                    if (cfg->auto_brightness &&
                        ntp_is_night_window(cfg->night_start_hour, cfg->night_end_hour))
                        splash_brt = cfg->night_brightness;
                    display_set_brightness(splash_brt);
                    boot_glow_done = true;
                } else if (!cfg->backlight_on && boot_glow_done) {
                    display_set_brightness(0);
                    boot_glow_done = false;
                }
                leds_display_power_applied(cfg->backlight_on, cfg->led_follow_display);
                draw_boot_splash();
                vTaskDelay(pdMS_TO_TICKS(66));   /* ~15 fps — smoother than the
                                                   * main loop's normal 5 Hz;
                                                   * nothing else needs the SPI
                                                   * bus during this window */
                continue;
            }
        }

        /* Mic test mode (diagnostics): idle with the tubes blank so the CPU and SPI
         * bus stay free and the web server stays responsive while the mic is measured.
         * Normal rendering resumes with a full repaint when it ends. */
        if (mic_test_capture_active()) {
            if (!mic_test_blanked) {
                mic_test_blanked = true;
                for (int _t = 0; _t < LCD_COUNT; _t++) display_fill(_t, 0x0000);
                display_set_brightness(0);
            }
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        if (mic_test_blanked) {
            mic_test_blanked = false;
            s_full_repaint_request = true;
            last_bl_on = !cfg->backlight_on;   /* the backlight block below re-applies it at once */
        }

        /* A theme pack can be removed (Theme Manager) or missing after a full flash (e.g. the retired NixieOY): switch to the
         * default Nixie theme if it is there, else to WeatherLive, which needs no files, instead of rendering from a missing folder. */
        if ((first || strcmp(cfg->theme, last_theme) != 0) && strcmp(cfg->clock_face, "custom") != 0 &&
            strncmp(cfg->theme, "WeatherLive", 11) != 0 && strcmp(cfg->theme, "DotMatrix") != 0 &&
            strcmp(cfg->theme, "Segments") != 0) {
            char tp[96];
            struct stat tst;
            snprintf(tp, sizeof(tp), "/spiffs/images/themes/%.31s", cfg->theme);   /* theme[32]; the precision lets GCC prove it fits */
            if (stat(tp, &tst) != 0) {
                const bool have_nixie = strcmp(cfg->theme, "Nixie") != 0 && stat("/spiffs/images/themes/Nixie", &tst) == 0;
                ESP_LOGW(TAG, "theme '%s' is not installed - using %s", cfg->theme, have_nixie ? "Nixie" : "WeatherLive");
                config_set_theme(have_nixie ? "Nixie" : "WeatherLive");
            }
        }

        bool mode_changed  = (mode != last_mode);
        bool theme_changed = (strcmp(cfg->theme,      last_theme)      != 0) ||
                             (strcmp(cfg->clock_face, last_clock_face) != 0);
        /* Custom face settings that don't touch theme or clock_face but still
         * need an immediate repaint (color, shadow, font, background swap). */
        bool custom_changed = (strcmp(cfg->custom_bg,          last_custom_bg)          != 0) ||
                              (memcmp(cfg->custom_glyph_color,  last_custom_glyph_color,  3) != 0) ||
                              (memcmp(cfg->custom_font_color,   last_custom_font_color,   3) != 0) ||
                              (cfg->custom_shadow              != last_custom_shadow)           ||
                              (memcmp(cfg->custom_shadow_color, last_custom_shadow_color, 3) != 0) ||
                              (cfg->custom_shadow_size          != last_custom_shadow_size)       ||
                              (cfg->custom_glyph_shadow_size    != last_custom_glyph_shadow_size) ||
                              (strcmp(cfg->custom_font,         last_custom_font)         != 0)    ||
                              (strcmp(cfg->custom_info_font,    last_custom_info_font)    != 0)    ||
                              (memcmp(cfg->custom_glyph_color_night,  last_custom_glyph_color_night,  3) != 0) ||
                              (memcmp(cfg->custom_font_color_night,   last_custom_font_color_night,   3) != 0) ||
                              (cfg->custom_shadow_night         != last_custom_shadow_night)     ||
                              (memcmp(cfg->custom_shadow_color_night, last_custom_shadow_color_night, 3) != 0) ||
                              (cfg->custom_shadow_size_night       != last_custom_shadow_size_night)       ||
                              (cfg->custom_glyph_shadow_size_night != last_custom_glyph_shadow_size_night) ||
                              (cfg->custom_night_colors         != last_custom_night_colors);

        /* ── Forced full repaint ─────────────────────────────────────────────
         * display_invalidate() (called automatically by display_apply_tube_offsets
         * and available to other callers) sets s_full_repaint_request to signal
         * that all tubes must be redrawn at their current settings this tick.
         *
         * Without this, a tube whose content hasn't changed (e.g. the hours digit
         * in 24H_NS / 24H_CX mode) won't pick up a new col/row offset until its
         * digit finally ticks over — leaving right-edge static visible for up to
         * an hour.  Handled inside the display task so there is no SPI bus
         * contention with the calling task (web server).
         *
         * Setting mode_changed = true propagates into every downstream render
         * condition (first || mode_changed || ...) and fires the state-reset block
         * below, which resets album / weather-panel / timer as on a normal mode
         * switch.  The explicit sentinel resets cover render paths that don't check
         * mode_changed (e.g. YouTube subscriber count, weather data values). */
        cap_timeout_tick();
        if (s_full_repaint_request) {
            s_full_repaint_request = false;
            s_cap_skip_fill = true;                     /* the blanking pass is not a frame worth capturing */
            for (int _t = 0; _t < LCD_COUNT; _t++) display_fill(_t, 0x0000);
            s_cap_skip_fill = false;
            mode_changed  = true;
            last_t        = (struct tm){0};
            last_subs     = UINT32_MAX;
            last_insta    = UINT32_MAX;
            last_tiktok   = UINT32_MAX;
            last_mastodon = UINT32_MAX;
            last_temp_c   = -9999.0f;
            last_hum      = -1.0f;
            last_wx_valid = false;
            last_wx_min   = -1;
            last_indoor_temp_c = -9999.0f;
            last_indoor_hum    = -1.0f;
            last_indoor_valid  = false;
        }
        /* Config saved via WebUI: force mode_changed so every render path
         * (including WeatherLive / Custom face) picks up new custom_* values
         * on this tick, bypassing any stale change-detection cursor.  No tube
         * blank fill — the renders themselves overwrite the full tube content. */
        if (s_settings_saved) {
            s_settings_saved = false;
            mode_changed  = true;
            ESP_LOGD(TAG, "settings save consumed: forcing mode_changed this tick");
        }
        /* Theme art replaced on disk (hotpatch, update, file-browser upload/delete):
         * the decoded copies are stale until the theme changes — drop them and
         * repaint, once the writes have settled. */
        {
            uint32_t stale = s_theme_stale_ms;
            if (stale && (uint32_t)((uint32_t)(esp_timer_get_time() / 1000) - stale) >= THEME_STALE_QUIET_MS) {
                if (s_theme_stale_ms == stale) s_theme_stale_ms = 0;
                img_cache_flush();
                theme_derived_caches_reset();
                s_theme_error[0] = '\0';
                mode_changed = true;
            }
        }

        /* ── Mode rotation ───────────────────────────────────────────
         * Only fires when rotation_enabled is true and not paused (see
         * s_rotation_paused / display_set_rotation_paused()).  Any mode
         * change (UI, button, or previous rotation step) resets the timer
         * so the new mode gets its full weighted dwell before advancing.
         *
         * Effective dwell = rotation_interval_s × rotation_weights[mode].
         * A weight of 1 (default) gives the base interval; a weight of 10
         * keeps the current mode on-screen 10× longer than a weight-1 mode. */
        /* Reset the baseline when mode rotation is first enabled, so the first
         * switch waits a full interval instead of firing immediately off a
         * stale (boot-time) tick. */
        if (cfg->rotation_enabled && !last_mode_rot_en)
            rotation_tick = xTaskGetTickCount();
        last_mode_rot_en = cfg->rotation_enabled;

        /* Reset the baseline on resume (paused → not-paused) too, so the
         * current mode always gets a fresh full dwell instead of possibly
         * advancing immediately off elapsed time that accrued while paused. */
        bool rotation_paused = display_rotation_is_paused();
        if (!rotation_paused && last_rotation_paused)
            rotation_tick = xTaskGetTickCount();
        last_rotation_paused = rotation_paused;

        if (mode_changed) {
            rotation_tick = xTaskGetTickCount();
        } else if (cfg->rotation_enabled && !rotation_paused && !first) {
            uint16_t interval = cfg->rotation_interval_s ? cfg->rotation_interval_s : 60;
            uint8_t  weight   = cfg->rotation_weights[cfg->current_mode];
            if (weight < 1) weight = 1;
            uint64_t dwell_ms = (uint64_t)interval * weight * 1000u;
            uint32_t elapsed_ms = (uint32_t)pdTICKS_TO_MS(
                                      xTaskGetTickCount() - rotation_tick);
            if ((uint64_t)elapsed_ms >= dwell_ms) {
                config_advance_mode();   /* updates cfg->current_mode + saves */
                rotation_tick = xTaskGetTickCount();
            }
        }

        /* ── Theme rotation ─────────────────────────────────────────────
         * Fires independently of mode rotation.  Any theme change (web UI
         * save or a previous rotation step) resets the timer so each theme
         * gets its full interval.  advance_theme() is RAM-only; the cache
         * flush fires on the next tick when theme_changed becomes true.  */
        /* Reset the baseline when theme rotation is first enabled, so the first
         * theme switch waits a full interval instead of firing immediately off
         * a stale (boot-time) tick. */
        if (cfg->theme_rotation_enabled && !last_theme_rot_en)
            theme_rotation_tick = xTaskGetTickCount();
        last_theme_rot_en = cfg->theme_rotation_enabled;

        if (theme_changed) {
            theme_rotation_tick = xTaskGetTickCount();
        } else if (cfg->theme_rotation_enabled && !first) {
            uint16_t t_int = cfg->theme_rotation_interval_s
                             ? cfg->theme_rotation_interval_s : 300;
            uint32_t t_ms  = (uint32_t)pdTICKS_TO_MS(
                                 xTaskGetTickCount() - theme_rotation_tick);
            if (t_ms >= (uint32_t)t_int * 1000u) {
                /* Diagnostic: prints the interval actually used at runtime so a
                 * mismatch with the configured value is visible in the log. */
                ESP_LOGI(TAG, "Theme rotation fired: interval=%u s, elapsed=%u ms",
                         (unsigned)t_int, (unsigned)t_ms);
                advance_theme(cfg->theme,
                              cfg->theme_rotation_count,
                              (const char (*)[THEME_NAME_MAX_ROT])cfg->theme_rotation_themes);
                theme_rotation_tick = xTaskGetTickCount();
            }
        }

        if (theme_changed) {
            img_cache_flush();       /* evict stale paths from the old theme */
            s_theme_error[0] = '\0'; /* clear any decode error from the previous theme */
        }

        if (mode_changed || theme_changed || first) {
            /* Reset album and weather panel state on mode/theme switch */
            s_album_loaded = false; s_album_index = 0; album_switch = 0;
            weather_panel  = WEATHER_PANEL_TEMP; weather_panel_tick = 0; hilo_phase = 0;
            last_display_epoch = 0;   /* clear clock smoothing state so first fresh render
                                       * uses the true system time without clamping */
        }
        /* Apply backlight on/off whenever the config changes.
         * Default to primary lcd_brightness, overridden by Night Mode if enabled. */
        uint8_t target_brt = cfg->lcd_brightness;

        if (cfg->auto_brightness &&
            ntp_is_night_window(cfg->night_start_hour, cfg->night_end_hour))
            target_brt = cfg->night_brightness;

        /* A deliberate edit to the brightness VALUE itself (WebUI slider,
         * HA number) must snap immediately — only the automatic night/day
         * boundary crossing (same lcd_brightness/night_brightness values,
         * just a different one now in effect) should glide. Without this,
         * target_brt != last_bl_brt below can't tell the two apart, and a
         * manual change takes the full 45 s glide meant for the boundary. */
        bool brt_setting_changed = !first &&
            (cfg->lcd_brightness != last_lcd_brightness ||
             cfg->night_brightness != last_night_brightness);
        last_lcd_brightness   = cfg->lcd_brightness;
        last_night_brightness = cfg->night_brightness;

        /* Backlight brightness ramp — two distinct triggers share the same
         * glide mechanism (brt_ramp_*), just with different durations:
         *   - Boot (first tick): a brief power-on glow from off up to the
         *     configured brightness. The clock face is already fully
         *     rendered underneath by this point (nothing else about this
         *     tick is skipped), so this reads as the panel physically
         *     waking up rather than snapping straight to full brightness.
         *     Skipped if the boot splash already turned the backlight on
         *     (boot_glow_done) — ramping a second time right as real content
         *     replaces it would reintroduce the exact glitch this mechanism
         *     exists to remove.
         *   - Night Mode boundary: night_start_hour/night_end_hour used to
         *     snap the PWM duty instantly — a visible jolt right next to
         *     the (separate) WeatherLive color crossfade, which already
         *     blends smoothly through real twilight. Glides instead.
         * The user's own on/off toggle stays instant either way — there's
         * no "duration" to glide over for an explicit action. */
        if (first) {
            if (!boot_glow_done) {
                brt_ramp_from         = 0;
                brt_ramp_start_us     = esp_timer_get_time();
                brt_ramp_duration_ms  = BOOT_BRT_RAMP_MS;
                brt_ramp_active       = cfg->backlight_on;
                display_set_brightness(0);
                boot_glow_done        = true;
            } else {
                brt_ramp_cur    = target_brt;
                brt_ramp_active = false;
            }
            last_bl_on            = cfg->backlight_on;
            last_bl_brt           = target_brt;
        } else if (cfg->backlight_on != last_bl_on) {
            display_set_brightness(cfg->backlight_on ? target_brt : 0);
            last_bl_on      = cfg->backlight_on;
            last_bl_brt     = target_brt;
            brt_ramp_cur    = target_brt;
            brt_ramp_active = false;
        } else if (cfg->backlight_on && target_brt != last_bl_brt && brt_setting_changed) {
            display_set_brightness(target_brt);
            last_bl_brt     = target_brt;
            brt_ramp_cur    = target_brt;
            brt_ramp_active = false;
        } else if (target_brt != last_bl_brt) {
            brt_ramp_from        = brt_ramp_cur;
            brt_ramp_start_us    = esp_timer_get_time();
            brt_ramp_duration_ms = NIGHT_BRT_RAMP_MS;
            brt_ramp_active      = true;
            last_bl_brt          = target_brt;
        }
        if (brt_ramp_active && cfg->backlight_on) {
            int64_t elapsed_ms = (esp_timer_get_time() - brt_ramp_start_us) / 1000;
            if (elapsed_ms >= brt_ramp_duration_ms) {
                brt_ramp_cur    = last_bl_brt;
                brt_ramp_active = false;
            } else {
                float frac = (float)elapsed_ms / (float)brt_ramp_duration_ms;
                int   from = brt_ramp_from, to = last_bl_brt;
                int   cur  = from + (int)((to - from) * frac);
                brt_ramp_cur = (uint8_t)(cur < 0 ? 0 : (cur > 100 ? 100 : cur));
            }
            display_set_brightness(brt_ramp_cur);
        }

        leds_display_power_applied(cfg->backlight_on, cfg->led_follow_display);

        /* ── Anti burn-in: hourly pixel shift + scheduled trigger ──────────
         * Read current hour (NTP local time) and update s_burnin_shift_x
         * whenever it changes.  Formula: hour%5 - 2 → {-2,-1,0,+1,+2}.
         * Self-correcting from NTP; no step counter needed.
         * Also checks at midnight whether the scheduled burn-in interval
         * (daily = every day, weekly = Sunday, monthly = 1st of month) has
         * been met, and fires display_set_burnin_mask() automatically if so.
         * Skipped on the very first tick (first==true). */
        if (!first) {
            struct tm burn_tm; ntp_get_local(&burn_tm);

            /* Hourly pixel-shift update.
             * Guard on ntp_has_valid_time(): without this, epoch time (hour=0)
             * would set s_burnin_shift_x = 0%5-2 = -2 on the very first tick
             * before NTP or RTC provides the real hour, causing every tube to
             * appear shifted -2 px on most boot-ups until the real hour arrives. */
            if (ntp_has_valid_time() && burn_tm.tm_hour != last_hour) {
                last_hour        = burn_tm.tm_hour;
                s_burnin_shift_x = (int8_t)(last_hour % 5 - 2);
                ESP_LOGI(TAG, "burn-in shift: hour=%d  x=%+d px",
                         last_hour, (int)s_burnin_shift_x);
            }

            /* ── Scheduled burn-in ────────────────────────────────────────
             * Evaluated on each tick of the configured hour until a run
             * starts in it. Only a run that actually STARTS stamps its slot
             * (day + hour, s_burnin_sched_slot) — so a run ending, or being
             * cancelled, within the hour doesn't start another, while moving
             * the schedule to a different hour re-arms it the same day (e.g.
             * to test it). Stamping every check instead meant that once the
             * configured hour had passed on a non-matching day (Weekly, not a
             * Sunday), moving the hour or switching to Daily later that day
             * couldn't run until tomorrow. Cost: one int compare outside the
             * hour, two strcmps inside it.
             * A session already running (manual or scheduled, either mode)
             * isn't interrupted — the run waits for it to end, within the
             * hour. Same ntp_has_valid_time() guard as the pixel shift:
             * before a real time source, local time is epoch + uptime and
             * could match the hour spuriously. Skip/wait notes are logged
             * once per slot, not every tick. */
            if (ntp_has_valid_time() && cfg->burnin_auto_enabled &&
                    burn_tm.tm_hour == (int)cfg->burnin_auto_hour) {
                const int32_t slot = ((int32_t)(burn_tm.tm_year + 1900) * 1000 + burn_tm.tm_yday) * 24
                                   + burn_tm.tm_hour;
                if (slot != s_burnin_sched_slot) {
                    const bool  snow = strcmp(cfg->burnin_auto_mode, "snow") == 0;
                    const char *skip = NULL;
                    if (strcmp(cfg->burnin_auto_interval, "monthly") == 0) {
                        if (burn_tm.tm_mday != 1) skip = "monthly: runs on the 1st";
                    } else if (strcmp(cfg->burnin_auto_interval, "daily") != 0) {
                        if (burn_tm.tm_wday != 0) skip = "weekly: runs on Sunday";
                    }
                    if (!skip && !(cfg->burnin_auto_mask & 0x3F)) skip = "no tubes selected";

                    bool started = false;
                    /* Both branches check-and-set under one mutex hold (display_start_
                     * {burnin,snow}_if_idle()) rather than trusting this unlocked
                     * !skip && !s_burnin_mask && !s_snow_mask read — otherwise a
                     * session a web/HA request just started in the gap between that
                     * read and the write below could get silently overwritten. */
                    if (!skip) {
                        started = snow
                                ? display_start_snow_if_idle(cfg->burnin_auto_mask, cfg->burnin_auto_duration_s)
                                : display_start_burnin_if_idle(cfg->burnin_auto_mask, cfg->burnin_auto_duration_s);
                    }
                    if (started) {
                        s_burnin_sched_slot   = slot;
                        burnin_sched_start_us = esp_timer_get_time();
                        ESP_LOGI(TAG, "Scheduled burn-in started (%s, %s): mask=0x%02X  duration=%lus",
                                 cfg->burnin_auto_interval, cfg->burnin_auto_mode,
                                 (unsigned)(cfg->burnin_auto_mask & 0x3F),
                                 (unsigned long)cfg->burnin_auto_duration_s);
                    } else if (burnin_note_key != slot) {
                        burnin_note_key = slot;
                        if (skip)
                            ESP_LOGI(TAG, "Scheduled burn-in skipped today (%s)", skip);
                        else
                            ESP_LOGI(TAG, "Scheduled burn-in waiting: another session is running "
                                          "(starts if it ends before %02d:59)", burn_tm.tm_hour);
                    }
                }
            }
        }

        /* ── S1 — AP PIN takeover ─────────────────────────────────────
         * Whenever the setup AP is broadcasting AND no client is associated,
         * the tubes show the WPA2 PIN instead of the user's selected mode.
         * As soon as a client connects the PIN auto-hides and normal-mode
         * rendering resumes on the next tick. */
        if (wifi_manager_ap_pin_visible()) {
            /* Must stay unconditional every tick — the boot brightness ramp
             * above unconditionally zeroes brightness whenever `first` is
             * true, and `first` is re-set true at the bottom of this same
             * block on every AP-PIN tick, so nothing else corrects it back
             * to visible if this call is skipped. */
            display_set_brightness(100);
            render_ap_pin(cfg);
            /* Keep last_theme in sync with the current theme so that
             * theme_changed evaluates to FALSE on subsequent AP-PIN ticks.
             * Without this, the `strcmp(cfg->theme, last_theme)` at the top
             * of the loop is always non-zero (last_theme never gets written
             * because the continue below skips line 2167), causing
             * img_cache_flush() to fire every 200 ms — evicting the freshly
             * decoded digit JPEGs and forcing a full LittleFS re-read each
             * tick.  Keeping last_theme current stops the spurious flush and
             * lets the cache warm across PIN render cycles. */
            strncpy(last_theme,      cfg->theme,      sizeof(last_theme)      - 1);
            last_theme[sizeof(last_theme) - 1]           = '\0';
            strncpy(last_clock_face, cfg->clock_face, sizeof(last_clock_face) - 1);
            last_clock_face[sizeof(last_clock_face) - 1] = '\0';
            strncpy(last_custom_bg,  cfg->custom_bg,  sizeof(last_custom_bg)  - 1);
            last_custom_bg[sizeof(last_custom_bg) - 1]  = '\0';
            memcpy(last_custom_glyph_color,  cfg->custom_glyph_color,  3);
            memcpy(last_custom_font_color,   cfg->custom_font_color,   3);
            last_custom_shadow = cfg->custom_shadow;
            memcpy(last_custom_shadow_color, cfg->custom_shadow_color, 3);
            last_custom_shadow_size = cfg->custom_shadow_size;
            last_custom_glyph_shadow_size = cfg->custom_glyph_shadow_size;
            strncpy(last_custom_font, cfg->custom_font, sizeof(last_custom_font) - 1);
            last_custom_font[sizeof(last_custom_font) - 1] = '\0';
            strncpy(last_custom_info_font, cfg->custom_info_font, sizeof(last_custom_info_font) - 1);
            last_custom_info_font[sizeof(last_custom_info_font) - 1] = '\0';
            /* Force the remaining change-detection state to "no last frame"
             * so when the AP closes (or a client connects) the next
             * normal-mode tick re-renders from scratch — otherwise the
             * equality checks below would skip the redraw and leave PIN
             * digits on screen. */
            last_mode     = (app_mode_t)-1;
            last_t        = (struct tm){0};
            last_subs     = UINT32_MAX;
            last_insta    = UINT32_MAX;
            last_tiktok   = UINT32_MAX;
            last_mastodon = UINT32_MAX;
            last_temp_c   = -9999.0f;
            last_hum      = -1.0f;
            last_wx_valid = false;
            last_wx_min   = -1;
            last_indoor_temp_c = -9999.0f;
            last_indoor_hum    = -1.0f;
            last_indoor_valid  = false;
            first         = true;
            ap_pin_transition = true;   /* arm the exit guard for the next tick */
            vTaskDelayUntil(&wake, pdMS_TO_TICKS(200));
            continue;
        }

        /* ── AP PIN exit guard ──────────────────────────────────────────
         * First normal-mode tick after a client connects: fill tubes black
         * and wait 500 ms before touching SPI flash.  During WPA2 4-way
         * handshake the WiFi driver runs AES ops on Core 0 at a high
         * interrupt level; a SPI flash IPC sent at that moment won't get
         * an ACK and Core 1 waits with interrupts disabled until the IWDT
         * fires.  display_fill() is pure SPI-to-LCD (no flash read), so
         * it completes instantly without involving Core 0's IPC path.
         *
         * Also resets the active mode to Clock (RAM-only, no flash write)
         * so the first rendered frame after connection is always the clock
         * face — confirming NTP time is working and giving the user a clean
         * entry point regardless of what mode was active before setup. */
        if (ap_pin_transition) {
            ap_pin_transition = false;
            s_pin_last_scroll = -1;   /* marquee repaints from scratch on re-entry */
            for (int _t = 0; _t < LCD_COUNT; _t++) display_fill(_t, 0x0000);
            config_set_mode(APP_MODE_CLOCK);
            ESP_LOGI(TAG, "AP PIN exit — mode reset to Clock");
            vTaskDelayUntil(&wake, pdMS_TO_TICKS(500));
            continue;
        }

        /* ── Burn-in / snow: timer expiry pre-check ─────────────────────────
         * Expire masks BEFORE the mode render so the same tick's render_*
         * calls see mask=0 and write JPEGs immediately.  Without this the
         * render skips JPEG writes (mask still set), the expiry fires after,
         * and the last solid color sits on screen until the next render tick
         * — up to 2 s for clock modes; indefinitely for YouTube
         * (which only re-render on data changes, not on every tick).
         *
         * burnin_force_render: true on any tick where the combined mask just
         * transitioned non-zero → zero (either timed expiry above, or a Stop
         * command sent from the web UI between ticks).  Added to each mode's
         * render condition so restoration is immediate even when normal change
         * detection would otherwise skip the draw. */
        bool burnin_expired = false;
        {
            int64_t _exp_now = esp_timer_get_time();
            /* Hold mutex for both pairs of field clears so display_set_burnin_mask()
             * called concurrently from the web-server task cannot observe a torn state
             * (mask cleared, end time still non-zero). */
            xSemaphoreTake(s_timer_mutex, portMAX_DELAY);
            if (s_burnin_mask && s_burnin_end_us != 0 &&
                    _exp_now >= s_burnin_end_us) {
                s_burnin_mask   = 0;
                s_testpat_id    = 0;
                s_burnin_end_us = 0;
                burnin_expired  = true;
                ESP_LOGI(TAG, "burn-in timer expired — restoring normal display");
            }
            if (s_snow_mask && s_snow_end_us != 0 &&
                    _exp_now >= s_snow_end_us) {
                s_snow_mask   = 0;
                s_snow_end_us = 0;
                burnin_expired = true;
                ESP_LOGI(TAG, "snow timer expired — restoring normal display");
            }
            xSemaphoreGive(s_timer_mutex);
        }
        uint8_t cur_burnin_snap     = (uint8_t)(s_burnin_mask | s_snow_mask);
        bool    burnin_force_render = (last_burnin_snap != 0) && (cur_burnin_snap == 0);
        last_burnin_snap = cur_burnin_snap;
        if (burnin_force_render && burnin_sched_start_us) {
            ESP_LOGI(TAG, "Scheduled burn-in finished (%s) after %lus",
                     burnin_expired ? "completed" : "stopped early",
                     (unsigned long)((esp_timer_get_time() - burnin_sched_start_us) / 1000000LL));
            burnin_sched_start_us = 0;
        }
        /* Set true inside APP_MODE_WEATHER when the sun animation panel is
         * active; used below to drive FAST tick and per-frame anim updates. */
        bool    sun_anim            = false;

        /* ── MQTT ticker overlay ────────────────────────────────────────────
         * When a message is published to nextube/<host>/ticker/set the text
         * scrolls across all 6 tubes at 4 px/200 ms (≈ 20 px/s).  While the
         * ticker is running we skip mode rendering, burn-in, and rotation so
         * the ticker has exclusive control of the display for its duration.
         * The delay is issued here so the loop runs at the normal 5 Hz rate.
         * Backlight and brightness (applied above) continue to take effect.  */
        {
            char ticker_buf[TICKER_MAX_LEN + 1];
            if (ha_mqtt_ticker_active(ticker_buf, sizeof(ticker_buf))) {
                /* New message or text changed — (re-)initialise scroll */
                if (!s_ticker_state.running ||
                    strcmp(ticker_buf, s_ticker_state.text) != 0) {
                    strncpy(s_ticker_state.text, ticker_buf, TICKER_MAX_LEN);
                    s_ticker_state.text[TICKER_MAX_LEN] = '\0';
                    u8g2_SetFont(&s_u8g2, u8g2_font_logisoso28_tf);
                    /* On-screen width = native glyph width × TICKER_SCALE,
                     * since render_ticker blits the buffer at 2× scale. */
                    s_ticker_state.text_px_w = TICKER_SCALE *
                        (int)u8g2_GetUTF8Width(&s_u8g2, s_ticker_state.text);
                    /* Start with text fully off the right edge of the display */
                    s_ticker_state.x_start  = LCD_COUNT * LCD_WIDTH;
                    s_ticker_state.running  = true;
                    /* Blank every tube to solid black once, before the first
                     * scroll frame.  render_ticker() only repaints the 128-row
                     * text band (rows 16–143); without this one-time fill the
                     * 16-row top/bottom margins would keep whatever the previous
                     * mode drew.  The ticker has exclusive control of the display
                     * while running, so the black margins persist for the whole
                     * scroll — no need to refill every tick. */
                    for (int _t = 0; _t < LCD_COUNT; _t++)
                        display_fill(_t, 0x0000);
                    ESP_LOGI(TAG, "Ticker starting: \"%s\" (%d px)",
                             s_ticker_state.text, s_ticker_state.text_px_w);
                }
                render_ticker(cfg);
                /* Hold change-detection state "stale" while the ticker owns the
                 * display, so the first normal-mode tick after it ends repaints
                 * from scratch (the ticker blanked every tube).  Crucially,
                 * reset last_display_epoch so the clock does NOT fast-forward
                 * 1 s/tick (5×) through the ticker's whole duration on resume —
                 * that catch-up is what made the colon blink rapidly.  Same
                 * approach as the AP-PIN exit handling below. */
                last_mode          = (app_mode_t)-1;
                last_t             = (struct tm){0};
                last_display_epoch = 0;
                first              = true;
                strncpy(last_theme,      cfg->theme,      sizeof(last_theme)      - 1);
                last_theme[sizeof(last_theme) - 1]           = '\0';
                strncpy(last_clock_face, cfg->clock_face, sizeof(last_clock_face) - 1);
                last_clock_face[sizeof(last_clock_face) - 1] = '\0';
                strncpy(last_custom_bg,  cfg->custom_bg,  sizeof(last_custom_bg)  - 1);
                last_custom_bg[sizeof(last_custom_bg) - 1]  = '\0';
                memcpy(last_custom_glyph_color,  cfg->custom_glyph_color,  3);
                memcpy(last_custom_font_color,   cfg->custom_font_color,   3);
                last_custom_shadow = cfg->custom_shadow;
                memcpy(last_custom_shadow_color, cfg->custom_shadow_color, 3);
                last_custom_shadow_size = cfg->custom_shadow_size;
                last_custom_glyph_shadow_size = cfg->custom_glyph_shadow_size;
                strncpy(last_custom_font, cfg->custom_font, sizeof(last_custom_font) - 1);
                last_custom_font[sizeof(last_custom_font) - 1] = '\0';
                strncpy(last_custom_info_font, cfg->custom_info_font, sizeof(last_custom_info_font) - 1);
                last_custom_info_font[sizeof(last_custom_info_font) - 1] = '\0';
                vTaskDelayUntil(&wake, pdMS_TO_TICKS(DISPLAY_TICK_MS_SLOW));
                continue;   /* skip mode switch, burn-in, rotation this tick */
            } else {
                /* Ticker not active — ensure running flag is clear */
                s_ticker_state.running = false;
            }
        }

        /* True when the sky background itself actually animates this tick.
         * Custom clockface with a static (non-WL) custom_bg uses the WL
         * renderer but its background is a fixed theme image — no 20 Hz
         * sky redraws needed; let it run on the slow tick like any JPEG theme. */
        bool wl_sky_animates = cx_is_wl_sky(cfg) &&
                               !(s_wl_is_custom && s_wl_bg_theme[0] != '\0'
                                 && strncmp(s_wl_bg_theme, "WeatherLive", 11) != 0);
        /* Night color set "Drift" mode forces animated-rate ticks regardless
         * of the user's own Static/Realtime sky choice — it's a continuous
         * timer-driven oscillation, not tied to the sky at all, and would
         * otherwise only advance once per static redraw (~10 min), visibly
         * stepping instead of gliding. */
        bool wl_drift_active = cfg->custom_night_colors && cfg->custom_night_drift;
        bool wl_anim_tick = (cfg->wlive_animate || wl_drift_active) && wl_sky_animates && s_wl_scene_valid;

        /* ── Continuous WeatherLive background render ────────────────────────
         * When the sky is animated this single block acts as one unified
         * background loop that renders sky + cached mode content every tick,
         * independent of per-mode data-change conditions in the switch below.
         * The switch cases update tracking state and handle non-WL renders;
         * they only repaint on first/mode-change ticks when WL is animated. */
        if (wl_anim_tick && !first && !mode_changed) {
            /* Advance precipitation particles when not in clock mode.
             * render_weatherlive() owns this step during clock ticks; here we
             * cover all other animated modes so rain/snow visibly falls. */
            if (s_wl_last_scene.precip) {
                static int64_t s_wl_part_tick_us = 0;
                int64_t pnow = esp_timer_get_time();
                float pdt = (s_wl_part_tick_us > 0)
                    ? (float)(pnow - s_wl_part_tick_us) / 1e6f : 0.05f;
                if (pdt < 0.0f) pdt = 0.0f;
                if (pdt > 0.25f) pdt = 0.25f;
                s_wl_part_tick_us = pnow;
                if (!s_wl_part_init) {
                    for (int i = 0; i < WL_NPART; i++) {
                        int pt = esp_random() % LCD_COUNT;
                        s_wl_part[i].x = (float)(pt * WL_TUBE_STRIDE + (int)(esp_random() % LCD_WIDTH));
                        s_wl_part[i].y = (float)(esp_random() % LCD_HEIGHT);
                        s_wl_part[i].vy = 0;
                        s_wl_part[i].drift = (int8_t)((esp_random() % 3) - 1);
                    }
                    s_wl_part_init = true;
                }
                float pvy = (s_wl_last_scene.precip == 2) ? 32.0f : 165.0f;
                for (int i = 0; i < WL_NPART; i++) {
                    s_wl_part[i].y += pvy * pdt;
                    if (s_wl_last_scene.precip == 2)
                        s_wl_part[i].x += ((float)s_wl_part[i].drift * 6.0f
                                           + s_wl_last_scene.wind * 34.0f) * pdt;
                    if (s_wl_part[i].y >= LCD_HEIGHT) {
                        int pt = esp_random() % LCD_COUNT;
                        s_wl_part[i].x = (float)(pt * WL_TUBE_STRIDE + (int)(esp_random() % LCD_WIDTH));
                        s_wl_part[i].y -= LCD_HEIGHT;
                        s_wl_part[i].drift = (int8_t)((esp_random() % 3) - 1);
                    }
                }
            }
            switch (mode) {
            case APP_MODE_YOUTUBE:
                if (cfg->youtube_id[0] == '\0') render_followers_blank(cfg, "youtube");
                else                             render_followers(cfg, last_subs, "youtube");
                break;
            case APP_MODE_INSTAGRAM:
                if (cfg->instagram_user[0] == '\0') render_followers_blank(cfg, "instagram");
                else                                 render_followers(cfg, last_insta, "instagram");
                break;
            case APP_MODE_TIKTOK:
                if (cfg->tiktok_user[0] == '\0') render_followers_blank(cfg, "tiktok");
                else                              render_followers(cfg, last_tiktok, "tiktok");
                break;
            case APP_MODE_MASTODON:
                if (cfg->mastodon_user[0] == '\0' || cfg->mastodon_instance[0] == '\0')
                    render_followers_blank(cfg, "mastodon");
                else
                    render_followers(cfg, last_mastodon, "mastodon");
                break;
            case APP_MODE_DATE:
                render_date(cfg, &last_t);
                break;
            case APP_MODE_WEATHER:
                render_weather(cfg, weather_panel, false, hilo_phase);
                break;
            case APP_MODE_ENERGY:
                render_energy_page(cfg, energy_page);
                break;
            default: break;
            }
        }

        if (mode != APP_MODE_ENERGY) enf_release_if_idle();

        switch (mode) {

        case APP_MODE_CLOCK: {
            /* ── Time-valid guard ────────────────────────────────────────────
             * When the RTC seed is absent or too old (< 2025-01-01) AND NTP has
             * not yet completed its first sync, time() returns seconds since boot
             * starting from epoch 0.  Without this guard the clock tubes show
             * "00:00:XX" counting up every second — indistinguishable from a
             * stopwatch.
             *
             * Behaviour:
             *   • Invalid time → tubes go black; no render; log once on entry.
             *   • Invalid → valid transition → reset last_display_epoch so the
             *     very next tick (which falls through to render) shows the true
             *     time immediately with no clamp hold or fast-forward. */
            {
                bool time_valid = ntp_has_valid_time();
                if (!time_valid) {
                    /* Only issue the fill when ENTERING the invalid state —
                     * i.e. on the first tick after losing/not-yet-having valid
                     * time (last_time_valid was true coming in, or first/mode
                     * changed).  Subsequent ticks stay blank with no SPI write. */
                    if (first || mode_changed || last_time_valid) {
                        for (int _t = 0; _t < LCD_COUNT; _t++)
                            display_fill(_t, 0x0000);
                        ESP_LOGI(TAG, "Clock: no valid time source — tubes blanked");
                    }
                    last_time_valid = false;
                    break;   /* skip all render logic until time is known-good */
                }
                if (!last_time_valid) {
                    /* Time just became valid (RTC seeded or NTP synced).
                     * Reset the clamp reference so the first real render is
                     * instantaneous — no hold or fast-forward animation. */
                    last_display_epoch = 0;
                    ESP_LOGI(TAG, "Clock: valid time acquired — display clamp reset");
                }
                last_time_valid = true;
            }

            /* ── Per-tick time clamping: smooth NTP step corrections ────────────
             * The NTP layer uses SNTP_SYNC_MODE_IMMED: boot syncs always apply
             * a hard settimeofday(); periodic re-syncs within 60 s use adjtime()
             * to slew, while larger drifts keep the hard jump.  Without clamping
             * here, any hard settimeofday() would teleport the clock tubes by
             * 8+ digits at once.
             *
             * With clamping (CLOCK_MAX_STEP_S = 1):
             *   Forward jump  → tubes fast-count at 5× real speed (one second
             *                   per 200 ms tick) until display catches up.
             *                   An 8-second correction animates in ~1.6 s.
             *   Backward jump → tubes hold the current second; the system clock
             *                   marches forward from its new position and meets
             *                   the display after |delta| seconds, then resumes
             *                   normally.  No tube ever shows a decreasing digit.
             *
             * Clamping is bypassed on first/mode-change ticks so a fresh render
             * always shows the true system time immediately.
             *
             * Boot-NTP bypass: when the NTP layer completes its first sync it
             * may hard-set the clock by many hours (stale/missing RTC battery).
             * Detecting the false→true transition of ntp_time_synced() and
             * resetting last_display_epoch ensures the display jumps directly to
             * the correct NTP time rather than backward-holding for hours. */
#define CLOCK_MAX_STEP_S  1
            time_t now_epoch;
            time(&now_epoch);

            /* Detect first NTP sync — reset clamp reference so the next render
             * uses the true NTP time with no hold or fast-forward animation. */
            if (!last_ntp_synced && ntp_time_synced()) {
                last_ntp_synced    = true;
                last_display_epoch = 0;   /* bypass clamping on this tick */
                ESP_LOGI(TAG, "Boot NTP sync detected — display clamp reset");
            }

            /* Any no-seconds mode (24H_CX and 24H_NS) shows no seconds and —
             * when FlipClock is active — has no blinking colon either, so
             * nothing re-renders between minute boundaries to advance
             * last_display_epoch.  The per-tick clamp below would then pin the
             * time at +1 s and the minute would never roll over (clock appears
             * frozen) — so skip clamping for those combinations.
             *
             * dual_cx (24H_CX dual-panel) also has no colon blink regardless of
             * theme, and was the first case fixed; the nosec_flip path covers the
             * remaining no-seconds + FlipClock combinations. */
            /* is_24ns/is_24cx/is_flip resolved once and reused below — dual_cx,
             * nosec_flip, and is_nosec all previously re-ran the same strcmp. */
            bool is_24ns  = (strcmp(cfg->time_type, "24H_NS") == 0);
            bool is_24cx  = (strcmp(cfg->time_type, "24H_CX") == 0);
            bool is_flip  = (strcmp(cfg->theme, "FlipClock")  == 0);
            bool dual_cx    = is_24cx && cfg->cx_dual_panel;
            bool nosec_flip = is_flip && (is_24cx || is_24ns);
            if (last_display_epoch > 0 && !first && !mode_changed && !theme_changed &&
                !dual_cx && !nosec_flip) {
                time_t delta = now_epoch - last_display_epoch;
                if (delta > CLOCK_MAX_STEP_S) {
                    now_epoch = last_display_epoch + CLOCK_MAX_STEP_S; /* fast-forward */
                } else if (delta < 0) {
                    now_epoch = last_display_epoch;                    /* hold; never rewind */
                }
            }
            struct tm t;
            localtime_r(&now_epoch, &t);

            bool dual_changed = (dual_cx != last_cx_dual);
            bool is_nosec = is_24ns || is_24cx;
            bool time_type_changed    = (strcmp(cfg->time_type, last_time_type) != 0);
            bool leading_zero_changed = (cfg->leading_zero != last_leading_zero);
            /* 24H_NS / 24H_CX show no seconds — only re-render on minute/hour change.
             * Standard 24H shows seconds and re-renders every second. */
            bool time_changed = (t.tm_hour != last_t.tm_hour ||
                                 t.tm_min  != last_t.tm_min);
            if (!is_nosec) time_changed |= (t.tm_sec != last_t.tm_sec);
            /* Colon blinks every other second — need a re-render on each
             * even/odd transition even when only the colon image changes. */
            bool colon_blink_changed = !is_flip && !dual_cx &&
                                       (t.tm_sec != last_t.tm_sec);

            /* 24H_CX: advance the info-panel rotation(s).  Tube 6 always rotates
             * its own enabled set; in dual mode tube 5 rotates its independent
             * set on the same timer.  Each index wraps modulo its own count. */
            bool panel_changed = false;
            if (is_24cx) {
                bool cxf[CFG_CXP_COUNT];
                int cnt6 = config_cx_panels(cfg, 6, cxf);
                if (cnt6 < 1) cnt6 = 1;  /* config enforces ≥1 */
                int cnt5 = config_cx_panels(cfg, 5, cxf);
                if (cnt5 < 1) cnt5 = 1;
                uint32_t panel_ms = cfg->tube6_panel_ms < 1000 ? 5000
                                                                : cfg->tube6_panel_ms;
                int64_t  now_us = esp_timer_get_time();
                if (first || mode_changed || time_type_changed || dual_changed ||
                        s_cx_panel_start == 0) {
                    s_cx_panel = 0;  s_cx_panel5 = 0;
                    s_cx_panel_start = now_us;
                    s_cx_last_kind = -1;  s_cx_last_kind5 = -1;  /* force bg clear */
                    panel_changed    = true;
                } else if ((now_us - s_cx_panel_start) >= (int64_t)panel_ms * 1000LL) {
                    s_cx_panel_start = now_us;   /* always reset timer */
                    uint8_t n6 = (uint8_t)((s_cx_panel + 1) % cnt6);
                    if (n6 != s_cx_panel) { s_cx_panel = n6; panel_changed = true; }
                    if (dual_cx) {
                        uint8_t n5 = (uint8_t)((s_cx_panel5 + 1) % cnt5);
                        if (n5 != s_cx_panel5) { s_cx_panel5 = n5; panel_changed = true; }
                    }
                }
            }

            /* ── Clock digits (+ colon in single-panel layout) ───────────── */
            bool is_weatherlive = (strncmp(cfg->theme, "WeatherLive", 11) == 0) ||
                                  (strcmp(cfg->clock_face, "custom") == 0);
            if (is_weatherlive) {
                /* Procedural theme: draws all six tubes (sky, sun/moon, clouds,
                 * precip, glyphs, blinking colon) in one self-contained pass, and
                 * never falls through to the JPEG colon-blink / cx-panel paths.
                 * Realtime: re-render EVERY tick so the animation advances.
                 * Static: render only on a clock/layout change (the tick also
                 * drops to slow), so it's a still snapshot at near-zero load. */
                if (wl_anim_tick ||
                        first || mode_changed || theme_changed || custom_changed ||
                        time_type_changed || time_changed || leading_zero_changed ||
                        dual_changed || burnin_force_render) {
                    /* Colon cache: invalidate on any config/mode/theme/layout
                     * change so wl_render_colon_tube() rebuilds the ON/OFF
                     * pixel buffers with fresh colors and background.
                     * Normal second-tick renders (time_changed only) keep
                     * the existing cache and use the fast push path.          */
                    if (first || mode_changed || theme_changed || custom_changed ||
                            time_type_changed || leading_zero_changed ||
                            dual_changed || burnin_force_render)
                        s_wl_colon_cache_valid = false;
                    render_clock(cfg, &t);   /* → render_weatherlive() */
                    /* render_weatherlive() early-returns during a busy backoff
                     * (NVS save).  For static custom faces the colon would
                     * freeze for the entire save window (up to 3 s) because
                     * time_changed keeps hitting this branch rather than the
                     * else-if colon path below.  If the cache is still valid
                     * and no config rebuild is needed, push the colon state
                     * directly so it keeps blinking through the busy window. */
                    if (esp_timer_get_time() < busy_until_us() &&
                            s_wl_colon_cache_valid &&
                            !first && !mode_changed && !theme_changed && !custom_changed)
                        wl_show_colon_blink(t.tm_sec % 2 == 0);
                    last_t = t;
                    last_display_epoch = now_epoch;
                } else if (colon_blink_changed) {
                    /* Only tube 2 needs updating — push it alone instead of
                     * re-rendering all six tubes.  On a static custom face the
                     * full render was too slow to finish within the 200 ms tick,
                     * which caused the blink cadence to drift and appear
                     * inconsistent.
                     *
                     * Exception: when the tube-5 info panel is due to rotate
                     * (24H_NS / 24H_CX static faces), wl_draw_panel inside
                     * render_weatherlive is the only thing that advances k6,
                     * so a full render is needed instead. */
                    bool wl_panel_due = false;
                    if (is_nosec && !cfg->wlive_animate) {
                        static int64_t s_wl_nspanel_last_us;
                        int64_t now_us_p = esp_timer_get_time();
                        int64_t rot_us   = (int64_t)(cfg->tube6_panel_ms >= 1000
                                            ? cfg->tube6_panel_ms : 5000) * 1000LL;
                        if (s_wl_nspanel_last_us == 0 ||
                                (now_us_p - s_wl_nspanel_last_us) >= rot_us) {
                            s_wl_nspanel_last_us = now_us_p;
                            wl_panel_due = true;
                        }
                    }
                    if (wl_panel_due) {
                        render_clock(cfg, &t);
                    } else if (s_wl_is_custom && s_wl_bg_theme[0] != '\0' &&
                                strncmp(s_wl_bg_theme, "WeatherLive", 11) != 0) {
                        wl_show_colon_blink(t.tm_sec % 2 == 0);
                    } else if (s_wl_scene_valid) {
                        wl_draw_tube(2, (t.tm_sec % 2 == 0) ? ':' : ' ', &s_wl_last_scene);
                    }
                    last_t = t;
                    last_display_epoch = now_epoch;
                }
            } else if (first || mode_changed || theme_changed || time_type_changed ||
                    time_changed || leading_zero_changed || dual_changed ||
                    burnin_force_render) {
                render_clock(cfg, &t);
                last_t = t;
                last_display_epoch = now_epoch;
            } else if (colon_blink_changed) {
                /* Only the colon image changed — update tube 2 alone.
                 * Avoids re-rendering all clock tubes every second in 24H_NS
                 * and 24H_CX where time_changed only fires on minute boundaries.
                 * In plain 24H the seconds digits change every second so
                 * time_changed fires first and this branch is never reached.
                 * FlipClock: colon_blink_changed is always false so also safe.
                 *
                 * Uses display_show_colon_blink() — a partial push of only the
                 * colon-dot diff box, not the full 80×160 tube — to minimise the
                 * per-second SPI burst that couples into the amplifier. */
                display_show_colon_blink(2, cfg->theme, t.tm_sec % 2 == 0);
                last_t = t;
                last_display_epoch = now_epoch;
            }

            /* ── 24H_CX info panel(s): tube 6 (LCD 5) always; tube 5 (LCD 4)
             * in dual mode.  Re-render only when a panel rotates, the data
             * changes, or a mode/theme/layout change forces a full redraw.
             * Colon blinks and second ticks do NOT affect panel content.
             * s_cx_last_t tracks the last time the panels were drawn. */
            if (is_24cx && !is_weatherlive) {
                /* A freshly pushed image (s_cx_push_seq bumped by the httpd task)
                 * forces a re-render so it appears without waiting for the next
                 * rotation/minute tick when its panel is currently on-screen. */
                static uint32_t last_push_seq = 0;
                uint32_t push_seq = s_cx_push_seq;
                bool push_changed = (push_seq != last_push_seq);
                last_push_seq = push_seq;
                bool cx_render =
                    first || mode_changed || theme_changed || time_type_changed ||
                    dual_changed || panel_changed || burnin_force_render || push_changed ||
                    t.tm_min  != s_cx_last_t.tm_min  ||  /* H/T: refresh each minute */
                    t.tm_mday != s_cx_last_t.tm_mday;    /* date panel: new day      */
                if (cx_render) {
                    bool en6[CFG_CXP_COUNT];
                    config_cx_panels(cfg, 6, en6);
                    render_cx_panel(cfg, &t, 5, en6, s_cx_panel, &s_cx_last_kind);
                    if (dual_cx) {
                        bool en5[CFG_CXP_COUNT];
                        config_cx_panels(cfg, 5, en5);
                        render_cx_panel(cfg, &t, 4, en5, s_cx_panel5, &s_cx_last_kind5);
                    }
                    s_cx_last_t = t;
                }
            }
            strncpy(last_time_type, cfg->time_type, sizeof(last_time_type) - 1);
            last_time_type[sizeof(last_time_type) - 1] = '\0';
            last_leading_zero = cfg->leading_zero;
            last_cx_dual      = dual_cx;
            break;
        }

        case APP_MODE_DATE: {
            /* Re-render on day change, first draw, mode/theme switch.
             * WL animated: pre-switch loop handles sky redraws every tick;
             * this case only renders on first/mode-change and non-WL paths. */
            struct tm t; ntp_get_local(&t);
            bool day_changed = (t.tm_mday != last_t.tm_mday ||
                                t.tm_mon  != last_t.tm_mon  ||
                                t.tm_year != last_t.tm_year);
            if (first || mode_changed || theme_changed || custom_changed || day_changed || burnin_force_render) {
                if (!wl_anim_tick || first || mode_changed)
                    render_date(cfg, &t);
                last_t = t;
            }
            break;
        }

        case APP_MODE_YOUTUBE: {
            const sub_count_t *sub = subscribers_get();
            bool uncfg = (cfg->youtube_id[0] == '\0');
            uint32_t count = (!uncfg && sub->valid) ? (uint32_t)sub->subscriber_count : 0;
            if (first || mode_changed || theme_changed || custom_changed || count != last_subs ||
                    burnin_force_render) {
                if (!wl_anim_tick || first || mode_changed) {
                    if (uncfg) render_followers_blank(cfg, "youtube");
                    else        render_followers(cfg, count, "youtube");
                }
                last_subs = count;
            }
            break;
        }

        case APP_MODE_INSTAGRAM: {
            const sub_count_t *s = instagram_get();
            bool uncfg = (cfg->instagram_user[0] == '\0');
            uint32_t count = (!uncfg && s->valid) ? (uint32_t)s->subscriber_count : 0;
            if (first || mode_changed || theme_changed || custom_changed || count != last_insta ||
                    burnin_force_render) {
                if (!wl_anim_tick || first || mode_changed) {
                    if (uncfg) render_followers_blank(cfg, "instagram");
                    else        render_followers(cfg, count, "instagram");
                }
                last_insta = count;
            }
            break;
        }

        case APP_MODE_TIKTOK: {
            const sub_count_t *s = tiktok_get();
            bool uncfg = (cfg->tiktok_user[0] == '\0');
            uint32_t count = (!uncfg && s->valid) ? (uint32_t)s->subscriber_count : 0;
            if (first || mode_changed || theme_changed || custom_changed || count != last_tiktok ||
                    burnin_force_render) {
                if (!wl_anim_tick || first || mode_changed) {
                    if (uncfg) render_followers_blank(cfg, "tiktok");
                    else        render_followers(cfg, count, "tiktok");
                }
                last_tiktok = count;
            }
            break;
        }

        case APP_MODE_MASTODON: {
            const sub_count_t *s = mastodon_get();
            bool uncfg = (cfg->mastodon_user[0] == '\0' ||
                          cfg->mastodon_instance[0] == '\0');
            uint32_t count = (!uncfg && s->valid) ? (uint32_t)s->subscriber_count : 0;
            if (first || mode_changed || theme_changed || custom_changed || count != last_mastodon ||
                    burnin_force_render) {
                if (!wl_anim_tick || first || mode_changed) {
                    if (uncfg) render_followers_blank(cfg, "mastodon");
                    else        render_followers(cfg, count, "mastodon");
                }
                last_mastodon = count;
            }
            break;
        }


        case APP_MODE_SPECTRUM:
            /* Audio changes every frame — always re-render at the display task rate.
             * mode_changed also covers a forced full repaint (offset change via
             * display_apply_tube_offsets()) — see render_spectrum()'s margin-cache
             * comment for why this needs to force the edge-margin repaint too. */
            render_spectrum(cfg, first || mode_changed);
            break;

        case APP_MODE_ALBUM:
            render_album(cfg, &album_switch,
                         first || mode_changed || theme_changed || burnin_force_render);
            break;

        case APP_MODE_WEATHER: {
            struct tm wx_tm; ntp_get_local(&wx_tm);
            const weather_data_t *w = weather_get();
            bool now_valid  = (w != NULL && w->valid);

            /* Panel auto-switch: cycle enabled panels on a timer.
             * Respects weather_panel0/1/2/3/4_en — panels not enabled are skipped.
             * Panels 5/6 (indoor temp/humidity, SHT30) are additionally gated on
             * sht30_is_present() — a device without the sensor never rotates into
             * a dash-only panel even if the toggle happens to be on (e.g. a
             * synced config from a unit that does have one).
             * Panel 4 (HILO) has an internal HI→LO sub-rotation: the first timer
             * fire flips hilo_phase 0→1; the second fire advances to the next panel.
             * Panel 2 does the same (sunrise→sunset) when weather_sun_split is on, and panel 8 (Station) steps through its three views.
             * If the currently active panel has been disabled, jumps to the next
             * enabled one immediately without waiting for the rotation timer.   */
            int  prev_weather_panel = weather_panel;
            bool panel_flipped = false;
            {
                /* Build ordered list of enabled panel indices — always, not
                 * just when now_valid, so a disabled panel is corrected before
                 * the first weather fetch completes (fixes panel 0 showing
                 * persistently when only another panel is enabled). */
                bool sht_present = sht30_is_present();
                bool pen[CFG_WX_PANEL_COUNT];
                config_weather_panels(cfg, pen);
                pen[WEATHER_PANEL_INTMP] = pen[WEATHER_PANEL_INTMP] && sht_present;   /* the indoor pages need the sensor */
                pen[WEATHER_PANEL_INHUM] = pen[WEATHER_PANEL_INHUM] && sht_present;
                int elist[CFG_WX_PANEL_COUNT]; int ecnt = 0;
                for (int _i = 0; _i < CFG_WX_PANEL_COUNT; _i++)
                    if (pen[_i]) elist[ecnt++] = _i;
                if (ecnt == 0) {
                    /* Stale/corrupt config — enable the original 5 outdoor
                     * panels as fallback (never the indoor ones, since those
                     * need explicit opt-in and working hardware). */
                    for (int _i = 0; _i < 5; _i++) elist[ecnt++] = _i;
                }

                /* If current panel was disabled, jump to first enabled */
                bool cur_ok = false;
                for (int _i = 0; _i < ecnt; _i++)
                    if (elist[_i] == weather_panel) { cur_ok = true; break; }
                if (!cur_ok) {
                    weather_panel = elist[0]; weather_panel_tick = 0;
                    hilo_phase = 0; panel_flipped = true;
                } else if ((now_valid || pen[5] || pen[6] || pen[7]) &&
                           (ecnt > 1 || wx_phases(cfg, weather_panel) > 1)) {
                    /* Timer-based rotation — needs valid outdoor data, or at
                     * least one indoor panel enabled (SHT30 present), so an
                     * indoor-only setup still cycles even if the outdoor
                     * fetch has never succeeded. */
                    TickType_t now_t = xTaskGetTickCount();
                    if (weather_panel_tick == 0) {
                        weather_panel_tick = now_t;
                    } else if ((now_t - weather_panel_tick) >= pdMS_TO_TICKS(
                                   cfg->weather_panel_ms ? cfg->weather_panel_ms : 5000)) {
                        if (hilo_phase + 1 < wx_phases(cfg, weather_panel)) {
                            /* HI (or sunrise, or the Station's first view) shown — step to the next screen before moving on */
                            hilo_phase++;
                            weather_panel_tick = now_t;
                            panel_flipped      = true;
                        } else {
                            /* Advance to next main panel */
                            hilo_phase = 0;
                            int cur_pos = 0;
                            for (int _i = 0; _i < ecnt; _i++)
                                if (elist[_i] == weather_panel) { cur_pos = _i; break; }
                            weather_panel      = elist[(cur_pos + 1) % ecnt];
                            weather_panel_tick = now_t;
                            panel_flipped      = true;
                        }
                    }
                }
            }

            /* True when the animated sunrise/sunset panel is visible — drives
             * FAST tick (20 Hz) and per-frame animation blit of tubes 0 and 4. */
            sun_anim = (weather_panel == WEATHER_PANEL_SUN);  /* FAST tick whenever sun anim is on screen, regardless of panel2_en */

            /* Restart the sun's rise on every fresh entry — see
             * wx_sun_anim_reset()'s comment. */
            if (sun_anim && (prev_weather_panel != WEATHER_PANEL_SUN || (panel_flipped && cfg->weather_sun_split)))
                wx_sun_anim_reset();

            /* Trigger re-render when: first draw, mode/theme change, new data
             * values arrived, validity flips, panel switched, or solar-time
             * minute changed (only relevant on panel 2). */
            bool wx_changed = false;
            if (now_valid && last_wx_valid) {
                bool fahrenheit = (strncmp(cfg->temp_format, "Fahrenheit", 10) == 0);
                temp_val_t cur  = temp_sign_magnitude(w->temp_c,   fahrenheit);
                temp_val_t last = temp_sign_magnitude(last_temp_c, fahrenheit);
                int  cur_t_i  = cur.value,  last_t_i  = last.value;
                bool cur_neg  = cur.negative, last_neg = last.negative;
                wx_changed = (cur_t_i != last_t_i || cur_neg != last_neg ||
                              (int)(w->humidity + 0.5f) != (int)(last_hum + 0.5f));
                if (!wx_changed && weather_panel == WEATHER_PANEL_SUN)
                    wx_changed = (wx_tm.tm_min != last_wx_min);
            }
            /* The rain / snow outlook counts down ("in 1h16") and has its own data, so it is redrawn every minute, even with it as the only
             * enabled page (nothing else would redraw it) or while the current-conditions fetch has not succeeded. */
            if (!wx_changed && (weather_panel == WEATHER_PANEL_RAIN || weather_panel == WEATHER_PANEL_STATION))
                wx_changed = (wx_tm.tm_min != last_wx_min);
            bool valid_changed = (now_valid != last_wx_valid);

            /* Indoor (SHT30) change detection — independent of the outdoor
             * weather_get() validity above, so panels 5/6 keep redrawing on
             * new indoor readings even when the outdoor fetch never
             * succeeds (a cheap mutex copy-out, not an I2C transaction —
             * fine to call every tick regardless of which panel is active,
             * same as the sensor's other periodic-poll consumers). */
            sht30_reading_t sht_now;
            bool indoor_now_valid = sht30_get(&sht_now);
            bool indoor_changed = false;
            if (indoor_now_valid && last_indoor_valid) {
                bool fahrenheit = (strncmp(cfg->temp_format, "Fahrenheit", 10) == 0);
                temp_val_t cur_i  = temp_sign_magnitude(sht_now.temp_c,     fahrenheit);
                temp_val_t last_i = temp_sign_magnitude(last_indoor_temp_c, fahrenheit);
                indoor_changed = (cur_i.value != last_i.value || cur_i.negative != last_i.negative ||
                                   (int)(sht_now.humidity + 0.5f) != (int)(last_indoor_hum + 0.5f));
            }
            bool indoor_valid_changed = (indoor_now_valid != last_indoor_valid);

            bool full_redraw   = (first || mode_changed || theme_changed || custom_changed || wx_changed ||
                                  valid_changed || indoor_changed || indoor_valid_changed ||
                                  panel_flipped || burnin_force_render);
            if (full_redraw || (sun_anim && !wl_anim_tick)) {
                /* wx_sun_anim_frame advances a static position counter exactly
                 * once per rendered frame (on the rising=true tube-0 call).
                 * The pre-switch loop already rendered this tick when
                 * wl_anim_tick is true and !first && !mode_changed, so skip
                 * the render here to avoid a double-advance and sun jump. */
                if (!wl_anim_tick || first || mode_changed) {
                    render_weather(cfg, weather_panel, /*anim_only=*/!full_redraw, hilo_phase);
                }
                /* Always update change-detection state so a skipped-render
                 * tick doesn't mask a data change on the next cycle. */
                if (full_redraw) {
                    if (now_valid) {
                        last_temp_c = w->temp_c;
                        last_hum    = w->humidity;
                    }
                    last_wx_min = wx_tm.tm_min;
                    last_wx_valid = now_valid;
                    if (indoor_now_valid) {
                        last_indoor_temp_c = sht_now.temp_c;
                        last_indoor_hum    = sht_now.humidity;
                    }
                    last_indoor_valid = indoor_now_valid;
                }
            }
            break;
        }


        case APP_MODE_ENERGY: {
            /* Energy mode: pages rotate on their own timer (Flow, Now, Today, Home); a page whose data was never pushed is skipped. */
            energy_data_t en_now;
            energy_get_copy(&en_now);
            bool pav[4];
            en_pages_available(cfg, &en_now, pav);
            int elist[4], ecnt = 0;
            for (int _i = 0; _i < 4; _i++) if (pav[_i]) elist[ecnt++] = _i;
            if (ecnt == 0) elist[ecnt++] = 0;                    /* nothing yet: the flow page shows "--" */
            bool panel_flipped = false;
            bool cur_ok = false;
            for (int _i = 0; _i < ecnt; _i++) if (elist[_i] == energy_page) { cur_ok = true; break; }
            if (!cur_ok) {
                energy_page = elist[0]; energy_page_tick = 0; panel_flipped = true;
            } else if (ecnt > 1) {
                const TickType_t now_t = xTaskGetTickCount();
                if (energy_page_tick == 0) energy_page_tick = now_t;
                else if ((now_t - energy_page_tick) >= pdMS_TO_TICKS(cfg->energy_panel_ms ? cfg->energy_panel_ms : 8000)) {
                    int cur_pos = 0;
                    for (int _i = 0; _i < ecnt; _i++) if (elist[_i] == energy_page) { cur_pos = _i; break; }
                    energy_page = elist[(cur_pos + 1) % ecnt];
                    energy_page_tick = now_t;
                    panel_flipped = true;
                }
            }
            struct tm en_tm; ntp_get_local(&en_tm);
            const bool en_changed = (en_now.seq != energy_last_seq) || (en_tm.tm_min != energy_last_min);   /* a push, or a source going stale */
            const bool full_redraw = (first || mode_changed || theme_changed || custom_changed || en_changed || panel_flipped || burnin_force_render);
            if (full_redraw) {
                if (!wl_anim_tick || first || mode_changed) render_energy_page(cfg, energy_page);   /* animated sky: the unified loop already drew it */
                energy_last_seq = en_now.seq;
                energy_last_min = en_tm.tm_min;
            }
            break;
        }
        default: break;
        }

        last_mode = mode;
        strncpy(last_theme,      cfg->theme,      sizeof(last_theme)      - 1);
        last_theme[sizeof(last_theme) - 1]           = '\0';
        strncpy(last_clock_face, cfg->clock_face, sizeof(last_clock_face) - 1);
        last_clock_face[sizeof(last_clock_face) - 1] = '\0';
        /* Advance the custom-face change-detection cursor only when the
         * WeatherLive / Custom render actually executed.  The busy hint raised
         * by a config save (display_busy_hint) makes render_weatherlive return
         * early without painting — if we advanced the cursor here anyway,
         * custom_changed would clear before the render ran and the
         * shadow/color update would be lost until the next mode change. */
        bool wl_clock_was_busy =
            (mode == APP_MODE_CLOCK) &&
            ((strncmp(cfg->theme, "WeatherLive", 11) == 0) ||
             (strcmp(cfg->clock_face, "custom") == 0)) &&
            (esp_timer_get_time() < busy_until_us() || s_park_req);
        if (!wl_clock_was_busy) {
            strncpy(last_custom_bg,  cfg->custom_bg,  sizeof(last_custom_bg)  - 1);
            last_custom_bg[sizeof(last_custom_bg) - 1]  = '\0';
            memcpy(last_custom_glyph_color,  cfg->custom_glyph_color,  3);
            memcpy(last_custom_font_color,   cfg->custom_font_color,   3);
            last_custom_shadow = cfg->custom_shadow;
            memcpy(last_custom_shadow_color, cfg->custom_shadow_color, 3);
            last_custom_shadow_size = cfg->custom_shadow_size;
            last_custom_glyph_shadow_size = cfg->custom_glyph_shadow_size;
            strncpy(last_custom_font, cfg->custom_font, sizeof(last_custom_font) - 1);
            last_custom_font[sizeof(last_custom_font) - 1] = '\0';
            strncpy(last_custom_info_font, cfg->custom_info_font, sizeof(last_custom_info_font) - 1);
            last_custom_info_font[sizeof(last_custom_info_font) - 1] = '\0';
            memcpy(last_custom_glyph_color_night,  cfg->custom_glyph_color_night,  3);
            memcpy(last_custom_font_color_night,   cfg->custom_font_color_night,   3);
            last_custom_shadow_night = cfg->custom_shadow_night;
            memcpy(last_custom_shadow_color_night, cfg->custom_shadow_color_night, 3);
            last_custom_shadow_size_night = cfg->custom_shadow_size_night;
            last_custom_glyph_shadow_size_night = cfg->custom_glyph_shadow_size_night;
            last_custom_night_colors = cfg->custom_night_colors;
        }
        /* ── Anti burn-in: color-cycle masked tubes ───────────────────────
         * Runs after normal mode render; unmasked tubes show live content.
         * Color advances every BURNIN_COLOR_SECS seconds, cycling through
         * red→green→blue→white→black to stress every sub-pixel at both
         * voltage extremes.  Timer expiry is handled in the pre-check above.
         *
         * Painted only when the color or the tube set changes, plus a safety
         * repaint every BURNIN_REPAINT_US — not every tick. A full-tube fill
         * busy-waits on the SPI bus, and at WeatherLive's 10–20 Hz tick six
         * of them per tick for a whole session starved httpd/MQTT (web UI
         * dropping mid-session). The low-level writers all skip masked tubes
         * (BURNIN_HELD), so nothing needs to be painted over; the safety
         * repaint stays for the two overlays that draw regardless (MQTT
         * ticker, AP PIN), which are gone from a masked tube within 2 s. */
        if (s_burnin_mask) {
            /* Monotonic, not time(NULL) — same reasoning as the expiry timer
             * above: a wall-clock step (NTP correction) would otherwise skip
             * or repeat colors. Harmless either way (this only picks which
             * of 5 colors shows), but kept consistent now that it's the last
             * wall-clock read in this feature. */
            int64_t now_us = esp_timer_get_time();
            uint16_t col = s_burnin_colors[
                (size_t)(now_us / (BURNIN_COLOR_SECS * 1000000LL)) % (size_t)BURNIN_COLOR_COUNT];
            uint8_t mask = s_burnin_mask;
            uint8_t tp   = s_testpat_id;
            /* Test screen: key on pattern + LUT generation so a settings apply
             * repaints immediately; the color cycle keys on its color. */
            if (tp) col = (uint16_t)(0x8000u | ((uint16_t)tp << 8) | (s_lut_gen & 0xFFu));
            if (mask != burnin_painted_mask || col != burnin_painted_col ||
                    now_us - burnin_painted_us >= BURNIN_REPAINT_US) {
                s_bi_bypass = true;
                for (int _t = 0; _t < LCD_COUNT; _t++) {
                    if (mask & (1u << _t)) {
                        if (tp) testpat_paint(_t, tp);
                        else    display_fill(_t, col);
                    }
                }
                s_bi_bypass = false;
                burnin_painted_mask = mask;
                burnin_painted_col  = col;
                burnin_painted_us   = now_us;
            }
        } else {
            burnin_painted_mask = 0;   /* next session paints on its first tick */
        }

        /* Static-snow burn-in: write random RGB565 pixels to masked tubes.
         * Runs independently of the color-cycle above — both modes can be
         * active on different tube subsets simultaneously.
         * Timer expiry is handled in the pre-check above. */
        if (s_snow_mask) {
            for (int _t = 0; _t < LCD_COUNT; _t++) {
                if (s_snow_mask & (1u << _t))
                    display_fill_snow(_t);
            }
        }

        first = false;

        /* Spectrum and the Weather sun animation run at 20 Hz.
         * Spectrum matches the LED task refresh rate for snappy bar response.
         * The sun animation (Weather Panel 2) needs 20 Hz so the rising/setting
         * motion is smooth (1.5 px/frame × 20 Hz = 30 px/s).
         * All other modes use 5 Hz.
         *
         * FAST is used whenever weather mode is active AND panel 2 is enabled,
         * not only while the sun panel is currently displayed.  This eliminates
         * the "lag on panel switch" where the task was sleeping for a full SLOW
         * tick (200 ms) when the user switches from panel 0/1 to panel 2 — the
         * animation would not start until the next SLOW wake-up.  Keeping FAST
         * throughout weather mode means the panel switch is picked up within
         * 50 ms, giving an instant animation start.                            */
        bool weather_needs_fast = (mode == APP_MODE_WEATHER && cfg->weather_panel2_en);
        /* Static custom clockface with a non-WL background: the colon blink is
         * now a cheap diff-box push (<0.5 ms), so the full SLOW tick is no longer
         * needed — but 200 ms jitter makes the 1 Hz blink appear to stall or
         * double-blink.  Use the FAST tick so second transitions are caught within
         * 50 ms; only tube 2 is ever touched between full renders. */
        bool wl_colon_needs_fast = s_wl_is_custom &&
                                   s_wl_bg_theme[0] != '\0' &&
                                   strncmp(s_wl_bg_theme, "WeatherLive", 11) != 0;
        /* WeatherLive runs at the fast tick in realtime mode regardless of which
         * app mode is active — social-media, weather, etc. all animate the sky
         * while rotating.  Static mode stays on the slow tick. */
        bool weatherlive_anim = cfg->wlive_animate && wl_sky_animates;
        /* WeatherLive only needs the full 20 Hz when precipitation is active:
         * rain/snow particles move fast enough to step visibly at lower rates,
         * and thunderstorm lightning is mirrored to the LEDs.  With clear or
         * merely cloudy skies the only motion is slow star-twinkle and cloud
         * drift, which look identical at 10 Hz — so halve the frame rate and
         * return ~50% of this mode's CPU to httpd and the LED task, cutting
         * frame-overrun stutter.  Static (non-animated) WeatherLive stays slow. */
        bool wl_precip_active = weatherlive_anim && s_wl_scene_valid &&
                                s_wl_last_scene.precip;
        /* s_debug_wl_fps (hidden debug panel) substitutes a single experimental
         * rate for both the FAST and MED branches below — everything animated
         * runs at the same custom Hz while testing, rather than preserving the
         * precip-vs-clear-sky split. Spectrum mode is exempt (see the variable's
         * comment above) and always keeps its fixed 20 Hz. */
        int debug_tick_ms = s_debug_wl_fps ? (1000 / s_debug_wl_fps) : 0;
        TickType_t tick_ms;
        if (mode == APP_MODE_SPECTRUM)
            tick_ms = pdMS_TO_TICKS(DISPLAY_TICK_MS_SPECTRUM);   /* fixed, not overridden by the debug wl_fps */
        else if (sun_anim || weather_needs_fast || wl_precip_active || wl_colon_needs_fast)
            tick_ms = pdMS_TO_TICKS(debug_tick_ms ? debug_tick_ms : DISPLAY_TICK_MS_FAST);
        else if (weatherlive_anim)
            tick_ms = pdMS_TO_TICKS(debug_tick_ms ? debug_tick_ms : DISPLAY_TICK_MS_MED);
        else
            tick_ms = pdMS_TO_TICKS(DISPLAY_TICK_MS_SLOW);   /* 5 Hz */

        /* Re-sync wake timer when we've fallen behind the current tick budget.
         *
         * Background: pixel blits busy-wait on the SPI bus (spi_tx_sync), so a
         * full frame's total render time — 6 tubes × 160 row-transactions plus
         * their compute in Spectrum mode (tick = 50 ms) — can occasionally
         * exceed the tick budget.
         * When that happens vTaskDelayUntil's target is already in the past —
         * it returns immediately without sleeping, so IDLE1 on CPU 1 never runs
         * and the Task Watchdog fires after 5 s.
         *
         * The threshold must be tick_ms (the CURRENT tick budget), NOT the
         * hardcoded SLOW value.  Using SLOW (200 ms) as the threshold while
         * tick_ms = FAST (50 ms) means 30–40 consecutive no-sleep frames
         * accumulate before re-sync fires, starving IDLE1 for 2+ s per cycle.
         *
         * With tick_ms as threshold: any single render that overshoots its
         * budget causes an immediate re-sync, and the next vTaskDelayUntil
         * sleeps a full tick period.  IDLE1 always gets CPU within two ticks. */
        {
            TickType_t now_tick = xTaskGetTickCount();
            if ((TickType_t)(now_tick - wake) >= tick_ms)
                wake = now_tick;
        }
        vTaskDelayUntil(&wake, tick_ms);
    }
}

void display_task_start(void)
{
    if (xTaskCreatePinnedToCore(display_task, "display", DISPLAY_STACK_SIZE, NULL, 6,
                               &s_display_task_handle, 1) != pdPASS) {
        ESP_LOGE(TAG, "Display task creation FAILED — s_display_task_handle is NULL");
    } else {
        ESP_LOGI(TAG, "Display task started");
    }
}

void display_busy_hint(uint32_t ms)
{
    int64_t until = esp_timer_get_time() + (int64_t)ms * 1000;
    busy_set_until_us(until, true);   /* only extend, never shorten */
}

void display_busy_clear(void)
{
    busy_set_until_us(0, false);
}

void display_config_changed(void)
{
    busy_set_until_us(0, false);  /* lift any pending busy backoff immediately */
    s_settings_saved = true;  /* force a mode_changed re-render next tick */
    if (s_display_task_handle)
        xTaskAbortDelay(s_display_task_handle);
}

void display_show_wait(void)
{
    /* COOPERATIVE park, not vTaskSuspend-from-outside: an asynchronous
     * suspend can land mid-transmit, holding the spi_master bus lock — the
     * wait-screen draw below (from the CALLER's task) would then deadlock on
     * its own first lcd_cmd(). Instead, request a park and let the display
     * task suspend ITSELF at its loop boundary, where no SPI transaction can
     * be open. Flash operations always end in esp_restart(), so it never
     * resumes. */
    s_wait_active = true;   /* outranks display_pause_for_spi()'s refcount park */
    if (s_display_task_handle) {
        s_park_req = true;
        /* Worst case: a full cold-cache clock render (6 JPEG decodes) is in
         * progress — allow several seconds before falling back. */
        for (int i = 0; i < 500 && !s_parked; i++)
            vTaskDelay(pdMS_TO_TICKS(10));
        if (!s_parked) {
            /* Task wedged mid-iteration — hard-suspend it so it can't touch
             * flash cache during the OTA write, but DO NOT draw the wait
             * screen: the suspended task may hold the SPI bus lock (or have
             * an orphaned transaction open), and transmitting from this task
             * would either deadlock on the lock or trip the spi_master
             * "ret_trans == trans_desc" assert — the exact failure the
             * cooperative park was added to avoid.  Stale tube content for
             * the update's duration is the acceptable cost. */
            ESP_LOGW(TAG, "display task did not park in 5 s — hard suspend, "
                          "skipping wait screen");
            vTaskSuspend(s_display_task_handle);
            return;
        }
    }
    /* Zero the burn-in shift so the full 80-column window is used for every
     * tube — a non-zero shift repeats col 0 or col 79 at the exposed panel
     * edge, which shows as a 1-2 px lighter strip on the dark wait screen.
     * Most callers end in esp_restart() so there is nothing to restore — but
     * webui_pull_task does NOT reboot on success, so display_resume_after_wait()
     * below exists for exactly that path; it re-applies the real shift via the
     * forced full repaint. */
    s_burnin_shift_x = 0;
    for (int i = 0; i < LCD_COUNT; i++) {
        display_show_image(i, "/images/system/wait.jpg");
    }
    ESP_LOGI(TAG, "Wait screen shown on all tubes — display task parked");
}

/* Undo display_show_wait(): resume the parked display task and force an
 * immediate full repaint so the wait screen is replaced on the very next
 * tick rather than whatever the next natural mode/theme change happens to
 * be.  Needed because webui_pull_task is the one flash-write caller of
 * display_show_wait() that does NOT reboot afterward — every other caller
 * (api_ota_impl, api_fs_ota_impl, ota_pull_task) ends in esp_restart(), so a
 * fresh boot re-initialises the display task and "resuming" was never
 * needed until this one.  Safe to call even if the task hard-suspended
 * (display_unpause() no-ops cleanly if s_display_task_handle is NULL; if it
 * hard-suspended rather than cooperatively parked, this still un-suspends it
 * via the same vTaskResume — s_park_req/s_parked being false either way is
 * harmless since the task re-checks them fresh on its next loop iteration). */
size_t display_release_caches(void)
{
    if (!s_parked) return 0;                  /* the display task owns these buffers unless it is parked */
    size_t freed = 0;
    img_cache_flush();
    for (int i = 0; i < IMG_CACHE_ENTRIES; i++) {
        if (s_img_cache[i].data) { heap_caps_free(s_img_cache[i].data); s_img_cache[i].data = NULL; freed += LCD_WIDTH * LCD_HEIGHT * 2; }
    }
    for (int t = 0; t < LCD_COUNT; t++) {
        s_wl_prev_valid[t] = false;
        if (s_wl_prev_fb[t]) { heap_caps_free(s_wl_prev_fb[t]); s_wl_prev_fb[t] = NULL; freed += LCD_WIDTH * LCD_HEIGHT * 2; }
    }
    fr_cache_flush();
    return freed;
}

void display_resume_after_wait(void)
{
    bool resume = false;
    taskENTER_CRITICAL(&s_pause_mux);
    s_wait_active = false;   /* release the one-way park */
    /* display_show_wait() bypassed the refcount, so a plain display_unpause()
     * wouldn't resume (its guarded decrement no-ops from 0). Resume here iff
     * no display_pause_for_spi() caller still holds the refcount park; if one
     * does, its own display_unpause() does the resume now s_wait_active is
     * clear. Mutually exclusive with display_unpause() via the mux. */
    if (s_pause_refcount == 0) {
        s_park_req = false;
        s_parked   = false;
        resume = true;
    }
    taskEXIT_CRITICAL(&s_pause_mux);
    if (resume && s_display_task_handle) vTaskResume(s_display_task_handle);
    display_invalidate();
}

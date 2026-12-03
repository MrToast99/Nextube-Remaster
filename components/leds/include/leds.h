#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "config_mgr.h"
#ifdef __cplusplus
extern "C" {
#endif
void leds_init(void);
void leds_task_start(void);      /* start the FreeRTOS effect task */
void leds_set_color(int idx, uint8_t r, uint8_t g, uint8_t b);
void leds_set_all(uint8_t r, uint8_t g, uint8_t b);
void leds_set_brightness(uint8_t pct);
void leds_update(void);
void leds_effect_rainbow(void);
void leds_off(void);
/* Pause/resume RMT transmissions during audio playback.
 * WS2812 LEDs hold their last color without refresh, so visually
 * nothing changes.  Pausing stops RMT 10 MHz bursts and the resulting
 * current spikes on the 3.3 V rail from coupling into the DAC output. */
void leds_set_audio_active(bool active);
/* Weather lightning override: level 0 = none, 1–255 = flash a yellow-white
 * pulse at that intensity across all LEDs, pre-empting the accent mode.  Driven
 * by the WeatherLive thunderstorm effect when the "weather override" option is
 * enabled.  Setting 0 after a flash restores the configured accent. */
void leds_weather_flash(uint8_t level);
/* Cut the LED task's current wait short so a config change (e.g. the tubes
 * switched off) takes effect now instead of on its next tick. */
void leds_wake(void);
/* Brightness (0-100) the accent LEDs are actually lit at right now per the
 * config: 0 while the tubes are off with "LEDs follow display" on, otherwise
 * night-window dimming, 0 in Off mode (except Spectrum's custom glow, which
 * stays lit). Doesn't model WLED-synced brightness. Call with config_lock() held. */
uint8_t leds_effective_brightness(const nextube_config_t *cfg);
#ifdef __cplusplus
}
#endif

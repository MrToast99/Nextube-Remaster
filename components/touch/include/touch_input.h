#pragma once
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif
/* The first three are real pads.  TOUCH_MIDDLE_HOLD fires once when the middle
 * pad has been held ~0.8 s (after its normal TOUCH_MIDDLE tap event);
 * TOUCH_TIMER is a synthetic event from touch_input_post(). */
typedef enum { TOUCH_LEFT, TOUCH_MIDDLE, TOUCH_RIGHT, TOUCH_MIDDLE_HOLD, TOUCH_TIMER } touch_pad_id_t;
typedef void (*touch_callback_t)(touch_pad_id_t pad);
/* Queue a synthetic event so it runs on the touch handler task (safe from timers). */
void touch_input_post(touch_pad_id_t ev);
/* Combo callback: fired once when the LEFT and RIGHT pads are held together
 * for ~15 s.  Used to summon the WiFi setup AP on demand. */
typedef void (*touch_combo_callback_t)(void);
void touch_input_init(void);
void touch_input_register_callback(touch_callback_t cb);
void touch_input_register_combo_callback(touch_combo_callback_t cb);
#ifdef __cplusplus
}
#endif

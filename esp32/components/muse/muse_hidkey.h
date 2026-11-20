#pragma once

/* Local (2026-11-13): a Bluetooth LE keypad as the gadget's buttons (e.g. an
 * MK321BT, keys set to F17/F18/F19; muse_hidkey.c):
 *   F17  tap: sleep / wake            hold (0.3 s): talk, as the talk button
 *   F18  tap: stop the reply          hold (0.6 s): say the last reply again
 *   F19  tap: volume +10              hold (0.5 s): volume -10 every 0.4 s, not below 10
 * Asleep, an F18 / F19 tap only wakes; held, it wakes and its hold works. The paired keypad is kept in NVS and
 * reconnects by itself, only on the home Wi-Fi (presence.home): away from
 * home it isn't looked for at all.
 *
 * Serial commands (">keys..."):
 *   keys.scan             10 s scan; logs keyboards / HID devices heard
 *   keys.pair             pair the first HID device heard (pairing mode), keep it
 *   keys.pair=AA:BB:..    the same, for that address only
 *   keys=0 / keys=1       stop / resume using the saved keypad (kept)
 *   keys.forget           drop the saved keypad and its bond
 *   keys                  report */

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Loads the saved keypad and starts connecting if it's on. After BLE is set up. */
void muse_hidkey_init(void);

/* From the presence rounds' scans: an address heard (cheap; wakes the
 * reconnect when it's the saved keypad's). */
void muse_hidkey_heard(uint8_t type, const uint8_t val[6]);

const char *muse_hidkey_command(const char *sub, const char *v);

#ifdef __cplusplus
}
#endif

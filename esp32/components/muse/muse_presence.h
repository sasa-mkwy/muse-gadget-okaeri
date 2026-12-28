#pragma once

/* Local (2026-11-10): Muse says "welcome back" (okaeri) when the owner returns to
 * the room. While the gadget is on the home Wi-Fi, it listens for their phone's BLE
 * advertisements and judges by their strength (muse_presence_core.c); away
 * from home it doesn't listen at all. When they come back after a long
 * absence, a short spoken turn goes to Muse and its reply plays as usual.
 *
 * Serial commands (">presence..."):
 *   presence=1 / presence=0   turn it on or off (kept across reboots)
 *   presence.home=<SSID>      the home Wi-Fi; bare "presence.home=" clears it
 *   presence.name=<name>      who came back, in the note to Muse; bare: the build's
 *   presence.tz=<POSIX TZ>    for the quiet hours, such as JST-9; bare: the build's;
 *                             used from the next start
 *   presence.log=1 / 0        log every scan round (not kept)
 *   presence.greet            queue a greeting now, as if they just came back
 *   presence                  report */

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Loads the settings and starts listening if it's on. After muse_settings_init(). */
void muse_presence_init(void);

/* `sub`: the command after "presence" ("", ".home", ...); `v`: after the "=".
 * Returns the result text. */
const char *muse_presence_command(const char *sub, const char *v);

/* For the voice task: a greeting due now? Copies its message and takes it. */
bool muse_presence_take_greeting(char *out, size_t cap);
/* How it went: not delivered puts it back for a later try (a few at most). */
void muse_presence_greeting_done(bool delivered);

/* Local experiment: skip the scan rounds while another BLE user scans or
 * connects (muse_hidkey.c). Skipped rounds aren't counted. */
void muse_presence_pause(bool paused);

/* On the home Wi-Fi (presence.home), whether presence is on or not. False
 * when no home is set. The keypad reconnects only here (muse_hidkey.c). */
bool muse_presence_at_home(void);

#ifdef __cplusplus
}
#endif

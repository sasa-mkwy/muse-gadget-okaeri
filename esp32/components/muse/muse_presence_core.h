#pragma once

/* Local (2026-11-10): when the owner comes back to the room. Pure logic, no ESP-IDF,
 * so the host tests can run it. Fed once per scan round with the strongest
 * phone signal heard (an Android's 0xFCF1 advertisement from a non-resolvable
 * address), it says when to greet.
 *
 * Tuned for one particular room (2026-11-10, Xiaomi 15, 5 s rounds; adjust
 * MUSE_PC_STRONG_DBM / MUSE_PC_NEAR_DBM for yours): desk and the
 * inside of the door about -65..-70 dBm, the far side of the room about -75,
 * the hallway with the door shut about -80, the next room through the wall
 * -81..-89, downstairs nothing. */

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MUSE_PC_NO_SIGNAL  (-128)   /* nothing heard this round */
#define MUSE_PC_STRONG_DBM (-72)    /* at the desk or the door: in the room */
#define MUSE_PC_NEAR_DBM   (-80)    /* anywhere in the room, or just outside it */
#define MUSE_PC_WINDOW     6        /* rounds looked at for "in the room" (30 s) */
#define MUSE_PC_NEEDED     4        /* strong rounds of those that make it so */
#define MUSE_PC_AWAY_S     (2 * 60 * 60)   /* gone this long before a return counts */
#define MUSE_PC_ARRIVE_S   (10 * 60)       /* a return must reach the desk within this */
#define MUSE_PC_GONE_S     60              /* not near this long: left again */
#define MUSE_PC_OUT_S      (5 * 60)        /* off the home Wi-Fi this long: out together */

/* Chosen for one household (2026-11-10): at most 3 a day, none from 2:00 to 7:00. */
#define MUSE_PC_DAY_MAX    3
#define MUSE_PC_QUIET_FROM 2
#define MUSE_PC_QUIET_TO   7

typedef struct {
    int64_t last_near_s;   /* last round the owner was near, or the gadget wasn't home */
    int64_t back_s;        /* when a long absence ended, while awaiting the desk; 0 = none */
    int64_t away_s;        /* how long that absence was */
    uint8_t strong;        /* the last MUSE_PC_WINDOW rounds, 1 bit each: strong */
    int64_t off_home_s;    /* since when off the home Wi-Fi; 0 = on it */
    int64_t greeted_s[MUSE_PC_DAY_MAX];   /* the latest greetings, oldest first; 0 = none */
} muse_pc_t;

/* Starts as if the owner were here, so a reboot doesn't greet. */
void muse_pc_init(muse_pc_t *pc, int64_t now_s);

/*
 * One scan round. `home`: the gadget is on the home Wi-Fi (away from it the
 * gadget is out with its owner, so nothing counts as an absence). `best_dbm`: the
 * strongest phone signal heard, or MUSE_PC_NO_SIGNAL. Returns how long the owner
 * was away (seconds, > 0) when this round makes it a return to greet, else 0.
 */
int64_t muse_pc_round(muse_pc_t *pc, int64_t now_s, bool home, int best_dbm);

/* A return muse_pc_round() reported: may Muse greet it? No in the quiet hours
 * (`local_hour` 0-23, or -1 when the clock isn't set: then the hours aren't
 * checked) or past MUSE_PC_DAY_MAX in the last 24 hours. Yes counts it. */
bool muse_pc_may_greet(muse_pc_t *pc, int64_t now_s, int local_hour);

#ifdef __cplusplus
}
#endif

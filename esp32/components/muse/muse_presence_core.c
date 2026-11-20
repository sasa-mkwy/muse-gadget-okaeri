/* Local (2026-11-10): see muse_presence_core.h. */

#include "muse_presence_core.h"

void muse_pc_init(muse_pc_t *pc, int64_t now_s)
{
    pc->last_near_s = now_s;
    pc->back_s = 0;
    pc->away_s = 0;
    pc->strong = 0;
    pc->off_home_s = 0;
    for (int i = 0; i < MUSE_PC_DAY_MAX; i++) {
        pc->greeted_s[i] = 0;
    }
}

bool muse_pc_may_greet(muse_pc_t *pc, int64_t now_s, int local_hour)
{
    if (local_hour >= MUSE_PC_QUIET_FROM && local_hour < MUSE_PC_QUIET_TO) {
        return false;
    }
    if (pc->greeted_s[0] && now_s - pc->greeted_s[0] < 24 * 60 * 60) {
        return false;   /* the oldest of the last MUSE_PC_DAY_MAX is within a day */
    }
    for (int i = 0; i + 1 < MUSE_PC_DAY_MAX; i++) {
        pc->greeted_s[i] = pc->greeted_s[i + 1];
    }
    pc->greeted_s[MUSE_PC_DAY_MAX - 1] = now_s;
    return true;
}

static int popcount8(uint8_t v)
{
    int n = 0;
    for (; v; v &= v - 1) {
        n++;
    }
    return n;
}

int64_t muse_pc_round(muse_pc_t *pc, int64_t now_s, bool home, int best_dbm)
{
    const uint8_t mask = (1u << MUSE_PC_WINDOW) - 1;
    if (!home) {
        /* Off the home Wi-Fi for a while: out together, so coming home isn't a
         * return to the room. A short drop (the router restarting) is ignored. */
        if (!pc->off_home_s) {
            pc->off_home_s = now_s;
        }
        if (now_s - pc->off_home_s >= MUSE_PC_OUT_S) {
            pc->last_near_s = now_s;
            pc->back_s = 0;
            pc->strong = 0;
        }
        return 0;
    }
    pc->off_home_s = 0;
    if (best_dbm >= MUSE_PC_NEAR_DBM) {
        if (!pc->back_s && now_s - pc->last_near_s >= MUSE_PC_AWAY_S) {
            pc->back_s = now_s;
            pc->away_s = now_s - pc->last_near_s;
        }
        pc->last_near_s = now_s;
    }
    pc->strong = (uint8_t)(((pc->strong << 1) | (best_dbm >= MUSE_PC_STRONG_DBM)) & mask);
    if (pc->back_s && now_s - pc->back_s > MUSE_PC_ARRIVE_S) {
        if (now_s - pc->last_near_s > MUSE_PC_GONE_S) {
            /* Came by and left (the hallway, say): no greeting, and the
             * absence goes on as if it hadn't happened. */
            pc->last_near_s = pc->back_s - pc->away_s;
        }
        /* Otherwise they've been in the room all along, away from the desk:
         * back, but too long ago to greet now. */
        pc->back_s = 0;
    }
    if (pc->back_s && popcount8(pc->strong) >= MUSE_PC_NEEDED) {
        int64_t away = pc->away_s;
        pc->back_s = 0;
        return away > 0 ? away : 1;
    }
    return 0;
}

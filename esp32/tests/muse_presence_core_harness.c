/* Local (2026-11-10): feeds muse_presence_core rounds from stdin, one per line
 * ("<seconds> <home 0|1> <dBm or none>"), and prints each round's result. */

#include <stdio.h>
#include <string.h>

#include "muse_presence_core.h"

int main(void)
{
    muse_pc_t pc;
    char line[128];
    int first = 1;
    while (fgets(line, sizeof(line), stdin)) {
        long long t;
        int home;
        char sig[16];
        int hour;
        if (sscanf(line, "G %lld %d", &t, &hour) == 2) {   /* may_greet at t, local hour */
            if (first) {
                muse_pc_init(&pc, t);
                first = 0;
            }
            printf("%d\n", muse_pc_may_greet(&pc, t, hour));
            continue;
        }
        if (sscanf(line, "%lld %d %15s", &t, &home, sig) != 3) {
            continue;
        }
        if (first) {
            muse_pc_init(&pc, t);
            first = 0;
        }
        int dbm = strcmp(sig, "none") ? 0 : MUSE_PC_NO_SIGNAL;
        if (dbm != MUSE_PC_NO_SIGNAL) {
            sscanf(sig, "%d", &dbm);
        }
        printf("%lld\n", (long long)muse_pc_round(&pc, t, home, dbm));
    }
    return 0;
}

/* SPDX-License-Identifier: MIT
 *
 * Cross-platform determinism check: drives all three checkers with a fixed
 * pseudo-random trace (generated with integer PRNG + basic arithmetic only)
 * and hashes every output bit pattern. A second trace runs mc_rate with the
 * reorder window on and is hashed separately, so EXPECTED_HASH still shows
 * that the default behaviour is unchanged. The expected hashes were
 * recorded on macOS arm64 (Apple clang); CI verifies them on Linux x86-64
 * (gcc, clang), macOS and Windows (MSVC). Built with -ffp-contract=off on
 * GCC/Clang.
 */
#include "movecheck/movecheck.h"
#include "mc_test.h"
#include "mc_prng.h"

#include <string.h>

#define EXPECTED_HASH 0xe1b526cc8fc8a732ull
#define EXPECTED_REORDER_HASH 0x7c8e3c4501e9de7cull

static uint64_t g_hash = 0xcbf29ce484222325ull;

static void mix_u64(uint64_t x)
{
    int i;
    for (i = 0; i < 8; i++) {
        g_hash ^= (x >> (8 * i)) & 0xffu;
        g_hash *= 0x100000001b3ull;
    }
}

static void mix_result(const mc_result *r)
{
    uint64_t bits;
    memcpy(&bits, &r->score, sizeof bits);
    mix_u64((uint64_t)r->verdict);
    mix_u64(r->reasons);
    mix_u64(bits);
}

static double flat_ground(void *user, const double pos[3])
{
    (void)user;
    return pos[2];
}

static void mix_double(double d)
{
    uint64_t b;
    memcpy(&b, &d, sizeof b);
    mix_u64(b);
}

/* mc_rate with the reorder window: shots (legal cadence with noise, pauses,
   a rapid-fire phase) go through a 4-slot buffer that delivers a random
   one, so some arrive late, some beyond the window, and the history
   overflows many times. */
static void reorder_trace(void)
{
    mc_prng rng;
    mc_rate_config rc;
    mc_rate_state rs;
    double pending[4], shot = 100.0;
    int n_pending = 0, i;
    uint32_t k;

    g_hash = 0xcbf29ce484222325ull;
    mc_prng_seed(&rng, 20261221u);
    mc_rate_config_default(&rc);
    rc.reorder_window = 0.5;
    mc_rate_init(&rs, &rc);
    for (i = 0; i < 20000 || n_pending > 0; i++) {
        mc_result r;
        if (i < 20000) {
            shot += ((i > 8000 && i < 9000) ? 0.06 : 0.1) + 0.01 * mc_prng_unit(&rng);
            if (mc_prng_unit(&rng) < 0.05) shot += mc_prng_unit(&rng); /* pause */
            pending[n_pending++] = shot;
            if (n_pending < 4 && mc_prng_unit(&rng) < 0.7) continue;
        }
        k = (uint32_t)(mc_prng_next(&rng) % (uint64_t)n_pending);
        mc_rate_update(&rs, &rc, pending[k], &r);
        pending[k] = pending[--n_pending];
        mix_result(&r);
    }
    mix_double(rs.tat);
    mix_double(rs.debt);
    mix_double(rs.recent_tat);
    for (k = 0; k < rs.recent_count; k++) mix_double(rs.recent[k]);
    mix_u64(rs.recent_count);
    mix_u64(rs.reordered);
    mix_u64(rs.rejected);
    printf("reorder window hash: 0x%016llx\n", (unsigned long long)g_hash);
    printf("counters: events=%llu reordered=%llu rejected=%llu\n",
           (unsigned long long)rs.events, (unsigned long long)rs.reordered,
           (unsigned long long)rs.rejected);
    CHECK(rs.reordered > 0);
    CHECK(rs.reasons_seen & MC_REASON_RATE);
    CHECK(rs.reasons_seen & MC_REASON_STALE);
    CHECK(rs.recent_count == MC_RATE_HISTORY);
    CHECK(g_hash == EXPECTED_REORDER_HASH);
}

int main(void)
{
    mc_prng rng;
    mc_clock_config cc;
    mc_move_config mcf;
    mc_rate_config rc;
    mc_clock_state cs;
    mc_move_state ms;
    mc_rate_state rs;
    double pos[3] = {100.0, -50.0, 0.0}, vz = 0.0, server = 10.0, shot = 0.0;
    int i;

    mc_prng_seed(&rng, 20261211u);
    mc_clock_config_default(&cc);
    mc_move_config_default(&mcf);
    mcf.states[0].max_accel = 30.0;
    mcf.hooks.ground_distance = flat_ground;
    mc_rate_config_default(&rc);
    mc_clock_init(&cs, &cc);
    mc_move_init(&ms, &mcf);
    mc_rate_init(&rs, &rc);

    for (i = 0; i < 20000; i++) {
        const double t = i / 60.0;
        /* cheat phase in the middle of the trace exercises all branches */
        const double rate = (i > 8000 && i < 9000) ? 1.25 : 1.0;
        const double speed = (i > 12000 && i < 13000) ? 8.0 : 5.5;
        mc_result r;
        mc_move_sample s;
        double d = 0.03 + 0.12 * mc_prng_unit(&rng);
        double nserver = 10.0 + t + d;
        if (nserver > server) server = nserver;

        mc_clock_update(&cs, &cc, rate * t, server, &r);
        mix_result(&r);

        pos[0] += speed * (1.0 / 60.0) * (mc_prng_unit(&rng) - 0.2);
        pos[1] += speed * (1.0 / 60.0) * (mc_prng_unit(&rng) - 0.5);
        if (pos[2] <= 0.0 && mc_prng_unit(&rng) < 0.01) vz = 5.0;
        if (pos[2] > 0.0 || vz > 0.0) {
            pos[2] += vz * (1.0 / 60.0);
            vz -= 9.81 / 60.0;
            if (pos[2] < 0.0) pos[2] = 0.0, vz = 0.0;
        }
        if (i % 3000 == 2999) pos[0] += 25.0; /* teleport */
        memset(&s, 0, sizeof s);
        s.client_time = t;
        s.server_time = server;
        memcpy(s.pos, pos, sizeof pos);
        mc_move_update(&ms, &mcf, &s, &r);
        mix_result(&r);

        if (mc_prng_unit(&rng) < 0.2) {
            shot += 0.07 + 0.06 * mc_prng_unit(&rng);
            mc_rate_update(&rs, &rc, shot, &r);
            mix_result(&r);
        }
    }
    {
        uint64_t b;
        memcpy(&b, &cs.credit, sizeof b);
        mix_u64(b);
        memcpy(&b, &cs.rate, sizeof b);
        mix_u64(b);
        memcpy(&b, &ms.penalty_debt, sizeof b);
        mix_u64(b);
        memcpy(&b, &rs.tat, sizeof b);
        mix_u64(b);
    }
    printf("determinism hash: 0x%016llx\n", (unsigned long long)g_hash);
    printf("counters: clock_stale=%llu move_teleports=%llu rate_rejected=%llu\n",
           (unsigned long long)cs.stale, (unsigned long long)ms.teleports,
           (unsigned long long)rs.rejected);
    CHECK(ms.teleports > 0);
    CHECK(rs.rejected > 0);
    CHECK(cs.reasons_seen & MC_REASON_CLOCK_AHEAD);
    CHECK(g_hash == EXPECTED_HASH);
    reorder_trace();
    mc_test_cases = 2;
    TEST_MAIN_END();
}

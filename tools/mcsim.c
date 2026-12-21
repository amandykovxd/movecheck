/* SPDX-License-Identifier: MIT
 *
 * mcsim - seeded evaluation simulator for movecheck.
 *
 * Generates synthetic player sessions (honest players and cheaters) over
 * synthetic network profiles, delivers their packets to the checkers in
 * server arrival order, and prints false positive rate, detection rate and
 * time to detect as Markdown tables.
 *
 * The traces are synthetic. The network profiles are plausible parameter
 * choices, not fitted to real traffic; treat the output as a regression
 * and sanity tool, not as a prediction for a particular game.
 *
 *   mcsim [--sessions N] [--cheaters M] [--duration S] [--seed X]
 */
#include "movecheck/movecheck.h"
#include "mc_prng.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TICK (1.0 / 60.0)

/* ------------------------------------------------------------------------ */
/* Network model                                                            */
/* ------------------------------------------------------------------------ */

typedef struct net_profile {
    const char *name;
    double base_lo, base_hi;   /* per-player one-way base delay, s */
    double jitter_mean;        /* exponential jitter mean, s */
    double tail_p;             /* probability of an extra Pareto delay */
    double tail_xm, tail_alpha;
    double ge_p_gb, ge_p_bg;   /* Gilbert-Elliott transition probabilities */
    double ge_loss_bad;        /* loss probability in the bad state */
    double dup_p;              /* duplicate probability */
    double spikes_per_min;     /* lag spikes: packets held, released at end */
    double spike_lo, spike_hi; /* spike length, s */
} net_profile;

static const net_profile g_profiles[] = {
    {"LAN", 0.001, 0.005, 0.0005, 0.001, 0.005, 2.5, 0.0002, 0.5, 0.5, 0.0005, 0.0, 0.0, 0.0},
    {"good", 0.015, 0.050, 0.003, 0.005, 0.020, 2.0, 0.002, 0.3, 0.5, 0.001, 0.2, 0.05, 0.2},
    {"typical", 0.030, 0.100, 0.008, 0.010, 0.040, 2.0, 0.01, 0.25, 0.6, 0.002, 1.0, 0.1, 0.4},
    {"poor", 0.080, 0.250, 0.020, 0.030, 0.080, 1.5, 0.03, 0.2, 0.7, 0.005, 3.0, 0.2, 0.8},
};
#define N_PROFILES ((int)(sizeof g_profiles / sizeof g_profiles[0]))

#define MAX_SPIKES 64
#define MAX_TAIL_DELAY 1.0

typedef struct net_state {
    const net_profile *p;
    double base;
    int bad; /* Gilbert-Elliott state */
    int n_spikes;
    double spike_start[MAX_SPIKES];
    double spike_end[MAX_SPIKES];
} net_state;

static double rnd_exp(mc_prng *r, double mean)
{
    return -mean * log(1.0 - mc_prng_unit(r));
}

static void net_init(net_state *n, const net_profile *p, mc_prng *r, double duration)
{
    double t = 0.0;
    memset(n, 0, sizeof *n);
    n->p = p;
    n->base = mc_prng_range(r, p->base_lo, p->base_hi);
    if (p->spikes_per_min <= 0.0) return;
    for (;;) {
        t += rnd_exp(r, 60.0 / p->spikes_per_min);
        if (t >= duration || n->n_spikes >= MAX_SPIKES) break;
        n->spike_start[n->n_spikes] = t;
        n->spike_end[n->n_spikes] = t + mc_prng_range(r, p->spike_lo, p->spike_hi);
        n->n_spikes++;
    }
}

/* One-way delay of a packet sent at real time `send`, before spikes. */
static double net_delay(const net_state *n, mc_prng *r)
{
    const net_profile *p = n->p;
    double d = n->base + rnd_exp(r, p->jitter_mean);
    if (mc_prng_unit(r) < p->tail_p) {
        double extra = p->tail_xm * pow(1.0 - mc_prng_unit(r), -1.0 / p->tail_alpha);
        d += extra < MAX_TAIL_DELAY ? extra : MAX_TAIL_DELAY;
    }
    return d;
}

/* Arrival time, applying lag spikes (hold and release in a burst). */
static double net_arrival(const net_state *n, mc_prng *r, double send)
{
    double a = send + net_delay(n, r);
    int i;
    for (i = 0; i < n->n_spikes; i++) {
        if (send >= n->spike_start[i] && send < n->spike_end[i]) {
            double release = n->spike_end[i] + n->base + rnd_exp(r, 0.001);
            if (release > a) a = release;
        }
    }
    return a;
}

/* Gilbert-Elliott: advance the channel state, return nonzero if lost. */
static int net_lost(net_state *n, mc_prng *r)
{
    if (n->bad) {
        if (mc_prng_unit(r) < n->p->ge_p_bg) n->bad = 0;
    } else {
        if (mc_prng_unit(r) < n->p->ge_p_gb) n->bad = 1;
    }
    return n->bad && mc_prng_unit(r) < n->p->ge_loss_bad;
}

/* ------------------------------------------------------------------------ */
/* Sessions                                                                 */
/* ------------------------------------------------------------------------ */

typedef enum cheat_kind {
    CHEAT_NONE,
    CHEAT_CLOCK,    /* client clock and send rate run at factor */
    CHEAT_SPEED,    /* movement speed multiplied by factor */
    CHEAT_TELEPORT, /* one step of 3..30 units at onset */
    CHEAT_FLY,      /* rise to 3..6 units and hover */
    CHEAT_FIRE      /* fire interval divided by factor */
} cheat_kind;

typedef struct cheat {
    cheat_kind kind;
    double factor;
    const char *label;
} cheat;

static const cheat g_cheats[] = {
    {CHEAT_CLOCK, 1.1, "clock 1.1x"},
    {CHEAT_CLOCK, 1.3, "clock 1.3x"},
    {CHEAT_CLOCK, 2.0, "clock 2x"},
    {CHEAT_SPEED, 1.1, "speed 1.1x"},
    {CHEAT_SPEED, 1.3, "speed 1.3x"},
    {CHEAT_TELEPORT, 1.0, "teleport"},
    {CHEAT_FLY, 1.0, "fly/hover"},
    {CHEAT_FIRE, 1.1, "fire 1.1x"},
    {CHEAT_FIRE, 1.3, "fire 1.3x"},
    {CHEAT_FIRE, 1.5, "fire 1.5x"},
    {CHEAT_FIRE, 2.0, "fire 2x"},
};
#define N_CHEATS ((int)(sizeof g_cheats / sizeof g_cheats[0]))

enum { EV_TICK, EV_SHOT };

typedef struct event {
    double arrive;
    double send;        /* real time the client sent it */
    double client_time; /* client clock at send */
    double pos[3];
    uint32_t seq;       /* tie-breaker for a deterministic order */
    int kind;
} event;

typedef struct trace {
    event *ev;
    size_t n, cap;
    double onset; /* real time the cheat starts; +inf for honest */
} trace;

static void push(trace *t, const event *e)
{
    if (t->n == t->cap) {
        size_t nc = t->cap ? t->cap * 2 : 4096;
        event *ne = (event *)realloc(t->ev, nc * sizeof *ne);
        if (!ne) {
            fprintf(stderr, "mcsim: out of memory\n");
            exit(EXIT_FAILURE);
        }
        t->ev = ne;
        t->cap = nc;
    }
    t->ev[t->n++] = *e;
}

static int by_arrival(const void *a, const void *b)
{
    const event *x = (const event *)a, *y = (const event *)b;
    if (x->arrive < y->arrive) return -1;
    if (x->arrive > y->arrive) return 1;
    return x->seq < y->seq ? -1 : (x->seq > y->seq ? 1 : 0);
}

#define MAX_SPEED 6.0
#define FIRE_INTERVAL 0.1 /* 600 RPM */
#define JUMP_V0 6.0
#define GRAVITY 20.0

/* Generates one session into t. The client runs a 60 Hz simulation on its
   own clock and sends one packet (client time + position) per tick; shots
   are sent as separate reliable messages (a lost one is retransmitted one
   RTT later). */
static void gen_session(trace *t, mc_prng *r, const net_profile *prof, const cheat *ch,
                        double duration)
{
    net_state net;
    const double drift = mc_prng_range(r, -0.002, 0.002);
    const double offset = mc_prng_range(r, 0.0, 1e4);
    double real = 0.0, ct = offset;
    double pos[3] = {0.0, 0.0, 0.0}, dir = 0.0, speed = 0.0, seg_end = 0.0;
    double vz = 0.0, next_jump, fly_h = 0.0;
    double burst_end = -1.0, next_burst, next_shot = 0.0;
    int airborne = 0, teleported = 0;
    uint32_t seq = 0;

    t->n = 0;
    t->onset = ch ? mc_prng_range(r, 20.0, duration * 0.5) : INFINITY;
    net_init(&net, prof, r, duration * 2.5);
    next_jump = rnd_exp(r, 6.0);
    next_burst = rnd_exp(r, 2.0);
    if (ch && ch->kind == CHEAT_FLY) fly_h = mc_prng_range(r, 3.0, 6.0);

    while (real < duration) {
        const int active = real >= t->onset;
        const double clock_k = (active && ch->kind == CHEAT_CLOCK) ? ch->factor : 1.0;
        const double speed_k = (active && ch->kind == CHEAT_SPEED) ? ch->factor : 1.0;
        const double fire_k = (active && ch->kind == CHEAT_FIRE) ? ch->factor : 1.0;
        event e;

        /* Movement intent: segments of 1-4 s; mostly full speed. */
        if (ct >= seg_end) {
            double u = mc_prng_unit(r);
            seg_end = ct + mc_prng_range(r, 1.0, 4.0);
            dir = mc_prng_range(r, 0.0, 6.283185307179586);
            speed = u < 0.7 ? MAX_SPEED : (u < 0.9 ? MAX_SPEED * mc_prng_range(r, 0.3, 1.0) : 0.0);
        }
        pos[0] += cos(dir) * speed * speed_k * TICK;
        pos[1] += sin(dir) * speed * speed_k * TICK;

        if (active && ch->kind == CHEAT_TELEPORT && !teleported) {
            double d = mc_prng_range(r, 3.0, 30.0), a = mc_prng_range(r, 0.0, 6.283185307179586);
            pos[0] += cos(a) * d;
            pos[1] += sin(a) * d;
            teleported = 1;
        }

        if (active && ch->kind == CHEAT_FLY) {
            pos[2] = pos[2] + 5.0 * TICK < fly_h ? pos[2] + 5.0 * TICK : fly_h;
        } else {
            if (!airborne && ct - offset >= next_jump) {
                airborne = 1;
                vz = JUMP_V0;
            }
            if (airborne) {
                pos[2] += vz * TICK - 0.5 * GRAVITY * TICK * TICK;
                vz -= GRAVITY * TICK;
                if (pos[2] <= 0.0) {
                    pos[2] = 0.0;
                    airborne = 0;
                    next_jump = ct - offset + rnd_exp(r, 6.0);
                }
            }
        }

        /* Tick packet. */
        memset(&e, 0, sizeof e);
        e.kind = EV_TICK;
        e.send = real;
        e.client_time = ct;
        memcpy(e.pos, pos, sizeof pos);
        if (!net_lost(&net, r)) {
            e.arrive = net_arrival(&net, r, real);
            e.seq = seq++;
            push(t, &e);
        }
        if (mc_prng_unit(r) < prof->dup_p) {
            e.arrive = net_arrival(&net, r, real);
            e.seq = seq++;
            push(t, &e);
        }

        /* Trigger held in bursts of 0.3-3 s, 1-5 s apart (client time). */
        if (ct - offset >= next_burst && burst_end < 0.0) {
            burst_end = ct + mc_prng_range(r, 0.3, 3.0);
        }
        if (burst_end >= 0.0 && ct >= burst_end) {
            burst_end = -1.0;
            next_burst = ct - offset + mc_prng_range(r, 1.0, 5.0);
        }
        /* Shots carry their own timestamp, not the tick's: the weapon fires
           once the interval has passed plus up to one 144 Hz render frame. */
        while (burst_end >= 0.0) {
            double shot = next_shot > ct ? next_shot : ct, send;
            if (shot >= ct + TICK) break;
            next_shot = shot + FIRE_INTERVAL / fire_k + mc_prng_range(r, 0.0, 1.0 / 144.0);
            send = real + (shot - ct) / ((1.0 + drift) * clock_k);
            memset(&e, 0, sizeof e);
            e.kind = EV_SHOT;
            e.send = send;
            e.client_time = shot;
            while (net_lost(&net, r)) send += 2.0 * net.base + 0.03;
            e.arrive = net_arrival(&net, r, send);
            e.seq = seq++;
            push(t, &e);
        }

        real += TICK / ((1.0 + drift) * clock_k);
        ct += TICK;
    }
    qsort(t->ev, t->n, sizeof *t->ev, by_arrival);
}

/* ------------------------------------------------------------------------ */
/* Checker configurations under test                                        */
/* ------------------------------------------------------------------------ */

static const double g_caps[] = {0.25, 0.5, 1.0};
#define N_CAPS 3
static const double g_rate_tols[] = {0.02, 0.05, 0.1};
#define N_TOLS 3
/* mc_rate timing modes, each run with every tolerance: client timestamps
   without and with a reorder window, and server receive time. */
enum { RATE_CLIENT, RATE_CLIENT_WINDOW, RATE_SERVER, N_RATE_MODES };
#define REORDER_WINDOW 1.0
/* Reorder window sweep: client timestamps, first tolerance. */
static const double g_windows[] = {0.25, 0.5, 1.0, 2.0};
#define N_WINDOWS 4
/* Index k < N_RATE_MODES * N_TOLS is [mode][tol]; the sweep follows. */
#define N_RATE (N_RATE_MODES * N_TOLS + N_WINDOWS)
#define RATE_SWEEP0 (N_RATE_MODES * N_TOLS)

static double flat_ground(void *user, const double pos[3])
{
    (void)user;
    return pos[2] >= 0.0 ? pos[2] : 0.0;
}

typedef struct run_out {
    /* first VIOLATION: any time, and for packets sent at or after onset;
       arrival time, or -1 */
    double clock_any[N_CAPS], clock_post[N_CAPS];
    double move_any, move_post;
    double rate_any[N_RATE], rate_post[N_RATE];
    long shots, shots_rejected[N_RATE], shots_stale[N_RATE];
} run_out;

static void note(double *any, double *post, mc_verdict v, const event *e, double onset)
{
    if (v != MC_VERDICT_VIOLATION) return;
    if (*any < 0.0) *any = e->arrive;
    if (*post < 0.0 && e->send >= onset) *post = e->arrive;
}

static void run_checkers(const trace *t, run_out *o)
{
    mc_clock_config cc[N_CAPS];
    mc_clock_state cs[N_CAPS];
    mc_move_config mv;
    mc_move_state ms;
    mc_rate_config rc[N_RATE];
    mc_rate_state rs[N_RATE];
    size_t i;
    int k;

    memset(o, 0, sizeof *o);
    for (k = 0; k < N_CAPS; k++) {
        mc_clock_config_default(&cc[k]);
        cc[k].credit_cap = g_caps[k];
        mc_clock_init(&cs[k], &cc[k]);
        o->clock_any[k] = o->clock_post[k] = -1.0;
    }
    mc_move_config_default(&mv);
    mv.hooks.ground_distance = flat_ground;
    mc_move_init(&ms, &mv);
    o->move_any = o->move_post = -1.0;
    for (k = 0; k < N_RATE; k++) {
        mc_rate_config_default(&rc[k]);
        rc[k].min_interval = FIRE_INTERVAL;
        if (k < RATE_SWEEP0) {
            rc[k].tolerance = g_rate_tols[k % N_TOLS];
            if (k / N_TOLS == RATE_CLIENT_WINDOW) rc[k].reorder_window = REORDER_WINDOW;
        } else {
            rc[k].tolerance = g_rate_tols[0];
            rc[k].reorder_window = g_windows[k - RATE_SWEEP0];
        }
        mc_rate_init(&rs[k], &rc[k]);
        o->rate_any[k] = o->rate_post[k] = -1.0;
    }

    for (i = 0; i < t->n; i++) {
        const event *e = &t->ev[i];
        mc_result r;
        if (e->kind == EV_TICK) {
            mc_move_sample s;
            for (k = 0; k < N_CAPS; k++) {
                mc_clock_update(&cs[k], &cc[k], e->client_time, e->arrive, &r);
                note(&o->clock_any[k], &o->clock_post[k], r.verdict, e, t->onset);
            }
            memset(&s, 0, sizeof s);
            s.client_time = e->client_time;
            s.server_time = e->arrive;
            memcpy(s.pos, e->pos, sizeof s.pos);
            mc_move_update(&ms, &mv, &s, &r);
            note(&o->move_any, &o->move_post, r.verdict, e, t->onset);
        } else {
            o->shots++;
            for (k = 0; k < N_RATE; k++) {
                const int server = k < RATE_SWEEP0 && k / N_TOLS == RATE_SERVER;
                mc_rate_update(&rs[k], &rc[k], server ? e->arrive : e->client_time, &r);
                if (r.reasons & MC_RATE_REJECT_MASK) o->shots_rejected[k]++;
                if (r.reasons & MC_REASON_STALE) o->shots_stale[k]++;
                note(&o->rate_any[k], &o->rate_post[k], r.verdict, e, t->onset);
            }
        }
    }
}

/* ------------------------------------------------------------------------ */
/* Statistics and output                                                    */
/* ------------------------------------------------------------------------ */

typedef struct detect_stat {
    long n, detected;
    double *ttd; /* n entries */
} detect_stat;

static int cmp_double(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : (x > y ? 1 : 0);
}

static double quantile(double *v, long n, double q)
{
    long idx;
    if (n <= 0) return NAN;
    qsort(v, (size_t)n, sizeof *v, cmp_double);
    idx = (long)ceil(q * (double)n) - 1;
    if (idx < 0) idx = 0;
    if (idx >= n) idx = n - 1;
    return v[idx];
}

static void fmt_fpr(char *buf, size_t len, long hits, long n)
{
    if (hits == 0)
        snprintf(buf, len, "0 (<%.2g%%)", 100.0 * (1.0 - pow(0.05, 1.0 / (double)n)));
    else
        snprintf(buf, len, "%.2f%%", 100.0 * (double)hits / (double)n);
}

static void fmt_detect(char *buf, size_t len, detect_stat *d)
{
    double rate = 100.0 * (double)d->detected / (double)d->n;
    if (d->detected == 0) {
        snprintf(buf, len, "%.0f%%", rate);
        return;
    }
    snprintf(buf, len, "%.1f%%, %.2f / %.2f s", rate, quantile(d->ttd, d->detected, 0.5),
             quantile(d->ttd, d->detected, 0.95));
}

static void add_detect(detect_stat *d, double post, double onset)
{
    if (post >= 0.0) d->ttd[d->detected++] = post - onset;
}

typedef struct honest_stat {
    long n;
    long clock_fp[N_CAPS], move_fp, rate_fp[N_RATE];
    long shots, shots_rejected[N_RATE], shots_stale[N_RATE];
} honest_stat;

static void usage(void)
{
    fprintf(stderr, "usage: mcsim [--sessions N] [--cheaters M] [--duration S] [--seed X]\n");
    exit(2);
}

int main(int argc, char **argv)
{
    long sessions = 2000, cheaters = 500;
    double duration = 120.0;
    unsigned long long seed = 1;
    int a, p, c, k;
    trace t;
    static honest_stat hs[N_PROFILES];
    static detect_stat clock_d[N_PROFILES][N_CHEATS][N_CAPS];
    static detect_stat move_d[N_PROFILES][N_CHEATS];
    static detect_stat rate_d[N_PROFILES][N_CHEATS][N_RATE];
    char b1[64];

    for (a = 1; a < argc; a++) {
        if (a + 1 >= argc) usage();
        if (strcmp(argv[a], "--sessions") == 0) sessions = strtol(argv[++a], NULL, 10);
        else if (strcmp(argv[a], "--cheaters") == 0) cheaters = strtol(argv[++a], NULL, 10);
        else if (strcmp(argv[a], "--duration") == 0) duration = strtod(argv[++a], NULL);
        else if (strcmp(argv[a], "--seed") == 0) seed = strtoull(argv[++a], NULL, 10);
        else usage();
    }
    if (sessions < 1 || cheaters < 1 || !(duration >= 45.0) || duration > 3600.0) usage();

    memset(&t, 0, sizeof t);
    memset(hs, 0, sizeof hs);

    for (p = 0; p < N_PROFILES; p++) {
        mc_prng r;
        long s;
        run_out o;
        mc_prng_seed(&r, (uint64_t)seed * 1000003u + (uint64_t)p);
        hs[p].n = sessions;
        for (s = 0; s < sessions; s++) {
            gen_session(&t, &r, &g_profiles[p], NULL, duration);
            run_checkers(&t, &o);
            for (k = 0; k < N_CAPS; k++) hs[p].clock_fp[k] += o.clock_any[k] >= 0.0;
            hs[p].move_fp += o.move_any >= 0.0;
            hs[p].shots += o.shots;
            for (k = 0; k < N_RATE; k++) {
                hs[p].rate_fp[k] += o.rate_any[k] >= 0.0;
                hs[p].shots_rejected[k] += o.shots_rejected[k];
                hs[p].shots_stale[k] += o.shots_stale[k];
            }
        }
        for (c = 0; c < N_CHEATS; c++) {
            mc_prng_seed(&r, (uint64_t)seed * 1000003u + 7919u * (uint64_t)(c + 1) + (uint64_t)p);
            for (k = 0; k < N_CAPS; k++) {
                clock_d[p][c][k].n = cheaters;
                clock_d[p][c][k].ttd = (double *)calloc((size_t)cheaters, sizeof(double));
            }
            move_d[p][c].n = cheaters;
            move_d[p][c].ttd = (double *)calloc((size_t)cheaters, sizeof(double));
            for (k = 0; k < N_RATE; k++) {
                rate_d[p][c][k].n = cheaters;
                rate_d[p][c][k].ttd = (double *)calloc((size_t)cheaters, sizeof(double));
            }
            for (s = 0; s < cheaters; s++) {
                gen_session(&t, &r, &g_profiles[p], &g_cheats[c], duration);
                run_checkers(&t, &o);
                for (k = 0; k < N_CAPS; k++) add_detect(&clock_d[p][c][k], o.clock_post[k], t.onset);
                add_detect(&move_d[p][c], o.move_post, t.onset);
                for (k = 0; k < N_RATE; k++) add_detect(&rate_d[p][c][k], o.rate_post[k], t.onset);
            }
        }
    }

    printf("# mcsim results\n\n");
    printf("movecheck %s, seed %llu, %ld honest and %ld cheating sessions per profile and "
           "cheat, %.0f s each, cheat onset uniform in [20, %.0f] s.\n"
           "Detection cells: detection rate, median / p95 time to detect.\n\n",
           mc_version(), seed, sessions, cheaters, duration, duration * 0.5);

    printf("## Network profiles\n\n");
    printf("| profile | base delay | jitter mean | tail p / xm | avg loss | dup | spikes/min, length |\n");
    printf("|---|---|---|---|---|---|---|\n");
    for (p = 0; p < N_PROFILES; p++) {
        const net_profile *n = &g_profiles[p];
        double loss = n->ge_p_gb / (n->ge_p_gb + n->ge_p_bg) * n->ge_loss_bad;
        printf("| %s | %.0f-%.0f ms | %.1f ms | %.3g / %.0f ms | %.2f%% | %.2f%% | %.1f, %.0f-%.0f ms |\n",
               n->name, 1e3 * n->base_lo, 1e3 * n->base_hi, 1e3 * n->jitter_mean, n->tail_p,
               1e3 * n->tail_xm, 100.0 * loss, 100.0 * n->dup_p, n->spikes_per_min,
               1e3 * n->spike_lo, 1e3 * n->spike_hi);
    }

    printf("\n## mc_clock (drift_tolerance 0.01)\n\n");
    printf("| profile | credit_cap | honest FPR | clock 1.1x | clock 1.3x | clock 2x |\n");
    printf("|---|---|---|---|---|---|\n");
    for (p = 0; p < N_PROFILES; p++) {
        for (k = 0; k < N_CAPS; k++) {
            printf("| %s | %.2f s |", g_profiles[p].name, g_caps[k]);
            fmt_fpr(b1, sizeof b1, hs[p].clock_fp[k], hs[p].n);
            printf(" %s |", b1);
            for (c = 0; c < N_CHEATS; c++) {
                if (g_cheats[c].kind != CHEAT_CLOCK) continue;
                fmt_detect(b1, sizeof b1, &clock_d[p][c][k]);
                printf(" %s |", b1);
            }
            printf("\n");
        }
    }

    printf("\n## mc_move (defaults: 6 u/s, 5%% tolerance, budget 2, flat-ground hook)\n\n");
    printf("| profile | honest FPR |");
    for (c = 0; c < N_CHEATS; c++)
        if (g_cheats[c].kind == CHEAT_SPEED || g_cheats[c].kind == CHEAT_TELEPORT ||
            g_cheats[c].kind == CHEAT_FLY)
            printf(" %s |", g_cheats[c].label);
    printf("\n|---|---|---|---|---|---|\n");
    for (p = 0; p < N_PROFILES; p++) {
        fmt_fpr(b1, sizeof b1, hs[p].move_fp, hs[p].n);
        printf("| %s | %s |", g_profiles[p].name, b1);
        for (c = 0; c < N_CHEATS; c++) {
            if (g_cheats[c].kind != CHEAT_SPEED && g_cheats[c].kind != CHEAT_TELEPORT &&
                g_cheats[c].kind != CHEAT_FLY)
                continue;
            fmt_detect(b1, sizeof b1, &move_d[p][c]);
            printf(" %s |", b1);
        }
        printf("\n");
    }

    printf("\n## mc_rate (600 RPM, budget 3, recovery 0.2/s)\n\n");
    printf("| profile | timing | tolerance | honest FPR | honest shots rejected | of which stale |");
    for (c = 0; c < N_CHEATS; c++)
        if (g_cheats[c].kind == CHEAT_FIRE) printf(" %s |", g_cheats[c].label);
    printf("\n|---|---|---|---|---|---|---|---|---|---|\n");
    for (p = 0; p < N_PROFILES; p++) {
        const double shots = (double)(hs[p].shots ? hs[p].shots : 1);
        for (k = 0; k < RATE_SWEEP0; k++) {
            char timing[48];
            if (k / N_TOLS == RATE_CLIENT_WINDOW)
                snprintf(timing, sizeof timing, "client + %g s window", REORDER_WINDOW);
            else
                snprintf(timing, sizeof timing, "%s", k / N_TOLS == RATE_SERVER ? "server" : "client");
            fmt_fpr(b1, sizeof b1, hs[p].rate_fp[k], hs[p].n);
            printf("| %s | %s | %.0f ms | %s | %.3f%% | %.3f%% |", g_profiles[p].name, timing,
                   1e3 * g_rate_tols[k % N_TOLS], b1, 100.0 * (double)hs[p].shots_rejected[k] / shots,
                   100.0 * (double)hs[p].shots_stale[k] / shots);
            for (c = 0; c < N_CHEATS; c++) {
                if (g_cheats[c].kind != CHEAT_FIRE) continue;
                fmt_detect(b1, sizeof b1, &rate_d[p][c][k]);
                printf(" %s |", b1);
            }
            printf("\n");
        }
    }

    /* Window sweep; the "off" row is the client row with the same tolerance. */
    printf("\n## mc_rate reorder window (client timing, %.0f ms tolerance)\n\n", 1e3 * g_rate_tols[0]);
    printf("| profile | reorder window | honest FPR | honest shots rejected |");
    for (c = 0; c < N_CHEATS; c++)
        if (g_cheats[c].kind == CHEAT_FIRE) printf(" %s |", g_cheats[c].label);
    printf("\n|---|---|---|---|---|---|---|---|\n");
    for (p = 0; p < N_PROFILES; p++) {
        const double shots = (double)(hs[p].shots ? hs[p].shots : 1);
        int w;
        for (w = -1; w < N_WINDOWS; w++) {
            char window[24];
            k = w < 0 ? RATE_CLIENT * N_TOLS : RATE_SWEEP0 + w;
            if (w < 0)
                snprintf(window, sizeof window, "off");
            else
                snprintf(window, sizeof window, "%g s", g_windows[w]);
            fmt_fpr(b1, sizeof b1, hs[p].rate_fp[k], hs[p].n);
            printf("| %s | %s | %s | %.3f%% |", g_profiles[p].name, window, b1,
                   100.0 * (double)hs[p].shots_rejected[k] / shots);
            for (c = 0; c < N_CHEATS; c++) {
                if (g_cheats[c].kind != CHEAT_FIRE) continue;
                fmt_detect(b1, sizeof b1, &rate_d[p][c][k]);
                printf(" %s |", b1);
            }
            printf("\n");
        }
    }

    for (p = 0; p < N_PROFILES; p++)
        for (c = 0; c < N_CHEATS; c++) {
            for (k = 0; k < N_CAPS; k++) free(clock_d[p][c][k].ttd);
            free(move_d[p][c].ttd);
            for (k = 0; k < N_RATE; k++) free(rate_d[p][c][k].ttd);
        }
    free(t.ev);
    return 0;
}

// SPDX-License-Identifier: MIT
#include <movecheck/movecheck.hpp>
#include "mc_test.h"

#include <initializer_list>
#include <limits>
#include <stdexcept>

using namespace movecheck;

static bool equal(const mc_result &a, const mc_result &b)
{
    return a.verdict == b.verdict && a.reasons == b.reasons && a.score == b.score;
}

template <class F> static bool invalid(F f)
{
    try { f(); } catch (const std::invalid_argument &) { return true; }
    return false;
}

static void clock_checker()
{
    ClockCheck defaults;
    CHECK(defaults.score() == 0.0 && defaults.state().packets == 0);
    mc_clock_config cfg = ClockCheck::defaultConfig();
    cfg.credit_cap = 0.25;
    ClockCheck c(cfg);
    cfg.credit_cap = 1.0;
    CHECK(c.config().credit_cap == 0.25);
    mc_clock_state ref;
    mc_clock_init(&ref, &c.config());
    for (int i = 0; i < 4; ++i) {
        mc_result want;
        mc_clock_update(&ref, &c.config(), i * 0.4, i * 0.1, &want);
        CHECK(equal(c.update(i * 0.4, i * 0.1), want));
    }
    CHECK(c.score() == mc_clock_score(&ref, &c.config()));
    ClockCheck copy = c;
    c.reset();
    CHECK(c.state().packets == 0 && copy.state().packets == ref.packets);
    cfg.credit_cap = 0.0;
    CHECK(invalid([&] { ClockCheck bad(cfg); }));
}

static double ground(void *user, const double[3])
{
    ++*static_cast<int *>(user);
    return 0.0;
}

static void move_checker()
{
    MoveCheck defaults;
    CHECK(defaults.score() == 0.0 && defaults.state().samples == 0);
    int calls = 0;
    mc_move_config cfg = MoveCheck::defaultConfig();
    cfg.hooks.user = &calls;
    cfg.hooks.ground_distance = ground;
    MoveCheck m(cfg);
    cfg.hooks.user = nullptr;
    CHECK(m.config().hooks.user == &calls);
    mc_move_state ref;
    mc_move_init(&ref, &m.config());
    mc_move_sample s = {};
    for (int i = 0; i < 3; ++i) {
        s.client_time = s.server_time = i * 0.1;
        s.pos[0] = i * 0.2;
        mc_result want;
        mc_move_update(&ref, &m.config(), &s, &want);
        CHECK(equal(m.update(s), want));
    }
    CHECK(calls > 0 && m.state().samples == ref.samples);
    CHECK(m.score() == mc_move_score(&ref, &m.config()));
    m.reset();
    CHECK(m.state().samples == 0 && m.config().hooks.user == &calls);
    cfg.state_count = 0;
    CHECK(invalid([&] { MoveCheck bad(cfg); }));
}

static void rate_checker()
{
    RateCheck defaults;
    CHECK(defaults.score() == 0.0 && defaults.state().events == 0);
    RateCheck r = RateCheck::forRpm(120.0, 0.02);
    CHECK(r.config().min_interval == 0.5 && r.config().tolerance == 0.02);
    mc_rate_state ref;
    mc_rate_init(&ref, &r.config());
    for (double t : {1.0, 1.1, 1.5, 1.4}) {
        mc_result want;
        mc_rate_update(&ref, &r.config(), t, &want);
        mc_result got = r.update(t);
        CHECK(equal(got, want));
        CHECK(RateCheck::shouldReject(got) == ((want.reasons & MC_RATE_REJECT_MASK) != 0));
    }
    CHECK(r.score() == mc_rate_score(&ref, &r.config()));
    r.reset();
    CHECK(r.state().events == 0 && r.config().min_interval == 0.5);
    CHECK(!RateCheck::shouldReject(r.update(1.0)));
    CHECK(RateCheck::shouldReject(r.update(std::numeric_limits<double>::quiet_NaN())));
    CHECK(invalid([] { RateCheck::forRpm(0.0, 0.0); }));
    CHECK(invalid([] { RateCheck::forRpm(-1.0, 0.0); }));
    CHECK(invalid([] { RateCheck::forRpm(std::numeric_limits<double>::infinity(), 0.0); }));
    CHECK(invalid([] { RateCheck::forRpm(120.0, -1.0); }));
}

int main()
{
    RUN(clock_checker);
    RUN(move_checker);
    RUN(rate_checker);
    TEST_MAIN_END();
}

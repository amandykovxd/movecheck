/* SPDX-License-Identifier: MIT */
#include "movecheck_single.h"
#include "movecheck_single.h"
#include "mc_test.h"

#include <string.h>

static void test_single_header(void)
{
    mc_clock_config cc;
    mc_clock_state cs, cs_copy;
    mc_move_config mc;
    mc_move_state ms, ms_copy;
    mc_move_sample sample = {0};
    mc_rate_config rc;
    mc_rate_state rs, rs_copy;
    mc_result result;
    uint8_t clock_buf[MC_CLOCK_STATE_SERIALIZED_SIZE];
    uint8_t move_buf[MC_MOVE_STATE_SERIALIZED_SIZE];
    uint8_t rate_buf[MC_RATE_STATE_SERIALIZED_MAX];
    size_t rate_size;

    CHECK(strcmp(mc_version(), MOVECHECK_VERSION_STRING) == 0);
    CHECK(strcmp(mc_verdict_name(MC_VERDICT_OK), "ok") == 0);
    CHECK(strcmp(mc_reason_name(MC_REASON_SPEED), "speed") == 0);

    mc_clock_config_default(&cc);
    CHECK(mc_clock_config_validate(&cc) == 0);
    mc_clock_init(&cs, &cc);
    CHECK(mc_clock_update(&cs, &cc, 1.0, 1.0, &result) == MC_VERDICT_OK);
    CHECK(mc_clock_update(&cs, &cc, 1.1, 1.1, &result) == MC_VERDICT_OK);
    CHECK(mc_clock_state_serialized_size(&cs) == sizeof clock_buf);
    CHECK(mc_clock_state_serialize(&cs, &cc, clock_buf, sizeof clock_buf) == 0);
    CHECK(mc_clock_state_deserialize(&cs_copy, &cc, clock_buf, sizeof clock_buf) == 0);
    CHECK(cs_copy.last_client == cs.last_client);

    mc_move_config_default(&mc);
    CHECK(mc_move_config_validate(&mc) == 0);
    mc_move_init(&ms, &mc);
    sample.client_time = sample.server_time = 1.0;
    CHECK(mc_move_update(&ms, &mc, &sample, &result) == MC_VERDICT_OK);
    sample.client_time = sample.server_time = 1.1;
    sample.pos[0] = 0.1;
    CHECK(mc_move_update(&ms, &mc, &sample, &result) == MC_VERDICT_OK);
    CHECK(mc_move_state_serialized_size(&ms) == sizeof move_buf);
    CHECK(mc_move_state_serialize(&ms, &mc, move_buf, sizeof move_buf) == 0);
    CHECK(mc_move_state_deserialize(&ms_copy, &mc, move_buf, sizeof move_buf) == 0);
    CHECK(ms_copy.last_pos[0] == ms.last_pos[0]);

    mc_rate_config_default(&rc);
    CHECK(mc_rate_config_validate(&rc) == 0);
    mc_rate_init(&rs, &rc);
    CHECK(mc_rate_update(&rs, &rc, 1.0, &result) == MC_VERDICT_OK);
    CHECK(mc_rate_update(&rs, &rc, 1.2, &result) == MC_VERDICT_OK);
    rate_size = mc_rate_state_serialized_size(&rs);
    CHECK(rate_size > 0 && rate_size <= sizeof rate_buf);
    CHECK(mc_rate_state_serialize(&rs, &rc, rate_buf, rate_size) == 0);
    CHECK(mc_rate_state_deserialize(&rs_copy, &rc, rate_buf, rate_size) == 0);
    CHECK(rs_copy.tat == rs.tat);
}

int main(void)
{
    RUN(test_single_header);
    TEST_MAIN_END();
}

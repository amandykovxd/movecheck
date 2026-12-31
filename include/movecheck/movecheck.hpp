// SPDX-License-Identifier: MIT
#ifndef MOVECHECK_MOVECHECK_HPP
#define MOVECHECK_MOVECHECK_HPP

#include <movecheck/movecheck.h>
#include <cmath>
#include <stdexcept>

namespace movecheck {

class ClockCheck {
public:
    static mc_clock_config defaultConfig() noexcept
    {
        mc_clock_config cfg;
        mc_clock_config_default(&cfg);
        return cfg;
    }

    explicit ClockCheck(const mc_clock_config &cfg = defaultConfig()) : config_(cfg)
    {
        if (mc_clock_config_validate(&config_) != 0)
            throw std::invalid_argument("invalid movecheck clock configuration");
        reset();
    }

    mc_result update(double client_time, double server_time)
    {
        mc_result result;
        mc_clock_update(&state_, &config_, client_time, server_time, &result);
        return result;
    }

    double score() const noexcept { return mc_clock_score(&state_, &config_); }
    void reset() noexcept { mc_clock_init(&state_, &config_); }
    const mc_clock_config &config() const noexcept { return config_; }
    const mc_clock_state &state() const noexcept { return state_; }

private:
    mc_clock_config config_;
    mc_clock_state state_;
};

class MoveCheck {
public:
    static mc_move_config defaultConfig() noexcept
    {
        mc_move_config cfg;
        mc_move_config_default(&cfg);
        return cfg;
    }

    explicit MoveCheck(const mc_move_config &cfg = defaultConfig()) : config_(cfg)
    {
        if (mc_move_config_validate(&config_) != 0)
            throw std::invalid_argument("invalid movecheck move configuration");
        reset();
    }

    mc_result update(const mc_move_sample &sample)
    {
        mc_result result;
        mc_move_update(&state_, &config_, &sample, &result);
        return result;
    }

    double score() const noexcept { return mc_move_score(&state_, &config_); }
    void reset() noexcept { mc_move_init(&state_, &config_); }
    const mc_move_config &config() const noexcept { return config_; }
    const mc_move_state &state() const noexcept { return state_; }

private:
    mc_move_config config_;
    mc_move_state state_;
};

class RateCheck {
public:
    static mc_rate_config defaultConfig() noexcept
    {
        mc_rate_config cfg;
        mc_rate_config_default(&cfg);
        return cfg;
    }

    explicit RateCheck(const mc_rate_config &cfg = defaultConfig()) : config_(cfg)
    {
        if (mc_rate_config_validate(&config_) != 0)
            throw std::invalid_argument("invalid movecheck rate configuration");
        reset();
    }

    static RateCheck forRpm(double rpm, double tolerance)
    {
        if (!(rpm > 0.0) || !std::isfinite(rpm))
            throw std::invalid_argument("rate must be positive and finite");
        mc_rate_config cfg = defaultConfig();
        cfg.min_interval = 60.0 / rpm;
        cfg.tolerance = tolerance;
        return RateCheck(cfg);
    }

    static bool shouldReject(const mc_result &result) noexcept
    {
        return (result.reasons & MC_RATE_REJECT_MASK) != 0;
    }

    mc_result update(double event_time)
    {
        mc_result result;
        mc_rate_update(&state_, &config_, event_time, &result);
        return result;
    }

    double score() const noexcept { return mc_rate_score(&state_, &config_); }
    void reset() noexcept { mc_rate_init(&state_, &config_); }
    const mc_rate_config &config() const noexcept { return config_; }
    const mc_rate_state &state() const noexcept { return state_; }

private:
    mc_rate_config config_;
    mc_rate_state state_;
};

} // namespace movecheck

#endif

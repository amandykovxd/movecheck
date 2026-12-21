# Lag or speedhack? Telling them apart on the server with GCRA and a simulator

*2026-12-21, amandykovxd*

I maintain [movecheck](https://github.com/amandykovxd/movecheck), a small C99
library that an authoritative game server calls once per received input. It
checks how much time the client claims has passed, where it moved, and how
fast it fires. This post covers the clock and fire-rate checks. A speedhack
and a bad connection can look the same for a while, and a check that ignores
this ends up punishing honest players.

All numbers below come from the repository's simulator, `tools/mcsim`, run
with `--seed 1` on macOS arm64. The traces are synthetic (see Limitations).

## Why per-packet checks hurt honest players

The obvious check compares two clocks packet by packet. The client says
"16.7 ms passed since my last packet" (one tick at 60 Hz), and the server
looks at how much time passed between the two arrivals. If the client claims
more time than the server saw, it must be speeding.

The network breaks this in three ways:

- **Jitter.** One packet is delayed by 30 ms, the next one is not. They
  arrive 1 ms apart, and for one packet the client looks about 16 times too
  fast.
- **Bursts.** A lag spike holds packets for a few hundred milliseconds and
  then delivers them all at once. Over that burst the client appears to
  have lived through 400 ms in an instant.
- **Reordering.** Loss and retransmission deliver an older message after a
  newer one. A strict "time must increase" rule throws the older one away.

Fire rate has the same problem. If you time shots by when they reach the
server, jitter squeezes two shots sent 100 ms apart into 70 ms. In the
simulator, a 600 RPM weapon timed by server receive time with a 20 ms
tolerance flags 91.95% of honest players on the "typical" profile and
100.00% on "poor".

So the checks have to look at accumulated behaviour, with an explicit
number for how much noise they forgive.

## The clock check: a bounded time credit

`mc_clock` keeps one number per player, a time credit in seconds. On each
packet:

```
credit = clamp(credit + server_elapsed * (1 + drift_tolerance) - client_elapsed,
               -credit_cap, credit_cap)
```

It reports a violation when the credit reaches zero. It starts full, at
`credit_cap`.

This works because the sum telescopes. Over any stretch of time, the credit
only depends on how much client time and server time passed between the
start and the end, not on how packets were spread in between. A burst after
a lag spike spends credit, and the gap before it had already paid for it.
An honest client's credit never drops below `credit_cap` minus the spread of
one-way delay it sees. A speedhack at rate `r` loses credit at
`r - 1 - drift_tolerance` seconds per second, so it is detected within
`credit_cap / (r - 1 - drift_tolerance)` seconds. With the defaults (0.5 s,
1%), that is 5.6 s for a 1.1x speedhack and 0.51 s for 2x. Packets that
arrive out of order add no client time, so they can't cause false alarms or
bank extra credit.

The one parameter that matters is `credit_cap`. It has to be longer than
the longest lag spike you want to forgive. In the simulator, the poor
profile has spikes of up to 800 ms:

| profile | credit_cap | honest FPR | clock 1.1x | clock 2x |
|---|---|---|---|---|
| LAN | 0.50 s | 0 (<0.15%) | 100.0%, 5.57 / 5.70 s | 100.0%, 0.52 / 0.53 s |
| typical | 0.25 s | 19.60% | 100.0%, 2.64 / 2.79 s | 100.0%, 0.31 / 0.35 s |
| typical | 0.50 s | 0 (<0.15%) | 100.0%, 5.40 / 5.60 s | 100.0%, 0.56 / 0.61 s |
| poor | 0.25 s | 94.20% | 100.0%, 1.33 / 2.66 s | 100.0%, 0.32 / 0.47 s |
| poor | 0.50 s | 49.45% | 100.0%, 3.79 / 5.41 s | 100.0%, 0.57 / 0.73 s |
| poor | 1.00 s | 0 (<0.15%) | 100.0%, 9.35 / 11.06 s | 100.0%, 1.07 / 1.23 s |

"Honest FPR" is the share of 2000 honest 120-second sessions with at least
one violation. When none are flagged, the 95% upper bound is in parentheses.
Detection cells are detection rate, then median / p95 seconds from the start
of the cheat to the first flagged packet. On LAN the measured 5.57 s matches
the 5.6 s bound. There is a test in `tests/test_clock.c` that pins down the
other side: an 800 ms spike with a 0.5 s cap is flagged, and with a 1 s cap
it isn't.

After a real speedhack the credit sits at `-credit_cap`, and an honest clock
only earns back `drift_tolerance` per second. With the defaults, the player
stays flagged for up to 50 s. If the server corrects the client's clock,
`mc_clock_resync` refills the credit from the first packet sent after the
correction. Each resync hands out a fresh `credit_cap`, so I only call it
after a real correction.

## GCRA in one table

For fire rate I use the Generic Cell Rate Algorithm (GCRA). It keeps one
value, the theoretical arrival time (TAT) of the next action. An action at time `t` conforms if `t >= TAT - tolerance`. If it does,
`TAT = max(t, TAT) + min_interval`. If it doesn't, the game drops the action
and TAT stays where it was.

Here is a 600 RPM weapon (`min_interval` 0.1 s, `tolerance` 0.02 s), fed
through the real `mc_rate_update`:

| shot time | TAT before | result | TAT after |
|---|---|---|---|
| 0.00 | - | ok (first) | 0.10 |
| 0.10 | 0.10 | ok | 0.20 |
| 0.19 | 0.20 | ok, 10 ms early is within tolerance | 0.30 |
| 0.27 | 0.30 | rejected, 30 ms early | 0.30 |
| 0.30 | 0.30 | ok | 0.40 |
| 0.55 | 0.40 | ok, after a pause | 0.65 |
| 0.64 | 0.65 | ok | 0.75 |

Two properties make this a good fit. Early shots don't move the schedule
forward, so a client firing 1.5x too fast gets every other shot rejected.
A pause doesn't bank shots either: after the gap at 0.55, TAT restarts from
the shot, so a player can't save up a burst. Each rejection also adds 1 to a
debt that leaks over time, and the verdict becomes a violation when the debt
reaches `budget` (3 by default).

I time shots by the client's timestamp, which `mc_clock` has validated, and
not by server receive time. Then `tolerance` only has to cover frame
quantization, and 20 ms is enough to catch 1.1x rapid fire. With 100 ms,
1.1x rapid fire is not detected at all, and receive-time timing on the poor
profile still flags 91.80% of honest players even at that tolerance.

## The reordering bug

Client timestamps fixed jitter, but they brought a new problem. Shots are
reliable messages, and a lost one is resent about one round trip later. By
then newer shots have arrived. The original `mc_rate` treated any action
older than the newest one as stale and rejected it without charging debt.
That was safe, but it dropped honest shots:

| profile | honest shots rejected, no window |
|---|---|
| LAN | 0.001% |
| good | 0.203% |
| typical | 2.169% |
| poor | 10.811% |

Nobody was flagged, since stale actions cost no debt, but losing one shot in
ten on a poor connection is a real bug for the player.

## The fix: a reorder window

With `reorder_window` set, a late action is no longer rejected right away.
The state keeps the 32 newest accepted times (`MC_RATE_HISTORY`), plus the
TAT as it was before the oldest of them. A late action that is at most
`reorder_window` seconds older than the newest one is inserted into that
history, and the algorithm is replayed from there. If every accepted action,
the late one included, still conforms, it is accepted. If not, it is
rejected and charged like an early shot.

The same four shots, sent at 0.0, 0.1, 0.2 and 0.3 but arriving as 0.0,
0.2, 0.1, 0.3:

- without the window, the shot at 0.1 is stale and dropped;
- with a 1 s window, it is accepted.

A client that sends 0.0, 0.1, 0.2 and then a late shot at 0.15 is trying to
squeeze an extra shot into a gap that isn't there. With the window, that
shot is rejected with `MC_REASON_RATE` and its debt goes to 1.

The simulator results, client timing, 20 ms tolerance:

| profile | reorder window | honest shots rejected | fire 1.1x |
|---|---|---|---|
| LAN | off | 0.001% | 100.0%, 5.74 / 13.52 s |
| LAN | 1 s | 0.000% | 100.0%, 5.74 / 13.52 s |
| good | off | 0.203% | 100.0%, 5.72 / 13.98 s |
| good | 1 s | 0.000% | 100.0%, 5.67 / 13.75 s |
| typical | off | 2.169% | 100.0%, 5.92 / 14.64 s |
| typical | 1 s | 0.011% | 100.0%, 5.32 / 13.66 s |
| poor | off | 10.811% | 100.0%, 9.26 / 22.42 s |
| poor | 1 s | 1.028% | 100.0%, 5.45 / 12.95 s |

Rapid fire at 1.1x is still detected in every session, as fast or faster:
on the poor profile the median drops from 9.26 s to 5.45 s. Without the
window, a cheater's extra shots that arrived late were dropped as stale and
cost nothing. With the window they are checked and charged. The same
holds for 1.3x, 1.5x and 2x in the full table. Honest FPR is 0 (<0.15%)
in every row, with or without the window.

The window size is a tradeoff. On the poor profile, 0.25 s, 0.5 s, 1 s and
2 s leave 6.485%, 3.486%, 1.028% and 0.149% of honest shots rejected. What
remains are shots that arrive more than a window behind a newer one.

### What it costs

`mc_rate_state` grew from 56 to 336 bytes on 64-bit platforms, whether the
window is on or not, because the history lives in the struct. There is no
heap allocation, so it is still one fixed-size struct per player per weapon.
A late action costs a replay over at most 32 entries. An action that arrives
in order only appends to the history and gets exactly the same result as
without the window.

### The security caveat

The window does not let more shots through than the rate allows. Whatever
the arrival order, the accepted actions sorted by time conform to
GCRA(`min_interval`, `tolerance`). This is property-tested, and the fuzzer
checks it from scratch after every input.

It does let a client do one thing: fill gaps it left in the last
`reorder_window` seconds and send those shots late, all at once. A client can
already do that without the window, by stamping its shots with earlier
times. So in either mode, the game has to bound how far a shot's time may lag
behind (or run ahead of) the client's clock as `mc_clock` validated it. That
check belongs in the game, and the snippet below shows one way to do it.

## Integration

This uses the real API. The two bounds in the shot
check are example values: the lag bound should be at least the window, and
the lead bound has to cover how much earlier a shot can arrive than the
movement packet for the same tick.

```c
#include <movecheck/movecheck.h>

mc_clock_config clk;
mc_clock_config_default(&clk);          /* credit_cap 0.5 s, drift 1% */
clk.credit_cap = 1.0;                   /* longer than the lag spikes you accept */

mc_rate_config rifle;
mc_rate_config_default(&rifle);
rifle.min_interval = 60.0 / 600.0;      /* 600 RPM */
rifle.tolerance = 0.02;                 /* frame quantization */
rifle.reorder_window = 1.0;             /* default 0 = off */

if (mc_clock_config_validate(&clk) != 0 || mc_rate_config_validate(&rifle) != 0)
    abort();

/* one of each per player, owned by you */
mc_clock_state clock_st;
mc_rate_state rifle_st;
mc_clock_init(&clock_st, &clk);
mc_rate_init(&rifle_st, &rifle);

mc_result r;

/* every input packet, in arrival order */
mc_clock_update(&clock_st, &clk, pkt.client_time, server_now, &r);
if (r.verdict == MC_VERDICT_VIOLATION) { /* correct, flag or kick */ }

/* every shot, in arrival order */
double lag = clock_st.last_client - shot.client_time;
if (lag > 1.0 || lag < -0.05) {
    /* game rule: shot time too far from the client's clock, drop it */
} else {
    mc_rate_update(&rifle_st, &rifle, shot.client_time, &r);
    if (r.reasons & MC_RATE_REJECT_MASK) { /* don't apply this shot */ }
}
```

`last_client` is the highest client time the clock checker has seen. What
to do on a violation is up to you.

## Determinism and fuzzing

I want the same input to give the same verdict on every server. The library
uses only IEEE-754 doubles with `+ - * /`, comparisons and `sqrt`, and builds
with `-ffp-contract=off` on GCC and Clang so FMA instructions can't change
results. `tests/test_determinism.c` feeds fixed traces through all three
checkers, one of them with the reorder window on, and hashes every output
bit. CI checks the hashes on Linux x86-64 (gcc and clang), macOS arm64 and
Windows x64 (MSVC). Don't build it with `-ffast-math` or `/fp:fast`.

The simulator is the exception: it uses libm's `log`, `pow`, `sin` and
`cos`, so its output can differ in the last digit on other platforms.

Every update function accepts any input, including NaN, infinities, huge
values and duplicates, and reports bad input as `MC_REASON_INVALID_INPUT`
without changing the state. A libFuzzer target runs for 120 s in each CI run
and checks invariants after every call. A seeded `fuzz_smoke` test runs it
on every compiler, and the whole suite also runs under ASan and UBSan. The
fuzzer has already found one real bug: a huge reference position passed to
`mc_move_set_position` could overflow the velocity estimate. That function
now range-checks its input.

## Try it

From a fresh clone:

```sh
git clone https://github.com/amandykovxd/movecheck
cd movecheck
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
./build/tools/mcsim --seed 1
```

The last command runs 2000 honest and 500 cheating sessions of 120 s per
profile and cheat and prints the README tables as Markdown, in about 12 s
on my machine. For a quicker look, use
`./build/tools/mcsim --sessions 200 --cheaters 50 --seed 2`.

## Limitations

- **The traces are synthetic.** The network profiles are plausible parameter
  choices, not fitted to real traffic. Read the numbers as how the checks
  behave under that model, not as a prediction for your game. I don't have
  a real-traffic evaluation yet.
- **Cheats that stay inside the limits pass.** A 1.04x movement-speed cheat under
  the 5% speed tolerance, or a macro firing exactly at the legal rate, is not
  detected.
  Aimbots, wallhacks and information leaks are out of scope.
- **Lag spikes longer than `credit_cap` are flagged.** On the wire they look
  the same as a burst of forged time.
- **The window has an edge.** Shots arriving more than `reorder_window`
  behind the newest one, or older than all 32 remembered shots once some
  have been forgotten, are still rejected as stale (without debt).
- **It needs a client timestamp** or tick number in your protocol.
- **It isn't released yet.** There are no install rules, and the API will
  change before 1.0.

If you run `mcsim` with network numbers from your own game and get
different results, please open an issue.

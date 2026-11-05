/* Deterministic policy scenarios, independent of scheduler/codec timing. */
#include <assert.h>
#include <stdio.h>
#include "async_control.h"

typedef struct Simulation {
    FFAsyncControl control;
    FFAsyncSample sample;
    unsigned ticks;
    unsigned credit;
} Simulation;

static void init(Simulation *s, int target)
{
    *s = (Simulation){ 0 };
    ff_async_control_init(&s->control, 2, 12);
    s->control.target = target;
    s->sample.now = 1;
    ff_async_control_sample(&s->control, s->sample);
}

/* 50 packet tasks/s with a real waiting AU every other 10ms interval.
 * No queue-depth signal is supplied: capacity-one and internal staging work. */
static void step_wait(Simulation *s, int block, int64_t delay, int64_t oldest, int64_t waiting)
{
    s->sample.now += 10000;
    s->ticks++;
    if (!(s->ticks % 2)) {
        s->sample.retired++;
        s->sample.completed++;
        s->sample.delay_us += delay;
    }
    s->sample.pending = s->control.target;
    s->sample.block = block;
    s->sample.waiting_us = block == FF_ASYNC_LIMIT ? waiting : 0;
    s->sample.oldest_us = oldest;
    ff_async_control_sample(&s->control, s->sample);
}

static void step(Simulation *s, int block, int64_t delay, int64_t oldest)
{
    step_wait(s, block, delay, oldest, 10000);
}

static void pressure(Simulation *s)
{
    step(s, s->ticks % 2 ? FF_ASYNC_LIMIT : FF_ASYNC_INPUT, 40000, 40000);
}

static void start_up(Simulation *s)
{
    for (int i = 0; i < 200 && !s->control.direction; i++) pressure(s);
    assert(s->control.direction == 1 && s->control.target == 3);
    assert(s->sample.retired >= 16);
}

/* Exactly paced task retirement; real cap waits recur between dispatches. */
static void drive(Simulation *s, int reason, unsigned rate, int64_t delay, int64_t oldest)
{
    s->sample.now += 10000;
    s->ticks++;
    s->credit += rate;
    while (s->credit >= 100) {
        s->credit -= 100;
        s->sample.retired++; s->sample.completed++; s->sample.delay_us += delay;
    }
    s->sample.pending = s->sample.busy = s->control.target;
    s->sample.block = reason == FF_ASYNC_LIMIT && !(s->ticks % 8) ? FF_ASYNC_RUN : reason;
    s->sample.waiting_us = s->sample.block == FF_ASYNC_LIMIT ? 10000 : 0;
    s->sample.oldest_us = oldest;
    ff_async_control_sample(&s->control, s->sample);
}

static void loaded_up(Simulation *s)
{
    init(s, 4);
    for (int i = 0; i < 1000 && !s->control.direction; i++)
        drive(s, FF_ASYNC_LIMIT, 20, 200000, 260000);
    assert(s->control.direction == 1 && s->control.loaded && s->control.target == 5);
    assert(s->control.baseline.last.retired - s->control.baseline.first.retired >= 32);
}

static void dual_policy(void)
{
    Simulation s;
    loaded_up(&s);
    for (int i = 0; i < 1000 && !s.control.verifying && s.control.direction; i++)
        drive(&s, FF_ASYNC_LIMIT, 22, 210000, 300000);
    assert(s.control.verifying && s.control.target == 4 && s.control.decision == FF_ASYNC_VERIFY_UP);
    for (int i = 0; i < 1000 && s.control.direction; i++)
        drive(&s, FF_ASYNC_LIMIT, 20, 200000, 260000);
    assert(s.control.target == 5 && s.control.decision == FF_ASYNC_KEEP_UP);

    loaded_up(&s);
    for (int i = 0; i < 1000 && !s.control.verifying && s.control.direction; i++)
        drive(&s, FF_ASYNC_LIMIT, 22, 210000, 300000);
    for (int i = 0; i < 1000 && s.control.direction; i++)
        drive(&s, FF_ASYNC_LIMIT, 21, 190000, 250000);
    assert(s.control.target == 4); /* Marginal B gain cannot pay for baseline drift. */

    loaded_up(&s);
    for (int i = 0; i < 1000 && !s.control.repeated && s.control.direction; i++)
        drive(&s, FF_ASYNC_LIMIT, 22, 210000, 300000);
    assert(s.control.repeated && s.control.target == 5);
    for (int i = 0; i < 1000 && s.control.direction; i++)
        drive(&s, FF_ASYNC_LIMIT, 20, 210000, 300000);
    assert(s.control.target == 4 && !s.control.verifying); /* A one-window burst is insufficient. */

    loaded_up(&s);
    for (int i = 0; i < 1000 && s.control.direction; i++) {
        s.sample.completed += 2;
        drive(&s, FF_ASYNC_LIMIT, 20, 210000, 300000);
    }
    assert(s.control.target == 4 && !s.control.verifying);

    loaded_up(&s);
    for (int i = 0; i < 1000 && !s.control.verifying && s.control.direction; i++)
        drive(&s, s.ticks % 2 ? FF_ASYNC_LIMIT : FF_ASYNC_RUN, 22, 210000, 300000);
    assert(s.control.verifying); /* Partially relieved pressure is a valid gain too. */
    for (int i = 0; i < 1000 && s.control.direction; i++)
        drive(&s, FF_ASYNC_LIMIT, 20, 200000, 260000);
    assert(s.control.target == 5);

    loaded_up(&s);
    for (int i = 0; i < 1000 && s.control.direction; i++)
        drive(&s, FF_ASYNC_LIMIT, 22, 500000, 600000);
    assert(s.control.target == 4 && s.control.decision == FF_ASYNC_UNDO_UP);

    loaded_up(&s);
    for (int i = 0; i < 1000 && !s.control.verifying && s.control.direction; i++)
        drive(&s, FF_ASYNC_LIMIT, 22, 210000, 300000);
    assert(s.control.verifying);
    uint64_t increases = s.control.increases;
    ff_async_control_reset(&s.control);
    assert(s.control.target == 4 && !s.control.verifying && !s.control.direction);
    assert(s.control.increases == increases); /* Restoring A again is not an increase. */

    loaded_up(&s);
    for (int i = 0; i < 1000 && !s.control.verifying && s.control.direction; i++)
        drive(&s, FF_ASYNC_LIMIT, 22, 210000, 300000);
    for (int i = 0; i < 1000 && s.control.direction; i++)
        drive(&s, FF_ASYNC_BUDGET, 20, 200000, 260000);
    assert(s.control.target == 4 && !s.control.failed_up && !s.control.park_up);

    init(&s, 4);
    s.control.minimum = 4; /* Isolate the failed growth direction. */
    for (int i = 0; i < 3000 && !s.control.park_up; i++)
        drive(&s, FF_ASYNC_LIMIT, 20, 200000, 260000);
    assert(s.control.park_up && s.control.target == 4 && s.control.failed_up == 2);
    increases = s.control.increases;
    for (int i = 0; i < 2000; i++) drive(&s, FF_ASYNC_LIMIT, 20, 200000, 260000);
    assert(s.control.increases == increases);
    for (int i = 0; i < 400; i++) drive(&s, FF_ASYNC_BUDGET, 10, 400000, 500000);
    for (int i = 0; i < 600; i++) drive(&s, FF_ASYNC_LIMIT, 20, 200000, 260000);
    assert(s.control.park_up && s.control.increases == increases);
    for (int i = 0; i < 1000 && !s.control.direction; i++)
        drive(&s, FF_ASYNC_LIMIT, 14, 300000, 380000);
    assert(s.control.direction == 1 && !s.control.park_up && !s.control.failed_up);

    init(&s, 4);
    s.control.maximum = 4;
    for (int i = 0; i < 4000 && !s.control.park_down; i++)
        drive(&s, FF_ASYNC_LIMIT, s.control.direction ? 12 : 20,
              s.control.direction ? 360000 : 200000, 400000);
    assert(s.control.park_down && s.control.target == 4);
    uint64_t decreases = s.control.decreases;
    for (int i = 0; i < 2000; i++) drive(&s, FF_ASYNC_LIMIT, 20, 200000, 400000);
    assert(s.control.decreases == decreases);
    ff_async_control_reset(&s.control);
    assert(!s.control.park_up && !s.control.park_down && !s.control.profile_valid);
    puts("PASS loaded A/B/A throughput, bounded queue tax, drift rejection, parked failures and demand re-learning");
}

int main(void)
{
    Simulation s;
    init(&s, 2);
    for (int i = 0; i < 2000; i++) step(&s, FF_ASYNC_INPUT, 40000, 40000);
    assert(s.control.target == 2 && !s.control.increases);
    /* A brief I/burst is not sustained pressure. */
    for (int i = 0; i < 300; i++) step(&s, i < 2 ? FF_ASYNC_LIMIT : FF_ASYNC_INPUT, 40000, 40000);
    assert(!s.control.increases);

    init(&s, 2); start_up(&s);
    for (int i = 0; i < 200 && s.control.direction; i++) step(&s, FF_ASYNC_INPUT, 35000, 35000);
    assert(s.control.target == 3 && s.control.decision == FF_ASYNC_KEEP_UP);
    /* Input-limited throughput did not increase; clearing actual waits earned it. */

    init(&s, 2); start_up(&s);
    for (int i = 0; i < 200 && s.control.direction; i++) pressure(&s);
    assert(s.control.target == 2 && s.control.decision == FF_ASYNC_UNDO_UP && s.control.rollbacks == 1);
    for (int i = 0; i < 100; i++) pressure(&s);
    assert(s.control.target == 2); /* No immediate repeated climb. */

    for (int reason = FF_ASYNC_SETUP; reason <= FF_ASYNC_OUTPUT; reason++) {
        init(&s, 2);
        for (int i = 0; i < 400; i++) step(&s, reason, 40000, 40000);
        assert(!s.control.increases);
        init(&s, 2); start_up(&s);
        for (int i = 0; i < 200 && s.control.direction; i++) step(&s, reason, 40000, 40000);
        assert(s.control.target == 2 && s.control.decision ==
               (reason == FF_ASYNC_SETUP ? FF_ASYNC_UNDO_UP : FF_ASYNC_INTERRUPTED));
    }
    /* Moving waiting into in-flight tasks must not count as success. */
    init(&s, 2); start_up(&s);
    for (int i = 0; i < 200 && s.control.direction; i++) step(&s, FF_ASYNC_INPUT, 120000, 120000);
    assert(s.control.target == 2 && s.control.decision == FF_ASYNC_UNDO_UP);
    init(&s, 2); start_up(&s);
    for (int i = 0; i < 200 && s.control.direction; i++) {
        if (!(i % 4)) {
            s.sample.completed++; s.sample.retired++; s.sample.delay_us += 120000;
        }
        step(&s, FF_ASYNC_INPUT, 120000, 120000);
    }
    assert(s.control.target == 2 && s.control.decision == FF_ASYNC_UNDO_UP);
    init(&s, 2); start_up(&s);
    for (int i = 0; i < 200 && s.control.direction; i++) step(&s, FF_ASYNC_INPUT, 40000, 40000);
    assert(s.control.target == 2); /* Cleared cap waits alone do not earn a higher target. */
    init(&s, 2); start_up(&s);
    for (int i = 0; i < 200 && s.control.direction; i++) {
        /* Even faster unordered callback completions and a flatter oldest-age
         * slope must not retain an expansion that increases task delay. */
        if (!(i % 4)) s.sample.completed++;
        step(&s, FF_ASYNC_INPUT, 120000, 120000);
    }
    assert(s.control.target == 2 && s.control.decision == FF_ASYNC_UNDO_UP);
    init(&s, 2); start_up(&s);
    for (int i = 0; i < 200 && s.control.direction; i++)
        step_wait(&s, s.ticks % 2 ? FF_ASYNC_LIMIT : FF_ASYNC_INPUT, 30000, 30000, 5000);
    assert(s.control.target == 3 && s.control.decision == FF_ASYNC_KEEP_UP);
    /* Still saturated: reduced packet/task delay earns it without a lower cap duty cycle. */

    init(&s, 8);
    for (int i = 0; i < 500 && !s.control.direction; i++) step(&s, FF_ASYNC_INPUT, 40000, 40000);
    assert(s.control.direction == -1 && s.control.target == 7);
    /* At high occupancy, old-target task retirement precedes comparison. */
    for (int i = 0; i < 200 && s.control.direction; i++) step(&s, FF_ASYNC_INPUT, 40000, 40000);
    assert(s.control.target == 7 && s.control.decision == FF_ASYNC_KEEP_DOWN);

    init(&s, 8);
    for (int i = 0; i < 500 && !s.control.direction; i++) step(&s, FF_ASYNC_INPUT, 40000, 40000);
    for (int i = 0; i < 200 && s.control.direction; i++) step(&s, FF_ASYNC_LIMIT, 120000, 120000);
    assert(s.control.target == 8 && s.control.decision == FF_ASYNC_UNDO_DOWN);
    assert(s.control.retry_down - s.sample.now == 6000000);

    init(&s, 8);
    for (int i = 0; i < 500 && !s.control.direction; i++) step(&s, FF_ASYNC_INPUT, 40000, 40000);
    for (int i = 0; i < 100 && !s.control.settled; i++) step(&s, FF_ASYNC_INPUT, 40000, 40000);
    assert(s.control.direction == -1 && s.control.settled);
    int64_t began = s.sample.now;
    for (int i = 0; i < 100 && s.control.direction; i++) step(&s, FF_ASYNC_LIMIT, 120000, 120000);
    assert(s.control.target == 8 && s.sample.now - began < FF_ASYNC_WINDOW_US);
    assert(s.control.retry_down - s.sample.now == 6000000);

    /* Startup target is independent of the hard minimum: a seed of four can
     * still settle at two under genuinely lighter demand. */
    init(&s, 4);
    for (int i = 0; i < 900; i++) step(&s, FF_ASYNC_INPUT, 40000, 40000);
    assert(s.control.target == 2);

    init(&s, 4);
    s.sample.busy = 4;
    for (int i = 0; i < 900; i++) step(&s, FF_ASYNC_INPUT, 40000, 40000);
    assert(s.control.target == 4 && !s.control.decreases);
    init(&s, 8);
    s.control.maximum = 8;
    s.sample.busy = 8;
    for (int i = 0; i < 500 && !s.control.direction; i++) pressure(&s);
    assert(s.control.direction == -1 && s.control.target == 7);

    /* With LIMIT already at 100%, a harmful downshift has no higher duty cycle
     * or local task age to expose its upstream debt. Ordered progress can. */
    init(&s, 8);
    s.control.maximum = s.sample.busy = 8;
    for (int i = 0; i < 500 && !s.control.direction; i++) step(&s, FF_ASYNC_LIMIT, 40000, 40000);
    for (int i = 0; i < 100 && !s.control.settled; i++) step(&s, FF_ASYNC_LIMIT, 40000, 40000);
    assert(s.control.direction == -1 && s.control.settled);
    began = s.sample.now;
    for (int i = 0; i < 100 && s.control.direction; i++) {
        s.sample.now += 10000;
        if (!(++s.ticks % 4)) {
            s.sample.retired++; s.sample.completed++; s.sample.delay_us += 40000;
        }
        s.sample.pending = s.control.target;
        ff_async_control_sample(&s.control, s.sample);
    }
    assert(s.control.target == 8 && s.sample.now - began < FF_ASYNC_WINDOW_US);
    assert(s.control.decision == FF_ASYNC_UNDO_DOWN);
    init(&s, 8);
    s.control.maximum = 8;
    for (int i = 0; i < 500 && !s.control.direction; i++) step(&s, FF_ASYNC_LIMIT, 40000, 40000);
    for (int i = 0; i < 200 && s.control.direction; i++) step(&s, FF_ASYNC_LIMIT, 35000, 40000);
    assert(s.control.target == 7 && s.control.decision == FF_ASYNC_KEEP_DOWN);

    init(&s, 2); start_up(&s);
    step(&s, FF_ASYNC_DRAIN, 40000, 40000);
    assert(s.control.target == 2 && !s.control.direction);
    init(&s, 2); start_up(&s);
    ff_async_control_reset(&s.control);
    assert(s.control.target == 2 && !s.control.initialized && !s.control.direction);
    assert(s.control.increases == 1); /* Lifetime diagnostics survive flush. */

    init(&s, 2);
    s.control.maximum = 2;
    for (int i = 0; i < 400; i++) pressure(&s);
    assert(!s.control.increases && s.control.target == 2);
    /* A slow overloaded source accumulates evidence across short ticks. */
    init(&s, 2);
    for (int i = 1; i <= 100 && !s.control.direction; i++) {
        s.sample.now += 100000;
        s.sample.block = i % 2 ? FF_ASYNC_LIMIT : FF_ASYNC_INPUT;
        s.sample.waiting_us = i % 2 ? 100000 : 0;
        s.sample.oldest_us = 400000;
        if (!(i % 5)) { s.sample.retired++; s.sample.completed++; s.sample.delay_us += 400000; }
        ff_async_control_sample(&s.control, s.sample);
    }
    assert(s.control.direction == 1 && s.control.target == 3);
    dual_policy();
    puts("PASS real pressure, paced catch-up, noisy/contaminated trials, latency guard, downshift, drain/flush and bounds");
    return 0;
}

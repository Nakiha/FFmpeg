/* Coordinator-only adaptive dispatch policy, LGPL-2.1-or-later.
 * No clocks, allocation, locks or I/O: the owner supplies monotonic samples. */
#ifndef AVCODEC_ASYNC_CONTROL_H
#define AVCODEC_ASYNC_CONTROL_H

#include <stdint.h>
#include <string.h>

enum FFAsyncBlock {
    FF_ASYNC_RUN, FF_ASYNC_INPUT, FF_ASYNC_LIMIT, FF_ASYNC_SETUP,
    FF_ASYNC_BUDGET, FF_ASYNC_OUTPUT, FF_ASYNC_DRAIN
};
enum FFAsyncDecision {
    FF_ASYNC_HOLD, FF_ASYNC_TRY_UP, FF_ASYNC_KEEP_UP, FF_ASYNC_UNDO_UP,
    FF_ASYNC_TRY_DOWN, FF_ASYNC_KEEP_DOWN, FF_ASYNC_UNDO_DOWN,
    FF_ASYNC_INTERRUPTED, FF_ASYNC_VERIFY_UP
};
typedef struct FFAsyncSample {
    int64_t now, waiting_us, oldest_us;
    uint64_t retired, delay_us, completed;
    int pending, busy, block;
} FFAsyncSample;

typedef struct FFAsyncWindow {
    FFAsyncSample first, last;
    int64_t limit_us, setup_us, budget_us, output_us, busy_us;
    double wait_area;
    int64_t max_wait_us, max_oldest_us;
    unsigned limit_events;
} FFAsyncWindow;

typedef struct FFAsyncControl {
    int minimum, maximum, target, previous, direction, initialized;
    int decision, failed_up, failed_down, settled, loaded, verifying, repeated;
    int park_up, park_down, profile_valid, profile_target, changed, warming;
    int64_t stable_since, retry_up, retry_down, probe_since;
    uint64_t settle_retired, warm_retired, increases, decreases, rollbacks;
    uint64_t limit_us, setup_us, budget_us, output_us;
    double candidate_floor;
    FFAsyncWindow window, baseline, candidate, profile, decision_window;
} FFAsyncControl;

#define FF_ASYNC_WINDOW_US INT64_C(600000)
#define FF_ASYNC_WINDOW_MAX_US INT64_C(2000000)
#define FF_ASYNC_MIN_SAMPLES 16
#define FF_ASYNC_LOADED_US INT64_C(1200000)
#define FF_ASYNC_LOADED_SAMPLES 32

static inline void ff_async_window_start(FFAsyncWindow *w, FFAsyncSample s)
{
    memset(w, 0, sizeof(*w));
    w->first = w->last = s;
    w->max_wait_us = s.waiting_us;
    w->max_oldest_us = s.oldest_us;
}

static inline void ff_async_window_join(FFAsyncWindow *a, const FFAsyncWindow *b)
{
    a->last = b->last;
    a->limit_us += b->limit_us; a->setup_us += b->setup_us;
    a->budget_us += b->budget_us; a->output_us += b->output_us;
    a->busy_us += b->busy_us; a->wait_area += b->wait_area;
    a->limit_events += b->limit_events;
    if (b->max_wait_us > a->max_wait_us) a->max_wait_us = b->max_wait_us;
    if (b->max_oldest_us > a->max_oldest_us) a->max_oldest_us = b->max_oldest_us;
}

static inline void ff_async_control_init(FFAsyncControl *c, int minimum, int maximum)
{
    memset(c, 0, sizeof(*c));
    c->minimum = c->target = minimum;
    c->maximum = maximum;
}

static inline int64_t ff_async_elapsed(const FFAsyncWindow *w)
{
    return w->last.now - w->first.now;
}

static inline double ff_async_mean_delay(const FFAsyncWindow *w)
{
    uint64_t n = w->last.retired - w->first.retired;
    return n ? (double)(w->last.delay_us - w->first.delay_us) / n : 0;
}

static inline double ff_async_rate(const FFAsyncWindow *w)
{
    int64_t elapsed = ff_async_elapsed(w);
    /* Unordered worker completions cannot establish ordered output progress. */
    return elapsed > 0 ? (double)(w->last.retired - w->first.retired) / elapsed : 0;
}

static inline int ff_async_saturated(const FFAsyncWindow *w)
{
    int64_t elapsed = ff_async_elapsed(w);
    return elapsed > 0 && (double)w->limit_us / elapsed >= 0.65;
}

/* A single extra dispatch slot may add one retirement interval to owner
 * residence. Bound that cost; neither local age slope nor callbacks can waive
 * it. Whole-pipeline, pre-admission debt is validated separately by the host. */
static inline int ff_async_loaded_safe(const FFAsyncWindow *base, const FFAsyncWindow *trial)
{
    double rate = ff_async_rate(base);
    double interval = rate > 0 ? 1 / rate : 0;
    return interval > 0 && ff_async_mean_delay(trial) <=
               ff_async_mean_delay(base) * 1.10 + interval + 1000 &&
           trial->max_oldest_us <= base->max_oldest_us * 1.20 + 2 * interval + 4000;
}

static inline int ff_async_loaded_gain(const FFAsyncWindow *base, const FFAsyncWindow *trial)
{
    int caught_up = (double)trial->limit_us / ff_async_elapsed(trial) < 0.05 &&
                    trial->last.waiting_us < 4000;
    return ff_async_saturated(base) && ff_async_loaded_safe(base, trial) &&
           (ff_async_rate(trial) > ff_async_rate(base) * 1.025 ||
            (caught_up && ff_async_mean_delay(trial) <= ff_async_mean_delay(base) * 1.10 + 1000));
}

/* Failed directions stay parked under the same demand. Require two clean
 * windows with a material change, rather than treating persistent LIMIT itself
 * as a new reason to perturb a validated target every few seconds. */
static inline void ff_async_control_profile(FFAsyncControl *c, const FFAsyncWindow *w)
{
    int different;
    double before, after;
    if (!c->park_up && !c->park_down) return;
    if (!c->profile_valid || c->profile_target != c->target) {
        c->profile = *w;
        c->profile_target = c->target;
        c->profile_valid = 1;
        c->changed = 0;
        return;
    }
    different = ff_async_saturated(w) != ff_async_saturated(&c->profile);
    if (ff_async_saturated(w) && ff_async_saturated(&c->profile)) {
        before = ff_async_rate(&c->profile); after = ff_async_rate(w);
        different |= after < before * 0.80 || after > before * 1.20;
    } else {
        before = ff_async_mean_delay(&c->profile); after = ff_async_mean_delay(w);
        different |= after > before * 1.25 + 2000 || after + 2000 < before * 0.80;
    }
    c->changed = different ? c->changed + 1 : 0;
    if (c->changed >= 2) {
        c->park_up = c->park_down = c->profile_valid = c->changed = 0;
        c->failed_up = c->failed_down = 0;
        c->retry_up = c->retry_down = 0;
        c->stable_since = w->last.now;
    }
}

/* Local oldest age helps defer a downshift while debt is increasing. It is
 * censored and excludes pre-admission waiting, so it cannot validate growth. */
static inline double ff_async_age_slope(const FFAsyncWindow *w)
{
    int64_t elapsed = ff_async_elapsed(w);
    return elapsed > 0 ? (double)(w->last.oldest_us - w->first.oldest_us) / elapsed : 0;
}

static inline void ff_async_control_reset(FFAsyncControl *c)
{
    if (c->direction) {
        c->decision_window = c->window;
        if (c->target > c->previous) c->decreases++;
        else if (c->target < c->previous) c->increases++;
        c->rollbacks++;
        c->target = c->previous;
        c->decision = FF_ASYNC_INTERRUPTED;
    }
    c->direction = c->initialized = c->settled = c->loaded = c->verifying = c->repeated = c->warming = 0;
    c->park_up = c->park_down = c->profile_valid = c->changed = 0;
    c->failed_up = c->failed_down = 0;
    c->stable_since = c->retry_up = c->retry_down = 0;
}

/* Return the target delta. Incomparable/undersampled trials restore the last
 * validated target. They never silently commit the speculative setting. */
static inline int ff_async_control_finish(FFAsyncControl *c, FFAsyncSample s, int keep, int learn)
{
    int old = c->target, direction = c->direction;
    c->decision_window = c->window;
    if (!keep) {
        c->target = c->previous;
        c->rollbacks++;
        if (direction > 0) {
            c->decision = FF_ASYNC_UNDO_UP;
            if (learn && c->failed_up < 4) c->failed_up++;
            if (c->failed_up >= 2) c->park_up = 1;
        } else {
            c->decision = FF_ASYNC_UNDO_DOWN;
            if (learn && c->failed_down < 3) c->failed_down++;
            if (c->failed_down >= 2) c->park_down = 1;
        }
        if (learn) c->profile_valid = c->changed = 0;
    } else {
        if (direction > 0 && c->verifying) c->target = c->previous + 1;
        c->decision = direction > 0 ? FF_ASYNC_KEEP_UP : FF_ASYNC_KEEP_DOWN;
        c->failed_up = c->failed_down = 0;
        c->park_up = c->park_down = c->profile_valid = c->changed = 0;
    }
    if (c->target > old) c->increases++;
    if (c->target < old) c->decreases++;
    c->direction = c->settled = c->loaded = c->verifying = c->repeated = 0;
    c->stable_since = s.now;
    c->retry_up = s.now + (INT64_C(1000000) << c->failed_up);
    c->retry_down = s.now + (INT64_C(3000000) << c->failed_down);
    ff_async_window_start(&c->window, s);
    return c->target - old;
}

static inline int ff_async_control_sample(FFAsyncControl *c, FFAsyncSample s)
{
    FFAsyncWindow *w = &c->window;
    int64_t dt, elapsed, constrained, required_us;
    unsigned required_samples;
    uint64_t count;
    if (!c->initialized) {
        c->initialized = 1;
        c->warming = 1;
        c->warm_retired = s.retired + c->target;
        c->stable_since = s.now;
        ff_async_window_start(w, s);
        return 0;
    }
    dt = s.now - w->last.now;
    if (dt < 0) { ff_async_control_reset(c); return 0; }
    w->busy_us += dt * w->last.busy;
    switch (w->last.block) {
    case FF_ASYNC_LIMIT:
        c->limit_us += dt;
        w->limit_us += dt;
        /* Trapezoidal queue age includes time awaiting the next wakeup. */
        w->wait_area += (double)dt * ((double)w->last.waiting_us + s.waiting_us) / 2;
        break;
    case FF_ASYNC_SETUP: c->setup_us += dt; w->setup_us += dt; break;
    case FF_ASYNC_BUDGET: c->budget_us += dt; w->budget_us += dt; break;
    case FF_ASYNC_OUTPUT: c->output_us += dt; w->output_us += dt; break;
    }
    if (s.block == FF_ASYNC_LIMIT && w->last.block != FF_ASYNC_LIMIT)
        w->limit_events++;
    w->last = s;
    if (s.waiting_us > w->max_wait_us) w->max_wait_us = s.waiting_us;
    if (s.oldest_us > w->max_oldest_us) w->max_oldest_us = s.oldest_us;

    if (s.block == FF_ASYNC_DRAIN) {
        if (c->direction) return ff_async_control_finish(c, s, 0, 0);
        ff_async_window_start(w, s);
        c->stable_since = s.now;
        return 0;
    }
    if (c->warming) {
        if (s.retired >= c->warm_retired) {
            c->warming = 0;
            c->stable_since = s.now;
            ff_async_window_start(w, s);
        }
        return 0;
    }
    if (c->direction && !c->settled) {
        /* Already dispatched tasks retire naturally across a target change.
         * Their transition debt must not decide a downshift trial. */
        if (s.retired >= c->settle_retired) {
            c->settled = 1;
            ff_async_window_start(w, s);
        } else if (s.now - c->probe_since >= FF_ASYNC_WINDOW_MAX_US + 2 * ff_async_elapsed(&c->baseline))
            return ff_async_control_finish(c, s, 0, 0);
        return 0;
    }
    elapsed = ff_async_elapsed(w);
    count = s.retired - w->first.retired;
    /* A harmful downshift can build debt outside the decoder owner. After old
     * work settles, abort sustained new LIMIT waits promptly; keeping a lower
     * target still needs the full sample/latency comparison below. */
    if (c->direction < 0 && elapsed >= 200000 && count >= 4) {
        const FFAsyncWindow *b = &c->baseline;
        int new_waits = w->limit_us >= elapsed / 3 &&
            (double)w->limit_us / elapsed > (double)b->limit_us / ff_async_elapsed(b) + 0.15 &&
            w->max_wait_us > b->max_wait_us + 4000;
        /* Once both windows are saturated the cap duty cycle cannot rise
         * further. A falling ordered rate still builds pre-admission debt,
         * even if the smaller owner's task delay appears unchanged. */
        int lost_progress = b->limit_us >= ff_async_elapsed(b) / 2 &&
            w->limit_us >= elapsed / 2 && ff_async_rate(w) < ff_async_rate(b) * 0.90;
        if (new_waits || lost_progress)
            return ff_async_control_finish(c, s, 0,
                w->budget_us + w->output_us <= elapsed / 10);
    }
    required_us = c->loaded || ff_async_saturated(w) ? FF_ASYNC_LOADED_US : FF_ASYNC_WINDOW_US;
    required_samples = c->loaded || ff_async_saturated(w) ? FF_ASYNC_LOADED_SAMPLES : FF_ASYNC_MIN_SAMPLES;
    if (elapsed < required_us)
        return 0;
    if (count < required_samples) {
        int64_t deadline = 2 * ff_async_elapsed(&c->baseline);
        if (deadline < FF_ASYNC_WINDOW_MAX_US) deadline = FF_ASYNC_WINDOW_MAX_US;
        if (c->direction && elapsed >= deadline)
            return ff_async_control_finish(c, s, 0, 0);
        /* Sparse overloaded input must eventually earn enough samples too.
         * Only an unpressured baseline may expire without 16 task retirements. */
        if (!c->direction && elapsed >= FF_ASYNC_WINDOW_MAX_US && !w->limit_us)
            ff_async_window_start(w, s);
        return 0;
    }
    /* Setup is an intrinsic serial dependency: exclude it from LIMIT time,
     * but do not invalidate useful parallelism elsewhere in the same window. */
    constrained = w->budget_us + w->output_us;
    if (c->direction) {
        const FFAsyncWindow *b = &c->baseline;
        double before = ff_async_mean_delay(b), after = ff_async_mean_delay(w);
        double old_pressure = (double)b->limit_us / ff_async_elapsed(b);
        double pressure = (double)w->limit_us / elapsed;
        double old_wait = b->limit_us ? (double)b->wait_area / b->limit_us : 0;
        double wait = w->limit_us ? (double)w->wait_area / w->limit_us : 0;
        int valid = constrained <= elapsed / 10;
        int latency_ok = after <= before * 1.10 + 1000 &&
                         w->max_oldest_us <= b->max_oldest_us * 1.20 + 4000;
        int keep;
        if (c->verifying) {
            /* A -> B -> A: a candidate must beat both clean baselines. A
             * material baseline drift invalidates the comparison, not a
             * direction forever. Input-limited recovery also needs A to
             * exhibit the original pressure again. */
            double rate = ff_async_rate(w), old_rate = ff_async_rate(b);
            double faster = rate > old_rate ? rate : old_rate;
            double spread = rate > old_rate ? rate - old_rate : old_rate - rate;
            int caught_up = (double)c->candidate.limit_us / ff_async_elapsed(&c->candidate) < 0.05 &&
                            c->candidate.last.waiting_us < 4000;
            valid &= rate >= old_rate * 0.80 && rate <= old_rate * 1.20;
            keep = valid && ff_async_loaded_gain(b, &c->candidate) &&
                           ff_async_loaded_gain(w, &c->candidate) &&
                           (caught_up || c->candidate_floor > faster * 1.025 + spread);
        } else if (c->direction > 0 && c->loaded) {
            keep = valid && ff_async_loaded_gain(b, w);
            if (keep) {
                double rate = ff_async_rate(w);
                if (!c->repeated) {
                    /* Sustained progress: a single faster window may only
                     * reflect filling the newly admitted pipeline slot. */
                    c->candidate = *w;
                    c->candidate_floor = rate;
                    c->repeated = 1;
                    ff_async_window_start(w, s);
                    return 0;
                }
                if (rate < c->candidate_floor) c->candidate_floor = rate;
                ff_async_window_join(&c->candidate, w);
                c->decision_window = c->candidate;
                c->target = c->previous;
                c->decreases++;
                c->verifying = 1;
                c->settled = 0;
                c->probe_since = s.now;
                c->settle_retired = s.retired + s.pending;
                c->decision = FF_ASYNC_VERIFY_UP;
                ff_async_window_start(w, s);
                return -1;
            }
        } else if (c->direction > 0) {
            int caught_up = pressure < 0.05 && s.waiting_us < 4000;
            int waits_better = wait < old_wait * 0.90;
            int latency_better = after + 500 < before && after < before * 0.97;
            /* Oldest-age slope is sawtoothed and excludes pre-admission debt.
             * It must not bypass the actual task-delay gain requirement. */
            keep = valid && latency_ok && latency_better && (caught_up || waits_better);
        } else {
            /* Occupancy need not fall below half the target to try less work. */
            keep = valid && latency_ok && pressure <= old_pressure + 0.05 &&
                   wait <= old_wait * 1.10 + 1000 &&
                   ff_async_rate(w) >= ff_async_rate(b) * (c->loaded ? 0.98 : 0.95);
        }
        {
            int change = ff_async_control_finish(c, s, keep, valid);
            if (!valid) c->decision = FF_ASYNC_INTERRUPTED;
            return change;
        }
    }
    if (constrained <= elapsed / 10) {
        int direction = 0;
        ff_async_control_profile(c, w);
        if (c->target < c->maximum && !c->park_up && s.now >= c->retry_up &&
            w->limit_us >= elapsed / 8 && w->limit_events >= 3 && w->max_wait_us >= 4000)
            direction = 1;
        else if (c->target > c->minimum && !c->park_down && s.now >= c->retry_down &&
                 s.now - c->stable_since >= INT64_C(3000000) &&
                 ff_async_age_slope(w) <= 0.05 &&
                 /* With paced, non-backlogged input, avoid removing a slot
                  * already occupied almost continuously. Busy includes waits;
                  * this is an admission hint, not physical CPU utilization.
                  * Sustained backlog still permits probing a smaller target. */
                 (w->limit_us >= elapsed / 8 ||
                  (double)w->busy_us / elapsed < c->target - 1.10))
            direction = -1;
        if (direction) {
            c->baseline = *w;
            c->decision_window = *w;
            c->previous = c->target;
            c->target += direction;
            c->direction = direction;
            c->loaded = ff_async_saturated(w);
            c->verifying = 0;
            c->repeated = 0;
            c->settled = 0;
            c->probe_since = s.now;
            c->settle_retired = s.retired + s.pending;
            c->decision = direction > 0 ? FF_ASYNC_TRY_UP : FF_ASYNC_TRY_DOWN;
            if (direction > 0) c->increases++;
            else c->decreases++;
            ff_async_window_start(w, s);
            return direction;
        }
    }
    ff_async_window_start(w, s);
    return 0;
}
#endif

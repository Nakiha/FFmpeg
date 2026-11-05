/* Live asynchronous software decoding extension, LGPL-2.1-or-later. */
#include "config.h"
#include "live_trace_internal.h"
#include <string.h>
#include <time.h>
#include "async.h"
#include "async_budget.h"
#include "async_control.h"
#include "codec_internal.h"
#include "decode.h"
#include "internal.h"
#include "thread.h"
#include "libavutil/avassert.h"
#include "libavutil/common.h"
#include "libavutil/mem.h"
#include "libavutil/thread.h"
#include "libavutil/time.h"

#if HAVE_THREADS
struct AVCodecAsyncContext {
    AVCodecContext *decoder;
    pthread_t thread;
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    AVPacket **input;
    int64_t *input_us, work_packet_us;
    AVFrame **output;
    AVPacket *work_packet;
    AVFrame *work_frame;
    int capacity, input_head, input_count, output_head, output_count;
    int stop, flush_requested, input_closed, terminal;
    uint64_t generation;
    uint64_t packets_accepted, frames_received;
    void (*notify)(void *);
    void *opaque;
    int threads, auto_pending, minimum, maximum, target, budget_waiting;
    int *leases, lease_count;
    uint64_t budget_waits;
    FFAsyncControl control;
    AVCodecAsyncControlStats control_stats;
    AVCodecAsyncBudget *budget;
    AVCodecAsyncAutoStats auto_stats;
};

static void reconcile_budget(AVCodecAsyncContext *s, int busy)
{
    /* The coordinator is the only submitter. Worker states can only move toward
     * READY during the scan, so retaining busy slots cannot undercount work. */
    av_assert0(busy <= s->lease_count);
    while (s->lease_count > busy)
        ff_async_budget_release(s->budget, s->leases[--s->lease_count]);
}

static int acquire_budget(void *opaque)
{
    AVCodecAsyncContext *s = opaque;
    FFThreadAsyncStatus status;
    int ticket;
    ff_thread_async_status(s->decoder, &status);
    reconcile_budget(s, status.busy);
    ticket = ff_async_budget_take(s->budget);
    if (ticket == AVERROR(EAGAIN)) {
        s->budget_waits++;
        s->budget_waiting = 1;
        return 0;
    }
    if (ticket < 0)
        return ticket;
    av_assert0(s->lease_count < s->threads);
    s->leases[s->lease_count++] = ticket;
    s->budget_waiting = 0;
    return 1;
}

static int auto_tick(AVCodecAsyncContext *s, int have_packet)
{
    FFThreadAsyncStatus status;
    FFAsyncSample sample;
    FFAsyncControl *c = &s->control;
    int old_target = s->target, old_direction = c->direction, old_decision = c->decision;
    int64_t queued = 0;
    ff_thread_async_status(s->decoder, &status);
    reconcile_budget(s, status.busy);
    sample = (FFAsyncSample){ .now = av_gettime_relative(), .pending = status.pending,
        .busy = status.busy,
        .retired = status.retired, .delay_us = status.delay_us, .completed = status.completed,
        .waiting_us = status.waiting_us, .oldest_us = status.oldest_us, .block = status.block };
    pthread_mutex_lock(&s->mutex);
    if (have_packet && s->work_packet->data) queued = s->work_packet_us;
    if (s->input_count && s->input[s->input_head]->data &&
        (!queued || s->input_us[s->input_head] < queued)) queued = s->input_us[s->input_head];
    if (queued) sample.oldest_us = FFMAX(sample.oldest_us, sample.now - queued);
    if (s->output_count == s->capacity) sample.block = FF_ASYNC_OUTPUT;
    if (s->terminal || s->flush_requested) sample.block = FF_ASYNC_DRAIN;
    ff_async_control_sample(c, sample);
    s->target = c->target;
    s->auto_stats.inflight = status.pending;
    s->auto_stats.busy = status.busy;
    s->auto_stats.leased = s->lease_count;
    s->auto_stats.completed = status.completed;
    s->auto_stats.budget_waits = s->budget_waits;
    s->auto_stats.target = c->target;
    s->auto_stats.peak_target = FFMAX(s->auto_stats.peak_target, c->target);
    s->auto_stats.increases = c->increases;
    s->auto_stats.decreases = c->decreases;
    s->auto_stats.probe_rollbacks = c->rollbacks;
    s->control_stats.version = AVCODEC_ASYNC_CONTROL_VERSION;
    s->control_stats.block_reason = sample.block;
    s->control_stats.probe_direction = c->direction;
    s->control_stats.limit_wait_us = c->limit_us;
    s->control_stats.setup_wait_us = c->setup_us;
    s->control_stats.budget_wait_us = c->budget_us;
    s->control_stats.output_wait_us = c->output_us;
    s->control_stats.packet_wait_us = sample.waiting_us;
    s->control_stats.oldest_task_us = sample.oldest_us;
    s->control_stats.retired = sample.retired;
    if (old_target != c->target || old_direction != c->direction || old_decision != c->decision) {
        FFAsyncWindow *w = &c->decision_window;
        uint64_t sequence = ++s->control_stats.event_sequence;
        AVCodecAsyncControlEvent *e = &s->control_stats.events[(sequence - 1) % AVCODEC_ASYNC_CONTROL_HISTORY];
        *e = (AVCodecAsyncControlEvent){ .sequence = sequence, .monotonic_us = sample.now,
            .previous = old_target, .target = c->target, .decision = c->decision,
            .window_us = ff_async_elapsed(w), .limit_wait_us = w->limit_us,
            .mean_task_us = ff_async_mean_delay(w), .oldest_task_us = w->max_oldest_us,
            .retired = w->last.retired - w->first.retired };
        s->control_stats.event_count = FFMIN(sequence, AVCODEC_ASYNC_CONTROL_HISTORY);
    }
    pthread_mutex_unlock(&s->mutex);
    if (old_target != c->target)
        ff_thread_async_control(s->decoder, c->target, acquire_budget);
    return old_target != c->target;
}

static void wake_locked(AVCodecAsyncContext *s)
{
    s->generation++;
    pthread_cond_signal(&s->cond);
}

static void codec_progress(void *opaque)
{
    AVCodecAsyncContext *s = opaque;
    pthread_mutex_lock(&s->mutex);
    wake_locked(s);
    pthread_mutex_unlock(&s->mutex);
}

static void notify_frontend(AVCodecAsyncContext *s)
{
    if (s->notify)
        s->notify(s->opaque);
}

static void clear_queues(AVCodecAsyncContext *s)
{
    int i;
    for (i = 0; i < s->capacity; i++) {
        av_packet_unref(s->input[i]);
        av_frame_unref(s->output[i]);
    }
    s->input_head = s->input_count = s->output_head = s->output_count = 0;
}

static void set_terminal(AVCodecAsyncContext *s, int error)
{
    pthread_mutex_lock(&s->mutex);
    s->terminal = error;
    pthread_mutex_unlock(&s->mutex);
    notify_frontend(s);
}

static void *async_coordinator(void *opaque)
{
    AVCodecAsyncContext *s = opaque;
    AVPacket *packet = s->work_packet;
    AVFrame *frame = s->work_frame;
    int have_packet = 0;

    for (;;) {
        uint64_t observed;
        int space, terminal, popped = 0, progressed = 0, ret;
        pthread_mutex_lock(&s->mutex);
        observed = s->generation;
        if (s->stop) {
            pthread_mutex_unlock(&s->mutex);
            break;
        }
        if (s->auto_pending) {
            s->auto_pending = 0;
            pthread_mutex_unlock(&s->mutex);
            ff_thread_async_control(s->decoder, s->target, acquire_budget);
            continue;
        }
        if (s->budget) {
            pthread_mutex_unlock(&s->mutex);
            auto_tick(s, have_packet);
            pthread_mutex_lock(&s->mutex);
            observed = s->generation;
            if (s->stop) { pthread_mutex_unlock(&s->mutex); break; }
        }
        if (s->flush_requested) {
            pthread_mutex_unlock(&s->mutex);
            av_packet_unref(packet);
            av_frame_unref(frame);
            have_packet = 0;
            avcodec_flush_buffers(s->decoder);
            ff_async_control_reset(&s->control);
            s->work_packet_us = 0;
            s->budget_waiting = 0;
            pthread_mutex_lock(&s->mutex);
            clear_queues(s);
            s->input_closed = s->terminal = s->flush_requested = 0;
            wake_locked(s);
            pthread_cond_broadcast(&s->cond);
            pthread_mutex_unlock(&s->mutex);
            notify_frontend(s);
            continue;
        }
        terminal = s->terminal;
        space = s->output_count < s->capacity;
        if (!terminal && !have_packet && s->input_count && space) {
            s->work_packet_us = s->input_us[s->input_head];
            av_packet_move_ref(packet, s->input[s->input_head]);
            s->input_head = (s->input_head + 1) % s->capacity;
            s->input_count--;
            have_packet = popped = 1;
        }
        pthread_mutex_unlock(&s->mutex);
        if (popped)
            notify_frontend(s); /* Input capacity became available. */
        if (!terminal && space) {
            if (have_packet) {
                s->decoder->internal->async_submit_us = s->work_packet_us;
                ret = avcodec_send_packet(s->decoder, packet->data ? packet : NULL);
                if (ret == 0) {
                    av_packet_unref(packet);
                    have_packet = 0;
                    progressed = 1;
                } else if (ret != AVERROR(EAGAIN)) {
                    set_terminal(s, ret);
                    continue;
                }
            }
            ret = avcodec_receive_frame(s->decoder, frame);
            if (ret == 0) {
                AVLiveDecodeTrace *tr=ff_live_trace(frame);
                if(tr)FF_LIVE_SET(tr,async_queued_us,av_gettime_relative());
                pthread_mutex_lock(&s->mutex);
                av_frame_move_ref(s->output[(s->output_head + s->output_count) % s->capacity], frame);
                s->output_count++;
                pthread_mutex_unlock(&s->mutex);
                notify_frontend(s);
                progressed = 1;
            } else if (ret != AVERROR(EAGAIN)) {
                set_terminal(s, ret);
                continue;
            }
        }
        /* Capture an actual dispatch refusal before sleeping; the next wake
         * closes its interval after revalidating head/setup/output readiness. */
        if (s->budget && auto_tick(s, have_packet)) progressed = 1;
        if (progressed)
            continue;
        pthread_mutex_lock(&s->mutex);
        /* Progress can arrive while codec calls run outside the queue lock. */
        while (s->generation == observed && !s->stop && !s->flush_requested) {
            if (s->budget && !s->terminal &&
                (s->budget_waiting || s->target > s->minimum || s->input_count || have_packet ||
                 s->control.window.last.pending || s->control.direction)) {
                struct timespec until;
                int64_t us = av_gettime() + (s->budget_waiting ? 2000 : 50000);
                until.tv_sec = us / 1000000;
                until.tv_nsec = (us % 1000000) * 1000;
                if (pthread_cond_timedwait(&s->cond, &s->mutex, &until) == ETIMEDOUT)
                    break;
            } else
                pthread_cond_wait(&s->cond, &s->mutex);
        }
        pthread_mutex_unlock(&s->mutex);
    }
    return NULL;
}

int avcodec_async_create(AVCodecAsyncContext **out, AVCodecContext **decoder,
                         int capacity, void (*notify)(void *), void *opaque)
{
    AVCodecAsyncContext *s;
    AVCodecContext *ctx;
    int ret, i;
    if (!out || *out || !decoder || !(ctx = *decoder) || !avcodec_is_open(ctx) ||
        capacity < 1 || capacity > 1024 ||
        !(ctx->active_thread_type & FF_THREAD_FRAME) || ctx->thread_count < 2 ||
        ctx->hw_device_ctx || ctx->hw_frames_ctx || ctx->hwaccel ||
        ffcodec(ctx->codec)->bsfs ||
        ctx->get_format != avcodec_default_get_format ||
        (strcmp(ctx->codec->name, "h264") && strcmp(ctx->codec->name, "hevc")) ||
        !ff_decode_async_is_fresh(ctx))
        return AVERROR(EINVAL);
    s = av_mallocz(sizeof(*s));
    if (!s)
        return AVERROR(ENOMEM);
    s->capacity = capacity;
    s->threads = ctx->thread_count;
    s->control_stats.version = AVCODEC_ASYNC_CONTROL_VERSION;
    s->auto_stats.maximum = s->auto_stats.target = s->auto_stats.peak_target = ctx->thread_count;
    s->decoder = ctx;
    s->notify = notify;
    s->opaque = opaque;
    s->input = av_calloc(capacity, sizeof(*s->input));
    s->input_us = av_calloc(capacity, sizeof(*s->input_us));
    s->output = av_calloc(capacity, sizeof(*s->output));
    s->work_packet = av_packet_alloc();
    s->work_frame = av_frame_alloc();
    if (!s->input || !s->input_us || !s->output || !s->work_packet || !s->work_frame) {
        ret = AVERROR(ENOMEM);
        goto fail_alloc;
    }
    for (i = 0; i < capacity; i++) {
        s->input[i] = av_packet_alloc();
        s->output[i] = av_frame_alloc();
        if (!s->input[i] || !s->output[i]) {
            ret = AVERROR(ENOMEM);
            goto fail_alloc;
        }
    }
    ret = pthread_mutex_init(&s->mutex, NULL);
    if (ret) {
        ret = AVERROR(ret);
        goto fail_alloc;
    }
    ret = pthread_cond_init(&s->cond, NULL);
    if (ret) {
        ret = AVERROR(ret);
        goto fail_mutex;
    }
    ret = ff_thread_async_enable(ctx, codec_progress, s);
    if (ret < 0)
        goto fail_cond;
    ret = pthread_create(&s->thread, NULL, async_coordinator, s);
    if (ret) {
        ff_thread_async_enable(ctx, NULL, NULL);
        ret = AVERROR(ret);
        goto fail_cond;
    }
    *decoder = NULL;
    *out = s;
    return 0;
fail_cond:
    pthread_cond_destroy(&s->cond);
fail_mutex:
    pthread_mutex_destroy(&s->mutex);
fail_alloc:
    for (i = 0; i < capacity; i++) {
        if (s->input)
            av_packet_free(&s->input[i]);
        if (s->output)
            av_frame_free(&s->output[i]);
    }
    av_free(s->input);
    av_free(s->input_us);
    av_free(s->output);
    av_packet_free(&s->work_packet);
    av_frame_free(&s->work_frame);
    av_free(s);
    return ret;
}

int avcodec_async_send_packet(AVCodecAsyncContext *s, const AVPacket *packet)
{
    int ret = 0;
    if (!s || (packet && (!packet->buf || !packet->data || packet->size <= 0)))
        return AVERROR(EINVAL);
    pthread_mutex_lock(&s->mutex);
    if (s->terminal)
        ret = s->terminal;
    else if (s->input_closed)
        ret = AVERROR_EOF;
    else if (s->input_count == s->capacity)
        ret = AVERROR(EAGAIN);
    else {
        if (packet)
            ret = av_packet_ref(s->input[(s->input_head + s->input_count) % s->capacity], packet);
        if (ret == 0) {
            s->input_us[(s->input_head + s->input_count) % s->capacity] = packet ? av_gettime_relative() : 0;
            s->input_count++;
            if (!packet)
                s->input_closed = 1;
            else
                s->packets_accepted++;
            wake_locked(s);
        }
    }
    pthread_mutex_unlock(&s->mutex);
    return ret;
}

int avcodec_async_receive_frame(AVCodecAsyncContext *s, AVFrame *frame)
{
    int ret = 0;
    if (!s || !frame)
        return AVERROR(EINVAL);
    av_frame_unref(frame);
    pthread_mutex_lock(&s->mutex);
    if (s->output_count) {
        av_frame_move_ref(frame, s->output[s->output_head]);
        AVLiveDecodeTrace *tr=ff_live_trace(frame);
        if(tr)FF_LIVE_SET(tr,frontend_us,av_gettime_relative());
        s->output_head = (s->output_head + 1) % s->capacity;
        s->output_count--;
        s->frames_received++;
        wake_locked(s);
    } else
        ret = s->terminal ? s->terminal : AVERROR(EAGAIN);
    pthread_mutex_unlock(&s->mutex);
    return ret;
}

int avcodec_async_flush(AVCodecAsyncContext *s)
{
    if (!s)
        return AVERROR(EINVAL);
    pthread_mutex_lock(&s->mutex);
    s->flush_requested = 1;
    wake_locked(s);
    while (s->flush_requested)
        pthread_cond_wait(&s->cond, &s->mutex);
    pthread_mutex_unlock(&s->mutex);
    return 0;
}

int avcodec_async_get_early_output_stats(AVCodecAsyncContext *s, AVCodecEarlyOutputStats *stats)
{
    return s ? avcodec_get_early_output_stats(s->decoder, stats) : AVERROR(EINVAL);
}

int avcodec_async_get_stats(AVCodecAsyncContext *s, AVCodecAsyncStats *stats)
{
    if (!s || !stats)
        return AVERROR(EINVAL);
    pthread_mutex_lock(&s->mutex);
    stats->packets_accepted = s->packets_accepted;
    stats->frames_received = s->frames_received;
    pthread_mutex_unlock(&s->mutex);
    ff_thread_async_stats(s->decoder, &stats->peak_inflight, &stats->peak_active_workers);
    return 0;
}

int avcodec_async_enable_auto_start(AVCodecAsyncContext *s, int minimum, int initial,
                                   AVCodecAsyncBudget *budget)
{
    AVCodecAsyncBudget *retained = NULL;
    int *leases, ret = 0;
    if (!s || minimum < 0 || minimum > s->threads || initial < 0 || initial > 256)
        return AVERROR(EINVAL);
    if (!minimum) minimum = FFMIN(2, s->threads);
    leases = av_malloc_array(s->threads, sizeof(*leases));
    if (!leases) return AVERROR(ENOMEM);
    if (budget) retained = ff_async_budget_ref(budget);
    else ret = ff_async_budget_default(&retained);
    if (ret < 0) { av_free(leases); return ret; }
    pthread_mutex_lock(&s->mutex);
    if (s->budget || s->packets_accepted || s->input_closed || s->terminal) {
        ret = AVERROR(EINVAL);
    } else {
        s->budget = retained;
        s->leases = leases;
        s->maximum = FFMIN(s->threads, ff_async_budget_slots(retained));
        minimum = FFMIN(minimum, s->maximum);
        s->minimum = s->target = minimum;
        ff_async_control_init(&s->control, minimum, s->maximum);
        if (initial) s->target = s->control.target = av_clip(initial, minimum, s->maximum);
        s->auto_pending = 1;
        s->auto_stats = (AVCodecAsyncAutoStats){ .enabled = 1, .minimum = minimum,
            .maximum = s->maximum, .target = s->target, .peak_target = s->target,
            .budget_slots = ff_async_budget_slots(retained) };
        wake_locked(s);
    }
    pthread_mutex_unlock(&s->mutex);
    if (ret < 0) { av_free(leases); avcodec_async_budget_free(&retained); }
    return ret;
}

int avcodec_async_enable_auto(AVCodecAsyncContext *s, int minimum, AVCodecAsyncBudget *budget)
{
    return avcodec_async_enable_auto_start(s, minimum, 0, budget);
}

int avcodec_async_get_control_stats(AVCodecAsyncContext *s,
                                  AVCodecAsyncControlStats *stats, size_t size)
{
    int i;
    if (!s || !stats || size != sizeof(*stats)) return AVERROR(EINVAL);
    pthread_mutex_lock(&s->mutex);
    *stats = s->control_stats;
    for (i = 0; i < stats->event_count; i++)
        stats->events[i] = s->control_stats.events[(stats->event_sequence - stats->event_count + i) %
                                                  AVCODEC_ASYNC_CONTROL_HISTORY];
    pthread_mutex_unlock(&s->mutex);
    return 0;
}

int avcodec_async_get_auto_stats(AVCodecAsyncContext *s, AVCodecAsyncAutoStats *stats)
{
    if (!s || !stats) return AVERROR(EINVAL);
    pthread_mutex_lock(&s->mutex);
    *stats = s->auto_stats;
    stats->input_queue = s->input_count;
    stats->output_queue = s->output_count;
    pthread_mutex_unlock(&s->mutex);
    return 0;
}

void avcodec_async_free(AVCodecAsyncContext **ps)
{
    AVCodecAsyncContext *s;
    int i;
    if (!ps || !(s = *ps))
        return;
    *ps = NULL;
    pthread_mutex_lock(&s->mutex);
    s->stop = 1;
    wake_locked(s);
    pthread_mutex_unlock(&s->mutex);
    pthread_join(s->thread, NULL);
    /* Worker progress callbacks still reference s until all codec workers join. */
    avcodec_free_context(&s->decoder);
    if (s->budget) {
        reconcile_budget(s, 0);
        avcodec_async_budget_free(&s->budget);
        av_free(s->leases);
    }
    for (i = 0; i < s->capacity; i++) {
        av_packet_free(&s->input[i]);
        av_frame_free(&s->output[i]);
    }
    av_free(s->input);
    av_free(s->input_us);
    av_free(s->output);
    av_packet_free(&s->work_packet);
    av_frame_free(&s->work_frame);
    pthread_cond_destroy(&s->cond);
    pthread_mutex_destroy(&s->mutex);
    av_free(s);
}
#else
int avcodec_async_create(AVCodecAsyncContext **out, AVCodecContext **decoder,
                         int capacity, void (*notify)(void *), void *opaque)
{ return AVERROR(ENOSYS); }
int avcodec_async_send_packet(AVCodecAsyncContext *s, const AVPacket *packet)
{ return AVERROR(ENOSYS); }
int avcodec_async_receive_frame(AVCodecAsyncContext *s, AVFrame *frame)
{ return AVERROR(ENOSYS); }
int avcodec_async_flush(AVCodecAsyncContext *s)
{ return AVERROR(ENOSYS); }
int avcodec_async_get_early_output_stats(AVCodecAsyncContext *s, AVCodecEarlyOutputStats *stats)
{
    return AVERROR(ENOSYS);
}

int avcodec_async_get_stats(AVCodecAsyncContext *s, AVCodecAsyncStats *stats)
{ return AVERROR(ENOSYS); }
void avcodec_async_free(AVCodecAsyncContext **s) {}
int avcodec_async_enable_auto(AVCodecAsyncContext *s, int minimum, AVCodecAsyncBudget *budget)
{ return AVERROR(ENOSYS); }
int avcodec_async_enable_auto_start(AVCodecAsyncContext *s, int minimum, int initial, AVCodecAsyncBudget *budget)
{ return AVERROR(ENOSYS); }
int avcodec_async_get_auto_stats(AVCodecAsyncContext *s, AVCodecAsyncAutoStats *stats)
{ return AVERROR(ENOSYS); }
int avcodec_async_get_control_stats(AVCodecAsyncContext *s, AVCodecAsyncControlStats *stats, size_t size)
{ return AVERROR(ENOSYS); }
#endif

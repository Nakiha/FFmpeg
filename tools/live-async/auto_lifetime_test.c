/* Concurrent default-budget creation / active-close stress. Linux test only. */
#define _POSIX_C_SOURCE 200809L
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include "libavcodec/async.h"
#include "libavformat/avformat.h"
#include "libavutil/time.h"

typedef struct Input { const AVCodec *decoder; const AVCodecParameters *parameters; const AVPacket *packet; } Input;
static atomic_int failed;
static atomic_int gate_closed, gate_entered;

static int gated_buffer(AVCodecContext *ctx, AVFrame *frame, int flags)
{
    atomic_store(&gate_entered, 1);
    while (atomic_load(&gate_closed)) av_usleep(1000);
    return avcodec_default_get_buffer2(ctx, frame, flags);
}

static int startup_targets(const Input *input)
{
    AVCodecAsyncBudget *budget = NULL;
    AVCodecAsyncContext *owner = NULL;
    AVCodecContext *ctx = NULL;
    AVCodecAsyncAutoStats stats;
    AVFrame *frame = av_frame_alloc();
    int ret = 0;
    if (!frame) return AVERROR(ENOMEM);
    for (int mode = 0; mode < 3; mode++) {
        if ((ret = avcodec_async_budget_create(&budget, mode == 2 ? 1 : 4, NULL)) < 0) goto end;
        ctx = avcodec_alloc_context3(input->decoder);
        if (!ctx) { ret = AVERROR(ENOMEM); goto end; }
        if ((ret = avcodec_parameters_to_context(ctx, input->parameters)) < 0) goto end;
        ctx->thread_count = 4; ctx->thread_type = FF_THREAD_FRAME;
        if ((ret = avcodec_open2(ctx, input->decoder, NULL)) < 0 ||
            (ret = avcodec_async_create(&owner, &ctx, 1, NULL, NULL)) < 0) goto end;
        if (avcodec_async_enable_auto_start(owner, 2, -1, budget) != AVERROR(EINVAL) ||
            avcodec_async_enable_auto_start(owner, 2, 257, budget) != AVERROR(EINVAL)) {
            ret = AVERROR_BUG; goto end;
        }
        ret = mode ? avcodec_async_enable_auto_start(owner, 2, mode == 2 ? 256 : 4, budget) :
                     avcodec_async_enable_auto(owner, 2, budget);
        if (ret < 0) goto end;
        avcodec_async_get_auto_stats(owner, &stats);
        if (stats.minimum != (mode == 2 ? 1 : 2) || stats.target != (mode == 2 ? 1 : mode ? 4 : 2) ||
            stats.maximum != (mode == 2 ? 1 : 4) || stats.peak_target != stats.target ||
            avcodec_async_enable_auto_start(owner, 2, 4, budget) != AVERROR(EINVAL)) {
            ret = AVERROR_BUG; goto end;
        }
        if ((ret = avcodec_async_send_packet(owner, input->packet)) < 0) goto end;
        int closed = 0, eof = 0, frames = 0;
        int64_t deadline = av_gettime_relative() + 3000000;
        while (!eof && av_gettime_relative() < deadline) {
            if (!closed) {
                ret = avcodec_async_send_packet(owner, NULL);
                if (ret >= 0) closed = 1;
                else if (ret != AVERROR(EAGAIN)) goto end;
            }
            ret = avcodec_async_receive_frame(owner, frame);
            if (ret >= 0) { frames++; av_frame_unref(frame); }
            else if (ret == AVERROR_EOF) eof = 1;
            else if (ret != AVERROR(EAGAIN)) goto end;
            if (!eof) av_usleep(1000);
        }
        if (!closed || !eof || frames != 1) { ret = AVERROR_BUG; goto end; }
        ret = 0;
        avcodec_async_free(&owner); avcodec_async_budget_free(&budget);
    }
end:
    avcodec_async_free(&owner); avcodec_free_context(&ctx); avcodec_async_budget_free(&budget);
    av_frame_free(&frame);
    if (ret >= 0) puts("PASS legacy minimum-as-start, separate startup hint, bounds, retry and budget clamp");
    return ret;
}

/* A full limit without another AU is not pressure. With a second AU, a
 * get_buffer2 gate is SETUP pressure, which another slot cannot resolve. */
static int dispatch_reasons(const Input *input)
{
    AVCodecContext *ctx = avcodec_alloc_context3(input->decoder);
    AVCodecAsyncContext *owner = NULL;
    AVCodecAsyncBudget *budget = NULL;
    AVCodecAsyncControlStats stats;
    AVFrame *frame = av_frame_alloc();
    int ret = AVERROR(ENOMEM);
    int64_t deadline;
    atomic_store(&gate_closed, 1); atomic_store(&gate_entered, 0);
    if (!ctx || !frame) goto end;
    if ((ret = avcodec_parameters_to_context(ctx, input->parameters)) < 0) goto end;
    ctx->thread_count = 4; ctx->thread_type = FF_THREAD_FRAME; ctx->get_buffer2 = gated_buffer;
    if ((ret = avcodec_open2(ctx, input->decoder, NULL)) < 0 ||
        (ret = avcodec_async_create(&owner, &ctx, 1, NULL, NULL)) < 0 ||
        (ret = avcodec_async_budget_create(&budget, 4, NULL)) < 0 ||
        (ret = avcodec_async_enable_auto(owner, 1, budget)) < 0 ||
        (ret = avcodec_async_send_packet(owner, input->packet)) < 0) goto end;
    deadline = av_gettime_relative() + 3000000;
    while (!atomic_load(&gate_entered) && av_gettime_relative() < deadline) av_usleep(1000);
    if (!atomic_load(&gate_entered)) { ret = AVERROR_BUG; goto end; }
    av_usleep(150000);
    if ((ret = avcodec_async_get_control_stats(owner, &stats, sizeof(stats))) < 0) goto end;
    if (stats.limit_wait_us || stats.block_reason != AVCODEC_ASYNC_INPUT) { ret = AVERROR_BUG; goto end; }
    stats.version = -1;
    if (avcodec_async_get_control_stats(owner, &stats, sizeof(stats) - 1) != AVERROR(EINVAL) ||
        stats.version != -1) { ret = AVERROR_BUG; goto end; }
    if ((ret = avcodec_async_send_packet(owner, input->packet)) < 0) goto end;
    deadline = av_gettime_relative() + 3000000;
    do {
        avcodec_async_get_control_stats(owner, &stats, sizeof(stats));
        if (stats.setup_wait_us >= 100000) break;
        av_usleep(1000);
    } while (av_gettime_relative() < deadline);
    if (stats.block_reason != AVCODEC_ASYNC_SETUP || stats.limit_wait_us || stats.setup_wait_us < 100000) {
        ret = AVERROR_BUG; goto end;
    }
    atomic_store(&gate_closed, 0);
    if ((ret = avcodec_async_flush(owner)) < 0 || (ret = avcodec_async_send_packet(owner, NULL)) < 0) goto end;
    deadline = av_gettime_relative() + 3000000;
    do {
        ret = avcodec_async_receive_frame(owner, frame);
        if (ret != AVERROR(EAGAIN)) break;
        av_usleep(1000);
    } while (av_gettime_relative() < deadline);
    ret = ret == AVERROR_EOF ? 0 : AVERROR_BUG;
end:
    atomic_store(&gate_closed, 0);
    avcodec_async_free(&owner); avcodec_free_context(&ctx);
    avcodec_async_budget_free(&budget); av_frame_free(&frame);
    if (ret >= 0) puts("PASS capacity-one empty-limit/setup classification, size-checked diagnostics, staged-packet flush");
    return ret;
}

/* Force an owner to prefetch a packet but fail budget acquisition. Flushing
 * that owner must discard the prefetched packet as well as its public queues. */
static int flush_budget_waiter(const Input *input)
{
    AVCodecAsyncBudget *budget = NULL;
    AVCodecAsyncContext *owners[2] = { NULL, NULL };
    AVCodecContext *ctx = NULL;
    AVFrame *frame = av_frame_alloc();
    AVCodecAsyncAutoStats stats;
    int ret = AVERROR_BUG;
    int64_t deadline;
    atomic_store(&gate_closed, 1);
    atomic_store(&gate_entered, 0);
    if (!frame) { ret = AVERROR(ENOMEM); goto end; }
    if ((ret = avcodec_async_budget_create(&budget, 1, NULL)) < 0) goto end;
    for (int i = 0; i < 2; i++) {
        ctx = avcodec_alloc_context3(input->decoder);
        if (!ctx) { ret = AVERROR(ENOMEM); goto end; }
        if ((ret = avcodec_parameters_to_context(ctx, input->parameters)) < 0) goto end;
        ctx->thread_count = 2; ctx->thread_type = FF_THREAD_FRAME;
        if (!i) ctx->get_buffer2 = gated_buffer;
        if ((ret = avcodec_open2(ctx, input->decoder, NULL)) < 0 ||
            (ret = avcodec_async_create(&owners[i], &ctx, 1, NULL, NULL)) < 0 ||
            (ret = avcodec_async_enable_auto(owners[i], 1, budget)) < 0) goto end;
    }
    if ((ret = avcodec_async_send_packet(owners[0], input->packet)) < 0) goto end;
    deadline = av_gettime_relative() + 3000000;
    while (!atomic_load(&gate_entered) && av_gettime_relative() < deadline) av_usleep(1000);
    if (!atomic_load(&gate_entered)) { ret = AVERROR_BUG; goto end; }
    if ((ret = avcodec_async_send_packet(owners[1], input->packet)) < 0) goto end;
    deadline = av_gettime_relative() + 3000000;
    do {
        avcodec_async_get_auto_stats(owners[1], &stats);
        if (stats.budget_waits) break;
        av_usleep(1000);
    } while (av_gettime_relative() < deadline);
    if (!stats.budget_waits) { ret = AVERROR_BUG; goto end; }
    if ((ret = avcodec_async_flush(owners[1])) < 0) goto end;
    atomic_store(&gate_closed, 0);
    avcodec_async_free(&owners[0]);
    if ((ret = avcodec_async_send_packet(owners[1], NULL)) < 0) goto end;
    deadline = av_gettime_relative() + 3000000;
    do {
        ret = avcodec_async_receive_frame(owners[1], frame);
        if (ret != AVERROR(EAGAIN)) break;
        av_usleep(1000);
    } while (av_gettime_relative() < deadline);
    if (ret != AVERROR_EOF)
        fprintf(stderr, "Budget waiter drain after flush: %d (expected EOF, zero means a stale frame)\n", ret);
    ret = ret == AVERROR_EOF ? 0 : AVERROR_BUG;
end:
    atomic_store(&gate_closed, 0);
    avcodec_async_free(&owners[0]); avcodec_async_free(&owners[1]);
    avcodec_async_budget_free(&budget); avcodec_free_context(&ctx);
    av_frame_free(&frame);
    if (ret >= 0) puts("PASS shared-budget waiter flush discards prefetched packet before empty drain");
    return ret;
}

static void *run(void *opaque)
{
    const Input *input = opaque;
    for (int i = 0; i < 20; i++) {
        AVCodecContext *ctx = avcodec_alloc_context3(input->decoder);
        AVCodecAsyncContext *owner = NULL;
        int ret = ctx ? avcodec_parameters_to_context(ctx, input->parameters) : AVERROR(ENOMEM);
        if (ret >= 0) {
            ctx->thread_count = 2; ctx->thread_type = FF_THREAD_FRAME;
            ret = avcodec_open2(ctx, input->decoder, NULL);
        }
        if (ret >= 0) ret = avcodec_async_create(&owner, &ctx, 1, NULL, NULL);
        if (ret >= 0) ret = avcodec_async_enable_auto(owner, 1, NULL);
        if (ret >= 0) ret = avcodec_async_send_packet(owner, input->packet);
        if (i % 2) av_usleep(1000);
        avcodec_async_free(&owner); avcodec_free_context(&ctx);
        if (ret < 0) { atomic_store(&failed, 1); break; }
    }
    return NULL;
}

int main(int argc, char **argv)
{
    AVFormatContext *format = NULL;
    AVPacket *packet = av_packet_alloc();
    Input input = { 0 };
    pthread_t threads[8];
    int ret, stream, started = 0;
    if (argc != 2 || !packet) return 2;
    av_log_set_level(AV_LOG_ERROR);
    if ((ret = avformat_open_input(&format, argv[1], NULL, NULL)) < 0 ||
        (ret = avformat_find_stream_info(format, NULL)) < 0) goto end;
    stream = av_find_best_stream(format, AVMEDIA_TYPE_VIDEO, -1, -1, &input.decoder, 0);
    if (stream < 0) { ret = stream; goto end; }
    while ((ret = av_read_frame(format, packet)) >= 0) {
        if (packet->stream_index == stream) break;
        av_packet_unref(packet);
    }
    if (ret < 0) goto end;
    input.parameters = format->streams[stream]->codecpar; input.packet = packet;
    if ((ret = startup_targets(&input)) < 0) goto end;
    if ((ret = dispatch_reasons(&input)) < 0) goto end;
    if ((ret = flush_budget_waiter(&input)) < 0) goto end;
    for (; started < 8; started++) {
        ret = pthread_create(&threads[started], NULL, run, &input);
        if (ret) { atomic_store(&failed, 1); break; }
    }
    for (int i = 0; i < started; i++) pthread_join(threads[i], NULL);
    ret = atomic_load(&failed) ? AVERROR_UNKNOWN : 0;
    if (ret >= 0) puts("PASS 8 concurrent callers, 160 default-budget owner create/active-close lifetimes");
end:
    av_packet_free(&packet); avformat_close_input(&format);
    return ret < 0 ? 1 : 0;
}

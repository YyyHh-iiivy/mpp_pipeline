#include "mpp_pipeline.h"
#include "mpp_time.h"

static pipeline_worker ai_worker;

/* 每次取帧成功恰好调用一次检测，dump 与 process 共用计数。 */
typedef struct {
    k_u32 frames;
    k_u32 dump_fail;
    k_u32 release_fail;
} ai_counts;

typedef struct {
    k_u64 start_ms;
    k_u64 health_start_ms;
    k_u64 last_frame_ms;
    ai_counts total;
    ai_counts health;
} ai_motion_stats;

static k_bool ai_motion_wait_until_next_acquire(k_u64 deadline_ms)
{
    while (ai_worker.running && g_running) {
        k_u64 now = monotonic_ms();
        if (now >= deadline_ms)
            return K_TRUE;

        k_u64 remaining = deadline_ms - now;
        rt_thread_mdelay(remaining > AI_MOTION_WAIT_SLICE_MS ? AI_MOTION_WAIT_SLICE_MS : remaining);
    }
    return K_FALSE;
}

static void ai_motion_log_health(ai_motion_stats *stats)
{
    k_u64 now = monotonic_ms();
    k_u64 elapsed = now - stats->health_start_ms;
    if (elapsed < AI_HEALTH_INTERVAL_MS)
        return;

    const ai_counts *counts = &stats->health;
    double fps = counts->frames * 1000.0 / elapsed;
    k_u64 age = stats->last_frame_ms ? now - stats->last_frame_ms : elapsed;
    LOG("[health:ai] uptime_s=%llu dump_fps=%.1f process_fps=%.1f dump_ok=%u dump_fail=%u release_fail=%u last_frame_age_ms=%llu",
        (now - stats->start_ms) / 1000ULL, fps, fps, counts->frames,
        counts->dump_fail, counts->release_fail, (unsigned long long)age);

    stats->health_start_ms = now;
    stats->health = (ai_counts){0};
}

/* 只有归还图像后才处理事件，OSD 失败也必须继续尝试快照。 */
static void handle_motion_event(const motion_event_msg *event)
{
    LOG("Motion detected: event_id=%u score=%u duration=%ums",
        event->event_id, event->motion_score, event->osd_duration_ms);
    k_s32 ret = osd_set_motion_visible(1, event->osd_duration_ms);
    if (ret)
        LOG("osd_set_motion_visible failed! event_id=%u ret=0x%x", event->event_id, ret);

    if (!event->request_snapshot)
        return;

    snapshot_request_msg snapshot_req = {
        .event_id = event->event_id,
        .frame_time_ms = event->detect_time_ms,
        .source_chn = VENC_CHN
    };
    snprintf(snapshot_req.path_hint, sizeof(snapshot_req.path_hint), "motion-event-%u", event->event_id);
    ret = stream_export_request_snapshot(&snapshot_req);
    if (ret)
        LOG("stream_export_request_snapshot failed! event_id=%u ret=0x%x", event->event_id, ret);
}

static void ai_motion_thread(void *arg)
{
    k_u32 timeout_count = 0;
    k_u64 next_acquire_ms = 0;
    ai_motion_stats stats = {.start_ms = monotonic_ms()};
    stats.health_start_ms = stats.start_ms;

    (void)arg;
    LOG("AI motion thread started");
    LOG("AI motion acquire config: dump_fps=%u process_fps=%u interval_ms=%u wait_slice_ms=%u state_diag=%u",
        (k_u32)AI_MOTION_ACQUIRE_FPS, (k_u32)AI_MOTION_ACQUIRE_FPS,
        (k_u32)AI_MOTION_ACQUIRE_INTERVAL_MS, (k_u32)AI_MOTION_WAIT_SLICE_MS,
        (k_u32)MOTION_STATE_DIAG_ENABLE);

    while (ai_worker.running && g_running) {
        ai_gray_frame_view frame;
        motion_event_msg event;
        k_bool has_event = K_FALSE;
        void *ai_frame_handle = NULL;

        osd_poll_auto_hide();
        if (!ai_motion_wait_until_next_acquire(next_acquire_ms))
            break;

        k_s32 ret = ai_frame_try_get(&frame, &ai_frame_handle);
        if (ret) {
            stats.total.dump_fail++;
            stats.health.dump_fail++;
            if ((timeout_count++ % 100) == 0)
                LOG("AI frame dump timeout/no frame ret=0x%x", ret);
        } else {
            timeout_count = 0;
            stats.total.frames++;
            stats.health.frames++;
            ret = motion_adapter_process(&frame, &event, &has_event);
            k_s32 release_ret = ai_frame_release(ai_frame_handle);
            stats.last_frame_ms = monotonic_ms();
            if (release_ret) {
                stats.total.release_fail++;
                stats.health.release_fail++;
                LOG("ai_frame_release failed! ret=0x%x", release_ret);
                has_event = K_FALSE;
            }
        }

        /* 包括失败尝试，从本次完成时刻起算，避免追赶式取帧。 */
        next_acquire_ms = monotonic_ms() + AI_MOTION_ACQUIRE_INTERVAL_MS;
        ai_motion_log_health(&stats);
        if (!ret && has_event && ai_worker.running && g_running)
            handle_motion_event(&event);
    }

    k_u64 elapsed = monotonic_ms() - stats.start_ms;
    double fps = elapsed ? stats.total.frames * 1000.0 / elapsed : 0.0;
    LOG("AI motion thread stopped, frames=%u dump_frames=%u processed_frames=%u skipped_frames=0 dump_fail=%u release_fail=%u actual_dump_fps=%.1f actual_process_fps=%.1f",
        stats.total.frames, stats.total.frames, stats.total.frames,
        stats.total.dump_fail, stats.total.release_fail, fps, fps);
    rt_sem_release(ai_worker.exited);
}

k_s32 ai_motion_thread_start(void)
{
    if (ai_worker.exited)
        return 0;

    k_s32 ret = ai_frame_channel_init();
    if (ret)
        return ret;

    ret = motion_adapter_init();
    if (ret)
        goto release_channel;

    ret = worker_start(&ai_worker, "ai_motion", "aidone", ai_motion_thread, RT_NULL, AI_THREAD_PRIORITY);
    if (!ret) {
        LOG("AI motion thread create OK");
        return 0;
    }

    motion_adapter_deinit();
release_channel:
    ai_frame_channel_deinit();
    return ret;
}

void ai_motion_thread_stop(void)
{
    if (!ai_worker.exited)
        return;

    if (!worker_stop(&ai_worker, "AI motion", AI_THREAD_EXIT_TIMEOUT_MS)) {
        LOG("AI motion thread still stopping; continue cleanup");
        return;
    }

    motion_adapter_deinit();
    ai_frame_channel_deinit();
    LOG("AI motion thread cleanup OK");
}

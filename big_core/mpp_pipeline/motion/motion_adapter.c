#include "mpp_pipeline.h"
#include "mpp_time.h"

#define MOTION_CONFIRM_FRAMES   3U
#define MOTION_CLEAR_FRAMES     5U
#define MOTION_EVENT_PERIOD_MS  4000U
#define MOTION_OSD_DURATION_MS  1000U

static k_u32 g_motion_event_id;
static k_u32 g_motion_hit_frames;
static k_u32 g_motion_clear_frames;
static k_bool g_motion_active;
static k_u64 g_last_motion_event_ms;

#if MOTION_STATE_DIAG_ENABLE
static void motion_adapter_log_state(const ai_gray_frame_view *frame,
                                     const motion_detect_result *result,
                                     const char *reason)
{
    LOG("[motion:state] frame=%llu score=%u is_motion=%u hit=%u clear=%u active=%u reason=%s",
        (unsigned long long)frame->frame_id,
        result->motion_score,
        result->is_motion,
        g_motion_hit_frames,
        g_motion_clear_frames,
        g_motion_active,
        reason);
}
#else
#define motion_adapter_log_state(frame, result, reason) ((void)0)
#endif

k_s32 motion_adapter_init(void)
{
    g_motion_event_id = 0;
    g_motion_hit_frames = 0;
    g_motion_clear_frames = 0;
    g_motion_active = K_FALSE;
    g_last_motion_event_ms = 0;
    LOG("Motion adapter ready");
    return 0;
}

/* 算法仅读取视图。适配层负责连续命中、解除和周期事件，线程负责副作用。 */
k_s32 motion_adapter_process(const ai_gray_frame_view *frame,
                             motion_event_msg *event,
                             k_bool *has_event)
{
    k_s32 ret;
    motion_detect_result result = {0};
    k_u64 now;

    if (!frame || !event || !has_event)
        return -1;

    memset(event, 0, sizeof(*event));
    *has_event = K_FALSE;

    ret = motion_detect_process(frame, &result);
    if (ret) {
        LOG("motion_detect_process failed! ret=0x%x", ret);
        return ret;
    }

    if (!result.is_motion) {
        g_motion_hit_frames = 0;
        if (g_motion_clear_frames < MOTION_CLEAR_FRAMES)
            g_motion_clear_frames++;
        if (g_motion_clear_frames >= MOTION_CLEAR_FRAMES)
            g_motion_active = K_FALSE;

        motion_adapter_log_state(frame, &result, g_motion_active ? "clear_wait" : "no_motion");
        return 0;
    }

    g_motion_clear_frames = 0;
    if (g_motion_hit_frames < MOTION_CONFIRM_FRAMES)
        g_motion_hit_frames++;
    if (g_motion_hit_frames < MOTION_CONFIRM_FRAMES) {
        motion_adapter_log_state(frame, &result, "confirm_wait");
        return 0;
    }

    now = monotonic_ms();
    if (g_motion_active && now - g_last_motion_event_ms < MOTION_EVENT_PERIOD_MS) {
        motion_adapter_log_state(frame, &result, "period_wait");
        return 0;
    }

    event->event_id = ++g_motion_event_id;
    event->detect_time_ms = now;
    event->motion_score = result.motion_score;
    event->osd_duration_ms = MOTION_OSD_DURATION_MS;
    event->request_snapshot = 1;
    *has_event = K_TRUE;
    g_motion_active = K_TRUE;
    g_last_motion_event_ms = event->detect_time_ms;
    motion_adapter_log_state(frame, &result, "event");

    return 0;
}

void motion_adapter_deinit(void)
{
    LOG("Motion adapter deinit");
}

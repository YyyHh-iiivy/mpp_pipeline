#include "mpp_pipeline.h"
#include "mpp_nalu_ipc.h"

#include "stream_export_backend.h"

#define LOCAL_LOG_FRAME_INTERVAL  30U
#define SNAPSHOT_PENDING_MAX      4U
#define SNAPSHOT_WAIT_IDR_FRAMES  (VENC_GOP + 2U)

static stream_export_mode export_mode;
static k_bool initialized;
static k_u32 local_frames;

/* AI 线程入队，取流线程选帧和出队。临界区外执行 SDK 调用与日志。 */
static struct {
    snapshot_request_msg requests[SNAPSHOT_PENDING_MAX];
    k_u32 head;
    k_u32 count;
    k_u32 wait_frames;
} snapshots;

static void reset_snapshots(void)
{
    rt_enter_critical();
    memset(&snapshots, 0, sizeof(snapshots));
    rt_exit_critical();
}

k_s32 stream_export_request_snapshot(const snapshot_request_msg *request)
{
    snapshot_request_msg req = request ? *request : (snapshot_request_msg){0};

    rt_enter_critical();
    k_u32 pending = snapshots.count;
    if (pending >= SNAPSHOT_PENDING_MAX) {
        rt_exit_critical();
        LOG("Snapshot request queue full, drop event_id=%u pending=%u", req.event_id, pending);
        return -1;
    }

    k_u32 tail = (snapshots.head + pending) % SNAPSHOT_PENDING_MAX;
    snapshots.requests[tail] = req;
    snapshots.wait_frames = 0;
    pending = ++snapshots.count;
    rt_exit_critical();

    LOG("Snapshot request queued: event_id=%u source_chn=%u pending=%u hint=%s",
        req.event_id, req.source_chn, pending, req.path_hint[0] ? req.path_hint : "motion");
    return 0;
}

static k_bool stream_export_has_header_pack(const k_venc_stream *stream)
{
    for (k_u32 i = 0; i < stream->pack_cnt; i++) {
        if (stream->pack[i].type == K_VENC_HEADER)
            return K_TRUE;
    }
    return K_FALSE;
}

static k_u32 snapshot_flags(const k_venc_stream *stream)
{
    k_bool has_header = stream_export_has_header_pack(stream);
    k_u32 flags = 0;

    rt_enter_critical();
    if (snapshots.count) {
        if (has_header || snapshots.wait_frames >= SNAPSHOT_WAIT_IDR_FRAMES)
            flags = MPP_NALU_IPC_FLAG_SNAPSHOT;
        else
            snapshots.wait_frames++;
    }
    rt_exit_critical();
    return flags;
}

/* 交付失败时保留队首，下一帧仍按自然 header 或等待上限选帧。 */
static void snapshot_delivered(k_u32 flags)
{
    snapshot_request_msg req = {0};

    rt_enter_critical();
    if (snapshots.count) {
        req = snapshots.requests[snapshots.head];
        snapshots.head = (snapshots.head + 1U) % SNAPSHOT_PENDING_MAX;
        snapshots.count--;
        snapshots.wait_frames = 0;
    }
    rt_exit_critical();

    if (export_mode == STREAM_EXPORT_DATAFIFO)
        LOG("Snapshot request delivered to DATAFIFO: event_id=%u reserved=0x%x", req.event_id, flags);
    else
        LOG("Snapshot mock IPC event: event_id=%u reserved=0x%x hint=%s",
            req.event_id, flags, req.path_hint[0] ? req.path_hint : "motion");
}

k_s32 stream_export_init(stream_export_mode mode)
{
    reset_snapshots();
    export_mode = mode;
    local_frames = 0;
    k_s32 ret = mode == STREAM_EXPORT_DATAFIFO ? stream_export_backend_init() : 0;
    initialized = (ret == 0);
    if (!ret)
        LOG("Stream export mode: %s", mode == STREAM_EXPORT_DATAFIFO ? "datafifo" : "local-log");
    return ret;
}

static void log_stream(const k_venc_stream *stream)
{
    for (k_u32 i = 0; i < stream->pack_cnt; i++) {
        const k_venc_pack *pack = &stream->pack[i];
        if (pack->type == K_VENC_HEADER) {
            LOG("Get NALU (SPS/PPS header), Size: %u bytes", pack->len);
            continue;
        }
        local_frames++;
        if (local_frames == 1 || local_frames % LOCAL_LOG_FRAME_INTERVAL == 0)
            LOG("Get NALU, Size: %u bytes  [frame #%u]", pack->len, local_frames);
    }
}

k_s32 stream_export_submit_venc_stream(k_u32 chn, const k_venc_stream *stream,
                                       stream_release_owner *release_owner)
{
    if (!release_owner)
        return -1;
    *release_owner = STREAM_RELEASE_BY_CALLER;
    if (!initialized || !stream || !stream->pack || !stream->pack_cnt)
        return -1;

    k_u32 flags = snapshot_flags(stream);
    if (export_mode == STREAM_EXPORT_DATAFIFO) {
        k_s32 ret = stream_export_backend_submit(chn, stream, flags);
        if (ret)
            return ret;
        /* WRITE_DONE 成功，pending 独占归还责任。 */
        *release_owner = STREAM_RELEASE_BY_PENDING;
    } else if (export_mode == STREAM_EXPORT_LOCAL_LOG) {
        log_stream(stream);
    } else {
        return 0;
    }

    if (flags & MPP_NALU_IPC_FLAG_SNAPSHOT)
        snapshot_delivered(flags);
    return 0;
}

k_s32 stream_export_flush(void)
{
    return initialized && export_mode == STREAM_EXPORT_DATAFIFO ? stream_export_backend_flush() : 0;
}

k_u32 stream_export_get_pending_count(void)
{
    return initialized && export_mode == STREAM_EXPORT_DATAFIFO ? stream_export_backend_pending_count() : 0;
}

void stream_export_deinit(void)
{
    if (!initialized)
        return;

    if (export_mode == STREAM_EXPORT_DATAFIFO)
        stream_export_backend_deinit();
    reset_snapshots();
    LOG("Stream export deinit");
    initialized = K_FALSE;
}

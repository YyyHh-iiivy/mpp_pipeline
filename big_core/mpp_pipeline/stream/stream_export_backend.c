#include "mpp_pipeline.h"
#include "mpp_nalu_ipc.h"
#include "mpp_time.h"
#include "datafifo_writer.h"
#include "venc_pending_streams.h"
#include "stream_export_backend.h"

#define VENC_PENDING_MAX 3U

static k_u64 export_next_seq;
static struct {
    k_u64 submitted, dropped, fifo_full, pending_full, write_fail, released;
    k_u64 last_seq, gap, read_seq, age_ms;
} export_stats;

static void stream_export_backend_log_pending(const char *reason, k_u32 avail)
{
    k_u64 now = monotonic_ms();
    k_bool found = K_FALSE;
    for (k_u32 i = 0; i < VENC_PENDING_MAX; i++) {
        const mpp_nalu_ipc_msg *msg = venc_pending_get_message(i);
        if (!msg)
            continue;
        found = K_TRUE;
        LOG("NALU IPC pending slot: reason=%s slot=%u seq=%llu chn=%u age_ms=%llu total_len=%u avail=%u",
            reason, i, (unsigned long long)msg->seq, msg->chn,
            (unsigned long long)(now - msg->submit_time_ms), msg->total_len, avail);
    }
    if (!found)
        LOG("NALU IPC pending slot: reason=%s none pending=0 avail=%u", reason, avail);
}

static void stream_export_backend_log_stats(k_u64 seq, k_bool force)
{
    if (!force && seq != 1 && seq % 150ULL)
        return;
    LOG("NALU IPC stats: seq=%llu pending=%u seq_gap=%llu drop_current=%llu read_done_seq=%llu read_done_age_ms=%llu ok=%llu datafifo_full=%llu pending_full=%llu write_fail=%llu release_done=%llu",
        (unsigned long long)seq, venc_pending_get_count(), (unsigned long long)export_stats.gap,
        (unsigned long long)export_stats.dropped, (unsigned long long)export_stats.read_seq,
        (unsigned long long)export_stats.age_ms, (unsigned long long)export_stats.submitted,
        (unsigned long long)export_stats.fifo_full, (unsigned long long)export_stats.pending_full,
        (unsigned long long)export_stats.write_fail, (unsigned long long)export_stats.released);
}

k_s32 stream_export_backend_init(void)
{
    memset(&export_stats, 0, sizeof(export_stats));
    export_next_seq = 0;
    return datafifo_writer_open();
}

k_s32 stream_export_backend_submit(k_u32 chn, const k_venc_stream *stream, k_u32 flags)
{
    if (!datafifo_writer_is_ready() || !stream || !stream->pack || !stream->pack_cnt ||
        stream->pack_cnt > MPP_NALU_IPC_MAX_PACKS)
        return -1;
    k_u64 seq = ++export_next_seq;
    k_u32 avail = 0;
    k_s32 ret = datafifo_writer_prepare(&avail);
    if (ret) {
        export_stats.dropped++;
        if (avail < MPP_NALU_IPC_ITEM_SIZE)
            export_stats.fifo_full++;
        else
            export_stats.write_fail++;
        return ret;
    }
    k_u32 slot = venc_pending_get_free_slot();
    if (slot >= VENC_PENDING_MAX) {
        stream_export_backend_log_pending("pending_full_before_drain", avail);
        k_s32 drain_ret = datafifo_writer_flush();
        if (drain_ret)
            return drain_ret;
        slot = venc_pending_get_free_slot();
        if (slot >= VENC_PENDING_MAX) {
            export_stats.pending_full++;
            export_stats.dropped++;
            stream_export_backend_log_pending("pending_full_after_drain", avail);
            return -1;
        }
    }
    ret = venc_pending_reserve(chn, stream, flags, seq, monotonic_ms(), &slot);
    if (ret) {
        export_stats.pending_full++;
        export_stats.dropped++;
        stream_export_backend_log_stats(seq, K_TRUE);
        return -1;
    }
    const mpp_nalu_ipc_msg *msg = venc_pending_get_message(slot);
    if (venc_pending_publish_begin(slot)) {
        venc_pending_publish_finish(slot, K_FALSE);
        return -1;
    }
    ret = datafifo_writer_submit_item(msg, sizeof(*msg));
    if (ret) {
        venc_pending_publish_finish(slot, K_FALSE);
        export_stats.write_fail++;
        export_stats.dropped++;
        stream_export_backend_log_stats(seq, K_TRUE);
        return ret;
    }
    /* SDK WRITE_DONE failure assumes the failed item was not published to the reader. */
    venc_pending_publish_finish(slot, K_TRUE);
    export_stats.submitted++;
    export_stats.gap = export_stats.last_seq ? seq - export_stats.last_seq : 0;
    export_stats.last_seq = seq;
    if (flags & MPP_NALU_IPC_FLAG_SNAPSHOT)
        LOG("[big] snapshot flag set seq=%llu pts=%llu reserved=0x%x",
            (unsigned long long)seq, (unsigned long long)msg->frame_pts, flags);
    stream_export_backend_log_stats(seq, K_FALSE);
    return 0;
}

k_s32 stream_export_backend_flush(void) { return datafifo_writer_flush(); }
k_u32 stream_export_backend_pending_count(void) { return venc_pending_get_count(); }

void stream_export_backend_deinit(void)
{
    if (!datafifo_writer_is_ready())
        return;
    k_s32 ret = datafifo_writer_flush();
    CHECK_RET(ret, __func__, __LINE__);
    venc_pending_release_all();
    datafifo_writer_close();
}

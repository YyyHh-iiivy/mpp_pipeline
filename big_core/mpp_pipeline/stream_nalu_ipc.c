#include "mpp_pipeline.h"
#include "mpp_time.h"

#include "k_datafifo.h"
#include "mpp_nalu_ipc.h"
#include "stream_nalu_ipc.h"

#define NALU_IPC_PENDING_MAX  3U
#define NALU_IPC_FIFO_ENTRIES NALU_IPC_PENDING_MAX
#define NALU_IPC_STATS_INTERVAL 150ULL
#define NALU_IPC_DROP_LOG_INTERVAL 30ULL
#define NALU_IPC_READ_DONE_LOG_INTERVAL 150ULL
#define NALU_IPC_READ_DONE_SLOW_MS 100ULL
#define NALU_IPC_DRAIN_MAX_PASSES 4U

/* 正常运行只由取流线程操作，停线程后主线程接手 drain 和关闭。 */
typedef struct {
    k_bool in_use;
    mpp_nalu_ipc_msg ipc_msg;
} pending_stream;

static k_datafifo_handle fifo = K_DATAFIFO_INVALID_HANDLE;
static k_bool fifo_ready;
static pending_stream pending[NALU_IPC_PENDING_MAX];
static k_u32 pending_count;
static k_u64 next_seq;
static struct {
    k_u64 submitted;
    k_u64 dropped;
    k_u64 fifo_full;
    k_u64 pending_full;
    k_u64 write_fail;
    k_u64 released;
    k_u64 last_seq;
    k_u64 gap;
    k_u64 read_seq;
    k_u64 age_ms;
} stats;

static void nalu_ipc_log_stats(k_u64 seq, k_bool force)
{
    if (!force && seq != 1 && seq % NALU_IPC_STATS_INTERVAL)
        return;

    LOG("NALU IPC stats: seq=%llu pending=%u seq_gap=%llu drop_current=%llu read_done_seq=%llu read_done_age_ms=%llu ok=%llu datafifo_full=%llu pending_full=%llu write_fail=%llu release_done=%llu",
        (unsigned long long)seq, pending_count, (unsigned long long)stats.gap,
        (unsigned long long)stats.dropped, (unsigned long long)stats.read_seq,
        (unsigned long long)stats.age_ms, (unsigned long long)stats.submitted,
        (unsigned long long)stats.fifo_full, (unsigned long long)stats.pending_full,
        (unsigned long long)stats.write_fail, (unsigned long long)stats.released);
}

/* 拥塞用 -1，SDK 出错时保留具体错误码。两种情况都由取流线程还流。 */
static k_s32 nalu_ipc_drop_current_stream(k_u64 seq, const char *reason, k_u32 avail, k_s32 error)
{
    if (error)
        stats.write_fail++;
    stats.dropped++;
    if (stats.dropped == 1 || stats.dropped % NALU_IPC_DROP_LOG_INTERVAL == 0) {
        LOG("NALU IPC drop current stream: seq=%llu reason=%s pending=%u avail=%u",
            (unsigned long long)seq, reason, pending_count, avail);
        nalu_ipc_log_stats(seq, K_TRUE);
    }
    return error ? error : -1;
}

static void nalu_ipc_log_pending_slots(const char *reason, k_u32 avail)
{
    k_u64 now = monotonic_ms();

    for (k_u32 i = 0; i < NALU_IPC_PENDING_MAX; i++) {
        const mpp_nalu_ipc_msg *msg = &pending[i].ipc_msg;
        if (!pending[i].in_use)
            continue;

        LOG("NALU IPC pending slot: reason=%s slot=%u seq=%llu chn=%u age_ms=%llu total_len=%u avail=%u",
            reason, i, (unsigned long long)msg->seq, msg->chn,
            (unsigned long long)(now - msg->submit_time_ms), msg->total_len, avail);
    }
    if (!pending_count)
        LOG("NALU IPC pending slot: reason=%s none pending=%u avail=%u", reason, pending_count, avail);
}

/* 即使当前没有 pending 也执行首次 flush。无进展、已清空或到达上限就停。 */
static k_s32 nalu_ipc_drain_releases(void)
{
    for (k_u32 pass = 0; pass < NALU_IPC_DRAIN_MAX_PASSES; pass++) {
        k_u32 before = pending_count;
        k_s32 ret = kd_datafifo_write(fifo, NULL);
        if (ret || !pending_count || pending_count >= before)
            return ret;
    }
    return 0;
}

/* 撤销预留也会清槽，但不能代替调用方归还未交付的流。 */
static void clear_slot(pending_stream *slot)
{
    if (pending_count)
        pending_count--;
    memset(slot, 0, sizeof(*slot));
}

static void nalu_ipc_release_msg_stream(const mpp_nalu_ipc_msg *msg)
{
    k_venc_pack packs[MPP_NALU_IPC_MAX_PACKS] = {0};
    k_venc_stream stream = {.pack = packs, .pack_cnt = msg->pack_cnt};

    if (msg->magic != MPP_NALU_IPC_MAGIC || !msg->pack_cnt)
        return;
    for (k_u32 i = 0; i < msg->pack_cnt && i < MPP_NALU_IPC_MAX_PACKS; i++) {
        const mpp_nalu_ipc_pack *pack = &msg->packs[i];
        packs[i] = (k_venc_pack){.phys_addr = pack->phys_addr, .pts = pack->pts,
                                  .len = pack->len, .type = (k_venc_pack_type)pack->type};
    }
    k_s32 ret = kd_mpi_venc_release_stream(msg->chn, &stream);
    CHECK_RET(ret, __func__, __LINE__);
}

static pending_stream *find_free_slot(void)
{
    for (k_u32 i = 0; i < NALU_IPC_PENDING_MAX; i++) {
        if (!pending[i].in_use)
            return &pending[i];
    }
    return NULL;
}

/* READ_DONE 项只用于匹配。释放所需的物理地址和 PTS 全部取自本地副本。 */
static void nalu_ipc_release_callback(void *item)
{
    const mpp_nalu_ipc_msg *done = item;

    for (k_u32 i = 0; done && i < NALU_IPC_PENDING_MAX; i++) {
        pending_stream *slot = &pending[i];
        const mpp_nalu_ipc_msg *msg = &slot->ipc_msg;
        if (!slot->in_use || msg->seq != done->seq || msg->chn != done->chn)
            continue;

        k_u64 age = monotonic_ms() - msg->submit_time_ms;
        nalu_ipc_release_msg_stream(msg);
        stats.read_seq = msg->seq;
        stats.age_ms = age;
        stats.released++;
        clear_slot(slot);
        if (stats.released == 1 || stats.released % NALU_IPC_READ_DONE_LOG_INTERVAL == 0 ||
            age >= NALU_IPC_READ_DONE_SLOW_MS) {
            LOG("NALU IPC READ_DONE: seq=%llu read_done_age_ms=%llu pending=%u release_done=%llu",
                (unsigned long long)stats.read_seq, (unsigned long long)age,
                pending_count, (unsigned long long)stats.released);
        }
        return;
    }
    LOG("NALU IPC release callback: unknown stream msg=%p", item);
}

static void close_fifo(void)
{
    k_s32 ret = kd_datafifo_close(fifo);
    CHECK_RET(ret, __func__, __LINE__);
    fifo = K_DATAFIFO_INVALID_HANDLE;
    fifo_ready = K_FALSE;
}

k_s32 nalu_ipc_init(void)
{
    k_datafifo_params_s params = {
        NALU_IPC_FIFO_ENTRIES, MPP_NALU_IPC_ITEM_SIZE, K_TRUE, DATAFIFO_WRITER
    };
    k_u64 phy_addr = 0;

    if (fifo_ready)
        return 0;

    memset(pending, 0, sizeof(pending));
    memset(&stats, 0, sizeof(stats));
    pending_count = 0;
    next_seq = 0;

    k_s32 ret = kd_datafifo_open(&fifo, &params);
    if (ret) {
        LOG("kd_datafifo_open failed! ret=0x%x", ret);
        fifo = K_DATAFIFO_INVALID_HANDLE;
        return ret;
    }
    ret = kd_datafifo_cmd(fifo, DATAFIFO_CMD_GET_PHY_ADDR, &phy_addr);
    if (ret) {
        LOG("DATAFIFO_CMD_GET_PHY_ADDR failed! ret=0x%x", ret);
        goto fail;
    }
    ret = kd_datafifo_cmd(fifo, DATAFIFO_CMD_SET_DATA_RELEASE_CALLBACK, nalu_ipc_release_callback);
    if (ret) {
        LOG("DATAFIFO_CMD_SET_DATA_RELEASE_CALLBACK failed! ret=0x%x", ret);
        goto fail;
    }
    fifo_ready = K_TRUE;
    LOG("NALU IPC DATAFIFO init OK: phy_addr=0x%llx", (unsigned long long)phy_addr);
    return 0;

fail:
    close_fifo();
    return ret;
}

/* 调用方已验证 pack_cnt 在 1 到 8 之间。只复制描述符，码流仍在 VENC。 */
static void reserve_slot(pending_stream *slot, k_u32 chn, const k_venc_stream *stream,
                         k_u64 seq, k_u64 submit_ms, k_u32 flags)
{
    mpp_nalu_ipc_msg *msg = &slot->ipc_msg;
    msg->magic = MPP_NALU_IPC_MAGIC;
    msg->version = MPP_NALU_IPC_VERSION;
    msg->chn = chn;
    msg->pack_cnt = stream->pack_cnt;
    msg->seq = seq;
    msg->submit_time_ms = submit_ms;
    msg->reserved = flags;
    msg->frame_pts = stream->pack[0].pts;
    /* 初始和清槽时全部清零，未使用的 pack 不携带上一帧数据。 */
    for (k_u32 i = 0; i < stream->pack_cnt; i++) {
        const k_venc_pack *pack = &stream->pack[i];
        msg->packs[i] = (mpp_nalu_ipc_pack){.phys_addr = pack->phys_addr, .pts = pack->pts,
                                             .len = pack->len, .type = pack->type};
        msg->total_len += pack->len;
    }
    slot->in_use = K_TRUE;
    pending_count++;
}

/* 先消化 READ_DONE，再查 FIFO 空间。仅本地槽位耗尽时额外 drain 一轮。 */
static k_s32 prepare_slot(k_u64 seq, pending_stream **slot, k_u32 *available)
{
    k_u32 avail = 0;
    k_s32 ret = nalu_ipc_drain_releases();
    if (ret) {
        LOG("nalu_ipc_drain_releases failed! ret=0x%x", ret);
        return nalu_ipc_drop_current_stream(seq, "flush_failed", 0, ret);
    }
    ret = kd_datafifo_cmd(fifo, DATAFIFO_CMD_GET_AVAIL_WRITE_LEN, &avail);
    if (ret) {
        LOG("DATAFIFO_CMD_GET_AVAIL_WRITE_LEN failed! ret=0x%x", ret);
        return nalu_ipc_drop_current_stream(seq, "query_space_failed", 0, ret);
    }
    if (avail < MPP_NALU_IPC_ITEM_SIZE) {
        stats.fifo_full++;
        return nalu_ipc_drop_current_stream(seq, "datafifo_full", avail, 0);
    }

    *available = avail;
    *slot = find_free_slot();
    if (*slot)
        return 0;

    nalu_ipc_log_pending_slots("pending_full_before_drain", avail);
    ret = nalu_ipc_drain_releases();
    if (ret) {
        LOG("nalu_ipc_drain_releases on pending_full failed! ret=0x%x", ret);
        return nalu_ipc_drop_current_stream(seq, "pending_full_drain_failed", avail, ret);
    }
    *slot = find_free_slot();
    if (*slot)
        return 0;

    stats.pending_full++;
    nalu_ipc_log_pending_slots("pending_full_after_drain", avail);
    return nalu_ipc_drop_current_stream(seq, "pending_full_after_drain", avail, 0);
}

k_s32 nalu_ipc_submit_stream(k_u32 chn, const k_venc_stream *stream, k_u32 flags)
{
    pending_stream *slot;
    k_u32 avail;

    if (!fifo_ready || fifo == (k_datafifo_handle)K_DATAFIFO_INVALID_HANDLE)
        return -1;
    if (!stream || !stream->pack || !stream->pack_cnt)
        return -1;
    if (stream->pack_cnt > MPP_NALU_IPC_MAX_PACKS) {
        LOG("NALU IPC pack_cnt=%u exceeds max=%u", stream->pack_cnt, MPP_NALU_IPC_MAX_PACKS);
        return -1;
    }

    k_u64 seq = ++next_seq;
    k_u64 submit_ms = monotonic_ms();
    k_s32 ret = prepare_slot(seq, &slot, &avail);
    if (ret)
        return ret;

    reserve_slot(slot, chn, stream, seq, submit_ms, flags);
    /* 已知边界问题：SDK 要求 512 字节输入，现有 v1 消息仅 240 字节。见重构报告。 */
    ret = kd_datafifo_write(fifo, &slot->ipc_msg);
    if (ret) {
        LOG("kd_datafifo_write failed! ret=0x%x", ret);
        clear_slot(slot);
        return nalu_ipc_drop_current_stream(seq, "write_failed", avail, ret);
    }
    ret = kd_datafifo_cmd(fifo, DATAFIFO_CMD_WRITE_DONE, NULL);
    if (ret) {
        LOG("DATAFIFO_CMD_WRITE_DONE failed! ret=0x%x", ret);
        clear_slot(slot);
        return nalu_ipc_drop_current_stream(seq, "write_done_failed", avail, ret);
    }

    /* 只有到这里，取流线程才把归还责任交给 pending。 */
    stats.submitted++;
    stats.gap = stats.last_seq ? seq - stats.last_seq : 0;
    stats.last_seq = seq;
    if (flags & MPP_NALU_IPC_FLAG_SNAPSHOT) {
        LOG("[big] snapshot flag set seq=%llu pts=%llu reserved=0x%x",
            (unsigned long long)seq, (unsigned long long)slot->ipc_msg.frame_pts, flags);
    }
    nalu_ipc_log_stats(seq, K_FALSE);
    return 0;
}

k_s32 nalu_ipc_flush(void)
{
    if (!fifo_ready || fifo == (k_datafifo_handle)K_DATAFIFO_INVALID_HANDLE)
        return 0;
    return nalu_ipc_drain_releases();
}

k_u32 nalu_ipc_get_pending_count(void)
{
    return pending_count;
}

void nalu_ipc_deinit(void)
{
    if (!fifo_ready || fifo == (k_datafifo_handle)K_DATAFIFO_INVALID_HANDLE)
        return;

    k_s32 ret = nalu_ipc_drain_releases();
    CHECK_RET(ret, __func__, __LINE__);
    for (k_u32 i = 0; i < NALU_IPC_PENDING_MAX; i++) {
        pending_stream *slot = &pending[i];
        if (!slot->in_use)
            continue;
        LOG("NALU IPC force release pending seq=%llu", (unsigned long long)slot->ipc_msg.seq);
        nalu_ipc_release_msg_stream(&slot->ipc_msg);
        clear_slot(slot);
    }
    close_fifo();
    pending_count = 0;
    LOG("NALU IPC DATAFIFO deinit");
}

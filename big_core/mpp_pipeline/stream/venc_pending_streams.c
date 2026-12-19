#include "mpp_pipeline.h"
#include "mpp_time.h"
#include "venc_pending_streams.h"

#define VENC_PENDING_MAX 3U
#define VENC_PENDING_READ_DONE_LOG_INTERVAL 150ULL
#define VENC_PENDING_READ_DONE_SLOW_MS 100ULL

typedef enum {
    VENC_PENDING_FREE = 0,
    VENC_PENDING_RESERVED,
    VENC_PENDING_PUBLISHING,
    VENC_PENDING_PUBLISHED,
    VENC_PENDING_DONE_DURING_PUBLISH
} venc_pending_state;

typedef struct {
    venc_pending_state state;
    mpp_nalu_ipc_msg msg;
} venc_pending_entry;

static venc_pending_entry entries[VENC_PENDING_MAX];
static k_u32 pending_count;
static k_u64 released_count;

static void venc_pending_release_stream(const mpp_nalu_ipc_msg *msg)
{
    k_venc_pack packs[MPP_NALU_IPC_MAX_PACKS] = {0};
    k_venc_stream stream = {.pack = packs, .pack_cnt = msg->pack_cnt};

    for (k_u32 i = 0; i < msg->pack_cnt && i < MPP_NALU_IPC_MAX_PACKS; i++) {
        const mpp_nalu_ipc_pack *pack = &msg->packs[i];
        packs[i] = (k_venc_pack){.phys_addr = pack->phys_addr, .pts = pack->pts,
                                  .len = pack->len, .type = (k_venc_pack_type)pack->type};
    }
    k_s32 ret = kd_mpi_venc_release_stream(msg->chn, &stream);
    CHECK_RET(ret, __func__, __LINE__);
}

static void venc_pending_clear(k_u32 index)
{
    if (entries[index].state != VENC_PENDING_FREE && pending_count)
        pending_count--;
    memset(&entries[index], 0, sizeof(entries[index]));
}

k_s32 venc_pending_reserve(k_u32 chn, const k_venc_stream *stream, k_u32 flags,
                           k_u64 seq, k_u64 submit_ms, k_u32 *slot_out)
{
    if (!stream || !stream->pack || !stream->pack_cnt ||
        stream->pack_cnt > MPP_NALU_IPC_MAX_PACKS || !slot_out)
        return -1;

    for (k_u32 i = 0; i < VENC_PENDING_MAX; i++) {
        if (entries[i].state != VENC_PENDING_FREE)
            continue;
        mpp_nalu_ipc_msg *msg = &entries[i].msg;
        memset(msg, 0, sizeof(*msg));
        msg->magic = MPP_NALU_IPC_MAGIC;
        msg->version = MPP_NALU_IPC_VERSION;
        msg->chn = chn;
        msg->pack_cnt = stream->pack_cnt;
        msg->seq = seq;
        msg->submit_time_ms = submit_ms;
        msg->reserved = flags;
        msg->frame_pts = stream->pack[0].pts;
        for (k_u32 j = 0; j < stream->pack_cnt; j++) {
            const k_venc_pack *pack = &stream->pack[j];
            msg->packs[j] = (mpp_nalu_ipc_pack){.phys_addr = pack->phys_addr, .pts = pack->pts,
                                                 .len = pack->len, .type = pack->type};
            msg->total_len += pack->len;
        }
        entries[i].state = VENC_PENDING_RESERVED;
        pending_count++;
        *slot_out = i;
        return 0;
    }
    return -1;
}

k_s32 venc_pending_publish_begin(k_u32 slot)
{
    if (slot >= VENC_PENDING_MAX || entries[slot].state != VENC_PENDING_RESERVED)
        return -1;
    entries[slot].state = VENC_PENDING_PUBLISHING;
    return 0;
}

void venc_pending_publish_finish(k_u32 slot, k_bool published)
{
    if (slot >= VENC_PENDING_MAX)
        return;
    if (published) {
        if (entries[slot].state == VENC_PENDING_DONE_DURING_PUBLISH)
            venc_pending_clear(slot);
        else if (entries[slot].state == VENC_PENDING_PUBLISHING)
            entries[slot].state = VENC_PENDING_PUBLISHED;
    } else {
        venc_pending_clear(slot);
    }
}

void venc_pending_handle_read_done(void *item)
{
    const mpp_nalu_ipc_msg *done = item;
    if (!done)
        return;
    for (k_u32 i = 0; i < VENC_PENDING_MAX; i++) {
        venc_pending_entry *entry = &entries[i];
        mpp_nalu_ipc_msg *msg = &entry->msg;
        if ((entry->state != VENC_PENDING_PUBLISHING && entry->state != VENC_PENDING_PUBLISHED) ||
            msg->seq != done->seq || msg->chn != done->chn)
            continue;
        k_u64 age = monotonic_ms() - msg->submit_time_ms;
        venc_pending_release_stream(msg);
        released_count++;
        if (released_count == 1 || released_count % VENC_PENDING_READ_DONE_LOG_INTERVAL == 0 ||
            age >= VENC_PENDING_READ_DONE_SLOW_MS)
            LOG("NALU IPC READ_DONE: seq=%llu read_done_age_ms=%llu pending=%u release_done=%llu",
                (unsigned long long)msg->seq, (unsigned long long)age, pending_count,
                (unsigned long long)released_count);
        if (entry->state == VENC_PENDING_PUBLISHING)
            entry->state = VENC_PENDING_DONE_DURING_PUBLISH;
        else
            venc_pending_clear(i);
        return;
    }
    LOG("NALU IPC release callback: unknown stream msg=%p", item);
}

void venc_pending_release_all(void)
{
    for (k_u32 i = 0; i < VENC_PENDING_MAX; i++) {
        if (entries[i].state == VENC_PENDING_FREE)
            continue;
        if (entries[i].state == VENC_PENDING_PUBLISHED ||
            entries[i].state == VENC_PENDING_PUBLISHING ||
            entries[i].state == VENC_PENDING_DONE_DURING_PUBLISH) {
            if (entries[i].state == VENC_PENDING_DONE_DURING_PUBLISH) {
                venc_pending_clear(i);
                continue;
            }
            LOG("NALU IPC force release pending seq=%llu", (unsigned long long)entries[i].msg.seq);
            venc_pending_release_stream(&entries[i].msg);
        }
        venc_pending_clear(i);
    }
}

k_u32 venc_pending_get_count(void) { return pending_count; }

k_u32 venc_pending_get_free_slot(void)
{
    for (k_u32 i = 0; i < VENC_PENDING_MAX; i++)
        if (entries[i].state == VENC_PENDING_FREE)
            return i;
    return VENC_PENDING_MAX;
}

const mpp_nalu_ipc_msg *venc_pending_get_message(k_u32 slot)
{
    return slot < VENC_PENDING_MAX && entries[slot].state != VENC_PENDING_FREE ? &entries[slot].msg : NULL;
}

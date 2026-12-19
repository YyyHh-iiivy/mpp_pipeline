/* Exercise the real writer and snapshot queue against a deterministic reader. */
#include <assert.h>
#include <stddef.h>
#include "mpp_pipeline.h"
#include "mpp_nalu_ipc.h"
#include "k_datafifo.h"

_Static_assert(sizeof(mpp_nalu_ipc_msg) == 240, "v1 payload");
_Static_assert(sizeof(mpp_nalu_ipc_pack) == 24, "v1 pack");
_Static_assert(offsetof(mpp_nalu_ipc_msg, packs) == 48, "v1 header");
_Static_assert(offsetof(mpp_nalu_ipc_msg, reserved) == 44, "snapshot flags");
_Static_assert(MPP_NALU_IPC_ITEM_SIZE == 512, "FIFO item");

enum failure { NONE, OPEN, PHY, REGISTER, DRAIN, QUERY, WRITE, DONE };
static enum failure fail;
static K_DATAFIFO_RELEASESTREAM_FN_PTR reader_done;
static mpp_nalu_ipc_msg message, queue[3];
static unsigned char fifo_item[512];
static unsigned int depth, drains, releases, acknowledge, skip, opens, closes;
static unsigned int available = 512;
static int ack_on_write;
static int ack_on_done;
static int critical;
static k_u64 expected_address;
static k_u64 now = 1234;

int mock_clock_gettime(clockid_t clock, struct timespec *ts)
{
    assert(clock == CLOCK_MONOTONIC);
    ts->tv_sec = now / 1000;
    ts->tv_nsec = now % 1000 * 1000000;
    return 0;
}

void rt_enter_critical(void)
{
    assert(!critical);
    critical = 1;
}

void rt_exit_critical(void)
{
    assert(critical);
    critical = 0;
}

k_s32 kd_datafifo_open(k_datafifo_handle *handle, k_datafifo_params_s *params)
{
    assert(!critical && opens == closes);
    assert(params->u32EntriesNum == 3 && params->u32CacheLineSize == 512);
    assert(params->enOpenMode == DATAFIFO_WRITER && params->bDataReleaseByWriter);
    if (fail == OPEN)
        return -7;
    opens++;
    *handle = 42;
    return 0;
}

k_s32 kd_datafifo_close(k_datafifo_handle handle)
{
    assert(!critical && handle == 42 && opens == closes + 1);
    closes++;
    depth = 0;
    return 0;
}

k_s32 kd_datafifo_cmd(k_datafifo_handle handle, k_datafifo_cmd_e cmd, void *arg)
{
    assert(!critical && handle == 42);
    switch (cmd) {
    case DATAFIFO_CMD_GET_PHY_ADDR:
        *(k_u64 *)arg = 0x12345000;
        return fail == PHY ? -7 : 0;
    case DATAFIFO_CMD_SET_DATA_RELEASE_CALLBACK:
        reader_done = arg;
        return fail == REGISTER ? -7 : 0;
    case DATAFIFO_CMD_GET_AVAIL_WRITE_LEN:
        *(k_u32 *)arg = available;
        return fail == QUERY ? -7 : 0;
    case DATAFIFO_CMD_WRITE_DONE:
        assert(arg == NULL && depth < 3);
        if (fail == DONE)
            return -7;
        memcpy(&queue[depth], fifo_item, sizeof(message));
        for (size_t i = sizeof(message); i < sizeof(fifo_item); i++)
            assert(fifo_item[i] == 0);
        depth++;
        if (ack_on_done) {
            reader_done(&queue[depth - 1]);
            depth--;
        }
        return 0;
    default:
        abort();
    }
}

static void complete_oldest(void)
{
    assert(depth);
    reader_done(&queue[0]);
    depth--;
    memmove(queue, queue + 1, depth * sizeof(*queue));
}

k_s32 kd_datafifo_write(k_datafifo_handle handle, void *item)
{
    assert(!critical && handle == 42);
    if (item) {
        /* Model SDK's complete 512 byte item copy. */
        if (ack_on_write)
            complete_oldest();
        memcpy(fifo_item, item, sizeof(fifo_item));
        memcpy(&message, fifo_item, sizeof(message));
        return fail == WRITE ? -7 : 0;
    }
    drains++;
    if (skip) {
        skip--;
        return 0;
    }
    if (fail == DRAIN)
        return -7;
    if (acknowledge && depth) {
        complete_oldest();
        acknowledge--;
    }
    return 0;
}

k_s32 kd_mpi_venc_release_stream(k_u32 chn, k_venc_stream *stream)
{
    assert(!critical && chn == 2);
    if (expected_address) {
        assert(stream->pack_cnt == 1 && stream->pack[0].phys_addr == expected_address);
        assert(stream->pack[0].pts == expected_address + 7);
        assert(stream->pack[0].len == 4096 && stream->pack[0].type == K_VENC_P_FRAME);
        releases++;
        return 0;
    }
    assert(stream->pack_cnt == 2);
    assert(stream->pack[0].phys_addr == 0x100001234UL);
    assert(stream->pack[0].pts == 9876543210UL && stream->pack[0].len == 101);
    assert(stream->pack[0].type == K_VENC_P_FRAME);
    assert(stream->pack[1].phys_addr == 0x4567 && stream->pack[1].len == 202);
    assert(stream->pack[1].pts == 9876543211UL);
    assert(stream->pack[1].type == K_VENC_HEADER || stream->pack[1].type == K_VENC_I_FRAME);
    releases++;
    return 0;
}

static void submit(k_venc_pack_type type, int expected, k_bool caller)
{
    k_venc_pack packs[] = {
        {0x100001234UL, 101, 9876543210UL, K_VENC_P_FRAME},
        {0x4567, 202, 9876543211UL, type}
    };
    k_venc_stream stream = {packs, 2};
    stream_release_owner owner = STREAM_RELEASE_BY_CALLER;

    assert(stream_export_submit_venc_stream(2, &stream, &owner) == expected);
    assert(owner == (caller ? STREAM_RELEASE_BY_CALLER : STREAM_RELEASE_BY_PENDING) && !critical);
    assert(stream_export_get_pending_count() == depth);
    if (!caller) {
        assert(message.magic == 0x4e414c55 && message.version == 1);
        assert(message.chn == 2 && message.pack_cnt == 2 && message.total_len == 303);
        assert(message.frame_pts == packs[0].pts && message.submit_time_ms == now);
        assert(message.packs[1].type == type && message.packs[1].pts == packs[1].pts);
    }
    memset(packs, 0, sizeof(packs));
}

static void test_pending(void)
{
    stream_release_owner owner = STREAM_RELEASE_BY_CALLER;
    k_venc_pack too_many[9] = {0};
    k_venc_stream invalid = {too_many, 9};

    assert(stream_export_init(STREAM_EXPORT_DATAFIFO) == 0);
    assert(stream_export_submit_venc_stream(2, NULL, &owner) && owner == STREAM_RELEASE_BY_CALLER);
    assert(stream_export_submit_venc_stream(2, &invalid, &owner) && owner == STREAM_RELEASE_BY_CALLER);
    for (fail = DRAIN; fail <= DONE; fail++)
        submit(K_VENC_HEADER, -7, K_TRUE);
    fail = NONE;
    available = 511;
    submit(K_VENC_HEADER, -1, K_TRUE);
    available = 512;
    for (int i = 0; i < 3; i++)
        submit(K_VENC_HEADER, 0, K_FALSE);
    assert(message.seq == 8 && releases == 0);
    unsigned int start = drains;
    submit(K_VENC_HEADER, -1, K_TRUE);
    assert(drains == start + 2 && !releases);
    skip = 1;
    fail = DRAIN;
    submit(K_VENC_HEADER, -7, K_TRUE);
    fail = NONE;
    mpp_nalu_ipc_msg stale = queue[0];
    stale.chn++;
    reader_done(&stale);
    reader_done(NULL);
    assert(!releases && stream_export_get_pending_count() == 3);
    now += 150;
    skip = 1;
    acknowledge = 1;
    submit(K_VENC_HEADER, 0, K_FALSE);
    assert(releases == 1 && depth == 3);
    stale.chn--;
    reader_done(&stale);
    assert(releases == 1);
    start = drains;
    acknowledge = 3;
    assert(stream_export_flush() == 0);
    assert(!depth && releases == 4 && drains == start + 3);
    submit(K_VENC_HEADER, 0, K_FALSE);
    stream_export_deinit();
    stream_export_deinit();
    assert(releases == 5 && !stream_export_get_pending_count());
}

/* Writer-side SDK calls may deliver READ_DONE for an older stream. */
static void test_ack_during_write(void)
{
    unsigned int before = releases;

    assert(!stream_export_init(STREAM_EXPORT_DATAFIFO));
    submit(K_VENC_HEADER, 0, K_FALSE);
    ack_on_write = 1;
    submit(K_VENC_I_FRAME, 0, K_FALSE);
    assert(releases == before + 1 && depth == 1 && queue[0].seq == 2);
    fail = WRITE;
    submit(K_VENC_HEADER, -7, K_TRUE);
    assert(releases == before + 2 && !depth);
    fail = NONE;
    ack_on_write = 0;
    stream_export_deinit();
    assert(releases == before + 2);
}

static void test_ack_during_write_done(void)
{
    unsigned int before = releases;

    assert(!stream_export_init(STREAM_EXPORT_DATAFIFO));
    ack_on_done = 1;
    submit(K_VENC_HEADER, 0, K_FALSE);
    assert(!depth);
    assert(releases == before + 1 && !stream_export_get_pending_count() && !depth);
    ack_on_done = 0;
    expected_address = 0;
    stream_export_deinit();
    assert(releases == before + 1);
}

static void test_snapshots(void)
{
    snapshot_request_msg request = {.path_hint = "event"};

    assert(!stream_export_init(STREAM_EXPORT_DATAFIFO));
    for (request.event_id = 1; request.event_id <= 4; request.event_id++)
        assert(!stream_export_request_snapshot(&request));
    assert(stream_export_request_snapshot(NULL) == -1);
    fail = DONE;
    submit(K_VENC_HEADER, -7, K_TRUE);
    fail = NONE;
    for (int i = 0; i < 4; i++) {
        submit(K_VENC_HEADER, 0, K_FALSE);
        assert(message.reserved == MPP_NALU_IPC_FLAG_SNAPSHOT);
        acknowledge = 1;
        /* Reuse the slot just freed while the other requests are pending. */
        request.event_id = 5 + i;
        assert(!stream_export_request_snapshot(&request));
        assert(stream_export_request_snapshot(NULL) == -1);
    }
    for (int i = 0; i < 4; i++) {
        submit(K_VENC_HEADER, 0, K_FALSE);
        assert(message.reserved == MPP_NALU_IPC_FLAG_SNAPSHOT);
        acknowledge = 1;
    }
    assert(!stream_export_request_snapshot(NULL));
    for (int i = 0; i < 17; i++) {
        submit(K_VENC_I_FRAME, 0, K_FALSE);
        assert(!message.reserved);
        acknowledge = 1;
    }
    submit(K_VENC_I_FRAME, 0, K_FALSE);
    assert(message.reserved == 1);
    acknowledge = 1;
    submit(K_VENC_HEADER, 0, K_FALSE);
    assert(!message.reserved);
    stream_export_deinit();
    assert(!stream_export_init(STREAM_EXPORT_LOCAL_LOG));
    assert(!stream_export_request_snapshot(&request));
    submit(K_VENC_HEADER, 0, K_TRUE);
    stream_export_deinit();
}

/* Complete slots out of order. Only seq/chn from the reader may be trusted. */
static void test_slot_reuse(void)
{
    k_venc_pack pack = {.len = 4096, .type = K_VENC_P_FRAME};
    k_venc_stream stream = {&pack, 1};
    const unsigned int order[] = {2, 0, 1};
    stream_release_owner owner;
    unsigned int before = releases;

    for (unsigned int cycle = 0; cycle < 32; cycle++) {
        assert(!stream_export_init(STREAM_EXPORT_DATAFIFO));
        for (unsigned int batch = 0; batch < 100; batch++) {
            k_u64 base = 0x100000000ULL + cycle * 300 + batch * 3;
            for (unsigned int i = 0; i < 3; i++) {
                pack.phys_addr = base + i;
                pack.pts = pack.phys_addr + 7;
                assert(!stream_export_submit_venc_stream(2, &stream, &owner) && owner == STREAM_RELEASE_BY_PENDING);
                assert(message.seq == batch * 3 + i + 1 && !message.reserved);
                assert(message.total_len == pack.len && message.pack_cnt == 1);
                assert(message.packs[1].phys_addr == 0 && message.packs[1].len == 0);
            }
            assert(depth == 3 && stream_export_get_pending_count() == 3);
            pack.phys_addr = 0;
            for (unsigned int i = 0; i < 3; i++) {
                unsigned int slot = order[i];
                expected_address = base + slot;
                queue[slot].packs[0].phys_addr = 0;
                queue[slot].packs[0].pts = 0;
                reader_done(&queue[slot]);
                assert(stream_export_get_pending_count() == --depth);
            }
        }
        stream_export_deinit();
        assert(releases == before + 300 * (cycle + 1));
    }
    expected_address = 0;
}

int main(void)
{
    submit(K_VENC_HEADER, -1, K_TRUE);
    for (fail = OPEN; fail <= REGISTER; fail++) {
        assert(stream_export_init(STREAM_EXPORT_DATAFIFO) == -7);
        stream_export_deinit();
        assert(opens == closes);
    }
    fail = NONE;
    test_pending();
    test_ack_during_write();
    test_ack_during_write_done();
    test_snapshots();
    test_slot_reuse();
    assert(!critical && opens == closes);
    puts("export tests passed");
    return 0;
}

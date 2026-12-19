#include "mpp_pipeline.h"
#include "k_datafifo.h"
#include "datafifo_writer.h"
#include "venc_pending_streams.h"
#include <stddef.h>

#define DATAFIFO_WRITER_PENDING_MAX 3U
#define DATAFIFO_WRITER_DRAIN_MAX_PASSES 4U

static k_datafifo_handle writer_fifo = K_DATAFIFO_INVALID_HANDLE;
static k_bool writer_ready;

_Static_assert(sizeof(mpp_nalu_ipc_msg) == 240, "shared v1 message size changed");
_Static_assert(offsetof(mpp_nalu_ipc_msg, packs) == 48, "shared v1 header offset changed");
_Static_assert(offsetof(mpp_nalu_ipc_msg, reserved) == 44, "shared v1 flags offset changed");
_Static_assert(sizeof(mpp_nalu_ipc_msg) <= MPP_NALU_IPC_ITEM_SIZE, "message exceeds FIFO item");

static void datafifo_writer_release_callback(void *item)
{
    venc_pending_handle_read_done(item);
}

static k_s32 datafifo_writer_drain(void)
{
    for (k_u32 i = 0; i < DATAFIFO_WRITER_DRAIN_MAX_PASSES; i++) {
        k_u32 before = venc_pending_get_count();
        k_s32 ret = kd_datafifo_write(writer_fifo, NULL);
        if (ret || !venc_pending_get_count() || venc_pending_get_count() >= before)
            return ret;
    }
    return 0;
}

k_s32 datafifo_writer_prepare(k_u32 *available)
{
    if (!writer_ready || !available)
        return -1;
    k_s32 ret = datafifo_writer_drain();
    if (ret)
        return ret;
    ret = kd_datafifo_cmd(writer_fifo, DATAFIFO_CMD_GET_AVAIL_WRITE_LEN, available);
    if (ret)
        return ret;
    return *available >= MPP_NALU_IPC_ITEM_SIZE ? 0 : -1;
}

k_s32 datafifo_writer_open(void)
{
    k_datafifo_params_s params = {
        DATAFIFO_WRITER_PENDING_MAX, MPP_NALU_IPC_ITEM_SIZE, K_TRUE, DATAFIFO_WRITER
    };
    k_u64 phy_addr = 0;
    if (writer_ready)
        return 0;
    k_s32 ret = kd_datafifo_open(&writer_fifo, &params);
    if (ret) {
        writer_fifo = K_DATAFIFO_INVALID_HANDLE;
        LOG("kd_datafifo_open failed! ret=0x%x", ret);
        return ret;
    }
    ret = kd_datafifo_cmd(writer_fifo, DATAFIFO_CMD_GET_PHY_ADDR, &phy_addr);
    if (!ret)
        ret = kd_datafifo_cmd(writer_fifo, DATAFIFO_CMD_SET_DATA_RELEASE_CALLBACK,
                              datafifo_writer_release_callback);
    if (ret) {
        k_s32 close_ret = kd_datafifo_close(writer_fifo);
        CHECK_RET(close_ret, __func__, __LINE__);
        writer_fifo = K_DATAFIFO_INVALID_HANDLE;
        return ret;
    }
    writer_ready = K_TRUE;
    LOG("NALU IPC DATAFIFO init OK: phy_addr=0x%llx", (unsigned long long)phy_addr);
    return 0;
}

k_s32 datafifo_writer_submit_item(const void *item, k_u32 item_len)
{
    if (!writer_ready || !item || item_len != sizeof(mpp_nalu_ipc_msg))
        return -1;
    k_u8 fifo_item[MPP_NALU_IPC_ITEM_SIZE];
    memset(fifo_item, 0, sizeof(fifo_item));
    memcpy(fifo_item, item, item_len);
    k_s32 ret = kd_datafifo_write(writer_fifo, fifo_item);
    if (ret)
        return ret;
    ret = kd_datafifo_cmd(writer_fifo, DATAFIFO_CMD_WRITE_DONE, NULL);
    return ret;
}

k_s32 datafifo_writer_flush(void)
{
    return writer_ready ? datafifo_writer_drain() : 0;
}

void datafifo_writer_close(void)
{
    if (!writer_ready)
        return;
    k_s32 ret = kd_datafifo_close(writer_fifo);
    CHECK_RET(ret, __func__, __LINE__);
    writer_fifo = K_DATAFIFO_INVALID_HANDLE;
    writer_ready = K_FALSE;
}

k_bool datafifo_writer_is_ready(void) { return writer_ready; }

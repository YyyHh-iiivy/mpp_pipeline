#include "mpp_pipeline.h"
#include "mpp_time.h"

typedef struct {
    k_video_frame_info frame_info;
    void *virt_addr;
    k_u32 map_size;
} ai_frame_handle;

static k_u64 g_ai_frame_id;

k_s32 ai_frame_channel_init(void)
{
    g_ai_frame_id = 0;
    LOG("AI frame channel ready");
    return 0;
}

/* 成功后句柄持有 dump 和 Y 映射，view 只在 ai_frame_release 前有效。 */
k_s32 ai_frame_try_get(ai_gray_frame_view *view, void **ai_frame_handle_out)
{
    k_s32 ret;
    ai_frame_handle *frame_handle;

    if (!view || !ai_frame_handle_out)
        return -1;

    memset(view, 0, sizeof(*view));
    *ai_frame_handle_out = NULL;

    frame_handle = calloc(1, sizeof(*frame_handle));
    if (!frame_handle)
        return -1;

    ret = kd_mpi_vicap_dump_frame(VICAP_DEV, AI_VICAP_CHN, VICAP_DUMP_YUV,
                                  &frame_handle->frame_info,
                                  AI_FRAME_DUMP_TIMEOUT_MS);
    if (ret) {
        free(frame_handle);
        return ret;
    }

    /* DMA 行跨度可能大于有效宽度，映射范围需包含每行末尾的填充。 */
    const k_video_frame *frame = &frame_handle->frame_info.v_frame;
    k_u32 stride = frame->stride[0] ? frame->stride[0] : frame->width;
    frame_handle->map_size = stride * frame->height;
    if (frame_handle->map_size)
        frame_handle->virt_addr = kd_mpi_sys_mmap(frame->phys_addr[0], frame_handle->map_size);
    if (!frame_handle->virt_addr) {
        ai_frame_release(frame_handle);
        return -1;
    }

    view->frame_id = ++g_ai_frame_id;
    view->timestamp_ms = frame->pts ? frame->pts : monotonic_ms();
    view->width = frame->width;
    view->height = frame->height;
    view->stride = stride;
    view->y = frame_handle->virt_addr;
    *ai_frame_handle_out = frame_handle;

    return 0;
}

k_s32 ai_frame_release(void *ai_frame_handle_ptr)
{
    k_s32 ret;
    ai_frame_handle *frame_handle = ai_frame_handle_ptr;

    if (!frame_handle)
        return 0;

    if (frame_handle->virt_addr) {
        ret = kd_mpi_sys_munmap(frame_handle->virt_addr, frame_handle->map_size);
        CHECK_RET(ret, __func__, __LINE__);
    }

    ret = kd_mpi_vicap_dump_release(VICAP_DEV, AI_VICAP_CHN, &frame_handle->frame_info);
    CHECK_RET(ret, __func__, __LINE__);

    free(frame_handle);
    return ret;
}

void ai_frame_channel_deinit(void)
{
    LOG("AI frame channel deinit");
}

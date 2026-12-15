#include "mpp_pipeline.h"

/* 仅主线程写入。清理按启动成功的最后阶段逐项判断，在 VB 退出后统一复位。 */
typedef enum {
    STATUS_IDLE,
    STATUS_VB_INIT,
    STATUS_VENC_CREATED,
    STATUS_VENC_STARTED,
    STATUS_VICAP_INIT,
    STATUS_BOUND,
    STATUS_STREAM_STARTED
} pipeline_status;

static pipeline_status status;

k_s32 pipeline_start(void)
{
    k_s32 ret = vb_init();
    if (ret) return ret;
    status = STATUS_VB_INIT;

    ret = venc_create_chn(VENC_CHN, ENC_BITRATE);
    if (ret) return ret;
    status = STATUS_VENC_CREATED;

    /* OSD 需在 VENC 通道启动前 attach。 */
    ret = osd_init();
    if (ret) return ret;

    ret = venc_start_chn(VENC_CHN);
    if (ret) return ret;
    status = STATUS_VENC_STARTED;

    ret = vicap_config(SENSOR_TYPE);
    if (ret) return ret;
    status = STATUS_VICAP_INIT;

    ret = vi_bind_venc();
    if (ret) return ret;
    status = STATUS_BOUND;

    ret = vicap_start();
    if (ret) return ret;
    status = STATUS_STREAM_STARTED;

    ret = stream_export_init(STREAM_EXPORT_DATAFIFO);
    if (ret) return ret;

    ret = ai_motion_thread_start();
    if (ret) return ret;

    return stream_thread_start();
}

void pipeline_cleanup(void)
{
    k_s32 ret;

    LOG("Cleanup started");
    LOG("Cleanup flow: producer-stop-before-stream-stop");
    ai_motion_thread_stop();

    if (status >= STATUS_STREAM_STARTED) {
        LOG("vicap_stop_stream start");
        ret = kd_mpi_vicap_stop_stream(VICAP_DEV);
        CHECK_RET(ret, __func__, __LINE__);
        LOG("vicap_stop_stream done ret=0x%x", ret);
    }

    if (status >= STATUS_BOUND) {
        LOG("sys_unbind VI->VENC start");
        ret = vi_unbind_venc();
        CHECK_RET(ret, __func__, __LINE__);
        LOG("sys_unbind VI->VENC done ret=0x%x", ret);
    }

    if (status >= STATUS_VICAP_INIT) {
        LOG("vicap_deinit start");
        ret = kd_mpi_vicap_deinit(VICAP_DEV);
        CHECK_RET(ret, __func__, __LINE__);
        LOG("vicap_deinit done ret=0x%x", ret);
    }

    stream_thread_stop();

    LOG("stream_export_deinit start");
    stream_export_deinit();
    LOG("stream_export_deinit done");

    /* 运行中的 VENC detach_2d 可能阻塞，OSD 必须在停止 VENC 后、销毁通道前 detach。 */
    if (status >= STATUS_VENC_STARTED) {
        LOG("venc_stop start");
        ret = kd_mpi_venc_stop_chn(VENC_CHN);
        CHECK_RET(ret, __func__, __LINE__);
        LOG("venc_stop done ret=0x%x", ret);
    }
    LOG("osd_deinit start");
    osd_deinit();
    LOG("osd_deinit done");

    if (status >= STATUS_VENC_CREATED) {
        LOG("venc_destroy start");
        ret = kd_mpi_venc_destroy_chn(VENC_CHN);
        CHECK_RET(ret, __func__, __LINE__);
        LOG("venc_destroy done ret=0x%x", ret);

        LOG("venc_close_fd start");
        ret = kd_mpi_venc_close_fd();
        CHECK_RET(ret, __func__, __LINE__);
        LOG("venc_close_fd done");
    }

    if (status >= STATUS_VB_INIT) {
        LOG("vb_exit start");
        ret = kd_mpi_vb_exit();
        CHECK_RET(ret, __func__, __LINE__);
        LOG("vb_exit done ret=0x%x", ret);
        status = STATUS_IDLE;
    }

    LOG("Cleanup complete");
}

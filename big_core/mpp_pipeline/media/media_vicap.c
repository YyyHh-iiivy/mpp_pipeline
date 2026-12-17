#include "mpp_pipeline.h"

/* K230 通过 out_win 指定输出尺寸，两路都保持 crop_enable 和 scale_enable 为零。 */
static k_s32 vicap_set_channel_attr(k_vicap_chn chn, const k_vicap_window *sensor_win)
{
    k_vicap_chn_attr attr = {0};
    if (chn == AI_VICAP_CHN) {
        attr.out_win = (k_vicap_window){0, 0, ALIGN_UP(AI_WIDTH, 16), AI_HEIGHT};
        attr.crop_win = *sensor_win;
        attr.pix_format = AI_PIXEL_FORMAT;
        attr.buffer_num = AI_BUF_CNT;
        attr.buffer_size = AI_CHN_BUF_SIZE;
    } else {
        attr.out_win = (k_vicap_window){0, 0, ALIGN_UP(ENC_WIDTH, 16), ENC_HEIGHT};
        attr.crop_win = attr.out_win;
        attr.pix_format = PIXEL_FORMAT_YUV_SEMIPLANAR_420;
        attr.buffer_num = INPUT_BUF_CNT;
        attr.buffer_size = CHN_BUF_SIZE;
    }
    attr.scale_win = attr.out_win;
    attr.chn_enable = K_TRUE;
    attr.alignment = 12;  /* SDK 用指数表示对齐，2^12 字节。 */
    attr.fps = VICAP_OUTPUT_FPS;

    k_s32 ret = kd_mpi_vicap_set_chn_attr(VICAP_DEV, chn, attr);
    if (ret)
        LOG("kd_mpi_vicap_set_chn_attr failed! chn=%d ret=0x%x", chn, ret);
    return ret;
}

static k_s32 vicap_try_config(k_vicap_sensor_type sensor_type)
{
    k_vicap_dev_attr dev = {.sensor_info.sensor_type = sensor_type};
    k_s32 ret = kd_mpi_vicap_get_sensor_info(sensor_type, &dev.sensor_info);
    if (ret) {
        LOG("kd_mpi_vicap_get_sensor_info failed! ret=0x%x (sensor_type=%d)", ret, sensor_type);
        return ret;
    }
    LOG("Sensor detected: %s", dev.sensor_info.sensor_name);

    dev.acq_win.width = dev.sensor_info.width;
    dev.acq_win.height = dev.sensor_info.height;
    dev.mode = VICAP_WORK_ONLINE_MODE;
    dev.pipe_ctrl.bits.ae_enable = 1;
    dev.pipe_ctrl.bits.awb_enable = 1;
    ret = kd_mpi_vicap_set_dev_attr(VICAP_DEV, dev);
    if (ret) {
        LOG("kd_mpi_vicap_set_dev_attr failed! ret=0x%x", ret);
        return ret;
    }

    ret = vicap_set_channel_attr(VICAP_CHN, &dev.acq_win);
    if (ret)
        return ret;
    ret = vicap_set_channel_attr(AI_VICAP_CHN, &dev.acq_win);
    if (ret)
        return ret;

    ret = kd_mpi_vicap_init(VICAP_DEV);
    if (ret) {
        LOG("kd_mpi_vicap_init failed! ret=0x%x", ret);
        k_s32 cleanup_ret = kd_mpi_vicap_deinit(VICAP_DEV);
        CHECK_RET(cleanup_ret, __func__, __LINE__);
        return ret;
    }
    LOG("VICAP init OK");
    return 0;
}

k_s32 vicap_config(k_vicap_sensor_type sensor_type)
{
    const k_vicap_sensor_type fallback[] = {
        SENSOR_TYPE,
        GC2093_MIPI_CSI0_1920X1080_30FPS_10BIT_LINEAR,
        GC2093_MIPI_CSI1_1920X1080_30FPS_10BIT_LINEAR
    };
    k_s32 ret = vicap_try_config(sensor_type);
    if (!ret)
        return 0;

    LOG("Primary sensor_type=%d failed. Trying GC2093 CSI fallbacks...", sensor_type);
    for (k_u32 i = 0; ret && i < sizeof(fallback) / sizeof(fallback[0]); i++) {
        if (fallback[i] != sensor_type)
            ret = vicap_try_config(fallback[i]);
    }
    return ret;
}

k_s32 vicap_start(void)
{
    k_s32 ret = kd_mpi_vicap_start_stream(VICAP_DEV);
    if (ret)
        LOG("kd_mpi_vicap_start_stream failed! ret=0x%x", ret);
    else
        LOG("VICAP stream started");
    return ret;
}

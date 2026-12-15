#include "mpp_pipeline.h"

/* 公共池约 6*4MB + 4*1MB + 6*452KiB，依次用于输入、码流及 AI 旁路。 */
k_s32 vb_init(void)
{
    /* 未指定的池和 mmz_name 均清零，VB 从匿名内存区分配。 */
    const k_vb_config config = {
        .max_pool_cnt = 3,
        .comm_pool = {
            {.blk_size = FRAME_BUF_SIZE, .blk_cnt = INPUT_BUF_CNT, .mode = VB_REMAP_MODE_NOCACHE},
            {.blk_size = STREAM_BUF_SIZE, .blk_cnt = OUTPUT_BUF_CNT, .mode = VB_REMAP_MODE_NOCACHE},
            {.blk_size = AI_CHN_BUF_SIZE, .blk_cnt = AI_BUF_CNT, .mode = VB_REMAP_MODE_NOCACHE}
        }
    };

    k_s32 ret = kd_mpi_vb_set_config(&config);
    if (ret) {
        LOG("kd_mpi_vb_set_config failed! ret=0x%x", ret);
        return ret;
    }

    ret = kd_mpi_vb_init();
    if (ret)
        LOG("kd_mpi_vb_init failed! ret=0x%x", ret);
    else
        LOG("VB pool init OK");
    return ret;
}

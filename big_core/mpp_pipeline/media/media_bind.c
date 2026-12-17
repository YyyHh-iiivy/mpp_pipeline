#include "mpp_pipeline.h"

static void pipeline_venc_endpoints(k_mpp_chn *vi, k_mpp_chn *venc)
{
    *vi = (k_mpp_chn){K_ID_VI, VICAP_CHN, VICAP_CHN};
    *venc = (k_mpp_chn){K_ID_VENC, 0, VENC_CHN};
}

k_s32 vi_bind_venc(void)
{
    k_mpp_chn vi, venc;
    pipeline_venc_endpoints(&vi, &venc);
    k_s32 ret = kd_mpi_sys_bind(&vi, &venc);
    if (ret)
        LOG("kd_mpi_sys_bind failed! ret=0x%x", ret);
    else
        LOG("VI->VENC bind OK");
    return ret;
}

k_s32 vi_unbind_venc(void)
{
    k_mpp_chn vi, venc;
    pipeline_venc_endpoints(&vi, &venc);
    /* 清理入口统一记录解绑错误和返回值。 */
    return kd_mpi_sys_unbind(&vi, &venc);
}

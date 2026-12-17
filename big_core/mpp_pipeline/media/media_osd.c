#include "mpp_pipeline.h"
#include "mpp_time.h"
#include "motion_detected_osd_512x96_argb8888.h"

#define OSD_REGION_INDEX 0
#define OSD_START_X      32
#define OSD_START_Y      32
#define OSD_BUF_SIZE     ALIGN_UP(MOTION_DETECTED_OSD_SIZE, 0x1000)
#define OSD_HIDE_DEADLINE_GRACE_MS 20

/* 主线程在 VENC 启动前初始化，运行期间只有 AI 线程更新显隐和截止时间。 */
static k_bool g_osd_inited;
static k_vb_blk_handle g_osd_block = VB_INVALID_HANDLE;
static void *g_osd_virt_addr;
static k_venc_2d_osd_attr g_osd_attr;
static k_u64 g_osd_hide_deadline_ms;

static k_s32 osd_set_alpha(k_u32 alpha)
{
    g_osd_attr.osd_alpha = alpha;
    k_s32 ret = kd_mpi_venc_set_2d_osd_param(VENC_CHN, OSD_REGION_INDEX, &g_osd_attr);
    if (ret)
        LOG("kd_mpi_venc_set_2d_osd_param alpha=%u failed! ret=0x%x", alpha, ret);

    return ret;
}

static void osd_release_buffer(void)
{
    k_s32 ret;

    /* 释放顺序与申请顺序相反：先 munmap，再 release VB block。 */
    if (g_osd_virt_addr) {
        ret = kd_mpi_sys_munmap(g_osd_virt_addr, OSD_BUF_SIZE);
        CHECK_RET(ret, __func__, __LINE__);
        g_osd_virt_addr = NULL;
    }

    ret = kd_mpi_vb_release_block(g_osd_block);
    CHECK_RET(ret, __func__, __LINE__);
    g_osd_block = VB_INVALID_HANDLE;
}

k_s32 osd_init(void)
{
    k_s32 ret = -1;
    k_s32 detach_ret;

    if (g_osd_inited)
        return 0;

    g_osd_block = kd_mpi_vb_get_block(VB_INVALID_POOLID, OSD_BUF_SIZE, NULL);
    if (g_osd_block == VB_INVALID_HANDLE) {
        LOG("kd_mpi_vb_get_block(OSD) failed! size=%u", (k_u32)OSD_BUF_SIZE);
        return -1;
    }

    k_u64 phys = kd_mpi_vb_handle_to_phyaddr(g_osd_block);
    if (!phys) {
        LOG("kd_mpi_vb_handle_to_phyaddr(OSD) failed!");
        goto fail;
    }
    if (phys > 0xffffffffULL) {
        LOG("OSD phys addr out of 32-bit range: 0x%llx", (unsigned long long)phys);
        goto fail;
    }

    g_osd_virt_addr = kd_mpi_sys_mmap_cached(phys, OSD_BUF_SIZE);
    if (!g_osd_virt_addr) {
        LOG("kd_mpi_sys_mmap_cached(OSD) failed!");
        goto fail;
    }

    /* 硬件读取前刷新一次。后续显隐只改 alpha，无需重写图像。 */
    memset(g_osd_virt_addr, 0, OSD_BUF_SIZE);
    memcpy(g_osd_virt_addr, g_motion_detected_osd_argb8888, MOTION_DETECTED_OSD_SIZE);
    ret = kd_mpi_sys_mmz_flush_cache(phys, g_osd_virt_addr, OSD_BUF_SIZE);
    if (ret) {
        LOG("kd_mpi_sys_mmz_flush_cache(OSD) failed! ret=0x%x", ret);
        goto fail;
    }

    g_osd_attr = (k_venc_2d_osd_attr){
        .width = MOTION_DETECTED_OSD_WIDTH,
        .height = MOTION_DETECTED_OSD_HEIGHT,
        .startx = OSD_START_X,
        .starty = OSD_START_Y,
        .phys_addr = {(k_u32)phys},
        .video_alpha = 255,
        .add_order = K_VENC_2D_ADD_ORDER_VIDEO_OSD,
        .fmt = K_VENC_2D_OSD_FMT_ARGB8888
    };
    ret = kd_mpi_venc_attach_2d(VENC_CHN);
    if (ret) {
        LOG("kd_mpi_venc_attach_2d failed! ret=0x%x", ret);
        goto fail;
    }
    ret = kd_mpi_venc_set_2d_mode(VENC_CHN, K_VENC_2D_CALC_MODE_OSD);
    if (ret) {
        LOG("kd_mpi_venc_set_2d_mode failed! ret=0x%x", ret);
        goto detach;
    }
    ret = kd_mpi_venc_set_2d_osd_param(VENC_CHN, OSD_REGION_INDEX, &g_osd_attr);
    if (ret) {
        LOG("kd_mpi_venc_set_2d_osd_param failed! ret=0x%x", ret);
        goto detach;
    }

    g_osd_inited = K_TRUE;
    LOG("VENC 2D OSD init OK: %ux%u ARGB8888 at (%u,%u), phys=0x%llx",
        (k_u32)MOTION_DETECTED_OSD_WIDTH, (k_u32)MOTION_DETECTED_OSD_HEIGHT,
        (k_u32)OSD_START_X, (k_u32)OSD_START_Y, (unsigned long long)phys);
    return 0;

detach:
    detach_ret = kd_mpi_venc_detach_2d(VENC_CHN);
    CHECK_RET(detach_ret, __func__, __LINE__);
fail:
    osd_release_buffer();
    return ret;
}

k_s32 osd_set_motion_visible(k_u32 visible, k_u32 duration_ms)
{
    k_u32 target_alpha = visible ? 255 : 0;

    if (!g_osd_inited) {
        LOG("OSD motion visible=%u requested before osd_init", visible);
        return -1;
    }

    /* 同一显隐状态只续期，避免重复向 VENC 下发参数。 */
    g_osd_hide_deadline_ms = 0;
    if (g_osd_attr.osd_alpha != target_alpha) {
        k_s32 ret = osd_set_alpha(target_alpha);
        if (ret)
            return ret;
    }

    if (visible && duration_ms)
        g_osd_hide_deadline_ms = monotonic_ms() + duration_ms;

    return 0;
}

/* 保留 AI 线程轮询。历史 RT 定时器删除曾阻塞退出。 */
k_s32 osd_poll_auto_hide(void)
{
    if (!g_osd_hide_deadline_ms ||
        monotonic_ms() + OSD_HIDE_DEADLINE_GRACE_MS < g_osd_hide_deadline_ms)
        return 0;

    g_osd_hide_deadline_ms = 0;
    if (!g_osd_inited || !g_osd_attr.osd_alpha)
        return 0;

    k_s32 ret = osd_set_alpha(0);
    if (!ret)
        LOG("OSD auto hide alpha=0");
    return ret;
}

void osd_deinit(void)
{
    if (!g_osd_inited)
        return;

    g_osd_hide_deadline_ms = 0;
    LOG("VENC 2D OSD detach start");
    k_s32 ret = kd_mpi_venc_detach_2d(VENC_CHN);
    CHECK_RET(ret, __func__, __LINE__);
    LOG("VENC 2D OSD detach done");

    LOG("OSD buffer release start");
    osd_release_buffer();
    LOG("OSD buffer release done");
    memset(&g_osd_attr, 0, sizeof(g_osd_attr));
    g_osd_inited = K_FALSE;
    LOG("VENC 2D OSD deinit OK");
}

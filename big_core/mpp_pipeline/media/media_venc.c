#include "mpp_pipeline.h"

/* VENC 通道的目标帧率与 VICAP 输出配置分别设置。 */
k_s32 venc_create_chn(k_u32 chn, k_u32 bitrate)
{
    k_venc_chn_attr attr = {0};

    /* 编码器属性 */
    attr.venc_attr.type            = K_PT_H265;
    attr.venc_attr.profile         = VENC_PROFILE_H265_MAIN;
    attr.venc_attr.pic_width       = ENC_WIDTH;
    attr.venc_attr.pic_height      = ENC_HEIGHT;
    attr.venc_attr.stream_buf_size = STREAM_BUF_SIZE;
    attr.venc_attr.stream_buf_cnt  = OUTPUT_BUF_CNT;

    /* 码率控制: CBR */
    attr.rc_attr.rc_mode           = K_VENC_RC_MODE_CBR;
    attr.rc_attr.cbr.src_frame_rate = SRC_FPS;
    attr.rc_attr.cbr.dst_frame_rate = DST_FPS;
    attr.rc_attr.cbr.bit_rate       = bitrate;
    attr.rc_attr.cbr.gop            = VENC_GOP;  /* 跟随 DST_FPS，约 1 秒一个 I 帧 */

    k_s32 ret = kd_mpi_venc_create_chn(chn, &attr);
    if (ret)
        LOG("kd_mpi_venc_create_chn failed! ret=0x%x", ret);
    else
        LOG("VENC chn=%u create OK", chn);
    return ret;
}

k_s32 venc_start_chn(k_u32 chn)
{
    k_s32 ret = kd_mpi_venc_start_chn(chn);
    if (ret)
        LOG("kd_mpi_venc_start_chn failed! ret=0x%x", ret);
    else
        LOG("VENC chn=%u start OK", chn);
    return ret;
}

#define STREAM_ERROR_LOG_INTERVAL 25U
#define STREAM_STATS_INTERVAL 150U

static pipeline_worker stream_worker;

typedef struct {
    k_u32 frames;
    k_u32 bytes;
    k_u32 interval_frames;
} stream_stats;

/* 每次 get 成功都走这里。停止期间取得的最后一帧直接归还，不提交也不计数。 */
static void deliver_stream(k_u32 chn, k_venc_stream *output, stream_stats *stats)
{
    stream_release_owner release_owner = STREAM_RELEASE_BY_CALLER;

    if (stream_worker.running) {
        /* 统计沿用非 header pack 数，提交失败也计入取流量。 */
        for (k_u32 i = 0; i < output->pack_cnt; i++) {
            if (output->pack[i].type == K_VENC_HEADER)
                continue;
            stats->frames++;
            stats->interval_frames++;
            stats->bytes += output->pack[i].len;
        }
        k_s32 ret = stream_export_submit_venc_stream(chn, output, &release_owner);
        if (ret)
            LOG("stream_export_submit_venc_stream failed! ret=0x%x", ret);
    }
    if (release_owner == STREAM_RELEASE_BY_CALLER) {
        k_s32 ret = kd_mpi_venc_release_stream(chn, output);
        if (ret)
            LOG("kd_mpi_venc_release_stream failed! ret=0x%x", ret);
    }
}

/* 收到信号后仍取流，直到清理流程停止 VICAP 并显式通知本线程。 */
static void stream_thread(void *arg)
{
    k_u32 chn = (k_u32)(k_u64)arg;
    stream_stats stats = {0};
    k_u32 query_fail_count = 0;
    k_u32 get_fail_count = 0;

    LOG("Stream thread started");
    time_t start_time = time(NULL);
    time_t last_log = start_time;

    while (stream_worker.running) {
        k_venc_chn_status status;
        k_s32 ret = kd_mpi_venc_query_status(chn, &status);
        if (ret) {
            if (!stream_worker.running)
                break;
            if (query_fail_count++ % STREAM_ERROR_LOG_INTERVAL == 0)
                LOG("kd_mpi_venc_query_status failed! ret=0x%x", ret);
            rt_thread_mdelay(50);
            continue;
        }
        query_fail_count = 0;

        /* 栈上只存本次调用的描述符，跨核提交会复制释放凭据。 */
        k_venc_pack packs[VENC_MAX_PACKS] = {0};
        k_venc_stream output = {.pack = packs, .pack_cnt = status.cur_packs ? status.cur_packs : 1};
        if (output.pack_cnt > VENC_MAX_PACKS)
            output.pack_cnt = VENC_MAX_PACKS;

        /* 有限等待编码完成，保证信号退出和 cleanup 能回收线程 */
        ret = kd_mpi_venc_get_stream(chn, &output, VENC_GET_STREAM_TIMEOUT_MS);
        if (ret) {
            if (!stream_worker.running)
                break;
            /* 无新码流时也必须处理读端已经完成的消息。 */
            k_s32 flush_ret = stream_export_flush();
            if (get_fail_count++ % STREAM_ERROR_LOG_INTERVAL == 0) {
                if (flush_ret)
                    LOG("stream_export_flush failed! ret=0x%x", flush_ret);
                LOG("kd_mpi_venc_get_stream timeout/no stream ret=0x%x", ret);
            }
            continue;
        }
        get_fail_count = 0;
        deliver_stream(chn, &output, &stats);
        if (!stream_worker.running)
            break;

        /* 本地日志模式下也需主动让出调度，保证停止信号能及时处理。 */
        rt_thread_mdelay(1);
        if (stats.interval_frames >= STREAM_STATS_INTERVAL) {
            time_t now = time(NULL);
            double elapsed = difftime(now, last_log);
            double fps = elapsed > 0 ? stats.interval_frames / elapsed : 0;
            LOG("=== Stats: %u frames in %.1fs, %.1f fps, total %u bytes, pending=%u ===",
                stats.interval_frames, elapsed, fps, stats.bytes, stream_export_get_pending_count());
            stats.interval_frames = 0;
            last_log = now;
        }
    }

    double elapsed = difftime(time(NULL), start_time);
    LOG("Stream thread exit. Total: %u frames, %u bytes in %.1fs (avg %.1f fps)",
        stats.frames, stats.bytes, elapsed, elapsed > 0 ? stats.frames / elapsed : 0);
    rt_sem_release(stream_worker.exited);
}

k_s32 stream_thread_start(void)
{
    return worker_start(&stream_worker, "mpp_str", "strdone", stream_thread,
                        (void *)(k_u64)VENC_CHN, STREAM_THREAD_PRIORITY);
}

void stream_thread_stop(void)
{
    if (!stream_worker.exited)
        return;

    LOG("stream_thread_stop start");
    if (worker_stop(&stream_worker, "Stream", STREAM_THREAD_EXIT_TIMEOUT_MS))
        LOG("stream_thread_stop done");
    else
        LOG("stream_thread_stop timeout; continue cleanup");
}

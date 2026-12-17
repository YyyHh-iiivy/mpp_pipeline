/* Drive the application through actual RT entry points with deterministic SDK events. */
#include <assert.h>
#include <pthread.h>
#include "mpp_pipeline.h"
#include "k_datafifo.h"
#include "mpp_nalu_ipc.h"

int pipeline_main(void);
static const char *scenario;
static k_u64 now = 1000, last_dump;
static k_u8 pixels[512 * 96 * 4], luma[16];
static int vb, venc, attached, block, mapped, started, vi, bound, streaming, fifo;
static int sensors, alpha_calls, alpha, dumped, mapped_y, processed, attempts;
static int queries, gets, released, flushes, writes, critical;
static mpp_nalu_ipc_msg item;
static K_DATAFIFO_RELEASESTREAM_FN_PTR done;
static struct rt_thread threads[2];
static struct rt_semaphore sems[2];
static void (*entry[2])(void *);
static void *args[2];
static int live[2], signals[2], waits[2], running;
static pthread_t worker;
static pthread_barrier_t stop_gate;

static int is(const char *name)
{
    return strcmp(scenario, name) == 0;
}

static int step(const char *name)
{
    printf("call %s\n", name);
    return is(name) ? -7 : 0;
}

int mock_clock_gettime(clockid_t clock, struct timespec *ts)
{
    assert(clock == CLOCK_MONOTONIC);
    ts->tv_sec = now / 1000;
    ts->tv_nsec = now % 1000 * 1000000;
    return 0;
}

time_t mock_time(time_t *out)
{
    assert(!out);
    return now / 1000;
}

k_s32 kd_mpi_vb_set_config(const k_vb_config *cfg)
{
    const k_u32 counts[] = {6, 4, 6};
    const k_u32 sizes[] = {4149248, 1040384, AI_USE_Y_ONLY_FORMAT ? 307200 : 462848};

    assert(!vb && cfg->max_pool_cnt == 3);
    for (int i = 0; i < 3; i++) {
        assert(cfg->comm_pool[i].blk_cnt == counts[i]);
        assert(cfg->comm_pool[i].blk_size == sizes[i]);
        assert(cfg->comm_pool[i].mode == VB_REMAP_MODE_NOCACHE);
    }
    return step("vb_config");
}

k_s32 kd_mpi_vb_init(void)
{
    vb = !step("vb_init");
    return vb ? 0 : -7;
}

k_s32 kd_mpi_vb_exit(void)
{
    assert(vb && !venc && !block);
    vb = 0;
    return step("vb_exit");
}

k_s32 kd_mpi_venc_create_chn(k_u32 chn, k_venc_chn_attr *attr)
{
    k_venc_cbr cbr = attr->rc_attr.cbr;
    assert(vb && !venc && chn == 0);
    assert(attr->venc_attr.type == K_PT_H265 && attr->venc_attr.profile == VENC_PROFILE_H265_MAIN);
    assert(attr->venc_attr.pic_width == 1920 && attr->venc_attr.pic_height == 1080);
    assert(attr->venc_attr.stream_buf_cnt == 4 && attr->venc_attr.stream_buf_size == 1040384);
    assert(attr->rc_attr.rc_mode == K_VENC_RC_MODE_CBR);
    assert(cbr.src_frame_rate == 30 && cbr.dst_frame_rate == 15 && cbr.gop == 15 && cbr.bit_rate == 4000);
    venc = !step("venc_create");
    return venc ? 0 : -7;
}

k_vb_blk_handle kd_mpi_vb_get_block(k_u32 pool, k_u64 size, const k_char *name)
{
    assert(venc && !block && pool == VB_INVALID_POOLID && size == sizeof(pixels) && !name);
    block = !step("osd_block");
    return block ? 12 : VB_INVALID_HANDLE;
}

k_u64 kd_mpi_vb_handle_to_phyaddr(k_vb_blk_handle handle)
{
    assert(block && handle == 12);
    if (step("osd_phys"))
        return 0;
    return is("osd_high") ? 0x100000000UL : 0x12340000;
}

void *kd_mpi_sys_mmap_cached(k_u64 addr, k_u32 size)
{
    assert(block && addr == 0x12340000 && size == sizeof(pixels));
    mapped = !step("osd_map");
    return mapped ? pixels : NULL;
}

k_s32 kd_mpi_sys_mmz_flush_cache(k_u64 addr, void *ptr, k_u32 size)
{
    assert(mapped && addr == 0x12340000 && ptr == pixels && size == sizeof(pixels));
    assert(memchr(ptr, 255, size));
    return step("osd_flush");
}

k_s32 kd_mpi_venc_attach_2d(k_u32 chn)
{
    assert(!chn && mapped && !started);
    attached = !step("attach");
    return attached ? 0 : -7;
}

k_s32 kd_mpi_venc_set_2d_mode(k_u32 chn, k_venc_2d_calc_mode mode)
{
    assert(!chn && attached && mode == K_VENC_2D_CALC_MODE_OSD);
    return step("mode");
}

k_s32 kd_mpi_venc_set_2d_osd_param(k_u32 chn, k_u8 index, const k_venc_2d_osd_attr *attr)
{
    assert(!chn && !index && attached && !dumped);
    assert(attr->width == 512 && attr->height == 96 && attr->startx == 32 && attr->starty == 32);
    assert(attr->fmt == K_VENC_2D_OSD_FMT_ARGB8888 && attr->phys_addr[0] == 0x12340000);
    assert(attr->video_alpha == 255 && !attr->bg_alpha && !attr->bg_color);
    assert(attr->add_order == K_VENC_2D_ADD_ORDER_VIDEO_OSD);
    alpha = attr->osd_alpha;
    alpha_calls++;
    if (is("alpha_error") && processed == 3 && alpha == 255)
        return -7;
    return step("param");
}

k_s32 kd_mpi_venc_detach_2d(k_u32 chn)
{
    assert(!chn && attached && !started);
    attached = 0;
    return step("detach");
}

k_s32 kd_mpi_sys_munmap(void *ptr, k_u32 size)
{
    if (ptr == pixels) {
        assert(mapped && !attached && size == sizeof(pixels));
        mapped = 0;
        return step("osd_unmap");
    }
    assert(ptr == luma && dumped && mapped_y && size == sizeof(luma));
    mapped_y = 0;
    return step("unmap_y");
}

k_s32 kd_mpi_vb_release_block(k_vb_blk_handle handle)
{
    assert(handle == 12 && block && !mapped && !attached);
    block = 0;
    return step("release_block");
}

k_s32 kd_mpi_venc_start_chn(k_u32 chn)
{
    assert(!chn && attached && !alpha && alpha_calls == 1);
    started = !step("venc_start");
    return started ? 0 : -7;
}

k_s32 kd_mpi_venc_stop_chn(k_u32 chn)
{
    assert(!chn && started && !fifo && !vi);
    started = 0;
    return step("venc_stop");
}

k_s32 kd_mpi_venc_destroy_chn(k_u32 chn)
{
    assert(!chn && venc && !started && !block);
    venc = 0;
    return step("destroy");
}

k_s32 kd_mpi_venc_close_fd(void)
{
    assert(!venc && vb);
    return step("close_fd");
}

k_s32 kd_mpi_vicap_get_sensor_info(k_vicap_sensor_type type, k_vicap_sensor_info *sensor)
{
    const k_vicap_sensor_type order[] = {GC2093_MIPI_CSI2_1920X1080_30FPS_10BIT_LINEAR,
        GC2093_MIPI_CSI0_1920X1080_30FPS_10BIT_LINEAR, GC2093_MIPI_CSI1_1920X1080_30FPS_10BIT_LINEAR};
    assert(started && sensors < 3 && type == order[sensors] && sensor->sensor_type == type);
    sensors++;
    sensor->sensor_name = "gc2093";
    sensor->width = 1920;
    sensor->height = 1080;
    if (is("fallback") && sensors < 3)
        return -7;
    return step("sensor");
}

k_s32 kd_mpi_vicap_set_dev_attr(k_vicap_dev dev, k_vicap_dev_attr attr)
{
    assert(!dev && attr.mode == VICAP_WORK_ONLINE_MODE && attr.acq_win.width == 1920);
    assert(attr.acq_win.height == 1080 && attr.pipe_ctrl.bits.ae_enable && attr.pipe_ctrl.bits.awb_enable);
    return step("device");
}

k_s32 kd_mpi_vicap_set_chn_attr(k_vicap_dev dev, k_vicap_chn chn, k_vicap_chn_attr attr)
{
    assert(!dev && (chn == 0 || chn == 2) && attr.chn_enable && attr.fps == 15);
    assert(!attr.crop_enable && !attr.scale_enable && attr.alignment == 12);
    assert(attr.crop_win.width == 1920 && attr.crop_win.height == 1080);
    assert(attr.out_win.width == (chn ? 640 : 1920) && attr.out_win.height == (chn ? 480 : 1080));
    assert(!memcmp(&attr.out_win, &attr.scale_win, sizeof(attr.out_win)));
    assert(attr.buffer_num == 6);
    if (chn && AI_USE_Y_ONLY_FORMAT) {
        assert(attr.pix_format == PIXEL_FORMAT_YUV_400 && attr.buffer_size == 307200);
    } else {
        assert(attr.pix_format == PIXEL_FORMAT_YUV_SEMIPLANAR_420);
        assert(attr.buffer_size == (chn ? 462848 : 3112960));
    }
    return step(chn ? "channel2" : "channel0");
}

k_s32 kd_mpi_vicap_init(k_vicap_dev dev)
{
    assert(!dev && !vi);
    vi = !step("vi_init");
    return vi ? 0 : -7;
}

k_s32 kd_mpi_vicap_deinit(k_vicap_dev dev)
{
    assert(!dev && !bound && (vi || is("vi_init")));
    vi = 0;
    return step("vi_deinit");
}

static void check_link(k_mpp_chn *src, k_mpp_chn *dst)
{
    assert(vi && started && !streaming);
    assert(src->mod_id == K_ID_VI && !src->dev_id && !src->chn_id);
    assert(dst->mod_id == K_ID_VENC && !dst->dev_id && !dst->chn_id);
}

k_s32 kd_mpi_sys_bind(k_mpp_chn *src, k_mpp_chn *dst)
{
    check_link(src, dst);
    bound = !step("bind");
    return bound ? 0 : -7;
}

k_s32 kd_mpi_sys_unbind(k_mpp_chn *src, k_mpp_chn *dst)
{
    check_link(src, dst);
    assert(bound);
    bound = 0;
    return step("unbind");
}

k_s32 kd_mpi_vicap_start_stream(k_vicap_dev dev)
{
    assert(!dev && bound);
    streaming = !step("vi_start");
    return streaming ? 0 : -7;
}

k_s32 kd_mpi_vicap_stop_stream(k_vicap_dev dev)
{
    assert(!dev && streaming && (!live[0] || is("timeout")));
    streaming = 0;
    return step("vi_stop");
}

k_s32 kd_mpi_vicap_dump_frame(k_vicap_dev dev, k_vicap_chn chn, k_vicap_dump_format format,
                              k_video_frame_info *info, k_u32 timeout)
{
    assert(!dev && chn == 2 && format == VICAP_DUMP_YUV && timeout == 50);
    assert(streaming && !dumped && !mapped_y);
    if (attempts)
        assert(now == last_dump + 1000 / AI_MOTION_ACQUIRE_FPS);
    attempts++;
    if (attempts == 1 && is("steady"))
        now += 5000;  /* Slow dump. The next deadline starts after it returns. */
    last_dump = now;
    if (attempts == 1)
        return -7;
    dumped = 1;
    /* Last sample exercises the SDK's zero-stride fallback. */
    info->v_frame.width = attempts == 6 ? 8 : 6;
    info->v_frame.height = attempts == 2 ? 0 : 2;
    info->v_frame.stride[0] = attempts == 6 ? 0 : 8;
    info->v_frame.phys_addr[0] = 0x9000;
    info->v_frame.pts = attempts == 4 ? 17 : 0;
    return step("dump");
}

void *kd_mpi_sys_mmap(k_u64 addr, k_u32 size)
{
    assert(dumped && addr == 0x9000 && size == sizeof(luma));
    if (attempts == 3)
        return NULL;
    mapped_y = 1;
    return luma;
}

k_s32 kd_mpi_vicap_dump_release(k_vicap_dev dev, k_vicap_chn chn, const k_video_frame_info *info)
{
    assert(!dev && chn == 2 && dumped && !mapped_y && info->v_frame.phys_addr[0] == 0x9000);
    dumped = 0;
    return step("release_y");
}

k_s32 motion_detect_process(const ai_gray_frame_view *frame, motion_detect_result *result)
{
    assert(dumped && mapped_y && frame->y == luma && frame->stride == 8);
    assert(frame->frame_id == (k_u64)++processed && frame->height == 2);
    assert(frame->width == (processed == 3 ? 8 : 6));
    assert(frame->timestamp_ms == (processed == 1 ? 17 : now));
    if (is("detect_error") && processed == 3)
        return -7;
    result->motion_score = 100;
    result->is_motion = 1;
    return 0;
}

void rt_enter_critical(void)
{
    assert(!critical && !dumped);
    critical = 1;
}

void rt_exit_critical(void)
{
    assert(critical);
    critical = 0;
}

k_s32 kd_datafifo_open(k_datafifo_handle *handle, k_datafifo_params_s *params)
{
    assert(streaming && params->u32EntriesNum == 3);
    *handle = 42;
    fifo = !step("fifo");
    return fifo ? 0 : -7;
}

k_s32 kd_datafifo_close(k_datafifo_handle handle)
{
    assert(handle == 42 && fifo && !streaming && (!live[1] || is("timeout")));
    fifo = 0;
    return step("fifo_close");
}

k_s32 kd_datafifo_cmd(k_datafifo_handle handle, k_datafifo_cmd_e cmd, void *arg)
{
    assert(handle == 42 && fifo && !critical);
    switch (cmd) {
    case DATAFIFO_CMD_SET_DATA_RELEASE_CALLBACK:
        done = arg;
        break;
    case DATAFIFO_CMD_GET_PHY_ADDR:
        *(k_u64 *)arg = 0x100000;
        break;
    case DATAFIFO_CMD_GET_AVAIL_WRITE_LEN:
        *(k_u32 *)arg = 512;
        break;
    case DATAFIFO_CMD_WRITE_DONE:
        writes++;
        break;
    default:
        abort();
    }
    return 0;
}

k_s32 kd_datafifo_write(k_datafifo_handle handle, void *data)
{
    assert(handle == 42 && fifo && !critical);
    if (data) {
        item = *(mpp_nalu_ipc_msg *)data;
        assert(item.reserved == (!writes && !is("release_y") && !is("detect_error")));
        assert(item.frame_pts == 123 && item.pack_cnt == 1);
        if (is("write_error"))
            return -7;
    } else {
        flushes++;
        if (writes > released)
            done(&item);
    }
    return 0;
}

k_s32 kd_mpi_venc_query_status(k_u32 chn, k_venc_chn_status *status)
{
    assert(!chn && started);
    queries++;
    status->cur_packs = queries == (is("steady") ? 153 : 3) ? 10 : 0;
    return queries == 1 ? -7 : 0;
}

k_s32 kd_mpi_venc_get_stream(k_u32 chn, k_venc_stream *stream, k_s32 timeout)
{
    int timeout_get = is("steady") ? 152 : 2;
    assert(!chn && timeout == 200 && stream->pack && ++gets <= timeout_get + 1);
    assert(stream->pack_cnt == (gets == timeout_get ? 8U : 1U));
    if (gets == timeout_get)
        return -7;
    if (gets == timeout_get + 1) {
        assert(released == timeout_get - 1 && flushes == timeout_get);
        pthread_barrier_wait(&stop_gate);
        pthread_barrier_wait(&stop_gate);
        if (is("stop_get_error"))
            return -7;
    }
    stream->pack_cnt = 1;
    stream->pack[0] = (k_venc_pack){0x12345, 200, 123, gets == 1 ? K_VENC_HEADER : K_VENC_P_FRAME};
    return 0;
}

k_s32 kd_mpi_venc_release_stream(k_u32 chn, k_venc_stream *stream)
{
    assert(!chn && stream->pack_cnt == 1 && stream->pack[0].phys_addr == 0x12345);
    assert(stream->pack[0].pts == 123 && stream->pack[0].len == 200);
    released++;
    return step("release_venc");
}

rt_sem_t rt_sem_create(const char *name, rt_uint32_t value, rt_uint8_t flag)
{
    int id = !strcmp(name, "strdone");
    assert(fifo && !value && flag == RT_IPC_FLAG_FIFO);
    assert(id || !strcmp(name, "aidone"));
    if (step(name))
        return NULL;
    assert(!live[id]);
    live[id] = 1;
    return &sems[id];
}

rt_err_t rt_sem_delete(rt_sem_t sem)
{
    int id = sem == &sems[1];
    assert(sem == &sems[id] && live[id]);
    live[id] = 0;
    return step(id ? "delete_stream" : "delete_ai");
}

rt_tick_t rt_tick_from_millisecond(rt_int32_t ms)
{
    assert(ms == 100);
    return 73;
}

rt_err_t rt_sem_release(rt_sem_t sem)
{
    int id = sem == &sems[1];
    assert(sem == &sems[id] && live[id] && !signals[id]);
    signals[id] = 1;
    return RT_EOK;
}

rt_err_t rt_sem_take(rt_sem_t sem, rt_int32_t ticks)
{
    int id = sem == &sems[1];
    assert(sem == &sems[id] && ticks == 73 && live[id]);
    assert(id ? !vi : streaming);
    assert(++waits[id] <= 30);
    if (is("timeout") || (is("late") && waits[id] < 30))
        return -1;
    if (id && running) {
        pthread_barrier_wait(&stop_gate);
        assert(!pthread_join(worker, NULL));
        pthread_barrier_destroy(&stop_gate);
        running = 0;
    }
    if (!signals[id])
        entry[id](args[id]);
    assert(signals[id]);
    return RT_EOK;
}

rt_thread_t rt_thread_create(const char *name, void (*func)(void *), void *arg,
                             rt_uint32_t stack, rt_uint8_t priority, rt_uint32_t tick)
{
    int id = !strcmp(name, "mpp_str");
    assert(id || !strcmp(name, "ai_motion"));
    assert(stack == 16384 && tick == 10 && priority == (id ? 20 : 22));
    assert(live[id] && func && (!id || entry[0]));
    if (step(name))
        return NULL;
    entry[id] = func;
    args[id] = arg;
    return &threads[id];
}

rt_err_t rt_thread_delete(rt_thread_t tid)
{
    assert(tid == &threads[is("stream_start")] && (is("ai_start") || is("stream_start")));
    return step("delete_tid");
}

static void *stream_worker(void *unused)
{
    (void)unused;
    entry[1](args[1]);
    return NULL;
}

static void check_osd(void)
{
    assert(alpha_calls == 1 && !alpha);
    assert(!osd_init() && alpha_calls == 1);
    assert(!osd_set_motion_visible(1, 1000));
    now += 500;
    assert(!osd_set_motion_visible(1, 1000) && alpha_calls == 2);
    now += 979;
    assert(!osd_poll_auto_hide() && alpha == 255);
    now++;
    assert(!osd_poll_auto_hide() && !alpha && alpha_calls == 3);
    assert(!osd_set_motion_visible(1, 0));
    now += 10000;
    assert(!osd_poll_auto_hide() && alpha == 255);
    assert(!osd_set_motion_visible(0, 0) && !alpha);
}

rt_err_t rt_thread_startup(rt_thread_t tid)
{
    int id = tid == &threads[1];
    assert(tid == &threads[id] && live[id]);
    if (step(id ? "stream_start" : "ai_start"))
        return -7;
    if (!id || is("timeout"))
        return RT_EOK;
    check_osd();
    entry[0](args[0]);
    assert(signals[0] && processed == 3);
    assert(alpha == (is("release_y") || is("detect_error") ? 0 : 255));
    assert(!pthread_barrier_init(&stop_gate, NULL, 2));
    running = 1;
    assert(!pthread_create(&worker, NULL, stream_worker, NULL));
    pthread_barrier_wait(&stop_gate);
    return RT_EOK;
}

rt_err_t rt_thread_mdelay(rt_int32_t ms)
{
    assert(!dumped && !mapped_y);
    assert(ms == 1000 || ms == 50 || (ms > 0 && ms <= 10));
    now += ms;
    assert(now < 30000);
    if (ms == 1000 || (processed == 3 && ms == 10 && !running))
        raise(is("fallback") ? SIGTERM : SIGINT);
    return RT_EOK;
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    scenario = argv[1];
    /* The application's exit code reflects startup errors only. */
    int success = is("steady") || is("write_error") || is("stop_get_error") ||
        is("normal") || is("fallback") || is("timeout") || is("late") ||
        is("release_y") || is("detect_error") || is("alpha_error") || is("unmap_y") ||
        is("release_venc") || is("vi_stop") || is("unbind") || is("vi_deinit") ||
        is("fifo_close") || is("venc_stop") || is("detach") || is("osd_unmap") ||
        is("release_block") || is("destroy") || is("close_fd") || is("vb_exit");
    int ret = pipeline_main();

    assert((ret == 0) == success);
    assert(!vb && !venc && !attached && !block && !mapped && !started);
    assert(!vi && !bound && !streaming && !fifo && !dumped && !mapped_y && !critical);
    if (is("timeout")) {
        assert(live[0] && live[1] && waits[0] == 30 && waits[1] == 30);
    } else {
        assert(!live[0] && !live[1]);
        if (success) {
            assert(sensors == (is("fallback") ? 3 : 1));
            int submitted = is("steady") ? 151 : 1;
            assert(released == submitted + !is("stop_get_error"));
            assert(writes == submitted - is("write_error"));
            assert(gets == submitted + 2 && flushes == gets);
            int expected_waits = is("late") ? 30 : 1;
            assert(waits[0] == expected_waits && waits[1] == expected_waits && !running);
        }
    }
    printf("scenario %s passed\n", scenario);
    return 0;
}

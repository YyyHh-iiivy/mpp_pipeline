#include "mpp_pipeline.h"

/* RT-Thread 回收正常返回的动态线程，只有 startup 失败才需要主动删除线程。 */
k_s32 worker_start(pipeline_worker *worker, const char *name, const char *sem_name,
                   void (*entry)(void *), void *arg, rt_uint8_t priority)
{
    worker->exited = rt_sem_create(sem_name, 0, RT_IPC_FLAG_FIFO);
    if (!worker->exited) {
        LOG("rt_sem_create(%s) failed!", sem_name);
        return -1;
    }

    k_s32 ret = -1;
    rt_thread_t tid = rt_thread_create(name, entry, arg, WORKER_STACK_SIZE, priority, WORKER_TIMESLICE);
    if (!tid) {
        LOG("rt_thread_create(%s) failed!", name);
        goto fail;
    }

    worker->running = 1;
    ret = rt_thread_startup(tid);
    if (ret == RT_EOK)
        return 0;

    LOG("rt_thread_startup(%s) failed! ret=%d", name, ret);
    worker->running = 0;
    rt_thread_delete(tid);
fail:
    rt_sem_delete(worker->exited);
    worker->exited = RT_NULL;
    return ret;
}

k_bool worker_stop(pipeline_worker *worker, const char *label, k_u32 timeout_ms)
{
    worker->running = 0;
    for (k_u32 ms = 0; ms < timeout_ms; ms += THREAD_EXIT_POLL_MS) {
        if (rt_sem_take(worker->exited, rt_tick_from_millisecond(THREAD_EXIT_POLL_MS)) == RT_EOK) {
            rt_sem_delete(worker->exited);
            worker->exited = RT_NULL;
            return K_TRUE;
        }
    }

    /* 超时后线程仍可能发出通知，不能在此删除信号量或强制删除线程。 */
    LOG("%s thread exit wait timeout after %ums", label, timeout_ms);
    return K_FALSE;
}

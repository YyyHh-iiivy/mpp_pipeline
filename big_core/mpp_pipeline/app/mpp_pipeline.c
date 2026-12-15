#include "mpp_pipeline.h"

volatile sig_atomic_t g_running = 1;
static volatile sig_atomic_t g_stop_signal;

static void sig_handler(int signo)
{
    g_stop_signal = signo;
    g_running = 0;
}

int main(void)
{
    printf("\n========================================\n"
           "  K230 MPP pipeline test\n"
           "========================================\n\n");

    signal(SIGINT, sig_handler);
    signal(SIGTERM, sig_handler);

    k_s32 ret = pipeline_start();
    if (!ret) {
        LOG("Pipeline running");
        while (g_running)
            rt_thread_mdelay(1000);
        if (g_stop_signal)
            LOG("Received signal %d, stopping...", (int)g_stop_signal);
    }

    pipeline_cleanup();

    if (ret == 0)
        LOG("Pipeline test PASSED.");
    else
        LOG("Pipeline test FAILED (ret=0x%x). Check error codes above.", ret);

    return ret;
}

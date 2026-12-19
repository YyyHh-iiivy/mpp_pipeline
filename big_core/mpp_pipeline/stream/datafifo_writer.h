#ifndef DATAFIFO_WRITER_H
#define DATAFIFO_WRITER_H
#include "k_venc_comm.h"
k_s32 datafifo_writer_open(void);
k_s32 datafifo_writer_submit_item(const void *item, k_u32 item_len);
k_s32 datafifo_writer_prepare(k_u32 *available);
k_s32 datafifo_writer_flush(void);
void datafifo_writer_close(void);
k_bool datafifo_writer_is_ready(void);
#endif

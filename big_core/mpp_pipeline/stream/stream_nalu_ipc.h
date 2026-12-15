#ifndef STREAM_NALU_IPC_H
#define STREAM_NALU_IPC_H

#include "k_venc_comm.h"

/* 导出层的私有写端接口。只有 submit 返回 0 才由写端负责归还。 */
k_s32 nalu_ipc_init(void);
k_s32 nalu_ipc_submit_stream(k_u32 chn, const k_venc_stream *stream, k_u32 flags);
k_s32 nalu_ipc_flush(void);
k_u32 nalu_ipc_get_pending_count(void);
void nalu_ipc_deinit(void);

#endif

#ifndef STREAM_EXPORT_BACKEND_H
#define STREAM_EXPORT_BACKEND_H
#include "k_venc_comm.h"
k_s32 stream_export_backend_init(void);
k_s32 stream_export_backend_submit(k_u32 chn, const k_venc_stream *stream, k_u32 flags);
k_s32 stream_export_backend_flush(void);
k_u32 stream_export_backend_pending_count(void);
void stream_export_backend_deinit(void);
#endif

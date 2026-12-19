#ifndef VENC_PENDING_STREAMS_H
#define VENC_PENDING_STREAMS_H

#include "k_venc_comm.h"
#include "mpp_types.h"
#include "mpp_nalu_ipc.h"

k_s32 venc_pending_reserve(k_u32 chn, const k_venc_stream *stream, k_u32 flags,
                           k_u64 seq, k_u64 submit_ms, k_u32 *slot_out);
k_s32 venc_pending_publish_begin(k_u32 slot);
void venc_pending_publish_finish(k_u32 slot, k_bool published);
void venc_pending_handle_read_done(void *item);
void venc_pending_release_all(void);
k_u32 venc_pending_get_count(void);
k_u32 venc_pending_get_free_slot(void);
const mpp_nalu_ipc_msg *venc_pending_get_message(k_u32 slot);

#endif

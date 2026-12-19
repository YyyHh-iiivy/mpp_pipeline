#!/usr/bin/env bash
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=${1:-"$here/../../../.."}
src=$(cd "$root/big_core/mpp_pipeline" && pwd)
sdk=${SDK:-/home/ubuntu/k230_sdk}/src
mpp=$sdk/big/mpp
rt=$sdk/big/rt-smart/userapps
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

flags=(-std=gnu11 -g -Wall -Werror -I"$src/include" -I"$src" -I"$src/.." -I"$rt"
       -I"$mpp"/include{,/comm,/ioctl} -I"$mpp/userapps/api"
       -I"$sdk/common/cdk/user/component/datafifo/include"
       -I"$rt/sdk/rt-thread"/{include,components/{drivers,dfs,net,finsh}})
for key in AI_MOTION_ACQUIRE_FPS MOTION_STATE_DIAG_ENABLE AI_USE_Y_ONLY_FORMAT; do
    if [[ -n ${!key:-} ]]; then
        flags+=("-D$key=${!key}")
    fi
done
if [[ ${SANITIZE:-0} == 1 ]]; then
    flags+=(-fsanitize=address,undefined -fno-sanitize-recover=all -no-pie)
fi
# 用同一套 mock 对照整理前的平铺快照和当前源码。
if [[ -d "$src/app" ]]; then
    app="$src/app"
    media="$src/media"
    motion="$src/motion"
    stream="$src/stream"
else
    app="$src"
    media="$src"
    motion="$src"
    stream="$src"
fi

cd "$tmp"
gcc "${flags[@]}" -Dclock_gettime=mock_clock_gettime -c "$stream"/{stream_export,stream_export_backend,datafifo_writer,venc_pending_streams}.c
gcc "${flags[@]}" -Wextra "$here/test_export.c" stream_export.o stream_export_backend.o \
    datafifo_writer.o venc_pending_streams.o -o test_export
timeout 15 ./test_export | tee export.log
# Event IDs remain local. Verify delivery order from the observable log.
awk '/Snapshot request delivered to DATAFIFO/ {
    expected = ++count <= 8 ? count : 0
    if ($7 != "event_id=" expected) exit 1
} END { if (count != 9) exit 1 }' export.log

sources=(
    "$app"/{mpp_pipeline,media_cleanup}.c
    "$media"/media_{vb,vicap,bind,venc,osd}.c
    "$motion"/motion_{adapter,ai_frame,thread}.c
)
if [[ -f "$app/pipeline_worker.c" ]]; then
    sources+=("$app/pipeline_worker.c")
fi
gcc "${flags[@]}" -Dmain=pipeline_main -Dclock_gettime=mock_clock_gettime -Dtime=mock_time -c "${sources[@]}"
gcc "${flags[@]}" -Wextra "$here/test_pipeline.c" ./*.o -pthread -o test_pipeline
for mode in normal steady write_error stop_get_error fallback vb_config vb_init venc_create osd_block osd_phys osd_high \
            osd_map osd_flush attach mode param venc_start sensor device channel0 \
            channel2 vi_init bind vi_start fifo aidone ai_motion ai_start strdone \
            mpp_str stream_start timeout late release_y detect_error alpha_error \
            unmap_y release_venc vi_stop unbind vi_deinit fifo_close venc_stop \
            detach osd_unmap release_block destroy close_fd vb_exit; do
    timeout 10 ./test_pipeline "$mode" | tee pipeline.log
    if [[ $mode == steady ]]; then
        grep -Fq '[health:ai] uptime_s=5 ' pipeline.log
        grep -Fq '=== Stats: 150 frames ' pipeline.log
        grep -Fq 'Stream thread exit. Total: 150 frames, 30000 bytes' pipeline.log
    fi
done
echo "pipeline tests passed"

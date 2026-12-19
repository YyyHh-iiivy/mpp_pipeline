# K230 大核视频业务重构记录

业务有效代码从 **2010 行降到 1601 行，减少 409 行（20.35%）**。默认和 10 fps 诊断构建、主机回归通过。没有连接开发板，摄像头、编码质量、跨核缓存一致性、实时性能和硬件长稳均待验证。上板前应先评估下文的 DATAFIFO 写入长度风险。

## 基线与统计

分支 `后期针对运动检测优化延迟`，HEAD 为 `0bd7f90285ebc34fb9082e1874c2c6e1aaf0fc38`。以修改前工作区为准，初始无已暂存或已修改文件，仅有未跟踪的 `介绍.md`。快照 32 个文件与 HEAD、基线构建副本逐一匹配。`程序流程.md` 和本报告均为本次新增。历史 ELF、运行记录和旧版 600 秒自动退出说明不作为实测基线。

以下行数与复杂度统计属于早期重构阶段的历史数据，不代表当前 `b4110a3` 分支或本次 DATAFIFO 修复后的行数。早期统计包含 `stream_nalu_ipc.h`，后续目录整理以及本次重构已替换写端文件。减少比例按（基线 − 完成后）÷ 基线计算，负数表示增加。

| 模块 | 基线 | 完成后 | 减少行数 | 减少比例 |
|---|---:|---:|---:|---:|
| 入口、清理与 worker | 158 | 165 | −7 | −4.43% |
| VB、VENC、VICAP、绑定与 OSD | 529 | 413 | 116 | 21.93% |
| 运动采集、事件及检测接口 | 531 | 380 | 151 | 28.44% |
| 导出与 DATAFIFO，含消息协议 | 630 | 480 | 150 | 23.81% |
| 公共配置、类型与时钟 | 162 | 163 | −1 | −0.62% |
| **合计** | **2010** | **1601** | **409** | **20.35%** |

| 指标 | 基线 | 完成后 |
|---|---:|---:|
| 业务文件（C / H） | 17（13 / 4） | 20（14 / 6） |
| 注释行 / 空白行 | 279 / 418 | 79 / 294 |
| 测试文件 / 有效代码行，含 shell | 8 / 731 | 11 / 1614 |
| Lizard 1.26.1 函数数 / 圈复杂度合计 / 峰值 | 74 / 360 / 24 | 71 / 313 / 15 |
| 最长函数及 NLOC | stream_thread 95 | osd_init 69 |
| 业务对象中可写状态符号 / 其中外部可见 | 52 / 5 | 30 / 1 |
| 强全局函数符号 T / 主应用头函数声明 | 36 / 29 | 38 / 32 |
| 默认 ELF 字节 | 3,408,824 | 3,399,048 |
| text / data / bss 字节 | 2,470,037 / 210,824 / 329,722 | 2,467,973 / 210,808 / 329,698 |

交叉 nm 按 b/B/d/D 统计状态符号，聚合后的结构只计一次。仅 `g_running` 保持外部可见。T 包含 main，不计弱符号。应用头新增启动、解绑、取流启动和两个 worker 接口，原取流回调、传感器尝试配置改为文件私有。无声明、无引用的写端地址访问器已移除，物理地址仍从原日志获取。保留了共享协议及对小核、运动算法的接口。应用内部 C 符号有调整，仓库外若直接引用原内部符号需单独核对。

## 模块职责与数据流

`big_core/SConstruct` 使用 `big_core/SConscript` 的 15 个显式源文件，包含强检测实现。子目录备用清单同步增加 worker。业务文件集中在 `big_core/mpp_pipeline/`，主机回归放在 `tests/host/`。详细函数调用链见 [程序流程.md](程序流程.md)。

```mermaid
flowchart TD
    M[mpp_pipeline.c] --> C[media_cleanup.c]
    C --> V[media_vb / media_vicap / media_bind]
    C --> E[media_venc]
    C --> A[motion_thread]
    C --> O[media_osd]
    C --> X[stream_export]
    V -->|VI 0 硬件绑定| E
    A --> F[motion_ai_frame]
    A --> D[motion_adapter]
    D --> B[motion_detect_process]
    A --> O
    A -->|快照| X
    E -->|pack 元数据| X
    X --> P[stream_export_backend]
    P --> W[datafifo_writer]
    P --> R[venc_pending_streams]
    E --> W[pipeline_worker]
    A --> W
```

| 模块 | 原问题与调整 | 所有权及失败处理 |
|---|---|---|
| 入口、media_cleanup | 启动状态分散在硬件模块。主线程按最后成功阶段统一回滚 | 注册 SIGINT/SIGTERM，依次初始化 VB、创建 VENC、初始化 OSD、启动 VENC、配置 VICAP、绑定、启流、初始化导出、启动 AI 和取流线程 |
| media_vb、media_vicap、media_bind | 去掉重复配置副本，传感器信息直接写入设备属性。绑定与解绑复用端点 | 主线程持有公共池和设备生命周期。配置失败按 CSI2、CSI0、CSI1 回退，VICAP init 失败先尝试 deinit |
| media_venc、stream_export | 分离取流与归还，合并快照队列状态，队尾从队首和长度推导 | 取流线程持有 VENC 流，栈上 pack 仅当次有效。本地模式、停止期间取得的尾帧和提交失败均由该线程归还 |
| stream_export_backend、datafifo_writer、venc_pending_streams | 分开交付协调、FIFO 写入和凭据回收 | pending 预留后进入发布中，READ_DONE 使用本地副本归还；调用返回后再清槽，防止同步回调重复释放和提前复用 |
| motion_ai_frame、motion_adapter、motion_thread | 合并 stride、时钟、健康计数及调度路径，隔离事件副作用 | AI 线程持有 dump 与映射，检测只借用 Y 视图。先 munmap 再归还帧，映射失败也还帧。检测与归还成功才处理事件，OSD 报错仍尝试快照 |
| media_osd | 合并部分初始化失败的释放路径，物理地址只在初始化时保存为局部量 | 主线程申请 VB 块、映射、写 ARGB 和刷新缓存，attach 成功后失败才 detach。运行期间 AI 线程改 alpha 并轮询单调时钟，避免历史定时器删除阻塞 |
| pipeline_worker | 两份线程创建及等待代码合并。每个业务模块私有运行标志和退出信号量 | 主线程创建信号量和动态线程，启动失败回滚。线程返回前通知，主线程确认后删信号量。正常返回的线程由 RT-Thread 回收 |

退出顺序为停止 AI → 停 VICAP 流、解绑、反初始化 VICAP → 停取流线程 → drain、强制归还残留 pending、关闭 FIFO → 停 VENC → detach OSD、解除映射并还块 → 销毁 VENC、关闭 fd → 退出 VB。先停生产端，保留取流窗口。VENC 运行中 detach 可能阻塞，必须等停止后、销毁前执行。

## 构建与行为对照

构建目录和证据根目录为 `/home/ubuntu/k230-refactor-20261215-0bd7f90`，下文记作 R。使用 K230 SDK V1.8（`e3c5e51df49234c83e54f9c85fcd43fe58fd01df`，SDK 工作树原有修改），264 个输入哈希一致。SCons 4.2.0 使用系统 Python 3.8.10，统计脚本使用 Python 3.12.7。交叉 GCC 12.0.1 使用 `-mcmodel=medany -march=rv64imafdcv -mabi=lp64d -Wall -O0 -g -gdwarf-2 -n --static`。在隔离副本的 `big_core/` 中执行下列命令，保留仓库内已跟踪的旧 ELF 和 SCons 数据库。

```bash
export RTT_EXEC_PATH=/home/ubuntu/k230_sdk/toolchain/riscv64-linux-musleabi_for_x86_64-pc-linux-gnu/bin
taskset -c 0 scons -j4 --verbose
# 诊断版在另一份干净副本中构建
taskset -c 0 scons -j4 --verbose AI_MOTION_ACQUIRE_FPS=10 MOTION_STATE_DIAG_ENABLE=1
```

| 阶段 | 已完成的验证与结果 |
|---|---|
| 基线与各阶段 | 完整重编译通过。固定范围复算后，baseline、stage2、stage3d、stage4i、stage5j、stage6e、stage7a、stage8a 依次为 2010、1978、1829、1775、1693、1602、1602、1601 行。早期统计遗漏的弱实现与接口头已补算，详见各阶段 recount.csv |
| 默认与诊断构建 | `stage8a/big_core/big_app.elf` 为 3,399,048 B，`stage8b/big_core/big_app.elf` 为 3,399,496 B。仅有基线已有的链接警告 `LOAD segment with RWX permissions`。各阶段 size 文件含 SHA-256 |
| 现有测试 | 6 个 shell 脚本含防抖测试、默认及强实现两套算法 C 测试通过。4 个源码规则脚本同步了函数位置与命名 |
| 新增主机测试 | 在仓库根目录执行 `big_core/mpp_pipeline/tests/host/run.sh`，也可用 `SANITIZE=1`。基线及完成版的默认、10 fps 诊断、Y-only、ASan+UBSan 均通过。每次包含导出测试及 49 个管线情景，2002 条 mock 调用记录顺序逐项一致 |
| 静态检查 | `git diff --check` 通过。交叉 GCC `-fanalyzer -c` 检查基线 13 个、完成版 14 个业务 C 文件，无诊断。直接分析生成图像数据耗时过长，已结束该次尝试。仅 OSD 静态分析以同尺寸只读外部数组声明替代像素初始化，正常构建、栈统计与主机测试均使用原图 |
| 栈帧 | 实际参数加 `-fstack-usage`，取流线程入口 464 → 464 B，AI 入口 320 → 208 B，VB 544 → 544 B，VICAP 配置 352 → 288 B，OSD 初始化 32 → 80 B，延迟归还函数 320 → 368 B。拆出的 deliver_stream 和 handle_motion_event 分别为 64 和 128 B。单函数数据不代表调用链峰值或硬件水位，见 review 目录 |

| 行为 | 修改前 | 修改后验证 |
|---|---|---|
| 摄像头、编码和池配置 | GC2093，CSI2 优先，VI 0 为 1920×1080，VI 2 为 640×480，通道输出请求 15 fps。H.265 Main，CBR 4000 kbps，输入 30、目标 15、GOP 15。VB 块数 6/4/6 | 主机校验调用顺序、参数、缓冲尺寸及回退一致。实际图像和码流待上板 |
| 取流与拥塞 | 最多 8 pack，取流等待 200 ms，超时也 flush。FIFO 与 pending 各 3 项。写前 drain，最多 4 轮，无进展或清空停止，本地槽满额外 drain，仍满丢当前流 | 正常、超时、FIFO 满、pending 满、查询和两步写失败、写入期间收到旧回调、停机末帧均通过 |
| 跨核回收 | v1 消息 240 B，项 512 B。READ_DONE 借助本地凭据归还，退出时回收残留 | 协议头字节一致，主机断言大小及偏移。32 轮导出启停、9600 个不同地址的流，验证乱序、延迟、失配及重复回调。完整项拷贝待单独处理 |
| 运动与 OSD | AI 默认 5 fps，dump 超时 50 ms，完成后重新计时，等待片 10 ms。3 帧确认、5 帧解除、持续事件间隔 4 秒，显示 1 秒，提前容差 20 ms | 校验慢调用、stride 回退、释放、显隐和续期，单调时钟轮询保留。缓存刷新调用已断言，实物显示待验 |
| 快照 | 队列 4 条，优先自然 header，等 GOP+2 次后下一帧兜底，成功后出队，reserved 位 0 通知 | 满队列、绕回、失败重试、事件顺序、无 header 兜底和本地日志模式通过 |
| 启动、异常和退出 | AI 和取流线程优先级分别为 22 和 20，栈各 16 KiB，时间片 10。每 100 ms 等一次，最多 3000 ms | 覆盖初始化中断、创建失败、最后一次收到通知、超时和清理错误。进程按 SIGINT/SIGTERM 退出。重复进程启动与导出层循环已模拟，未做板端长稳 |

## 反向审查及上板清单

未发现新增的重复归还、回调上下文变化、临界区范围变化或协议变化。主机日志去除地址及行号后，仅增加 AI 映射失败后的归还错误、FIFO close 和 VENC close fd 失败诊断。另检查了 OSD attach 后失败及 VICAP init 失败时回滚调用的返回值。保留阶段判断和 SDK 特定错误分支，让回收顺序可以直接审查。

以下为基线已有问题，按行为保持要求另列，未调整故障策略。

- **DATAFIFO 写入边界已修复。** writer 提供完整 512 B 清零缓冲区。主机 mock 对整个项执行复制并断言协议消息尾部为零。设备端库与跨核读端仍需上板验证。

## DATAFIFO 写入与 pending 回收修复

按已批准计划，在当前工作区基线 `b4110a3` 上将导出职责拆为 `stream_export.c`、`stream_export_backend.c`、`datafifo_writer.c` 和 `venc_pending_streams.c`。两份 SCons 清单均显式包含三个新模块。`stream_export.c` 继续处理快照队列及关键帧选择，backend 负责交付协调和统计，writer 负责 FIFO 生命周期、空间查询、项写入和 drain，pending 模块负责凭据、序号匹配和 VENC 码流归还。

共享 v1 消息仍为 240 字节，字段偏移及 512 字节 FIFO 项数不变。writer 在每次写入前清零 512 字节本地项，再复制消息。主机 mock 现在复制完整 512 字节并断言消息尾部为零。`stream_export_submit_venc_stream` 以 `stream_release_owner` 明确归还责任。

pending 使用 RESERVED、PUBLISHING、PUBLISHED 和 DONE_DURING_PUBLISH 状态。同步 READ_DONE 会立即归还一次，并将槽位置为完成待结状态，直到提交调用返回才清槽。写入和 WRITE_DONE 失败撤销凭据，由取流线程归还。WRITE_DONE 失败沿用原策略，依赖 SDK 失败时没有发布该项这一假设。

验证结果：主机回归通过，涵盖 FIFO 拥塞、pending 满、写入错误、WRITE_DONE 错误、普通写调用内同步回调、WRITE_DONE 调用内同步回调、延迟与乱序回调、重复及未知回调、drain、退出回收和快照队列绕回。ASan/UBSan 主机回归通过，五个现有源码规则脚本通过。默认及 `AI_MOTION_ACQUIRE_FPS=10 MOTION_STATE_DIAG_ENABLE=1` SCons 构建成功，链接仍报告既有 RWX segment 警告。未烧录设备，跨核行为与硬件稳定性仍待上板确认。
- 线程超时会保留信号量并继续清理，迟退线程可能访问已释放资源。残留 pending 强制归还也依赖消费者及时结束。建议单独设计超时隔离和跨核停止确认。
- VENC release 报错仍清槽，OSD 设置失败可能使本地 alpha 与硬件不一致。清理错误仍可能显示 PASSED，退出码只反映启动结果。应结合 SDK 日志复查。提交 `135215d` 使用的主路对齐参数为 `0xFFF`，后续工作区变化见下文。

获得上板授权后按以下步骤验证。

1. 核对 ELF 哈希并保留原程序。检查 VB、VENC、OSD、VICAP、绑定和 FIFO 地址日志，确认小核能持续读流，核对编码格式、分辨率、实际帧率、GOP 与码率。
2. 检查静止、运动、持续运动和反复触发下的 AI 健康统计、OSD 续期及隐藏、快照文件及对应 PTS。对比默认和诊断档延迟。
3. 延迟、暂停和恢复小核消费，记录 pending、drop_current、seq_gap、read_done_age_ms、release_done，确认无新码流时也回收，恢复后无持续积压。
4. 连续运行至少 600 秒并做更长压力测试，观察 VB 余量、内存、线程栈水位和错误计数。分别在稳定、拥塞、OSD 可见时用 Ctrl+C 或 SIGTERM 退出，多轮重启并检查 detach、归还次数及线程退出，无自动退出预期。

## 目录整理

在提交 `135215d` 之后，19 个文件按职责迁入 `app/`、`media/`、`motion/`、`stream/` 和 `include/`，入口为 [app/mpp_pipeline.c](big_core/mpp_pipeline/app/mpp_pipeline.c)。两份 SCons 清单保留相同的 15 个源文件及顺序，源码规则与主机测试同步迁移。目录索引及调用链见 [程序流程.md](程序流程.md)。

本次迁移以工作区为准，包含迁移前已改成 `0x1000` 的三个主路对齐参数。迁移的 19 个文件逐一校验一致。默认及 10 fps 诊断版构建通过，默认版去除调试信息后与迁移前的 ELF 逐字节一致。6 个脚本、两套算法测试和 49 个主机管线情景通过。原有 RWX 链接警告仍存在，实物未验证。

目录整理的证据在 `R/layout-135215d/`。其中 `before.tar` 和 `before.sha256` 保存整理前的工作区，`paths.tsv` 列出旧路径和新路径，`after.sha256` 校验整理后文件。若只撤销目录整理，先在临时目录解包并核对清单。对照路径表迁回未改动的文件，按差异恢复构建脚本、测试与文档，单独保留后续编辑。下方原始重构的清单和统计对应整理前的目录，不能直接用于新目录。

## 恢复

快照为 `R/original.tar`，SHA-256 为 `e457b2a66aee63b5ef44f03f0c3d2032c7baebbc1652bbba775782768018f941`。从项目根目录执行以下只读检查，快照只解压到临时目录。

```bash
R=/home/ubuntu/k230-refactor-20261215-0bd7f90
tmp=$(mktemp -d)
(cd "$R" && sha256sum -c original.sha256)
tar -xf "$R/original.tar" -C "$tmp"
(cd "$tmp" && sha256sum -c "$R/SHA256SUMS")
sha256sum -c "$R/refactored.sha256"
```

检查 `R/changed.files` 中的 19 个原文件，确认没有后续改动后，逐个用 `cp -p "$tmp/$file" "$file"` 恢复，其中 file 为清单中的相对路径。若重构后哈希不符，先另存当前文件并按差异手工合并。对 `R/new.files` 中本次新增的 8 个文件，逐个确认后移到仓库外备份。保留原有 `介绍.md` 和其他工作。不要整目录覆盖。基线日志在 `R/baseline/`，最终验证在 `R/stage8a/` 和 `R/stage8b/`。

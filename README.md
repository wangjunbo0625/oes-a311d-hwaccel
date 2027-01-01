# oes-a311d-hwaccel

> ## ⚠️ GPU 栈与 4K H.265 播放说明（v6.4.0）
>
> 本机 GPU 在 v6.4.0 走 **panfrost + `/dev/dri`（renderD128）**，GLES/EGL/GPU 计算、旋转、缩放、
> HDR LUT 均可用；`gpu.enable` 按 `/dev/dri` 能力自动决定（有 DRM 为 `true`）。
> 飞牛影视 0.8.45 内置服务器转码硬编码 `scale_vulkan`，在 panvk v7 下报
> `avfilter_graph_config for vfilter error`（原厂 ICD 也指向软 Vulkan，属原厂闭源链路缺陷）；
> 服务器硬解链 `oes-transcode` 不受影响。历史排查见
> [4K 播放报错与 GPU 开关](docs/4K播放报错-按DRI决定GPU开关.md)。

> ## ⚠️ 安装必须用网页，不要用手机 App
>
> **用电脑浏览器打开 `http://<NAS-IP>:5666` → 应用中心 → 手动安装 → 选 fpk。**
> 不要用飞牛手机 App 安装本包。另外，**安装或在线更新前 eMMC 根分区剩余空间必须大于 1400 MB**
> （`df -h /` 看 Avail，建议 ≥ 2 GB；不够先清日志/apt 缓存，详见下方「安装」节）。原因：本 fpk 约 668 MB，应用中心在 `update/info`
> 阶段要把里面的 `app.tgz`（解包后 1.1 GB / 709 个文件）整份解到临时目录，
> 在这台 ARM 机器上要 **1~2 分钟**。手机 App 有约 50 秒请求超时，会先断开
> （nginx 记 `499`，UI 报「未知错误」），请求在解包阶段就被掐断、根本到不了
> 安装回调——反复点只会反复从头解包。网页端没有这个超时，能完整走完。
> 用网页装过一次后，后续再装会命中缓存，手机 App 才可用。详见
> [安装须知：为什么必须用网页](docs/安装须知-必须用网页.md)。

在飞牛 fnOS 上把 A311D 的硬件编解码和 NPU 用起来。VPU 编解码、NPU 推理、GPU 计算都是 aarch64 原生实现，不走厂商的闭源用户态。

仓库里是源码和做法，[Releases](https://github.com/wangjunbo0625/oes-a311d-hwaccel/releases/latest) 里有打好的 fpk，**用电脑网页版应用中心选「手动安装」**装（不要用手机 App，见下方红字）。面向 fnOS 1.2.x（Debian 12 底座，内核 6.18.18 的 c1151 / c1191 / c1278）。OES Plus 用的 S922X 没有 NPU，框架会自动跳过那部分。

当前版本 v6.4.4（2026-12-31）。应用内的「检查更新」读的就是上面那个 release 列表。

## 能力

| 单元 | 能做什么 | 怎么做的 |
|---|---|---|
| VPU 解码 | 11 种格式共用一个入口：HEVC、H.264、VP9、VC-1、AVS2、AVS1、MJPEG、MPEG-1/2/4、H.264 MVC | `bin/oes-vdec.py`，纯 Python ctypes，一套状态机覆盖全格式 |
| VPU 编码 | H.264 1080p 约 36fps，支持多路并发；HEVC 1080p 8bit 源帧零拷贝 **77.8fps（600 帧长跑 79.4fps，超官方 60fps，Wave420L）** | 自研 `oes_venc_m2m` v5.1.0 源帧零拷贝（OUTPUT 队列 dmabuf 物理地址直传 Wave420L）+ 用户态守护进程 |
| 相册视频转码 | 1080p / 720p 两档全硬件：硬解 → GPU 缩放 → 硬编，不落 CPU、零拷贝 | `lib/oes_hdr_fix.so` 桥接：滤镜只留 setparams，取帧口直接拿解码 dma-buf；同尺寸 mmap 直通，不同尺寸交 panvk compute 双线性缩放后交编码器 |
| NPU | 相册人脸检测与识别，单次推理 5.7～5.9ms | galcore 6.4.6 适配 6.18 的电源与内存模型 |
| GPU | Mali-G52：Panfrost + `/dev/dri`，GLES3.1 Compute；GPU 旋转+缩放 37ms、HDR 33³ LUT 14.95ms/帧（误差 1 LSB）；OpenCL 3.0：1080p tonemap 4.9ms、4K 缩到 1080p 3.3ms | panfrost 开源栈 + `libMali.so`/rusticl 双路径，安装自动部署 |
| 前端 | 资源管理页显示 GPU/VPU、状态面板含 GPU/NPU/VPU（GPU 与飞牛系统 UI 同源读 panfrost devfreq 真实忙闲比，NPU 与系统 UI 同源读 galcore/load）、硬件全通检测、检查更新 | 运行时注入，不改原厂文件；面板走 unix socket |
| 影视转码 8bit 硬解 | mediasrv 转码链的 8bit H.264 走 VPU 硬解（v6.3.7 起默认开启，B帧流自动降级为软解+硬编） | `lib/oes_hwdec_inject.so` 注入层，find_decoder 代理 + H264 NAL slice_type 检测（Exp-Golomb） |

几个实测数字，完整的在[编解码实测数据](docs/编解码实测数据.md)：

- 4K50 10bit HDR 硬解 78fps，CPU 占 42%，解码不是瓶颈。
- 1080p 硬编已全面超过原厂：HEVC 8bit 源帧零拷贝 77.8fps（600 帧长跑 79.4fps，官方 60fps），
  H.264 约 36fps（官方 30fps）。4K50 转 1080p30 可实时；编码端不再是 4K50 转码的瓶颈。
- 一条 ffmpeg 串起硬解加硬编会报 `-EINVAL`，得走 `oes-transcode` 的三段式。
- 相册视频 1080p / 720p 两档完整出片（7 片 ts、390 帧）：1080p 走解码 dma-buf 直通，720p 走 Mali GPU 双线性缩放 + 硬编，一轮约 8 秒，缩放失败 0 次；4K 8bit HEVC 源转 1080p / 720p 也已实测出片（25fps、缩放失败 0）。10bit 源不走本桥接，仍由原有 HDR 链处理。

## 边界

### 芯片这一代做不到的

AV1、H.266/VVC、AVS3、RealVideo 这四种，芯片里没有对应的解码微码，厂商也没发 RealVideo 的驱动，软件补不上。判断依据是拿 QWRT 的原厂固件解包、逐项对照微码表，过程在[QWRT 解包取证与微码矩阵](docs/QWRT-解包取证与微码矩阵.md)。新一点的芯片比如 S905X4、S928X 带 AV1 硬解，但那是另一代硅。

### 还没打通的

| 项 | 现状 |
|---|---|
| JPEG 编码 | 官方有独立硬件编码器；/dev/jpegenc 节点在位但接入暂缓（32MB 独立保留区方案曾引发反复硬重启，已回退到稳定 DTB），八项验收 7/8 |
| HEVC 10bit 编码 | 编码器只收 8bit 输入，QWRT 也一样 |
| 杜比视界显示 | 解码和 RPU 元数据透传都在（与 QWRT 同源），但 eFuse 没有 DV 授权、hdmi-tx 也是关的，板卡级限制。能做的是剥掉 RPU/EL 解基础层，见[杜比视界取证](docs/杜比视界-反编译取证.md) |
| Vulkan / 应用层 GLES | panfrost + `/dev/dri` 已启用：EGL/GLES3.1 计算、GPU 旋转/缩放、HDR LUT、相册零拷贝缩放（VkBuffer 导入 dma-buf + compute）均实测通过；OpenCL 3.0 亦可用；通用 `scale_vulkan` 滤镜链在 panvk v7 上仍不可用（影视内置转码受原厂闭源链路限制），相册链路已绕开它。见[GPU OpenCL 排障](docs/GPU-OpenCL-排障与libMali方案.md)、[相册视频零拷贝链路](docs/相册视频零拷贝链路.md) |
| RealVideo 解码 | 芯片缺专用微码，厂商不公开新源码。接口源码随包交付了，但没法实际解码 |

### 跑起来要注意

- HEVC 8bit 只在冷态稳定。连续快速建拆会话会撞上守护进程的让路租约，表现为下一轮 0 字节，等几十秒自己恢复。
- 系统自带的 ffmpeg 不认 AVS2。要么自己编 ffmpeg，要么用独立的 `avs2dec` 做离线转码。
- 前端注入依赖页面结构。fnOS 升级会改 chunk 名和模块导出顺序，锚点得重新定位。
- 相册 NPU 人脸检测：v6.4.1 起改为 uint8 RGB24 喂入（修复大量假脸）；v6.4.2 已重导 `det_scrfd_88.nb`（conf 三头 fl=15/max=1.0），贴顶消失、分数即真实置信度（与 ORT 误差 ~1e-3）。
- VPU JPEG 解码（`/dev/video26`）在 c1278 上会触发 `vdec_set_dmabuf_type` oops 导致进程卡死，v6.4.1 起 `OES_JPEG_VPU` 默认 0（关闭接管）；要实验再显式设 `OES_JPEG_VPU=1`。
- 影视转码的 8bit H.264 原生硬解（v6.3.7 起）**默认开启**：Amlogic v4l2m2m 解码器不支持 B 帧（驱动级上限），注入层会解析 H.264 NAL 的 slice_type，检测到 B 帧就把该会话自动切回软解、硬编照常，所以长片不再撞 40 秒 worker 超时。无 B 帧流走「硬解+硬编」，有 B 帧流走「软解+硬编」；需要强制关硬解时把 mediasrv drop-in 里的 `OES_HWDEC_INJECT=0` 设回去再重启 mediasrv。
- 相册视频转码（v6.4.4 起）**默认走全硬件零拷贝链路**：1080p 档解码 dma-buf 直通，720p 档交 Mali GPU 双线性缩放后再硬编；需退回旧软件路径时把 mediasrv drop-in 里的 `OES_G12B_SCALE` 改为非 `bridge` 值（如 `off`）再重启 mediasrv。GPU 首次计算会触发一次驱动页错误，程序内已用预热门控吸收；媒体服务日志里偶见单条 panfrost js fault 不影响出片。

### 硬件覆盖情况

| 硬件单元 | 状态 | 对 NAS 的意义 |
|---|---|---|
| 视频硬解 | 已覆盖 | 看片和转码的解码端，11 种格式，最核心 |
| 视频硬编 | 已覆盖 | 转码的输出端：H.264 1080p 约 36fps（超官方 30fps），HEVC 1080p 8bit 源帧零拷贝 77.8fps / 600 帧长跑 79.4fps（超官方 60fps） |
| NPU | 已覆盖 | 相册人脸识别，比 CPU 快 |
| GPU OpenCL | 已覆盖 | HDR 调色、画质处理 |
| 缩略图链路 | 已覆盖 | 走硬解加 OpenCL |
| GE2D 2D | 可用，但没作主通道 | 实测 1:1 比 CPU memcpy 还慢 2.3 倍 |
| 音频硬解 | 未接入 | 音频用 CPU 转码就够了 |
| 硬件加密 | 未接入 | NAS 场景用不上 |
| JPEG 编码 | 不做 | 官方有独立硬件编码器，但对 NAS 无实用价值，已结案 |
| Vulkan / 应用层 GLES | GLES/EGL 与 Vulkan 计算可用 | panfrost `/dev/dri` 在位，GPU 计算/旋转/缩放/HDR LUT 均实测；相册 GPU 缩放走 VkBuffer 导入 dma-buf + compute；影视内置 `scale_vulkan` 属原厂闭源缺陷 |
| AV1 / H.266 / AVS3 / RealVideo | 不可用 | 芯片缺微码 |
| HDMI 输出 | 不可用 | 板卡禁用 |

说白了，NAS 上用得上的硬件加速基本都覆盖了。没覆盖的那些，要么是芯片不支持，要么接了也没有实际收益。
对照 A311D 官方数据手册 Rev.08 §2.2，官方承诺的硬编指标（H.264 1080p30、H.265 1080p60）
均已达到或超过：H.264 实测 36fps，H.265 源帧零拷贝 77.8fps（600 帧长跑 79.4fps）；
`/dev/dri` 图形栈（panfrost）已就位，GPU 旋转/缩放/HDR 调色/通用算力均实测通过，相册视频的 GPU 缩放在 v6.4.4 补上。
目前未兑现只剩：JPEG 硬编（硬件在位、接入暂缓——32MB 独立保留区方案曾引发反复硬重启，已回退）；
以及原厂闭源的影视内置 `scale_vulkan` 转码链（服务器硬解链 `oes-transcode` 正常）。
后面主要是跟着飞牛升级做维护——前端注入和库替换容易被系统升级冲掉，而不是继续加功能。

### 两台机器的差别

OES / A311D 是主要开发验证平台，带 NPU，上面这些能力都在这台机器上实测过。

OESP / S922X 没有 NPU，框架会自动跳过。这台机器验证得少很多，只做了基础兼容性放行和少量实测，NPU 之外的能力没有逐项过。遇到差异，先在 A311D 上复核再反馈。

## 怎么做的

按单元说。

### NPU

6.18 里 NNA 电源域归 genpd 管。驱动拿到 `pm_runtime_get_sync` 之后必须显式解复位：`devm_reset_control_get_optional_shared(dev, NULL)` 加 `reset_control_deassert()`。64MB 池用 `dma_alloc_attrs(..., DMA_ATTR_FORCE_CONTIGUOUS)` 绕开 `MAX_ORDER` 的 4MB 限制，另外把被 `#ifndef NO_DMA_COHERENT` 剔掉的 `dma` allocator 补回来。

### 编码

`oes_venc_m2m` 提供标准 V4L2 m2m 节点（`/dev/video0`），ffmpeg 直接 `-c:v h264_v4l2m2m`。HEVC 走 Wave420L 的上电链。H.264 编码支持多实例并发（720p 3 路各约 31fps）；
HEVC 的 Wave420L 是单核、vpuapi 进程级单例，必须串行，并发没有增益。前面说过，硬解加硬编塞一条 ffmpeg 会争 m2m 和 CMA，所以 `oes-transcode` 按解码、中段、编码分三段。

### 解码

`bin/oes-vdec.py`（ctypes）配 `oes-vdec-all`，全格式共用一条链路：`S_FMT → S_PARM → REQBUFS → 喂流 → SOURCE_CHANGE → G_FMT → CAP REQBUFS → STREAMON → DQBUF`。10bit 出口预加载 `lib/oes_vdec_fix.so`；DV 片源剥掉 NAL 62（RPU）和 63（EL）解基础层。

### GPU 计算

OpenCL 不需要 EGL，也不需要 `/dev/dri`。把同芯片的 `libMali.so` 放进 `$BASE/mali`，建 `libOpenCL.so.1 → libMali.so` 软链和 `mali.icd`，用 `OCL_ICD_VENDORS` 指过去就能枚举到 Mali-G52。`install_callback` 会自动完成这套；`oes-ocl-run` 优先用 libMali，没有就回落到 rusticl。

### 前端

`trim_nginx` 盯着 `index.html` 的完整性，所以不动它。做法是整目录改名加 `-oesNN`、替换 chunk 文件名、只在语句边界追加可选分支，由开机服务在 nginx 启动前完成。面板用 `UnixThreadingHTTPServer` 监听 app.sock，`request_queue_size=128`。

### 打包

fpk 是 gzip tar，包含 `manifest`、`ICON*.PNG`、`cmd`、`config`、`app.tgz`。`kos/<tag>/` 按内核版本放模块，安装时覆盖同路径后做 ABI 预检。载荷部署到 `/usr/local/oes-hwaccel`，版本以安装回调写入的 `VERSION` 为准。

## 目录

仓库源码目录：

```
enc/       编码核心：V4L2 m2m 驱动、守护进程、Wave420L(HEVC) 编码、上电脚本
src/       用户态修复 .so 源码：avfix / vdec_fix / cachecopy / lut3d / hdr / tm / swdec_fallback
           hwdec_inject（B帧智能降级）、hwenc_redirect；vdec_real_if.c（RealVideo 接口源码，芯片缺微码）
vpu/       VPU 模块加载脚本与系统服务
npu/       NPU 人脸检测/识别（Python）+ JPEG 解码用户态
panel/     状态面板服务（unix socket + 检测 API）+ 前端注入脚本
probes/    验证探针（VPU/NPU/GPU/编码能力）
bin/       CLI：oes-hwaccel / oesnpu / oesgpu / oes-vpu-verify
           oes-vdec.py 全格式解码器、oes-vdec-all 统一入口
           oes-gpu-ocl.sh、oes-venc-multi.py、oes-hdr-meta.py、oes-transcode
cmd/       安装 / 卸载回调
patches/   galcore 驱动补丁
kos/       按内核版本分档的模块集清单
packaging/ manifest 模板与参数化打包脚本
docs/      BUILD / PITFALLS / VERSIONS + 取证与实测数据文档
```

安装包载荷另含 `gpu/`、`ocl/`、`mali/`、`lib/`、`ui/` 等运行时目录，由 `install_callback` 部署到 `/usr/local/oes-hwaccel`。

## 编译

编码模块（要在目标机器上、用对应内核的 headers）：

```bash
sudo apt install linux-headers-$(uname -r) build-essential
cd enc && make
# 报 aml_*_aobus / amports_switch_gate 未定义时：
make KBUILD_MODPOST_WARN=1
```

galcore 补丁：

```bash
# 先拿到 Vivante 6.4.6.2.5.3.2 原始源码
patch -p1 --dry-run < patches/galcore-6.4.6-amlogic.patch
patch -p1              < patches/galcore-6.4.6-amlogic.patch
make -f Kbuild KERNEL_DIR=/lib/modules/$(uname -r)/build \
     SOC_PLATFORM=amlogic ARCH_TYPE=arm64 MODULE_NAME=galcore \
     KCFLAGS="-isystem $(gcc -print-file-name=include)" -j4
```

媒体桥接层 `lib/oes_hdr_fix.so`（相册视频零拷贝链路，用户态 Vulkan 计算）：

```bash
cd src && gcc -shared -fPIC -O2 -Wall -I. -I./vkinc -o ../lib/oes_hdr_fix.so \
  oes_hdr_fix.c oes_lut3d.c oes_lut3d_gpu.c oes_tm.c -ldl -lm -l:libvulkan.so.1
```

Vulkan 头文件随仓库放在 `src/vkinc/`；运行时只需系统 `libvulkan.so.1` 与 panfrost ICD。做法与三个驱动坑见 [相册视频零拷贝链路](docs/相册视频零拷贝链路.md)。

## 验证

```bash
# 语法检查
bash -n vpu/*.sh enc/*.sh

# 探针，要 root；/dev/video* 是 root:video 640
sudo ./probes/oes-vpu-verify.sh      # 期望 VERDICT=VPU_READY
sudo oes-npu-verify                  # 期望 VERDICT=NPU_READY（数据盘挂载后）
sudo ./probes/oes-verify.sh          # 综合自检

# HEVC 硬编，必须显式 -f hevc，用 .h264 会选错 muxer
sudo ffmpeg -f lavfi -i 'testsrc=size=1920x1080:rate=30:duration=2' \
  -pix_fmt nv12 -c:v hevc_v4l2m2m -b:v 4M -frames:v 60 -f hevc -y /tmp/t.hevc
ffprobe /tmp/t.hevc
```

**安装一律走电脑网页版应用中心**（`http://<NAS-IP>:5666` → 应用中心 → 手动安装 → 选 fpk），**不要用手机 App**——大包解包超时会报「未知错误」，详见文首红字和[安装须知](docs/安装须知-必须用网页.md)。v6.4.0 起安装过程**不自动重启**、不改写 `/boot/fnEnv.txt` 与 `/boot/dtb`（重启须由用户自行决定）。覆盖安装也必须走这个入口。

**磁盘空间要求**：**安装或在线更新（含应用中心覆盖升级）前，eMMC 根分区（`/`）剩余空间必须大于 1400 MB（建议 ≥ 2 GB）。** 本包约 675 MB，应用中心确认弹窗阶段会把 `app.tgz`（解压后约 1.1 GB）展开到系统盘，装完前回调还要在根分区备份旧载荷；没有数据盘或数据盘不足 2.3 GB 时载荷直接留在 eMMC，更依赖这 1400 MB。空间不够会解包失败或被回调的空间守卫拒绝安装（日志 `[SPACE][致命]`）：

```bash
df -h /                               # 看 Avail 是否大于 1.4G
sudo journalctl --vacuum-size=100M    # 回收 systemd 日志
sudo apt-get clean                    # 清 apt 缓存
```

## 版本

120 个交付版本，2026-09-29 到 2026-12-31。按代折叠，默认展开最近一代。

<details open>
<summary><b>六代 · v6.0.0 – v6.4.4</b>（2026-11-28 ~ 12-31）<br/><sub>通用机型探测 / NPU 恢复 / HEVC 硬编 / OpenCL / 应用入口与面板 / Python 解码器随包 / GE2D 实测 / vendor 模块自愈 / 8bit 硬解注入层 / B帧智能降级 / G12B 长稳加固 / HEVC 零拷贝正门 / GPU·NPU 真实占用 / 相册 NPU 检测修复 / 时钟死锁修复 / 同内核自动适配 / 安全加固 / 相册零拷贝</sub></summary>

| 版本 | 日期 | 内容 |
|---|---|---|
| **v6.4.4** | 12-31 | 相册视频打通「VPU 硬解 → Mali-G52 GPU 缩放 → VPU 硬编」全硬件零拷贝：1080p 档解码 dma-buf 直通、720p 档 panvk compute 双线性缩放（VkBuffer 导入 dma-buf，绕开 FFmpeg hwcontext_vulkan 的 timeline 缺陷）；预热门控吸收 panvk 首次提交页错误、导入缓存常驻复用；同包安全加固：面板 9099 默认只监听回环 + 本机口令、unix socket 与状态文件收紧 0660/0640、编码节点恢复 0600 / GPU·NPU 节点 0660、去掉数据盘未签名 .ko 兜底 |
| **v6.4.3** | 12-29 | OES/OESP 同内核自动适配：SOC_SAFE 泛化（带/不带风扇各批次）+ DTB 宽松校验 + ABI 逐模块判定/现场重编 + `[VPU][诊断]` 根因输出 + `oes-vpu-heal` 开机自愈，修同内核机装出 `VPU_DOWN 0/7`；鸣谢 @597283911、@gulugulupao |
| **v6.4.2** | 12-28 | 重导 `det_scrfd_88.nb`：conf 三输出头统一 `fl=15 / max=1.0`，修复 stride-16/32 置信度截顶，人脸分数恢复真实值（lena NPU 0.6640 vs ORT 0.6632），移除 0.4999→0.70 临时抬升；`oes_clkfix` 1.1.0：notifier 只 schedule_work、workqueue 异步纠正 mux，彻底移除 hifi_pll 引用锁定，修复 `fix_notifier_cb` 时钟死锁/30s 硬复位 |
| **v6.4.1** | 12-28 | 相册 NPU 人脸检测修复：`_ScrfdModel.run()` 由 float32 改为 **uint8 RGB24** 喂入（旧版输出错乱、灌木/字幕出几十上百假脸）；`decode_scrfd()` 修复 `det_scrfd_88.nb` stride-16/32 conf 在 int16 下饱和 0.49998 导致中/小脸漏检（贴顶值恢复 0.70）；VPU JPEG 默认关闭（`OES_JPEG_VPU=0`）且 `patch()` 补开关判断，避免 `/dev/video26` `vdec_set_dmabuf_type` oops 卡死 |
| **v6.4.0** | 12-28 | GPU/NPU 占用口径统一：`oes_mpgpu_real.ko` 读 panfrost devfreq 真实忙闲比，飞牛系统 UI 与 OES 面板同源一致（转码不再误报 100%，实测 GPU 满载 0→100%、停载回落、转码时 10~17%）；面板新增 NPU 卡片（galcore/load，与系统 UI 同源）；同步现役 v28 B帧重排硬解 + patch10 10bit NV21M + HEVC 零拷贝 v5.1.0；修复旧包覆盖回旧版漏洞；安装回调禁自动重启、禁改 fnEnv/DTB；VP9 P0/P2 4K60 跑绿（300 帧 70.4/66.8fps）；回退 32MB JPEG DTB 消除反复硬重启 |
| **v6.3.9** | 12-27 | HEVC 源帧零拷贝正门：内核把 OUTPUT 队列 Y/UV dmabuf 物理地址直传 Wave420L，跳过每帧 3.11MB 搬运（1080p 56.1→77.8fps，600 帧长跑 79.4fps，零告警无泄漏）；修 v4l2_m2m 缓冲尾部链表节点被覆盖、DMABUF mmap 回退错页；OES_VENC_ZEROCOPY=0 可回退 |
| **v6.3.8** | 12-23 | G12B 零拷贝链路长稳加固：修复循环建/拆会话触发的两次内核 Oops（dmabuf vma close 空指针 + vb2 二次 vunmap），DMABUF mmap 引用计数加固；15 分钟 12 会话循环播放长稳全绿。注入层与 v6.3.7 合一（B帧智能降级默认开启），4K 编码边界实测修正：会话可开但吞吐约 12fps，无实用价值 |同步 12-16 代码修复（gpu.enable 按 /dev/dri 决定、OES_HWDEC_INJECT=1 回调写入、前端注入判据）。 |
| **v6.3.7** | 12-15 | 8bit 硬解注入层 v27：B帧检测（H.264 NAL slice_type + Exp-Golomb）→ 自动降级软解，默认开启不再撞 40s 超时；全通检测新增「飞牛应用适配」组（mediasrv gpu.enable / socket / LD_PRELOAD 链 / 影视·相册进程 / 相册 NPU） |
| **v6.3.6** | 12-15 | 影视转码 8bit H.264 原生硬解注入层随包（默认关闭，长片预热超时边界见「跑起来要注意」）；硬编重定向正式入包；关闭态回归验证通过 |
| **v6.3.5** | 12-14 | vendor 解码模块自愈：安装时校验并还原被改坏的 `decoder_common.ko` / `amvdec_ports.ko` |
| **v6.3.4** | 12-12 | GE2D 实机验证数据写进 README；RealVideo 接入源码随包 |
| **v6.3.3** | 12-10 | `oes-vdec.py` 正式纳入 fpk |
| **v6.3.2** | 12-10 | 4K50 实测数据进 README；Python 解码器 ABI 修复与端到端验证 |
| **v6.3.1** | 12-09 | GPU OpenCL 安装即生效，应用入口与面板四项完善 |
| **v6.3.0** | 12-09 | 去风扇版、硬件全通检测面板、GPU 判据修正 |
| **v6.2.19** | 12-04 | 安装期直接建 wave/monet.bin 软链 |
| **v6.2.18** | 12-04 | NPU 假负载修复 |
| **v6.2.17** | 12-04 | 升级链路加固：kernelfile 回滚与软链 |
| **v6.2.16** | 12-03 | c1278 HEVC 硬编恢复（vcopy 物理地址范围） |
| **v6.2.15** | 12-02 | NPU 真推理恢复：genpd 上电、解复位、64MB 池 |
| **v6.2.14** | 12-02 | c1278 收尾：模块集与加载分档 |
| **v6.2.13** | 12-02 | 适配 fnOS 1.2.1202 / 内核 c1278 |
| **v6.2.12** | 12-02 | 修「应用介绍」空白（desc 单行化 + manifest 模板） |
| **v6.2.11** | 12-02 | 修正应用介绍文案 |
| **v6.2.10** | 12-02 | 升级不再弹「Failed to fetch」，前端零中断 |
| **v6.2.9** | 12-02 | 升级收尾修复与载荷净化 |
| **v6.2.8** | 12-01 | 覆盖安装链路打通 |
| **v6.2.7** | 12-01 | 修升级卡 35% |
| **v6.2.6** | 12-01 | 不卸载直接覆盖安装 |
| **v6.2.5** | 11-30 | 修卸载后前端未回滚 |
| **v6.2.4** | 11-30 | 首页 GPU 磁贴恢复左右对半环 |
| **v6.2.3** | 11-28 | 修 Web 资源管理「网络异常」 |
| **v6.2.2** | 11-28 | 重启后硬编整链复验通过 |
| **v6.2.1** | 11-28 | 修备份区选到伪卷 |
| **v6.2.0** | 11-28 | 编码器节点补 clocks，真机报错清零 |
| **v6.1.0** | 11-28 | 从「机型名单」改为「能力探测」 |
| **v6.0.2** | 11-28 | 选盘比设备号 + 备份区判据 |
| **v6.0.1** | 11-28 | OES Plus 真机实测后修三处硬缺陷 |
| **v6.0.0** | 11-28 | 正式大版号：OES + OESP 同包 |

</details>

<details>
<summary><b>五代 · v5.9.x 及更早</b>（2026-09-29 ~ 11-28）<br/><sub>相册人脸 / GPU 与 NPU 面板 / 硬编与转码守护 / 双内核 / 原生界面注入</sub></summary>

早期版本涵盖 5.9.0 ~ 5.9.40 及 2.x / 3.x / 4.x 各代，逐版明细见 [docs/VERSIONS.md](docs/VERSIONS.md) 和各版本 release。

| 版本 | 日期 | 内容 |
|---|---|---|
| **v5.9.40** | 11-28 | OESP/S922X 兼容：通用 Amlogic 机型放行 |
| **v5.9.39** | 11-24 | 汇总加固、GPU 虚假占用修复、多系统版本适配 |
| **v5.9.38** | 11-19 | 前端注入自动探测结构 |
| **v5.9.37** | 11-18 | GPU 环换新版 panfrost 恢复 /dev/dri |
| **v5.9.36** | 11-18 | 投放 pyjpeg 与修好的 swapfile 服务 |
| **v5.9.35** | 11-18 | 修 NPU 守卫误判 |
| **v5.9.34** | 11-17 | 修安装校验失败与回调被重启打断 |
| **v5.9.33** | 11-17 | 原生界面 GPU/VPU 对半环与自动注入 |
| **v5.9.28** | 11-17 | 修 NPU 卡片开机消失 |
| **v5.9.27** | 11-17 | GPU 环左右对半显示 GPU/VPU |
| **v5.9.26** | 11-16 | 飞牛原生资源管理显示 VPU |
| **v5.9.24** | 11-16 | 双内核兼容收口 |
| **v5.9.23** | 11-13 | 双内核兼容补丁 |
| **v5.9.22** | 11-13 | c1151 与 c1191 两套模块按内核选择 |
| **v5.9.21** | 11-13 | 适配 fnOS 1.2.1010 / 内核 c1191 |

更早的 2.x ~ 5.8.x 见 [docs/VERSIONS.md](docs/VERSIONS.md)。

</details>

## 免责

这东西会改内核模块、设备树和系统服务，有把设备搞到起不来的风险。先在能恢复的设备上试，`/boot` 和 `/lib/modules` 自己备份好。数据丢了或设备坏了，作者不负责。

## 想接着改

仓库给的是源码和方法，可安装的 fpk 在 Releases。动手之前先看这几份：

| 文档 | 内容 |
|---|---|
| [docs/BUILD.md](docs/BUILD.md) | 从源码到 fpk 的完整链路：载荷结构、manifest 规则、编译、打包、验证 |
| [docs/PITFALLS.md](docs/PITFALLS.md) | 工程注意事项，含测试方法 |
| [docs/VERSIONS.md](docs/VERSIONS.md) | 版本对应关系、能力边界、未解决项 |
| [docs/QWRT-解包取证与微码矩阵.md](docs/QWRT-解包取证与微码矩阵.md) | 硬解码边界的一手取证 |
| [docs/杜比视界-反编译取证.md](docs/杜比视界-反编译取证.md) | DV 能力与显示限制取证 |
| [docs/GPU-OpenCL-排障与libMali方案.md](docs/GPU-OpenCL-排障与libMali方案.md) | GPU 栈排障与方案 |
| [docs/相册视频零拷贝链路.md](docs/相册视频零拷贝链路.md) | 相册硬解 → GPU 缩放 → 硬编链路的做法、编译与限制 |
| [docs/编解码实测数据.md](docs/编解码实测数据.md) | 全量实测数据 |

`packaging/` 里有一份能用的 `manifest` 和参数化打包脚本 `pack.sh`。

仓库里没有这些东西：厂商固件（`monet.bin` 等）、NPU 模型、闭源用户态库、Vivante gcHAL 6.4.6.2.5.3.2 原始源码、编译产物（`*.ko` / `app.tgz` / `*.fpk`）。只读源码不影响，但想打出能装的包得自己补齐。

最小上手路径：

```bash
# 在目标设备上原生编译，不是交叉编译
sudo apt install build-essential linux-headers-$(uname -r)
cd enc && make
DRY=1 BASE=/path/to/payload bash packaging/pack.sh      # 校验 manifest
BASE=/path/to/payload OUT=/path/to/output bash packaging/pack.sh   # 打包
# 应用中心 → 手动安装 → 选 fpk → 验证
sudo ./probes/oes-vpu-verify.sh
```

## 许可

- 自研代码：GPL-2.0（内核模块得跟内核许可兼容）
- `patches/` 下的补丁作用于 Vivante galcore（GPL-2.0），按上游许可走
- 第三方组件与商标归各自所有者。本项目与 Amlogic、Vivante、飞牛 fnOS 没有隶属关系

感谢 Linux kernel、Vivante gcHAL 6.4.6、V4L2 mem2mem 框架，以及所有把工程细节写出来的人。

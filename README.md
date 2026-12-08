# oes-a311d-hwaccel

**Amlogic A311D / S922X 在 fnOS（飞牛私有云）上的原生硬件编解码与 NPU 加速。**

针对 `OneThing Cloud OES` 一类 A311D 设备，在 **Linux 6.18** 内核上重新打通 VPU 硬件编解码、
NPU 推理与 GPU 状态面板。全部为 native aarch64 实现，不依赖厂商闭源用户态。

> 这不是一个"开箱即用"的发行包，而是一套**可复现的适配方法 + 参考实现**：
> 包含内核模块源码、galcore 驱动补丁、V4L2 编码前端、守护进程、前端注入脚本与验证探针。
> 目标平台是 fnOS 1.2.x（Debian 12 底座，内核 6.18.18.c1151 / c1191 / c1278）。

---

## 一、能力

| 单元 | 能力 | 实现要点 |
|---|---|---|
| **VPU 解码** | H.264 / HEVC / VP9 硬解，4K 直解（AVS2 / VC-1 驱动已登记、未纳入保证，见第九节） | 复用厂商 `amvdec_*` 模块，补齐 `codec_io` 与 VC-1 canvas LUT 修复 |
| **VPU 编码** | H.264 1080p ≈48fps；HEVC 1080p（8bit） | 自研 V4L2 m2m 前端 `oes_venc_m2m` + 用户态守护进程 `oes_vencd` |
| **NPU** | 相册人脸检测/识别，单次推理 5.7~5.9ms | galcore 6.4.6 在新 DT 上跑通（genpd 上电 + 解复位 + 64MB 连续池） |
| **GPU** | Mali-G52 频率/占用读数 | 读厂商 `mpgpu/*` sysfs，不依赖 DRM |
| **界面** | 资源管理页新增 VPU 页签、GPU/VPU 对半环、桌面磁贴 | 前端注入（不修改原厂文件，整目录换名绕缓存） |

## 二、为什么需要这套东西

fnOS 自带的内核与驱动只保证"系统能跑"，硬件加速链路在新内核上有多处断裂。
本项目逐条定位并修复，其中几条根因具有普遍参考价值：

### 1. galcore(NPU) 在 6.18 新 DT 上加载即挂死

新内核的 NNA 电源域交给 **genpd** 管理，DTB 只给 NPU 一个 memory resource。原厂商驱动走的是
"手动写 HHI 寄存器上电"的老路径，于是出现三重问题：

- `pm_runtime_get_sync` **只供电、不解复位** —— DT 有 `resets` 但 `reset-names` 为空，必须
  `devm_reset_control_get_optional_shared(dev, NULL)` + `reset_control_deassert()`；
  少了这一步，一访问 NPU 寄存器就**整机重启**；
- 6.18 的 `dma-direct` 只走 `alloc_pages`，单次连续分配被 `MAX_ORDER` 卡在 **4MB**；
- 最隐蔽的一条：`allocatorArray[]` 里的 `dma` 分配器被 `#ifndef NO_DMA_COHERENT`
  静默剔除，数组实际只有 4 项，**多页连续分配没有任何 allocator 能接**。

修复见 `patches/galcore-6.4.6-amlogic.patch`（397 行），核心是：时钟名双兼容、
`Getpower_99/Downpower_99` 走 genpd、加 reset control、`DMA_ATTR_FORCE_CONTIGUOUS`、补回 dma allocator。

### 2. NPU 面板恒显 20% 的假读数

`debugfs/galcore/load` 的公式是 `(total - idle) * 100 / total`，读硬件 profiler 的 cycle 计数器。
在 `powerManagement=0` + genpd 路径下这个计数器不工作，读到的是无效值，面板就显示了一个
随机跳动的假百分比。用 `clients`（无用户态客户端）、`idle`（Off=0/Idle=0）、
`/proc/interrupts`（中断冻结）、`meminfo`（显存未分配）四条证据即可判定"没人在用"。

补丁里加了守卫：无客户端时直接输出 0%，且不触碰 profiler。

### 3. 编码器写入视频保留内存被范围检查拒绝

codec-mm 是一个 **896MB 动态 CMA 池**，VPU 分配的缓冲物理地址是浮动的（实测 `0x7f114000`）。
而用户态拷贝通道 `oes_vcopy2` 把可写范围写死在 `0xa3000000` 起 100MB，合法地址被判越界 ⇒
`vdi_write_memory` 返回 `-EINVAL` ⇒ 每帧 `-EIO`。

修法是把 `phys_base/region_size` 放宽到 `0x40000000/0xc0000000`（覆盖 1GB~4GB）。

### 4. 编码器上电时序（曾导致 7 次整机挂死）

编码器电源域未上电 + 父时钟未使能 + 隔离未解除时，`/dev/HevcEnc` **仍能 open 并写寄存器**，
后果是 AXI 总线挂死：整机楔死、无日志、`rmmod` 也挂，只能断电。

三层修复：上电模块装进系统盘不依赖数据盘挂载时序；服务依赖顺序改正为
`Before=oes-venc-enc`；守护进程增加硬闸门 —— 状态文件缺失就返回 `-ENODEV`，**绝不碰设备**，
最坏情况只是 HEVC 降级，不会把机器搞死。

### 5. 前端注入：不碰原厂文件的改法

fnOS 的 `trim_nginx` 对 `index.html` 有完整性监视，一改就自行退出（全站断 8~17 秒）。
所以注入走的是"整目录换名 `-oesNN` + 换 chunk 文件名"的方式，只在语句边界追加可选分支，
不改原函数体。详见 `panel/oes-www-patch.py`。

## 三、目录结构

```
enc/       编码核心：V4L2 m2m 前端、守护进程、Wave420L(HEVC) 编码、上电脚本
src/       各类修正 .so 源码：avfix / vdec_fix / cachecopy / lut3d / hdr / tm / swdec_fallback
vpu/       VPU 模块加载脚本与系统服务
npu/       NPU 人脸检测/识别（Python）
panel/     状态面板服务 + 前端注入脚本 + 注入的 JS 片段
probes/    验证探针（VPU/NPU/GPU/编码能力）
bin/       CLI 工具（oes-hwaccel / oesnpu / oesgpu / oes-vpu-verify …）
cmd/       安装 / 卸载回调
patches/   galcore 驱动补丁
kos/       按内核版本分档的模块集清单（示例）
```

## 四、编译

### 编码模块（需要目标机内核 headers）

```bash
sudo apt install linux-headers-$(uname -r) build-essential
cd enc && make
```

若出现 `aml_*_aobus` / `amports_switch_gate` 未定义，加：

```bash
make KBUILD_MODPOST_WARN=1
```

### galcore 补丁

```bash
# 取得 Vivante 6.4.6.2.5.3.2 原始源码后
patch -p1 --dry-run < patches/galcore-6.4.6-amlogic.patch   # 先验
patch -p1              < patches/galcore-6.4.6-amlogic.patch
make -f Kbuild KERNEL_DIR=/lib/modules/$(uname -r)/build \
     SOC_PLATFORM=amlogic ARCH_TYPE=arm64 MODULE_NAME=galcore \
     KCFLAGS="-isystem $(gcc -print-file-name=include)" -j4
```

## 五、使用与验证

```bash
# 语法检查
bash -n vpu/*.sh enc/*.sh

# 探针（需 root；/dev/video* 为 root:video 640，普通用户会 Permission denied -13）
sudo ./probes/oes-vpu-verify.sh      # 期望 VERDICT=VPU_READY
sudo oes-npu-verify                  # 期望 VERDICT=NPU_READY（数据盘挂载后）
sudo ./probes/oes-verify.sh          # 综合自检

# HEVC 硬编（必须显式 -f hevc；.h264 会选错 muxer）
sudo ffmpeg -f lavfi -i 'testsrc=size=1920x1080:rate=30:duration=2' \
  -pix_fmt nv12 -c:v hevc_v4l2m2m -b:v 4M -frames:v 60 -f hevc -y /tmp/t.hevc
ffprobe /tmp/t.hevc
```

## 六、已知限制

- **HEVC 8bit 仅冷态稳定**：连续快速建拆会话会撞上守护进程的"让路租约"，表现为下一轮 0 字节 +
  `capture driver encode error`，等几十秒自动恢复。这是设计行为，不是故障；生产转码一律用 H.264。
- **10bit 编码不支持**：驱动 OUTPUT 格式只到 8bit，10bit 源需走软编（libx265）。
- **4K50 Main10 实时转码不可行**：硬解本身可用（60 帧全出、PSNR 60.27 dB），但端到端转码
  实测 60 帧耗时 5.33s（约 11fps），低于源帧率；只能直通或离线转 1080p 8bit。注意「能硬解」≠「能实时转码」。
- **前端注入依赖具体页面结构**：fnOS 升级后 chunk 文件名与模块导出顺序会变，需重新定位锚点。
- 本项目**不包含**任何厂商固件、微码、NPU 模型或闭源用户态库。

## 七、免责声明

本项目会修改系统内核模块、设备树与系统服务，**存在导致设备无法启动的风险**。所有改动请先在
可恢复的设备上验证，并自行备份 `/boot` 与 `/lib/modules`。作者不对任何数据丢失或设备损坏负责。

## 八、接手开发

本仓库是**源码与方法**，不是可安装的发行包。要动手，先读这三份：

| 文档 | 内容 |
|---|---|
| [`docs/BUILD.md`](docs/BUILD.md) | 从源码到 fpk 的完整链路：载荷结构、manifest 规则、编译、打包、验证 |
| [`docs/PITFALLS.md`](docs/PITFALLS.md) | 踩坑清单。**动手前先读**，尤其是「测试方法」那一节 |
| [`docs/VERSIONS.md`](docs/VERSIONS.md) | 版本史、能力边界、已知未解决问题 |

`packaging/` 下有一份真实可用的 `manifest` 和参数化打包脚本 `pack.sh`。

### 本仓库**不包含**的东西

- 厂商固件（`monet.bin` 等）、NPU 模型、闭源用户态库
- Vivante gcHAL 6.4.6.2.5.3.2 原始源码（补丁需作用于该版本源码）
- 编译产物：`*.ko`、`app.tgz`、`*.fpk`
- 少数按内核对齐的桥梁模块源码

缺这些不影响阅读，但要**打出可安装的包，必须自行补齐**。

### 最小上手路径

```bash
# 1. 在目标设备上编译（原生编译，不是交叉编译）
sudo apt install build-essential linux-headers-$(uname -r)
cd enc && make

# 2. 校验 manifest（只读，不改文件）
DRY=1 BASE=/path/to/payload bash packaging/pack.sh

# 3. 打包
BASE=/path/to/payload OUT=/path/to/output bash packaging/pack.sh

# 4. 应用中心 → 手动安装 → 选 fpk
# 5. 验证
sudo ./probes/oes-vpu-verify.sh
```

## 九、硬件编解码实测清单（2026-12-08）

> 本节把「芯片标称 → 驱动暴露 → 当前实现」三层拆开，用实测数据说明能力边界。
> 与上文「已知限制」的关系：**能硬解 ≠ 能实时转码**——解码侧主流格式已用满硬件，瓶颈在编码侧与端到端链路。

![硬编硬解实测清单](硬编硬解实测清单.png)

### 9.1 三层对照

| 层级 | 解码 | 编码 |
|---|---|---|
| **芯片标称**（A311D ≈ S922X，AVE-10 VPU） | H.265 Main10 / VP9 Profile2 / AVS2 **4Kx2K@60fps**；H.264 **4K@30fps**；MPEG-1/2/4、VC-1、AVS、MJPEG、**RealVideo** 1080p60 | H.264 / H.265 **1080p60**，8bit |
| **驱动暴露** | `/dev/video26` 登记 14 种，含 AV1 / AVS3 / H266 占位 | `/dev/video0` 只登记 H264 / HEVC / MVC |
| **当前实现**（v6.2.16） | 自检 **7/7**：H.264、HEVC、VP9、MPEG-1-2、MPEG-4、AVS、MJPEG | H.264 稳定生产；HEVC 冷态可用但不承诺 |

### 9.2 解码实测矩阵

| 源格式 | 硬解 | 实测证据 |
|---|---|---|
| H.264 8bit | ✅ 1080p / 4K30 | 4K 60 帧全部输出，解码实时 27fps |
| H.264 High10（Hi10P） | ✅ | 与软解逐像素一致（PSNR inf） |
| HEVC 8bit | ✅ 1080p / 4K | — |
| **HEVC Main10（10bit）** | ✅ **1080p / 4K / 4K60** | 1080p PSNR 61.06 dB、4K PSNR 60.27 dB；4K60 端到端 60 帧 / 5.33s（约 11fps，**非实时**） |
| VP9（含 Profile2 10bit） | ✅ | PSNR inf |
| MPEG-1/2/4、VC-1、MJPEG、AVS/AVS2 | 驱动已登记 | 实现侧未逐项验证 |
| AV1 | ❌ | `can't configure decoder: Invalid argument` |
| H.266 / VVC、AVS3 | ❌ | 驱动表占位，无可用实现 |
| RealVideo（RM/RMVB） | ❌ | 芯片支持，但 Linux v4l2 驱动无 RV 格式 |
| ProRes / DNxHD / FFV1 等 | ❌ | 无硬件支持 |
| 4:2:2 / 4:4:4 色度、12bit | ❌ | 解码器只输出 8bit 4:2:0 |

> **10bit 输出的真相**：硬解是**降成 8bit 输出**的（驱动 CAPTURE 只有 NV12/NV21，无 P010），
> 必须加载 `oes_vdec_fix.so`，否则 ffmpeg 请求 P010 会输出 0 帧、被误判为「不支持 10bit」。
> 画质实测 PSNR 60 dB 以上，肉眼无差。

### 9.3 编码实测矩阵

| 能硬编 | 不能硬编 |
|---|---|
| H.264 8bit，≤ **1920×1088**，30/60fps | 任何 10bit 编码 → `-22 Invalid argument` |
| HEVC 8bit，≤ **1920×1080**，30/60fps（冷态） | 2048×1080 / 2560×1440 / 4K → 262 字节空壳 |
| 分辨率必须**偶数** | 奇数分辨率（1921×1081）→ 失败 |
| 输入仅 8bit 4:2:0 | VP8 / VP9 / AV1 / MPEG-4 → 无硬件编码器 |

**结论**：影视转 4K 片源时输出永远最高 1080p（HDR 映射上限也是 1080p）。
想要 4K 或 10bit 输出只能软编，在这颗芯片上慢到不现实。

### 9.4 硬件与实现的差距

1. **RealVideo（RM/RMVB）—— 硬件有，驱动没接上**：芯片 AVE-10 明确支持 RealVideo 8/9/10 到 1080p60，但 Linux v4l2 驱动格式表没有 RV，只能软解。这是唯一一个芯片支持、软件栈完全没接上的格式。
2. **VC-1 / AVS2 —— 驱动登记了，但没纳入保证**：芯片支持 AVS2 到 4K60、VC-1 到 1080p60，但实现侧 7/7 自检不含它们。
3. **HEVC 编码会话稳定性**：对应上文「已知限制」第 1 条——冷态可用，反复建拆后需等待恢复。官方明确「HEVC 编码不作为交付能力，生产转码一律 H.264」。
4. **HDR 没有直通**：芯片输出管道支持 HDR10 / HDR10+ / HLG，当前只用 `oes_hdr_fix.so` 做 HDR→SDR 映射且 `OES_HDR_MAX_H=1080`。

**这些不是差距**：AV1 / H.266 / AVS3 驱动表只是占位、芯片无硬核（AV1 要到 S905X4 才有）；4K / 10bit 编码是芯片硬上限。软解是合理降级，不是实现漏了。

### 9.5 下一步开发方向

按「收益 / 可行性」排序：

| 优先级 | 方向 | 现状 → 验收 |
|---|---|---|
| **P1** | RealVideo 硬解接入 | 芯片支持、驱动缺 RV → 确认 `amvdec` 固件含 RV 微码后接进 v4l2；1080p RMVB 能硬解 |
| **P2** | HEVC 编码会话稳定性 | 反复建拆后失效 → 定位 `canvas_config_ex` 引用计数泄漏；连续 100 次无 WARN |
| **P3** | AVS2 / VC-1 纳入验证 | 驱动登记未验收 → 补样本与 PSNR 比对；AVS2 4K60、VC-1 1080p60 通过并写进 7/7 自检 |
| **P4** | HDR 直通 | 只有 HDR→SDR 且锁 1080p → 打通 P010 输出或 HDMI 层 passthrough；HDR10 原样输出 |

**明确不投入硬件适配**：AV1 / H.266 硬解（无硬核，应做 SVT-AV1 软解优化）、4K / 10bit 编码（芯片硬上限，只能软编或源码直通）。

### 9.6 复现命令

```bash
# 编码能力矩阵探针
/usr/local/oes-hwaccel/bin/oes-enc-probe

# VPU 安全诊断（不 STREAMON，不破坏驱动状态，可反复运行）
/usr/local/oes-hwaccel/lib/vpu-probe-safe

# 三单元就绪状态
/usr/local/bin/oes-hwaccel status

# 10bit 硬解必须带兼容层，否则请求 P010 输出 0 帧（易误判为不支持）
LD_PRELOAD=/usr/local/oes-hwaccel/lib/oes_vdec_fix.so:/usr/local/oes-hwaccel/lib/oes_avfix.so \
  ffmpeg -num_capture_buffers 8 -c:v hevc_v4l2m2m -i input.mkv -f null -
```

---

## 十、许可证

- 本项目自研代码：**GPL-2.0**（内核模块必须与内核许可兼容）
- `patches/` 下的补丁作用于 Vivante galcore（GPL-2.0），遵循上游许可
- 第三方组件与商标归各自所有者；本项目和 Amlogic、Vivante、飞牛 fnOS 均无隶属关系

---

**致谢**：Linux kernel、Vivante gcHAL 6.4.6、V4L2 mem2mem 框架，以及所有把踩坑记录写下来的人。


---

## 十一、fpk 交付与「GitHub 驱动」的更新提示

### 11.1 当前交付包（v6.3.0，去风扇版）

| 包 | 版本 | 说明 |
|---|---|---|
| `OES∕P-hwaccel.v6.3.0-nofan.fpk` | 6.3.0 | 硬件加速主包。**已移除风扇控制**（改用独立「OES 风扇管控」App），内置硬件全通检测面板 |
| `oes-fanctl_v1.2.2_arm.fpk` | 1.2.2 | 风扇管控独立包，Web 桌面内嵌，不进 GitHub Releases |

安装方式：飞牛应用中心 → 手动安装 → 选 fpk。装完自动重启（2~4 分钟）。

**v6.3.0 变更**：

- 移除旧的 `oes-fan` 65/60 内核接管：不再停用厂商 `pwm-fancontrol`，不再改写内核温控 trip。
  风扇改由独立的「OES 风扇管控」App 在 Web 桌面里设置启停温度。
- 内置**硬件全通检测**：飞牛桌面 →「OES/P全硬件加速」→ 打开 →「开始检测」，
  实际跑 VPU/NPU/GPU 官方探针（约 1 分钟），按安装包能力声明逐项判定，
  输出**脱敏** txt 报告到 `/vol1/1000/Download/OES硬件全通检测报告.txt`，可直接下载分享。
- 修复 `cmd/main` 的 GPU 判据：以 `/dev/mali0` + `gpuinfo` + `mali_kbase` 为准，
  兼容无 `/dev/dri/renderD128` 的 mali 内核机型，桌面图标与「打开」按钮正常显示。
- Web 桌面内嵌打开（`/app/trim.hwaccel-a311d/panel/`），无需再开 `:9099` 端口页面。

### 11.2 更新提示是怎么做的（参照 AdGuard Home）

AdGuard Home 设置页底部显示「版本 v1.0.2 ⟳」，点一下圆圈箭头就能检查新版本并自动更新。
它本身**不依赖飞牛应用中心**，机制是：

1. 前端把当前版本号与 GitHub **Releases latest** 接口的 `tag_name` 比对；
2. 有新版本就显示「有新版本」提示，并列出 Release Notes；
3. 用户点更新 → 按当前 `GOOS/GOARCH` 选中对应平台的 release asset
   （如 `AdGuardHome_linux_arm64.tar.gz`）→ 下载 → 校验 → 自替换 → 重启服务。

对应到本项目（fnOS fpk），可行做法：

- **发版**：在 GitHub Releases 上传 `OES∕P-hwaccel.vX.Y.Z-nofan.fpk` 作为 asset，
  tag 用 `vX.Y.Z`，Release Notes 写变更；
- **前端检测**：检测面板顶部加「版本 / ⟳ 检查更新」，
  调 `https://api.github.com/repos/wangjunbo0625/oes-a311d-hwaccel/releases/latest`，
  取 `tag_name` 与本机 `VERSION` 比对，有新版则提示并显示 Release Notes 链接；
- **一键更新**：面板后端下载新 fpk 到 `/vol1/1000/Download/`，
  校验文件大小/哈希后调用 `appcenter-cli install-fpk` 升级，或提示用户在应用中心点升级
  （飞牛对第三方 fpk 的升级流程由应用中心接管，自动安装最稳妥的路径是走应用中心）。

> 注意：`releases/latest` 对个人仓库公开可读，无需 token；
> 但下载大于 1MB 的 asset 在国内网络可能不稳定，建议面板提供「复制链接」备用入口。

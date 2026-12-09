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
| **VPU 解码** | H.264 / HEVC / AVS2 / VP9 / VC-1 硬解，4K 直解 | 复用厂商 `amvdec_*` 模块，补齐 `codec_io` 与 VC-1 canvas LUT 修复 |
| **VPU 编码** | H.264 1080p ≈48fps；HEVC 1080p（8bit） | 自研 V4L2 m2m 前端 `oes_venc_m2m` + 用户态守护进程 `oes_vencd` |
| **NPU** | 相册人脸检测/识别，单次推理 5.7~5.9ms | galcore 6.4.6 在新 DT 上跑通（genpd 上电 + 解复位 + 64MB 连续池） |
| **GPU** | Mali-G52 频率/占用读数 | 读厂商 `mpgpu/*` sysfs，不依赖 DRM |
| **界面** | 资源管理页新增 VPU 页签、GPU/VPU 对半环、桌面磁贴 | 前端注入（不修改原厂文件，整目录换名绕缓存） |

> ⚠️ **能力边界请先看 [docs/CAPABILITY-GAP.md](docs/CAPABILITY-GAP.md)**：逐项列出与 QWRT 满血原厂驱动的差距、
> 与 A311D 官方 datasheet 17 项的对账，以及**明确未实现**的部分（AV1 / H.266 / AVS3 / RealVideo 等）。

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

完整的**未实现清单**（含芯片硬限制、驱动栈缺口、缺素材、未验证四类）见
[docs/CAPABILITY-GAP.md](docs/CAPABILITY-GAP.md)。本节只列运行期行为：

- **HEVC 8bit 仅冷态稳定**：连续快速建拆会话会撞上守护进程的"让路租约"，表现为下一轮 0 字节 +
  `capture driver encode error`，等几十秒自动恢复。这是设计行为，不是故障。
- **10bit 编码不支持**：驱动 OUTPUT 格式只到 8bit，10bit 源需走软编（libx265）。
- **4K50 Main10 实时转码不可行**：软解上限约 16fps，低于源帧率，只能直通或离线转 1080p 8bit。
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

## 九、许可证

- 本项目自研代码：**GPL-2.0**（内核模块必须与内核许可兼容）
- `patches/` 下的补丁作用于 Vivante galcore（GPL-2.0），遵循上游许可
- 第三方组件与商标归各自所有者；本项目和 Amlogic、Vivante、飞牛 fnOS 均无隶属关系

---

**致谢**：Linux kernel、Vivante gcHAL 6.4.6、V4L2 mem2mem 框架，以及所有把踩坑记录写下来的人。

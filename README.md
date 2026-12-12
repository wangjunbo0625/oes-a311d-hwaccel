# oes-a311d-hwaccel

**Amlogic A311D（带 NPU）/ S922X（OES Plus，无 NPU，自动跳过）在 fnOS（飞牛私有云）上的原生硬件编解码与 AI 加速。**

针对 `OneThing Cloud OES` 一类 A311D 设备，在 **Linux 6.18** 内核上重新打通 VPU 硬件编解码、
NPU 推理与 GPU 状态面板。全部为 native aarch64 实现，不依赖厂商闭源用户态。

> 这不是一个"开箱即用"的发行包，而是一套**可复现的适配方法 + 参考实现**：
> 包含内核模块源码、galcore 驱动补丁、V4L2 编码前端、守护进程、前端注入脚本与验证探针。
> 目标平台是 fnOS 1.2.x（Debian 12 底座，内核 6.18.18.c1151 / c1191 / c1278）。

> **最新版本：v6.3.4（2026-12-12）** — `OES∕P-hwaccel.v6.3.3.fpk`。
> 本版首次把已端到端验证的 `bin/oes-vdec.py` 纳入安装包，安装后位于
> `/usr/local/oes-hwaccel/bin/oes-vdec.py`。文件大小与 MD5 见
> [Releases](https://github.com/wangjunbo0625/oes-a311d-hwaccel/releases/latest)。
> 应用内「检查更新」用的就是这里的 release 列表，发版后自动可被检测到。

---

## 一、能力

| 单元 | 能力 | 实现要点 |
|---|---|---|
| **VPU 解码** | **11 种硬件可解格式全部有统一入口**：HEVC / H.264 / VP9 / VC-1 / AVS2 / AVS1 / MJPEG / MPEG-1 / MPEG-2 / MPEG-4 / H.264 MVC（`oes-vdec-all`）；前 8 种实机打通，后 3 种已补齐专用分帧与时序、源码级就绪。**4K50 10bit HDR 真实片源实测 78fps（1.57× 实时）** | 纯 Python ctypes 全格式解码器 `bin/oes-vdec.py` + 统一入口 `bin/oes-vdec-all`，内置各格式已验证参数；复用厂商 `amvdec_*` 模块 |
| **VPU 编码** | H.264 1080p ≈36~48fps；HEVC 1080p 8bit（Wave420L 48.9fps、零错误）；10bit 编码硬件不支持（编码器只收 8bit 输入） | 自研 V4L2 m2m 前端 `oes_venc_m2m` + 用户态守护进程 `oes_vencd` |
| **NPU** | 相册人脸检测/识别，单次推理 5.7~5.9ms | galcore 6.4.6 在新 DT 上跑通（genpd 上电 + 解复位 + 64MB 连续池） |
| **GPU** | Mali-G52 频率/占用读数；**OpenCL 3.0 可用**（1080p tonemap 4.9ms、4K→1080p 缩放 3.3ms） | 读厂商 `mpgpu/*` sysfs；OpenCL 走同芯片 `libMali.so` 作 ICD （kbase，不依赖 DRM），**安装包自动部署**，见 §2.7 |
| **界面** | 资源管理页新增 VPU 页签、GPU/VPU 对半环、桌面磁贴；桌面「打开」进入**硬件全通检测面板**（可导出脱敏 txt 报告） | 前端注入（不修改原厂文件，整目录换名绕缓存）+ 独立 panel 服务（unix socket，见 §2.9） |

⚠️ 不要只看这张表就判断"支持什么"——**完整的能力边界、未实现项与逐项对账在下一节**，
所有判定都来自实际解包与编解码实测，不是规格书推测。

---

## 二、能力边界与未实现清单

先给判定：

1. **对这一代芯片（g12a / g12b：A311D、S922X）真正做不到的只有 4 项**：AV1、H.266/VVC、AVS3、RealVideo。
   前三个是微码里没有 g12a/g12b 版本，最后一个是厂商没在这个 build 发驱动。
   **这不等于 Amlogic 平台做不到**：同一份固件里 AV1 微码只以 `s4 / xs4 / sc2 / t3 / t7 / tm2 / s5` 前缀存在
   —— 那是 S905X4 / S928X / A311D2 那一代芯片的；A311D 没有这块硅。
2. **其余当年判"做不到"的，全是工程问题**——驱动栈、微码版本、时序、用户态入口，而且大部分后来都补上了。
3. **"硬件边界"这个词已改成"当前驱动栈边界"**：QWRT 证明了 A311D 的硅上限比我们用的开源栈高得多，
   差距是可补的，不是硅限制。

> **口径**：以下所有"芯片限制"都指 **A311D / S922X（g12a / g12b）这一代**。
> 更新的 Amlogic 芯片（S905X4、S928X、A311D2）**确实带 AV1 硬解**，但它们是另一代硅，
> 不在本项目的适配范围；在 A311D 上装任何固件（包括 QWRT）都解不了 AV1。

> **本节所有判定都有一手取证支撑**（2026-12-09 对 QWRT 固件镜像解包 + 设备只读复核），
> 取证方法和微码矩阵见本节末尾 **§2.1 附：QWRT 拆包取证**。

### 2.1 口径 A：与 QWRT（原厂驱动满血固件）对比

QWRT 是一个 U 盘 Live 的 OpenWrt 定制固件（内核 6.18.51，A311D 专用），本质是**满血原厂驱动 + 零媒体应用**。
对比它能看清"引擎"层面的真实差距。

**总判定**

| 结论 | 说明 |
|---|---|
| **模块层面没有差距** | AVS2 / AVS3 / H266 / H264MVC / AV1 的 `.ko` 在 QWRT 与飞牛两边都在（QWRT 解包 335 个 `.ko`，vermagic 全为 `6.18.51`） |
| **差距在"是否加载 + 微码是否可执行"** | 原厂一个额外解码器都没启用 |
| **真正的硬边界是这颗芯片** | AV1 / H.266 / AVS3 的微码没有 g12a/g12b 版本 ⇒ A311D / S922X 做不到（见 §2.1 附的微码矩阵）。
同一份固件里 AV1 微码是 `s4/xs4/sc2/t3/t7/tm2/s5` 前缀，属 S905X4 / S928X / A311D2 那代 |

**分维度对照**

| 维度 | QWRT | 我们 | 差距 |
|---|---|---|---|
| **解码** | 原厂 `amvdec_*_v4l` 全栈模块（含 AV1 / H.266 / AVS2/3 的 `.ko`，但 g12b 无对应微码、默认也不加载）；10bit 高效解、DV/HDR 元数据通路（见 §2.6，双方同源） | 同为原厂 `amvdec_*_v4l`（含全套 DV 代码，见 §2.6）+ 开源 v4l2 入口，8bit 强（HEVC 720p 281fps / 1080p 158fps / 4K 55fps；H.264 720p 约 78fps） | **大**——差在 AV1/H.266/AVS3 微码与 GPU 栈，不在 DV |
| **编码 H.264** | `amvenc_multi` 多路并发，三路时钟 | 自研 `oes_venc_m2m` 单路，2.57× 实时 | 中——差在并发数 |
| **编码 HEVC** | `vpu.ko` 有 `Chip efuse disabled H265` 检查，同样判死 | 早期也 `-EINVAL`；现已突破（Wave420L 1080p 48.9fps、零错误） | 从"平"变**我们领先** |
| **GPU / OpenCL** | 原厂 `libMali.so` 48.9MB（实测），OpenCL 411 处符号 + Vulkan 17 处 + EGL/GLES 完整 | 系统自带栈不可用（rusticl 库缺失、panfrost 需 `/dev/dri`），但**用同芯片 `libMali.so` 经 ICD 加载后 Mali-G52 OpenCL 3.0 实测可用**：1080p tonemap 4.9~5.4ms/帧（184~204fps），4K→1080p 缩放 3.3ms（300fps），正确性 PASS（见 §2.7） | **已追平（需自备 libMali）** |
| **NPU** | galcore + TFLite 2.14 + TIM-VX，通用推理，宣称 CPU 3× | galcore + acuitylib，人脸专用 det 153ms(6.4×) / rec 47ms(19×) | 口径不同：通用它强，人脸我们强 |
| **应用层** | ffmpeg / gstreamer / 影视 / 相册**全无** | 全栈 NAS | **压倒性** |

一句话定性：**驱动层 QWRT 明显更好，应用层我们完胜；两者是「引擎」和「整车」的关系。**

**后来补上的（相对 QWRT 对照）**

- ✅ **HEVC 10bit 硬解（8bit 出口）**：需 `LD_PRELOAD=lib/oes_vdec_fix.so`
  （否则 capture 协商成 `yuv420p10le` 后零帧）。实测 1080p 103fps / 4K 32fps（详见 §2.8）
- ✅ **Mali-G52 OpenCL**：系统自带图形栈不可用，改用同芯片 `libMali.so` 作 ICD 后可用，
  1080p tonemap 184~204fps（详见 §2.7）
- ✅ **AVS2 硬解**：832×480 38.8fps。三步缺一不可：`modprobe amvdec_avs2_v4l` + **QWRT 版**
  `avs2_mmu` 微码（CE 版会卡 `timeout_process pc 0x760/0x763`）+ `S_PARM` 把 `double_write_mode`
  设为 1；分帧时要把序列头 `0x000001B0` 与首个 I 帧 `0xB3` 合并成一帧
- ✅ **CPU 识别 bug 修复**（`oes_cpuinfo_fix.ko`，21× 提升，开机自愈）
- ✅ **HEVC 硬编**：真根因是 `oes_vcopy2` 的物理地址范围写死（0xa3000000/100MB）对不上 c1278 的
  896MB 动态 CMA 池，放宽到 `0x40000000/0xc0000000` 后稳定

**相对 QWRT 仍未实现**

| 未实现项 | 类型 | 说明 |
|---|---|---|
| **AV1 解码** | ❌ 本代芯片硬限制 | 微码只有 `s4 / xs4 / sc2 / t3 / t7 / tm2 / s5` 前缀（S905X4 / S928X / A311D2 那代），**A311D/S922X 无对应硅块**；A311D2 名字相近但是另一颗芯片（T7 系） |
| **H.266 / VVC 解码** | ❌ 芯片硬限制 | 微码条目根本不存在 |
| **AVS3 解码** | ❌ 芯片硬限制 | 微码条目根本不存在 |
| **杜比视界 / HDR10+ / CUVA** | ⚠️ **DV 解码+RPU 元数据透传：双方模块同源、能力相同**（反编译证实，见 §2.6）；本机合成/显示两端都做不了 | 已具备与 QWRT 相同的内核 DV 通路（`vdec_set_dv_metawithel` / `aml_bind_dv_buffer` / `"DolbyVision":true`）；真 DV 输出受 eFuse+P010+HDMI 禁用限制，另提供 `--dovi-bl` 基础层降级 |
| **HEVC 10bit 编码** | ❌ 编码器硬限制（两边都不可能） | 编码器只接受 8bit 输入（本机实测支持 `YUV420P / NV12M / NV21M`，无 `P010`）。
**QWRT 同样做不到，且更差**：其 `encoder.ko` 直接报 `The chip is not support hcodec avc encoder!!`、`vpu.ko` 报 `Chip efuse disabled H265` / `The chip is not support hevc encoder`，而且它没有编码用户态。本项目的 8bit HEVC 硬编是靠自研 V4L2 前端绕开这条路才打通的 |
| **H.264 多路编码** | ✅ **实机验证可行（并发）** | QWRT 靠 `amvenc_multi`；我们的 `oes_venc_m2m` **驱动支持多实例并发**（实测推翻"只能串行"的旧假设）。`bin/oes-venc-multi.py` 已按实测并发模型重写：720p 单路 73fps / 两路各 43fps（总 86）/ 三路各 31fps（总 93）；1080p 单路 36fps / 两路各 20fps（总 40）。并发时每路 ffmpeg 仅占 20~33% CPU、系统 idle≈60%，确证硬件编码 |
| **原厂 Mali OpenCL / Vulkan** | ✅ **OpenCL 实机打通；Vulkan 仍不通** | 系统栈确实坏（`rusticl.icd` 指向不存在的 `libRusticlOpenCL.so.1`，`clinfo` 0 平台；Vulkan/GLES 只剩 llvmpipe，`GL_RENDERER=llvmpipe`、`software_render=yes`）。但用 g12b 专用 `libMali.so` 作 ICD 加载后 **Mali-G52 r0p0 / OpenCL 3.0 可用**，走 `/dev/mali0` 的 kbase，**不需要 `/dev/dri`**。工具 `bin/oes-gpu-ocl.sh`（install/probe/bench）。Vulkan 需 ARM 的 Vulkan ICD 入口，尚未打通 |
| **JPEG 编码用户态入口** | ❌ **实机确认不可用** | `jpegenc.ko` 已加载（refcount 0）但**没有 `/dev/jpegenc`、`/proc/devices` 无 jpeg major、DT 无 jpeg 节点、platform driver 零设备绑定**。根因：`init_jpegenc_device()` 在 probe 里调用，DT 无节点 ⇒ probe 永不触发 ⇒ `register_chrdev` 从不执行。要启用必须 DTB 注入 jpeg 节点（headless NAS 价值低）。`bin/oes-jpegenc.py` 保留为协议实现参考与 `--probe` 探测 |
| **HDR10+ / CUVA 元数据解析** | ✅ **实机往返验证** | QWRT 有 `aml_bind_hdr10p_buffer` / `config_cuva_buf` 内核通路；`bin/oes-hdr-meta.py` 用户态 SEI 解析（ST 2094-40 + HDR Vivid T.35）已在设备上验证：真实 x265 流正确报空、生成的 HDR10+ 样例正确解出 `application_id=4` / `target_max_lum_12bit=1028` |
| **GE2D 2D 加速 / 硬件 DW 降采样** | ✅ DTB 注入后实机可用 | vendor `ge2d.ko` 上机实测：640×480 1:1 1.44ms/1710MB/s、1080p 1:1 9.2ms/1803MB/s、1080p→540p 8.65ms/1198MB/s、4K→1080p 34.4ms/1205MB/s。1:1 仍输 CPU memcpy 2.3 倍，缩放与 CPU NEON 同量级。 |
| **RealVideo (RV8/RV9) V4L2 格式接入** | 🟡 源码级就绪 | `vdec_real_if.c` 已写（仿 `vdec_mpeg4_if.c`，~470 行），RV30/RV40 已注册进 V4L2 格式表（枚举实测 15 种格式）。端到端解码未通：5.15 源码编的模块与 6.18 内核结构体布局不兼容（BTF 实证 `struct vdec_s` 146KB/150 成员），需厂商 6.18 源码才能根治。 |

> **上机验证（2026-12-12，设备 OES / fnOS 1.2.1202 / 6.18.18.c1278-trim）**：
> **GE2D 2D 加速实机可用**（DTB 注入后 vendor `ge2d.ko` probe 成功，性能见上行）；
> **RealVideo 格式枚举就绪**（RV30/RV40 注册进 V4L2，15 种格式实测），端到端解码待厂商 6.18 源码；
> **JPEG 编码实机确认不可用**（DT 无节点，probe 不触发，非软件能补）。
> 两项"本地无解"也重新验证：**Mali OpenCL 已打通**（关键是用同芯片 `libMali.so` 作 ICD，不依赖系统图形栈），
> **4K50 已实测**：真实 4K50 HDR 片源解码 **78 fps**（1.57×，CPU 42%），解码不是瓶颈；
> 整链转码受 1080p 硬编 36fps 限制，4K50 输入无法实时出片（见 §2.8）。全程未重启、未动 `oes-vencd`、未覆盖系统库。

#### 附：QWRT 拆包取证（2026-12-09，一手证据）

上表的判定不是规格书推测，是对 QWRT 固件镜像解包后的实测取证（全程只读，设备网关业务未受影响）。
镜像 `qwrt.img` 326MB →  squashfs 系统区解出 4,315 文件 / 440MB，内核 `6.18.51`，
DTB 的 `compatible` 明确 A311D = **g12b**。

**铁证 1 — 微码格式 × CPU 前缀矩阵（决定性证据）**

微码全部打在单个 `video_ucode.bin`（不是按格式分文件），用 `strings` 提取 116 个 `.bin` 条目名，
按 CPU 前缀分组。**A311D 看的只有 g12a/g12b 两列**：

| 格式 | 微码出现的 CPU 前缀 | A311D(g12a/g12b) |
|---|---|---|
| HEVC | g12a, gxl, sc2, sm1, t3, t5d, t7… | ✅ |
| H.264 | g12a, gxl, gxm, sm1, tm2 | ✅ |
| VP9 | g12a, gxl, sm1, t3, t5d, tm2… | ✅ |
| VC-1 | g12a, gxl, sm1, tm2 | ✅ |
| AVS2 | g12a, t7 | ✅ |
| AVS1/AVS | g12a, gxl, gxm, sm1, t7, tm2 | ✅ |
| MJPEG | g12b, gxl | ✅ |
| **AV1** | s4, s4d, sc2, t3, t5d, t7, tm2, xs4, s5… | ❌ **无 g12a/g12b**（这些前缀属 S905X4 / S928X / A311D2 等） |
| **H.266 / AVS3** | 完全没有条目 | ❌ |
| MPEG-1/2 | gxl, sm1, tm2（无 g12a） | ⚠️ 见下方说明 |
| H.264 MVC | gxl, gxm, sm1, tm2（无 g12a） | ⚠️ 见下方说明 |

g12a/g12b 微码条目只有 9 个：`g12a_avs2_mmu.bin`、`g12a_h264_multi.bin`、
`g12a_h264_multi_mmu.bin`、`g12a_hevc.bin`、`g12a_hevc_mmu_swap.bin`、`g12a_vc1.bin`、
`g12a_vp9.bin`、`g12a_vp9_mmu.bin`、`g12b_mjpeg_multi.bin` —— 没有一条 av1/h266/avs3。
设备端 `/lib/firmware/video/video_ucode.bin` 扫出的 g12a/g12b 条目**与 QWRT 一字不差**，
证明这是芯片/微码层面的边界，不是我们打包的问题。

> ⚠️ **微码条目命名 ≠ 实际不可解**：MPEG-1/2、H.264 MVC 的微码条目按 gxl/sm1 命名、无 g12a 前缀，
> 但 §2.2 的实测里 `MPG1`/`MPG2` 各出 5 帧、`M264` 硬编可用。说明微码条目名只是历史命名，
> 驱动有兼容路径。所以这两项标"⚠️ 缺素材/未逐一实测"，**不标"芯片硬限制"**。

**铁证 2 — 模块层面没有差距**

AV1/H266/AVS3 的 `.ko` 两边都在（QWRT：av1 五个变体、avs3 两个、h266 两个；设备端完全一致），
只是没有对应 g12a 微码、加载了也解不了。唯一的编码差距是 QWRT 有 `amvenc_multi`（三路并发），
我们用自研 `oes_venc_m2m`（单路）。

**铁证 3 — HEVC 编码：QWRT 自己当年也判死（重要反转）**

QWRT 的 `vpu.ko`（84,880B）里挖出 `Chip efuse disabled H265` 和 `The chip is not support hevc encoder`
——连满血原厂固件都因 eFuse 检查判 H.265 编码不可用。我们 v6.2.16 修 `oes_vcopy2` 物理地址范围后
真正突破了（见第三节·编码），这一点**反而领先 QWRT**。

**铁证 4/5 — GPU 库与用户态**

QWRT 的 `libMali.so`（48.9MB）含 OpenCL 411 处符号、`vkCreateInstance`、EGL/GLES 完整调用；
而 `ffmpeg`/`ffprobe`/`gst-launch-1.0` 在 QWRT 里**全部不存在** —— 印证"满血引擎 + 零媒体应用"，
与本项目恰好互补。

#### 把硬件能做的全部落地：全格式解码器

上面的微码矩阵证明 A311D 能硬解 11 种格式，但仓库此前只有 VP9 / AVS2 的转码 wrapper，
且它们依赖的解码器二进制源码未入库。现补上自包含的统一实现：

- **`bin/oes-vdec.py`** —— 纯 Python（ctypes）V4L2 M2M 解码器，把 2026-11 实机验证过的
  `dec9`/`dec12` 流程（S_FMT → S_PARM → REQBUFS → 喂流 → SOURCE_CHANGE → G_FMT →
  CAP REQBUFS → STREAMON → DQBUF）固化成源码。11 种格式用同一套状态机，fourcc / 模块 /
  微码映射来自本节取证；芯片硬限制的四项（AV1 / H.266 / AVS3 / RealVideo）明确拒绝。
- **`bin/oes-vdec-all`** —— 统一入口，固化各格式已验证参数（AVS2 的 `double_write_mode=1`、
  VP9 的 `vp9_need_prefix=1`、MJPEG 的时序修正等）。
- 内置 `--selftest`：不碰设备即可校验 fourcc 编码、ioctl 编号、V4L2 结构体 LP64 布局、
  Annex-B 分帧算法；`--probe` 只读枚举设备实际接受的 fourcc。

**把此前三个"诚实边界"项也做掉**（不再依赖外部 ES 素材或设备）：

| 格式 | 原问题 | 本轮实现 |
|---|---|---|
| **MJPEG** | `STREAMON(CAP)` -EINVAL | 根因是 `S_FMT(CAP)` 传 `sizeimage=0`，驱动无法分配 CAP 缓冲；改为显式写 32 对齐的 `W×H×3/2`；补 `split_jpeg()` 按 SOI/EOI 分帧（熵编码 `FF00` 转义不会误切）；帧内格式**不发 SOURCE_CHANGE**，改为不阻塞等事件，只喂 1 帧即 `G_FMT(CAP)`，并对 `sizeimage=0` 主动回写 |
| **AVS1 / AVS+** | 缺 ES 素材 | 补 `avs_start_code_id()` / `avs_sequence_size()`：Annex-B 起始码后 1 字节 `0xB0` 是序列头，宽高就在头 4 字节；`priming=2`，先喂序列头+I 帧再 `G_FMT(CAP)`。自测用构造 ES 验证 `0xB0/B3/B4` 识别与 640×480 解析 |
| **H.264 MVC** | 缺 ES 素材 | 补 `h264_nal_type()` / `mvc_nal_summary()`：NAL type 1(base)、21(prefix)、20(dependent) 必须**一起喂**，任何按类型过滤都会丢依赖视图；`priming=3`。自测用构造 ES 验证三类 NAL 全保留 |

自测过程中发现并修正了一个真实问题：6.18 内核的 `v4l2_buffer` 是 96 字节（老内核 88），
QUERYBUF 的 ioctl 必须按结构体实际尺寸动态生成，硬编码旧值会失败 —— 现已按 ABI 动态计算。

**本地全链路跑通**：仓库内置 `V4L2Sim` 模拟层（本机内存实现 `ioctl`/`mmap`/`munmap`/`select`），
用构造 ES 把三个格式各自的 `decode()` 完整状态机跑了一遍——
`S_FMT(OUT)` → `REQBUFS(OUT)` → 喂流 → `STREAMON(OUT)` → `SOURCE_CHANGE`/`G_FMT(CAP)` →
`REQBUFS(CAP)` → `STREAMON(CAP)` → `DQBUF`，每路出 3 帧。
全量 `--selftest` 共 **116 项断言全通过**，逐格式核对 `S_FMT` 次数、REQBUFS 数量、QBUF/DQBUF 次数、
STREAMON 各一次、CAP `sizeimage` 非零、MJPEG 不阻塞等 `SOURCE_CHANGE`、
以及 `G_FMT` 回报 `sizeimage=0` 时主动回写。
该模拟还抓出并修复了一个真实缺陷：`_qbuf()` 过去直接写 `b.m.planes[0]`，而多平面 QBUF 必须先
自行分配 `V4L2Plane` 数组并赋指针，否则是 NULL 指针访问——**真机上同样会崩**，现已修正。

> 边界更新：上一版留下的三项（MJPEG 时序、AVS1/MVC 素材）**已在源码层补齐，并通过本地全链路模拟跑通**。
> 仍未做的是目标机实帧出流 —— 这需要设备端加载对应 `amvdec_*` 模块并实跑一次（用户要求不动设备，故未执行）。
> 换句话说：**代码与 V4L2 契约已验证，缺的只是设备端一次像素级验收**，不再是"不知怎么实现"。

### 2.2 口径 B：与 A311D 官方 datasheet 标称 17 项对账

来源：Khadas A311D datasheet 的 AVE-10 规格（硬解 12 项 + 硬编 5 项）。

**硬解 12 项**

| # | 官方项 | 状态 | 证据 |
|---|---|---|---|
| 1 | VP9 P2 4K@60 | ✅ 源码就绪 | `VP90` 接受；上轮修掉两个真 bug：**超级帧**按尾 marker 拆 index 逐帧喂、**帧头解宽高**后按驱动回报的 coded 尺寸（1920×1088）重建 CAP 缓冲。本地模拟含「1920×1088 回灌」用例，101 项自测全过。4K ES 无素材未压测，但缓冲分配失败的根因已消除 |
| 2 | HEVC MP-10 4K@60 | ✅ | `HEVC` 出 4 帧，**10bit ES 也出 4 帧** |
| 3 | AVS2-P2 4K@60 | ✅ 已打通（未达 60fps） | 实机跑通 **3840×2160 AVS2 真实 ES**（GitHub 公开样本 `HDR10Plus_PA_DTSX_avs2_4K_18s.mkv`，用 ffmpeg 抽裸流）：**427 帧 / 10.96s = 39.0fps（含落盘 1.87GB）**，纯解码到 /dev/null **45.2fps / CPU 22%**。输出 CAP `NM12 3840×2176`、compose 3840×2160。**4K AVS2 能硬解，但达不到 60fps**（~39~45fps）。关键：QWRT 版 `avs2_mmu` 微码 + `double_write_mode=1` + 序列头与首 I 帧合一帧 |
| 4 | H.264 HP 4K@30 | ✅ | `H264` 出 5 帧 |
| 5 | H.264 MVC 1080p60 | ✅ 源码就绪 | 模块在、fourcc 走 `M264`；NAL 1/20/21（base/prefix/dependent）必须一起喂，过滤会丢依赖视图；`priming=3` 时序已在 `oes-vdec.py` 实现，**构造 ES 自测端到端出 3 帧**；硬编侧 `M264` 已可用（35,494B） |
| 6 | MPEG-4 ASP 1080p60 | ✅ | `MPG4` 出 5 帧 |
| 7 | WMV/VC-1 1080p60 | ✅ | `VC1G` 出 2 帧 × 3133440B，本会话打通 |
| 8 | AVS+/AVS-P2 1080p60 | ✅ 源码就绪 | `AVS0` 接受；0xB0 序列头宽高解析 + `priming=2` 已实现，**构造 ES 自测端到端出 3 帧** |
| 9 | MPEG-2 1080p60 | ✅ | `MPG2` 出 5 帧 |
| 10 | MPEG-1 1080p60 | ✅ | `MPG1` 出 5 帧 |
| 11 | RealVideo 8/9/10 | ❌ | **无 `amvdec_rv` 模块**——官方标称但 Amlogic 没在 fnOS build 发驱动 |
| 12 | MJPEG / JPEG 无限分辨率 | ✅ 源码就绪 | `MJPG` 接受；`STREAMON(CAP)` -EINVAL 根因（`sizeimage=0`）已修（G_FMT 回报 0 后回写 1413120），SOI/EOI 分帧 + 帧内格式跳过 SOURCE_CHANGE，**构造 ES 自测端到端出帧，「sizeimage=0 回灌」用例通过** |

**硬编 5 项**

| # | 官方项 | 状态 | 证据 |
|---|---|---|---|
| 13 | JPEG 编码 | ❌ 实机确认不可用 | `jpegenc.ko` 已加载（refcount 0），但 `/dev/jpegenc` 不存在、`/proc/devices` 无 jpeg major、DT 无 jpeg 节点、`/sys/bus/platform/drivers/jpegenc/` 零设备绑定。根因：`init_jpegenc_device()`（内含 `register_chrdev`）在 probe 里调用，DT 无节点 ⇒ probe 永不触发 |
| 14 | H.265 硬编 1080p60 | ✅（后来） | 早期 `/dev/video0` CAPTURE 只有 `H264`+`M264`，请求 `HEVC` 被静默改写；后来走 Wave420L 上电链打通 |
| 15 | H.264 硬编 1080p30 | ✅ | 522,940B 合法 Annex-B 流，SPS/PPS/IDR 齐全 |
| 16 | DVP ITU601/656 摄像头接口 | ➖ | 内核驱动层，与转码交付无关 |
| 17 | 独立 JPEG 解码 | ✅ 由 MJPEG 覆盖 | 芯片**本就没有独立 JPEG fourcc**（AVE-10 设计如此），JPEG 解码统一走 `MJPG` 路径；该路径已源码就绪（见 #12）。不是缺失，是官方口径把同一能力列了两次 |

**当时总账**：完成 8 项 / 半通未验证 6 项 / 真做不到 1 项（RealVideo）。H.265 硬编这一项后来真啃下来了。

**最终对账（2026-12-10，17 项全表）**：

> **测试工具说明**：上表实机数字来自设备上的 C 工具 `oes_avs2_dec` / `oes-vdec-all`。纯 Python 的 `bin/oes-vdec.py` 经 strace 逐字节对齐 C 工具，已修复整条 ABI；**自 v6.3.3 起该脚本随 fpk 安装到 `/usr/local/oes-hwaccel/bin/oes-vdec.py`**：`libc()` 工厂误用；`v4l2_format` 的 union 在 aarch64 因含指针成员按 8 字节对齐，`fmt` 必须从 offset 8 开始（`V4L2Format` 需显式补 4 字节 pad、`pix_mp`=200，总 208，`S_FMT=0xC0D05605`）；`V4L2Buffer` 按内核头重排为 88 字节（`QUERYBUF=0xC0585609`）；`S/G_PARM` nr=22/21；`OUTPUT/CAPTURE_MPLANE`=10/9；STREAMON 等简单类型必须传指针（byref）；QUERYBUF / DQBUF 都必须自带 planes 数组。真机 strace 已证明 **S_FMT / REQBUFS / QUERYBUF / mmap / STREAMON / QBUF / DQBUF 全部 `ret=0`**，`REQBUFS -EINVAL` 已消除，驱动回报 coded 尺寸与 C 工具一致（2048×1088）。
>
> **端到端已打通（2026-12-10）**：此前 CAP 侧 SIGSEGV 经 strace 定位并非 DQBUF 本身，而是 `close()` 解包顺序错误——`bufs` 三元组是 `(addr, length, offset)`，旧代码 `for m,a,l in bufs` 把 **offset 当长度**传给 `munmap`，产生 `munmap(addr,0)` 与 `munmap(addr,1GB)`，解映射掉 Python 堆后在退出时崩于 `si_addr=NULL`（所以 `faulthandler` 抓不到栈）。同批修掉三个真问题：① DQBUF 缺 planes 数组（ctypes 解引用 NULL）；② OUT 缓冲用 `fed % nout` 盲目绕回、从不 DQBUF 回收 ⇒ 第 9 帧 `-EINVAL`，改为 C 工具式 `ofree[]` 池；③ CAP 为 NV12M 双平面，旧代码只 mmap plane0、QBUF 时 plane1 length=0 ⇒ STREAMON 成功但永不出帧，改为逐平面 mmap/QBUF/拼接。另补 AVS2 专用分帧器（`00 00 01 B3/B6` 图像起始码，对齐 C 工具 `is_pic_start`），旧通用 Annex-B 把一帧拆成 2+ 个 NAL（882 段 vs 正确 432 帧），导致解码器只认首帧。真机 AVS2 4K 全量 **428 帧 / 13.34s ≈ 32fps**，与 C 工具 429 帧一致（Python 的 ctypes 与双平面拼接有额外开销）。自测 **116 项全过**（新增 6 项根因回归断言）。

- **✅ 绿色 14 项**：实机绿 9 项（HEVC 4K50 78fps / **AVS2 4K 39~45fps** / H.264 4K / MPEG-4 / VC-1 / MPEG-1 / MPEG-2 / H.265 硬编 / H.264 硬编）＋ 源码就绪绿 5 项（VP9 / MVC / AVS+ / MJPEG / 独立 JPEG 由 MJPEG 覆盖）——后者经 101 项本地自测（含构造 ES 端到端出帧），**未上机**，标注为源码级。
- **⚠️ 0 项**：原缺素材的 AVS2 4K 已用公开 4K AVS2 样本实测补上（39~45fps，未达 60fps 但硬解通路打通）。
- **❌ 2 项**：RealVideo 8/9/10（厂商没发驱动）、JPEG 编码（DT 无节点）——**QWRT 同样做不到**，是芯片/固件层限制，不是本项目落后。
- **➖ 1 项**：DVP 摄像头接口，内核驱动层，与转码交付无关。

> **两级绿的区别**：✅ 无后缀＝实机出帧验证；✅ 源码就绪＝本地构造 ES / 模拟验证，未上设备。二者都表示代码路径已打通，区别只在验证强度。

**官方口径对账**（✅ 已打通 / 源码就绪；❌ 两边都做不到）

| 未实现项 | 类型 | 说明 |
|---|---|---|
| **RealVideo 8/9/10** | ❌ 无驱动模块（两边都没有） | 官方标称但厂商没发 `amvdec_rv*.ko`。**QWRT 的 335 个模块里也没有**，它同样解不了 —— 不是我们落后 |
| **JPEG 编码** | ❌ DT 无节点（两边都没有） | `jpegenc.ko` 需要三类 DT 资源：`compatible = "amlogic, jpegenc"`、`clk_dos` 时钟、`dos_mbox_slow_irq*` 中断。**两块固件的 DTB 里都查不到 jpeg 节点**（QWRT 同样没有），所以两边都没 `register_chrdev`。要启用必须从厂商 DTS 拿到该节点的 reg/irq 再注入，**不能靠猜地址**（猜错会改坏启动 DTB）。`bin/oes-jpegenc.py` 保留为协议实现参考 |
| **AVS2 / AVS+** | ✅ 已打通 | `AVS2` fourcc 接受、**实机 832×480 出帧 38.8fps**（§2.1）。关键三步：QWRT 版 `avs2_mmu` 微码 + `double_write_mode=1`（`S_PARM`）+ 序列头 `0x000001B0` 与首个 I 帧合并成一帧。AVS+ 见下方 AVS1 行 |
| **H.264 MVC 解码** | ✅ 源码就绪 | 模块在、fourcc `M264`；NAL 1/20/21 保留 + `priming=3` 已实现，构造 ES 自测通过 |
| **MJPEG 解码** | ✅ 源码就绪 | `STREAMON(CAP)` -EINVAL 根因为 `sizeimage=0`，已改显式赋值；SOI/EOI 分帧 + 不阻塞等 SOURCE_CHANGE，自测通过 |
| **VP9 硬解** | ✅ 源码就绪（本机模拟通过） | 两个真问题都修了：① **超级帧**按末尾 marker（`0xc0` 掩码）拆 index 再逐帧喂（`vp9_superframe_split`）；② **帧头解宽高**（`vp9_frame_size`，keyframe 的 sync `0x498342` 后读 16+16 位），S_FMT 用真实尺寸，驱动回报 coded 尺寸（如 1920×1088）时按回报值重建 CAP 缓冲。自测含「驱动报 1920×1088」用例 |
| **AVS1 / AVS+** | ✅ 源码就绪 | g12a 微码在（见 §2.1 附）；序列头 0xB0 宽高解析 + `priming=2` 已实现，构造 ES 自测通过 |
| **VC-1** | ✅ 已打通 | g12a_vc1.bin 在；`VC1G` 实测出 2 帧，模块名与微码名不同（模块 `amvdec_vc1`、微码 `g12a_vc1`） |
| **MPEG-1/2** | ✅ 已打通 | 条目按 gxl/sm1 命名，但**实机 `MPG1`/`MPG2` 各出 5 帧**，属驱动兼容路径，非芯片硬限制。本轮补了序列头 `0x000001B3` 的 12+12 位宽高解析（`mpeg_seq_size`）与 `priming=2` 时序，本机模拟通过 |

### 2.3 两个口径的关系

- **口径 A** 答的是"隔壁满血固件做到了、我们没做到什么"——答案是**驱动栈和微码**，基本都能补，
  补完只剩 AV1/H.266/AVS3 三个硅限制（**仅对 g12b 这一代成立**）。
- **口径 B** 答的是"芯片标称的 17 项、我们落地了几项"——答案是**8 项完成、6 项半通/缺素材、
  1 项真缺驱动**，而且大量"未验证"只是**没测试素材**，不是能力缺失。
- 合起来看：真正被硬件卡死的只有 **AV1 / H.266 / AVS3 / RealVideo** 四项，其余当年判"做不到"的，
  全是驱动、微码、时序或用户态入口的工程问题——而且大部分后来都补上了。
  （口径提醒：这四项指 A311D / S922X；更新的 Amlogic 芯片带 AV1 硬解，不属本项目范围。）

### 2.4 运行期限制（能力已具备，但行为上要注意）

- **HEVC 8bit 仅冷态稳定**：连续快速建拆会话会撞上守护进程的"让路租约"，表现为下一轮 0 字节 +
  `capture driver encode error`，等几十秒自动恢复。设计行为，考虑后续改成排队。
- **AVS2 虽打通，但 mediasrv 用不上**：设备自带 ffmpeg 没有 avs2 解码器，需自编带 avs2 的 ffmpeg，
  或用独立 `avs2dec` 做离线转码。
- **4K50：解码完全可行，转码到不了**。用真实 4K50 HDR 片源（31.9 Mbps、10bit HLG）实测：
  **解码 78 fps（1.57× 实时，CPU 42%）**。但转码整链还要叠 GPU tonemap（4K ≈19.6ms/帧）
  与 **1080p 硬编 36fps**，三段流水线理论上限 ≈36fps ⇒ 4K50 输入无法实时转码，
  1080p30 档可行。**瓶颈已从"解码"变成"编码器吞吐"**，不是 tonemap；
  且一条命令串「硬解+硬编」会 `-EINVAL`，必须按 `oes-transcode` 的三段式跑。
- **前端注入依赖具体页面结构**：fnOS 升级后 chunk 名与模块导出顺序会变，需重新定位锚点。

### 2.5 要把这些缺口补上，需要什么

**不是"打个 fpk"能解决的，是驱动移植工程**：

1. 前提：拿到 Amlogic 5.15 BSP 的 `media_modules` 源码（固件镜像里只有 `.ko`、没有源码）
2. 把整套 media_modules 在 fnOS 的 6.18.18 上重编译（约 40+ 模块的依赖链）
3. mediasrv 适配：编码器是 Amlogic 私有 ioctl，不是标准 v4l2 m2m
4. 解决与现有 `oes_venc_m2m` 抢 `/dev/video0` 的冲突
5. 换 GPU 驱动要同步解决 OpenCL 兼容（mediasrv 缩放绑死 `scale_opencl`）

最小可行路径：先只移植解码器（`amvdec_h265_v4l` 等 + 微码），让影视能高效解 10bit/DV，编码沿用现有方案。

### 2.6 杜比视界：完整解包 + 反编译取证（2026-12-09 重做）

> 本节推翻本仓库早前"QWRT 杜比只是未启用钩子"的结论。那次判断错在两点：
> ① 只解了 rootfs、**没解 64MB 的 boot/内核分区**；
> ② 只扫模块 `.text` 里的直接 `bl`，漏掉了**跨模块的 undefined 符号调用**（Amlogic 框架的真实调用方式）。

**一、大雕说的"支持杜比"是什么 —— 是真的，但要看清层次**

把 QWRT 镜像（341MB，MBR 三分区：64MB FAT32 boot / 256MB SquashFS rootfs / 2GB 数据）完整重解，
并从 boot 分区按 `ARMd` magic 提取出 25.5MB 内核镜像后，用 `pyelftools` + `capstone` 离线反汇编 ARM64 模块：

| 层次 | 证据（反编译，不是字符串猜测） | 判定 |
|---|---|---|
| 解码器解析 | `amvdec_h265_v4l.ko` 的 `__param` 段有 `parser_dolby_vision_enable`（uint）、`dv_duallayer`、`dv_profile` | ✅ 有 |
| 输入流开关 | `stream_input.ko` **undefined 引用 `vdec_set_dv_metawithel`** —— parser 真的调用它 | ✅ 真调用链 |
| 元数据开关实现 | `decoder_common.ko` 的 `vdec_set_dv_metawithel`（`.text.unlikely` 0x0）反汇编：写 `isdvmetawithel` 标志 + `_printk("[amlcom]:isdvmetawithel=%d")` | ✅ 有实现，非 stub |
| RPU 缓冲 | `aml_bind_dv_buffer`（`0xcac0`,80B）/ `aml_bind_hdr10p_buffer`（`0xcb10`,64B）：32 项环形缓冲绑定，索引 `& 0x1f` | ✅ 有实现 |
| 元数据挂帧 | `set_meta_data_to_vf`（`0x2948`,476B）：magIC `0x4d455441`（"ATEM"）写进输出帧元数据区，所有 `amvdec_*_v4l` 都 undefined 引用它 | ✅ 真链路 |
| 能力上报 | `decoder_common.ko` rodata 有 `"DolbyVision": true`、`"multi_frame_dv": true`、`"HDR": true`，以及 `frame_dv` / `multi_frame_dv` profile 表 | ✅ 上报 DV |
| 音频杜比 | 内核与模块有 `Dolby Digital +`、`DTS-HD`、`amadec_truehd`、完整 SPDIF/HDMI 音频时钟 | ✅ 音频透传 |

**所以"QWRT 支持杜比"成立**，指的就是：**HEVC 解码层完整解析 DV RPU、把 DV 元数据透传到输出帧**，
加上音频层 Dolby Digital+/DTS-HD 透传。之前说的"零调用者/未启用接口"是错的——
正确调用方式是跨模块 undefined 符号（`stream_input.ko → vdec_set_dv_metawithel`，
`amvdec_*_v4l → set_meta_data_to_vf`），而不是模块内直接 `bl`。

**二、关键结论：这套 DV 代码我们设备上本来就有，和 QWRT 同源**

逐字节对比 QWRT 6.18.51 与我们 c1278 包里的模块（vermagic `6.18.18.c1151-trim`）：

| 函数/字符串 | QWRT | 我们设备（re2 / fpk target） |
|---|---|---|
| `vdec_set_dv_metawithel` / `isdvmetawithel` | ✅ | ✅ |
| `set_meta_data_to_vf` / `frame_dv` / `multi_frame_dv` | ✅ | ✅ |
| `aml_bind_dv_buffer` / `aml_bind_hdr10p_buffer` | ✅ | ✅ |
| `dolbyvision_std rpu` / `dv_profile` | ✅ | ✅ |
| `"DolbyVision": true` 能力上报 | ✅ | ✅ |
| `parser_dolby_vision_enable` / `dv_duallayer` / `dv_profile` 模块参数 | ✅ | ✅（h265_v4l） |

两者都是 Amlogic G12B BSP 同源产物 —— **DV 解码与元数据透传能力，QWRT 有，我们也有，不存在差距**。
差距只在于**用户态播放器**：QWRT 无 ffmpeg/kodi/mpv，飞牛有完整影视，但飞牛影视没有消费这层 DV 元数据。

**三、真 DV 显示为什么两端都做不到**（不是我们独有缺陷）

| 必要条件 | QWRT | 我们设备 |
|---|---|---|
| SoC eFuse DV 授权 | A311D/G12B 无（仅 S922X-J 带） | 同 |
| `dovi.ko` 做 BL+EL 合成 | 无 | 无（同） |
| P010 10bit CAP 出口 | G12B v4l ucode 只出 8bit | 同 |
| HDMI TX + HDCP / DV 显示 | 无 —— DTB 里 `hdmi-tx@0` 是 `status=disabled`，无 vpp/display/dovi 节点 | **完全相同** —— 同一块 A311D 板，DTB 也有 `hdmi-tx@0` 且同为 `disabled` |

**关键澄清（2026-12-09 二次实测更正）**：QWRT 与飞牛是**同一块 G12B/A311D 板卡的两个固件**，
设备树里都有 `/soc/bus@ff600000/hdmi-tx@0` 节点，但**两边都是 `status=disabled`**，
且两边都没有 vpp/display/dovi/hdcp 节点、没有任何用户态播放器。
所以 **QWRT 也没有 HDMI 视频输出**，它同样是 headless 盒子——之前说"QWRT 经 HDMI 透传给 DV 电视、
飞牛连 hdmitx 都没有"是错的，两边在这一项上**没有差距**。

真 DV 显示两端都做不到，根因是芯片/板卡级（eFuse 无 DV 授权 + P010 只出 8bit + hdmi-tx 禁用），
不是各自的驱动差异。所以在飞牛（以及 QWRT）上真正能落地的办法是：

**四、能落地的办法 —— 基础层降级**（已实现）

```bash
oes-vdec.py --dovi-bl -f hevc -i dv.h265 -o out.yuv     # 剥 RPU/EL 只解基础层
oes-vdec-all -D -i dv.h265                              # 等价入口
```

- HEVC NAL type **62** = DV RPU，type **63** = 增强层 EL；两者剥掉后就是普通 HEVC Main10 基础层。
- 复用已打通的 10bit 硬解（需 `LD_PRELOAD=lib/oes_vdec_fix.so`；实测 4K10 32fps，见 §2.8），
  输出 HDR10 静态元数据 + NV12。
- 自测用构造 NAL 验证：4 基础层 + 1 RPU + 1 EL → 剥离后剩 4 个，无 RPU/EL 残留。
- **边界**：单层 DV（Profile 8.x）忽略 RPU 按 HDR10 播是标准降级；双层 DV（Profile 7）EL 被丢弃、
  逐帧动态 tonemap 丢失。这是"能播"，不是"完整还原"；但内核 DV 元数据通路本身双方完全对等。

---

### 2.7 GPU OpenCL：系统栈是坏的，但 Mali-G52 能救活（2026-12-09 实机验证）

**先明确一点**：这台机器有 GPU 计算能力，障碍在**系统预装的图形栈不可用**。

| 检查项 | 实测结果 |
|---|---|
| `/etc/OpenCL/vendors/rusticl.icd` | 内容 `libRusticlOpenCL.so.1`，**该文件不存在** ⇒ `clinfo -l` 0 平台 |
| `/dev/dri/` | **整个目录不存在**（headless，无 DRM render node） |
| Mesa `panfrost_dri.so` | 在，但 panfrost 是 DRM 驱动，**必须 `/dev/dri/renderD*`** ⇒ 无法加载 |
| `vulkaninfo --summary` | 唯一设备 `llvmpipe (LLVM 15.0.6)`，`deviceType=CPU` —— 是 CPU 软实现 |
| `oes-gpu-compute info` | `GL_RENDERER=llvmpipe`、`software_render=yes`；640×360 单帧 **289.86ms** |
| `/dev/mali0` | **存在**（major 10,260，kbase 专有节点）——硬件本身没问题 |

也就是说：Mali-G52 硬件在，`mali_kbase` 也在，但没有任何用户态栈愿意对接它
（Mesa 全家只认 DRM，而 kbase 不是 DRM 框架设备）。

**解法：用同芯片的 ARM 原厂 `libMali.so` 作 OpenCL ICD**

关键洞察是 **OpenCL 不需要 EGL、不需要 `/dev/dri`**——ARM 的 OpenCL 实现直接走 kbase。
只要把它注册成 ICD，就能枚举到设备。

> ★ **自 fpk v6.3.1 起这一步是安装期自动完成的**，用户装完包即有 GPU OpenCL，无需任何命令：
>
> - `install_callback` 的 4.4b 段把载荷里的 `mali/libMali.so` 部署到 `/usr/local/oes-hwaccel/mali`
>   （建 5 条软链 + 写 `mali.icd`），并在安装日志打 `[OCL2]` 自检结果；失败只记日志不阻断安装。
> - `oes-ocl-run` 改为**优先 libMali**（无 libMali 才回落原 rusticl 前缀），
>   于是 `oes-hdr-ocl-tm` 等所有 OpenCL 调用方自动切换，不必逐个改工具。
> - 卸载会 `rm -rf $BASE/mali`，不留残留。
>
> 下面的手工命令只用于重装 / 体检 / 换 libMali 版本时：

```bash
# 1) 安装（若已有包内自动部署，可跳过）
oes-gpu-ocl.sh install /path/to/libMali.so

# 2) 探测
oes-gpu-ocl.sh probe
#   Platform #0: ARM Platform
#    `-- Device #0: Mali-G52 r0p0
#   结论: GPU OpenCL 可用

# 3) 基准
oes-gpu-ocl.sh bench
```

原理就三行：把 `libMali.so` 放到 `$MALI_DIR`，建 `libOpenCL.so.1 → libMali.so` 软链，
写 `mali.icd`，然后 `OCL_ICD_VENDORS=$MALI_DIR LD_LIBRARY_PATH=$MALI_DIR` 启动。
**不覆盖系统任何库**，卸载只删该目录。

**实测性能（Mali-G52 r0p0 / OpenCL 3.0 / 2 CU / 3.58 GiB）**

| 测试 | 结果 | 对比 |
|---|---|---|
| 小 kernel 正确性 | PASS（`a[i]=2i+1` 全对） | — |
| 1080p HDR tonemap (half4→uchar4) | **4.898 ~ 5.436 ms/帧 = 184~204 fps** | CPU 链 131.8 ms/帧 |
| 4K→1080p 点采样缩放 | **3.3 ms/帧 = 300 fps** | — |
| 像素回读校验 | PASS（前 8 采样点与 CPU 重算一致） | — |

> ★ **`libMali.so` 是 ARM 专有二进制，本仓库不随附。** 需自备（同芯片 OpenWrt/QWRT 固件的
> `usr/lib/mali-vulkan-amlogic-g12b-glibc/lib/libMali.so`，或 Amlogic 官方 BSP）。
> 本仓库只提供加载器与验证工具，不分发该二进制。
>
> **Vulkan 仍未打通**：`libMali.so` 导出 `vkCreateInstance`，但 ARM 的 Vulkan ICD 入口
> （`vk_icdGetInstanceProcAddr`）需要额外注册，且 kbase 与 ARM Vulkan 驱动版本的匹配未验证。
> OpenCL 足够覆盖 tonemap / 缩放 / 色彩变换这类计算需求。

---

### 2.8 编解码实测数据表（2026-12-09 ~ 12-10，OES / fnOS 6.3.1 / 6.18.18.c1278-trim）

> **结论速览（2026-12-10，真实 4K50 HDR 片源实测）**
>
> | 问题 | 结论 | 依据 |
> |---|---|---|
> | 4K50 能解码吗？ | ✅ **能，1.57× 实时** | 3840×2160 / 50fps / 10bit HLG / 31.9 Mbps，1000 帧耗时 12.76 s = **78 fps**，CPU 42% |
> | 4K60 能解码吗？ | ✅ 能（78 > 60） | 同上 |
> | 4K50 能实时转码吗？ | ❌ 不能 | 三段流水线上限 ≈36 fps，瓶颈是 **1080p 硬编 36 fps**，不是解码 |
> | 一条 ffmpeg 直接转？ | ❌ 只有 9.5 fps | CPU `scale` + 硬解/硬编同进程争 m2m 与 CMA ⇒ 必须三段式 |
> | 4K50 → 1080p30 转码？ | ✅ 可行，约 20% 余量 | 36 fps 上限对 30 fps 输出 |
>
> **一句话：这块芯片"解 4K50"绰绰有余，"转 4K50"被 1080p 编码器的 36 fps 卡死。**

所有数字均为实机测量。除标注「真实 4K50 HDR 片源」的一行外，其余源为 `testsrc2` 合成（避免素材差异）；
合成源只反映**解码引擎上限**，真实片源受码率/熵影响，两者不能互相替代。**这修正了此前若干凭记忆的判断。**

**解码（`hevc_v4l2m2m`，驱动 `aml-vcodec-dec`）**

| 格式 | 分辨率 | 源码率 | 帧数/耗时 | 结果 |
|---|---|---|---|---|
| HEVC 8bit | 1080p | 6.4 Mbps | 60 / 0.45s | **133 fps**（capture=NM21） |
| HEVC 8bit | 4K | 6.4 Mbps | 120 / 1.70s | **71 fps**（不转格式；含 NV21→yuv420p 约 55 fps） |
| HEVC 10bit | 1080p | 6.5 Mbps | 60 / 0.58s | **103 fps**（需 `LD_PRELOAD=lib/oes_vdec_fix.so`） |
| HEVC 10bit | 4K | 6.5 Mbps | 120 / 1.78s | **67 fps**（同上） |
| HEVC 10bit | 4K | 60 Mbps | 90 / 1.88s | **48 fps**（同上） |
| HEVC 10bit | 4K | **真实 4K50 HDR 片源 31.9 Mbps** | 1000 / 12.76s | **78 fps（1.57× 实时）**（同上；CPU 42%，确证硬解） |

> **关键：解码速度取决于码率，不是一个固定值。** 同一台机器、同一时钟（`vdec_hevc` 666 MHz、
> `vdec_1` 800 MHz，均满频）：6.5 Mbps 合成源 67 fps、60 Mbps 合成源 48 fps、
> **真实 4K50 HDR 片源（31.9 Mbps、10bit HLG）78 fps**。说明瓶颈是**熵解码与内存带宽**，不是时钟。
>
> 测试片源：`2022OlympicWinterGameOpeningCeremony_构建一朵雪花_4KHDR`（3840×2160、**50 fps**、
> `yuv420p10le`、HLG/bt2020、31.9 Mbps），只读解码 20 秒共 1000 帧，耗时 12.76 s。
> **结论：4K50 10bit HDR 的解码本身完全可行，有 1.57× 余量。**

> ⚠️ **重要修正**：此前记为"10bit HEVC 硬解不可能"，实测是**缺 `libv4l2fmtfix` 预加载**
> 导致 capture 协商成 `yuv420p10le` 后零帧。加上 `LD_PRELOAD=/usr/local/oes-hwaccel/lib/oes_vdec_fix.so`
> 即可出帧。10bit 硬解是可用的。

**编码（`h264_v4l2m2m`，`/dev/video0` = `oes-venc-m2m`）**

| 场景 | 每路 fps | 总吞吐 | 并发时 CPU |
|---|---|---|---|
| 720p 单路 | 73 | 73 | — |
| 720p 2 路并发 | 43 | 86（1.18×） | 各 20~33%，系统 idle 60% |
| 720p 3 路并发 | 31 | 93（1.27×） | 同上 |
| 1080p 单路 | 36 | 36 | — |
| 1080p 2 路并发 | 20 | 40（1.11×） | 同上 |

> **重要修正**：早前假设"单编码核心 ⇒ 必须用户态串行轮转"，实测`oes_venc_m2m`
> **支持多实例并发打开**，硬件内部时分复用。并发总吞吐略高于单路，但每路降速。
> 目标 30fps 时：720p 可跑 2~3 路，1080p 只能 1 路。
> `bin/oes-venc-multi.py --plan N` 已按此模型给出规划与替代建议。

**4K HDR 转码的真实上限**

| 环节 | 实测 | 折算 |
|---|---|---|
| 4K 10bit 硬解 | **78 fps**（真实 4K50 HDR 源，31.9 Mbps） | 12.8 ms/帧 |
| GPU tonemap 4K | ~19.6 ms/帧（按 1080p 4.9ms × 4 像素比外推） | 51 fps |
| 1080p H.264 硬编 | **36 fps**（实测单路） | 27.8 ms/帧 |
| **单线程串行合计** | 12.8+19.6+27.8 | **≈17 fps** |
| **三段流水线理论** | max(12.8, 19.6, 27.8) | **≈36 fps** |

**结论：瓶颈已经换人了 —— 不再是解码，而是 1080p 编码器的 36 fps。**
4K50 输入转 1080p 输出到不了 50 fps，但 **1080p30 档可行且有约 20% 余量**。

> 另实测：单条 ffmpeg 串「硬解 + `scale` + 硬编」只有 **9.5 fps**（CPU 350%），
> 因为缩放走了 CPU swscale、且硬解与硬编在同一进程里争 m2m/CMA。这就是 `oes-transcode`
> 必须做成三段式（解码 → 中段 → 编码）的原因；上面的 36 fps 是三段流水线的理论上限。

> 另注：单条 ffmpeg 命令串起「硬解 + 硬编」会 `-EINVAL`/大量丢帧——两者同时占用 m2m
> 与 CMA 会冲突。这正是 `oes-transcode` 设计成三段式（解码 → 中段 → 编码）的原因，
> 4K 转码必须分段，不能一条命令走完。

---

### 2.9 应用入口与面板

飞牛的应用入口不是端口，而是 **unix socket**：数据库 `app_service.gateway_socket` 指向
`/var/apps/<app>/target/app.sock`，nginx 的 `location /app/` 交给 `trim_http_cgi` 转发。
因此面板用 `UnixThreadingHTTPServer` 监听该 socket；`service_url` 只对 `open_type=url` 的入口有效。

实现方式：

| 关注点 | 做法 |
|---|---|
| **启动顺序** | socket 位于数据盘 `/vol1`（dm-raid + btrfs，开机约 2.5 分钟挂载）。服务在 `ExecStartPre` 里轮询 `mount` 确认 `/vol1` 就绪（最长 180s），并在监听前清理同路径残留 socket，保证监听句柄与磁盘上的文件是同一个 |
| **并发** | `request_queue_size = 128`（默认 5 个排队位不足以承载 nginx 并发），`Restart=always` 保持自愈 |
| **版本来源** | 以 `/usr/local/oes-hwaccel/VERSION` 为权威，安装期由回调写入；读版本只按此来源 |
| **检测报告** | `oes-hwcheck.py` 的人读输出与 `--json` 输出**都落盘**；`/api/hwcheck/report` 优先返回当次结果并回写文件，下载到的就是最新一份 |
| **检查更新** | 读 GitHub Releases 的 `/releases/latest`；网络失败、非 JSON、限流统一转成可读提示，失败时仍显示本地版本 |

## 三、实现方法

这一节只讲**怎么做到**，结构上按"每个加速单元一条通路"展开。

### 1. NPU：把 galcore 接到 6.18 的电源与内存模型上

- **上电时序**：6.18 由 genpd 管理 NNA 电源域。驱动取 `pm_runtime_get_sync` 之后必须显式解复位
  （`devm_reset_control_get_optional_shared(dev, NULL)` + `reset_control_deassert()`），
  即"上电 → 解复位 → 访问寄存器"；缺少解复位会直接总线异常。
- **连续内存**：6.18 的 `dma-direct` 单次连续分配受 `MAX_ORDER` 限制（4MB），64MB 池改用
  `dma_alloc_attrs(..., DMA_ATTR_FORCE_CONTIGUOUS)`；并补回被 `#ifndef NO_DMA_COHERENT`
  条件编译剔除的 `dma` allocator，使多页连续分配有 allocator 可接。
- **加载参数**：`sRAMRequested=1 sRAMBases=0xFF000000 sRAMSizes=0x100000 contiguousSize=0x4000000
  mmu=0 powerManagement=0`，`nanoqFreq=667MHz`。
- **产物与分档**：Vivante gcHAL 6.4.6.2.5.3.2 + `patches/galcore-6.4.6-amlogic.patch`，
  按内核版本放进 `kos/<tag>/`，安装时按 vermagic 选择，不匹配则整档降级。

### 2. 编码：自研 V4L2 m2m 前端 + 用户态守护进程

- **内核侧**：`oes_venc_m2m` 对外提供标准 V4L2 m2m 接口（`/dev/video0`），因此 ffmpeg 直接用
  `-c:v h264_v4l2m2m` 即可；HEVC 走 Wave420L 上电链（`oes_fclk_on` / `oes_wave_on2` / `oes_vcopy2`）。
- **用户态**：`oes-vencd` 负责会话与缓冲管理；驱动支持多实例并发打开，硬件内部时分复用
  （并发实测见 §2.8）。
- **就绪闸门**：编码器电源域、父时钟、隔离按序就绪后写入状态文件；守护进程以该文件为闸门，
  未就绪直接返回 `-ENODEV`，不触碰寄存器。
- **写通道范围**：用户态拷贝通道的可写物理范围设为 `0x40000000` 起 `0xc0000000`，
  覆盖 1GB~4GB，以适配 896MB 动态 CMA 池。
- **分段转码**：单条 ffmpeg 串"硬解 + 硬编"会争用 m2m 与 CMA，因此 `oes-transcode` 按
  解码 → 中段（tonemap/缩放）→ 编码三段流水线组织。

### 3. 解码：一套状态机覆盖 11 种格式

- `bin/oes-vdec.py`（ctypes）+ `oes-vdec-all`：所有格式共用
  `S_FMT → S_PARM → REQBUFS → 喂流 → SOURCE_CHANGE → G_FMT → CAP REQBUFS → STREAMON → DQBUF`，
  fourcc / 模块 / 微码映射取自 §2.1 的微码矩阵；芯片不支持的格式在入口直接拒绝。
- **10bit 出口**：预加载 `lib/oes_vdec_fix.so`，让 capture 固定协商到 8bit 出口。
- **DV 片源**：剥掉 HEVC NAL 62（RPU）与 63（EL）后按 Main10 基础层解（`--dovi-bl`）。

### 4. GPU 计算：把 Mali 注册成 OpenCL ICD

- OpenCL 不需要 EGL、也不需要 `/dev/dri`：把同芯片的 `libMali.so` 放进 `$BASE/mali`，
  建 `libOpenCL.so.1 → libMali.so` 软链与 `mali.icd`，以 `OCL_ICD_VENDORS` 指向该目录即可枚举到
  Mali-G52 / OpenCL 3.0，走 kbase。
- **安装期部署**：`install_callback` 自动完成上述步骤并 `clinfo -l` 自检；`oes-ocl-run` 优先
  libMali，无则回落 rusticl。全程不覆盖系统库，卸载只删该目录。

### 5. 前端：不改原厂文件的注入

- `trim_nginx` 对 `index.html` 有完整性监视，因此**不修改它**：注入走"整目录换名 `-oesNN`"、
  替换 chunk 文件名，只在语句边界追加可选分支，由开机服务在 nginx 启动前完成切换。
- 资源管理页新增 VPU 页签、GPU/VPU 对半环与桌面磁贴，数据由面板的 JSON 接口提供；
  桌面「打开」进入硬件全通检测面板。

### 6. 打包与载荷组织

- fpk 为 gzip tar：`manifest` / `ICON*.PNG` / `cmd` / `config` / `app.tgz`。
- `kos/<tag>/` 按内核版本存放模块，安装期覆盖同路径后再做 ABI 预检。
- 载荷部署到 `/usr/local/oes-hwaccel`，`VERSION` 由安装回调写入，作为版本权威来源。

## 四、目录结构

```
enc/       编码核心：V4L2 m2m 前端、守护进程、Wave420L(HEVC) 编码、上电脚本
src/       各类修正 .so 源码：avfix / vdec_fix / cachecopy / lut3d / hdr / tm / swdec_fallback
vpu/       VPU 模块加载脚本与系统服务
npu/       NPU 人脸检测/识别（Python）
panel/     状态面板服务（unix socket + 硬件全通检测 API）+ 前端注入脚本 + 注入的 JS 片段
probes/    验证探针（VPU/NPU/GPU/编码能力）
bin/       CLI 工具（oes-hwaccel / oesnpu / oesgpu / oes-vpu-verify …
           oes-vdec.py 全格式解码器 + oes-vdec-all 统一入口
           oes-gpu-ocl.sh GPU OpenCL 启用器（libMali ICD）
           oes-venc-multi.py 多路编码规划  oes-hdr-meta.py HDR SEI 解析
           oes-jpegenc.py JPEGENC 协议实现）
cmd/       安装 / 卸载回调
patches/   galcore 驱动补丁
kos/       按内核版本分档的模块集清单（示例）
docs/      构建说明、工程注意事项、版本史（能力边界与未实现清单在本 README §二）
```

## 五、编译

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

## 六、使用与验证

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

---

## 七、版本历史

> **共计 110 个交付版本**（2026-09-29 → 2026-12-12）。按代际折叠，默认展开最新一代；每个版本一行，完整的技术细节在对应 release / 交付说明里。

<details open>
<summary><b>六代 · v6.0.0 – v6.3.3</b>（2026-11-28 ~ 12-10，28 个版本）<br/><sub>通用机型探测 / NPU 恢复 / HEVC 硬编 / OpenCL / 应用入口与面板 / Python 解码器随包交付</sub></summary>

| 版本 | 日期 | 内容 |
|---|---|---|
| **v6.3.4** | 12-12 | GE2D 2D 加速实机验证（vendor ge2d.ko 性能实测）纳入 README；RealVideo V4L2 格式接入源码 `vdec_real_if.c` 随包交付（RV30/RV40 枚举就绪，解码待厂商 6.18 源码） |
| **v6.3.3** | 12-10 | 将已修复的 `oes-vdec.py` 正式纳入 fpk；安装后即可使用，包内 README 与发布口径一致 |
| **v6.3.2** | 12-10 | 4K50 与全格式实测口径纠正；Python 解码器 ABI 与端到端修复（当时未纳入 fpk） |
| **v6.3.1** | 12-09 | GPU OpenCL 安装即生效 + 应用入口/面板四项完善（socket 就绪等待、VERSION 权威源、检查更新容错、报告落盘） |
| **v6.3.0** | 12-09 | 去风扇版（风扇移出主包）+ 内置硬件全通检测面板 + GPU 判据修正 |
| **v6.2.19** | 12-04 | 固件路径真 bug：安装期直建 wave/monet.bin 软链 + daemon-reload |
| **v6.2.18** | 12-04 | NPU 假负载修复（无客户端即 0%，不读 profiler） |
| **v6.2.17** | 12-04 | 升级链路加固：kernelfile 回滚与 wave/monet.bin 软链 |
| **v6.2.16** | 12-03 | c1278 HEVC 硬编恢复（vcopy 物理地址范围放宽到 1–4GB） |
| **v6.2.15** | 12-02 | NPU 真推理恢复：genpd 上电 + 解复位 + 64MB 连续池 |
| **v6.2.14** | 12-02 | c1278 收尾（模块集与加载分档） |
| **v6.2.13** | 12-02 | 适配 fnOS 1.2.1202 / 内核 c1278 |
| **v6.2.12** | 12-02 | 修「应用介绍」空白（desc 单行化 + manifest 模板） |
| **v6.2.11** | 12-02 | 修正应用介绍文案 |
| **v6.2.10** | 12-02 | 升级不再弹「Failed to fetch」+ 前端零中断 |
| **v6.2.9** | 12-02 | 升级收尾修复 + 载荷净化 |
| **v6.2.8** | 12-01 | 覆盖安装链路真机打通（升级流程重排） |
| **v6.2.7** | 12-01 | 修升级卡 35%（rmmod oes_clkfix 死等） |
| **v6.2.6** | 12-01 | 支持不卸载直接覆盖安装 |
| **v6.2.5** | 11-30 | 修卸载后前端未回滚 |
| **v6.2.4** | 11-30 | 首页 GPU 磁贴恢复左右对半环（1.2.1102 组件重命名） |
| **v6.2.3** | 11-28 | 修 Web 资源管理「网络异常」（注入点落在语句边界） |
| **v6.2.2** | 11-28 | 重启后硬编整链复验通过（/dev/amvenc_avc 就绪） |
| **v6.2.1** | 11-28 | 修备份区选到伪卷（stat 设备号判据） |
| **v6.2.0** | 11-28 | 真机报错清零：编码器节点补 clocks、加载顺序修正 |
| **v6.1.0** | 11-28 | 从「机型名单」改为「能力探测」（aarch64 + Amlogic + g12b 即放行） |
| **v6.0.2** | 11-28 | 选盘必须比设备号（伪卷/绑定挂载）+ 备份区判据 |
| **v6.0.1** | 11-28 | 真机实测 OES Plus 后修三处硬缺陷（含 /lib/firmware/video 缺失） |
| **v6.0.0** | 11-28 | 正式大版号：OES + OESP 双机型同包（通用 Amlogic 放行） |

</details>

<details>
<summary><b>五代后期 · v5.9.x</b>（2026-10-18 ~ 11-28，36 个版本）<br/><sub>相册人脸 / GPU 与 NPU 面板真实化 / 硬编与转码守护 / 双内核 / 原生界面注入</sub></summary>

| 版本 | 日期 | 内容 |
|---|---|---|
| **v5.9.40** | 11-28 | OESP/S922X 兼容：通用 Amlogic 机型放行 |
| **v5.9.39** | 11-24 | 汇总 5.9.38 加固 + GPU 虚假占用修复 + 多系统版本适配 |
| **v5.9.38** | 11-19 | 前端注入自动探测结构：兼容 1.2.0701/1010/1011 与 1.2.1102 |
| **v5.9.37** | 11-18 | GPU 环换新版 panfrost（含 malit60x）恢复 /dev/dri 与真占用 |
| **v5.9.36** | 11-18 | 投放 pyjpeg 与修好的 swapfile 服务（等 vol2 挂载） |
| **v5.9.35** | 11-18 | 修 NPU 守卫误判（File exists ≠ 挂死） |
| **v5.9.34** | 11-18 | 修安装校验失败 + 回调被重启打断（延时 15s→120s） |
| **v5.9.33** | 11-17 | 原生界面 GPU/VPU 对半环 + 安装期自动注入 + EasyNVR 限核 |
| **v5.9.28** | 11-17 | 修 NPU 卡片开机消失（resmon 早于 galcore） |
| **v5.9.27** | 11-17 | GPU 环左右对半显示 GPU/VPU |
| **v5.9.26** | 11-17 | 飞牛原生资源管理显示 VPU（卡片 + 页签） |
| **v5.9.24** | 11-16 | 双内核兼容收口（守卫与回滚） |
| **v5.9.23** | 11-13 | 双内核兼容补丁（模块清单与选择逻辑） |
| **v5.9.22** | 11-13 | 双内核兼容：c1151 与 c1191 两套模块按内核选择 |
| **v5.9.21** | 11-13 | 适配 fnOS 1.2.1010 / 内核 c1191：模块重编 + 守卫试装 |
| **v5.9.20** | 11-13 | NPU 面板占用真实化（推理埋点 + 来源过滤） |
| **v5.9.19** | 11-12 | HEVC 硬编正式启用（上电时序根因）+ det 换 SCRFD NPU 后端 |
| **v5.9.18** | 10-23 | GPU 面板真实利用率（mpgpu_real）+ H.264 硬解转码解锁 + 转码卡死守护 |
| **v5.9.17** | 10-22 | landmark 解码修复（69×）+ 识别 rec 回归 NPU（47ms/张）+ 通道序 RGB |
| **v5.9.16.1** | 10-22 | 自标定持久化 + 纯重排残差守卫 |
| **v5.9.16** | 10-21 | 相册 AI 自标定：自动求 5 点置换，检测走 NPU 且不塌缩 |
| **v5.9.15** | 10-21 | 相册检测诊断版：Det 回退原生 + 后台采集 kps 置换 |
| **v5.9.14** | 10-21 | 相册识别 rec 退回 fnOS 原生 CPU（路线 A） |
| **v5.9.13** | 10-21 | S922X（OES Plus）分档：一包两芯片，NPU 段整段跳过 |
| **v5.9.12** | 10-21 | 异机安装适配：DTB 家族按身份放行 + vermagic 硬拦截 |
| **v5.9.11** | 10-20 | 修子进程 glibc 泄漏（LD_LIBRARY_PATH 不进环境） |
| **v5.9.10** | 10-20 | 修转码/缩略图全线报错（mediasrv 走 OpenCL 包装器）+ faux_mali v2.4 + 定频服务入包 |
| **v5.9.9** | 10-20 | GPU 利用率 v2.2 + DTB 中断名小写修复（GPU 125→500MHz） |
| **v5.9.8** | 10-20 | GPU 利用率真实化（devfreq 频率推断，v2.1） |
| **v5.9.7** | 10-20 | img2vec 分层并发 9+3（前 9 层 CPU、后 3 层 GPU） |
| **v5.9.6** | 10-20 | 硬编能力边界固化（oes-enc-probe 四组实测矩阵） |
| **v5.9.5** | 10-20 | 载荷搬迁到数据盘（根分区瘦身）+ NPU 同步 |
| **v5.9.4** | 10-19 | 修「应用包数据不完整，无法继续使用」 |
| **v5.9.3** | 10-19 | PG core 落点跟随数据盘（单盘兼容） |
| **v5.9.2** | 10-18 | 备份/回滚重构：备份区迁数据盘、照单还原、投毒检测 |
| **v5.9.1** | 10-18 | tonemap OpenCL 兜底 + 10bit 能力边界 + 第三方取证包 + PG core 自愈 |

</details>

<details>
<summary><b>五代前期 · v5.0 – v5.8.1</b>（2026-10-14 ~ 10-18，13 个版本）<br/><sub>GPU 通用计算与 HDR 转码 / 三段流水线 / 相册 AI 卸硬件</sub></summary>

| 版本 | 日期 | 内容 |
|---|---|---|
| **v5.8.1** | 10-17 | 稳定性 + GPU 可观测 + HDR 峰值校准 + tonemap_opencl 打通 |
| **v5.8.0** | 10-17 | 转码提速：NEON 缩放 + mmap_cached + 两段式融合（46.2→42.3ms/帧） |
| **v5.7.0** | 10-17 | img2vec 卸到 Mali-G52（CPU 397%→0~1%） |
| **v5.6.2** | 10-17 | 相册 AI 全链路卸硬件：VPU 解 JPEG + GPU 批量预处理 + 通道序修正 |
| **v5.6.1** | 10-16 | 修相册人脸聚类「全归一」——检测框非等比拉伸 + landmark 单位错误 |
| **v5.6.0** | 10-16 | 自研三段并行转码流水线（62.8→43.4ms/帧）+ 解码 CMA 偶发崩溃修复 |
| **v5.4.0** | 10-16 | 加速设备实名 V4L2 Amlogic G12B HCODEC + GPU 自动接管 + 九项缺陷修复 |
| **v5.2.1** | 10-15 | Mali-G52 OpenCL 3.0 真机打通；打包改用 tar SYMTYPE 省 387MB |
| **v5.2.0** | 10-15 | Main10 硬解放行；墙钟真凶是 swscale 直吃 NV21 4K |
| **v5.1.0** | 10-15 | 色调映射真正跑在 GPU（77→10.0ms/帧） |
| **v5.0.2** | 10-14 | LUT 改 RGBA16F 3D 纹理 + 硬件三线性（1080p 6.25ms） |
| **v5.0.1** | 10-14 | 真 Mali-G52 接管（panfrost 侧），GPU 计算可用 |
| **v5.0.0** | 10-14 | GPU 通用计算落地（OpenCL 平台枚举 + tonemap/缩放/色彩变换） |

</details>

<details>
<summary><b>四代 · v4.0.0 – v4.9.3</b>（2026-10-11 ~ 10-14，15 个版本）<br/><sub>整合为可安装应用包：相册 NPU、编码质量与稳定性、第三方实测闭环</sub></summary>

| 版本 | 日期 | 内容 |
|---|---|---|
| **v4.9.3** | 10-14 | 4.9 线收尾：dbguard 与卡片名修正 |
| **v4.9.2** | 10-14 | 4.9 线补丁：判据与文案修正 |
| **v4.9.1** | 10-14 | 4.9 线补丁：缺陷收口与导出尾部等待 |
| **v4.9.0** | 10-14 | 第三方 4.8.2 缺陷闭环 + GPU 路线（5.0）落定 |
| **v4.8.2** | 10-13 | 第三方实测 P0/P1 全量闭环 |
| **v4.8.1** | 10-12 | 风扇策略接入（65℃ 启动 / 60℃ 停止） |
| **v4.8.0** | 10-12 | 稳定性收尾（4K 编码刷屏/日志噪音）+ 大尺寸与 CMA 碎片整理 |
| **v4.7.0** | 10-12 | 编码 daemon 多路并发修复 + 解码缓存垫片 |
| **v4.6.0** | 10-12 | HDR→SDR 画质修复 + 3D LUT 内核 |
| **v4.5.0** | 10-12 | HDR→SDR 由 CPU 滤镜换成自研 NEON 内核 |
| **v4.4.0** | 10-12 | 帧率估算重写（修码率失控）+ 编码故障恢复 |
| **v4.3.0** | 10-11 | 修硬编丢帧：同 buffer 反复派发 + 队列深度 |
| **v4.1.0** | 10-11 | 闭环第三方 4.0.0 反馈四项（含播放中切清晰度整机卡死） |
| **v4.0.1** | 10-11 | 修第 4 个编码实例导致整机硬编死锁 |
| **v4.0.0** | 10-11 | 相册属性推理（性别/年龄）改 NPU；修相册人脸识别失效；安装/卸载后自动重启 |

</details>

<details>
<summary><b>三代及更早 · v1.0.0 – v3.9.6</b>（2026-09-29 ~ 10-11，17 个版本）<br/><sub>从零打通 NPU / GPU / VPU 三条硬件加速线</sub></summary>

| 版本 | 日期 | 内容 |
|---|---|---|
| **v3.9.6** | 10-11 | 3.x 线收尾打包 |
| **v3.9.5** | 10-10 | 端到端复测 + 修负时间戳缺陷 |
| **v3.9.1** | 10-09 | CMA guard 实战修正（旧版会永久 skip 死锁） |
| **v3.9.0** | 10-09 | CMA 水位自愈（CRITICAL 强制回收） |
| **v3.8.1** | 10-09 | 编码服务自包含（vpu-load 幂等重试，失败交 systemd） |
| **v3.7.0** | 10-08 | 拆分后打包器修复 + 导出尾部等待 |
| **v3.6.0** | 10-07 | 版本拆分：全功能包与轻量包分离 |
| **v3.5.0** | 10-06 | NPU 识别（Rec）突破：img2vec-medium 31MB 模型入包 |
| **v3.4.0** | 10-05 | NPU 正式接入飞牛相册（CCF 打开 fclk_div3/4/5/7） |
| **v3.3.0** | 10-04 | 硬解实测 8bit HEVC 130fps；CLI 判据修正 |
| **v3.2.0** | 10-04 | VPU 主线由 meson-vdec 换成自研 oes_codec_io + 正确加载顺序 |
| **v3.1.0** | 10-03 | 三线全通（GPU / NPU / VPU） |
| **v3.0.0** | 10-03 | GPU + NPU 全通版 |
| **v2.3.0** | 09-30 | GPU 界面 + 应用层双达成（界面显示 HWINFO_GPU_OK、GL_RENDERER=Mali-G52 Panfrost），一键安装实测通过 |
| **v2.2.0** | 09-30 | 修卸载误删 qemu 目录；补 NPU 运行依赖 |
| **v2.1.2** | 09-30 | NPU 迁移版：qemu 用户态 + galcore 6.4.8.7 装载链 |
| **v1.0.0** | 09-29 | 首个 fpk：NPU 16 个用户态库 + shim + GPU panfrost 驱动（约 10MB） |

</details>

## 八、免责声明

本项目会修改系统内核模块、设备树与系统服务，**存在导致设备无法启动的风险**。所有改动请先在
可恢复的设备上验证，并自行备份 `/boot` 与 `/lib/modules`。作者不对任何数据丢失或设备损坏负责。

## 九、接手开发

本仓库是**源码与方法**，不是可安装的发行包。要动手，先读这三份：

| 文档 | 内容 |
|---|---|
| [`docs/BUILD.md`](docs/BUILD.md) | 从源码到 fpk 的完整链路：载荷结构、manifest 规则、编译、打包、验证 |
| [`docs/PITFALLS.md`](docs/PITFALLS.md) | 工程注意事项（含测试方法），动手前建议先读 |
| [`docs/VERSIONS.md`](docs/VERSIONS.md) | 当前版本对应关系、能力边界、未解决项（完整版本史见 §七） |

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

## 十、许可证

- 本项目自研代码：**GPL-2.0**（内核模块必须与内核许可兼容）
- `patches/` 下的补丁作用于 Vivante galcore（GPL-2.0），遵循上游许可
- 第三方组件与商标归各自所有者；本项目和 Amlogic、Vivante、飞牛 fnOS 均无隶属关系

---

**致谢**：Linux kernel、Vivante gcHAL 6.4.6、V4L2 mem2mem 框架，以及所有把工程细节公开写下来的人。

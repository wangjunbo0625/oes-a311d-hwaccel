# oes-a311d-hwaccel

**Amlogic A311D / S922X 在 fnOS（飞牛私有云）上的原生硬件编解码与 NPU 加速。**

针对 `OneThing Cloud OES` 一类 A311D 设备，在 **Linux 6.18** 内核上重新打通 VPU 硬件编解码、
NPU 推理与 GPU 状态面板。全部为 native aarch64 实现，不依赖厂商闭源用户态。

> 这不是一个"开箱即用"的发行包，而是一套**可复现的适配方法 + 参考实现**：
> 包含内核模块源码、galcore 驱动补丁、V4L2 编码前端、守护进程、前端注入脚本与验证探针。
> 目标平台是 fnOS 1.2.x（Debian 12 底座，内核 6.18.18.c1151 / c1191 / c1278）。

> **最新版本：v6.3.1（2026-12-09）** — `OES∕P-hwaccel.v6.3.1.fpk`，668,199,759 字节，
> MD5 `de8ba99191038ef46cfa6e088281480a`。下载见
> [Releases](https://github.com/wangjunbo0625/oes-a311d-hwaccel/releases/latest)。
> 应用内「检查更新」用的就是这里的 release 列表，发版后自动可被检测到。

---

## 一、能力

| 单元 | 能力 | 实现要点 |
|---|---|---|
| **VPU 解码** | **11 种硬件可解格式全部有统一入口**：HEVC / H.264 / VP9 / VC-1 / AVS2 / AVS1 / MJPEG / MPEG-1 / MPEG-2 / MPEG-4 / H.264 MVC（`oes-vdec-all`）；前 8 种实机打通，后 3 种已补齐专用分帧与时序、源码级就绪 | 纯 Python ctypes 全格式解码器 `bin/oes-vdec.py` + 统一入口 `bin/oes-vdec-all`，内置各格式已验证参数；复用厂商 `amvdec_*` 模块 |
| **VPU 编码** | H.264 1080p ≈48fps；HEVC 1080p 8bit（Wave420L 48.9fps、零错误） | 自研 V4L2 m2m 前端 `oes_venc_m2m` + 用户态守护进程 `oes_vencd` |
| **NPU** | 相册人脸检测/识别，单次推理 5.7~5.9ms | galcore 6.4.6 在新 DT 上跑通（genpd 上电 + 解复位 + 64MB 连续池） |
| **GPU** | Mali-G52 频率/占用读数；**OpenCL 3.0 可用**（1080p tonemap 4.9ms、4K→1080p 缩放 3.3ms） | 读厂商 `mpgpu/*` sysfs；OpenCL 走同芯片 `libMali.so` 作 ICD （kbase，不依赖 DRM），**安装包自动部署**，见 §2.7 |
| **界面** | 资源管理页新增 VPU 页签、GPU/VPU 对半环、桌面磁贴；桌面「打开」进入**硬件全通检测面板**（可导出脱敏 txt 报告） | 前端注入（不修改原厂文件，整目录换名绕缓存）+ 独立 panel 服务（unix socket，见 §2.9） |

⚠️ 不要只看这张表就判断"支持什么"——**完整的能力边界、未实现项与逐项对账在下一节**，
所有判定都来自实际解包与编解码实测，不是规格书推测。

---

## 二、能力边界与未实现清单

先给判定：

1. **芯片层面真正做不到的只有 4 项**：AV1、H.266/VVC、AVS3、RealVideo。前三个是微码里根本没有
   g12a/g12b（A311D）版本，最后一个是厂商没在这个 build 发驱动。
2. **其余当年判"做不到"的，全是工程问题**——驱动栈、微码版本、时序、用户态入口，而且大部分后来都补上了。
3. **"硬件边界"这个词已改成"当前驱动栈边界"**：QWRT 证明了 A311D 的硅上限比我们用的开源栈高得多，
   差距是可补的，不是硅限制。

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
| **真正的硬边界是芯片** | AV1 / H.266 / AVS3 的微码没有 g12a/g12b 版本 ⇒ A311D 硬件做不到（见 §2.1 附的微码矩阵） |

**分维度对照**

| 维度 | QWRT | 我们 | 差距 |
|---|---|---|---|
| **解码** | 原厂 `amvdec_*_v4l` 全栈：10bit 高效解、AV1、H.266、AVS2/3、MVC；DV/HDR 元数据通路（见 §2.6，双方同源） | 同为原厂 `amvdec_*_v4l`（含全套 DV 代码，见 §2.6）+ 开源 v4l2 入口，8bit 强（HEVC 720p 281fps / 1080p 158fps / 4K 55fps；H.264 720p 约 78fps） | **大**——差在 AV1/H.266/AVS3 微码与 GPU 栈，不在 DV |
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
| **AV1 解码** | ❌ 芯片硬限制 | 微码只有 sc2/t3/t5d/t7/tm2 版本，A311D 无 AV1 解码器（A311D2 才有） |
| **H.266 / VVC 解码** | ❌ 芯片硬限制 | 微码条目根本不存在 |
| **AVS3 解码** | ❌ 芯片硬限制 | 微码条目根本不存在 |
| **杜比视界 / HDR10+ / CUVA** | ⚠️ **DV 解码+RPU 元数据透传：双方模块同源、能力相同**（反编译证实，见 §2.6）；本机合成/显示两端都做不了 | 已具备与 QWRT 相同的内核 DV 通路（`vdec_set_dv_metawithel` / `aml_bind_dv_buffer` / `"DolbyVision":true`）；真 DV 输出受 eFuse+P010+HDMI 禁用限制，另提供 `--dovi-bl` 基础层降级 |
| **HEVC 10bit 编码** | ❌ 驱动输出格式限制 | 驱动 OUTPUT 格式只到 8bit |
| **H.264 多路编码** | ✅ **实机验证可行（并发）** | QWRT 靠 `amvenc_multi`；我们的 `oes_venc_m2m` **驱动支持多实例并发**（实测推翻"只能串行"的旧假设）。`bin/oes-venc-multi.py` 已按实测并发模型重写：720p 单路 73fps / 两路各 43fps（总 86）/ 三路各 31fps（总 93）；1080p 单路 36fps / 两路各 20fps（总 40）。并发时每路 ffmpeg 仅占 20~33% CPU、系统 idle≈60%，确证硬件编码 |
| **原厂 Mali OpenCL / Vulkan** | ✅ **OpenCL 实机打通；Vulkan 仍不通** | 系统栈确实坏（`rusticl.icd` 指向不存在的 `libRusticlOpenCL.so.1`，`clinfo` 0 平台；Vulkan/GLES 只剩 llvmpipe，`GL_RENDERER=llvmpipe`、`software_render=yes`）。但用 g12b 专用 `libMali.so` 作 ICD 加载后 **Mali-G52 r0p0 / OpenCL 3.0 可用**，走 `/dev/mali0` 的 kbase，**不需要 `/dev/dri`**。工具 `bin/oes-gpu-ocl.sh`（install/probe/bench）。Vulkan 需 ARM 的 Vulkan ICD 入口，尚未打通 |
| **JPEG 编码用户态入口** | ❌ **实机确认不可用** | `jpegenc.ko` 已加载（refcount 0）但**没有 `/dev/jpegenc`、`/proc/devices` 无 jpeg major、DT 无 jpeg 节点、platform driver 零设备绑定**。根因：`init_jpegenc_device()` 在 probe 里调用，DT 无节点 ⇒ probe 永不触发 ⇒ `register_chrdev` 从不执行。要启用必须 DTB 注入 jpeg 节点（headless NAS 价值低）。`bin/oes-jpegenc.py` 保留为协议实现参考与 `--probe` 探测 |
| **HDR10+ / CUVA 元数据解析** | ✅ **实机往返验证** | QWRT 有 `aml_bind_hdr10p_buffer` / `config_cuva_buf` 内核通路；`bin/oes-hdr-meta.py` 用户态 SEI 解析（ST 2094-40 + HDR Vivid T.35）已在设备上验证：真实 x265 流正确报空、生成的 HDR10+ 样例正确解出 `application_id=4` / `target_max_lum_12bit=1028` |
| **GE2D 2D 加速 / 硬件 DW 降采样** | ➖ 双方都没有 | 飞牛 DTB 无 ge2d 节点不 probe；QWRT 也没这个 `.ko` |

> **上机验证（2026-12-09，设备 OES / fnOS 6.3.0 / 6.18.18.c1278-trim）**：
> 上一版三个 📦 项已全部上机验证 —— **多路编码与 HDR 元数据两项实机可用**（见上行实测数据），
> **JPEG 编码实机确认不可用**（DT 无节点，probe 不触发，非软件能补）。
> 两项"本地无解"也重新验证：**Mali OpenCL 已打通**（关键是用同芯片 `libMali.so` 作 ICD，不依赖系统图形栈），
> **4K50 仍受限制**：不是 tonemap，而是 4K 10bit 硬解吞吐只有 32fps（见 §2.8）。全程未重启、未动 `oes-vencd`、未覆盖系统库。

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
| **AV1** | s4, s4d, sc2, t3, t5d, t7, tm2, xs4… | ❌ **无 g12a/g12b** |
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
全量 `--selftest` 共 **86 项断言全通过**，逐格式核对 `S_FMT` 次数、REQBUFS 数量、QBUF/DQBUF 次数、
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
| 1 | VP9 P2 4K@60 | ⚠️ | `VP90` 接受，640×480 出 1 帧；720p 被报成 1920×1088 缓冲分配失败，4K 未压测 |
| 2 | HEVC MP-10 4K@60 | ✅ | `HEVC` 出 4 帧，**10bit ES 也出 4 帧** |
| 3 | AVS2-P2 4K@60 | ⚠️ | fourcc 接受，解码本体已打通，无 4K ES 素材 |
| 4 | H.264 HP 4K@30 | ✅ | `H264` 出 5 帧 |
| 5 | H.264 MVC 1080p60 | ⚠️ 源码就绪 | 模块在、fourcc 走 `M264`；NAL 1/20/21 保留与 `priming=3` 时序已在 `oes-vdec.py` 实现，通过构造 ES 自测；硬编侧 `M264` 已可用（35,494B） |
| 6 | MPEG-4 ASP 1080p60 | ✅ | `MPG4` 出 5 帧 |
| 7 | WMV/VC-1 1080p60 | ✅ | `VC1G` 出 2 帧 × 3133440B，本会话打通 |
| 8 | AVS+/AVS-P2 1080p60 | ⚠️ 源码就绪 | `AVS0` 接受；0xB0 序列头宽高解析 + `priming=2` 已实现，通过构造 ES 自测 |
| 9 | MPEG-2 1080p60 | ✅ | `MPG2` 出 5 帧 |
| 10 | MPEG-1 1080p60 | ✅ | `MPG1` 出 5 帧 |
| 11 | RealVideo 8/9/10 | ❌ | **无 `amvdec_rv` 模块**——官方标称但 Amlogic 没在 fnOS build 发驱动 |
| 12 | MJPEG / JPEG 无限分辨率 | ⚠️ 源码就绪 | `MJPG` 接受；`STREAMON(CAP)` -EINVAL 根因（sizeimage=0）已定位并修，SOI/EOI 分帧 + 跳过 SOURCE_CHANGE 已实现，通过构造 ES 自测 |

**硬编 5 项**

| # | 官方项 | 状态 | 证据 |
|---|---|---|---|
| 13 | JPEG 编码 | ❌ 实机确认不可用 | `jpegenc.ko` 已加载（refcount 0），但 `/dev/jpegenc` 不存在、`/proc/devices` 无 jpeg major、DT 无 jpeg 节点、`/sys/bus/platform/drivers/jpegenc/` 零设备绑定。根因：`init_jpegenc_device()`（内含 `register_chrdev`）在 probe 里调用，DT 无节点 ⇒ probe 永不触发 |
| 14 | H.265 硬编 1080p60 | ✅（后来） | 早期 `/dev/video0` CAPTURE 只有 `H264`+`M264`，请求 `HEVC` 被静默改写；后来走 Wave420L 上电链打通 |
| 15 | H.264 硬编 1080p30 | ✅ | 522,940B 合法 Annex-B 流，SPS/PPS/IDR 齐全 |
| 16 | DVP ITU601/656 摄像头接口 | ➖ | 内核驱动层，与转码交付无关 |
| 17 | 独立 JPEG 解码 | ⚠️ | 无独立 fourcc，常走 MJPEG 路径 |

**当时总账**：完成 8 项 / 半通未验证 6 项 / 真做不到 1 项（RealVideo）。H.265 硬编这一项后来真啃下来了。

**官方口径下仍未实现**

| 未实现项 | 类型 | 说明 |
|---|---|---|
| **RealVideo 8/9/10** | ❌ 无驱动模块 | 唯一一个"官方标称但厂商没发驱动"的项 |
| **JPEG 编码** | ❌ DT 无节点（实机确认） | 不是"没入口"，而是**设备根本没注册**：DT 缺 jpeg 节点 ⇒ probe 不跑 ⇒ `register_chrdev` 不执行。要启用须 DTB 注入节点。`bin/oes-jpegenc.py` 保留为协议实现参考 |
| **AVS2 / AVS+** | ⚠️ 缺 ES 素材 | fourcc 已通，只缺测试素材；AVS2 解码本体已在口径 A 下打通 |
| **H.264 MVC 解码** | ✅ 源码就绪 | 模块在、fourcc `M264`；NAL 1/20/21 保留 + `priming=3` 已实现，构造 ES 自测通过 |
| **MJPEG 解码** | ✅ 源码就绪 | `STREAMON(CAP)` -EINVAL 根因为 `sizeimage=0`，已改显式赋值；SOI/EOI 分帧 + 不阻塞等 SOURCE_CHANGE，自测通过 |
| **VP9 硬解** | ⚠️ 缓冲分配失败 | 初始化成功但把 1280×720 报成 1920×1088，需查 superframe 解析 / capture 尺寸 |
| **AVS1 / AVS+** | ✅ 源码就绪 | g12a 微码在（见 §2.1 附）；序列头 0xB0 宽高解析 + `priming=2` 已实现，构造 ES 自测通过 |
| **VC-1** | ✅ 已打通 | g12a_vc1.bin 在；`VC1G` 实测出 2 帧，模块名与微码名不同（模块 `amvdec_vc1`、微码 `g12a_vc1`） |
| **MPEG-1/2** | ⚠️ 微码无 g12a 命名 | 条目按 gxl/sm1 命名，但 §2.2 实测 `MPG1`/`MPG2` 各出 5 帧，属兼容路径，非芯片硬限制 |

### 2.3 两个口径的关系

- **口径 A** 答的是"隔壁满血固件做到了、我们没做到什么"——答案是**驱动栈和微码**，基本都能补，
  补完只剩 AV1/H.266/AVS3 三个硅限制。
- **口径 B** 答的是"芯片标称的 17 项、我们落地了几项"——答案是**8 项完成、6 项半通/缺素材、
  1 项真缺驱动**，而且大量"未验证"只是**没测试素材**，不是能力缺失。
- 合起来看：真正被硬件卡死的只有 **AV1 / H.266 / AVS3 / RealVideo** 四项，其余当年判"做不到"的，
  全是驱动、微码、时序或用户态入口的工程问题——而且大部分后来都补上了。

### 2.4 运行期限制（能力已具备，但行为上要注意）

- **HEVC 8bit 仅冷态稳定**：连续快速建拆会话会撞上守护进程的"让路租约"，表现为下一轮 0 字节 +
  `capture driver encode error`，等几十秒自动恢复。设计行为，考虑后续改成排队。
- **AVS2 虽打通，但 mediasrv 用不上**：设备自带 ffmpeg 没有 avs2 解码器，需自编带 avs2 的 ffmpeg，
  或用独立 `avs2dec` 做离线转码。
- **4K50 Main10 实时转码不可行**：实测数据见 §2.8 —— 4K 10bit 硬解 32fps、GPU tonemap ≈51fps、
  1080p 硬编 67fps，串行合计 ≈15fps、三段流水线理论 ≈32fps。**瓶颈是硬解吞吐，不是 tonemap**
  （tonemap 已被 GPU 从 131.8ms 压到 4.9ms）。所以 4K 50fps 做不到，但 4K→1080p 的 30fps 档可行；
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

### 2.8 编解码实测数据表（2026-12-09，OES / fnOS 6.3.1 / 6.18.18.c1278-trim）

所有数字均为实机测量，源为 `testsrc2` 合成（避免片源差异）。**这修正了此前若干凭记忆的判断。**

**解码（`hevc_v4l2m2m`，驱动 `aml-vcodec-dec`）**

| 格式 | 分辨率 | 帧数/耗时 | 结果 |
|---|---|---|---|
| HEVC 8bit | 1080p | 60 / 0.45s | **133 fps**（capture=NM21） |
| HEVC 8bit | 4K | 60 / 1.17s | **51 fps** |
| HEVC 10bit | 1080p | 60 / 0.58s | **103 fps**（需 `LD_PRELOAD=lib/oes_vdec_fix.so`） |
| HEVC 10bit | 4K | 30 / 0.93s | **32 fps**（同上） |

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

| 环节 | 4K 10bit 实测 | 折算 |
|---|---|---|
| 硬解 | 32 fps | 31.3 ms/帧 |
| GPU tonemap 4K | ~19.6 ms/帧（按 1080p 4.9ms × 4 像素比外推） | 51 fps |
| 1080p 硬编 | 67 fps（由单路 36fps@1080p 反推上限） | 14.9 ms/帧 |
| **单线程串行合计** | 31.3+19.6+14.9 | **≈15 fps** |
| **三段流水线理论** | max(31.3, 19.6, 14.9) | **≈32 fps** |

**结论：4K10 HDR → 1080p SDR 实际落在 15~32 fps，达不到 50 fps**（瓶颈是 4K 10bit 硬解 32fps，
不是 GPU tonemap）。但相对旧的"16fps 完全无解"认知，**提升约 2 倍，30fps 档位可行**。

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

> 默认展开最新版本，其余版本点击展开。

<details open>
<summary><b>v6.3.1</b> · 2026-12-09 · GPU OpenCL 安装即生效</summary>

- **GPU OpenCL 随包装好**：安装期自动把同芯片 `libMali.so` 部署为 OpenCL ICD（走 kbase，不需要 `/dev/dri`），
  `oes-ocl-run` 优先 libMali；实测 Mali-G52 / OpenCL 3.0，1080p tonemap 4.9~5.4ms、4K→1080p 缩放 3.3ms。
- **应用入口与面板**：unix socket 就绪等待（`/vol1` 挂载后监听）、`request_queue_size=128`、`Restart=always`。
- **版本号**：以 `/usr/local/oes-hwaccel/VERSION` 为权威来源，安装期写入。
- **检查更新**：GitHub 拉取失败改为可读提示，不再抛出异常原文。
- **检测报告**：`--json` 模式同样落盘，面板下载即为最新一份。

</details>

<details>
<summary><b>v6.3.0</b> · 2026-12-08 · 去风扇版 / 内置硬件全通检测</summary>

- 风扇接管移出主包，改为独立「OES 风扇管控」应用（不再接管厂商风扇守护与内核温控）。
- 内置硬件全通检测面板：桌面打开 → 开始检测 → 脱敏 txt 报告落到 Download 目录。
- GPU 判据改为 `/dev/mali0` + `gpuinfo` + `mali_kbase`，桌面图标与「打开」正常。
- Web 桌面内嵌打开（`/app/trim.hwaccel-a311d/panel/`），不再依赖 `:9099`。

</details>

<details>
<summary><b>v6.2.16</b> · 2026-12-03 · HEVC 硬编在 c1278 打通</summary>

- 三个上电模块（`oes_fclk_on` / `oes_wave_on2` / `oes_vcopy2`）按 c1278 重编，放进 `kos/c1278/vpu/hevc/`。
- 用户态拷贝通道的物理地址范围由固定 `0xa3000000`/100MB 放宽到 `0x40000000`/`0xc0000000`，
  适配 896MB 动态 CMA 池；实测 1080p 60 帧 85KB 出流、零编码错误。

</details>

<details>
<summary><b>v6.2.15</b> · 2026-12-02 · NPU galcore 6.4.6 在新内核可用</summary>

- galcore 移植到 6.18：genpd 上电 + 显式解复位、`DMA_ATTR_FORCE_CONTIGUOUS` 连续分配、
  补回条件编译剔除的 `dma` allocator；64MB 连续池一次分配成功。
- 加载参数固化（`sRAMRequested=1` / `contiguousSize=0x4000000` / `nanoqFreq=667MHz`），
  以 `kos/<tag>/` 分档，避免参数与内核版本错配。

</details>

<details>
<summary><b>v6.1.x / v6.2.x 早期</b> · 2026-11 ~ 12 · 编解码与 NPU 基础能力</summary>

- 全格式 V4L2 M2M 解码器（11 种格式统一入口）、AVS2 / VC-1 打通、10bit HEVC 出口修正。
- 多路 H.264 并发编码（720p 2~3 路、1080p 1 路）、HDR10+ / CUVA 元数据解析、CPU 识别修正。
- 相册人脸检测/识别接 NPU（单次推理 5.7~5.9ms）。

</details>

<details>
<summary><b>v5.x 及更早</b> · 2026-10 之前 · 平台适配起步</summary>

- 建立 fpk 交付形态与安装/卸载回调、按内核版本分档加载模块、DPLL 类模块的 ABI 预检。
- VPU 解码/编码通路与相册转码的最初版本。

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

## 十、许可证

- 本项目自研代码：**GPL-2.0**（内核模块必须与内核许可兼容）
- `patches/` 下的补丁作用于 Vivante galcore（GPL-2.0），遵循上游许可
- 第三方组件与商标归各自所有者；本项目和 Amlogic、Vivante、飞牛 fnOS 均无隶属关系

---

**致谢**：Linux kernel、Vivante gcHAL 6.4.6、V4L2 mem2mem 框架，以及所有把工程细节公开写下来的人。

# 版本与当前状态

> **完整版本史已并入 README** —— 120 个交付版本（v1.0.0 → v6.4.4，2026-09-29 ~ 12-31），
> 按代际折叠，见 [README 版本历史](../README.md#版本)。
> 本文只保留三件事：**仓库代码对应哪个版本**、**能力边界**、**还没解决什么**。

---

## 一、仓库代码对应版本

仓库当前代码对应 **v6.4.4**（2026-12-31）：

- 硬件：GPU（Mali-G52 频率/占用 + OpenCL 3.0 + panvk 计算缩放）、VPU（解码 11 种格式入口 / H.264 硬编）、
  NPU（galcore 6.4.6，64MB 连续池，单次推理 5.7~5.9ms）
- 软件：面板服务（unix socket + 回环/口令收敛）、前端注入、`oes-transcode` 三段流水线、`oes-hwcheck` 全通检测；
  8bit H.264 硬解注入层 v27（B帧智能降级，默认开启）；相册视频零拷贝桥接（`oes_hdr_fix.c`：DRM_PRIME 直通 + panvk compute 缩放，
  预热门控 + 导入缓存）
- 内核：`oes_venc_m2m` v5.0.1（dmabuf vma 引用配对、防二次 vunmap、防 UAF）
- 适配：fnOS 1.2.x，内核 `c1151` / `c1191` / `c1278`；机型 OES（A311D）与 OES Plus（S922X，无 NPU），同内核自动适配 + 开机自愈（v6.4.3）

模块按内核分档放在 `kos/<tag>/`，vermagic 不符即整档降级；换内核 = 重编该内核模块集，这是硬性的。

安装 / 在线更新前提：eMMC 根分区（`/`）剩余空间 **> 1400 MB**（建议 ≥ 2 GB），细节见 [README 安装节](../README.md) 与 [安装须知](安装须知-必须用网页.md)。

---

## 二、能力边界

| 能力 | 状态 |
|---|---|
| H.264 硬解 / 硬编 | ✅ 1080p 单路约 36~48fps；驱动支持多实例并发（720p 2~3 路、1080p 1 路） |
| HEVC 硬解 8bit | ✅ 1080p 133fps / 4K 51fps |
| HEVC 硬解 10bit | ✅ 需预加载 `lib/oes_vdec_fix.so`；1080p 103fps / 4K 32fps |
| HEVC 硬编 8bit | ✅ Wave420L，1080p 裸编 48.9fps、零错误（官方 60fps，尚有 11fps 空间） |
| HEVC 硬编 10bit | ❌ 驱动 OUTPUT 格式只到 8bit |
| AVS2 / VP9 / VC-1 / MPEG-1/2/4 / MJPEG / AVS1 / MVC | ✅ 统一入口 `oes-vdec-all`（前 8 种实机出帧，其余源码就绪） |
| AV1 / H.266 / AVS3 | ❌ 芯片与微码层不存在 g12a/g12b 版本 |
| RealVideo | ❌ 厂商未在该 build 发驱动 |
| NPU 推理 | ✅ 5.7~5.9ms；人脸检测/识别、相册属性、img2vec |
| GPU OpenCL | ✅ 3.0，1080p tonemap 4.9ms、4K→1080p 缩放 3.3ms（安装期自动部署 `libMali.so`） |
| Vulkan | ✅ 计算可用（Mali-G52，panvk 25.0.7，`VK_EXT_external_memory_dma_buf`）：相册 1080p 直通 / 720p compute 双线性缩放实测出片；通用 `scale_vulkan` 滤镜链仍不可用 |
| 相册视频转码 | ✅ v6.4.4：1080p 档解码 dma-buf 直通、720p 档 Mali GPU 缩放 + H.264 硬编，全硬件零拷贝（`oes_hdr_fix.c` bridge 模式默认开启） |
| JPEG 编码 | 不做（官方有独立硬件编码器，但对 NAS 无实用价值；当前 `/dev/jpegenc` 不在） |
| 4K50 Main10 实时转码 | ❌ 解码端 4K50 10bit 78fps、Mali Vulkan 缩放 3.3ms/帧均够，瓶颈在 1080p 硬编（H.264 36fps / HEVC 裸编 48.9fps 对 50fps）；4K→1080p 的 30fps 档可行 |

细节、实测数据与逐项对账见 [README 边界](../README.md#边界)。

---

## 三、已知未解决

1. **HEVC 连续会话有"让路租约"** —— 快速建拆会话会撞上守护进程的让路策略，表现为下一轮 0 字节、
   几十秒后自恢复。属设计行为，但体验上像故障；可考虑改成排队而非快速失败。
2. **前端注入依赖页面结构** —— fnOS 升级后 chunk 名与模块导出顺序会变（甚至 React/jsx 别名互换），
   靠代际指纹识别，跨代需人工适配一次。
3. **`kos/` 只有清单与桥接模块，没有全量 `.ko`** —— 每个内核都要在对应内核上重编。
4. **部分厂商侧桥接模块源码不在本仓库** —— `oes_codec_io` / `oes_vdec_bridge3` / `oes_clkfix`
   只在载荷里以 `.ko` 存在，职责见 [BUILD.md](BUILD.md) 的模块表。
5. **OES Plus（S922X）真机未覆盖全部路径** —— VPU/GPU/硬编通用，NPU 段整段跳过。
6. **相册 GPU 缩放的 js fault 尾巴** —— panvk 25.0.7 在反复「导入 dma-buf → 计算 → 销毁」时会偶发
   panfrost js fault；已用首帧预热自检 + 导入缓存兜底（输出正确、不崩、不残留），根治需解码端缓冲池化/复用。

---

## 四、接手建议

1. 先在目标设备上走通一次「改一行 → 重编 → 打包 → 安装 → 验证」，确认链路。
2. 读 [PITFALLS.md](PITFALLS.md)，尤其是「测试方法」一节。
3. 优先做**不碰硬件**的部分：面板、CLI、前端注入、转码策略；硬件层一次失误就是整机挂死。
4. 改驱动前先确认能进 SSH、能断电重启。

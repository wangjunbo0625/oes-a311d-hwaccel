# 踩坑清单

按主题排列。每条都是**实际踩过并付出代价**的，不是理论推演。
格式：现象 → 真因 → 做法。

---

## 一、内核模块

**`insmod` 报 `version magic ... should be ...`**
系统升级换了内核，而 `.ko` 是旧内核编的。vermagic 是硬校验，无法绕过。
→ 按新内核重编全部自研模块。检查用 `for f in *.ko; do modinfo -F vermagic $f; done`，再和 `uname -r` 逐字对比。

**手动 `insmod` 成功，开机却加载失败**
`insmod` **不读** `/etc/modprobe.d/*.conf`，而开机走 `modprobe`（会读）。如果参数写在 modprobe.d 里，两条路径行为不同。
→ 排障第一问永远是「这个模块是谁加载的」。开机路径直接看 `journalctl -b | grep <模块名>`，别用手动 `insmod` 的结论去推断开机。

**模块加载后一访问寄存器就整机重启**
电源域只供电、没解复位。新内核把 NPU 电源域交给 genpd 管，DTB 有 `resets` 但 `reset-names` 为空。
→ `devm_reset_control_get_optional_shared(dev, NULL)` + `reset_control_deassert()`。少这一步，触寄存器就是总线挂死。

**单次连续内存分配被卡在 4MB**
6.18 的 `dma-direct` 只走 `alloc_pages`，受 `MAX_ORDER` 限制。
→ 必须 `dma_alloc_attrs(..., DMA_ATTR_FORCE_CONTIGUOUS)` + `dma_free_attrs`，同时把 `dev->cma_area` 挂对。

**allocator 数组只有 4 项，多页连续分配没有任何 allocator 能接**
`allocatorArray[]` 里的 `dma` 分配器被 `#ifndef NO_DMA_COHERENT` 静默剔除了，编译期没有任何报错。
→ 补回该项，数组变 5 项。这类"编译期静默剔除"只能靠读源码发现。

**`rmmod` 卡住不返回**
`cleanup_module` 里有未完成的引用或等待。
→ 探活方法：`timeout 8 rmmod 一个不存在的模块`。返回 `124` = 有死锁，`1` = 卸载通道可用。

---

## 二、NPU / galcore

**面板 NPU 占用恒显示 20% 多，但机器空闲**
`debugfs/galcore/load` 的公式是 `(total-idle)*100/total`，读硬件 profiler 的 cycle 计数器；`powerManagement=0` + genpd 路径下这个计数器根本不工作，读到的是未初始化值。
→ 判"有没有在用"别信这个数，看四条硬证据：`clients`（客户端表）、`idle`（Off/Idle 计数）、`/proc/interrupts`（中断是否增长）、`meminfo`（显存占用）。四者都为零就是真空闲。补丁里加了守卫：无客户端直接输出 0%。

**`dma` 分配器补回后仍然拿不到 64MB**
`dev->cma_area` 挂上了不等于能用，`dma-direct` 不会走它。
→ 必须显式 `DMA_ATTR_FORCE_CONTIGUOUS`。

**probe 失败一次后，同一 boot 内所有 `insmod` 都失败（`-22`）**
probe 失败会留下 `galcore register region` 的 iomem 泄漏，`/proc/iomem` 后续读取可能段错误。
→ 只能重启。别在同一 boot 里反复试。

**开机早期拿不到 64MB 连续池**
守卫式加载会等数据盘挂载（约 2.5 分钟），那时内存已被瓜分。
→ 用「覆盖厂商模块路径 + `modules-load.d` 早期 modprobe」，让驱动在开机早期就位。两种加载方式用「模块集里有没有守卫脚本」来判定，别写死内核名。

---

## 三、HEVC 硬编

**ffmpeg 卡死，`/proc/<pid>/task/*/stack` 全在 `poll_schedule_timeout`**
不是硬件挂死，是**后端守护进程 `oes-vencd` 没在跑**。`/dev/video0` 的 `oes-venc-m2m` 只是前端。
→ 测编码前保持 `oes-venc-enc` 运行。这一条曾让我误判了三次，把假象当成"CMA 耗尽""cavfix 抢资源"。

**每帧 `-EIO`，日志有 `[VDI] oes_vcopy write phys=0x... failed`**
`oes_vcopy2` 把可写物理范围写死成 `0xa3000000` + 100MB，而 codec-mm 是 896MB 动态 CMA 池，VPU 分配的地址是浮动的（实测 `0x7f114000`），被范围检查拒绝。
→ `phys_base=0x40000000 region_size=0xc0000000`（覆盖 1GB~4GB）。源码默认值和启动脚本两处都要改，否则重启后回到默认值又坏。

**`VPU_EncOpen` 返回 `-2`，日志 `固件打开失败 ... No such file`**
包只投放了 `hevc/monet.bin`，而守护进程读 `wave/monet.bin`。
→ 安装期就要建软链 `wave/monet.bin -> ../hevc/monet.bin`，不能只依赖运行时脚本自愈（用户手工 `systemctl restart` 不经过那个脚本）。

**连续跑几轮，第三轮 0 字节**
不是故障，是守护进程的「HEVC 让路租约」：给其他编码器让出硬件，租约内快速失败。
→ 等 30~60 秒自恢复。**别连续快速建拆会话。**

**`ffmpeg` 报 `capture driver encode error` 但 ffprobe 能出图**
先看 `/var/log/oes-vencd.log` 里是「让路租约」还是「打开会话失败」，两者处理完全不同。

**输出 0 字节、ffmpeg 直接报错退出**
两个纯参数坑：`.bin` 没有对应 muxer；`.h264` 扩展名会让 ffmpeg 选 H.264 封装器而拒绝 HEVC 流。
→ 必须显式 `-f hevc`。

**`/dev/HevcEnc` 能 open 也能写寄存器，但整机随后挂死**
电源域未上电 + 父时钟未使能 + 隔离未解除时，寄存器写入会挂死 AXI 总线：无日志、`rmmod` 也挂、只能断电。历史上栽过 7 次。
→ 守护进程必须有硬闸门：状态文件不存在就返回 `-ENODEV`，**绝不碰设备**。最坏只是 HEVC 降级，不能把机器搞死。

---

## 四、前端注入

**改了 `/usr/trim/www/index.html`，全站断 8~17 秒，页面报 "Failed to fetch"**
`trim_nginx` 对该文件有完整性监视，一改就自行退出。
→ 绝不在回调里同步写它。改法是「整目录换名 `-oesNN` + 换 chunk 文件名」，开机由独立服务在 `trim_nginx` 启动前铺好。

**注入后页面白屏 / 报 `ReferenceError`**
注入点在语句中间，或者占位符写成了裸标识符。
→ 注入必须落在语句边界（用 `syntax_guard()` 校验）；占位符必须在字符串字面量内。

**主包 URL 加了 `?v=xxx` 绕过缓存，原生应用崩了**
查询串会让 React 被加载成两个实例。
→ 只能整目录换名，不能加查询参数。

**系统升级后前端注入消失**
升级会重置 `/usr/trim/www`。
→ 按代际指纹归档原厂快照，跨代快照自动作废；注入脚本要认代际，不同版本的模块导出顺序（React/jsx 谁是 L 谁是 R）会相反。

---

## 五、安装 / 卸载 / 升级

**升级后所有功能全挂，`dmesg` 刷 vermagic 不匹配**
升级流程的卸载阶段会把 `/boot/fnEnv.txt` 按安装前备份整体还原，连 `kernelfile` 一起回滚到旧内核，而载荷是新内核编的。
→ 卸载侧还原后要**把 `kernelfile` 校正回当前 `uname -r`**（`fdtfile` 照常回滚）；安装侧再确认一次；开机服务做兜底。

**应用中心显示「unit file changed on disk」**
改了 `.service` 文件但没 `systemctl daemon-reload`。
→ 安装收尾统一 reload 一次。

**卸载卡住，应用中心一直"卸载中"**
卸载链路里重启了 `resmon_service` / `sysinfo_service`，应用中心靠它们轮询，一重启就 `Failed to fetch`。
→ 卸载流程禁止重启这两个服务。

**悬空 systemd 单元每 2 秒失败重启，抢安装事务**
`Restart=always` + Exec 指向已删除的脚本。
→ 必须真正删掉单元文件，不能只 disable。

**升级后版本号没变**
收尾被重启掐断。判据：`app.version` ≠ `/var/apps/<app>/manifest`、`app.updated_at` 未更新、回滚目录残留。
→ 重启排程只在 `exit 0` 前调用一次，且延时 ≥120 秒。

**`mali_kbase` 卸载必 oops**
`cleanup_module` 有问题。
→ 任何路径都不要 `rmmod mali_kbase`，永久 `Unloading` 也要绕开。

---

## 六、测试方法（踩过的假象）

**「NPU 抢了 CMA，导致 HEVC 编码失败」** —— 臆测。做过对照：dry_run 模式下 CMA 只掉 3MB。真因是 vcopy2 地址范围。

**「cavfix 的 canvas 钩子抢了编码器资源」** —— 臆测。设 `dry_run=1` 只观察不写入，照样失败。

**「ffmpeg 卡住 = 硬件挂死」** —— 自己把后端守护进程停了。

**共同教训**：先看线程栈（`/proc/<pid>/task/*/stack`）和完整日志，再改参数。
「先改参数再看现象」在本项目里几乎每次都把人带偏。

**另外两条操作要点**：
- 测硬编必须 root（`/dev/video*` 是 `root:video 640`，普通用户拿 `-13` 很容易误判成"编码不可用"）
- 别在同一次会话里连续多次 `rmmod`/`insmod` 同一个驱动，状态会残留

---

## 七、磁盘与文件

**`[ -w file ]` 对 root 恒为真**
root 写只读文件系统时 `[ -w ]` 仍然返回真，但实际写 0 字节。
→ 判断可写要「设备号 + 文件系统白名单 + 实写复核」，不能只靠 `[ -w ]`。

**数据盘开机约 2.5 分钟才挂载**
`/vol1`、`/vol2` 是 RAID1，开机早期不存在。
→ 任何依赖数据盘的逻辑（模型、库、模块）都要么放系统盘，要么等挂载。

**`chown` 之后权限变成 604/705**
btrfs + trimacl 会把权限打乱。
→ `chown 1000:1000` 之后**必须再 `chmod 644`**。

**根分区空间不足导致安装失败**
峰值需要约 1.1GB 临时空间。
→ 剩余 <1400MB 不要安装。

# 构建与打包

这份文档说明「从源码到能装进 fnOS 的 fpk」的完整链路。仓库只放源码，**不放安装包和二进制**。

---

## 0. 三个概念别混

| 名词 | 是什么 | 在哪 |
|---|---|---|
| **源码仓库** | 你现在看的东西 | GitHub |
| **载荷（payload）** | 一个目录，装着 fpk 里要打进去的全部文件 | 自己准备，见 §2 |
| **fpk** | 最终安装包，本质是 **gzip 压缩的 tar** | 发给用户 |

改代码 → 重编模块 → 更新载荷 → 打包 → 装到设备验证。循环就是这样。

---

## 1. 前置条件

- **设备**：Amlogic A311D（OES）或 S922X（OES Plus），跑 fnOS 1.2.x
- **内核**：6.18.18 系列（`uname -r` 形如 `6.18.18.c1278-trim`）
- **权限**：root
- **编译环境**（在设备上原生编译，不是交叉编译）：

  ```bash
  apt install build-essential linux-headers-$(uname -r)
  ```

  内核模块的 `vermagic` 必须与运行内核完全一致，否则 `insmod` 直接拒绝：
  `version magic '6.18.18.c1278-trim' should be '6.18.18.c1191-trim'`。

> 换内核（系统升级）后，**所有自研 .ko 都要重编**。这是本项目最常见的"突然全挂"原因。

---

## 2. 载荷目录长什么样

```
payload/
├── manifest                # 应用元数据，19 行左右，见 §3
├── ICON.PNG                # 64x64 图标
├── ICON_256.PNG            # 256x256 图标
├── cmd/
│   ├── install_callback    # 安装时执行（可执行）
│   └── uninstall_callback  # 卸载时执行（可执行）
├── config                  # 应用中心配置（JSON，可从已有包复制）
└── app/                    # 装到 /vol1/@appcenter/<appname>/ 的全部内容
    ├── panel/  src/  vpu/  npu/  bin/  probes/  doc/
    └── kos/<内核标签>/      # 按内核分档的 .ko + DROP 清单
```

`app/` 打进 `app.tgz`，`app.tgz` 再和 manifest/cmd/config/图标一起打进 fpk。

---

## 3. manifest 的硬规则

`packaging/manifest` 是一份真实可用的样例，直接改版本号就能用。

规则来自实际踩坑，违反任意一条都会出问题：

| 规则 | 违反后果 |
|---|---|
| 第 1 行必须是 `version="x.y.z"` | 打包脚本读不到版本，文件名派生失败 |
| 第 2 行 `appname` **永不可改** | 应用中心把它当新应用，老版本永远不会提示升级 |
| `desc` **必须单行闭合**，≤ 2116 字节 | 跨行 ⇒ 详情页介绍整段消失；超长 ⇒ 被截断 |
| `changelog` 只进"更新日志"，不显示在详情页 | 写错了用户看不到更新说明 |
| 文件 10~40 行 | 行数异常解析器可能直接忽略 |

`desc` 和 `changelog` 是两套内容，**改版要同时改**。

---

## 4. 编译

### 4.1 编码前端（V4L2 m2m 内核模块）

```bash
cd enc && make
```

若报 `aml_read_aobus` / `amports_switch_gate` 等未定义符号：

```bash
make KBUILD_MODPOST_WARN=1
```

这些符号由厂商模块导出，`Module.symvers` 里查不到但运行时可解析。

### 4.2 修正模块（src/）

每个 `.c` 是一个独立内核模块，沿用同样的 `make -C /lib/modules/$(uname -r)/build M=$PWD modules` 方式。

### 4.3 galcore 驱动补丁

需要**先取得 Vivante gcHAL 6.4.6.2.5.3.2 原始源码**（不在本仓库，属厂商代码）：

```bash
patch -p1 --dry-run < patches/galcore-6.4.6-amlogic.patch   # 先验
patch -p1           < patches/galcore-6.4.6-amlogic.patch
make -f Kbuild KERNEL_DIR=/lib/modules/$(uname -r)/build \
     SOC_PLATFORM=amlogic ARCH_TYPE=arm64 MODULE_NAME=galcore \
     KCFLAGS="-isystem $(gcc -print-file-name=include)" -j4
```

`KCFLAGS` 里那个 `-isystem` 不能省：新版 gcc 的默认 include 路径与厂商 Makefile 的假设不一致，不加会报找不到 `stdarg.h`。

### 4.4 模块集分档

`app/kos/<内核标签>/` 下放该内核编译出的 `.ko`，同目录的 `DROP` 文件列出**本内核不适用、安装时要删掉**的路径（相对 `app/`）。

安装器逻辑：先按相对路径覆盖，再按 `DROP` 删除。这样一套载荷可以同时适配多个内核，各自取自己那份。

> `DROP` 里**不要**写 `kos/*`，安装器拒绝删除自身；`kos/` 的作用就是"留着给别的内核用"。

---

## 5. 打包

```bash
DRY=1 BASE=/path/to/payload bash packaging/pack.sh    # 先只读校验
BASE=/path/to/payload OUT=/path/to/output bash packaging/pack.sh
```

产物：`OUT/OES∕P-hwaccel.v<VER>.fpk`

两个容易翻车的点：

1. **必须是 gzip tar**。裸 tar 上传后应用中心返回 `10111`。
2. **文件名里的斜杠是 U+2215「∕」不是 `/`**。半角斜杠会被当路径分隔符，文件会跑到子目录去。

---

## 6. 安装

走**应用中心 → 手动安装**，选 fpk。

- 同名同版本重复安装会被直接跳过；覆盖安装只能从 UI 走。
- 升级 = 卸载 + 安装，**回调会跑两遍**，全程约 10 分钟，中间会关 SSH。
- 升级时执行的是**盘上的旧卸载脚本**，所以卸载侧的修复只对下一版生效 —— 这类问题必须在安装侧也兜一层。

---

## 7. 验证

```bash
sudo ./probes/oes-vpu-verify.sh     # 期望 VERDICT=VPU_READY
sudo oes-npu-verify                 # 期望 VERDICT=NPU_READY
sudo ./probes/oes-verify.sh         # 综合

# HEVC 硬编（必须 root；/dev/video* 是 root:video 640，普通用户会 -13）
sudo ffmpeg -f lavfi -i 'testsrc=size=1920x1080:rate=30:duration=2' \
  -pix_fmt nv12 -c:v hevc_v4l2m2m -b:v 4M -frames:v 60 -f hevc -y /tmp/t.hevc
ffprobe /tmp/t.hevc
```

**测 HEVC 前不要 `systemctl stop oes-venc-enc`。** `/dev/video0` 的驱动只是前端，真正编码的是 `oes-vencd` 守护进程；停了它，ffmpeg 会永远卡在 `poll_schedule_timeout`，看起来像"硬件卡死"，实际是后端没了。

---

## 8. 出问题了看哪里

- 安装日志：`/var/log/oes-hwaccel-install.log`（会镜像到数据盘，重启后仍可查）
- 守护进程：`/var/log/oes-vencd.log` + `journalctl -u oes-venc-enc`
- 驱动状态：`/sys/kernel/debug/galcore/{version,meminfo,clients,load}`
- 模块版本：`modinfo -F vermagic <ko>` 与 `uname -r` 对比

更多坑见 [`PITFALLS.md`](PITFALLS.md)。

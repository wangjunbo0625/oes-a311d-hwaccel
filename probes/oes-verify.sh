#!/bin/bash
# oes-verify.sh —— OES 硬件加速包 · 异机自检（v5.7.0）
#
# 用途：在**任意一台** A311D/fnOS 机器上跑一遍，回答「这套包在这台机器上
#      到底哪些功能是真的通的」。全程只读 + 一次性探测，不改配置、不重启，
#      不长时间占用 vdec（与 mediasrv 错开）。
#
# 用法:  bash oes-verify.sh [--quick]
#   --quick  跳过耗时的实帧编解码/推理，只做能力与在位检查（约 20 秒）
# 产出:  /tmp/oes-verify-<时间戳>.log（可直接回传）
set -u
QUICK=0
[ "${1:-}" = "--quick" ] && QUICK=1
TS=$(date +%Y%m%d-%H%M%S)
LOG=/tmp/oes-verify-$TS.log
PASS=0; FAIL=0; WARN=0; SKIP=0
APP=${APP_BASE_PATH:-/var/apps/trim.hwaccel-a311d}
TGT=$(readlink -f "$APP/target" 2>/dev/null || echo /vol1/@appcenter/trim.hwaccel-a311d)

say() { echo "$@" | tee -a "$LOG"; }
hr()  { say "------------------------------------------------------------"; }
ok()  { say "  [PASS] $*"; PASS=$((PASS+1)); }
no()  { say "  [FAIL] $*"; FAIL=$((FAIL+1)); }
wn()  { say "  [WARN] $*"; WARN=$((WARN+1)); }
sk()  { say "  [SKIP] $*"; SKIP=$((SKIP+1)); }

say "=== OES 硬件加速包 异机自检  $TS ==="
say "主机: $(hostname)  内核: $(uname -r)"
say "载荷: $TGT"
hr

# ---------- 1. 系统与内存 ----------
say "[1/8] 系统 / 内核 / CMA"
K=$(uname -r)
case "$K" in *6.18.18*) ok "内核 $K（OES 内核）";; *) wn "内核 $K 非预期（预期 6.18.18.c*）";; esac
if [ -r /proc/meminfo ]; then
	CMA=$(awk '/^CmaTotal/{t=$2} /^CmaFree/{f=$2} END{printf "%d/%d MB", f/1024, t/1024}' /proc/meminfo)
	say "        CMA: $CMA"
fi
ROOTUSE=$(df -h / | awk 'NR==2{print $5}')
say "        根分区使用: $ROOTUSE（>90% 建议清理）"

# ---------- 2. GPU / EGL ----------
say "[2/8] GPU（panfrost C 方案 / GLES）"
if [ -e /dev/dri/renderD128 ]; then ok "/dev/dri/renderD128 在位"; else no "/dev/dri/renderD128 缺失（GPU 栈未激活）"; fi
if [ -e /dev/mali0 ]; then ok "/dev/mali0 在位（飞牛界面识别用）"; else wn "/dev/mali0 缺失（界面可能不显示 Mali）"; fi
R=$(timeout 90 env EGL_PLATFORM=gbm /usr/local/oes-hwaccel/lib/gl_render_probe 2>/dev/null | grep -E "GL_RENDERER|VERDICT" | tr '\n' ' ')
if echo "$R" | grep -qi "Mali"; then
	ok "GLES 渲染: $R"
else
	no "GLES 渲染未过: ${R:-（无输出，EGL_PLATFORM=gbm gl_render_probe）}"
fi
GV=$(timeout 60 /usr/local/oes-hwaccel/lib/oes_gpu_verify 2>/dev/null | grep VERDICT | tail -1)
if echo "$GV" | grep -q "HWINFO_GPU_OK"; then
	ok "飞牛界面 GPU 识别: $GV"
else
	wn "飞牛界面 GPU 识别未过: ${GV:-（无输出）}"
fi

# ---------- 3. OpenCL：两条路都要测 ----------
say "[3/8] OpenCL（系统 PoCL vs 随包 rusticl/Mali）"
SYS=$(clinfo -l 2>/dev/null | head -3 | tr '\n' ' ')
if echo "$SYS" | grep -qi "pthread"; then
	wn "系统 ICD 只有 PoCL(CPU)：$SYS —— ffmpeg 的 *_opencl 滤镜在此路上不可用"
else
	ok "系统 ICD: $SYS"
fi
if [ -x /usr/local/bin/oes-ocl-run ]; then
	M=$(timeout 60 oes-ocl-run /usr/bin/clinfo -l 2>&1 | head -3 | tr '\n' ' ')
	if echo "$M" | grep -qi "Mali"; then
		ok "随包 rusticl: $M"
		say "        ⇒ tonemap_opencl / scale_opencl 可用（须经 oes-ocl-run 启动）"
	else
		no "oes-ocl-run 未出 Mali 设备: $M"
	fi
else
	no "oes-ocl-run 不在位（OpenCL 前缀未部署）"
fi

# ---------- 4. VPU 硬解 ----------
say "[4/8] VPU 硬解（HEVC 10bit）"
if [ -e /dev/video26 ]; then ok "/dev/video26（解码节点）在位"; else no "/dev/video26 缺失"; fi
if [ "$QUICK" = 0 ] && [ -x "$TGT/probes/oes-vpu-verify.sh" ]; then
	# 与 mediasrv 错开：临时停再恢复（安装回调同款做法）
	STOPPED=0
	if systemctl is-active --quiet mediasrv 2>/dev/null; then
		systemctl stop mediasrv 2>/dev/null && STOPPED=1
	fi
	OUT=$(timeout 180 bash "$TGT/probes/oes-vpu-verify.sh" 2>&1 | tail -6)
	echo "$OUT" | tee -a "$LOG"
	if echo "$OUT" | grep -q "VPU_READY"; then ok "VPU 硬解验收通过"; else no "VPU 硬解验收未过"; fi
	[ "$STOPPED" = 1 ] && systemctl start mediasrv 2>/dev/null
else
	sk "VPU 实帧验收（--quick 跳过；可单独跑 probes/oes-vpu-verify.sh）"
fi

# ---------- 5. NPU ----------
say "[5/8] NPU（Vivante VIP 推理）"
if [ -e /dev/gpu ] || ls /dev/vip* >/dev/null 2>&1 || lsmod 2>/dev/null | grep -q galcore; then
	ok "NPU 驱动在位"
else
	wn "NPU 驱动未检出（galcore 未加载）"
fi
if [ "$QUICK" = 0 ] && [ -x "$TGT/probes/oes-npu-verify.sh" ]; then
	OUT=$(timeout 120 bash "$TGT/probes/oes-npu-verify.sh" 2>&1 | tail -5)
	echo "$OUT" | tee -a "$LOG"
	if echo "$OUT" | grep -qiE "PASS|OK|正确"; then ok "NPU 推理验收通过"; else wn "NPU 推理验收存疑（见上）"; fi
else
	sk "NPU 实帧推理（--quick 跳过）"
fi

# ---------- 6. HDR 色调映射 ----------
say "[6/8] HDR 色调映射（生产引擎 oes_lut3d_gpu）"
if [ -f /usr/local/oes-hwaccel/lib/oes_hdr_fix.so ]; then ok "oes_hdr_fix.so 在位"; else wn "oes_hdr_fix.so 不在位"; fi
LG=/var/log/oes-mediasrv-hdr.log
if [ -r "$LG" ]; then
	LAST=$(grep -E "GPU 已处理" "$LG" 2>/dev/null | tail -1)
	if [ -n "$LAST" ]; then
		ok "生产日志有 GPU 色调映射记录"
		say "        $LAST"
	else
		wn "生产日志未见 GPU 色调映射记录（可能尚未播过 HDR 片源）"
	fi
else
	sk "无 $LG（尚未产生 HDR 播放）"
fi
if [ -x "$TGT/bin/oes-hdr-ocl-tm" ]; then
	say "        （备用引擎 oes-hdr-ocl-tm 在位：tonemap_opencl@Mali，用于无 EGL 场景）"
fi

# ---------- 7. 10bit 能力边界 ----------
say "[7/8] 10bit 链路能力边界（实测，非推断）"
ENC=$(timeout 30 ffmpeg -hide_banner -loglevel error -f lavfi \
	-i "testsrc2=size=320x180:duration=0.2:rate=5" -vf format=p010le \
	-c:v h264_v4l2m2m -b:v 2M -f null - 2>&1 | head -2)
if echo "$ENC" | grep -q "requires nv12"; then
	ok "H.264 硬编只收 8bit NV12（已核实）⇒ 10bit 出口不存在，链在编码前量化"
else
	wn "H.264 硬编 10bit 探测结果异常: ${ENC:-（无输出）}"
fi
DEC=$(grep -c "p010le" "$LG" 2>/dev/null || echo 0)
say "        解码端 10bit(p010le) 生产链引用次数: $DEC（>0 即 10bit 解码在位）"

# ---------- 8. GE2D（备用件，默认不加载） ----------
say "[8/8] GE2D（自研驱动 · 结论=不用于生产，仅备用）"
if lsmod 2>/dev/null | grep -q oes_ge2d2; then
	wn "oes_ge2d2 已加载（生产不应加载；确认无误用 rmmod）"
else
	ok "oes_ge2d2 未加载（符合默认）"
fi
if [ -f "$TGT/ge2d/oes_ge2d2.ko" ]; then
	ok "GE2D 备用件在位: $TGT/ge2d/（1:1 拷贝逐字节精确；缩放有 1-bank 偏移未解，详见 doc/ge2d.md）"
else
	sk "GE2D 备用件未随包"
fi

hr
say "=== 汇总: PASS=$PASS FAIL=$FAIL WARN=$WARN SKIP=$SKIP ==="
if [ "$FAIL" = 0 ]; then
	say "结论: 本机全部关键项通过（WARN 项见上，不影响主功能）"
else
	say "结论: 有 $FAIL 项未过 —— 请把 $LOG 回传分析"
fi
say "日志: $LOG"

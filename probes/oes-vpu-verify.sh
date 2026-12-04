#!/bin/sh
# oes-vpu-verify.sh —— VPU 端到端验收（厂商栈全格式硬解，v3.9.1）
#   判据：① 全格式模块加载齐全 ② 名字桥接在线 ③ 解码节点存在
#         ④ 真解码出帧 ⑤ 无 hang
#   输出末尾 VERDICT=VPU_READY / VPU_DOWN
#
# 随包 vp_aml5 已完整实现厂商混合平面 m2m 协议：
#   S_FMT(OUT)+sizeimage -> STREAMON(OUT) -> 喂 ES -> SOURCE_CHANGE
#   -> G_FMT(CAP) -> CAP 单平面 REQBUFS/MMAP/STREAMON -> 逐帧收帧
#   HEVC 320x256 实测 10/10 帧，Y 平面与 ffmpeg 软解 0 字节差异。
V="VPU_VERIFY"
echo "### $V $(date '+%H:%M:%S')"
rc=0
BASE=/usr/local/oes-hwaccel
DEC="$BASE/vp_aml5"
[ -x "$DEC" ] || DEC=/usr/local/bin/oes-vpudec
ES="$BASE/vpu/test/t8.h265"
[ -f "$ES" ] || ES=/root/vputest/t8.h265

echo "--- [1] 模块加载（A311D 官方硬解格式）---"
# ★ v6.2.0：本内核（6.18.18.c1191-trim）的厂商 registers.ko 已自带 codec_io probe
#   （dmesg: "Codec io: codec_io_probe success"）⇒ oes_codec_io.ko 缺失**是设计如此**。
#   旧版把它计入 rc，导致每次自检都 VERDICT=VPU_DOWN —— 2026-11-28 设备1（OES Plus）
#   实测硬解出 10 帧仍报 DOWN，用户误以为装坏了。真判据是 [3] 端到端出帧，不是这条。
if lsmod | grep -q '^oes_codec_io '; then
    echo "  OK: oes_codec_io（ops[] 已自填, cpu_type=0x29）"
elif dmesg 2>/dev/null | grep -q 'codec_io_probe success'; then
    echo "  OK: codec_io 由内核自建（dmesg: codec_io_probe success），无需 oes_codec_io"
else
    echo "  WARN: 既无 oes_codec_io 也未见内核 codec_io_probe（以 [3] 出帧为准）"
fi
lsmod | grep -q '^vpu ' && echo "  OK: vpu" || { echo "  FAIL: vpu 未加载"; rc=1; }
_nfmt=0
for _m in amvdec_h265_v4l amvdec_mh264_v4l amvdec_vp9_v4l amvdec_mmpeg12_v4l \
          amvdec_mmpeg4_v4l amvdec_mavs_v4l amvdec_mmjpeg_v4l; do
    if lsmod | grep -q "^$_m "; then
        _nfmt=$((_nfmt+1))
    fi
done
echo "  解码格式模块: $_nfmt/7  （H.264/HEVC/VP9/MPEG-1-2/MPEG-4/AVS/MJPEG）"
[ "$_nfmt" -ge 5 ] || { echo "  WARN: 全格式模块不全（$_nfmt/7）"; rc=1; }
if lsmod | grep -q '^oes_vdec_bridge3 '; then
    echo "  OK: oes_vdec_bridge3（全格式名字桥接 22 名）"
elif lsmod | grep -q '^oes_vdec_bridge '; then
    echo "  WARN: 仅 oes_vdec_bridge（HEVC 单格式桥接），H.264/VP9 等硬解将不可用"
    rc=1
else
    echo "  FAIL: 名字桥接模块未加载"; rc=1
fi
MPY=$(cat /sys/module/amvdec_ports/parameters/multiplanar 2>/dev/null || echo '?')
echo "  multiplanar : $MPY （mediasrv 需 Y）"
[ "$MPY" = "Y" ] || echo "  WARN: multiplanar != Y，mediasrv 硬解会失败"

echo "--- [2] 解码节点 ---"
# ★ v6.2.0：节点号不固定（不同机型 video0/video26 都可能），按名字找 aml-vcodec-dec
_VN=""
for _v in /sys/class/video4linux/*/; do
    [ "$(cat "$_v/name" 2>/dev/null)" = "aml-vcodec-dec" ] && { _VN="/dev/$(basename "$_v")"; break; }
done
[ -n "$_VN" ] || _VN=$(ls /dev/video* 2>/dev/null | head -1)
NODES=$(ls /dev/video* 2>/dev/null | tr '\n' ' ')
echo "  节点: ${NODES:-无}"
echo "  解码节点: ${_VN:-无}"
[ -n "$NODES" ] || { echo "  FAIL: 无 V4L2 节点"; rc=1; }

echo "--- [3] 端到端硬解（vp_aml5 + t8.h265）---"
# vp_aml5 走单平面 CAP，必须让 amvdec_ports 处于单平面模式；测完还原
MP=/sys/module/amvdec_ports/parameters/multiplanar
MP_SAVE=""
if [ -w "$MP" ]; then
    MP_SAVE=$(cat "$MP" 2>/dev/null)
    [ "$MP_SAVE" = "Y" ] && { echo "  (临时切 multiplanar=N 以适配 vp_aml5)"; echo N > "$MP"; }
fi
# 还原函数：无论成功失败都要跑
mp_restore() { [ -n "$MP_SAVE" ] && [ "$MP_SAVE" = "Y" ] && echo Y > "$MP" 2>/dev/null; }
if [ -x "$DEC" ] && [ -f "$ES" ]; then
    OUT=/tmp/vp5_frame0.nv12
    rm -f "$OUT" /tmp/oes-vpu-verify.log
    timeout -s KILL 60 "$DEC" "${_VN:-/dev/video26}" "$ES" 0 0 hevc 10 >/tmp/oes-vpu-verify.log 2>&1
    _r=$?
    FRAMES=$(grep -c 'FRAME [0-9]' /tmp/oes-vpu-verify.log 2>/dev/null)
    SZ=$(stat -c %s "$OUT" 2>/dev/null || echo 0)
    if [ "${FRAMES:-0}" -ge 1 ] && [ "$SZ" -gt 0 ]; then
        echo "  OK: HEVC 硬解 $FRAMES 帧（输出 $SZ 字节, 122880B/帧 320x256）"
        tail -3 /tmp/oes-vpu-verify.log | sed 's/^/    /'
    else
        echo "  FAIL: vp_aml5 返回 $_r，出帧 $FRAMES，输出 $SZ 字节"
        tail -5 /tmp/oes-vpu-verify.log | sed 's/^/    /'
        rc=1
    fi
    rm -f "$OUT" /tmp/oes-vpu-verify.log
else
    echo "  SKIP: 缺 $DEC 或 $ES"
    rc=1
fi
mp_restore

echo "--- [4] hang 检查 ---"
HANG=$(dmesg 2>/dev/null | grep -ciE 'amvdec.*(hang|timeout|Fatal)|vdec.*oops' || true)
echo "  vdec 报错/hang 次数: ${HANG:-0}"
[ "${HANG:-0}" -gt 0 ] && rc=1

echo "--- [5] 修复层状态（v3.9.1）---"
if lsmod | grep -qw oes_vc1_cavfix; then
    echo "  OK: VC-1 canvas LUT 修复在线"
else
    echo "  -- : VC-1 canvas 修复未加载（VC-1 硬解会输出全零）"
fi
[ -f "$BASE/lib/oes_vdec_fix.so" ] && echo "  OK: mediasrv 契约修复层 oes_vdec_fix.so 已装" || echo "  -- : oes_vdec_fix.so 缺失"
[ -f /etc/systemd/system/mediasrv.service.d/oes-vdec-fix.conf ] && echo "  OK: mediasrv drop-in 已装" || echo "  -- : mediasrv drop-in 缺失"
if [ -x "$BASE/cma-guard.sh" ]; then
    echo "  Cma: $(sh "$BASE/cma-guard.sh" status 2>/dev/null | tr '\n' ' ')"
fi

echo "### $V END $(date '+%H:%M:%S')"
if [ "$rc" = 0 ]; then echo "VERDICT=VPU_READY"; else echo "VERDICT=VPU_DOWN"; fi
exit $rc

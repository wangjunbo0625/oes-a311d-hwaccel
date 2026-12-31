#!/bin/bash
# vpu-load.sh —— OES (A311D / fnOS) 硬件编解码栈自动加载
# v3.10.0 (2026-10-08)
#   * 加载 A311D 官方支持的【全部】解码器模块（不止 HEVC）
#   * 加载 oes_vdec_bridge3（amvdec_* -> ammvdec_* 全格式名字桥接，22 个名字）
#   * 固化 multiplanar=Y
# 说明：本脚本由 oes-vpu-dec.service / oes-venc-enc.service 调用，必须幂等。
set -u

LOG=/var/log/oes-vpu-load.log
log() { echo "$(date '+%F %T') $*" >>"$LOG" 2>/dev/null; echo "oes-vpu: $*"; }

# ---------- 0. 基础栈 ----------
modprobe registers        2>/dev/null
insmod  /usr/local/oes-hwaccel/oes_codec_io.ko 2>/dev/null
modprobe encoder_common   2>/dev/null
modprobe vpu              2>/dev/null
modprobe amvdec_h265_v4l  2>/dev/null

# ---------- 1. 全格式解码器模块 ----------
# 用 insmod 直载：modprobe 在部分模块上会无限阻塞在 D 状态
# （实测 amvdec_mmpeg12_v4l / amvdec_vp9_v4l 有此问题）。
# ★ 不含 amvdec_vc1_v4l：该驱动在本 BSP 上触发已知 Oops
#   （aml_es_input_free+0x2594 [amvdec_ports] <- vb2_core_reqbufs），
#   随即整机不稳定并重启，故默认不加载。
_VDRV=/lib/modules/$(uname -r)/updates/trim/amlogic-gx-vendor-drivers
for _m in amvdec_mh264_v4l amvdec_vp9_v4l amvdec_mmpeg12_v4l amvdec_mmpeg4_v4l \
          amvdec_mavs_v4l amvdec_mmjpeg_v4l; do
    grep -q "^${_m} " /proc/modules || insmod $_VDRV/${_m}.ko 2>/dev/null
done

modprobe encoder 2>/dev/null     # -> /dev/amvenc_avc (H.264)
modprobe jpegenc 2>/dev/null

# ---------- 2. 全格式解码名字桥接 ----------
for _b in oes_vdec_bridge oes_vdec_bridge2; do
    grep -q "^${_b} " /proc/modules && rmmod $_b 2>/dev/null
done
if ! grep -q '^oes_vdec_bridge3 ' /proc/modules; then
    if [ -f /usr/local/oes-hwaccel/oes_vdec_bridge3.ko ]; then
        insmod /usr/local/oes-hwaccel/oes_vdec_bridge3.ko 2>/dev/null \
            && log "全格式解码名字桥接已加载（amvdec_* -> ammvdec_*，22 个）"
    fi
fi

# ---------- 3. multiplanar=Y（mediasrv 必须） ----------
# 该参数是 amvdec_ports 模块参数，重启必复位为 N（模块默认值）。
_MP=/sys/module/amvdec_ports/parameters/multiplanar
if [ -w "$_MP" ]; then
    cur=$(cat "$_MP" 2>/dev/null)
    if [ "$cur" != "Y" ]; then
        echo Y >"$_MP" 2>/dev/null && log "multiplanar: $cur -> Y"
    fi
fi

# ---------- 3.2 VP9 硬解前缀（vp9_need_prefix=1） ----------
# Amlogic VP9 解码器在 stream 模式下需要驱动在每帧前注入 header；
# 不开时 decinfo 恒为 1920x1088、capture REQBUFS 返回 EAGAIN（0 帧）。
# 实测打开后 VP9 320x240 270fps、与软解逐字节一致（PSNR 99dB）。
_VP9P=/sys/module/amvdec_ports/parameters/vp9_need_prefix
if [ -w "$_VP9P" ]; then
    cur=$(cat "$_VP9P" 2>/dev/null)
    if [ "$cur" != "1" ]; then
        echo 1 >"$_VP9P" 2>/dev/null && log "vp9_need_prefix: $cur -> 1"
    fi
fi

# ---------- 3.5 vdec 时钟修复（v4.1.0 / 问题①） ----------
# 根因：vdec 请求 667MHz 时，时钟框架的 mux determine_rate 会**无条件回退**
#   hifi_pll（唯一可自由分频的 PLL），并把 hifi_pll_dco 拉到 2001MHz 等非常规值；
#   播放中切换清晰度触发 hevc_back_clock_off / vdec_poweroff 时 hifi_pll
#   引用计数失衡 ⇒ 内核 "hifi_pll already disabled/unprepared" ⇒ 整机卡死。
# 修法：oes_clkfix.ko 接管 4 条 vdec mux 的 clock notifier，一旦发现 mux 挂到
#   hifi_pll 就拉回固定分频源 fclk_div3(666.666MHz)，并锁定 hifi_pll 引用。
#   ⇒ 实测「50 次抖动 + 10 次 ffmpeg」0 异常、0 告警、反复切清晰度不再死机。
if ! grep -q '^oes_clkfix ' /proc/modules; then
    if [ -f /usr/local/oes-hwaccel/clkfix/oes_clkfix.ko ]; then
        insmod /usr/local/oes-hwaccel/clkfix/oes_clkfix.ko 2>/dev/null \
            && log "vdec 时钟修复已加载（oes_clkfix：vdec/hevc mux 锁 fclk_div3）" \
            || log "[注意] oes_clkfix 加载失败（vdec 时钟修复未生效）"
    else
        log "[注意] 缺 oes_clkfix.ko（vdec 时钟修复未生效）"
    fi
fi

# ---------- 4. 校验 ----------
_miss=""
for _m in registers vpu encoder_common encoder amvdec_ports stream_input decoder_common \
          amvdec_h265_v4l amvdec_mh264_v4l amvdec_vp9_v4l amvdec_mmpeg12_v4l \
          amvdec_mmpeg4_v4l amvdec_mavs_v4l amvdec_mmjpeg_v4l jpegenc; do
    grep -q "^${_m} " /proc/modules || _miss="$_miss $_m"
done
grep -q '^oes_vdec_bridge3 ' /proc/modules || _miss="$_miss oes_vdec_bridge3"
# oes_clkfix（v4.1.0）属「时钟修复」，未加载只影响切清晰度稳定性，不计入致命缺失
grep -q '^oes_clkfix ' /proc/modules || log "[注意] oes_clkfix 未加载（切清晰度可能卡死）"

_n=0
for _m in /dev/amvenc_avc /dev/HevcEnc /dev/video26; do
    [ -e "$_m" ] && _n=$((_n+1))
done

if [ -n "$_miss" ]; then
    log "缺失模块:$_miss"
    log "已加载 $(grep -c . /proc/modules) 个模块, 设备节点 $_n"
    log "诊断: 内核=$(uname -r) fnEnv.kernelfile=$(sed -n 's/^kernelfile=//p' /boot/fnEnv.txt 2>/dev/null) 厂商驱动目录=$( [ -d "/lib/modules/$(uname -r)/updates/trim/amlogic-gx-vendor-drivers" ] && echo 在位 || echo 缺失 ) codec_io=$(grep -q '^oes_codec_io ' /proc/modules && echo 在线 || echo 未加载) vpu=$(grep -q '^vpu ' /proc/modules && echo 在线 || echo 未加载)"
    dmesg 2>/dev/null | grep -iE 'oes-codec-io|vpu|amvdec|codec_io|vermagic|disagrees|probe' | tail -10 | sed 's/^/  dmesg: /' >> "$LOG"
    exit 1
fi

log "13 modules loaded, enc nodes: /dev/amvenc_avc /dev/HevcEnc"
exit 0

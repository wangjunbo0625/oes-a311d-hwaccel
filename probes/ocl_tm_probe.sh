#!/bin/bash
# ocl_tm_probe.sh —— ⑬ tonemap_opencl 链路体检（2026-10-18 实证版）
#
# 结论先行：tonemap_opencl 只在**随包 rusticl/Mali**（oes-ocl-run）下可用；
# 系统 PoCL 上 100% 失败（P010 不在其 valid_sw_formats）。
# 三个必守前提见 bin/oes-hdr-ocl-tm 头部注释。
#
# 用法: bash ocl_tm_probe.sh [宽 高 帧数]
W=${1:-1920}; H=${2:-1080}; N=${3:-30}
OCL=/usr/local/bin/oes-ocl-run
FF=/usr/bin/ffmpeg
IN="testsrc2=size=${W}x${H}:duration=2:rate=30"
COMMON="setparams=color_trc=smpte2084:color_primaries=bt2020:colorspace=bt2020nc,format=p010le"

echo "=== ① 系统 OpenCL（预期只有 PoCL/CPU）==="
clinfo -l 2>&1 | head -3
echo
echo "=== ② 随包 rusticl（预期 Mali-G52）==="
$OCL $FF -hide_banner -loglevel error -version 2>&1 | head -1
$OCL /usr/bin/clinfo -l 2>&1 | head -3
echo
echo "=== ③ GPU 链（tonemap_opencl@Mali，$W x $H，$N 帧）==="
time $OCL $FF -hide_banner -loglevel error -init_hw_device opencl=ocl:0.0 \
	-f lavfi -i "$IN" \
	-vf "$COMMON,hwupload=derive_device=opencl,tonemap_opencl=tonemap=hable:transfer=bt709:format=nv12,hwdownload" \
	-c:v libx264 -preset ultrafast -pix_fmt nv12 -f null - 2>&1 | tail -3
echo
echo "=== ④ 对照：CPU 链（tonemap=hable）==="
time $OCL $FF -hide_banner -loglevel error -f lavfi -i "$IN" \
	-vf "$COMMON,tonemap=hable,format=nv12" \
	-c:v libx264 -preset ultrafast -pix_fmt nv12 -f null - 2>&1 | tail -3
echo
echo "=== ⑤ 对照：生产引擎 lut3d 的历史实测（1080p ≈9.02ms/帧）==="
grep "GPU 已处理" /var/log/oes-mediasrv-hdr.log 2>/dev/null | tail -2
echo
echo "解读：③ 明显快于 ④ 即 OpenCL 引擎有效；但仍慢于生产 lut3d ⇒ 生产保持 lut3d，"
echo "      本引擎作为 EGL 不可用时的兜底（入口 bin/oes-hdr-ocl-tm）。"

#!/bin/bash
# enc10_probe.sh —— ⑩ 10bit 链：实测硬件编码器能否吃 10bit
# 用法: enc10_probe.sh
run() {
	echo "--- $1"
	ffmpeg -hide_banner -loglevel error -f lavfi \
		-i "testsrc2=size=640x360:duration=0.4:rate=10" \
		-vf "$2" -c:v "$3" -b:v 3M -f null - 2>&1 | head -4
	echo "    rc=$?"
}
echo "=== H.264 8bit (基线) ==="
run "h264/nv12" "format=nv12" h264_v4l2m2m
echo "=== H.264 10bit ==="
run "h264/p010le" "format=p010le" h264_v4l2m2m
echo "=== HEVC 8bit ==="
run "hevc/nv12" "format=nv12" hevc_v4l2m2m
echo "=== HEVC 10bit ==="
run "hevc/p010le" "format=p010le" hevc_v4l2m2m
echo "=== 驱动侧输出格式全列表(P010) ==="
v4l2-ctl -d /dev/video0 --try-fmt-out=width=640,height=360,pixelformat=P010 2>&1 | head -8

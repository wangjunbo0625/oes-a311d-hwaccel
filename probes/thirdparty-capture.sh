#!/bin/bash
# thirdparty-capture.sh —— ④ 第三方「有的视频播放不了」现场取证包
#
# 背景：该问题**缺可复现样本**（mediasrv 侧只见 "Failed to open VDPAU"）。
# 本脚本把「播放端一次失败」压缩成一份可回传的取证包，使复现不必依赖口头描述。
#
# 用法:
#   播放前:  bash thirdparty-capture.sh start     # 开始滚动留痕
#   复现后:  bash thirdparty-capture.sh stop      # 打包 + 输出路径
#   或一键:  bash thirdparty-capture.sh once      # 只抓当前时刻快照
set -u
D=/tmp/oes-thirdparty
mkdir -p "$D"
say() { echo "[capture] $*"; }

case "${1:-}" in
start)
	# 留痕：dmesg 环形缓冲 + mediasrv 日志尾巴 + 系统状态
	systemctl is-active mediasrv >/dev/null 2>&1 && say "mediasrv: active" || say "mediasrv: 未运行"
	(crond 2>/dev/null || true)
	cat > /etc/cron.d/oes-thirdparty-cap <<'EOF'
* * * * * root dmesg -c >> /tmp/oes-thirdparty/dmesg.ring 2>/dev/null; tail -c 400000 /var/log/mediasrv.log >> /tmp/oes-thirdparty/mediasrv.log 2>/dev/null; date +%s >> /tmp/oes-thirdparty/ticks
EOF
	service cron reload 2>/dev/null || systemctl restart cron 2>/dev/null
	say "已开始每分钟留痕 → $D（复现问题后执行 stop）"
	;;
stop)
	# 汇总：日志 + 硬件状态 + 播放器/mediasrv 版本 + 最近一次解码/编码错误
	{
		echo "=== 时间 ==="; date
		echo "=== 内核 ==="; uname -a
		echo "=== CMA ==="; grep -E '^Cma' /proc/meminfo
		echo "=== 视频节点 ==="; ls -la /dev/video* 2>&1
		echo "=== 已加载编解码模块 ==="; lsmod | grep -iE 'vdec|venc|vpu|amvdec|encoder' || true
		echo "=== mediasrv 版本/路径 ==="; ls -la /usr/trim/bin/mediasrv 2>/dev/null; \
			strings -a /usr/trim/bin/mediasrv 2>/dev/null | grep -iE '^5\.[0-9]+\.[0-9]+' | head -3
		echo "=== 播放器侧线索（dmesg 留痕，最后 400 行）==="
		tail -400 "$D/dmesg.ring" 2>/dev/null
		echo "=== mediasrv 日志线索（解码/编码/滤镜错误）==="
		grep -iE 'error|fail|cannot|unsupport|invalid|timeout|vdec|venc|hwaccel|vaapi|vdpau|drm' \
			"$D/mediasrv.log" 2>/dev/null | tail -200
		echo "=== 留痕覆盖时长 ==="
		[ -f "$D/ticks" ] && wc -l < "$D/ticks" || echo 0
	} > "$D/report.txt" 2>&1
	rm -f /etc/cron.d/oes-thirdparty-cap
	tar -czf /tmp/oes-thirdparty-capture.tgz -C /tmp oes-thirdparty 2>/dev/null
	say "取证包: /tmp/oes-thirdparty-capture.tgz ($(stat -c%s /tmp/oes-thirdparty-capture.tgz 2>/dev/null) 字节)"
	say "报告:   $D/report.txt"
	;;
once)
	tail -c 300000 /var/log/mediasrv.log > "$D/mediasrv.snap" 2>/dev/null
	dmesg > "$D/dmesg.snap" 2>/dev/null
	say "快照: $D/mediasrv.snap  $D/dmesg.snap"
	;;
*)
	echo "用法: $0 start|stop|once"; exit 1;;
esac

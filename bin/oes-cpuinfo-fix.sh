#!/bin/bash
# oes-cpuinfo-fix.sh — 补 trim 内核 amlogic_cpuinfo 的 chip_id_set 标志 + 保证 multiplanar=Y
# 背景：set_cpu_type_from_media() 只写 state+0，state+4 的 chip_id_set 标志
#       在 secmon chipid 助手不可用时永远为 0 ⇒ get_meson_cpu_version() 恒 0xff
#       且每次 dump_stack（HEVC 每帧一次，≈50ms/帧，13fps 的真凶）
# 幂等：模块已加载/文件缺失/模块未就绪都安全退出
set -u
BASE=/usr/local/oes-hwaccel
KO=$BASE/cpuinfo/oes_cpuinfo_fix.ko

ensure_multiplanar() {
	for _ in $(seq 1 30); do
		[ -e /sys/module/amvdec_ports/parameters/multiplanar ] && break
		sleep 1
	done
	[ -e /sys/module/amvdec_ports/parameters/multiplanar ] || return 0
	cur=$(cat /sys/module/amvdec_ports/parameters/multiplanar 2>/dev/null)
	if [ "$cur" != "Y" ]; then
		echo 1 > /sys/module/amvdec_ports/parameters/multiplanar 2>/dev/null
		echo "oes-cpuinfo-fix: multiplanar $cur -> $(cat /sys/module/amvdec_ports/parameters/multiplanar 2>/dev/null)"
	else
		echo "oes-cpuinfo-fix: multiplanar already Y"
	fi
}

if [ ! -f "$KO" ]; then
	echo "oes-cpuinfo-fix: missing $KO, skip cpuinfo fix"
	ensure_multiplanar
	exit 0
fi

for _ in $(seq 1 60); do
	[ -d /sys/module/amlogic_cpuinfo ] && break
	sleep 1
done

if [ ! -d /sys/module/amlogic_cpuinfo ]; then
	echo "oes-cpuinfo-fix: amlogic_cpuinfo not loaded, skip cpuinfo fix"
	ensure_multiplanar
	exit 0
fi

if grep -q "^oes_cpuinfo_fix " /proc/modules 2>/dev/null; then
	echo "oes-cpuinfo-fix: already loaded"
else
	STATE=$(cat /sys/module/amlogic_cpuinfo/sections/.bss 2>/dev/null)
	if [ -n "$STATE" ]; then
		insmod "$KO" state_addr="$STATE"
		echo "oes-cpuinfo-fix: insmod rc=$? state=$STATE"
	else
		echo "oes-cpuinfo-fix: no .bss addr, skip"
	fi
fi

ensure_multiplanar
exit 0

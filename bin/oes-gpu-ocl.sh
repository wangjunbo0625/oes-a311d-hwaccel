#!/bin/bash
# oes-gpu-ocl.sh —— 在 A311D(Mali-G52) 上启用真 GPU OpenCL 计算
#
# 背景（2026-12-09 实机验证）：
#   系统自带的 OpenCL 是坏的：/etc/OpenCL/vendors/rusticl.icd 指向
#   libRusticlOpenCL.so.1，该文件根本不存在 ⇒ clinfo 0 平台。
#   而 Vulkan/GLES 只能退到 llvmpipe（CPU 软渲染），因为 panfrost 需要
#   /dev/dri/renderD*，本机 headless 无 DRM 节点，只有 /dev/mali0（kbase）。
#
#   解决办法：用 Amlogic/ARM 原厂 libMali.so（g12b 专用、glibc 版）作为
#   OpenCL ICD 直接加载。它走 kbase 的 /dev/mali0，**不需要 /dev/dri、不需要
#   EGL/显示**，因此 headless NAS 也能用上 Mali-G52。
#
#   实测（同一台设备）：
#     clinfo          → Platform: ARM Platform / Device: Mali-G52 r0p0, OpenCL 3.0
#     1080p HDR tonemap → 4.898 ms/帧 = 204.2 fps（CPU 链 131.8 ms/帧）
#     4K→1080p 点采样   → 3.425 ms/帧 = 292.0 fps
#     小 kernel 正确性  → PASS
#
# ★ 自 fpk v6.3.1 起，安装包已自动完成部署：install_callback 的 4.4b 段会把载荷里的
#   mali/libMali.so 装到 /usr/local/oes-hwaccel/mali（软链 + mali.icd）并自检，
#   oes-ocl-run 也已改为优先 libMali ⇒ 用户装完即可用，无需本脚本。
#   本脚本的手工 install 只用于：重装 / 换 libMali 版本 / 体检（probe、bench）。
#
# ★ libMali.so 是 ARM 专有二进制，**本仓库不随附**（fpk 载荷里带）。自备来源：
#     - 同芯片的 OpenWrt/QWRT 固件：usr/lib/mali-vulkan-amlogic-g12b-glibc/lib/libMali.so
#     - Amlogic 官方 BSP 的 mali 目录
#   用法：oes-gpu-ocl.sh install <libMali.so 路径>
#
# 用法:
#   oes-gpu-ocl.sh install <libMali.so>   # 安装到 /usr/local/oes-hwaccel/mali
#   oes-gpu-ocl.sh probe                  # 只读探测：平台/设备/算力
#   oes-gpu-ocl.sh env                    # 打印可 eval 的环境变量
#   oes-gpu-ocl.sh run <命令...>          # 带环境执行任意命令
#   oes-gpu-ocl.sh bench                  # 跑内置基准（若有 oes_ocl_bench）
#   oes-gpu-ocl.sh uninstall              # 移除（仅删本脚本安装的副本）
#
# 安全说明：全部操作用 OCL_ICD_VENDORS + LD_LIBRARY_PATH 环境变量隔离，
#   **不覆盖系统任何库**；卸载只删 /usr/local/oes-hwaccel/mali 目录。
set -u

MALI_DIR=${OES_MALI_DIR:-/usr/local/oes-hwaccel/mali}
SYS_LIB=/usr/lib/aarch64-linux-gnu

log() { echo "[oes-gpu-ocl] $*"; }
die() { echo "[oes-gpu-ocl] 错误: $*" >&2; exit 1; }

do_install() {
	local src=${1:-}
	[ -n "$src" ] || die "用法: $0 install <libMali.so 路径>"
	[ -f "$src" ] || die "找不到 $src"
	# 完整性粗检：必须是 aarch64 ELF 共享库且导出 clGetPlatformIDs
	local magic; magic=$(head -c 4 "$src" | od -An -tx1 | tr -d ' \n')
	[ "$magic" = "7f454c46" ] || die "$src 不是 ELF 文件"
	grep -qa "clGetPlatformIDs" "$src" || die "$src 不含 OpenCL 导出符号"

	mkdir -p "$MALI_DIR" || die "无法创建 $MALI_DIR"
	cp -f "$src" "$MALI_DIR/libMali.so" || die "复制失败"
	chmod 755 "$MALI_DIR/libMali.so"

	# ICD 软链与描述文件（ICD loader 认 .icd 内容为 .so 绝对路径）
	local n
	for n in libEGL.so.1 libGLESv2.so.2 libOpenCL.so.1 libvulkan.so.1 libgbm.so.1; do
		ln -sf libMali.so "$MALI_DIR/$n"
	done
	printf '%s/libMali.so\n' "$MALI_DIR" > "$MALI_DIR/mali.icd"

	log "已安装: $MALI_DIR/libMali.so ($(stat -c%s "$MALI_DIR/libMali.so") bytes)"
	log "md5: $(md5sum "$MALI_DIR/libMali.so" | cut -d' ' -f1)"
	log "验证: $0 probe"
}

ocl_env() {
	export OCL_ICD_VENDORS="$MALI_DIR"
	export LD_LIBRARY_PATH="$MALI_DIR${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
}

do_probe() {
	[ -f "$MALI_DIR/libMali.so" ] || die "未安装，先执行: $0 install <libMali.so>"
	[ -f "$MALI_DIR/mali.icd" ]  || die "缺 mali.icd，重新执行 install"
	ocl_env
	log "OCL_ICD_VENDORS=$OCL_ICD_VENDORS"
	if command -v clinfo >/dev/null 2>&1; then
		log "平台/设备:"
		clinfo -l 2>&1 | sed 's/^/    /'
	else
		log "本机无 clinfo，尝试用 oes_ocl_info"
		local ii="/usr/local/oes-hwaccel/ocl/oes_ocl_info"
		[ -x "$ii" ] && "$ii" 2>&1 | sed 's/^/    /'
	fi
	# 判定：必须出现 Mali-G52
	local out; out=$( { clinfo -l 2>/dev/null || true; } )
	if printf '%s' "$out" | grep -qi 'Mali-G'; then
		log "结论: GPU OpenCL 可用"
		return 0
	fi
	log "结论: 未枚举到 Mali 设备（检查 /dev/mali0 与 libMali 版本）"
	return 1
}

do_bench() {
	[ -f "$MALI_DIR/libMali.so" ] || die "未安装，先执行: $0 install <libMali.so>"
	ocl_env
	local b
	for b in /usr/local/oes-hwaccel/ocl/oes_ocl_bench "$MALI_DIR/oes_ocl_bench"; do
		if [ -x "$b" ]; then "$b"; return $?; fi
	done
	die "找不到 oes_ocl_bench；可用 clinfo 看设备，或自行跑 kernel 基准"
}

do_uninstall() {
	case "$MALI_DIR" in
		*/oes-hwaccel/mali) ;;
		*) die "拒绝删除非标准目录: $MALI_DIR" ;;
	esac
	[ -d "$MALI_DIR" ] || { log "未安装"; return 0; }
	rm -rf "$MALI_DIR"
	log "已移除 $MALI_DIR（系统库未受影响）"
}

case "${1:-}" in
	install)   shift; do_install "$@" ;;
	probe)     do_probe ;;
	env)       ocl_env; echo "export OCL_ICD_VENDORS=$OCL_ICD_VENDORS"; echo "export LD_LIBRARY_PATH=$LD_LIBRARY_PATH" ;;
	run)       shift; [ $# -gt 0 ] || die "用法: $0 run <命令...>"; ocl_env; exec "$@" ;;
	bench)     do_bench ;;
	uninstall) do_uninstall ;;
	*) sed -n '2,40p' "$0" | sed 's/^# \{0,1\}//'; exit 2 ;;
esac

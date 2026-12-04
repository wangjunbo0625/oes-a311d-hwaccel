#!/bin/bash
# OES A311D Wave420L HEVC 硬件编码器上电 + 父时钟启用（幂等）
#
# ★★★ 2026-11-12 重大修复 ★★★
# 事故：本脚本曾因 /vol1 尚未挂载完成就执行，三个 .ko 全部报「缺少」而跳过，
#       ReasonAfterExit=yes 又让 systemd 永不重试 ⇒ 编码器电源域没上电、
#       父时钟没使能。此时 w4enc 仍能 open /dev/HevcEnc 并写寄存器，
#       **访问未上电的编码器会让 AXI 总线挂死**：整机楔死、SSH/Web/ping 全断、
#       无任何日志、rmmod 也挂，只能断电。
#       11-12 连续 7 次「崩机」全部由此而来，与固件/ABI/CMA/VPU_DeInit 无关。
# 修复：① 等挂载点 + 三个 .ko 真正就绪（最多 180s）；② 上电失败显式报错；
#       ③ 写状态文件 /run/oes-hevc.ready 供 oes_w4enc 做前置检查（双保险）。
set +e
# ★ v5.9.19：三个 .ko 与固件改为**随包安装到系统盘** $BASE/hevc/，
#   彻底摆脱对 /vol1 数据盘挂载时序的依赖（这正是 7 次崩机的根因）。
#   仍保留 /vol1/oes-hwaccel-data 作为开发机路径兜底。
BASE=/usr/local/oes-hwaccel
STATE=/run/oes-hevc.ready
log(){ echo "[oes-hevc] $1"; }

# 候选目录（按优先级）：系统盘包内 → 数据盘开发目录
DIRS="$BASE/hevc $BASE/waveon2 /vol1/oes-hwaccel-data/waveon2"
VDIRS="$BASE/hevc $BASE/vcopy2 /vol1/oes-hwaccel-data/vcopy2"
FW="$BASE/wave/monet.bin"

# ★ v6.2.17：固件自愈。包只投放 $BASE/hevc/monet.bin，而 vencd 读的是
#   $BASE/wave/monet.bin（历史软链）。升级/卸载后这条软链会丢 ⇒
#   [w4enc] 固件打开失败 ... No such file ⇒ VPU_EncOpen 返回 -2。
#   这里开机自动补回，不再依赖手工建立。
if [ ! -s "$FW" ]; then
    mkdir -p "$BASE/wave" 2>/dev/null
    for src in "$BASE/hevc/monet.bin" "$BASE/hevc-data/monet.bin" /vol1/oes-hwaccel-data/hevc/monet.bin; do
        [ -s "$src" ] || continue
        ln -sfn "$src" "$FW" 2>/dev/null || cp -f "$src" "$FW" 2>/dev/null
        [ -s "$FW" ] && { log "固件软链已补: $FW -> $src"; break; }
    done
fi
[ -s "$FW" ] || log "注意: 固件 $FW 不存在（oes-vencd 会报 VPU_EncOpen -2）"

# 定位模块：按名字在候选目录里找
find_ko(){
	local n="$1" d="$2"
	for x in $d; do [ -s "$x/$n" ] && { echo "$x/$n"; return 0; }; done
	return 1
}

rm -f "$STATE"

if [ ! -f /etc/oes-hevc.enable ]; then
	log "disabled: /etc/oes-hevc.enable 不存在，跳过"
	exit 0
fi

# ① 等模块文件就绪（包内安装是即时的；数据盘场景最多等 30s）
ready=0
for i in $(seq 1 30); do
	ok=1
	find_ko oes_fclk_on.ko  "$DIRS"  >/dev/null || ok=0
	find_ko oes_wave_on2.ko "$DIRS"  >/dev/null || ok=0
	find_ko oes_vcopy2.ko   "$VDIRS" >/dev/null || ok=0
	if [ "$ok" = 1 ]; then ready=1; break; fi
	sleep 1
done
if [ "$ready" != 1 ]; then
	log "上电模块文件缺失（等 ${i}s），编码器不上电 ⇒ 后续 HEVC 会话会被闸门拒绝"
	exit 1
fi
log "上电模块就绪（等 ${i}s）"

KO_FCLK=$(find_ko oes_fclk_on.ko  "$DIRS")
KO_WAVE=$(find_ko oes_wave_on2.ko "$DIRS")
KO_VCPY=$(find_ko oes_vcopy2.ko   "$VDIRS")
log "来源: fclk=$KO_FCLK wave=$KO_WAVE vcopy=$KO_VCPY"
[ -s "$FW" ] || log "注意: 固件 $FW 不存在（oes-vencd 会自行报错）"

K=$(uname -r)
load(){  # load <模块名> <ko路径> [参数]
	local name="$1" ko="$2" arg="$3"
	if lsmod | awk '{print $1}' | grep -qx "$name"; then
		log "$name 已加载"
		return 0
	fi
	[ -s "$ko" ] || { log "缺少 $ko"; return 1; }
	local vm
	vm=$(modinfo -F vermagic "$ko" 2>/dev/null | awk '{print $1}')
	if [ -n "$vm" ] && [ "$vm" != "$K" ]; then
		log "vermagic 不符: $vm != $K，跳过 $name"
		return 1
	fi
	# 上电类模块允许重试一次
	local n
	for n in 1 2; do
		insmod "$ko" $arg && { log "$name 加载成功"; return 0; }
		log "$name 加载失败（第 $n 次），1s 后重试"
		sleep 1
	done
	return 1
}

# ② 顺序不可换：父时钟 -> 上电 -> 缓存一致拷贝通道
load oes_fclk_on  "$KO_FCLK" || exit 1
load oes_wave_on2 "$KO_WAVE" || exit 1
# ★ c1278（2026-12-03）：codec-mm 是 896MB 动态 CMA 池，VPU 分配的缓冲物理地址
#   浮动（实测 0x7f114000），写死 0xa3000000 会让 vdi_write_memory 被范围检查
#   拒绝 ⇒ 每帧 -EIO。覆盖 1GB~4GB（整段物理内存上半）后编码正常。
load oes_vcopy2   "$KO_VCPY" "phys_base=0x40000000 region_size=0xc0000000" || exit 1

# ③ 校验：三个模块都必须在，否则视为失败（绝不留下"半上电"状态）
miss=""
for m in oes_fclk_on oes_wave_on2 oes_vcopy2; do
	lsmod | awk '{print $1}' | grep -qx "$m" || miss="$miss $m"
done
if [ -n "$miss" ]; then
	log "上电不完整，缺少:$miss ⇒ 拒绝 HEVC 会话"
	exit 1
fi

# 时钟 sanity：父时钟必须已使能
for c in fclk_div3 fclk_div4 fclk_div5 fclk_div7; do
	p=/sys/kernel/debug/clk/$c
	[ -d "$p" ] && log "$c en=$(cat $p/clk_enable_count 2>/dev/null) rate=$(cat $p/clk_rate 2>/dev/null)"
done

echo "ok $(date +%s)" > "$STATE"
log "编码器已上电，状态文件已写入 $STATE"
exit 0

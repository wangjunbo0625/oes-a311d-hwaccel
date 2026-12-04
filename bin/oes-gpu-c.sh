#!/bin/sh
# oes-gpu-c.sh —— 网心云 OES (Amlogic A311D / 飞牛 OS) GPU「C 方案」启用/回滚
#
# ============================ 原理 ============================
# 飞牛 fnOS 取 GPU 走 resmon_service/sysinfo_service -> libhwinfo.so:
#   hwinfo_init() -> gpu_init() -> amlogic 厂商 probe，只读两个固定路径：
#       /sys/class/misc/mali0/device/gpuinfo      (GPU 名称)
#       /sys/class/mpgpu/utilization              (利用率)
#   两者原本由**厂商 mali_kbase** 提供。但本机 kbase = ARM 官方 r21p0-01rel0，
#   与之 ABI 匹配的 Linux 用户态 blob 全渠道不存在（已确认），于是：
#       mali_kbase 在  -> 界面能显示 GPU，但没有 /dev/dri，EGL/GLES/Vulkan 全不可用
#       panfrost  在  -> /dev/dri + Mesa 全栈可用，但没有那两个节点，界面不显示 GPU
#   两者必须独占 ffe40000.gpu，无法共存。
#
# 本方案：用 panfrost 提供**真实**图形栈；用一个极小的内核模块
#   oes_faux_mali.ko 补出那两个 sysfs 节点（它不碰 GPU 硬件）。
#   -> 界面显示 + 应用层调用 同时成立。
#
# ============================ 用法 ============================
#   sh oes-gpu-c.sh              # 体检
#   sh oes-gpu-c.sh --apply      # 立即切换 + 写开机持久化
#   sh oes-gpu-c.sh --trial      # ★ 试验模式：写持久化 + 装自动回滚守卫，然后提示重启
#   sh oes-gpu-c.sh --commit     # 试验成功后确认（撤掉回滚守卫，保留 C 方案）
#   sh oes-gpu-c.sh --persist    # 只写开机持久化（不改当前运行时）
#   sh oes-gpu-c.sh --boot       # 供 systemd 开机调用（只做加载与确认）
#   sh oes-gpu-c.sh --uninstall  # 完全撤销（回到出厂态：GPU 不绑定任何驱动）
set -u

KVER="$(uname -r)"
SRCDIR="$(cd "$(dirname "$0")" && pwd)"
# .ko 查找：同目录优先，其次 /usr/local/oes-hwaccel/lib（install_callback 的落地点）
find_ko() {
    for c in "$SRCDIR/$1" "/usr/local/oes-hwaccel/lib/$1"; do
        [ -f "$c" ] && { printf '%s' "$c"; return 0; }
    done
    return 1
}
KO_FAUX="$(find_ko oes_faux_mali.ko || true)"
KO_PF="$(find_ko panfrost.ko || true)"

MODDIR_OES="/lib/modules/$KVER/updates/oes-hwaccel"
MODDIR_DRM="/lib/modules/$KVER/updates/drm"

CONF_MODPROBE="/etc/modprobe.d/oes-gpu-c.conf"
CONF_LOAD="/etc/modules-load.d/oes-gpu-c.conf"
SVC="/etc/systemd/system/oes-gpuc.service"
SVC_TRIAL="/etc/systemd/system/oes-gpu-trial.service"
STATE_DIR="/var/lib/oes-gpu"
STATE_FILE="$STATE_DIR/trial.state"
GPU_TOOL="/usr/local/oes-hwaccel/gpu/oes-gpu-compute"
GPU_LUT="/usr/local/oes-hwaccel/gpu/oes_lut3d_q16.bin"

# 旧版（厂商 mali 模式）遗留物，必须清理，否则会强制 modprobe mali_kbase
LEGACY="/etc/modprobe.d/oes-gpu-mali.conf /etc/modprobe.d/panfrost-oes.conf \
/etc/modules-load.d/mali_kbase.conf /etc/modules-load.d/panfrost.conf \
/etc/systemd/system/oes-gpu.service"

GPU_NODE="/sys/platform/../bus/platform/devices/ffe40000.gpu"
GPU_NODE="/sys/bus/platform/devices/ffe40000.gpu"
TRIM_SVCS="resmon_service sysinfo_service trim_sac mediasrv"
BIN_DST="/usr/local/oes-hwaccel/bin"

MODE="verify"
case "${1:-}" in
    --apply)       MODE="apply" ;;
    --trial)       MODE="trial" ;;
    --commit)      MODE="commit" ;;
    --trial-guard) MODE="trial-guard" ;;
    --persist)     MODE="persist" ;;
    --boot)        MODE="boot" ;;
    --uninstall)   MODE="uninstall" ;;
    ""|--verify)   MODE="verify" ;;
    *) echo "用法: $0 [--apply|--trial|--commit|--persist|--boot|--uninstall|--verify]"; exit 2 ;;
esac

log() { printf '[%s] %s\n' "$(date +'%H:%M:%S')" "$*"; }
hr()  { printf -- '----------------------------------------------------------------\n'; }
need_root() { [ "$(id -u)" = 0 ] || { echo "需要 root"; exit 1; }; }

mod_loaded() { lsmod | grep -q "^$1 "; }
cur_gpu_driver() { basename "$(readlink -f "$GPU_NODE/driver" 2>/dev/null)" 2>/dev/null; }

status() {
    hr; log "GPU C 方案 · 现状"; hr
    printf '内核            : %s\n' "$KVER"
    printf 'GPU 节点驱动    : %s\n' "$(cur_gpu_driver || echo 未绑定)"
    printf '已加载模块      : %s\n' "$(lsmod | awk '$1 ~ /^(mali_kbase|panfrost|oes_faux_mali|galcore)$/ {printf "%s ", $1}')"
    if [ -c /dev/mali0 ]; then
        printf '/dev/mali0      : 存在  gpuinfo = %s\n' "$(cat /sys/class/misc/mali0/device/gpuinfo 2>/dev/null)"
    else
        printf '/dev/mali0      : 不存在\n'
    fi
    printf 'mpgpu/utilization: %s\n' "$(cat /sys/class/mpgpu/utilization 2>/dev/null || echo 缺失)"
    if [ -e /dev/dri/renderD128 ]; then
        printf '/dev/dri        : %s\n' "$(ls /dev/dri | tr '\n' ' ')"
    else
        printf '/dev/dri        : 不存在（应用层 GL 不可用）\n'
    fi
    printf '开机配置        : %s\n' "$([ -f "$CONF_LOAD" ] && echo "已写 ($CONF_LOAD)" || echo 未配置)"
    printf '试验状态        : %s\n' "$(cat "$STATE_FILE" 2>/dev/null || echo 未试验)"
    if [ -x "$GPU_TOOL" ]; then
        _gl="$(timeout 60 "$GPU_TOOL" info 2>/dev/null | grep '^GL_RENDERER' | cut -d= -f2)"
        _sw="$(timeout 60 "$GPU_TOOL" info 2>/dev/null | grep '^software_render' | cut -d= -f2)"
        printf 'GPU 计算工具    : %s  renderer=%s  software=%s\n' "$GPU_TOOL" "${_gl:-?}" "${_sw:-?}"
    else
        printf 'GPU 计算工具    : 未安装 (%s)\n' "$GPU_TOOL"
    fi
    printf '遗留配置        : %s\n' "$(for f in $LEGACY; do [ -e "$f" ] && printf '%s ' "$f"; done)"
    hr
}

# 安全清空 driver_override：仅在 mali_kbase / panfrost 都未加载时执行
# （内核 driver core 在「驱动已加载 + override 被清空」时会立刻重探，可能死锁）
safe_clear_override() {
    for m in mali_kbase panfrost; do
        mod_loaded "$m" && { log "跳过清空 override：$m 仍加载中"; return 1; }
    done
    [ -e "$GPU_NODE/driver_override" ] || return 0
    echo "" > "$GPU_NODE/driver_override" && log "已清空 driver_override"
    return 0
}

unbind_gpu() {
    d="$(cur_gpu_driver)"
    case "$d" in
        mali|mali_kbase)
            # 厂商驱动：本内核上其 unbind(remove) 路径会内核 oops，绝不触碰。
            # 卸载时无需解绑 —— 移除 blacklist 后重启即回到出厂态。
            log "跳过解绑厂商驱动 $d（其 unbind 在本内核会 oops，重启后自然恢复）"
            return 0;;
    esac
    if [ -n "$d" ] && [ -d "/sys/bus/platform/drivers/$d" ]; then
        log "从驱动 $d 解绑 ffe40000.gpu"
        echo ffe40000.gpu > "/sys/bus/platform/drivers/$d/unbind" 2>/dev/null || true
    fi
}

install_modules() {
    mkdir -p "$MODDIR_OES" "$MODDIR_DRM"
    if [ -f "$KO_FAUX" ]; then
        install -m 0644 "$KO_FAUX" "$MODDIR_OES/oes_faux_mali.ko"
        log "已安装 $MODDIR_OES/oes_faux_mali.ko"
    else
        log "[警告] 缺 $KO_FAUX，无法安装伪造 mali0 模块"
        return 1
    fi
    if [ -f "$KO_PF" ]; then
        install -m 0644 "$KO_PF" "$MODDIR_DRM/panfrost.ko"
        log "已安装 $MODDIR_DRM/panfrost.ko"
    fi
    depmod -a "$KVER" 2>/dev/null || true
    return 0
}

write_persist() {
    log "写开机持久化"
    printf '# managed-by: oes-gpu-c\n# C 方案：panfrost 提供真实图形栈；oes_faux_mali 补出飞牛界面需要的\n# /dev/mali0+gpuinfo 与 /sys/class/mpgpu/utilization（不碰 GPU 硬件）。\n# 因此必须阻止厂商 mali_kbase 抢占 ffe40000.gpu。\nblacklist mali_kbase\n' > "$CONF_MODPROBE"
    printf 'panfrost\noes_faux_mali\n' > "$CONF_LOAD"
    log "已写 $CONF_MODPROBE / $CONF_LOAD"

    for f in $LEGACY; do
        if [ -e "$f" ]; then
            rm -f "$f" && log "已清理遗留 $f"
        fi
    done
    systemctl disable oes-gpu.service  >/dev/null 2>&1 || true

    mkdir -p "$BIN_DST"
    [ "$(readlink -f "$0")" = "$BIN_DST/oes-gpu-c.sh" ] || cp -f "$0" "$BIN_DST/oes-gpu-c.sh"
    chmod 0755 "$BIN_DST/oes-gpu-c.sh"

    cat > "$SVC" <<EOF
[Unit]
Description=OES A311D GPU C scheme (panfrost + faux mali0 for fnOS hwinfo)
After=systemd-modules-load.service
Before=resmon_service.service sysinfo_service.service multi-user.target

[Service]
Type=oneshot
RemainAfterExit=yes
ExecStart=$BIN_DST/oes-gpu-c.sh --boot
TimeoutStartSec=120

[Install]
WantedBy=multi-user.target
EOF
    systemctl daemon-reload
    systemctl enable oes-gpuc.service >/dev/null 2>&1 && log "已启用 oes-gpuc.service"
}

apply_runtime() {
    log "切换到 GPU C 方案（运行时）"

    if [ -c /dev/mali0 ] && [ -e /dev/dri/renderD128 ] && mod_loaded oes_faux_mali; then
        log "已处于 C 方案，无需切换"
        return 0
    fi

    # 清掉旧 service 避免它把 mali_kbase 又拉回来
    systemctl disable oes-gpu.service >/dev/null 2>&1 || true

    # ★★ 安全护栏（2026-10-03 实测结论，务必保留）★★
    #   厂商 mali_kbase / 其平台驱动 "mali" 的 remove(unbind) 路径在本内核上会
    #   段错误（内核 oops，调用进程被杀；已观察到伴随整机硬复位）。
    #   因此当它已绑定 ffe40000.gpu 时，**绝不**执行 unbind/rmmod，
    #   只写持久化配置，由下一次重启让 blacklist 生效后 panfrost 接管。
    d="$(cur_gpu_driver)"
    if mod_loaded mali_kbase || [ "$d" = "mali" ] || [ "$d" = "mali_kbase" ]; then
        if [ "${OES_GPU_FORCE_UNBIND:-0}" = "1" ]; then
            log "[警告] OES_GPU_FORCE_UNBIND=1：尝试强制解绑 $d（有崩溃风险）"
        else
            log "[GPU] 厂商 mali_kbase 已占用 GPU（driver=${d:-?}）"
            log "[GPU] 已写开机配置。★ 请重启一次以启用 GPU 硬件加速 ★"
            log "[GPU] （本内核上 unbind mali_kbase 会导致内核 oops，故不做现场切换）"
            return 2
        fi
    fi

    unbind_gpu
    mod_loaded oes_faux_mali && rmmod oes_faux_mali 2>/dev/null
    # ★★ v6.2.8：mali_kbase **任何情况下都不 rmmod** ★★
    #   真机 2026-12-01 16:39 实测：delete_module → cleanup_module+0x1c/0x1ae0
    #   → Unable to handle kernel NULL pointer dereference，模块永久停留 Unloading
    #   （refcnt=-1），无法再加载也无法卸载，只能重启。
    #   路径可能来自 --uninstall，也可能来自 OES_GPU_FORCE_UNBIND=1 的强制切换：
    #   两条路都在这里汇合，所以统一拦住。
    if mod_loaded mali_kbase; then
        log "[GPU] mali_kbase 保留至重启（本内核 rmmod 必 oops，交给重启清空）"
        log "[GPU] 配置已写，重启后由开机服务按目标栈接管"
        return 2
    fi
    mod_loaded panfrost      && rmmod panfrost      2>/dev/null
    sleep 1

    if mod_loaded mali_kbase || mod_loaded panfrost || mod_loaded oes_faux_mali; then
        log "[警告] 模块仍被占用，运行时切换失败 —— 已写持久化，重启后生效"
        return 1
    fi
    safe_clear_override

    modprobe panfrost 2>/dev/null || insmod "$MODDIR_DRM/panfrost.ko" 2>/dev/null
    sleep 1
    modprobe oes_faux_mali 2>/dev/null || insmod "$MODDIR_OES/oes_faux_mali.ko" 2>/dev/null
    sleep 1

    [ -e /dev/dri/renderD128 ] && log "panfrost OK (/dev/dri/renderD128)" || log "[警告] 无 /dev/dri/renderD128"
    if [ -c /dev/mali0 ]; then
        log "faux mali0 OK (gpuinfo = $(cat /sys/class/misc/mali0/device/gpuinfo 2>/dev/null))"
    else
        log "[警告] /dev/mali0 未出现"
        return 1
    fi
    return 0
}

restart_trim() {
    # hwinfo_init 是进程启动时一次性探测，切换后必须重启消费者才会重新读节点
    for s in $TRIM_SVCS; do
        systemctl list-unit-files 2>/dev/null | grep -q "^$s\.service" || continue
        systemctl restart "$s" 2>/dev/null && log "  restarted $s"
    done
}

# ---------------- 试验模式（自动回滚） ----------------
# 设计：重启后由 oes-gpu-trial.service 在 multi-user 之后跑 trial-guard：
#   · 120s 内 /dev/dri/renderD128 出现  => 试验成功，落 state=ok，撤守卫（保留 C 方案）
#   · 120s 仍没有                      => 判定 panfrost 在本机不可用，
#        自动移除 blacklist/加载配置 + 撤两个单元 + 重启一次 => 回到出厂态。
#   ★ 防循环：回滚动作只执行一次（写 state=reverted 后不再武装）。
write_trial_guard() {
    mkdir -p "$STATE_DIR"
    echo armed > "$STATE_FILE"
    cat > "$SVC_TRIAL" <<EOF
[Unit]
Description=OES GPU trial guard (auto-revert panfrost switch if it does not come up)
After=multi-user.target network-online.target
Wants=network-online.target

[Service]
Type=oneshot
ExecStart=$BIN_DST/oes-gpu-c.sh --trial-guard
TimeoutStartSec=420

[Install]
WantedBy=multi-user.target
EOF
    systemctl daemon-reload
    systemctl enable oes-gpu-trial.service >/dev/null 2>&1 \
        && log "已武装 oes-gpu-trial.service（开机后 120s 内无 /dev/dri 即自动回滚 + 重启）"
}

trial_guard_run() {
    need_root
    st="$(cat "$STATE_FILE" 2>/dev/null || echo none)"
    [ "$st" = "armed" ] || { log "trial-guard: 未武装 (state=$st)，跳过"; exit 0; }
    log "trial-guard: 等待 /dev/dri/renderD128（最长 120s）..."
    i=0
    while [ $i -lt 24 ]; do
        if [ -e /dev/dri/renderD128 ]; then
            echo ok > "$STATE_FILE"
            systemctl disable oes-gpu-trial.service >/dev/null 2>&1 || true
            log "trial-guard: panfrost 就绪 ✔（/dev/dri/renderD128），保留 C 方案"
            if [ -x "$GPU_TOOL" ]; then
                timeout 90 "$GPU_TOOL" info 2>&1 | while IFS= read -r _l; do log "  $_l"; done
            fi
            restart_trim
            exit 0
        fi
        i=$((i + 1)); sleep 5
    done
    log "trial-guard: 120s 内 /dev/dri 未出现 ⇒ 自动回滚"
    rm -f "$CONF_MODPROBE" "$CONF_LOAD" "$SVC_TRIAL"
    systemctl disable oes-gpuc.service oes-gpu-trial.service >/dev/null 2>&1 || true
    systemctl daemon-reload 2>/dev/null || true
    echo reverted > "$STATE_FILE"
    log "trial-guard: 已移除 GPU C 方案配置，10 秒后重启回出厂态"
    ( sleep 10; systemctl reboot ) >/dev/null 2>&1 &
    exit 0
}

case "$MODE" in
    verify)
        status
        ;;
    persist)
        need_root; install_modules; write_persist; status
        ;;
    trial)
        need_root
        install_modules || exit 1
        write_persist
        write_trial_guard
        hr; log "★ 试验模式已武装：重启后 120s 内 panfrost 没接上 GPU 就自动回滚并重启恢复 ★"
        log "★ 现在请重启设备（reboot）。重启后用:  oesgpu status  查看结果；确认可用后:  oesgpu --commit ★"
        hr; status
        ;;
    commit)
        need_root
        echo committed > "$STATE_FILE" 2>/dev/null || true
        systemctl disable oes-gpu-trial.service >/dev/null 2>&1 || true
        rm -f "$SVC_TRIAL"
        systemctl daemon-reload 2>/dev/null || true
        log "已确认 GPU C 方案（试验守卫已撤）"
        status
        ;;
    trial-guard)
        trial_guard_run
        ;;
    apply)
        need_root
        install_modules || exit 1
        write_persist
        apply_runtime; _rc=$?
        if [ "$_rc" = 2 ]; then
            hr; log "★ GPU C 方案已配置完成，需重启一次生效（重启后 panfrost + oes_faux_mali 自动接管）★"; hr
            exit 0
        fi
        restart_trim
        systemctl start oes-gpuc.service >/dev/null 2>&1 || true
        hr; status
        ;;
    boot)
        need_root
        modprobe panfrost 2>/dev/null || true
        modprobe oes_faux_mali 2>/dev/null || true
        sleep 1
        if [ -c /dev/mali0 ] && [ -e /dev/dri/renderD128 ]; then
            log "boot: C 方案就绪 (gpuinfo=$(cat /sys/class/misc/mali0/device/gpuinfo 2>/dev/null))"
        else
            log "boot: 未就绪，尝试现场修复"
            apply_runtime || true
        fi
        exit 0
        ;;
    uninstall)
        need_root
        log "回滚 GPU C 方案（回到出厂态：GPU 不绑定任何驱动）"
        for f in "$CONF_MODPROBE" "$CONF_LOAD" "$SVC" "$SVC_TRIAL"; do
            [ -e "$f" ] && rm -f "$f" && log "已删除 $f"
        done
        [ -e "$STATE_FILE" ] && echo reverted > "$STATE_FILE"
        systemctl disable oes-gpuc.service oes-gpu-trial.service >/dev/null 2>&1 || true
        systemctl daemon-reload 2>/dev/null || true
        # ★★ v6.2.8：本段原先逐个 rmmod，其中 rmmod mali_kbase 在真机上直接把内核打崩。
        #   2026-12-01 实测（应用中心升级编排）：dmesg 记录
        #     Comm: rmmod -> cleanup_module+0x1c/0x1ae0 [mali_kbase] -> __arm64_sys_delete_module
        #     -> Unable to handle kernel NULL pointer dereference
        #   结果 mali_kbase 永久卡在 Unloading（refcnt=-1），module_mutex 被占，
        #   紧接着的安装回调只能 ABORT，整机要断电才恢复。
        #   本文件 apply 路径早就写明「本内核上 unbind/rmmod mali_kbase 会内核 oops」，
        #   uninstall 路径却照做，自相矛盾 —— 这里统一改为「保留至重启」。
        #   卸载流程末尾必然重启，模块由重启清空，无需现场卸。
        for _m in oes_faux_mali panfrost mali_kbase; do
            mod_loaded "$_m" && log "$_m 保留至重启（本内核 rmmod 会 oops，交给重启清空）"
        done
        unbind_gpu
        safe_clear_override
        rm -f "$MODDIR_OES/oes_faux_mali.ko" "$MODDIR_DRM/panfrost.ko"
        depmod -a "$KVER" 2>/dev/null || true
        restart_trim
        log "已回滚"
        status
        ;;
esac

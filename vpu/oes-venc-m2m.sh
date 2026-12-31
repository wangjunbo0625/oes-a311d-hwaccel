#!/bin/bash
# OES A311D VPU 硬编栈启动：oes_venc_m2m.ko（/dev/video0 V4L2 M2M 编码节点）
#   + oes-vencd 守护进程（长驻，持 /dev/amvenc_avc 会话 + video-lut 直写）。
#
# 前提：DTB 已注入 amvenc_avc 节点且已重启（install_callback 4.6 节负责）。
# 开机时序（v3.8.1 修复）：本服务与 oes-vpu-dec.service 同受 multi-user.target
#   拉起，实测存在「本服务先跑、解码栈尚未就绪」的竞态（venc-enc 12:37:45 启动
#   时 /dev/amvenc_avc 尚未出现，等 60s 后 exit 0 放弃 -> 整机重启后硬编栈永不
#   启动，飞牛影视报「没有硬件」）。现改为自包含：先短等，再用 vpu-load.sh 主动
#   补齐（该脚本幂等），仍不可用则非 0 退出交给 systemd 重试（Restart=on-failure）。

wait_enc() {   # $1=最多等待秒数
    local i
    for i in $(seq 1 "${1:-10}"); do
        [ -e /dev/amvenc_avc ] && return 0
        sleep 1
    done
    return 1
}

# 1) 短等：给并行启动的 oes-vpu-dec.service 机会
wait_enc 10 || {
    # 2) 主动补齐解码栈（幂等：已加载的模块 modprobe 会直接返回）
    [ -x /usr/local/oes-hwaccel/vpu-load.sh ] && /usr/local/oes-hwaccel/vpu-load.sh >/dev/null 2>&1
    wait_enc 60 || {
        echo "oes-venc: /dev/amvenc_avc 不可用（DTB 未注入或未重启），非 0 退出将由 systemd 重试"
        exit 1
    }
}

# 模块加载（已加载则忽略）
#
# ★ v4.2.0：fast_dispatch=1 启用「8 槽环形任务队列 + 入队后立即 job_finish 快速派发」。
#   这是修复「两路并发码率涨 10 倍 / 第 2 路每帧重开会话」的内核侧基础。
#   设 fast_dispatch=0 可退回旧的单任务锁步行为（仅排障用，会显著降吞吐）。
#   enable=1     打开编码启用开关
#   max_instances=3  与硬件 work queue 数一致（encode max instance: 3）
#
# ★ v4.9.3：QUERYCAP 的 card 名可定制（可选，默认关闭）
#   【先看清边界】飞牛「硬件加速」页面显示的转码设备名，是 mediasrv 里的
#   **硬编码通用名** "V4L2 Mem2Mem Video Codec"（实测 strings 可见），
#   **不是**本模块 VIDIOC_QUERYCAP 的 card 字段。所以改这里**不会**让飞牛界面
#   变成 "V4L2 Amlogic G12B HCODEC"。本参数的真实用途：让
#   v4l2-ctl --info / ffmpeg -f v4l2 / 第三方应用看到更可读的设备名。
#   ★ v5.4.0 起：界面显示名已由 install_callback §4.85 直接改 mediasrv 二进制
#     解决（等长替换 0x19AAB8 的 19 字节，界面即显示 "V4L2 Amlogic G12B HCODEC"）。
#     本参数与那个补丁**互不相干**，仅影响 V4L2 层的可读性，按需使用即可。
#   用法：自建 /etc/default/oes-hwaccel 并写 OES_CARD_NAME=<名字>（不含空格）
#   ⚠ 限制：insmod 的模块参数由内核按空格分词 ⇒ **含空格的名字传不进去**
#     （实测 card_name="V4L2 Amlogic G12B HCODEC" 只得到 "V4L2"）。
#     含空格时本脚本直接忽略并提示，避免带一个半截名字进内核。
#   未设置 = 不传参 = 模块用内置名 "Amlogic A311D H.264 Encoder (M2M)"。
OES_CARD_ARG=""
if [ -r /etc/default/oes-hwaccel ]; then
    . /etc/default/oes-hwaccel
    case "${OES_CARD_NAME:-}" in
        "") ;;
        *[[:space:]]*)
            echo "oes-venc: OES_CARD_NAME 含空格，insmod 无法传达（内核按空格分词），已忽略：${OES_CARD_NAME}" ;;
        *) OES_CARD_ARG="card_name=${OES_CARD_NAME}" ;;
    esac
fi

insmod /usr/local/oes-hwaccel/oes_venc_m2m.ko enable=1 fast_dispatch=1 $OES_CARD_ARG 2>/dev/null
if ! grep -q oes_venc_m2m /proc/modules; then
    echo "oes-venc: oes_venc_m2m.ko 加载失败"
    exit 1
fi

# v6.4.4：任务通道节点保持内核默认 0600（仅 root 守护进程与 CLI 可用）
[ -e /dev/oes-vencd ] && chmod 0600 /dev/oes-vencd 2>/dev/null

# ★ v4.3.0 修复（第三方实测缺陷⑥：日志占用）：
#   旧版此处**写死 `-v`**，daemon 每帧打印一行 → 实测开机数小时
#   /var/log/oes-vencd.log 涨到 1.4GB，把根分区（6.2G）写满，
#   甚至连带导致后续 cp/部署静默失败（写过 0 字节文件）。
#   现改为：默认**不开 verbose**；仅当 /etc/default/oes-hwaccel 里
#   显式设置 OES_VENC_VERBOSE=1 时才带 -v（排障用）。
OES_VERBOSE_FLAG=""
[ -r /etc/default/oes-hwaccel ] && . /etc/default/oes-hwaccel
case "${OES_VENC_VERBOSE:-0}" in
    1|yes|true|on) OES_VERBOSE_FLAG="-v" ;;
esac

# ★ 2026-11-12 兜底：确保 Wave420L 已上电（幂等）。
#   oes-hevc-power.service 因 /vol1 挂载竞争可能整段跳过，导致编码器未上电；
#   此时任何 HEVC 请求都会让 AXI 挂死、整机楔死。这里在启动守护进程前
#   再补一次（脚本内部自带 180s 等待与状态文件），彻底消除时序依赖。
if [ -x /usr/local/oes-hwaccel/oes-hevc-load.sh ]; then
    /usr/local/oes-hwaccel/oes-hevc-load.sh 2>&1 | sed 's/^/oes-venc: /'
fi

# 前台运行守护进程（systemd Type=simple；exec 保证信号直达）
exec /usr/local/oes-hwaccel/oes-vencd $OES_VERBOSE_FLAG

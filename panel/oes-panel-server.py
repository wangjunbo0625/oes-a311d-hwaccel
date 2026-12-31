#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""OES 实时状态面板后端（v4）
- 静态页面：/、/style.css、/app.js
- 数据接口：/api/status   CPU / 内存 / GPU / VPU
- VPU 占用为真实测量：
    * 帧率：轮询 amvdec_*.decode_frame_count 的差值（每核一个计数，求和后差分）
    * 分辨率：/sys 里 amvdec_h265_v4l / amvdec_mh264_v4l **没有** frame_width /
      frame_height 参数（只有 avs2 / vp9 有），这是 v5.9.37 恒 0% 的根因：
      w=h=0 → 像素数兜底成 1 → load = 100*fps/3.2e8 ≈ 0.00003%。
      v4 改为从 dmesg 的 amlv4l 打印 `visible(W x H), ... bitdepth(N)` 取，
      并在「idle→active 跳变」时强制抓一次（那次打印必然属于当前会话）。
    * 活跃判据：/sys/class/vdec/core 含 VDEC_STATUS_ACTIVE / clock_level 非零 /
      帧计数在增长，三者任一。
    * 基准：按分辨率分档的实测像素率（720p 373fps、1080p 158fps、4K8bit 55fps 标定），
      再乘编码格式系数（AVS2 效率低于 HEVC）。
- 允许跨源（CORS），供飞牛资源管理页内的注入卡片调用。

端口默认 9099；飞牛 nginx 通过 /oes-panel-api/ 反代到本服务 /api/。
"""
import os, re, time, json, glob, socket, threading, collections, subprocess, hmac, pwd
from http.server import BaseHTTPRequestHandler, HTTPServer, ThreadingHTTPServer
import socketserver

PORT = int(os.environ.get('OES_PANEL_PORT', '9099'))
# v6.4.4 安全加固：TCP 9099 默认只绑回环，不再对局域网/公网开放；
# 公网访问请走飞牛大门（nginx /app/trim.hwaccel-a311d/panel -> unix socket），
# 桌面总览卡片改读同源 /appui/oes-panel/status.json。
BIND = os.environ.get('OES_PANEL_BIND', '127.0.0.1')
PANEL_TOKEN_FILE = '/usr/local/oes-hwaccel/etc/panel.token'


def _panel_token():
    """本机直连口令：0600 root 可读，首次启动随机生成，升级不轮换。"""
    try:
        with open(PANEL_TOKEN_FILE) as f:
            t = f.read().strip()
            if len(t) >= 16:
                return t
    except Exception:
        pass
    try:
        t = os.urandom(24).hex()
        os.makedirs(os.path.dirname(PANEL_TOKEN_FILE), exist_ok=True)
        fd = os.open(PANEL_TOKEN_FILE, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
        with os.fdopen(fd, 'w') as f:
            f.write(t + chr(10))
        os.chmod(PANEL_TOKEN_FILE, 0o600)
        return t
    except Exception:
        return ''
APPNAME = 'trim.hwaccel-a311d'
APP_PREFIX = '/app/' + APPNAME + '/panel'
APPDEST = os.environ.get('TRIM_APPDEST') or '/vol1/@appcenter/' + APPNAME
APP_SOCK = os.path.join(APPDEST, 'app.sock')
CHECK_SCRIPT = '/usr/local/oes-hwaccel/bin/oes-hwcheck.py'
REPORT_FILE = '/vol1/1000/Download/OES硬件全通检测报告.txt'
_check_state = {'running': False, 'done': False, 'ts': 0, 'result': None, 'error': ''}
WEBDIR = os.environ.get('OES_PANEL_WEB', '/usr/local/oes-hwaccel/panel')
# 同源 JSON 数据通道（v5.9.31）
# 飞牛会监视 /usr/trim/www，任何改动都会触发整站回滚 + nginx 重启，所以不能写 www。
# 改用 nginx 已存在的 `location /appui { alias /vol0/@appui; }`：
# 在 /vol0/@appui/oes-panel 上挂一个 tmpfs，把状态写成 status.json，
# 前端同源 GET /appui/oes-panel/status.json 即可拿到数据（不需要额外端口、不需要改 nginx）。
# tmpfs 由本服务启动时自动挂载，重启后自动恢复。
CH_DIR = '/run/oes-vpu-srv'
CH_TARGET = '/vol0/@appui/oes-panel'
WWW_JSON = os.environ.get('OES_PANEL_WWW_JSON', '') or os.path.join(CH_TARGET, 'status.json')

# ---------------------------------------------------------------- CPU
_prev = None
_cpu_lock = threading.Lock()

def read_cpu():
    global _prev
    def snap():
        for ln in open('/proc/stat').read().splitlines():
            if ln.startswith('cpu '):
                return [int(x) for x in ln.split()[1:9]]
        return None
    f = snap()
    with _cpu_lock:
        if _prev is None:
            _prev = f
            time.sleep(0.2)
            f = snap()
        if f is None or _prev is None:
            return 0.0
        d = [f[i] - _prev[i] for i in range(8)]
        _prev = f
    total = sum(d)
    if total <= 0:
        return 0.0
    return round(100.0 * (total - d[3] - d[4]) / total, 1)


# ---------------------------------------------------------------- 内存
def read_mem():
    s = open('/proc/meminfo').read()
    t = int(re.search(r'MemTotal:\s+(\d+)', s).group(1))
    a = int(re.search(r'MemAvailable:\s+(\d+)', s).group(1))
    used = t - a
    return {
        'percent': round(100.0 * used / t, 1),
        'used_gb': round(used / 1048576, 1),
        'total_gb': round(t / 1048576, 1),
    }


# ---------------------------------------------------------------- 温度
def read_temp():
    for p in ('/sys/class/thermal/thermal_zone0/temp',
              '/sys/class/thermal/thermal_zone1/temp'):
        try:
            v = int(open(p).read().strip())
            return round(v / 1000.0, 1) if v > 1000 else round(float(v), 1)
        except Exception:
            pass
    return None


# ---------------------------------------------------------------- GPU
GPU_MAX_HZ = 800000000   # OPP 最高档 799999987
GPU_MIN_HZ = 285714281   # OPP 最低档 285714281

# v5.9.39：GPU「占用」不能只看频率档位。
# 事故（朋友机 fnOS 1.2.1102）：相册识别跑 NPU，NPU/GPU/VPU 共享电源域被拉到
# 满频，原生 libhwinfo 按「当前频率÷满频」算出 100%，但 lsof /dev/dri/renderD128
# 与 /dev/mali0 全空 —— GPU 核心根本没在算，界面却显示 GPU 100%。
# 判据：没有任何进程持有 GPU 节点 ⇒ 真实占用必须是 0，频率再高也不算占用。
_GPU_NODES = ('renderD128', 'card0', 'mali0')


def _gpu_has_client():
    """是否有进程真的打开了 GPU 设备节点（/proc/*/fd，不依赖 lsof）"""
    try:
        import glob as _g
        for fd in _g.glob('/proc/[0-9]*/fd/*'):
            try:
                target = os.readlink(fd)
            except Exception:
                continue
            for n in _GPU_NODES:
                if target.endswith('/' + n):
                    return True
    except Exception:
        pass
    return False

def _gpu_cur_hz():
    """当前 GPU 频率（Hz）。优先 galcore mpgpu sysfs（单位 MHz），回退 clk debugfs。"""
    try:
        v = int(open('/sys/class/mpgpu/cur_freq').read().strip())
        if v > 0:
            return v * 1000000 if v < 100000 else v
    except Exception:
        pass
    try:
        return int(open('/sys/kernel/debug/clk/mali/clk_rate').read().strip())
    except Exception:
        return 0


def _mali_bound():
    """GPU 是否由厂商 mali_kbase 驱动（OESP/OES Plus）。三者实测定量：
    设备0(OES/A311D)：panfrost 绑定，mali 未绑定，mpgpu 无有效值；
    设备1/2(OESP/S922X)：mali 绑定，panfrost 未绑定，mpgpu 有 utilization。"""
    try:
        return os.path.exists('/sys/bus/platform/drivers/mali/ffe40000.gpu')
    except Exception:
        return False


def _mpgpu_util():
    """厂商 mali_kbase 的真实利用率（百分比）。OESP 上这是唯一可信的 GPU 占用源：
    /sys/class/mpgpu/utilization 0~100。读不到返回 None 交给后续兜底。"""
    try:
        v = float(open('/sys/class/mpgpu/utilization').read().strip().split()[0])
        return max(0.0, min(100.0, v))
    except Exception:
        return None


def _mpgpu_is_real():
    """oes_mpgpu_real 在役 → /sys/class/mpgpu/utilization 是 panfrost devfreq
    真实忙闲比（busy_time/total_time），与飞牛系统 UI 读同一份数据。"""
    return os.path.exists('/sys/module/oes_mpgpu_real')


GALCORE_LOAD = '/sys/kernel/debug/galcore/load'


def read_npu():
    """NPU 占用（%）。与飞牛系统 UI 同源：libhwinfo 对 Amlogic Vivante/ADLA NPU
    读的就是 /sys/kernel/debug/galcore/load（格式 'load : N%'）。
    返回 (百分比或 None, 数据源)。"""
    try:
        with open(GALCORE_LOAD) as _f:
            s = _f.read()
        m = re.search(r'load\s*:\s*([0-9]+(?:\.[0-9]+)?)\s*%', s)
        if m:
            return max(0.0, min(100.0, float(m.group(1)))), 'galcore-load'
    except Exception:
        pass
    return None, 'none'


def read_gpu():
    """返回 (占用%, 数据源, 当前频率Hz)

    1) devfreq 有 busy_time → 真占用（内核直接暴露 busy_time 的情况）
    1b) oes_mpgpu_real 在役 → 读 /sys/class/mpgpu/utilization（panfrost devfreq
        真实忙闲比，飞牛系统 UI 同源，保证两处显示一致）
    2) 厂商 mali_kbase：优先 /sys/class/mpgpu/utilization（真占用，OESP 走这条）
    3) 都没有则退回「频率档位占比」= cur_freq / 最高 OPP
    """
    for d in glob.glob('/sys/class/devfreq/*'):
        try:
            busy = int(open(d + '/busy_time').read().strip())
            total = int(open(d + '/total_time').read().strip())
            if total > 0:
                return round(100.0 * busy / total, 1), os.path.basename(d), _gpu_cur_hz()
        except Exception:
            pass
    hz = _gpu_cur_hz()
    # ★ A311D 现役：oes_mpgpu_real 把 panfrost devfreq 的真实忙闲比汇总到
    #   /sys/class/mpgpu/utilization —— 与飞牛系统 UI 读的是同一个文件。
    if _mpgpu_is_real():
        u = _mpgpu_util()
        if u is not None:
            return round(u, 1), 'mpgpu-devfreq', hz
    # ★ OESP（无 /dev/dri、只有 /dev/mali0）：读厂商 mpgpu 真实利用率
    if _mali_bound():
        u = _mpgpu_util()
        if u is not None:
            return round(u, 1), 'mpgpu-util', hz
    # ★ 关键：先判「有没有进程真在用 GPU」。共享电源域被 NPU 拉频时，
    #   频率很高但 GPU 核心空转，此时必须报 0，不能报频率档位。
    if not _gpu_has_client():
        return 0.0, 'idle(no-client)', hz
    if hz > 0:
        # 有客户端时才用频率档位映射做近似（devfreq 无 busy_time 时的兜底）
        pct = 100.0 * (hz - GPU_MIN_HZ) / (GPU_MAX_HZ - GPU_MIN_HZ)
        return round(max(0.0, min(100.0, pct)), 1), 'freq(client)', hz
    if os.path.exists('/dev/mali0'):
        return 0.0, 'mali_kbase', 0
    return 0.0, 'none', 0


# ---------------------------------------------------------------- VPU
# 硬件解码峰值像素率，按分辨率分档（本机实测标定，单位 px/s）：
#   720p  HEVC 8bit  373fps → 3.44e8   （2026-11-23 实测）
#   1080p HEVC       158fps → 3.28e8   （历史实测）
#   4K    HEVC 8bit   55fps → 4.56e8   （4K 可跑更多核，像素率上限更高）
PEAK_PX_BANDS = (
    (7000000, 4.60e8),   # >= 4K
    (1800000, 3.35e8),   # 1080p ~ 2.6MP
    (700000,  3.45e8),   # 720p ~ 0.92MP
    (0,       3.20e8),   # SD
)
# 编码格式效率系数（相对 HEVC；<1 表示同分辨率下单帧更吃硬件）
CODEC_K = {
    'hevc': 1.00, 'h265': 1.00,
    'avs2': 0.55,      # 1080p 仅 88fps 实测
    'mavs': 0.55,
    'vp9':  0.85,
    'h264': 1.05, 'mh264': 1.05,
    'vc1':  0.90,
    'mpeg4': 0.80, 'mmpeg4': 0.80,
    'mpeg12': 0.70, 'mmpeg12': 0.70,
    'mjpeg': 0.90, 'mmjpeg': 0.90,
}
CODEC_KEYS = tuple(CODEC_K)

_vpu_lock = threading.Lock()
_vpu_state = {
    'active': False, 'codec': '', 'w': 0, 'h': 0, 'depth': 8, 'fps': 0.0,
    'load': 0.0, 'channels': 0, 'state': 'idle', 'clock': 0, 'hw': 0,
}
_vpu_prev = {'count': None, 'ts': None}
_vpu_hist = collections.deque(maxlen=40)      # (ts, frame_count)
_vpu_hold = {'fps': 0.0, 'ts': 0.0}
_vpu_idle = {'n': 0}                          # 连续空闲计数（迟滞，防闪烁）
_vpu_stall = {'cnt': -1, 'n': 0}             # v5.9.37: 帧计数连续不变=解码已停（amvdec 计数不归零）
_vpu_ema = {'load': 0.0, 'fps': 0.0}          # 显示值平滑（EMA），避免逐帧毛刺
_vpu_res = {'w': 0, 'h': 0, 'depth': 8}        # v5.9.39: 缓存最近一次有效分辨率/位深（来自 dmesg）
# v6.2.6: 负载历史（0.5s 一点，300 点 = 2.5 分钟）。给前端 VPU 页签画原生面积图用，
# 这样一打开就有完整曲线，不必让浏览器自己攒点（首屏空窗）。空闲点也照记，曲线不断层。
_vpu_load_hist = collections.deque(maxlen=300)   # (ts, load%)

VDEC_STATUS = '/sys/class/vdec/vdec_status'


# v5.9.37: V4L2 mem2mem 硬解不写 /sys/class/vdec/vdec_status（恒 No vdec.），
# 但 amvdec_*.decode_frame_count 是真实解码帧计数（实测 5s*25fps=124 帧、vdec 中断 +126）。
# 改用各 amvdec 模块的 decode_frame_count 求和作为帧计数，codec 由非零模块推断。
_AMVDEC_CODECS = [
    ('amvdec_mh264_v4l', 'h264'),
    ('amvdec_h265_v4l',  'hevc'),
    ('amvdec_avs2_v4l',  'avs2'),
    ('amvdec_vp9_v4l',   'vp9'),
    ('amvdec_mmpeg4_v4l','mpeg4'),
    ('amvdec_mmpeg12_v4l','mpeg12'),
    ('amvdec_mavs_v4l',  'mavs'),
    ('amvdec_mmjpeg_v4l','mjpeg'),
    ('amvdec_vc1_v4l',   'vc1'),
]

def _read_param(path):
    try:
        return open(path).read().strip()
    except Exception:
        return ''

def _parse_amvdec():
    """返回 (codec, w, h, total_frames, channels) 或 None。
    从 /sys/module/amvdec_*/parameters/decode_frame_count 取真实 VPU 解码计数。"""
    total = 0
    active_codec = ''
    active_mod = ''
    for mod, codec in _AMVDEC_CODECS:
        raw = _read_param('/sys/module/%s/parameters/decode_frame_count' % mod)
        if not raw:
            continue
        try:
            vals = [int(x) for x in raw.replace(',', ' ').split()]
        except Exception:
            continue
        n = sum(vals)
        if n > 0:
            total += n
            if not active_codec:
                active_codec, active_mod = codec, mod
    if not active_mod:
        return ('', 0, 0, 0, 0)
    # ★ v4/v5.9.39：amvdec_h265_v4l 与 amvdec_mh264_v4l **没有** frame_width /
    #   frame_height 参数（只有 avs2/vp9 有），v4l2m2m 路径也不写 buf_alloc_*。
    #   旧代码在这里读到 0 → 像素数兜底成 1 → load 恒 0.00003%，这是「VPU 永远 0%」的根因。
    #   分辨率统一由 _dmesg_res() 从 amlv4l 的 visible(W x H) 取。
    w, h = _vpu_res['w'], _vpu_res['h']
    return (active_codec, w, h, total, 1)


def _dmesg_res():
    """从 dmesg 的 amlv4l 行取最近一次解码分辨率与位深。

    驱动每次开新解码会话都会打印：
      [amlv4l]:[444]: Parse from ucode, visible(3840 x 2160), coded(3840 x 2176),
                      scan:P, bitdepth(10), DW/TW(1, 0)
    行首 [秒数] 是 boot 相对时间，配合 /proc/uptime 可算新鲜度。
    返回 (w, h, depth) 或 None。
    """
    try:
        out = subprocess.run(['dmesg'], capture_output=True, text=True, timeout=3).stdout
    except Exception:
        return None
    if not out:
        return None
    best = None
    for ln in out.splitlines():
        if 'visible(' not in ln or 'amlv4l' not in ln:
            continue
        m = re.search(r'visible\(\s*(\d+)\s*x\s*(\d+)\s*\)', ln)
        if not m:
            continue
        dm = re.search(r'bitdepth\((\d+)\)', ln)
        ts = re.match(r'\[\s*([0-9.]+)\]', ln)
        best = (int(m.group(1)), int(m.group(2)),
                int(dm.group(1)) if dm else 8,
                float(ts.group(1)) if ts else 0.0)
    if not best or not (best[0] and best[1]):
        return None
    return best[0], best[1], best[2]


def _dmesg_age(ts):
    """dmesg 时间戳（boot 秒）距今多少秒"""
    try:
        up = float(open('/proc/uptime').read().split()[0])
        return max(0.0, up - ts)
    except Exception:
        return 0.0


def _dec_active():
    """VPU 是否正在解码：core 状态 / 时钟 / 三源任一"""
    core = _read_param('/sys/class/vdec/core')
    if 'VDEC_STATUS_ACTIVE' in core:
        return True, core
    return False, core


def _parse_vdec():
    """兼容包装：优先 amvdec 真实计数，回退原 vdec_status。"""
    r = _parse_amvdec()
    if r and r[3] > 0:
        return r
    # 回退：老路径（部分固件 vdec_status 有数据）
    try:
        txt = open(VDEC_STATUS).read()
    except Exception:
        return ('', 0, 0, 0, 0)
    if 'No vdec' in txt or 'channel 0 statistics' not in txt:
        return ('', 0, 0, 0, 0)
    codec = ''
    m = re.search(r'device name\s*:\s*(\S+)', txt)
    if m:
        codec = m.group(1)
    w = int(re.search(r'frame width\s*:\s*(\d+)', txt).group(1)) if re.search(r'frame width\s*:\s*(\d+)', txt) else 0
    h = int(re.search(r'frame height\s*:\s*(\d+)', txt).group(1)) if re.search(r'frame height\s*:\s*(\d+)', txt) else 0
    cnt = int(re.search(r'frame count\s*:\s*(\d+)', txt).group(1)) if re.search(r'frame count\s*:\s*(\d+)', txt) else 0
    ch = len(re.findall(r'vdec channel \d+ statistics', txt))
    return (codec, w, h, cnt, ch)


def _clock_mhz():
    try:
        vals = [l.strip() for l in open('/sys/class/vdec/clock_level').read().splitlines() if l.strip()]
        return max([int(v.replace('MHZ', '')) for v in vals] or [0])
    except Exception:
        return 0


def _codec_key(codec):
    c = codec.lower()
    for k in CODEC_KEYS:
        if k in c:
            return k
    m = re.search(r'amvdec_([a-z0-9]+)', c)
    return m.group(1) if m else ''


def _mounted_at(path):
    try:
        with open('/proc/mounts') as f:
            for line in f:
                parts = line.split()
                if len(parts) > 1 and parts[1] == path:
                    return True
    except Exception:
        pass
    return False


def ensure_channel():
    """保证 /vol0/@appui/oes-panel 是一个可写的 tmpfs（幂等，失败不影响服务）"""
    try:
        os.makedirs(CH_DIR, exist_ok=True)
        if not os.path.isdir(CH_TARGET):
            return False
        if _mounted_at(CH_TARGET):
            return True
        if not _mounted_at(CH_DIR):
            os.system('mount -t tmpfs -o size=4m,mode=755 oes-vpu-srv %s >/dev/null 2>&1' % CH_DIR)
        rc = os.system('mount --bind %s %s >/dev/null 2>&1' % (CH_DIR, CH_TARGET))
        return _mounted_at(CH_TARGET)
    except Exception:
        return False


def _publish_www(payload):
    """把 VPU 数据写到飞牛 www 根，供「资源管理」页同源 fetch（原子替换）"""
    try:
        if not WWW_JSON:
            return
        d = os.path.dirname(WWW_JSON)
        if not os.path.isdir(d):
            return
        tmp = WWW_JSON + '.tmp'
        with open(tmp, 'w') as f:
            json.dump(payload, f, separators=(',', ':'))
        os.chmod(tmp, 0o640)
        try:
            _gid = pwd.getpwnam('www-data').pw_gid
            os.chown(tmp, 0, _gid)
        except Exception:
            pass
        os.replace(tmp, WWW_JSON)
    except Exception:
        pass


def _publish_full():
    """统一发布：VPU + GPU 真实占用，同源 status.json 一份搞定。
    三个采样分支都调它，避免漏改某个 continue 分支导致前端拿不到 gpu。"""
    try:
        _g, _gs, _ghz = read_gpu()
        _np, _nps = read_npu()
        _pl = read_vpu()
        _pl.update(gpu=round(_g, 1), gpu_src=_gs,
                   gpu_mhz=round(_ghz / 1000000) if _ghz else 0,
                   npu=(round(_np, 1) if _np is not None else None), npu_src=_nps)
    except Exception:
        _pl = read_vpu()
    # v6.2.6: 每个采样周期追加一个负载点（三个分支都走这里，空闲/异常也会留痕，
    # 曲线不会因为中间空闲而断开）。前端 VPU 页签直接读这个序列画面积图。
    try:
        _vpu_load_hist.append((round(time.time(), 1),
                               round(float(_pl.get('load') or 0.0), 1)))
    except Exception:
        pass
    _pl['hist'] = list(_vpu_load_hist)
    _publish_www(_pl)


def vpu_sampler():
    """0.5 秒采样
    - fps：decode_frame_count（每核一个计数，求和后差分）最近 2 秒的增量
    - 分辨率/位深：dmesg 里 amlv4l 的 `visible(W x H) ... bitdepth(N)`
      （amvdec_h265_v4l / mh264 模块没有 frame_width 参数，这是旧版恒 0% 的根因）
    - 活跃：帧计数增长优先；/sys/class/vdec/core 的 ACTIVE 与 clock_level 作佐证
    """
    last_dmesg = 0.0
    prev_active = False
    while True:
        try:
            now = time.time()
            r = _parse_vdec()
            if not r:
                with _vpu_lock:
                    _vpu_state.update(active=False, state='unavailable', load=0.0, fps=0.0, channels=0, hw=0)
                _vpu_hist.clear()
                # v5.9.39：early-continue 分支也要带 GPU（本机 /sys/class/vdec
                # 不暴露时长期走这里，漏改会导致前端拿不到 gpu 字段）
                try:
                    _g, _gs, _ghz = read_gpu()
                    _pl = read_vpu()
                    _pl.update(gpu=round(_g, 1), gpu_src=_gs,
                               gpu_mhz=round(_ghz / 1000000) if _ghz else 0)
                except Exception:
                    _pl = read_vpu()
                _publish_full()
                time.sleep(0.5)
                continue

            codec, _w, _h, cnt, ch = r

            # --- 停滞判定：计数连续 3 次（1.5s）不变 = 解码已停（amvdec 计数不归零）
            if cnt == _vpu_stall['cnt']:
                _vpu_stall['n'] += 1
            else:
                _vpu_stall['cnt'], _vpu_stall['n'] = cnt, 0
            stalled = _vpu_stall['n'] >= 3

            core_active, _core = _dec_active()
            clk = _clock_mhz()
            # 帧计数在涨就一定是解码中；core/clock 只作佐证（部分固件不暴露）
            active = (not stalled) and cnt > 0

            # --- 分辨率：idle→active 跳变必抓（那次打印必然属于当前会话），平时 2s 复查
            if active and not prev_active:
                d = _dmesg_res()
                if d:
                    _vpu_res['w'], _vpu_res['h'], _vpu_res['depth'] = d
                    last_dmesg = now
            elif now - last_dmesg >= 2.0:
                last_dmesg = now
                if active:
                    d = _dmesg_res()
                    if d:
                        _vpu_res['w'], _vpu_res['h'], _vpu_res['depth'] = d
            prev_active = active

            if not active:
                with _vpu_lock:
                    _vpu_state.update(active=False, codec='', w=0, h=0, fps=0.0,
                                      load=0.0, channels=0, state='idle', clock=clk, hw=0)
                _vpu_hist.clear()
                _vpu_ema['load'] = _vpu_ema['fps'] = 0.0
                _vpu_hold['fps'] = 0.0
                _publish_full()
                time.sleep(0.5)
                continue

            w = _vpu_res['w'] or _w
            h = _vpu_res['h'] or _h
            depth = _vpu_res['depth']

            # --- 帧计数历史（计数变小 = 新会话，清空重来）
            if _vpu_hist and cnt < _vpu_hist[-1][1]:
                _vpu_hist.clear()
            _vpu_hist.append((now, cnt))
            while len(_vpu_hist) > 2 and now - _vpu_hist[0][0] > 2.0:
                _vpu_hist.popleft()

            fps = 0.0
            if len(_vpu_hist) >= 2:
                t0, c0 = _vpu_hist[0]
                dt = now - t0
                if dt >= 0.8:
                    d = cnt - c0
                    if d >= 0:
                        fps = min(600.0, d / dt)   # 720p 实测 373fps，上限放宽到 600
            # 短时取不到差值时沿用上一次有效值（不超过 2 秒），避免数字闪烁
            if fps <= 0.0:
                if now - _vpu_hold['ts'] < 2.0:
                    fps = _vpu_hold['fps']
            else:
                _vpu_hold['fps'], _vpu_hold['ts'] = fps, now

            key = _codec_key(codec)
            # --- 负载 = 实际像素吞吐 ÷ 该分辨率档峰值像素率 ÷ 格式系数
            px = w * h
            load = 0.0
            if fps > 0 and px > 0:
                peak = PEAK_PX_BANDS[-1][1]
                for th, v in PEAK_PX_BANDS:
                    if px >= th:
                        peak = v
                        break
                peak *= CODEC_K.get(key, 0.90)
                load = min(100.0, 100.0 * fps * px / peak)

            # EMA 平滑：50% 新值 + 50% 旧值，避免逐帧毛刺让数值乱跳
            if _vpu_ema['load'] == 0.0 and _vpu_ema['fps'] == 0.0:
                _vpu_ema['load'], _vpu_ema['fps'] = load, fps
            else:
                _vpu_ema['load'] = 0.5 * load + 0.5 * _vpu_ema['load']
                _vpu_ema['fps'] = 0.5 * fps + 0.5 * _vpu_ema['fps']

            with _vpu_lock:
                _vpu_state.update(active=True, codec=key or codec, w=w, h=h, depth=depth,
                                  fps=round(_vpu_ema['fps'], 1),
                                  load=round(_vpu_ema['load'], 1),
                                  channels=ch, state='decoding',
                                  clock=clk, hw=1)
        except Exception as e:
            with _vpu_lock:
                _vpu_state.update(state='error: %s' % e, load=0.0)
        _publish_full()   # v5.9.39: VPU + GPU 真实占用一起发布
        time.sleep(0.5)



def read_vpu():
    with _vpu_lock:
        return dict(_vpu_state)


# ---------------------------------------------------------------- 汇总
def status():
    g, gsrc, ghz = read_gpu()
    n, nsrc = read_npu()
    _v = read_vpu()
    _v['hist'] = list(_vpu_load_hist)      # v6.2.6: 直连 /api/status 也带历史
    return {
        'cpu': read_cpu(),
        'temp': read_temp(),
        'mem': read_mem(),
        'gpu': g, 'gpu_src': gsrc, 'gpu_mhz': round(ghz / 1000000) if ghz else 0,
        'npu': (round(n, 1) if n is not None else None), 'npu_src': nsrc,
        'vpu': _v,
        'ts': int(time.time()),
    }



# ===== [v6.3.0] GitHub Releases 版本检查（参照 AdGuard 的 ⟳ 更新提示） =====
REPO_RELEASE_API = 'https://api.github.com/repos/wangjunbo0625/oes-a311d-hwaccel/releases/latest'
_update_cache = {'ts': 0, 'data': None}
UPDATE_TTL = 300  # 5 分钟缓存，避免频繁打 GitHub API


def local_version():
    # 权威来源：安装/升级时写入的 VERSION 文件；manifest 仅作兜底
    # （/var/apps/<app>/manifest 可能是历史版本留下的陈旧副本，不可信）
    for _p in ['/usr/local/oes-hwaccel/VERSION',
               '/vol1/@appcenter/trim.hwaccel-a311d/VERSION',
               '/var/apps/trim.hwaccel-a311d/manifest',
               '/vol1/@appcenter/trim.hwaccel-a311d/manifest']:
        try:
            with open(_p, encoding='utf-8', errors='ignore') as _f:
                _txt = _f.read()
        except Exception:
            continue
        if _p.endswith('VERSION'):
            _s = _txt.strip()
            if _s:
                return _s
        else:
            _m = re.search(r'^\s*version="([^"]+)"', _txt, re.M)
            if _m:
                return _m.group(1)
    return ''

def _ver_tuple(v):
    try:
        return tuple(int(x) for x in re.findall(r'\d+', v)[:3])
    except Exception:
        return (0,)


def check_update(force=False):
    now = time.time()
    if not force and _update_cache['data'] is not None and now - _update_cache['ts'] < UPDATE_TTL:
        data = dict(_update_cache['data'])
    else:
        data = None
        try:
            _r = subprocess.run(
                ['curl', '-sS', '-m', '12',
                 '-H', 'Accept: application/vnd.github+json',
                 '-H', 'User-Agent: oes-panel',
                 REPO_RELEASE_API],
                capture_output=True, text=True, timeout=15)
            raw = (_r.stdout or '').strip()
            if not raw:
                raise ValueError('网络不通或超时（GitHub 无响应）')
            try:
                rel = json.loads(raw)
            except Exception:
                raise ValueError('GitHub 返回异常内容（可能触发限流）')
            if not isinstance(rel, dict):
                raise ValueError('GitHub 返回格式异常')
            if not rel.get('tag_name'):
                raise ValueError(str(rel.get('message') or 'GitHub 未返回版本信息'))
            tag = rel.get('tag_name', '')
            data = {
                'latest': tag.lstrip('v'),
                'tag': tag,
                'url': rel.get('html_url', ''),
                'notes': (rel.get('body') or '')[:2000],
                'published_at': rel.get('published_at', ''),
                'error': '',
            }
            _update_cache.update(ts=now, data=data)
        except Exception as ex:
            if isinstance(ex, ValueError):
                _msg = str(ex)
            else:
                _msg = '无法连接 GitHub（%s）' % type(ex).__name__
            data = {'latest': '', 'tag': '', 'url': '', 'notes': '',
                    'published_at': '', 'error': _msg}
    data['current'] = local_version()
    data['need_update'] = (bool(data.get('latest'))
                           and _ver_tuple(data['latest']) > _ver_tuple(data['current']))
    return data


class H(BaseHTTPRequestHandler):
    server_version = 'oes-panel/2.0'

    def log_message(self, *a):
        pass

    def _is_unix(self):
        try:
            return not self.client_address
        except Exception:
            return False

    def _same_origin(self):
        o = (self.headers.get('Origin') or '').rstrip('/')
        return o in ('http://127.0.0.1:%d' % PORT, 'http://localhost:%d' % PORT,
                     'https://127.0.0.1:%d' % PORT, 'https://localhost:%d' % PORT)

    def _authorized(self):
        # unix socket 通道经飞牛 nginx 反代，受飞牛登录态保护；
        # TCP 回环通道必须带本机口令或本机同源 Origin，杜绝跨站/局域网无鉴权调用。
        if self._is_unix():
            return True
        tok = _panel_token()
        got = self.headers.get('X-OES-Token') or ''
        if tok and got and hmac.compare_digest(got, tok):
            return True
        if self.headers.get('Origin'):
            return self._same_origin()
        return False

    def _cors(self):
        if self._is_unix() or self._same_origin():
            o = self.headers.get('Origin')
            if o:
                self.send_header('Access-Control-Allow-Origin', o)
                self.send_header('Vary', 'Origin')
        self.send_header('Cache-Control', 'no-store')

    def do_OPTIONS(self):
        if not self._authorized():
            self.send_response(403); self.end_headers(); return
        self.send_response(204)
        self._cors()
        self.send_header('Content-Length', '0')
        self.end_headers()

    def _norm(self):
        """兼容飞牛网关 /app/trim.hwaccel-a311d/panel/... 前缀与直连路径。"""
        p = self.path.split('?')[0]
        if p.startswith(APP_PREFIX):
            p = p[len(APP_PREFIX):] or '/'
        elif p.startswith('/app/' + APPNAME):
            p = p[len('/app/' + APPNAME):] or '/'
        return p

    def _send(self, code, ctype, data):
        self.send_response(code)
        self.send_header('Content-Type', ctype)
        self._cors()
        self.send_header('Content-Length', str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def do_GET(self):
        if not self._authorized():
            self.send_response(403); self.end_headers(); return
        p = self._norm()
        # GitHub Releases 版本检查
        if p == '/api/update/check':
            force = 'force=1' in self.path
            self._send(200, 'application/json; charset=utf-8',
                       json.dumps(check_update(force), ensure_ascii=False).encode())
            return
        # 硬件全通检测：查询状态/结果
        if p == '/api/hwcheck':
            self._send(200, 'application/json; charset=utf-8',
                       json.dumps(_check_state, ensure_ascii=False).encode())
            return
        # 下载检测报告（txt）
        if p == '/api/hwcheck/report':
            try:
                # v6.3.1：优先用本轮检测的内存结果（旧版 --json 不落盘，
                # 直接读文件会让用户永远下到历史旧报告）；顺手回写文件。
                _res = (_check_state.get('result') or {})
                _txt = _res.get('report') or ''
                if _txt:
                    data = _txt.encode('utf-8')
                    try:
                        with open(REPORT_FILE, 'wb') as _f:
                            _f.write(data)
                    except Exception:
                        pass
                else:
                    data = open(REPORT_FILE, 'rb').read()
                self.send_response(200)
                self.send_header('Content-Type', 'text/plain; charset=utf-8')
                self.send_header('Content-Disposition',
                                 'attachment; filename="OES-hwcheck-report.txt"')
                self._cors()
                self.send_header('Content-Length', str(len(data)))
                self.end_headers()
                self.wfile.write(data)
            except Exception as ex:
                self._send(404, 'text/plain; charset=utf-8',
                           ('报告尚未生成: %s' % ex).encode('utf-8'))
            return
        if p in ('/api/status', '/oes-panel-api/status', '/api/status/'):
            body = json.dumps(status()).encode()
            self.send_response(200)
            self.send_header('Content-Type', 'application/json; charset=utf-8')
            self._cors()
            self.send_header('Content-Length', str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        if p in ('/', '/index.html'):
            f = os.path.join(WEBDIR, 'index.html')
        elif p.endswith('/style.css'):
            f = os.path.join(WEBDIR, 'style.css')
        elif p.endswith('/app.js'):
            f = os.path.join(WEBDIR, 'app.js')
        else:
            self.send_response(404); self.end_headers(); return
        try:
            data = open(f, 'rb').read()
            ct = ('text/html; charset=utf-8' if f.endswith('.html')
                  else 'text/css; charset=utf-8' if f.endswith('.css')
                  else 'application/javascript; charset=utf-8')
            self.send_response(200)
            self.send_header('Content-Type', ct)
            self._cors()
            self.send_header('Content-Length', str(len(data)))
            self.end_headers()
            self.wfile.write(data)
        except Exception:
            self.send_response(404); self.end_headers()


    def do_POST(self):
        if not self._authorized():
            self.send_response(403); self.end_headers(); return
        p = self._norm()
        if p == '/api/hwcheck/run':
            if _check_state['running']:
                self._send(200, 'application/json; charset=utf-8',
                           json.dumps({'started': False, 'reason': 'busy'}, ensure_ascii=False).encode())
                return
            _check_state.update(running=True, done=False, ts=int(time.time()),
                                result=None, error='')
            def _worker():
                try:
                    rc, out = subprocess.getstatusoutput(
                        'timeout 300 /usr/bin/python3 ' + CHECK_SCRIPT + ' --json')
                    if rc == 0 and out.strip().startswith('{'):
                        _check_state['result'] = json.loads(out)
                    else:
                        _check_state['error'] = ('rc=%s %s' % (rc, out[:300]))
                except Exception as ex:
                    _check_state['error'] = str(ex)
                finally:
                    _check_state['running'] = False
                    _check_state['done'] = True
                    _check_state['ts'] = int(time.time())
            threading.Thread(target=_worker, daemon=True).start()
            self._send(200, 'application/json; charset=utf-8',
                       json.dumps({'started': True}, ensure_ascii=False).encode())
            return
        self.send_response(404); self.end_headers()


class UnixThreadingHTTPServer(socketserver.ThreadingMixIn, HTTPServer):
    address_family = socket.AF_UNIX
    daemon_threads = True


class DualStackServer(ThreadingHTTPServer):
    """IPv4 + IPv6 双栈监听（飞牛页面走 IPv6 访问本机时也能取到数据）"""
    address_family = socket.AF_INET6
    daemon_threads = True

    def server_bind(self):
        try:
            self.socket.setsockopt(socket.IPPROTO_IPV6, socket.IPV6_V6ONLY, 0)
        except Exception:
            pass
        super().server_bind()


if __name__ == '__main__':
    ensure_channel()
    threading.Thread(target=vpu_sampler, daemon=True).start()
    # 飞牛桌面内嵌通道：unix socket（nginx /app/trim.hwaccel-a311d/panel → 本服务）
    try:
        import os as _os
        _os.makedirs(APPDEST, exist_ok=True)
        try:
            _os.unlink(APP_SOCK)
        except OSError:
            pass
        usrv = UnixThreadingHTTPServer(APP_SOCK, H)
        try:
            _os.chown(APP_SOCK, 0, pwd.getpwnam('www-data').pw_gid)
        except Exception:
            pass
        _os.chmod(APP_SOCK, 0o660)
        threading.Thread(target=usrv.serve_forever, daemon=True).start()
        print('hwaccel panel gateway socket ready:', APP_SOCK, flush=True)
    except Exception as e:
        print('unix socket unavailable:', e, flush=True)
    if BIND in ('::', '0.0.0.0', ''):
        srv = DualStackServer(('::', PORT), H)
    else:
        srv = ThreadingHTTPServer((BIND, PORT), H)
    srv.daemon_threads = True
    print('hwaccel panel listening on %s:%d' % (BIND, PORT), flush=True)
    srv.serve_forever()

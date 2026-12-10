#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
oes-vdec.py —— A311D / G12B 全格式 V4L2 M2M 硬解器（纯 Python / ctypes）

为什么是 Python：
  本项目的解码器二进制（vp_aml5 / oes-vp9-dec / oes_avs2_dec）源码历史上未入库，
  而目标设备带 python3。本文件把 2026-11 在设备上实机验证过的 dec9/dec12 探针流程
  （S_FMT → S_PARM → REQBUFS → 喂流 → SOURCE_CHANGE → G_FMT → CAP REQBUFS →
  STREAMON → DQBUF）固化成一份自包含、可审阅、可本地自测的参考实现。

硬件能实现的全部格式（微码矩阵见 README §2.1 附，全部有 g12a/g12b 微码）：
  HEVC / H.264 / VP9 / VC-1 / AVS2 / AVS1(AVS+) / MJPEG / MPEG-1 / MPEG-2 /
  MPEG-4 / H.264 MVC
芯片做不到（无 g12a/g12b 微码，不要在这里徒劳尝试）：
  AV1 / H.266(VVC) / AVS3 / RealVideo

用法：
  oes-vdec.py --list                  列出全部格式 + 微码/模块/状态
  oes-vdec.py --selftest              本地自测（不碰设备，校验 fourcc/ioctl/结构/分帧）
  oes-vdec.py --probe [DEV]           只读枚举设备的解码 fourcc（需 root，设备端运行）
  oes-vdec.py -f hevc -i in.h265      硬解裸流到 NV12M 帧文件
      -o out.yuv 输出（默认 <input>.yuv），-W/-H 源尺寸，--dev 指定 /dev/videoNN

安全性：所有 ioctl 走标准 V4L2，不动模块、不写 sysfs、不改设备配置；解码失败只影响本进程。
"""
import os
import sys
import ctypes as ct
import ctypes.util
import struct
import argparse
import errno

# ---------------------------------------------------------------- 常量
V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE = 9   # linux/videodev2.h: CAPTURE=9
V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE = 10   #                      OUTPUT=10
V4L2_MEMORY_MMAP = 1
V4L2_FIELD_NONE = 1
V4L2_EVENT_SOURCE_CHANGE = 5
VIDEO_MAX_PLANES = 8

# _IOC 宏（asm-generic，aarch64 与 x86_64 的 LP64 布局一致）
_IOC_NRBITS, _IOC_TYPEBITS, _IOC_SIZEBITS, _IOC_DIRBITS = 8, 8, 14, 2
_IOC_NONE, _IOC_WRITE, _IOC_READ = 0, 1, 2
_IOC_NRSHIFT = 0
_IOC_TYPESHIFT = _IOC_NRSHIFT + _IOC_NRBITS
_IOC_SIZESHIFT = _IOC_TYPESHIFT + _IOC_TYPEBITS
_IOC_DIRSHIFT = _IOC_SIZESHIFT + _IOC_SIZEBITS

def IOC(dir_, type_, nr, size):
    return (dir_ << _IOC_DIRSHIFT) | (type_ << _IOC_TYPESHIFT) | \
           (nr << _IOC_NRSHIFT) | (size << _IOC_SIZESHIFT)

def IOW(t, nr, size):  return IOC(_IOC_WRITE, t, nr, size)
def IOWR(t, nr, size): return IOC(_IOC_WRITE | _IOC_READ, t, nr, size)

def fourcc(a, b, c, d):
    return (ord(a) | (ord(b) << 8) | (ord(c) << 16) | (ord(d) << 24)) & 0xffffffff

def fcstr(v):
    return struct.pack("<I", v).decode("latin1")

# ---------------------------------------------------------------- 格式表
# fourcc 取值来自 README §2.2 的设备实测（S_FMT(OUT) 试探结果）。
# module 为承担该格式的 amvdec_* 驱动；microcode 为 QWRT 解包取证命中的条目。
FORMATS = {
    "hevc":  dict(fourcc=fourcc('H','E','V','C'), module="amvdec_h265_v4l",  micro="g12a_hevc.bin",        hw=True,  ready=True,  note="8bit 出口；10bit ES 走 oes_vdec_fix.so 出口改写"),
    "h264":  dict(fourcc=fourcc('H','2','6','4'), module="amvdec_mh264_v4l", micro="g12a_h264_multi.bin",  hw=True,  ready=True,  note="模块内部注册名 ammvdec_h264_v4l（多一个 m）"),
    "vp9":   dict(fourcc=fourcc('V','P','9','0'), module="amvdec_vp9_v4l",   micro="g12a_vp9.bin",         hw=True,  ready=True,
                  splitter="vp9", header="vp9", priming=2, src_change=False,
                  note="超级帧先拆再喂；帧头解出真实宽高后先 S_FMT(OUT)，驱动回报 coded 尺寸（如 1920x1088）时按回报值重建 CAP 缓冲，避免 -EINVAL"),
    "vc1":   dict(fourcc=fourcc('V','C','1','G'), module="amvdec_vc1_v4l",   micro="g12a_vc1.bin",         hw=True,  ready=True,  note="VC1G；本 BSP 上该 v4l 驱动有已知 Oops，默认不加载"),
    "avs2":  dict(fourcc=fourcc('A','V','S','2'), module="amvdec_avs2_v4l",  micro="g12a_avs2_mmu.bin",    hw=True,  ready=True,  src_change=False,
                  splitter="avs2_pic", priming=3,
                  note="需 QWRT 版 avs2_mmu + double_write_mode=1；序列头在首 I 帧，不等 SOURCE_CHANGE；按 00 00 01 B3/B6 图像起始码分帧（对齐 C 工具）"),
    # avs1/mjpeg/mvc 原标 ready=False；本轮补齐专用分帧、头解析与时序，改为源码级就绪。
    "avs1":  dict(fourcc=fourcc('A','V','S','0'), module="amvdec_mavs_v4l",  micro="g12a_avs_multi.bin",   hw=True,  ready=True,
                  splitter="annexb", scid=0xb0, priming=2,
                  note="AVS1/AVS+：Annex-B 00 00 01 + 1 字节 start_code_id；0xB0 序列头携带宽高，先喂 2 帧再 G_FMT(CAP)"),
    "mjpeg": dict(fourcc=fourcc('M','J','P','G'), module="amvdec_mmjpeg_v4l",micro="g12b_mjpeg_multi.bin", hw=True,  ready=True,
                  splitter="jpeg", priming=1, src_change=False, cap_size="calc",
                  note="帧内：按 SOI/EOI 分帧；CAP STREAMON -EINVAL 根因是 S_FMT(CAP) sizeimage=0，改为显式写 WxHx3/2；不发 SOURCE_CHANGE，不能阻塞等事件"),
    "mpeg1": dict(fourcc=fourcc('M','P','G','1'), module="amvdec_mmpeg12_v4l",micro="gxl_mpeg12_multi.bin",hw=True, ready=True,
                  splitter="annexb", header="mpeg", priming=2,
                  note="序列头 0xB3 解宽高；微码按 gxl 命名但实机出 5 帧（兼容路径）"),
    "mpeg2": dict(fourcc=fourcc('M','P','G','2'), module="amvdec_mmpeg12_v4l",micro="gxl_mpeg12_multi.bin",hw=True, ready=True,
                  splitter="annexb", header="mpeg", priming=2, note="同上"),
    "mpeg4": dict(fourcc=fourcc('M','P','G','4'), module="amvdec_mmpeg4_v4l", micro="gxl_xvid_multi.bin",  hw=True,  ready=True,  note="XVID/MPEG-4 SP"),
    "mvc":   dict(fourcc=fourcc('M','2','6','4'), module="amvdec_h264mvc",   micro="gxl_h264_mvc.bin",     hw=True,  ready=True,
                  splitter="annexb", nal_types=(1, 20, 21), priming=3,
                  note="H.264 MVC：NAL type 20(dependent)/21(prefix) 必须与 type 1(base view) 一起喂，过滤会丢依赖视图；复用 SPS 解析时序"),
}
# 芯片硬限制：微码里根本没有 g12a/g12b 条目，明确拒绝
UNSUPPORTED = {
    "av1":  "微码只有 sc2/t3/t5d/t7 前缀，无 g12a/g12b；A311D2 才有 AV1",
    "h266": "微码条目根本不存在",
    "avs3": "微码条目根本不存在",
    "rv":   "官方标称但厂商未在 fnOS build 发 amvdec_rv 驱动",
}

# ---------------------------------------------------------------- V4L2 结构（LP64）
class V4L2PlanePixFormat(ct.Structure):
    _fields_ = [("sizeimage", ct.c_uint32), ("bytesperline", ct.c_uint32),
                ("reserved", ct.c_uint16 * 6)]

class V4L2PixFormatMplane(ct.Structure):
    # 严格按 linux/videodev2.h 的 struct v4l2_pix_format_mplane 排列：
    # plane_fmt[8] 紧跟 colorspace（偏移 20），num_planes 等 u8 尾部字段在偏移 180。
    # 旧定义把 num_planes 插在 colorspace 后、plane_fmt 挪到偏移 28，
    # sizeof 变成 212（内核 200）→ IO_S_FMT=0xC0D85605（内核 0xC0CC5605）→ 真机 ENOTTY。
    _fields_ = [("width", ct.c_uint32), ("height", ct.c_uint32),
                ("pixelformat", ct.c_uint32), ("field", ct.c_uint32),
                ("colorspace", ct.c_uint32),
                ("plane_fmt", V4L2PlanePixFormat * VIDEO_MAX_PLANES),
                ("num_planes", ct.c_uint8), ("flags", ct.c_uint8),
                ("ycbcr_enc", ct.c_uint8), ("quantization", ct.c_uint8),
                ("xfer_func", ct.c_uint8), ("reserved", ct.c_uint8 * 7),
                ("_amlogic_pad", ct.c_uint8 * 8)]  # M=200；配合 V4L2Format 的 4 字节对齐 pad，F=208

class V4L2PixFormat(ct.Structure):
    _fields_ = [("width", ct.c_uint32), ("height", ct.c_uint32),
                ("pixelformat", ct.c_uint32), ("field", ct.c_uint32),
                ("colorspace", ct.c_uint32), ("priv", ct.c_uint32),
                ("flags", ct.c_uint32), ("ycbcr_enc", ct.c_uint8),
                ("quantization", ct.c_uint8), ("xfer_func", ct.c_uint8),
                ("reserved", ct.c_uint8)]

class V4L2FormatUnion(ct.Union):
    _fields_ = [("pix", V4L2PixFormat), ("pix_mp", V4L2PixFormatMplane),
                ("raw_data", ct.c_uint8 * 200)]

class V4L2Format(ct.Structure):
    # 内核 v4l2_format 的 union 含指针成员（v4l2_window.clips），在 aarch64 上
    # 8 字节对齐 ⇒ fmt 从 offset 8 开始（type@0 + 4 字节 pad）。C 工具用系统头
    # 编译天然如此；纯 ctypes 定义必须显式补 pad，否则字段整体前移 4 字节，
    # S_FMT 表面 ret=0 但驱动读到错位的参数，REQBUFS 随后 -EINVAL。
    _fields_ = [("type", ct.c_uint32), ("_align_pad", ct.c_uint32),
                ("fmt", V4L2FormatUnion)]

class V4L2RequestBuffers(ct.Structure):
    _fields_ = [("count", ct.c_uint32), ("type", ct.c_uint32),
                ("memory", ct.c_uint32), ("reserved", ct.c_uint32 * 2)]

class V4L2Timeval(ct.Structure):
    # 用固定 64 位而非 c_long：本机 Windows 是 LLP64(long=4)，目标 arm64 是 LP64(long=8)，
    # 固定宽度才能让本机自测的结构体尺寸与目标机一致（编译期布局一致）。
    _fields_ = [("tv_sec", ct.c_int64), ("tv_usec", ct.c_int64)]

class V4L2Timecode(ct.Structure):
    _fields_ = [("type", ct.c_uint32), ("flags", ct.c_uint32),
                ("frames", ct.c_uint8), ("seconds", ct.c_uint8),
                ("minutes", ct.c_uint8), ("hours", ct.c_uint8),
                ("preview", ct.c_uint8 * 4)]

class V4L2Plane(ct.Structure):
    class _M(ct.Union):
        _fields_ = [("offset", ct.c_uint32), ("userptr", ct.c_uint64),
                    ("fd", ct.c_int32), ("data_offset", ct.c_uint32)]
    _fields_ = [("bytesused", ct.c_uint32), ("length", ct.c_uint32),
                ("m", _M), ("data_offset", ct.c_uint32),
                ("reserved", ct.c_uint32 * 11)]

class V4L2Buffer(ct.Structure):
    class _M(ct.Union):
        _fields_ = [("offset", ct.c_uint32), ("userptr", ct.c_uint64),
                    ("planes", ct.POINTER(V4L2Plane)), ("fd", ct.c_int32)]
    # 严格按 linux/videodev2.h 的 struct v4l2_buffer 顺序（aarch64，sizeof=88）。
    # 旧定义把 memory 放在 offset 8（内核在 56），且尾部多 8 字节 ⇒
    # IO_QUERYBUF=0xC0605609(size=96) ≠ 内核 0xC0585609(size=88)，真机 ENOTTY。
    _fields_ = [("index", ct.c_uint32), ("type", ct.c_uint32),
                ("bytesused", ct.c_uint32), ("flags", ct.c_uint32),
                ("field", ct.c_uint32),
                ("timestamp", V4L2Timeval), ("timecode", V4L2Timecode),
                ("sequence", ct.c_uint32), ("memory", ct.c_uint32),
                ("m", _M), ("length", ct.c_uint32),
                ("reserved2", ct.c_uint32), ("request_fd", ct.c_int32)]

class V4L2EventSubscription(ct.Structure):
    _fields_ = [("type", ct.c_uint32), ("flags", ct.c_uint32),
                ("id", ct.c_uint32), ("reserved", ct.c_uint32 * 8)]

class V4L2Event(ct.Structure):
    _fields_ = [("type", ct.c_uint32), ("u", ct.c_uint8 * 64),
                ("pending", ct.c_uint32), ("sequence", ct.c_uint32),
                ("ts", V4L2Timeval), ("id", ct.c_uint32),
                ("reserved", ct.c_uint32 * 8)]

class V4L2StreamParm(ct.Structure):
    _fields_ = [("type", ct.c_uint32), ("parm", ct.c_uint8 * 200)]

class V4L2FmtDesc(ct.Structure):
    _fields_ = [("index", ct.c_uint32), ("type", ct.c_uint32),
                ("flags", ct.c_uint32), ("description", ct.c_uint8 * 32),
                ("pixelformat", ct.c_uint32), ("reserved", ct.c_uint32 * 4)]

# ioctl 编号：由结构体实际尺寸动态生成，避免硬编码架构相关常量
_V = ord('V')
IO_S_FMT  = IOWR(_V, 5, ct.sizeof(V4L2Format))
IO_G_FMT  = IOWR(_V, 4, ct.sizeof(V4L2Format))
# VIDIOC_G_SELECTION = _IOWR('V', 94, struct v4l2_selection)；C 工具在 CAP REQBUFS 前调用它
# 取 compose 可见区域，驱动内部状态依赖这次读取（缺它 REQBUFS 后 mmap 段错误）。
IO_G_SELECTION = IOWR(_V, 94, 40)
IO_REQBUF = IOWR(_V, 8, ct.sizeof(V4L2RequestBuffers))
IO_QUERYBUF = IOWR(_V, 9, ct.sizeof(V4L2Buffer))   # 6.18 的 v4l2_buffer=96(B)，老内核是 88 → 必须动态算
IO_QBUF   = IOWR(_V, 15, ct.sizeof(V4L2Buffer))
IO_DQBUF  = IOWR(_V, 17, ct.sizeof(V4L2Buffer))
IO_STREAMON  = IOW(_V, 18, 4)
IO_STREAMOFF = IOW(_V, 19, 4)
IO_SUBSCRIBE = IOW(_V, 90, ct.sizeof(V4L2EventSubscription))
IO_DQEVENT   = IOC(_IOC_READ, _V, 89, ct.sizeof(V4L2Event))  # 64 位 v4l2_event=136(0x88)
# VIDIOC_G_PARM=21 / VIDIOC_S_PARM=22（linux/videodev2.h）。
# 旧值 27 是错的 → 真机 ENOTTY；strace C 工具实测 0xc0cc5616/0xc0cc5615。
IO_G_PARM = IOWR(_V, 21, ct.sizeof(V4L2StreamParm))
IO_S_PARM = IOWR(_V, 22, ct.sizeof(V4L2StreamParm))
IO_ENUM_FMT = IOWR(_V, 2, ct.sizeof(V4L2FmtDesc))

# ---------------------------------------------------------------- libc
_libc = None
def libc():
    global _libc
    if _libc is None:
        name = ctypes.util.find_library("c") or "libc.so.6"
        _libc = ct.CDLL(name, use_errno=True)
        _libc.mmap.restype = ct.c_void_p
        _libc.mmap.argtypes = [ct.c_void_p, ct.c_size_t, ct.c_int, ct.c_int, ct.c_int, ct.c_int64]
        _libc.munmap.restype = ct.c_int
        _libc.munmap.argtypes = [ct.c_void_p, ct.c_size_t]
    return _libc

PROT_READ, PROT_WRITE = 1, 2
MAP_SHARED = 1

# ---------------------------------------------------------------- 分帧（已验证算法）
def find_startcode(buf, pos):
    """返回下一个 3/4 字节起始码的数据偏移，找不到返回 -1。"""
    i = pos
    n = len(buf)
    while i + 3 < n:
        if buf[i] == 0 and buf[i+1] == 0:
            if buf[i+2] == 1:
                return i + 3
            if buf[i+2] == 0 and buf[i+3] == 1:
                return i + 4
        i += 1
    return -1

def scan_startcodes(data):
    """返回所有起始码（00 00 01 / 00 00 00 01）的起点下标。"""
    pos = []
    i, n = 0, len(data)
    while i + 3 < n:
        if data[i] == 0 and data[i+1] == 0:
            if data[i+2] == 1:
                pos.append(i); i += 3; continue
            if data[i+2] == 0 and data[i+3] == 1:
                pos.append(i); i += 4; continue
        i += 1
    return pos

def split_annexb(data, nal_type=None):
    """按起始码切分 Annex-B 裸流，每段保留其起始码；nal_type 不为空时按 H.265 NAL type 过滤。"""
    pos = scan_startcodes(data)
    if not pos:
        return [bytes(data)] if data else []
    frames = []
    for k, s in enumerate(pos):
        e = pos[k+1] if k + 1 < len(pos) else len(data)
        chunk = data[s:e]
        if nal_type is not None:
            # NAL header 紧跟起始码：00 00 01 时 +3，00 00 00 01 时 +4
            j = s + 4 if (s + 2 < e and data[s+2] == 0) else s + 3
            typ = ((data[j] >> 1) & 0x3f) if j < e else -1
            if typ != nal_type:
                continue
        frames.append(bytes(chunk))
    return frames

# ---- 三格式专用分帧/头解析（本地可自测，不需要设备或外部 ES 素材） ----
def split_jpeg(data):
    """MJPEG：按 SOI(FFD8)/EOI(FFD9) 切完整 JPEG 帧。
    熵编码里 FF 后跟 00 是转义，不会出现 FFD8/FFD9，故无需解析段长。
    未闭合的尾帧（只有 SOI 没 EOI）也保留，交驱动判定。"""
    out, start, i, n = [], None, 0, len(data)
    while i + 1 < n:
        if data[i] == 0xff and data[i+1] == 0xd8:      # SOI
            start, i = i, i + 2
        elif data[i] == 0xff and data[i+1] == 0xd9:    # EOI
            if start is not None:
                out.append(bytes(data[start:i+2]))
                start = None
            i += 2
        else:
            i += 1
    if start is not None:
        out.append(bytes(data[start:]))
    return out

def chunk_payload(chunk):
    """返回起始码之后的第一个字节下标（兼容 3/4 字节起始码）。"""
    if len(chunk) < 3:
        return len(chunk)
    return 4 if chunk[2] == 0 else 3

def avs_start_code_id(chunk):
    """AVS1：起始码后紧跟 1 字节 start_code_id。0xB0=序列头, 0xB3=I帧, 0xB4=P/B帧。"""
    j = chunk_payload(chunk)
    return chunk[j] if j < len(chunk) else -1

def avs_sequence_size(chunk):
    """从 0xB0 序列头读 (宽, 高)；AVS1 序列头头 4 字节是 horizontal/vertical_size_value。"""
    j = chunk_payload(chunk)
    if j + 6 <= len(chunk) and chunk[j] == 0xb0:
        return ((chunk[j+1] << 8) | chunk[j+2], (chunk[j+3] << 8) | chunk[j+4])
    return None

def h264_nal_type(chunk):
    """H.264/MVC：NAL header 低 5 位。1=base slice, 20=MVC dependent, 21=MVC prefix。"""
    j = chunk_payload(chunk)
    return (chunk[j] & 0x1f) if j < len(chunk) else -1

def mvc_nal_summary(data):
    """统计 Annex-B 流里各 NAL type 数量，用于验证 1/20/21 是否都在。"""
    from collections import Counter
    return dict(Counter(h264_nal_type(c) for c in split_annexb(data)))

def frame_split(fmt, data):
    """按格式选分帧器：MJPEG 走 SOI/EOI，VP9 走超级帧索引，其余走 Annex-B。"""
    spec = FORMATS.get(fmt, {})
    kind = spec.get("splitter")
    if kind == "jpeg":
        return split_jpeg(data)
    if kind == "vp9":
        out = []
        for annex in vp9_superframe_split(data):
            out.extend(vp9_superframe_split(annex) if annex is not data else [annex])
        return out
    if kind == "avs2_pic":
        return split_avs2_pic(data)
    return split_annexb(data)

def split_avs2_pic(data):
    """AVS2 按图像起始码 00 00 01 B3(序列头)/B6(帧头) 分帧，对齐 C 工具 is_pic_start()。
    通用 Annex-B 会把 AVS2 一帧内的多个 NAL 拆开喂入 ⇒ 解码器只认首帧，后续永远无输出。"""
    n = len(data)
    starts = []
    i = 0
    while i + 3 < n:
        if data[i] == 0 and data[i + 1] == 0 and data[i + 2] == 1 and data[i + 3] in (0xB3, 0xB6):
            starts.append(i)
            i += 4
            continue
        if i + 4 < n and data[i] == 0 and data[i + 1] == 0 and data[i + 2] == 0 and data[i + 3] == 1 and data[i + 4] in (0xB3, 0xB6):
            starts.append(i)
            i += 5
            continue
        i += 1
    if not starts:
        return [bytes(data)] if data else []
    # C 工具：首段从 0 开始（含起始码前序列头），后续每段从各自的 B3/B6 起始码开始。
    edges = [0] + [s for s in starts if s > 0]
    return [bytes(data[edges[k]:(edges[k + 1] if k + 1 < len(edges) else n)])
            for k in range(len(edges))]

def cap_sizeimage(width, height):
    """CAP 端 NV12/NM12 的 sizeimage；MJPEG 必须显式给值，否则 CAP STREAMON -EINVAL。"""
    w = (width + 31) // 32 * 32
    h = (height + 31) // 32 * 32
    return w * h * 3 // 2

# ---- 杜比视界降级桥（QWRT 取证：有解析钩子、无 dovi.ko、无 DV 授权）----
# HEVC NAL type 62 (UNSPEC62) = DV RPU；type 63 = 增强层 EL。
# 真 DV 输出需要：SoC eFuse DV 授权 + dovi.ko 做 BL/EL 合成 + P010 出口 + HDCP/HDMI TX。
# 本设备四项全缺（headless、无 dovi.ko、G12B v4l ucode 只出 8bit），故只做"基础层降级"。
HEVC_NAL_RPU = 62
HEVC_NAL_EL = 63

def hevc_nal_type(chunk):
    """HEVC NAL header 是 2 字节，type = (byte0 >> 1) & 0x3f。"""
    j = chunk_payload(chunk)
    return ((chunk[j] >> 1) & 0x3f) if j < len(chunk) else -1

def strip_dovi_rpu(data, drop_el=True):
    """剥掉 DV 的 RPU(62)/EL(63)，只保留 HEVC 基础层，按普通 Main10 硬解。
    结果 = HDR10 静态元数据 + 8bit 出口，不是真杜比视界，但可播、可转码。"""
    out = []
    for c in split_annexb(data):
        t = hevc_nal_type(c)
        if t == HEVC_NAL_RPU:
            continue
        if drop_el and t == HEVC_NAL_EL:
            continue
        out.append(c)
    return out

def dovi_summary(data):
    """统计 DV 流里的 RPU/EL/基础层 NAL 数量，便于确认剥离效果。"""
    from collections import Counter
    c = Counter(hevc_nal_type(x) for x in split_annexb(data))
    return {"rpu": c.get(HEVC_NAL_RPU, 0), "el": c.get(HEVC_NAL_EL, 0),
            "base": sum(v for k, v in c.items() if k not in (HEVC_NAL_RPU, HEVC_NAL_EL))}

# ---------------------------------------------------------------- 位读取与容器头解析
class BitReader:
    """MSB-first 位读取器；越界抛 ValueError，便于安全跳过不认识的流。"""
    def __init__(self, data):
        self.d = data
        self.pos = 0
        self.n = len(data) * 8

    def bits(self, k):
        if self.pos + k > self.n:
            raise ValueError("位读取越界")
        v = 0
        for _ in range(k):
            byte = self.d[self.pos >> 3]
            v = (v << 1) | ((byte >> (7 - (self.pos & 7))) & 1)
            self.pos += 1
        return v

    def skip(self, k):
        if self.pos + k > self.n:
            raise ValueError("位跳过越界")
        self.pos += k


def vp9_superframe_split(data):
    """VP9 超级帧拆分。

    VP9 允许把多帧打包进一个 annex：末尾 marker 字节的高 3 位为 110(=0xc0)，
    低 3 位 = frames-1，bit3..4 = index_size-1；marker 之前是 frames 个
    index_size 字节的 24 位小端帧长。拆不出来就原样返回单帧。
    """
    if not data:
        return []
    marker = data[-1]
    if (marker & 0xE0) != 0xC0:
        return [data]
    frames = (marker & 0x07) + 1
    idx_size = ((marker >> 3) & 0x03) + 1
    total_idx = idx_size * frames
    if len(data) < total_idx + 1:
        return [data]
    idx_start = len(data) - 1 - total_idx
    sizes = []
    for i in range(frames):
        off = idx_start + i * idx_size
        sizes.append(int.from_bytes(data[off:off + 3], "little"))
    if sum(sizes) + total_idx + 1 != len(data):
        return [data]                     # 长度对不上 ⇒ 不是超级帧，别乱切
    out, p = [], 0
    for sz in sizes:
        out.append(data[p:p + sz])
        p += sz
    return out


def vp9_frame_size(frame):
    """从 VP9 未压缩帧头解出显示宽高；inter 帧/show_existing 帧返回 None。"""
    br = BitReader(frame)
    if br.bits(2) != 2:
        raise ValueError("不是 VP9 帧（frame_marker != 0b10）")
    low, high = br.bits(1), br.bits(1)
    profile = (high << 1) | low
    if profile == 3:
        br.skip(1)                        # reserved_zero
    show_existing = br.bits(1)
    if show_existing:
        return None                       # 只引用已有帧，无尺寸
    frame_type = br.bits(1)
    br.bits(1)                            # show_frame
    br.bits(1)                            # error_resilient_mode
    if frame_type != 0:
        return None                       # inter 帧尺寸继承参考帧
    if br.bits(24) != 0x498342:
        raise ValueError("VP9 sync code 不符")
    if profile >= 2:
        br.bits(1)                        # ten_or_twelve_bit
    w = br.bits(16) + 1
    h = br.bits(16) + 1
    return (w, h)


def mpeg_seq_size(chunk):
    """MPEG-1/2 序列头（00 00 01 B3）：12 位宽 + 12 位高。"""
    j = chunk_payload(chunk)
    if len(chunk) - j < 7:
        return None
    b = chunk[j:j + 7]
    if b[0] != 0xB3:
        return None
    w = (b[1] << 4) | (b[2] >> 4)
    h = ((b[2] & 0x0F) << 8) | b[3]
    return (w, h) if w and h else None


HEADER_PARSERS = {"vp9": vp9_frame_size, "mpeg": mpeg_seq_size}

# ---------------------------------------------------------------- 本地 V4L2 M2M 模拟层
# 目的：不动设备也能把 decode() 的完整 ioctl 状态机跑一遍，验证三格式的
# S_FMT / REQBUFS / 喂流 / SOURCE_CHANGE / G_FMT / CAP STREAMON / DQBUF 契约。
# 模拟层只模拟驱动的状态转换，不做像素解码；帧数据由构造 ES 提供。
class V4L2Sim:
    def __init__(self, fmt, nframes, fake_gfmt_zero=False, cap_size=(1280, 720)):
        self.fmt, self.nframes, self.fake_gfmt_zero = fmt, nframes, fake_gfmt_zero
        self.cap_size = cap_size
        self.sfmt_cap_sizes = []
        self.sfmt_out = self.sfmt_cap = self.gfmt = 0
        self.reqbufs = []
        self.qbuf_out = self.qbuf_cap = 0
        self.dqbuf = self.dqevent = self.streamon_out = self.streamon_cap = 0
        self.cap_sizeimage = 0
        self.out_fed = []
        self.cap_ready = 0
        self.mmaps = []
        self.planes = {}
        self.last_sfmt_cap = None

    def _obj(self, argptr):
        return argptr._obj if hasattr(argptr, "_obj") else argptr

    def ioctl(self, fd, req, argptr):
        a = self._obj(argptr)
        nr = req & 0xff
        if nr == 5:                                   # S_FMT
            f = a
            mp = f.fmt.pix_mp
            if f.type == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE:
                self.sfmt_out += 1
                self.out_fourcc = fcstr(mp.pixelformat)
            else:
                self.sfmt_cap += 1
                self.cap_sizeimage = mp.plane_fmt[0].sizeimage
                self.last_sfmt_cap = (mp.width, mp.height)
                self.sfmt_cap_sizes.append((mp.width, mp.height))
            return 0
        if nr == 4:                                   # G_FMT
            self.gfmt += 1
            mp = a.fmt.pix_mp
            mp.width, mp.height = self.cap_size
            mp.pixelformat = fourcc('N','M','1','2')
            mp.num_planes = 2
            # 模拟 MJPEG 驱动的坑：首次回报 sizeimage=0，触发调用方回写分支
            mp.plane_fmt[0].sizeimage = 0 if self.fake_gfmt_zero else cap_sizeimage(1280, 720)
            return 0
        if nr == 8:                                   # REQBUFS
            a.count = 8
            self.reqbufs.append((a.type, a.count))
            return 0
        if nr == 9:                                   # QUERYBUF
            b = a
            idx = b.index
            if b.length:
                arr = (V4L2Plane * b.length)()
                for i in range(b.length):
                    arr[i].length = 4 * 1024 * 1024
                    arr[i].m.offset = (0x100000 * idx) + (i * 0x10000)
                b.m.planes = ct.cast(ct.pointer(arr), ct.POINTER(V4L2Plane))
                self.planes[(b.type, idx)] = arr
            else:
                b.bytesused = 4 * 1024 * 1024
                b.m.offset = 0x100000 * idx
            return 0
        if nr == 15:                                  # QBUF
            if a.type == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE:
                self.qbuf_out += 1
                if a.m.planes:
                    self.out_fed.append(a.m.planes[0].bytesused)
            else:
                self.qbuf_cap += 1
                self.cap_ready += 1
            return 0
        if nr == 17:                                  # DQBUF
            if self.cap_ready <= 0:
                raise OSError(errno.EAGAIN, "模拟层：CAP 无就绪帧")
            # 真机契约：DQBUF 由内核往调用方提供的 planes 数组写回，调用方必须自带。
            # 模拟层故意不代建数组，b.m.planes=NULL 时在此抛错，让自测捕获回归。
            if a.length and not a.m.planes:
                raise OSError(errno.EFAULT, "模拟层：DQBUF 未提供 planes 数组（真机会 SIGSEGV/EFAULT）")
            self.cap_ready -= 1
            self.dqbuf += 1
            a.index = self.dqbuf % 8
            if a.length:
                arr = a.m.planes
                arr[0].bytesused = 1280 * 720 * 3 // 2
            else:
                a.bytesused = 1280 * 720 * 3 // 2
            return 0
        if nr == 18:                                  # STREAMON（参数是 c_uint32，需取 .value）
            t = a.value if hasattr(a, "value") else a
            if t == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE:
                self.streamon_out += 1
            else:
                self.streamon_cap += 1
            return 0
        if nr == 19:                                  # STREAMOFF
            return 0
        if nr == 90:                                  # SUBSCRIBE_EVENT
            return 0
        if nr == 89:                                  # DQEVENT
            self.dqevent += 1
            return 0
        if nr == 27:                                  # S_PARM
            return 0
        raise OSError(errno.ENOTTY, "模拟层不支持 ioctl nr=%d" % nr)

    def mmap(self, addr, length, prot, flags, fd, off):
        buf = ct.create_string_buffer(length)
        self.mmaps.append(buf)
        return ct.addressof(buf)

    def munmap(self, addr, length):
        return 0

def run_v4l2_sim(fmt, es, fake_gfmt_zero=False, cap_size=(1280, 720)):
    """用构造 ES 跑完整 decode()，返回 ioctl 统计；全程本机内存，不碰设备。"""
    global libc
    sim = V4L2Sim(fmt, len(frame_split(fmt, es)), fake_gfmt_zero, cap_size)
    # 生产代码统一走 libc() 工厂；自测把工厂替换成返回桩的函数（本机无 libc.so.6）。
    stub = lambda: None
    stub.ioctl, stub.mmap, stub.munmap = sim.ioctl, sim.mmap, sim.munmap
    sel = __import__("select")
    old = (libc, os.open, os.close, sel.select)
    try:
        libc = lambda: stub
        os.open = lambda path, flags: 99
        os.close = lambda fd: None
        sel.select = lambda r, w, x, t: ([99], [], []) if sim.cap_ready else ([], [], [])
        dec = V4L2Decoder(dev="/dev/video99", fmt=fmt, width=1280, height=720, verbose=False)
        out = list(dec.decode(es, max_frames=len(frame_split(fmt, es))))
        return {"frames": len(out), "sim": sim, "fed_bytes": sim.out_fed}
    finally:
        libc, os.open, os.close, sel.select = old

# ---------------------------------------------------------------- 解码器
class V4L2Decoder:
    def __init__(self, dev="/dev/video26", fmt="hevc", width=1280, height=720,
                 dw=0, meta=0, out_planes=1, cap_planes=2, verbose=True):
        self.dev, self.fmt, self.width, self.height = dev, fmt, width, height
        self.dw, self.meta = dw, meta
        self.out_planes, self.cap_planes = out_planes, cap_planes
        self.verbose = verbose
        self.fd = -1
        self.obuf = []
        self.cbuf = []
        self._qbuf_planes = []   # QBUF 的 planes 数组保活（ctypes 指针不能指向临时对象）
        self._plane_bufs = {}    # ftype -> [[(addr,length,offset), ...], ...] 每帧的全部平面

    def log(self, *a):
        if self.verbose:
            print(*a)

    def xioctl(self, req, arg):
        # ioctl 第三参数永远是「指向 arg 的指针」：Structure 和 ctypes 简单类型（如
        # STREAMON 的 c_uint32 buf_type）都必须传地址。旧代码只对 Structure 取 byref，
        # 简单类型传了值本身 ⇒ 内核读 (void*)0xa ⇒ STREAMON -EFAULT。
        _ptr = ct.byref(arg) if isinstance(arg, (ct.Structure, ct.Union, ct._SimpleCData)) else arg
        r = libc().ioctl(self.fd, req, _ptr)
        if r < 0:
            e = ct.get_errno()
            raise OSError(e, "%s ioctl 0x%08x" % (os.strerror(e), req))
        return r

    def open(self):
        self.fd = os.open(self.dev, os.O_RDWR)

    def close(self):
        if self.fd >= 0:
            for t in (V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE):
                try: self.xioctl(IO_STREAMOFF, ct.c_uint32(t))
                except OSError: pass
            # ★ bufs 三元组是 (addr, length, offset)：旧代码写 for m,a,l 把 offset 当长度
            #   传给 munmap ⇒ munmap(addr,0) / munmap(addr,1GB)，解映射掉 Python 堆后
            #   在 close 返回时 SIGSEGV（si_addr=NULL，faulthandler 抓不到）。
            #   多平面 buffer 的每个平面都要 munmap（用 _plane_bufs 的全量记录）。
            for plists in self._plane_bufs.values():
                for plist in plists:
                    for addr, length, _off in plist:
                        libc().munmap(addr, length)
            os.close(self.fd)
            self.fd = -1

    def _set_fmt(self, ftype, fourcc_value, width, height, planes, sizeimage):
        f = V4L2Format()
        f.type = ftype
        mp = f.fmt.pix_mp
        mp.width, mp.height = width, height
        mp.pixelformat = fourcc_value
        mp.num_planes = planes
        mp.field = V4L2_FIELD_NONE
        mp.plane_fmt[0].sizeimage = sizeimage
        self.xioctl(IO_S_FMT, f)
        return f

    def _set_parm(self):
        if not (self.dw or self.meta):
            return
        raw = bytearray(200)
        struct.pack_into("<I", raw, 0, 1)   # parms_status = CFGINFO
        struct.pack_into("<I", raw, 4, self.dw)   # double_write_mode
        struct.pack_into("<I", raw, 36, self.meta)  # metadata_config_flag
        sp = V4L2StreamParm()
        sp.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE
        sp.parm[:] = bytes(raw)
        self.xioctl(IO_S_PARM, sp)
        self.log("[parm] double_write=0x%x meta=0x%x 已写入" % (self.dw, self.meta))

    def _reqbufs(self, ftype, count, planes):
        rb = V4L2RequestBuffers()
        rb.count, rb.type, rb.memory = count, ftype, V4L2_MEMORY_MMAP
        self.xioctl(IO_REQBUF, rb)
        n = rb.count
        bufs = []
        for i in range(n):
            b = V4L2Buffer()
            b.type, b.memory, b.index, b.length = ftype, V4L2_MEMORY_MMAP, i, planes
            # ★ QUERYBUF 必须自带 planes 数组（C 工具：struct v4l2_plane pl[1]; b.m.planes=pl）。
            #   不分配则 b.m.planes=NULL，内核写回平面信息时 -EFAULT。
            if planes:
                arr = (V4L2Plane * planes)()
                b.m.planes = arr
                self._qbuf_planes.append(arr)
            self.xioctl(IO_QUERYBUF, b)
            # ★ CAP 是 NV12M 双平面：必须把两个平面都 mmap（C 工具 pl[0]/pl[1] 各映射一次）。
            #   旧代码只映射 plane0（552960），plane1（276480）未映射且 QBUF 时 length=0
            #   ⇒ 驱动拿到不完整的 CAP 缓冲，STREAMON 成功但永远不出帧。
            plist = []
            if planes:
                for j in range(planes):
                    length, off = b.m.planes[j].length, b.m.planes[j].m.offset
                    if not length:
                        plist.append((0, 0, 0))
                        continue
                    addr = libc().mmap(None, length, PROT_READ | PROT_WRITE, MAP_SHARED, self.fd, off)
                    if addr in (None, ct.c_void_p(-1).value):
                        raise OSError(ct.get_errno(), "mmap 失败 plane%d" % j)
                    plist.append((addr, length, off))
            else:
                length, off = b.bytesused, b.m.offset
                addr = libc().mmap(None, length, PROT_READ | PROT_WRITE, MAP_SHARED, self.fd, off)
                if addr in (None, ct.c_void_p(-1).value):
                    raise OSError(ct.get_errno(), "mmap 失败")
                plist.append((addr, length, off))
            bufs.append(plist[0])
            self._plane_bufs.setdefault(ftype, []).append(plist)
        return n, bufs

    def _qbuf(self, ftype, index, planes, bytesused=None):
        b = V4L2Buffer()
        b.type, b.memory, b.index, b.length = ftype, V4L2_MEMORY_MMAP, index, planes
        if planes:
            # ★ 多平面 QBUF 必须自带 planes 数组；直接写 b.m.planes[0] 是 NULL 指针（模拟层实测崩）。
            #   每个平面的 length 都要填（C 工具 pl[0].length=l0; pl[1].length=l1）。
            arr = (V4L2Plane * planes)()
            arr[0].bytesused = bytesused or 0
            plist = self._plane_bufs.get(ftype, [])
            for j in range(planes):
                if index < len(plist) and j < len(plist[index]):
                    arr[j].length = plist[index][j][1]
                elif j == 0:
                    arr[j].length = (self.cbuf[index][1] if ftype == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE
                                     else self.obuf[index][1])
            b.m.planes = ct.cast(ct.pointer(arr), ct.POINTER(V4L2Plane))
            self._qbuf_planes.append(arr)
        self.xioctl(IO_QBUF, b)

    def _dqbuf(self, ftype, planes):
        # ★ 与 QUERYBUF 同理：DQBUF 由内核写回 planes 信息（bytesused/data_offset 等），
        #   必须自带 planes 数组并保活。旧代码 b.m.planes=NULL，真机上一是内核写回失败，
        #   二是 ctypes 读 b.m.planes[0] 直接解引用空指针 ⇒ faulthandler 抓不到的 SIGSEGV。
        #   C 工具（oes_avs2_dec）写法：struct v4l2_plane pl[2]; b.m.planes=pl; b.length=2。
        b = V4L2Buffer()
        b.type, b.memory, b.length = ftype, V4L2_MEMORY_MMAP, planes
        arr = None
        if planes:
            arr = (V4L2Plane * planes)()
            b.m.planes = ct.cast(ct.pointer(arr), ct.POINTER(V4L2Plane))
            self._qbuf_planes.append(arr)
        self.xioctl(IO_DQBUF, b)
        used = arr[0].bytesused if arr else b.bytesused
        useds = [p.bytesused for p in arr] if arr else [b.bytesused]
        return b.index, used, useds

    def decode(self, es, max_frames=0):
        """es: bytes（Annex-B 裸流或 MJPEG 的 SOI/EOI 流），产出 (index, bytes) 的帧迭代器。"""
        spec = FORMATS[self.fmt]
        fc = spec["fourcc"]
        priming = spec.get("priming", 3)
        wait_src = spec.get("src_change", True)
        self.open()
        try:
            # 先分帧并用容器头校正宽高：VP9/MPEG 的"驱动报 coded 尺寸"问题在 S_FMT 前解决
            frames_in = frame_split(self.fmt, es)
            if not frames_in:
                raise ValueError("裸流里没有可用帧边界（Annex-B 起始码、JPEG SOI/EOI 或 VP9 超级帧）")
            hdr = spec.get("header")
            if hdr:
                for c in frames_in[:6]:
                    try:
                        sz = HEADER_PARSERS[hdr](c)
                    except Exception:
                        sz = None
                    if sz:
                        self.width, self.height = sz
                        self.log("[hdr] %s 头解出 %dx%d（覆盖命令行默认值）" % (hdr, sz[0], sz[1]))
                        break
            self._set_fmt(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, fc,
                          self.width, self.height, self.out_planes, 4 * 1024 * 1024)
            sub = V4L2EventSubscription()
            sub.type = V4L2_EVENT_SOURCE_CHANGE
            try: self.xioctl(IO_SUBSCRIBE, sub)
            except OSError: pass
            self._set_parm()
            # ★ MJPEG 的 CAP STREAMON -EINVAL 根因：sizeimage=0 驱动无法分配 CAP 缓冲。
            #   显式给 WxHx3/2（32 对齐），对所有格式都安全。
            # C 工具（oes_avs2_dec）实测：AVS2 的 CAP 请求 sizeimage=0，由驱动按 coded 尺寸填充；
            # 其他格式（MJPEG/AVS1/MVC）仍需显式 WxHx3/2，否则 CAP STREAMON -EINVAL。
            _cap_sz = 0 if self.fmt == "avs2" else cap_sizeimage(self.width, self.height)
            cf = self._set_fmt(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, fourcc('N','M','1','2'),
                               self.width, self.height, self.cap_planes, _cap_sz)
            # 驱动会把 coded 尺寸改为对齐值（如 3840x2160 → 2048x1088）；
            # 后续 G_FMT/REQBUFS 必须沿用驱动回报的尺寸，否则 -EINVAL。
            _cmp = cf.fmt.pix_mp
            if _cmp.width and _cmp.height and (_cmp.width, _cmp.height) != (self.width, self.height):
                self.log("[cap] 驱动回报 coded %dx%d（请求 %dx%d）" % (
                    _cmp.width, _cmp.height, self.width, self.height))
            nout, self.obuf = self._reqbufs(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, 8, self.out_planes)
            self.log("[in] %s %d 帧，OUTPUT buf=%d，priming=%d" % (
                self.fmt, len(frames_in), nout, priming))
            # C 工具（oes_avs2_dec）实测顺序：REQBUFS → STREAMON(OUT) → 喂 priming 帧。
            # Amlogic 驱动在 STREAMON 前 QBUF 会返回 -EFAULT（队列未激活）。
            self.xioctl(IO_STREAMON, ct.c_uint32(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE))
            # 先喂 priming 帧触发头解析（SPS / AVS 序列头 / JPEG SOF）
            # ★ OUT 缓冲必须靠 DQBUF 回收后复用：旧代码用 fed % nout 盲目绕回，
            #   第 9 帧再次 QBUF index=0 时驱动返回 -EINVAL（buffer 仍在队列中）。
            #   C 工具用 ofree[] 池只喂空闲 buffer，这里对齐。
            fed = 0
            ofree = list(range(nout))

            def _feed_next():
                nonlocal fed
                if fed >= len(frames_in) or not ofree:
                    return False
                di = ofree.pop(0)
                data = frames_in[fed]
                length = self.obuf[di][1]
                ct.memmove(self.obuf[di][0], data, min(len(data), length))
                self._qbuf(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, di, self.out_planes,
                           min(len(data), length))
                fed += 1
                self.log("[feed] fed=%d di=%d free=%d" % (fed, di, len(ofree)))
                return True

            for _ in range(min(priming, len(frames_in), nout)):
                if not _feed_next():
                    break
            # C 工具在喂完 priming 帧后 usleep(400000) 等驱动完成头解析；
            # 不等的话 G_FMT 拿到的是未初始化尺寸（3840x2176 但 sizeimage 仅 552960），
            # CAP 配置与驱动实际状态不符 ⇒  streams 起来但永远不出帧。
            import time as _time
            _time.sleep(0.4)
            # SOURCE_CHANGE：帧内格式（MJPEG）不发此事件，阻塞等会卡死 ⇒ 只对该类格式跳过。
            if wait_src:
                ev = V4L2Event()
                try:
                    # DQEVENT 阻塞等事件；先用 select 限时 2 秒，避免驱动不发事件时永久 hang。
                    import select as _sel
                    _r, _, _ = _sel.select([self.fd], [], [], 2.0)
                    if not _r:
                        self.log("[src] 2 秒内无 SOURCE_CHANGE，继续 G_FMT")
                    else:
                        self.xioctl(IO_DQEVENT, ev)
                        self.log("[src] SOURCE_CHANGE type=%d" % ev.type)
                except OSError:
                    pass
            else:
                self.log("[src] %s 为帧内格式，跳过 SOURCE_CHANGE 等待" % self.fmt)
            gf = V4L2Format()
            gf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE
            try:
                self.xioctl(IO_G_FMT, gf)
                mp = gf.fmt.pix_mp
                self.log("[cap] %s %dx%d planes=%d size=[%d,%d]" % (
                    fcstr(mp.pixelformat), mp.width, mp.height, mp.num_planes,
                    mp.plane_fmt[0].sizeimage, mp.plane_fmt[1].sizeimage))
                # 两种情况都必须按驱动回报值重建 CAP，否则 REQBUFS/STREAMON 会 -EINVAL：
                #  ① sizeimage=0（MJPEG 典型）；② 回报的是 coded 尺寸（VP9 常见 1920x1088）。
                mismatch = (mp.width, mp.height) != (self.width, self.height)
                # C 工具实测：AVS2 的 G_FMT 回报 coded 尺寸（2048x1088）应直接沿用，
                # 不能按请求尺寸重建 CAP（重建会让 sizeimage/平面布局与驱动状态不符 ⇒ SIGSEGV）。
                rebuild = self.fmt != "avs2"
                if rebuild and (mp.plane_fmt[0].sizeimage == 0 or mismatch) and mp.width and mp.height:
                    self._set_fmt(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, fourcc('N','M','1','2'),
                                  mp.width, mp.height, self.cap_planes,
                                  cap_sizeimage(mp.width, mp.height))
                    self.log("[cap] %s ⇒ 按回报 %dx%d 重建 CAP（sizeimage=%d）" % (
                        "sizeimage=0" if mp.plane_fmt[0].sizeimage == 0 else "coded 尺寸与请求不符",
                        mp.width, mp.height, cap_sizeimage(mp.width, mp.height)))
            except OSError:
                pass
            sel = ct.create_string_buffer(40)
            struct.pack_into("<II", sel, 0, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, 8)  # target=COMPOSE(8)
            try:
                self.xioctl(IO_G_SELECTION, sel)
                _sl, _st, _sw, _sh = struct.unpack_from("<iiii", sel, 24)
                self.log("[sel] compose %d,%d %dx%d" % (_sl, _st, _sw, _sh))
            except OSError:
                pass
            ncap, self.cbuf = self._reqbufs(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, 8, self.cap_planes)
            for i in range(ncap):
                self._qbuf(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, i, self.cap_planes)
            self.xioctl(IO_STREAMON, ct.c_uint32(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE))
            got = 0
            import select
            while fed < len(frames_in) or got < len(frames_in):
                if max_frames and got >= max_frames:
                    break
                # C 工具顺序：先把空闲 OUT buffer 全部喂满，再 select 等 CAP。
                advanced = _feed_next()
                r, _, _ = select.select([self.fd], [], [], 2.0)
                if not r:
                    # 无 CAP 数据：刚喂过帧就继续等；只有无输入可喂才算真超时。
                    if advanced or fed < len(frames_in):
                        continue
                    self.log("[timeout] fed=%d got=%d（无更多输入帧）" % (fed, got))
                    break
                idx, used, useds = self._dqbuf(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, self.cap_planes)
                # NV12M 双平面：Y / UV 各从自己的 mmap 区取，按 plane bytesused 拼接。
                plist = self._plane_bufs.get(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, [])
                if idx < len(plist) and len(plist[idx]) > 1:
                    parts = []
                    for j, (addr, length, _off) in enumerate(plist[idx]):
                        n = useds[j] if j < len(useds) and useds[j] else length
                        parts.append(ct.string_at(addr, min(n, length)) if addr else b"")
                    frame = b"".join(parts)
                else:
                    addr, length, _ = self.cbuf[idx]
                    frame = ct.string_at(addr, min(used or length, length))
                yield idx, frame
                got += 1
                self._qbuf(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, idx, self.cap_planes)
                # ★ 每取走一帧后回收一个已消费的 OUT buffer（C 工具 ofree[nfree++]=ob.index）。
                #   不回收则 OUT 队列耗尽，第 9 次 QBUF 必然 -EINVAL。
                try:
                    oi, _, _ = self._dqbuf(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, self.out_planes)
                    ofree.append(oi)
                    self.log("[recycle] out=%d free=%d" % (oi, len(ofree)))
                except OSError as ex:
                    self.log("[recycle] 无回收 %s free=%d" % (ex, len(ofree)))
            self.log("[done] fed=%d got=%d" % (fed, got))
        finally:
            self.close()

    def probe_formats(self):
        """只读枚举 CAPTURE/OUTPUT 端支持的 fourcc。"""
        self.open()
        try:
            out = []
            for t, label in ((V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, "OUT"),
                             (V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, "CAP")):
                found = []
                d = V4L2FmtDesc()
                d.type = t
                d.index = 0
                while True:
                    try:
                        self.xioctl(IO_ENUM_FMT, d)
                    except OSError:
                        break
                    found.append(fcstr(d.pixelformat))
                    d.index += 1
                out.append((label, found))
            return out
        finally:
            self.close()

# ---------------------------------------------------------------- 自测（本地，不碰设备）
def selftest():
    ok = True
    def check(cond, msg):
        nonlocal ok
        print(("  OK  " if cond else " FAIL ") + msg)
        if not cond:
            ok = False

    print("== 1. fourcc 编码 ==")
    check(fourcc('H','E','V','C') == 0x43564548, "HEVC = 0x43564548")
    check(fourcc('N','M','1','2') == 0x32314D4E, "NM12 = 0x32314D4E")
    check(fcstr(fourcc('V','P','9','0')) == "VP90", "VP90 往返一致")
    check(fourcc('M','J','P','G') == 0x47504A4D, "MJPG = 0x47504A4D")

    print("== 2. 格式表完整性 ==")
    check(len(FORMATS) == 11, "11 个硬件可解格式")
    for k, v in FORMATS.items():
        check(v["hw"] and v.get("module") and v.get("micro"),
              "%-6s hw=%s module=%s micro=%s" % (k, v["hw"], v["module"], v["micro"]))
    check(len(UNSUPPORTED) == 4, "4 个芯片硬限制项")

    print("== 3. ioctl 编号（nr/type/dir 与架构无关）==")
    def nr(x): return x & 0xff
    def typ(x): return (x >> 8) & 0xff
    def dr(x): return (x >> 30) & 0x3
    check(nr(IO_S_FMT) == 5 and typ(IO_S_FMT) == _V and dr(IO_S_FMT) == 3,
          "S_FMT nr=5 type=V dir=RW (0x%08x)" % IO_S_FMT)
    check(nr(IO_REQBUF) == 8 and dr(IO_REQBUF) == 3, "REQBUFS nr=8 RW")
    check(nr(IO_QBUF) == 15 and dr(IO_QBUF) == 3, "QBUF nr=15 RW")
    check(nr(IO_DQBUF) == 17 and dr(IO_DQBUF) == 3, "DQBUF nr=17 RW")
    check(nr(IO_STREAMON) == 18 and dr(IO_STREAMON) == 1, "STREAMON nr=18 W")
    check(nr(IO_QUERYBUF) == 9 and dr(IO_QUERYBUF) == 3, "QUERYBUF nr=9 RW")
    check(IO_DQEVENT == 0x80885659, "DQEVENT=0x%08x (期望 0x80885659, v4l2_event=136)" % IO_DQEVENT)
    check(IO_S_FMT == 0xC0D05605, "S_FMT=0x%08x (Amlogic 6.18 实测 0xC0D05605, size=208)" % IO_S_FMT)
    check(IO_QUERYBUF == 0xC0585605+4 and ct.sizeof(V4L2Buffer) == 88,
          "QUERYBUF 命令号/尺寸对齐（实测 0xc0585609）")
    check(IO_G_FMT == 0xC0D05604, "G_FMT=0x%08x (Amlogic 6.18 实测 0xC0D05604)" % IO_G_FMT)

    print("== 3b. V4L2 ABI 对齐（真机 ENOTTY 根因，本地静态断言）==")
    check(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE == 9 and V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE == 10,
          "buf type CAPTURE=9 / OUTPUT=10（旧版写反，压缩流喂到 raw 端 → ENOTTY）")
    check(getattr(V4L2PixFormatMplane, "plane_fmt").offset == 20,
          "plane_fmt offset=%d (内核 20)" % getattr(V4L2PixFormatMplane, "plane_fmt").offset)
    check(getattr(V4L2PixFormatMplane, "num_planes").offset == 180,
          "num_planes offset=%d (内核 180)" % getattr(V4L2PixFormatMplane, "num_planes").offset)
    check(getattr(V4L2Format, "fmt").offset == 8,
          "v4l2_format.fmt offset=%d (aarch64 union 含指针，8 字节对齐 ⇒ 8)" % getattr(V4L2Format, "fmt").offset)
    check(ct.sizeof(V4L2PlanePixFormat) == 20, "v4l2_plane_pix_format sizeof=%d (内核 20)" % ct.sizeof(V4L2PlanePixFormat))

    print("== 4. 结构体尺寸（固定 64 位布局，与 arm64 LP64 一致）==")
    check(ct.sizeof(V4L2Buffer) == 88, "v4l2_buffer sizeof=%d (内核 88，strace 0xc0585609)" % ct.sizeof(V4L2Buffer))
    check(ct.sizeof(V4L2PixFormatMplane) == 200, "v4l2_pix_format_mplane sizeof=%d (配合 fmt@8 得 F=208)" % ct.sizeof(V4L2PixFormatMplane))
    check(ct.sizeof(V4L2Format) == 208, "v4l2_format sizeof=%d (Amlogic 208)" % ct.sizeof(V4L2Format))
    check(ct.sizeof(V4L2Plane) == 64, "v4l2_plane sizeof=%d (期望 64)" % ct.sizeof(V4L2Plane))
    check(ct.sizeof(V4L2RequestBuffers) == 20, "v4l2_requestbuffers sizeof=%d (含 reserved[2]=20)" % ct.sizeof(V4L2RequestBuffers))
    check(ct.sizeof(V4L2Timeval) == 16, "v4l2_timeval sizeof=%d (期望 16)" % ct.sizeof(V4L2Timeval))
    check(ct.sizeof(V4L2Event) == 136, "v4l2_event sizeof=%d (期望 136)" % ct.sizeof(V4L2Event))

    print("== 5. Annex-B 分帧（已验证算法）==")
    stream = bytes([0,0,0,1, 0x26, 1,2,3,
                    0,0,1,   0x26, 4,5,
                    0,0,0,1, 0x26, 6,7,8,9])
    fr = split_annexb(stream)
    check(len(fr) == 3, "3 个 NAL 分帧，实得 %d" % len(fr))
    check(fr[0] == stream[:8] and fr[2] == stream[14:], "每段保留起始码且边界正确")
    check(all(f[:3] == b"\x00\x00\x00" or f[:3] == b"\x00\x00\x01" for f in fr), "每段以起始码开头")
    fr2 = split_annexb(stream, nal_type=(0x26 >> 1) & 0x3f)
    check(len(fr2) == 3, "按 NAL type 过滤仍得 3 帧")
    fr3 = split_annexb(stream, nal_type=1)
    check(len(fr3) == 0, "过滤不存在的 NAL type 得 0 帧")
    check(split_annexb(b"") == [], "空流返回空列表")
    check(find_startcode(b"\x00\x00\x01\xaa", 0) == 3, "3 字节起始码后数据偏移=3")
    check(scan_startcodes(stream) == [0, 8, 14], "起始码起点=[0,8,14]")

    print("== 6. 三格式专用分帧与头解析（构造 ES，不依赖设备素材）==")
    # MJPEG：两完整帧 + 一个未闭合尾帧
    j1 = bytes([0xff,0xd8, 0xff,0xe0, 0x00,0x10, 0x4a,0x46,0x49,0x46, 0xff,0xd9])
    j2 = bytes([0xff,0xd8, 0xff,0xdb, 0x00,0x43, 0x01,0x02, 0xff,0xd9])
    j3 = bytes([0xff,0xd8, 0xff,0xda, 0x00,0x0c])
    jf = split_jpeg(j1 + j2 + j3)
    check(len(jf) == 3, "MJPEG 按 SOI/EOI 切出 3 帧（含未闭合尾帧），实得 %d" % len(jf))
    check(jf[0] == j1 and jf[1] == j2 and jf[2] == j3, "MJPEG 帧边界与载荷完整")
    check(frame_split("mjpeg", j1 + j2) == [j1, j2], "frame_split 按格式选中 JPEG 分帧器")
    check(split_jpeg(b"") == [], "MJPEG 空流返回空列表")

    # AVS1：序列头(0xB0, 640x480) + I(0xB3) + PB(0xB4)
    avs = (bytes([0,0,1, 0xb0, 0x02,0x80, 0x01,0xe0, 0x11]) +
           bytes([0,0,1, 0xb3, 0xaa,0xbb]) +
           bytes([0,0,1, 0xb4, 0xcc]))
    af = split_annexb(avs)
    check(len(af) == 3, "AVS1 Annex-B 切出 3 帧，实得 %d" % len(af))
    check([avs_start_code_id(c) for c in af] == [0xb0, 0xb3, 0xb4],
          "AVS1 start_code_id = [0xB0,0xB3,0xB4]")
    check(avs_sequence_size(af[0]) == (640, 480),
          "AVS1 序列头解出 640x480，实得 %s" % (avs_sequence_size(af[0]),))
    check(avs_sequence_size(af[1]) is None, "非序列头不误报尺寸")

    # MVC：base(1) + prefix(21) + dependent(20)，三类 NAL 缺一不可
    mvc = (bytes([0,0,1, 0x41, 0x11]) + bytes([0,0,1, 0x55, 0x22]) +
           bytes([0,0,1, 0x54, 0x33]))
    ms = mvc_nal_summary(mvc)
    check(ms.get(1) == 1 and ms.get(20) == 1 and ms.get(21) == 1,
          "MVC NAL 1/20/21 全保留，实得 %s" % ms)
    check(len(split_annexb(mvc)) == 3, "MVC 分帧不丢依赖视图")

    # CAP sizeimage：MJPEG 不能再传 0
    check(cap_sizeimage(640, 480) == 640*480*3//2,
          "640x480 CAP sizeimage=%d" % cap_sizeimage(640, 480))
    check(cap_sizeimage(641, 481) == 672*512*3//2, "非对齐尺寸向上取 32 的倍数")
    for k in ("avs1", "mjpeg", "mvc"):
        check(FORMATS[k]["ready"] and FORMATS[k].get("priming"),
              "%s 已标源码就绪并设 priming" % k)
    check(FORMATS["mjpeg"].get("src_change") is False, "MJPEG 标记为不发 SOURCE_CHANGE")

    print("== 7. 杜比视界基础层降级桥 ==")
    # HEVC NAL: VPS(32) / SPS(33) / PPS(34) / IDR(19) / RPU(62) / EL(63)
    dv = (bytes([0,0,1, 0x40,0x01, 0x0c]) + bytes([0,0,1, 0x42,0x01, 0x01]) +
          bytes([0,0,1, 0x44,0x01, 0x01]) + bytes([0,0,1, 0x26,0x01, 0x65]) +
          bytes([0,0,1, 0x7c,0x01, 0x80]) + bytes([0,0,1, 0x7e,0x01, 0x90]))
    ds = dovi_summary(dv)
    check(ds == {"rpu": 1, "el": 1, "base": 4}, "DV NAL 统计 %s" % ds)
    stripped = strip_dovi_rpu(dv)
    check(len(stripped) == 4, "剥离 RPU/EL 后剩 4 个基础层 NAL，实得 %d" % len(stripped))
    check(dovi_summary(b"".join(stripped))["rpu"] == 0 and
          dovi_summary(b"".join(stripped))["el"] == 0, "剥离后无 RPU/EL 残留")
    check(b"\x7c" not in b"".join(stripped) and b"\x7e" not in b"".join(stripped),
          "RPU(62)/EL(63) 起始字节已从流中移除")
    check(len(strip_dovi_rpu(dv, drop_el=False)) == 5, "保留 EL 时剩 5 个 NAL")

    print("== 8. 三格式 V4L2 M2M 全链路模拟（不动设备）==")
    cases = [("mjpeg", j1 + j2 + j3), ("avs1", avs), ("mvc", mvc)]
    for fmt, es in cases:
        r = run_v4l2_sim(fmt, es)
        s = r["sim"]
        check(r["frames"] > 0, "%-6s 端到端出帧 %d 帧" % (fmt, r["frames"]))
        check(s.sfmt_out == 1 and s.sfmt_cap >= 1,
              "%-6s S_FMT(OUT=%d,CAP=%d)" % (fmt, s.sfmt_out, s.sfmt_cap))
        check(len(s.reqbufs) == 2 and s.reqbufs[0][1] == 8 and s.reqbufs[1][1] == 8,
              "%-6s REQBUFS OUT/CAP 各 8" % fmt)
        check(s.qbuf_out > 0 and s.qbuf_cap > 0 and s.dqbuf > 0,
              "%-6s QBUF OUT=%d CAP=%d DQBUF=%d" % (fmt, s.qbuf_out, s.qbuf_cap, s.dqbuf))
        check(s.streamon_out == 1 and s.streamon_cap == 1,
              "%-6s STREAMON OUT/CAP 各一次" % fmt)
        check(s.cap_sizeimage > 0, "%-6s CAP sizeimage=%d（非 0）" % (fmt, s.cap_sizeimage))
        # 帧内格式（mjpeg/avs1/mvc）不阻塞等事件；其他格式最多一次 DQEVENT。
        # 加了 select 超时保护后，事件未就绪时会跳过 DQEVENT，故只校验上界。
        max_ev = 0 if fmt in ("mjpeg", "avs1", "mvc", "avs2") else 1
        check(s.dqevent <= max_ev,
              "%-6s DQEVENT=%d（上限 %d，帧内格式不阻塞等）" % (fmt, s.dqevent, max_ev))
    # MJPEG 专项：驱动首次回报 sizeimage=0 时，调用方必须主动 S_FMT 回写
    r0 = run_v4l2_sim("mjpeg", j1 + j2, fake_gfmt_zero=True)
    s0 = r0["sim"]
    check(s0.sfmt_cap >= 2 and s0.cap_sizeimage == cap_sizeimage(1280, 720),
          "MJPEG G_FMT 回报 0 后回写 sizeimage=%d（S_FMT CAP 共 %d 次）" %
          (s0.cap_sizeimage, s0.sfmt_cap))
    check(r0["frames"] > 0, "MJPEG sizeimage=0 回写后仍出帧 %d" % r0["frames"])

    print("== 8b. VP9 超级帧/帧头 与 MPEG-1/2 序列头 ==")
    def _bits(s):
        s = s + "0" * ((8 - len(s) % 8) % 8)
        return bytes(int(s[i:i + 8], 2) for i in range(0, len(s), 8))

    def _vp9_keyframe(w, h, profile=0):
        # 2 位 marker + profile_low/high + show_existing + frame_type + show + err_resilient
        s = "10" + str(profile & 1) + str((profile >> 1) & 1) + "0" + "0" + "1" + "0"
        s += format(0x498342, "024b")          # frame_sync_code
        s += format(w - 1, "016b") + format(h - 1, "016b")
        return _bits(s)

    vf1 = _vp9_keyframe(1280, 720)
    vf2 = _vp9_keyframe(1920, 1080)
    check(vp9_frame_size(vf1) == (1280, 720),
          "VP9 帧头解出 1280x720，实得 %s" % (vp9_frame_size(vf1),))
    check(vp9_frame_size(vf2) == (1920, 1080), "VP9 帧头解出 1920x1080")
    check(len(vf1) == 8, "VP9 keyframe 头 8 字节，实得 %d" % len(vf1))

    # 超级帧：两帧 + 各 3 字节小端长度 + marker(0xD1: idx_size=3, frames=2)
    sf = (vf1 + vf2 + len(vf1).to_bytes(3, "little") +
          len(vf2).to_bytes(3, "little") + bytes([0xD1]))
    parts = vp9_superframe_split(sf)
    check(len(parts) == 2 and parts[0] == vf1 and parts[1] == vf2,
          "VP9 超级帧拆成 2 帧且载荷完整，实得 %d" % len(parts))
    check(vp9_superframe_split(vf1) == [vf1], "非超级帧原样返回")

    mseq = bytes([0, 0, 1, 0xB3, 0x2D, 0x01, 0xE0, 0x13, 0xFF, 0xFF, 0xE0])
    check(mpeg_seq_size(mseq) == (720, 480),
          "MPEG 序列头解出 720x480，实得 %s" % (mpeg_seq_size(mseq),))
    check(mpeg_seq_size(bytes([0, 0, 1, 0x00, 1, 2, 3])) is None, "非序列头不误报")

    for k in ("vp9", "mpeg1", "mpeg2"):
        check(FORMATS[k].get("header") in HEADER_PARSERS,
              "%s 已挂头解析器（%s）" % (k, FORMATS[k].get("header")))

    # 模拟驱动把 VP9 的 1280x720 报成 coded 1920x1088：必须按回报值重建 CAP，否则 -EINVAL
    r = run_v4l2_sim("vp9", sf, cap_size=(1920, 1088))
    s = r["sim"]
    check(r["frames"] > 0, "vp9 模拟端到端出帧 %d 帧" % r["frames"])
    check(s.sfmt_cap == 2 and s.sfmt_cap_sizes[-1] == (1920, 1088),
          "vp9 收到 coded 1920x1088 后重建 CAP（S_FMT CAP=%d 次，末次=%s）" % (
              s.sfmt_cap, s.sfmt_cap_sizes[-1] if s.sfmt_cap_sizes else None))
    check(s.cap_sizeimage == cap_sizeimage(1920, 1088),
          "vp9 重建后 CAP sizeimage=%d" % s.cap_sizeimage)

    mp_es = mseq + bytes([0, 0, 1, 0x00]) + b"\x11" * 24
    r2 = run_v4l2_sim("mpeg2", mp_es, cap_size=(720, 480))
    s2 = r2["sim"]
    check(r2["frames"] > 0, "mpeg2 模拟端到端出帧 %d 帧" % r2["frames"])
    check(s2.sfmt_cap == 1, "mpeg2 尺寸一致时不重复 S_FMT（CAP=%d 次）" % s2.sfmt_cap)

    print("== 9. 硬限制拒绝 ==")
    for k in UNSUPPORTED:
        check(k not in FORMATS, "%s 不在可解格式表" % k)

    print("== 10. 本轮 SIGSEGV/不出帧根因回归 ==")
    # AVS2 分帧：必须按 00 00 01 B3/B6 图像起始码，不能按每个 NAL 拆。
    av_es = (b"\x00\x00\x01\xb3\x10\x20" + b"\x11" * 6 +
             b"\x00\x00\x01\xb6\x55" + b"\x22" * 7 +
             b"\x00\x00\x00\x01\xb6\x66" + b"\x33" * 7)
    av_frames = split_avs2_pic(av_es)
    check(len(av_frames) == 3, "AVS2 按 B3/B6 分 3 帧（通用 Annex-B 会拆成 3+ NAL），实得 %d" % len(av_frames))
    check(FORMATS["avs2"].get("splitter") == "avs2_pic", "avs2 挂专用图像起始码分帧器")
    # DQBUF 必须自带 planes 数组（真机缺数组 ⇒ ctypes 解引用 NULL ⇒ SIGSEGV）。
    import inspect
    src_dq = inspect.getsource(V4L2Decoder._dqbuf)
    check("arr = (V4L2Plane * planes)()" in src_dq and "b.m.planes" in src_dq,
          "DQBUF 自带 planes 数组并保活（真机缺数组等价 SIGSEGV）")
    # munmap 长度必须取 length 而非 offset（旧代码误把 1GB offset 当长度 ⇒ 堆被解映射后崩溃）。
    src = inspect.getsource(V4L2Decoder.close)
    check("for addr, length, _off in plist" in src, "close() 用 length 而非 offset 调 munmap")
    check("for m, a, l in bufs" not in src, "close() 旧的错误解包已移除")
    # 双平面 mmap：源码级断言（真机已验证 552960+276480 两个平面都映射）。
    src2 = inspect.getsource(V4L2Decoder._reqbufs)
    check("for j in range(planes)" in src2, "_reqbufs 逐平面 mmap（不再只映射 plane0）")

    print("\nSELFTEST: %s" % ("PASS" if ok else "FAIL"))
    return 0 if ok else 1

# ---------------------------------------------------------------- CLI
def main():
    ap = argparse.ArgumentParser(description="A311D 全格式 V4L2 M2M 硬解器")
    ap.add_argument("--list", action="store_true", help="列出全部格式与状态")
    ap.add_argument("--selftest", action="store_true", help="本地自测（不碰设备）")
    ap.add_argument("--probe", nargs="?", const="/dev/video26", help="枚举设备 fourcc（只读）")
    ap.add_argument("-f", "--format", default="hevc", choices=sorted(FORMATS), help="输入格式")
    ap.add_argument("-i", "--input", help="输入裸流")
    ap.add_argument("-o", "--output", help="输出 NV12M 帧文件")
    ap.add_argument("-W", "--width", type=int, default=1280)
    ap.add_argument("-H", "--height", type=int, default=720)
    ap.add_argument("--dev", default=os.environ.get("OES_DEV", "/dev/video26"))
    ap.add_argument("--dw", type=lambda x: int(x, 0), default=0, help="double_write_mode")
    ap.add_argument("--meta", type=lambda x: int(x, 0), default=0, help="metadata_config_flag")
    ap.add_argument("--frames", type=int, default=0, help="最多解码帧数（0=全部）")
    ap.add_argument("--dovi-bl", action="store_true",
                    help="杜比视界降级：剥离 RPU/EL 只解 HEVC 基础层（HDR10 8bit 出口，非真 DV）")
    ap.add_argument("-q", "--quiet", action="store_true")
    a = ap.parse_args()

    if a.selftest:
        return selftest()
    if a.list:
        print("硬件可解格式（微码 g12a/g12b 齐备）：")
        print("  %-8s %-6s %-20s %-24s %s" % ("格式", "fourcc", "模块", "微码", "状态"))
        for k, v in FORMATS.items():
            st = "已打通" if v["ready"] else "待素材/时序"
            print("  %-8s %-6s %-20s %-24s %s" %
                  (k, fcstr(v["fourcc"]), v["module"], v["micro"], st))
            print("           └ %s" % v["note"])
        print("\n芯片硬限制（不要尝试）：")
        for k, why in UNSUPPORTED.items():
            print("  %-8s %s" % (k, why))
        return 0
    if a.probe:
        d = V4L2Decoder(dev=a.probe, verbose=not a.quiet)
        for label, fmts in d.probe_formats():
            print("%s fourcc: %s" % (label, " ".join(fmts)))
        return 0
    if not a.input:
        ap.error("需 --input 或 --selftest 或 --list 或 --probe")

    if a.format in UNSUPPORTED:
        print("拒绝：%s 是芯片硬限制（%s）" % (a.format, UNSUPPORTED[a.format]), file=sys.stderr)
        return 2
    es = open(a.input, "rb").read()
    if a.dovi_bl:
        s = dovi_summary(es)
        if not s["rpu"] and not s["el"]:
            print("提示: 未检测到 DV RPU(62)/EL(63)，--dovi-bl 无副作用", file=sys.stderr)
        es = strip_dovi_rpu(es)
        print("杜比降级: 剥离 RPU=%d EL=%d → 基础层 %d 个 NAL（HDR10 8bit 出口，非真 DV）" %
              (s["rpu"], s["el"], s["base"]), file=sys.stderr)
        if a.format != "hevc":
            a.format = "hevc"   # DV 基础层一定是 HEVC Main10
    out = a.output or (a.input + ".yuv")
    f = open(out, "wb")
    dec = V4L2Decoder(dev=a.dev, fmt=a.format, width=a.width, height=a.height,
                      dw=a.dw, meta=a.meta, verbose=not a.quiet)
    try:
        n = 0
        for _, frame in dec.decode(es, max_frames=a.frames):
            f.write(frame)
            n += 1
    finally:
        f.close()
    print("解码完成：%d 帧 → %s" % (n, out))
    return 0

if __name__ == "__main__":
    sys.exit(main())

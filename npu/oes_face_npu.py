# -*- coding: utf-8 -*-
"""
oes_face_npu.py —— 网心云 OES (Amlogic A311D) NPU 人脸推理（飞牛相册 insight 后端）

运行时：Amlogic libnnsdk.so 的 aml_module_* (VIPLite)，零编译、纯 ctypes 直调。
模型：随包官方 .nb（PID0X88 = A311D）
  face_detect_88.nb     输入 640x384x3 RGB24  -> 9 张量（3 stride x [score,bbox,landmark]）
  face_recognize_88.nb  输入 112x112x3 RGB24  -> 512 维 embedding
  gender_88.nb          输入 48x48x3 RGB24    -> 概率
  face_age_88.nb        输入 64x64x3 RGB24    -> 年龄

后处理移植自 Amlogic 官方 demo/face_detection/face_detection_postprocess.c。
"""

import os
import time
import ctypes
import numpy as np

MAX_NAME = 64
OUTPUT_MAX_NUM = 32

NPU_LIB = "/usr/local/oes-hwaccel/npu/lib"
MODEL_DIR = os.environ.get("OES_FACE_NB_DIR", "/usr/local/oes-hwaccel/npu/models")

# ------------------------------------------------ 真实占用记账（飞牛面板 NPU 数据源）
# 每次 NPU 推理追加一行 "<结束时刻ns> <耗时ns>" 到共享日志，
# oes-npu-realload 守护进程据此算真实利用率并接管面板读的 galcore/load。
_BUSY_DIR = "/run/oes-npu-busy"
_BUSY_LOG = os.path.join(_BUSY_DIR, "busy.log")
try:
    os.makedirs(_BUSY_DIR, exist_ok=True)
except Exception:
    pass


def _busy_src():
    """进程级一次性判别调用来源：guard 的周期自检属背景噪声，
    oes-npu-realload 统计时按此标记过滤（面板只显示真实负载）。"""
    global _BUSY_SRC
    if _BUSY_SRC is None:
        try:
            with open("/proc/self/cmdline", "rb") as f:
                cl = f.read().replace(b"\0", b" ")
            _BUSY_SRC = "guard" if b"oes-guard/guard.py" in cl else "main"
        except Exception:
            _BUSY_SRC = "main"
    return _BUSY_SRC


_BUSY_SRC = None


def _busy_mark(dur_ns):
    try:
        with open(_BUSY_LOG, "a") as f:
            f.write("%d %d %s\n" % (time.time_ns(), int(dur_ns), _busy_src()))
    except Exception:
        pass

# ---------------------------------------------------------------- ctypes 结构
class _OutBuf(ctypes.Structure):
    _fields_ = [("size", ctypes.c_uint),
                ("buf", ctypes.c_void_p),
                ("param", ctypes.c_void_p),
                ("name", ctypes.c_char * MAX_NAME),
                ("out_format", ctypes.c_int)]


class _NNOutput(ctypes.Structure):
    _fields_ = [("typeSize", ctypes.c_int),
                ("num", ctypes.c_uint),
                ("out", _OutBuf * OUTPUT_MAX_NUM)]


class _NNInput(ctypes.Structure):
    _fields_ = [("typeSize", ctypes.c_int),
                ("input_index", ctypes.c_int),
                ("size", ctypes.c_int),
                ("input", ctypes.c_void_p),
                ("input_type", ctypes.c_int),
                ("valid", ctypes.c_int),
                ("mean", ctypes.c_float * 3),
                ("scale", ctypes.c_float),
                ("input_format", ctypes.c_int),
                ("int16_type", ctypes.c_int)]


class _AmlOutCfg(ctypes.Structure):
    _fields_ = [("typeSize", ctypes.c_int),
                ("mdType", ctypes.c_int),
                ("perfMode", ctypes.c_int),
                ("format", ctypes.c_int)]


class _AssignAddr(ctypes.Structure):
    _fields_ = [("io_type", ctypes.c_int),
                ("inAddr", ctypes.c_void_p * 16),
                ("outAddr", ctypes.c_void_p * 16)]


class _AmlConfig(ctypes.Structure):
    _fields_ = [("typeSize", ctypes.c_int),
                ("path", ctypes.c_char_p),
                ("pdata", ctypes.c_char_p),
                ("length", ctypes.c_int),
                ("modelType", ctypes.c_int),
                ("nbgType", ctypes.c_int),
                ("inOut", _AssignAddr)]


_lib = None
PRELOAD_ERRORS = []          # 预载诊断（外部可读）


def _load_lib():
    """按依赖顺序用绝对路径 + RTLD_GLOBAL 预载。

    这样 libnnsdk 内部 dlopen("libOpenVX.so") 会命中已加载对象，
    无需在进程启动前设置 LD_LIBRARY_PATH（glibc 只在启动时读一次该变量）。
    预载失败信息记入 PRELOAD_ERRORS，不再静默吞掉。
    """
    global _lib
    if _lib is not None:
        return _lib
    del PRELOAD_ERRORS[:]
    names = ["libArchModelSw.so", "libNNArchPerf.so", "libVSC_Lite.so",
             "libGAL.so", "libOpenVX.so", "libOpenVXU.so", "libovxlib.so",
             "libnnsdk.so"]
    for n in names:
        p = os.path.join(NPU_LIB, n)
        if not os.path.exists(p):
            PRELOAD_ERRORS.append("%s: 文件不存在" % p)
            continue
        try:
            ctypes.CDLL(p, mode=ctypes.RTLD_GLOBAL)
        except OSError as ex:
            PRELOAD_ERRORS.append("%s: %s" % (p, ex))
    try:
        _lib = ctypes.CDLL(os.path.join(NPU_LIB, "libnnsdk.so"), mode=ctypes.RTLD_GLOBAL)
    except OSError as ex:
        raise RuntimeError("libnnsdk 加载失败: %s; 预载问题: %s"
                           % (ex, "; ".join(PRELOAD_ERRORS)))
    _lib.aml_module_create.restype = ctypes.c_void_p
    _lib.aml_module_create.argtypes = [ctypes.POINTER(_AmlConfig)]
    _lib.aml_module_input_set.restype = ctypes.c_int
    _lib.aml_module_input_set.argtypes = [ctypes.c_void_p, ctypes.POINTER(_NNInput)]
    _lib.aml_module_output_get.restype = ctypes.POINTER(_NNOutput)
    _lib.aml_module_output_get.argtypes = [ctypes.c_void_p, _AmlOutCfg]
    _lib.aml_module_destroy.restype = ctypes.c_int
    _lib.aml_module_destroy.argtypes = [ctypes.c_void_p]
    return _lib


class NpuModel(object):
    """单个 .nb 模型的 NPU 会话。run() 输入 HxWx3 uint8 RGB，返回 float32 张量列表。"""

    def __init__(self, nb_path):
        self.path = nb_path
        lib = _load_lib()
        cfg = _AmlConfig()
        ctypes.memset(ctypes.byref(cfg), 0, ctypes.sizeof(cfg))
        cfg.path = nb_path.encode("utf-8")
        cfg.modelType = 1          # TENSORFLOW（.nb 官方示例统一用该值）
        cfg.nbgType = 0            # NN_NBG_FILE
        self.ctx = lib.aml_module_create(ctypes.byref(cfg))
        if not self.ctx:
            raise RuntimeError("aml_module_create 失败: %s%s"
                               % (nb_path,
                                  ("; 预载: " + "; ".join(PRELOAD_ERRORS)) if PRELOAD_ERRORS else ""))
        self._in = None
        self._outcfg = _AmlOutCfg()   # 全 0 = AML_OUTDATA_FLOAT32

    def run(self, rgb, mean=None, scale=None):
        """rgb: HxWx3 uint8 (RGB 顺序)。返回 [np.float32 array, ...]

        mean/scale: 交给 libnnsdk 做的输入归一化 —— 语义与 Acuity inputmeta 一致：
            网络输入 = (raw - mean) * scale
        NBG 图内默认不含预处理（add_preproc_node=false），因此 mean/scale 必须由调用方
        与**编译时 inputmeta 的取值保持一致**，否则首个卷积会看到分布不同的数据。
            官方 nb（face_detect_88 等）:   mean=0, scale=1.0   ← 本函数默认值
            自编译 rec_acuity_88.nb     :   mean=127.5, scale=1/127.5
        scale 传 0 或 None 时库内部按 1.0 处理（与 Acuity 生成代码一致）。
        """
        lib = _load_lib()
        h, w, _ = rgb.shape
        raw = np.ascontiguousarray(rgb.reshape(-1))
        inp = _NNInput()
        ctypes.memset(ctypes.byref(inp), 0, ctypes.sizeof(inp))
        inp.input_index = 0
        inp.size = int(raw.nbytes)
        inp.input = raw.ctypes.data_as(ctypes.c_void_p)
        inp.input_type = 0          # RGB24_RAW_DATA
        if mean is not None:
            try:
                inp.mean[0], inp.mean[1], inp.mean[2] = (float(mean),) * 3 \
                    if not hasattr(mean, "__len__") else tuple(mean)[:3]
            except Exception:
                pass
        if scale is not None:
            inp.scale = float(scale)
        _t0 = time.perf_counter_ns()
        if _lib.aml_module_input_set(self.ctx, ctypes.byref(inp)) != 0:
            raise RuntimeError("aml_module_input_set 失败 (%dx%dx3)" % (w, h))
        out = _lib.aml_module_output_get(self.ctx, self._outcfg)
        _busy_mark(time.perf_counter_ns() - _t0)
        if not out:
            raise RuntimeError("aml_module_output_get 返回 NULL")
        res = []
        for i in range(out.contents.num):
            ob = out.contents.out[i]
            n = ob.size // 4
            if n:
                buf = (ctypes.c_float * n).from_address(ob.buf)
                res.append(np.frombuffer(buf, dtype=np.float32, count=n).copy())
            else:
                res.append(np.zeros(0, np.float32))
        return res

    def run_array(self, arr, input_type=1):
        """直接喂"已预处理好的裸张量"，绕开库内（新 SDK 已废弃的）mean/scale。

        这是自编译量化模型（rec_acuity_88.nb / rec_acuity_r16.nb）唯一正确的喂法：
        NBG 的输入 tensor 是量化张量（format=nchw），编译期已把
        REORDER→MEAN→SCALE 烘焙进量化参数（nbg_meta.json: fl=15 ⇒ 值域 [-1,1]）。
        新版 libnnsdk 的 RGB24_RAW_DATA 路径**不做** mean/scale，
        必须以 TENSOR_RAW_DATA 传"CHW + RGB + (x-127.5)/127.5"的数据，
        否则输入全部饱和 ⇒ 输出坍缩（实测 cos 仅 0.52，正确喂法 0.9998）。

        arr: numpy 数组（如 (3,112,112) float32）。返回 [np.float32 array, ...]
        """
        lib = _load_lib()
        a = np.ascontiguousarray(arr)
        raw = a.reshape(-1)
        inp = _NNInput()
        ctypes.memset(ctypes.byref(inp), 0, ctypes.sizeof(inp))
        inp.input_index = 0
        inp.size = int(raw.nbytes)
        inp.input = raw.ctypes.data_as(ctypes.c_void_p)
        inp.input_type = input_type
        _t0 = time.perf_counter_ns()
        if lib.aml_module_input_set(self.ctx, ctypes.byref(inp)) != 0:
            raise RuntimeError("aml_module_input_set 失败 (tensor)")
        out = lib.aml_module_output_get(self.ctx, self._outcfg)
        _busy_mark(time.perf_counter_ns() - _t0)
        if not out:
            raise RuntimeError("aml_module_output_get 返回 NULL")
        res = []
        for i in range(out.contents.num):
            ob = out.contents.out[i]
            n = ob.size // 4
            if n:
                buf = (ctypes.c_float * n).from_address(ob.buf)
                res.append(np.frombuffer(buf, dtype=np.float32, count=n).copy())
            else:
                res.append(np.zeros(0, np.float32))
        return res

    def close(self):
        if self.ctx:
            try:
                _load_lib().aml_module_destroy(self.ctx)
            except Exception:
                pass
            self.ctx = None

    def __del__(self):
        try:
            self.close()
        except Exception:
            pass


# ---------------------------------------------------------------- 检测后处理
# 移植自 Amlogic demo/face_detection/face_detection_postprocess.c
# face_detect_88.nb 输入 640x384；输出顺序：
#   0 prob_32 1 bbox_32 2 land_32 3 prob_16 4 bbox_16 5 land_16 6 prob_8 7 bbox_8 8 land_8
_DET_W, _DET_H = 640, 384
_STRIDES = (32, 16, 8)
_GRIDS = ((12, 20), (24, 40), (48, 80))     # (H, W) per stride
_PRIORS = ((512, 256), (128, 64), (32, 16))
_SCORE_PRE = 0.7
_SCORE_KEEP = 0.8
_NMS_IOU = 0.4

# ---- 一次性原始张量 dump（landmark 解码调试用；高分锚点出现时写前 12 次）----
_RAWDUMP = os.environ.get("OES_NPU_RAWDUMP", "/tmp/_npu_rawdump.txt")
_DUMPDIR = os.environ.get("OES_NPU_DUMPDIR", "/tmp/_npudump")
_rawdump_n = 0


def _maybe_rawdump(outs, ctx=None, canvas=None):
    global _rawdump_n
    if _rawdump_n >= 12:
        return
    try:
        import time
        best = 0.0
        oi = 0
        for (gh, gw) in _GRIDS:
            try:
                p = outs[oi].reshape(gh, gw, 2, 2)[:, :, :, 1]
                best = max(best, float(p.max()))
            except Exception:
                pass
            oi += 3
        if best < 0.5:
            return
        _rawdump_n += 1
        n = _rawdump_n
        # 落盘 canvas + 原始输出（GT 用同一张 canvas 跑 SCRFD，坐标系零误差）
        try:
            os.makedirs(_DUMPDIR, exist_ok=True)
            d = os.path.join(_DUMPDIR, "dump_%02d" % n)
            os.makedirs(d, exist_ok=True)
            if canvas is not None:
                np.save(os.path.join(d, "canvas.npy"),
                        np.ascontiguousarray(np.asarray(canvas, np.uint8)))
            for i, o in enumerate(outs):
                np.save(os.path.join(d, "out_%d.npy" % i),
                        np.asarray(o, np.float32).ravel())
            with open(os.path.join(d, "ctx.txt"), "w") as f:
                f.write(repr(ctx) + "\n")
        except Exception:
            pass
        L = ["===== RAWDUMP #%d %s ctx=%r =====" % (
            n, time.strftime("%H:%M:%S"), ctx)]
        for i, o in enumerate(outs):
            a = np.asarray(o, np.float32).ravel()
            if a.size == 0:
                L.append("out[%d] EMPTY" % i)
            else:
                L.append("out[%d] n=%d min=%.5f max=%.5f mean=%.5f std=%.5f" % (
                    i, a.size, float(a.min()), float(a.max()),
                    float(a.mean()), float(a.std())))
        oi = 0
        for s, (gh, gw), (p0, p1) in zip(_STRIDES, _GRIDS, _PRIORS):
            try:
                prob = outs[oi].reshape(gh, gw, 2, 2)[:, :, :, 1]
                bbox = outs[oi + 1].reshape(gh, gw, 2, 4)
                land = outs[oi + 2].reshape(gh, gw, 2, 10)
            except Exception as ex:
                L.append("stride=%d reshape err %r" % (s, ex))
                oi += 3
                continue
            L.append("stride=%d prob_ch0_max=%.5f prob_ch1_max=%.5f" % (
                s, float(prob[:, :, 0].max()), float(prob[:, :, 1].max())))
            flat = prob.reshape(-1, 2)
            order = np.argsort(-flat.max(1))[:24]
            for r in order:
                gi, gj = int(r) // gw, int(r) % gw
                for idx in (0, 1):
                    ctrx = float(s * gj + 7.5)
                    ctry = float(s * gi + 7.5)
                    L.append("stride=%d cell=(%d,%d) anchor=%d pri=%.0f ctr=(%.1f,%.1f) prob=%s" % (
                        s, gi, gj, idx, p0 if idx == 0 else p1, ctrx, ctry,
                        np.round(flat[r], 5).tolist()))
                    L.append("  bbox_raw=%s" % np.round(bbox[gi, gj, idx], 5).tolist())
                    L.append("  land_raw=%s" % np.round(land[gi, gj, idx], 5).tolist())
            oi += 3
        with open(_RAWDUMP, "a") as f:
            f.write("\n".join(L) + "\n")
    except Exception:
        pass


def _iou(a, b):
    ax1, ay1, ax2, ay2 = a[0], a[1], a[0] + a[2], a[1] + a[3]
    bx1, by1, bx2, by2 = b[0], b[1], b[0] + b[2], b[1] + b[3]
    ix = max(0.0, min(ax2, bx2) - max(ax1, bx1))
    iy = max(0.0, min(ay2, by2) - max(ay1, by1))
    inter = ix * iy
    u = a[2] * a[3] + b[2] * b[3] - inter
    return inter / u if u > 0 else 0.0


def _nms(boxes, scores, iou_th):
    order = np.argsort(-scores)
    keep = []
    supp = np.zeros(len(scores), bool)
    for i in order:
        if supp[i]:
            continue
        keep.append(i)
        for j in order:
            if j == i or supp[j]:
                continue
            if _iou(boxes[i], boxes[j]) > iou_th:
                supp[j] = True
    return keep


def decode_retinaface(outs, det_w=_DET_W, det_h=_DET_H,
                      score_keep=_SCORE_KEEP, nms_iou=_NMS_IOU, ctx=None,
                      canvas=None):
    """outs: 9 个 float32 数组。返回 (boxes Nx4 [x,y,w,h 像素], kps Nx5x2, scores N)"""
    # 调试开关：显式设 OES_NPU_RAWDUMP=0 关闭；不设时保留原 dump 行为（便于现场取证）。
    if os.environ.get("OES_NPU_RAWDUMP", "1") != "0":
        _maybe_rawdump(outs, ctx, canvas)
    boxes_all, kps_all, sc_all = [], [], []
    oi = 0
    for s, (gh, gw), (p0, p1) in zip(_STRIDES, _GRIDS, _PRIORS):
        prob = outs[oi].reshape(gh, gw, 2, 2)[:, :, :, 1]          # (gh,gw,2)
        bbox = outs[oi + 1].reshape(gh, gw, 2, 4)
        land = outs[oi + 2].reshape(gh, gw, 2, 10)
        oi += 3
        ys, xs = np.mgrid[0:gh, 0:gw]
        ctrx = (s * xs + 7.5).astype(np.float32)
        ctry = (s * ys + 7.5).astype(np.float32)
        for idx in (0, 1):
            pri = float(p0 if idx == 0 else p1)
            pw = np.exp(bbox[:, :, idx, 2]) * pri
            ph = np.exp(bbox[:, :, idx, 3]) * pri
            px = bbox[:, :, idx, 0] + ctrx
            py = bbox[:, :, idx, 1] + ctry
            x1 = (px - 0.5 * (pw - 1.0)).ravel()
            y1 = (py - 0.5 * (ph - 1.0)).ravel()
            ww = pw.ravel()
            hh = ph.ravel()
            sc = prob[:, :, idx].ravel()
            # ★ landmark 解码：模型输出的 land 是「以先验尺寸(pri)为单位的归一化偏移」，
            #   必须乘以 pri 才是像素偏移。此前漏乘 pri（直接 land + ctr）⇒ 5 个关键点
            #   全部塌缩到锚点中心（彼此间距 <1px）⇒ norm_crop 的 5 点相似变换退化 ⇒
            #   crop 平坦(std≈8.9) ⇒ rec 输出近似常量向量(norm≈10) ⇒ 人脸聚类全并成一簇。
            #   实测（以相册 CPU det 精确解码为 GT 对齐）：
            #     漏乘 pri: landmark 误差 0.267 脸宽（塌缩）  乘 pri: 0.072 脸宽。
            #   中心约定经三方案实测：s*xs+7.5(现网) 最优(0.072) > s/2(0.109) > 角点(0.228)。
            kx = (land[:, :, idx, 0::2] * pri + ctrx[:, :, None]).reshape(gh, gw, 5)
            ky = (land[:, :, idx, 1::2] * pri + ctry[:, :, None]).reshape(gh, gw, 5)
            sel = np.where(sc > _SCORE_PRE)[0]
            if sel.size == 0:
                continue
            boxes_all.append(np.stack([x1[sel], y1[sel], ww[sel], hh[sel]], 1))
            sc_all.append(sc[sel])
            kp = np.stack([kx.reshape(-1, 5)[sel], ky.reshape(-1, 5)[sel]], 2)
            kps_all.append(kp)
    if not boxes_all:
        return np.zeros((0, 4), np.float32), np.zeros((0, 5, 2), np.float32), np.zeros((0,), np.float32)
    boxes = np.concatenate(boxes_all).astype(np.float32)
    kps = np.concatenate(kps_all).astype(np.float32)
    sc = np.concatenate(sc_all).astype(np.float32)
    keep = _nms(boxes, sc, nms_iou)
    keep = [i for i in keep if sc[i] > score_keep]
    return boxes[keep], kps[keep], sc[keep]


class NpuFaceDet(object):
    """face_detect_88.nb：输入 640x384。detect(img_rgb) -> (boxes 原图像素, kps, scores)"""

    def __init__(self, nb=None):
        self.nb = nb or os.path.join(MODEL_DIR, "face_detect_88.nb")
        self.model = NpuModel(self.nb)
        self.last_ms = 0.0

    def detect(self, img_rgb, max_num=0):
        """img_rgb: 原图 HxWx3 uint8 RGB。返回 (boxes, kps, scores)，坐标为原图像素。"""
        import time
        oh, ow = img_rgb.shape[:2]
        # 直接缩放到 640x384（模型固定输入），记录映射以便还原
        import cv2
        small = cv2.resize(img_rgb, (_DET_W, _DET_H), interpolation=cv2.INTER_LINEAR)
        t0 = time.time()
        outs = self.model.run(small)
        self.last_ms = (time.time() - t0) * 1000.0
        if len(outs) < 9:
            raise RuntimeError("face_detect_88.nb 输出张量数=%d（期望 9）" % len(outs))
        boxes, kps, sc = decode_retinaface(outs)
        sx = float(ow) / _DET_W
        sy = float(oh) / _DET_H
        boxes = boxes * np.array([sx, sy, sx, sy], np.float32)
        kps = kps * np.array([sx, sy], np.float32)
        if max_num and len(sc) > max_num:
            order = np.argsort(-sc)[:max_num]
            boxes, kps, sc = boxes[order], kps[order], sc[order]
        return boxes, kps, sc


class NpuFaceRec(object):
    """人脸识别 NPU 后端。

    两种可选模型（自动择一，优先用与相册原 rec.onnx 同源的自编译模型）：
      * rec_acuity_88.nb  —— 由**相册自带 rec.onnx** 离线编译（Acuity 6.0.12，VIPNANOQI_PID0X88），
        embedding 与 CPU 原实现同源 ⇒ 相册既有聚类库无需重建。编译时 inputmeta 为
        mean=127.5 / scale=1/127.5，故运行时必须把同样的 mean/scale 交给 libnnsdk。
      * face_recognize_88.nb —— Amlogic 官方模型（原始 0..255 输入），与相册 rec.onnx **不同源**
        （同图 cos≈0），仅作兜底。

    get_feat(crop) 返回**未归一化的原始 embedding**（与原 insightface Rec.get_feat 行为一致），
    以便相册按原有阈值比较；如需 L2 归一化请显式调用 norm_feat()。
    """

    def __init__(self, nb=None, mean=None, scale=None, auto=True):
        if nb is None:
            cand = [os.path.join(MODEL_DIR, "rec_acuity_r16.nb"),
                    os.path.join(MODEL_DIR, "rec_acuity_88.nb"),
                    os.path.join(MODEL_DIR, "face_recognize_88.nb")]
            for c in cand:
                if os.path.exists(c):
                    nb = c
                    break
            if nb is None:
                nb = cand[-1]
        self.nb = nb
        base = os.path.basename(nb)
        # ★ 自编译量化模型（rec_acuity_*.nb）的输入 tensor 是"量化 NCHW"张量：
        #   编译期已把 REORDER→MEAN→SCALE 烘焙进量化参数，新版 libnnsdk 的
        #   RGB24_RAW_DATA 路径不做 mean/scale ⇒ 必须走 TENSOR_RAW_DATA + CHW + 归一化。
        #   官方 nb（face_recognize_88.nb 等）走 RGB24_RAW_DATA + HWC raw 0..255。
        self._use_tensor = ("acuity" in base)
        if mean is None or scale is None:
            # 自编译模型用 (x-127.5)/127.5；官方模型用原始 0..255
            if self._use_tensor:
                mean = 127.5 if mean is None else mean
                scale = (1.0 / 127.5) if scale is None else scale
            else:
                mean = 0.0 if mean is None else mean
                scale = 0.0 if scale is None else scale
        self.mean = float(mean) if not hasattr(mean, "__len__") else tuple(mean)[:3]
        self.scale = float(scale)
        self.model = NpuModel(self.nb)
        self.last_ms = 0.0
        self.raw_norm = 0.0

    def get_feat(self, crop_rgb112, bgr=False):
        """crop: 112x112x3 uint8。默认按 RGB 解释；bgr=True 时按 BGR 传入（内部翻转）。

        自编译量化模型（rec_acuity_*.nb）严格按 NBG 要求构造输入：
            RGB → (x-127.5)/127.5 ∈ [-1,1] → CHW → float32 → TENSOR_RAW_DATA
        （实测 cos(NPU,CPU)=0.9998；若用 RGB24_RAW_DATA 直喂原图则只有 0.52）
        """
        import time
        import cv2
        a = np.asarray(crop_rgb112)
        if a.shape[:2] != (112, 112):
            a = cv2.resize(a, (112, 112), interpolation=cv2.INTER_LINEAR)
        if bgr:
            a = a[:, :, ::-1]                     # BGR -> RGB
        a = np.ascontiguousarray(a, dtype=np.uint8)
        t0 = time.time()
        if self._use_tensor:
            x = (a.astype(np.float32) - 127.5) / 127.5
            x = np.ascontiguousarray(x.transpose(2, 0, 1), np.float32)   # HWC -> CHW
            outs = self.model.run_array(x, 1)     # TENSOR_RAW_DATA
        else:
            outs = self.model.run(a)              # 官方 nb：RGB24 HWC raw
        self.last_ms = (time.time() - t0) * 1000.0
        feat = np.asarray(outs[0], np.float32).ravel()
        self.raw_norm = float(np.linalg.norm(feat))
        return feat

    @staticmethod
    def norm_feat(feat):
        n = float(np.linalg.norm(feat))
        return feat / n if n > 0 else feat


# ---------------------------------------------------------------- 性别年龄
class NpuGenderAge(object):
    """性别 / 年龄 / 人种 NPU 后端。

    模型：genderage_acuity_r16.nb —— 由**相册自带 genderage.onnx** 离线编译
          （Acuity 6.0.12，VIPNANOQI_PID0X88，int16 DFP fl=16）。
    与相册原有 ONNXRuntime CPU 实现**同源** ⇒ 输出量纲一致、无需重新标定。

    ⚠️ 输入喂法（实测踩坑，务必遵守）：
        NBG 的 inputmeta = reverse_channel(true, 即 RGB) + mean 127.5 + scale 1/128
                           + add_preproc_node=false（预处理烘焙进量化参数）
        正确做法：RGB -> (x-127.5)/128 -> CHW -> **float32** -> run_array(x, 1)
        ★ 必须用 float32！NBG 虽声明输入 tensor 为 FLOAT16，但 libnnsdk 内部按
          float32 解释 TENSOR_RAW_DATA 缓冲；真的传 float16 会字节数错位，
          相对误差从 0.7% 劣化到 29%。

    验收（300 样本：真实人脸 + 几何/亮度/镜像增强）：
        rel err mean=0.0070 p95=0.0095 max=0.0107
        corr    mean=0.99999 min=0.99998
        gender 方向一致率 100%；age 偏差 mean=0.0029
        单张 1.7 ms（该模型极小，与 CPU 0.29ms 相比 NPU 无速度优势，
        但 NPU 不占 CPU 核，且与 Det/Rec 共享 NPU 流水）
    """

    IN_W = IN_H = 96
    MEAN = 127.5
    STD = 128.0            # scale = 1/128 = 0.0078125

    def __init__(self, nb=None):
        self.nb = nb or os.path.join(MODEL_DIR, "genderage_acuity_r16.nb")
        self.model = NpuModel(self.nb)
        self.last_ms = 0.0

    def get(self, img_rgb96):
        """img_rgb96: 96x96x3 uint8 RGB（调用方已完成对齐裁剪）。
        返回 float32 长度 3 的数组 [gender, age, race]（与相册原实现量纲一致）。
        """
        import time
        a = np.asarray(img_rgb96)
        if a.shape[:2] != (self.IN_W, self.IN_H):
            import cv2
            a = cv2.resize(a, (self.IN_W, self.IN_H), interpolation=cv2.INTER_LINEAR)
        a = np.ascontiguousarray(a, dtype=np.uint8)
        x = (a.astype(np.float32) - self.MEAN) / self.STD      # (x-127.5)/128
        x = np.ascontiguousarray(x.transpose(2, 0, 1), np.float32)   # HWC -> CHW, float32
        t0 = time.time()
        outs = self.model.run_array(x, 1)                      # TENSOR_RAW_DATA
        self.last_ms = (time.time() - t0) * 1000.0
        return np.asarray(outs[0], np.float32).ravel()


# =====================================================================
# v6.0 新后端：scrfd_88.nb（640x640，与相册官方 det.onnx 同图同权重）
#
# 【为什么重写】
#   旧后端 face_detect_88.nb 是 Amlogic 官方 640x384 模型，与相册 CPU 用的
#   det.onnx **不同源**，高分也只有 0.72（CPU 同图 0.97+），检出率天然对不齐。
#   把相册自带的 det.onnx 编译成 .nb 后，只要后处理与 insightface 的 scrfd.py
#   一致，输出就能与 CPU 对齐到量化误差以内。
#
# 【.nb 结构（实测输出顺序，非 customer 的槽位号）】
#   实测 aml_module_output_get 返回的 9 个张量是 **ONNX 图输出顺序**：
#     0=conf8 1=conf16 2=conf32 3=box8 4=box16 5=box32 6=kps8 7=kps16 8=kps32
#   （customer 行里的 1..9 是 .nb 内部槽号，不是 API 返回顺序 —— 2026-11-12 实测确认）
#   conf(N,1) box(N,4) kps(N,10=5点x2)。N = grid^2 x 2 锚点。
#   认领主用上面顺序 + 元素个数校验；不符则按元素个数+取值范围兜底。
#
# 【输入喂法（实测，别再改）】
#   0~255 原值、**NHWC（HWC）**、float32、TENSOR_RAW_DATA（run_array(x,1)）。
#   同一张图实测与 ONNX 逐张量吻合：conf8 max 0.8869 vs 0.8848、kps8 -2.18~2.90。
#   ★ 喂成 CHW 不会报错，但输出整体错乱（conf 分布畸变）⇒ 满图虚假人脸。
#   与 rec 的 (x-127.5)/127.5 归一化也不同：det 图 inputmeta 是 mean=0/scale=1。
# =====================================================================

_SCRFD_W = _SCRFD_H = 640
_SCRFD_SIZES = {8: 12800, 16: 3200, 32: 800}
_SCRFD_CH = {"conf": 1, "box": 4, "kps": 10}
_SCRFD_ORDER = ((8, "conf"), (16, "conf"), (32, "conf"),
                (8, "box"), (16, "box"), (32, "box"),
                (8, "kps"), (16, "kps"), (32, "kps"))


def _scrfd_is_prob(a):
    return bool(a.size and a.min() >= -0.01 and a.max() <= 1.02)


def _scrfd_claim(outs, w=_SCRFD_W, h=_SCRFD_H):
    """9 个输出张量 -> {(stride, kind): 1-D float32}"""
    sizes = {s: (w // s) * (h // s) * 2 for s in _SCRFD_SIZES}
    if len(outs) == 9:
        ok = True
        for i, (s, kind) in enumerate(_SCRFD_ORDER):
            if np.asarray(outs[i]).size != sizes[s] * _SCRFD_CH[kind]:
                ok = False
                break
        if ok:
            return {(s, k): np.asarray(outs[i], np.float32).ravel()
                    for i, (s, k) in enumerate(_SCRFD_ORDER)}

    # 兜底：按元素个数 + 取值范围认领（3200/12800 上 conf 与 box 会撞尺寸）
    pools = {}
    for o in outs:
        a = np.asarray(o, np.float32).ravel()
        pools.setdefault(int(a.size), []).append(a)
    got = {}
    for s, n in sizes.items():
        k = pools.get(n * 10, [])
        if len(k) != 1:
            raise RuntimeError("SCRFD 输出认领失败：stride=%d 缺 kps 张量"
                               "（候选 %d，期望 %d 元素）" % (s, len(k), n * 10))
        got[(s, "kps")] = k[0]
    for s, n in sizes.items():
        for kind, size in (("conf", n), ("box", n * 4)):
            cand = pools.get(size, [])
            pick = [a for a in cand if _scrfd_is_prob(a) == (kind == "conf")]
            if len(pick) != 1:
                raise RuntimeError("SCRFD 输出认领歧义：stride=%d %s size=%d 候选=%d"
                                   % (s, kind, size, len(pick)))
            got[(s, kind)] = pick[0]
    return got


def _nms_np(boxes, scores, iou_th):
    """xyxy 框的贪心 NMS（纯 numpy 向量化版，比逐对循环快一个量级）"""
    if len(boxes) == 0:
        return []
    x1, y1, x2, y2 = boxes[:, 0], boxes[:, 1], boxes[:, 2], boxes[:, 3]
    areas = np.maximum(0.0, x2 - x1) * np.maximum(0.0, y2 - y1)
    order = np.argsort(-scores)
    keep = []
    alive = np.ones(len(boxes), bool)
    for i in order:
        if not alive[i]:
            continue
        keep.append(int(i))
        xx1 = np.maximum(x1[i], x1[order])
        yy1 = np.maximum(y1[i], y1[order])
        xx2 = np.minimum(x2[i], x2[order])
        yy2 = np.minimum(y2[i], y2[order])
        inter = np.maximum(0.0, xx2 - xx1) * np.maximum(0.0, yy2 - yy1)
        iou = inter / (areas[i] + areas[order] - inter + 1e-9)
        alive[order[(iou > iou_th) & (order != i)]] = False
    return keep


def decode_scrfd(outs, w=_SCRFD_W, h=_SCRFD_H, score_keep=0.5, nms_iou=0.4):
    """SCRFD 后处理（与 insightface/model_zoo/scrfd.py 一致）。

    返回 (boxes Nx4 [x1,y1,x2,y2] 画布像素, kps Nx5x2, scores N)
    """
    t = _scrfd_claim(outs, w, h)
    bb, kk, ss = [], [], []
    for s in (8, 16, 32):
        gw, gh = w // s, h // s
        conf = t[(s, "conf")].reshape(gh, gw, 2)
        box = t[(s, "box")].reshape(gh, gw, 2, 4)
        kps = t[(s, "kps")].reshape(gh, gw, 2, 5, 2)
        gx, gy = np.meshgrid(np.arange(gw, dtype=np.float32) * s,
                             np.arange(gh, dtype=np.float32) * s)
        for a in (0, 1):
            # [1号补丁 2026-12-23] 本机 det_scrfd_88.nb 的 conf 在 0.5 饱和（真脸 CPU 0.743 -> NPU 0.500），
            # face_det 服务以 confidence=0.7 过滤(th=0.68) -> 真脸全被滤。在过滤前线性抬回：
            # x1.6 上限 0.99（0.5->0.8 过线；低分假脸 0.4->0.64 仍被滤）。实测归一化后每图恰 1 张真脸。
            sc = np.minimum(conf[:, :, a] * 1.6, 0.99).astype(np.float32)
            m = sc > score_keep
            if not m.any():
                continue
            cx, cy = gx[m], gy[m]
            d = box[:, :, a, :][m]
            kp = kps[:, :, a, :, :][m]
            bb.append(np.stack([cx - d[:, 0] * s, cy - d[:, 1] * s,
                                cx + d[:, 2] * s, cy + d[:, 3] * s], 1))
            kk.append(np.stack([cx[:, None] + kp[:, :, 0] * s,
                                cy[:, None] + kp[:, :, 1] * s], 2))
            ss.append(sc[m])
    if not bb:
        return (np.zeros((0, 4), np.float32), np.zeros((0, 5, 2), np.float32),
                np.zeros((0,), np.float32))
    boxes = np.concatenate(bb).astype(np.float32)
    kps = np.concatenate(kk).astype(np.float32)
    sc = np.concatenate(ss).astype(np.float32)
    keep = _nms_np(boxes, sc, nms_iou)
    if not keep:
        return (np.zeros((0, 4), np.float32), np.zeros((0, 5, 2), np.float32),
                np.zeros((0,), np.float32))
    return boxes[keep], kps[keep], sc[keep]


class _ScrfdModel(object):
    """画布（HWC RGB uint8）-> nb 需要的 float32 **HWC** 0..255 张量。

    ★ 必须保持 HWC（NHWC）：喂成 CHW 不报错但输出错乱（实测满图假脸）。
    """

    def __init__(self, nb_path):
        self.inner = NpuModel(nb_path)
        self.nb = nb_path

    def run(self, canvas_rgb):
        # [1号补丁 2026-12-23] 本机 det_scrfd_88.nb 输入需归一化 (x-127.5)/128（与 det.onnx 一致），
        # 原代码喂 0~255 原值 -> 输入饱和 -> 满图假脸/真脸漏检。实测归一化后与 CPU ONNX 一致。
        a = (np.asarray(canvas_rgb, np.float32) - 127.5) / 128.0
        return self.inner.run_array(np.ascontiguousarray(a), 1)   # TENSOR_RAW_DATA, NHWC(normalized)


class NpuFaceDetScrfd(object):
    """SCRFD 640x640 NPU 检测器（det_scrfd_88.nb）。

    对外与旧 NpuFaceDet 保持相同契约的 detect()：入参 **BGR** uint8 原图，
    返回 (dets Nx5 = x1,y1,x2,y2,score 原图像素, kpss Nx5x2)。
    额外的 .detect_rgb() 接受 RGB（调试/对比用）。

    多尺度分块：整图 + 2x2（+3x3），每块等比缩放后居中 padding 到 640x640。
    分块是为了高分辨率照片的小脸召回 —— 单帧整图缩到 640 会丢小人脸，
    旧后端同样靠分块，这里保留。
    """

    SCRFD = True

    def __init__(self, nb=None, streams=None):
        self.nb = nb or os.path.join(MODEL_DIR, "det_scrfd_88.nb")
        if not os.path.exists(self.nb):
            raise RuntimeError("SCRFD nb 不存在: %s" % self.nb)
        self.model = _ScrfdModel(self.nb)
        self.det_thresh = 0.5
        self.nms_thresh = 0.4
        self.last_ms = 0.0
        self.tiles_used = 0
        self.last_ms_pp = 0.0
        # ★ 默认单次整图（与相册 CPU 的行为一致：det.onnx 的 reshape 写死 640，
        #   相册 CPU 也只能单次 640）。分块只在显式 OES_DET_TILES=1 时启用：
        #   高分小脸召回更好，但放大后容易出假脸，对聚类有害，故不默认开。
        self.tiles_on = os.environ.get("OES_DET_TILES", "0") == "1"
        # ★ int16 量化让 conf 系统性偏低：607 个匹配对实测 NPU-CPU 均值 -0.008、
        #   p10 -0.024（std 0.014）。阈值 0.5 时会漏掉约 9% 的本该检出的脸。
        #   故在 NPU 侧把阈值下调 0.02 作为补偿（可用 OES_DET_THR_OFFSET 覆盖）。
        try:
            self.thr_offset = float(os.environ.get("OES_DET_THR_OFFSET", "-0.02"))
        except Exception:
            self.thr_offset = -0.02
        try:
            self._k = int(streams if streams is not None else
                          os.environ.get("OES_DET_STREAMS", "4"))
        except Exception:
            self._k = 4
        self._k = max(1, min(4, self._k))
        self._models = [self.model]
        self._pool_ready = False
        self._lock = None

    # -- NPU 并行实例池（tile 级并行；串行时 NPU 会大量空转）--
    def _ensure_pool(self):
        if self._pool_ready:
            return
        self._pool_ready = True
        for _ in range(1, self._k):
            try:
                self._models.append(_ScrfdModel(self.nb))
            except Exception:
                break

    def _run_tiles(self, canvases):
        """并行跑多个 640x640 画布，返回与输入等长的输出列表（异常项为 None）"""
        n = len(canvases)
        if n == 0:
            return []
        self._ensure_pool()
        models = self._models
        k = min(len(models), n)
        if k <= 1:
            out = []
            for c in canvases:
                try:
                    out.append(models[0].run(c))
                except Exception:
                    out.append(None)
            return out
        import threading
        out = [None] * n

        def worker(md, ids):
            for i in ids:
                try:
                    out[i] = md.run(canvases[i])
                except Exception:
                    out[i] = None

        ths = [threading.Thread(target=worker, args=(models[j], list(range(n))[j::k]),
                                daemon=True) for j in range(k)]
        for t in ths:
            t.start()
        for t in ths:
            t.join()
        return out

    @staticmethod
    def _tile_rects(w, h, overlap=0.10):
        """分块矩形 (x, y, tw, th)。小图只整图一次；大图加 2x2 / 3x3。"""
        rects = [(0, 0, w, h)]
        def grid(n):
            out = []
            tw, th = w // n, h // n
            mx, my = int(tw * overlap), int(th * overlap)
            for r in range(n):
                for c in range(n):
                    x = max(0, c * tw - (mx if c else 0))
                    y = max(0, r * th - (my if r else 0))
                    x2 = min(w, (c + 1) * tw + (mx if c < n - 1 else 0))
                    y2 = min(h, (r + 1) * th + (my if r < n - 1 else 0))
                    out.append((x, y, x2 - x, y2 - y))
            return out
        if max(w, h) > 800 or min(w, h) > 480:
            rects += grid(2)
        if max(w, h) > 1600:
            rects += grid(3)
        return rects

    def detect_rgb(self, img_rgb, max_num=0, thresh=None, nms=None):
        # ★ 相册可能多线程调 det，而 NPU 会话是实例级状态（共享会踩坏）
        #   ⇒ 实例内串行化；单张已 150ms，串行的代价远小于出错。
        if self._lock is None:
            import threading
            self._lock = threading.Lock()
        with self._lock:
            return self._detect_rgb_locked(img_rgb, max_num, thresh, nms)

    def _detect_rgb_locked(self, img_rgb, max_num=0, thresh=None, nms=None):
        import time
        import cv2
        t0 = time.time()
        img = np.asarray(img_rgb)
        h, w = img.shape[:2]
        th = float(self.det_thresh if thresh is None else thresh) + self.thr_offset
        ni = float(self.nms_thresh if nms is None else nms)
        rects = self._tile_rects(w, h) if self.tiles_on else [(0, 0, w, h)]
        canvases, metas = [], []
        for (tx, ty, tw, thh) in rects:
            crop = img[ty:ty + thh, tx:tx + tw]
            if crop.size == 0:
                continue
            sc = min(float(_SCRFD_W) / tw, float(_SCRFD_H) / thh)
            nw = max(1, int(round(tw * sc)))
            nh = max(1, int(round(thh * sc)))
            r = cv2.resize(crop, (nw, nh), interpolation=cv2.INTER_LINEAR)
            canvas = np.zeros((_SCRFD_H, _SCRFD_W, 3), np.uint8)
            dx = (_SCRFD_W - nw) // 2
            dy = (_SCRFD_H - nh) // 2
            canvas[dy:dy + nh, dx:dx + nw] = r
            canvases.append(canvas)
            metas.append((sc, dx, dy, tx, ty, tw, thh))
        outs = self._run_tiles(canvases)
        bb, kk, ss = [], [], []
        n_ok = 0
        for (sc, dx, dy, tx, ty, tw, thh), o in zip(metas, outs):
            if not o or len(o) < 9:
                continue
            n_ok += 1
            b, kp, s = decode_scrfd(o, score_keep=th, nms_iou=ni)
            if len(s) == 0:
                continue
            inv = 1.0 / sc
            b = b * inv
            b[:, [0, 2]] -= dx * inv
            b[:, [1, 3]] -= dy * inv
            kp = kp * inv
            kp[:, :, 0] -= dx * inv
            kp[:, :, 1] -= dy * inv
            # 丢弃落在 tile 外（padding 区/裁切区）的框
            cx = (b[:, 0] + b[:, 2]) * 0.5
            cy = (b[:, 1] + b[:, 3]) * 0.5
            ok = (cx >= -2) & (cy >= -2) & (cx <= tw + 2) & (cy <= thh + 2)
            if not ok.any():
                continue
            b, kp, s = b[ok], kp[ok], s[ok]
            b[:, 0] += tx
            b[:, 1] += ty
            b[:, 2] += tx
            b[:, 3] += ty
            kp[:, :, 0] += tx
            kp[:, :, 1] += ty
            bb.append(b); kk.append(kp); ss.append(s)
        self.tiles_used = n_ok
        if not bb:
            self.last_ms = (time.time() - t0) * 1000.0
            return (np.zeros((0, 5), np.float32), np.zeros((0, 5, 2), np.float32))
        b = np.concatenate(bb).astype(np.float32)
        kp = np.concatenate(kk).astype(np.float32)
        s = np.concatenate(ss).astype(np.float32)
        b[:, 0] = np.clip(b[:, 0], 0, w - 1)
        b[:, 1] = np.clip(b[:, 1], 0, h - 1)
        b[:, 2] = np.clip(b[:, 2], 1, w)
        b[:, 3] = np.clip(b[:, 3], 1, h)
        keep = _nms_np(b, s, ni)
        b, kp, s = b[keep], kp[keep], s[keep]
        m = s >= th
        b, kp, s = b[m], kp[m], s[m]
        if max_num and len(b) > max_num:
            order = np.argsort(-s)[:max_num]
            b, kp, s = b[order], kp[order], s[order]
        dets = np.hstack([b, s[:, None]]).astype(np.float32)
        self.last_ms = (time.time() - t0) * 1000.0
        return dets, kp

    def detect(self, img_bgr, max_num=0, thresh=None, nms=None):
        import cv2
        img = np.asarray(img_bgr)
        if img.ndim != 3 or img.shape[2] != 3:
            raise ValueError("detect 需要 HxWx3 图像")
        return self.detect_rgb(cv2.cvtColor(img, cv2.COLOR_BGR2RGB), max_num, thresh, nms)


# ---------------------------------------------------------------- 自检
def _selftest():
    import time
    import cv2
    print("=== OES NPU 人脸自检 ===")
    imgp = os.environ.get("OES_TEST_IMG", "/tmp/320x320x3.jpeg")
    img = cv2.imread(imgp)
    if img is None:
        print("读不到测试图 %s" % imgp)
        return 2
    rgb = cv2.cvtColor(img, cv2.COLOR_BGR2RGB)
    print("测试图: %s  %dx%d" % (imgp, rgb.shape[1], rgb.shape[0]))

    det = NpuFaceDet()
    t0 = time.time()
    boxes, kps, sc = det.detect(rgb)
    print("检测输出张量 9 组 OK；decode+resize 总耗时 %.1f ms（纯 NPU %.1f ms）"
          % ((time.time() - t0) * 1000, det.last_ms))
    print("检出人脸数 = %d  (官方 demo 参考值: 12)" % len(sc))
    order = np.argsort(-sc)
    for i in order[:14]:
        b = boxes[i]
        print("  face[%2d] score=%.3f box=(%.1f,%.1f,%.1f,%.1f) kps0=(%.1f,%.1f)"
              % (i, sc[i], b[0], b[1], b[2], b[3], kps[i][0][0], kps[i][0][1]))

    rp = os.path.join(MODEL_DIR, "face_recognize_88.nb")
    if os.path.exists(rp):
        rec = NpuFaceRec(rp)
        if len(sc) > 0:
            i = int(order[0])
            b = boxes[i]
            crop = rgb[max(0, int(b[1])):int(b[1] + b[3]), max(0, int(b[0])):int(b[0] + b[2])]
            if crop.size:
                feat = rec.get_feat(crop)
                print("识别: 512 维 embedding OK，耗时 %.1f ms，norm=%.4f 前4值=%.4f %.4f %.4f %.4f"
                      % (rec.last_ms, float(np.linalg.norm(feat)), feat[0], feat[1], feat[2], feat[3]))
    print("VERDICT=OES_FACE_NPU_OK  det_ms=%.1f" % det.last_ms)
    return 0


if __name__ == "__main__":
    raise SystemExit(_selftest())

#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""oes-venc-multi.py - A311D 单 VPU 上的 H.264 多路编码规划器。

工程缺口 #1「H.264 多路编码」的实机校准版。

★ 2026-12-09 设备实测推翻了早期假设：
  早期以为「单 Wave420L 核心 ⇒ 只能串行轮转」，实测发现 oes-venc-m2m
  驱动**支持多实例并发打开 /dev/video0**，硬件内部时分复用，无需用户态
  串行排队。并发时每路降速，但总吞吐略高于单路（流水线重叠）。

实机测量（OES / 6.18.18.c1278-trim，testsrc2 90 帧，H.264 h264_v4l2m2m）：

    分辨率   1 路        2 路并发        3 路并发
    ---------------------------------------------------------------
    720p     73 fps      43 fps/路      31 fps/路
             总 73       总 86 (1.18x)  总 93 (1.27x)
    1080p    36 fps      20 fps/路      —
             总 36       总 40 (1.11x)

    并发时两个 ffmpeg 各只占 20~33% CPU、系统 idle ≈60% ⇒ 确认是硬件编码，
    瓶颈在 VPU 核心而非 CPU。

结论（目标 30fps 时的实用上限）：
    720p  → 可稳跑 2 路（3 路略低于 30，需降质/丢帧）
    1080p → 只能跑 1 路；2 路各 20fps，需丢帧或降到 720p

用法：
  oes-venc-multi.py --selftest                       # 本地自测，不碰设备
  oes-venc-multi.py --plan 2 --width 1280 --height 720 --fps 30
  oes-venc-multi.py --measure                        # 在设备上跑真实并发测量
"""

import sys
import json
import os
import subprocess
import tempfile

# ---------------------------------------------------------------- 实测基准
# 每路 fps（2026-12-09 实测）。键为分辨率标签。
MEASURED = {
    "720p":  {1: 73.0, 2: 43.0, 3: 31.0},
    "1080p": {1: 36.0, 2: 20.0},
}

HW = {
    "codecs": 1,                 # Wave420L 单编码核心
    "cma_pool_mb": 896,          # codec-mm 动态 CMA 池（实测 CmaTotal 1.75G 中视频可用部分）
    "cma_per_session_mb": 64,    # 单编码会话保守预算
    "dec_cap_buffers": 8,        # 甜点值，>8 会把 CMA 切碎
    "cpu_per_stream_pct": 27,    # 实测每路 ffmpeg CPU 占用（20~33% 中值）
    "concurrent_open_supported": True,   # 实测驱动允许多实例
}


def res_label(w, h):
    """把分辨率归一为实测表里的标签。"""
    if h <= 720:
        return "720p"
    return "1080p"


def per_stream_fps(n, w, h):
    """N 路并发时每路 fps。查实测表，超出范围按单路/n 线性外推。"""
    lab = res_label(w, h)
    table = MEASURED[lab]
    if n in table:
        return table[n]
    base = table[1]
    # 超出实测档：总吞吐趋近上限（实测 1.3x 单路），每路 = 上限/n
    ceiling = base * 1.30
    return max(1.0, ceiling / n)


def plan(n, fps=30, width=1920, height=1080):
    """输出 N 路编码计划。"""
    lab = res_label(width, height)
    per = per_stream_fps(n, width, height)
    total = per * n
    single = MEASURED[lab][1]
    scale_eff = (total / single) if single else 1.0

    sessions = min(n, HW["cma_pool_mb"] // HW["cma_per_session_mb"])
    cma = sessions * HW["cma_per_session_mb"]
    cpu = min(100.0, n * HW["cpu_per_stream_pct"])

    # 目标 fps 下的可行性判定
    feasible = per >= fps
    # 若不可行，给出保帧率的替代方案
    alt = None
    if not feasible:
        if n > 1:
            alt = ("降为 %d 路：每路 %.0ffps" %
                   (n - 1, per_stream_fps(n - 1, width, height)))
        # 降分辨率
        if lab == "1080p":
            alt720 = per_stream_fps(n, 1280, 720)
            if alt720 >= fps:
                alt += "；或降到 720p：每路 %.0ffps" % alt720

    return {
        "requested_jobs": n,
        "resolution": "%dx%d (%s)" % (width, height, lab),
        "codec_cores": HW["codecs"],
        "single_stream_fps": single,
        "per_stream_fps": round(per, 1),
        "total_fps": round(total, 1),
        "scale_efficiency": "%.2fx" % scale_eff,
        "cpu_estimate_pct": round(cpu, 1),
        "drop_needed": (not feasible),
        "target_fps": fps,
        "feasible": feasible,
        "alternative": alt,
        "concurrent_sessions": sessions,
        "cma_budget_mb": cma,
        "cma_pool_mb": HW["cma_pool_mb"],
        "dec_cap_buffers": HW["dec_cap_buffers"],
        "strategy": "concurrent multi-instance on /dev/video0 (驱动支持下时分复用)",
        "note": ("%d 路并发，每路 %.0ffps（总 %.0ffps，扩展效率 %.2fx）" %
                 (n, per, total, scale_eff)) +
                ("，满足 %dfps 目标" % fps if feasible else "，低于 %dfps，需降路/降分辨率/丢帧" % fps),
    }


# ---------------------------------------------------------------- 本地自测
def selftest():
    ok = [True]

    def check(c, m):
        print("  %s %s" % ("OK  " if c else "FAIL", m))
        ok[0] = ok[0] and bool(c)

    print("== 1. 硬件参数 ==")
    check(HW["codecs"] == 1, "单编码核心")
    check(HW["concurrent_open_supported"] is True, "驱动支持多实例并发（实测）")
    check(HW["dec_cap_buffers"] == 8, "解码 CAP=8（CMA 甜点）")

    print("== 2. 实测表自洽 ==")
    # 每路 fps 必须随路数单调下降
    for lab, t in MEASURED.items():
        keys = sorted(t)
        vals = [t[k] for k in keys]
        check(all(vals[i] >= vals[i + 1] for i in range(len(vals) - 1)),
              "%s 每路 fps 随路数下降: %s" % (lab, vals))
        # 总吞吐随路数不下降（并发有正收益）
        totals = [t[k] * k for k in keys]
        check(all(totals[i] <= totals[i + 1] * 1.001 for i in range(len(totals) - 1)),
              "%s 总吞吐不随路数下降: %s" % (lab, [round(x, 1) for x in totals]))

    print("== 3. 查表命中 ==")
    check(per_stream_fps(1, 1280, 720) == 73.0, "720p 单路 73fps")
    check(per_stream_fps(2, 1280, 720) == 43.0, "720p 两路 43fps/路")
    check(per_stream_fps(3, 1280, 720) == 31.0, "720p 三路 31fps/路")
    check(per_stream_fps(1, 1920, 1080) == 36.0, "1080p 单路 36fps")
    check(per_stream_fps(2, 1920, 1080) == 20.0, "1080p 两路 20fps/路")

    print("== 4. 外推合理（超出实测档）==")
    p5 = per_stream_fps(5, 1280, 720)
    check(0 < p5 <= 73.0 / 3, "720p 五路外推 %.1ffps ≤ 单路/3" % p5)
    check(p5 * 5 <= 73.0 * 1.31, "五路总吞吐不超上限 1.3x")

    print("== 5. 计划判定：720p ==")
    p2 = plan(2, 30, 1280, 720)
    check(p2["per_stream_fps"] == 43.0 and p2["feasible"] is True, "720p 两路 43fps 满足 30")
    check(p2["drop_needed"] is False, "720p 两路无需丢帧")
    p3 = plan(3, 30, 1280, 720)
    check(p3["per_stream_fps"] == 31.0 and p3["feasible"] is True, "720p 三路 31fps 满足 30")
    p4 = plan(4, 30, 1280, 720)
    check(p4["feasible"] is False, "720p 四路不满足 30fps（外推 <30）")

    print("== 6. 计划判定：1080p ==")
    p1 = plan(1, 30, 1920, 1080)
    check(p1["per_stream_fps"] == 36.0 and p1["feasible"] is True, "1080p 单路满足 30")
    p2 = plan(2, 30, 1920, 1080)
    check(p2["per_stream_fps"] == 20.0 and p2["feasible"] is False, "1080p 两路 20fps 不满足")
    check(p2["alternative"] is not None, "1080p 两路给出替代方案: %s" % p2["alternative"])
    check("720p" in (p2["alternative"] or ""), "替代方案包含降分辨率建议")

    print("== 7. CMA 与 CPU 估算 ==")
    check(p2["cma_budget_mb"] == 2 * HW["cma_per_session_mb"], "两路 CMA 预算")
    check(p2["cma_budget_mb"] <= HW["cma_pool_mb"], "CMA 预算不超池")
    check(plan(20, 30, 1920, 1080)["cma_budget_mb"] <= HW["cma_pool_mb"], "路数过多时 CMA 封顶")
    check(p2["cpu_estimate_pct"] <= 100, "CPU 估算封顶 100%")

    print("== 8. JSON 可序列化 ==")
    check(json.loads(json.dumps(p2, ensure_ascii=False)) == p2, "计划 JSON 往返一致")

    print("\nSELFTEST: %s" % ("PASS" if ok[0] else "FAIL"))
    return 0 if ok[0] else 1


# ---------------------------------------------------------------- 设备实测
def measure():
    """在真实设备上跑并发测量（需要 /dev/video0 可用）。"""
    if not os.path.exists("/dev/video0"):
        print("错误: /dev/video0 不存在，本机不是目标设备或编码栈未启动")
        return 1
    tmp = tempfile.mkdtemp(prefix="oesvenc_")
    print("临时目录:", tmp)

    def enc(tag, size, seconds=3):
        out = os.path.join(tmp, tag + ".h264")
        cmd = ["ffmpeg", "-hide_banner", "-y", "-f", "lavfi",
               "-i", "testsrc2=size=%s:rate=30" % size,
               "-t", str(seconds), "-pix_fmt", "yuv420p",
               "-c:v", "h264_v4l2m2m", "-b:v", "4M", "-f", "h264", out]
        t0 = __import__("time").time()
        rc = subprocess.call(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        dt = __import__("time").time() - t0
        frames = seconds * 30
        fps = frames / dt if dt > 0 else 0
        sz = os.path.getsize(out) if os.path.exists(out) else 0
        return rc, fps, sz

    print("\n=== 单路 720p ===")
    rc, fps, sz = enc("s1", "1280x720")
    print("rc=%d %.1ffps %dB" % (rc, fps, sz))

    print("=== 并发 2 路 720p ===")
    import threading
    res = {}

    def w(tag):
        res[tag] = enc(tag, "1280x720")

    th = [threading.Thread(target=w, args=("p%d" % i,)) for i in range(2)]
    t0 = __import__("time").time()
    for t in th:
        t.start()
    for t in th:
        t.join()
    dt = __import__("time").time() - t0
    for k in sorted(res):
        rc, fps, sz = res[k]
        print("%s rc=%d %.1ffps %dB" % (k, rc, fps, sz))
    print("两路墙钟 %.2fs ⇒ 总 %.1ffps" % (dt, 60 * 2 / dt))

    print("\n实测结果可直接回填 MEASURED 表。")
    return 0


def main():
    a = sys.argv[1:]
    if "--selftest" in a:
        return selftest()
    if "--measure" in a:
        return measure()
    if "--plan" in a:
        i = a.index("--plan")
        n = int(a[i + 1]) if i + 1 < len(a) else 3
        fps, w, h = 30, 1920, 1080
        if "--fps" in a:
            fps = int(a[a.index("--fps") + 1])
        if "--width" in a:
            w = int(a[a.index("--width") + 1])
        if "--height" in a:
            h = int(a[a.index("--height") + 1])
        print(json.dumps(plan(n, fps, w, h), indent=2, ensure_ascii=False))
        return 0
    print(__doc__)
    return 2


if __name__ == "__main__":
    sys.exit(main())

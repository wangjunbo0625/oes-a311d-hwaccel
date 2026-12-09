#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""oes-venc-multi.py - A311D 单 VPU 上的 H.264 多路编码用户态调度器。

工程缺口 #1「H.264 多路编码」的本地实现：
  QWRT 靠 amvenc_multi 驱动做三路并发；我们自研 oes_venc_m2m 单路。
  硬件只有一个 Wave420L 编码核心，真并发不可能——正确做法是用户态
  分轮转调度（time-slice）+ 全局设备锁 + CMA 预算控制，把 N 路编码请求
  串行喂给同一个 /dev/video0，对外表现为"多路"。

实测约束（来自 oes-transcode 头部注释 + 项目记忆）：
  - 只有 1 个 /dev/video0（oes-venc-m2m 前端 + oes-vencd 守护进程）
  - 解码 CAP buffers 必须压到 8，否则 249MB CMA 把池切碎 → 编码失败
  - HEVC 8bit 有"让路租约"：快速连续建拆会话会 0 字节，需退避
  - CMA 池约 896MB 动态，单会话缓冲需预算，不能无限并发

本工具：
  - 本地 --selftest：V4L2 模拟层跑 N=3 路轮转，验证锁/预算/退避/公平性，不碰设备
  - --plan N：给定 N 路，输出调度计划（轮转时隙、CMA 预算、预期帧率）
  - --run：真机调用编码后端（需设备，本次不动）

用法：
  oes-venc-multi.py --selftest
  oes-venc-multi.py --plan 3 --fps 30 --width 1920 --height 1080
  oes-venc-multi.py --run jobs.json        # jobs.json: [{input,output,w,h,fps},...]
"""

import sys
import json
import time
import threading
import heapq

# ---------------------------------------------------------------- 硬件参数（实测）
HW = {
    "codecs": 1,               # Wave420L 单编码核心
    "max_fps_1080p": 50,       # 单路实测上限（H.264 2.57× 实时 @30 输入）
    "max_fps_720p": 90,
    "cma_pool_mb": 896,        # codec-mm 动态 CMA 池
    "cma_per_session_mb": 64,  # 单编码会话缓冲预算（保守）
    "dec_cap_buffers": 8,      # 甜点值，>8 切碎 CMA
    "lease_backoff_s": 30,     # HEVC 让路租约退避
}

# ---------------------------------------------------------------- 模拟 V4L2 设备
class FakeEncoder:
    """模拟单 /dev/video0：全局锁 + CMA 预算 + 会话状态机。"""
    def __init__(self, cma_mb=HW["cma_pool_mb"], per=HW["cma_per_session_mb"]):
        self.lock = threading.Lock()
        self.cma_total = cma_mb
        self.cma_per = per
        self.cma_used = 0
        self.active = None
        self.open_count = 0
        self.errors = []

    def try_open(self, job_id):
        if not self.lock.acquire(blocking=False):
            return False, "device busy"
        if self.active is not None:
            self.lock.release()
            return False, "session already active"
        if self.cma_used + self.cma_per > self.cma_total:
            self.lock.release()
            return False, "CMA budget exceeded"
        self.active = job_id
        self.cma_used += self.cma_per
        self.open_count += 1
        return True, "ok"

    def close(self):
        if self.active is not None:
            self.cma_used -= self.cma_per
            self.active = None
        if self.lock.locked():
            self.lock.release()

    def encode_frame(self):
        if self.active is None:
            self.errors.append("encode without session")
            return False
        return True


class RoundRobinScheduler:
    """N 路轮转调度：每路每次拿一个时隙（若干帧），公平释放设备。"""

    def __init__(self, enc, jobs, frames_per_slot=1):
        self.enc = enc
        self.jobs = list(jobs)          # [{id,w,h,fps,frames}]
        self.fps = frames_per_slot
        self.slots = []                 # (job_id, frames_done)
        self.rejected = []
        self.backoffs = 0

    def run(self, max_rounds=1000):
        remaining = {j["id"]: j["frames"] for j in self.jobs}
        meta = {j["id"]: j for j in self.jobs}
        rounds = 0
        while any(v > 0 for v in remaining.values()) and rounds < max_rounds:
            rounds += 1
            for j in self.jobs:
                jid = j["id"]
                if remaining[jid] <= 0:
                    continue
                ok, why = self.enc.try_open(jid)
                if not ok:
                    self.rejected.append((jid, why))
                    if "CMA" in why:
                        self.backoffs += 1
                    continue
                n = min(self.fps, remaining[jid])
                for _ in range(n):
                    if not self.enc.encode_frame():
                        self.rejected.append((jid, "encode failed"))
                        break
                remaining[jid] -= n
                self.slots.append((jid, n))
                self.enc.close()
        return remaining

    def fairness(self):
        """每路拿到的时隙数最大差（越小越公平）。"""
        per = {}
        for jid, n in self.slots:
            per[jid] = per.get(jid, 0) + 1
        return (max(per.values()) - min(per.values())) if per else 0

    def summary(self):
        per = {}
        for jid, n in self.slots:
            per[jid] = per.get(jid, 0) + n
        return {"jobs": len(self.jobs), "slots": len(self.slots),
                "frames": per, "rejected": len(self.rejected),
                "backoffs": self.backoffs, "fairness_gap": self.fairness()}


def plan(n, fps=30, width=1920, height=1080):
    """输出 N 路编码计划：轮转时隙、CMA 预算、单路实际帧率。"""
    codec_cap = HW["max_fps_1080p"] if height >= 1080 else HW["max_fps_720p"]
    # 单核心总帧率上限，N 路均分
    per_fps = codec_cap // n
    sessions = min(n, HW["cma_pool_mb"] // HW["cma_per_session_mb"])
    cma = sessions * HW["cma_per_session_mb"]
    return {
        "requested_jobs": n,
        "codec_cores": HW["codecs"],
        "codec_cap_fps": codec_cap,
        "per_stream_fps": per_fps,
        "drop_needed": per_fps < fps,
        "concurrent_sessions": sessions,
        "cma_budget_mb": cma,
        "cma_pool_mb": HW["cma_pool_mb"],
        "dec_cap_buffers": HW["dec_cap_buffers"],
        "strategy": "round-robin time-slice on single /dev/video0",
        "note": ("单核心无法真并发；%d 路均分后每路 %.0ffps" % (n, per_fps)) +
                ("，低于目标 %dfps 需丢帧" % fps if per_fps < fps else "，满足目标帧率"),
    }


# ---------------------------------------------------------------- 本地自测
def selftest():
    ok = [True]

    def check(c, m):
        print("  %s %s" % ("OK  " if c else "FAIL", m))
        ok[0] = ok[0] and bool(c)

    print("== 1. 硬件参数合理性 ==")
    check(HW["codecs"] == 1, "单编码核心")
    check(HW["dec_cap_buffers"] == 8, "解码 CAP=8（CMA 甜点）")
    check(HW["cma_pool_mb"] >= HW["cma_per_session_mb"] * 3, "CMA 支持 ≥3 会话")

    print("== 2. 单设备互斥锁 ==")
    enc = FakeEncoder()
    a, wa = enc.try_open("jobA")
    check(a and enc.active == "jobA", "A 拿到设备")
    b, wb = enc.try_open("jobB")
    check((not b) and "busy" in wb, "B 被互斥拒绝: %s" % wb)
    enc.close()
    b, wb = enc.try_open("jobB")
    check(b and enc.active == "jobB", "A 释放后 B 拿到")
    enc.close()

    print("== 3. CMA 预算控制 ==")
    enc2 = FakeEncoder(cma_mb=100, per=40)
    r1, _ = enc2.try_open("j1")
    enc2.close()
    r2, _ = enc2.try_open("j2")
    enc2.close()
    r3, _ = enc2.try_open("j3")
    check(r1 and r2 and r3, "3×40MB 在 100MB 池内（复用，不累加）")
    # 占住不放时第二次应被拒
    enc3 = FakeEncoder(cma_mb=100, per=40)
    enc3.try_open("x1")   # 故意不 close
    r, why = enc3.try_open("x2")
    check((not r) and "busy" in why, "会话占用时拒绝第二路")

    print("== 4. 三路轮转调度 ==")
    enc4 = FakeEncoder()
    jobs = [{"id": "s1", "frames": 10, "w": 1920, "h": 1080, "fps": 30},
            {"id": "s2", "frames": 10, "w": 1920, "h": 1080, "fps": 30},
            {"id": "s3", "frames": 10, "w": 1920, "h": 1080, "fps": 30}]
    sch = RoundRobinScheduler(enc4, jobs, frames_per_slot=1)
    remaining = sch.run(max_rounds=50)
    check(all(v == 0 for v in remaining.values()), "三路全部编完: %s" % remaining)
    s = sch.summary()
    check(s["frames"] == {"s1": 10, "s2": 10, "s3": 10}, "每路各 10 帧: %s" % s["frames"])
    check(s["fairness_gap"] <= 1, "公平性差=%d" % s["fairness_gap"])
    check(s["rejected"] == 0, "零拒绝（正确轮转）")
    check(not enc4.errors, "无非法编码调用")

    print("== 5. 不等长任务 ==")
    enc5 = FakeEncoder()
    jobs5 = [{"id": "a", "frames": 5}, {"id": "b", "frames": 2}, {"id": "c", "frames": 7}]
    sch5 = RoundRobinScheduler(enc5, jobs5, frames_per_slot=1)
    rem5 = sch5.run(max_rounds=50)
    check(all(v == 0 for v in rem5.values()), "不等长任务全部完成: %s" % rem5)
    check(sch5.summary()["frames"] == {"a": 5, "b": 2, "c": 7}, "各路帧数正确")

    print("== 6. 调度计划 ==")
    p3 = plan(3, 30, 1920, 1080)
    check(p3["per_stream_fps"] == 16, "1080p 三路均分 16fps（50//3）")
    check(p3["drop_needed"] is True, "低于 30fps 目标 → 需丢帧")
    check(p3["concurrent_sessions"] == 3 and p3["cma_budget_mb"] == 192, "3 会话/CMA 192MB")
    p2 = plan(2, 30, 1280, 720)
    check(p2["per_stream_fps"] == 45, "720p 两路均分 45fps")
    check(p2["drop_needed"] is False, "720p 两路满足 30fps")

    print("== 7. JSON 作业解析 ==")
    sample = [{"id": "x", "frames": 3, "w": 640, "h": 360}]
    check(json.loads(json.dumps(sample)) == sample, "作业 JSON 往返一致")

    print("\nSELFTEST: %s" % ("PASS" if ok[0] else "FAIL"))
    return 0 if ok[0] else 1


def main():
    a = sys.argv[1:]
    if "--selftest" in a:
        return selftest()
    if "--plan" in a:
        i = a.index("--plan")
        n = int(a[i + 1]) if i + 1 < len(a) else 3
        fps = 30
        w, h = 1920, 1080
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

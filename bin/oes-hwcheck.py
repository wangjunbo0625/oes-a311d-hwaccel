#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""OES/P 全硬件加速包 —— 硬件全通体检。

由飞牛桌面「OES/P 全硬件加速」面板的「硬件全通检测」按钮触发，
综合调用已安装的官方探针，对照包内能力声明逐项判定，
生成纯文本报告写入 NAS 共享目录（可直接在飞牛文件管理里下载）。

用法：
  oes-hwcheck.py                 # 生成报告到默认目录，stdout 打印报告路径
  oes-hwcheck.py --json          # 打印 JSON 结果（给面板用）
"""
import os
import sys
import json
import time
import subprocess
import datetime

REPORT_DIRS = [
    "/vol1/1000/Download",
    "/vol1/1000/下载",
    "/vol1/1000",
    "/tmp",
]
PKG = "/usr/local/oes-hwaccel"
BIN = "/usr/local/bin"
VER_FILE = PKG + "/doc/VERSION"

ENV = dict(os.environ)
ENV["PATH"] = "/usr/local/bin:/usr/bin:/bin:" + ENV.get("PATH", "")


def run(cmd, timeout=90):
    """执行命令，返回 (rc, 合并输出)。"""
    try:
        p = subprocess.run(cmd, shell=True, stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, timeout=timeout,
                           env=ENV)
        out = p.stdout.decode("utf-8", "replace")
        return p.returncode, out
    except subprocess.TimeoutExpired as e:
        out = (e.stdout or b"").decode("utf-8", "replace")
        return 124, out + "\n[超时 %ss]" % timeout
    except Exception as e:
        return 125, "[执行失败] %s" % e


def ver():
    v = ""
    for f in ("/usr/local/oes-hwaccel/VERSION",
              "/vol1/@appcenter/trim.hwaccel-a311d/VERSION",
              VER_FILE, PKG + "/VERSION"):
        if os.path.exists(f):
            try:
                v = open(f, encoding="utf-8", errors="replace").read().strip()
                if v:
                    break
            except Exception:
                pass
    return v or "未知"


def kernel():
    rc, out = run("uname -r", 10)
    return out.strip() or "未知"


def collect():
    """返回 {组名: [(项目, 状态, 说明), ...]} 与总体信息。"""
    groups = {}
    raw = {}

    # ---------- 1. 三单元就绪（包自带 status） ----------
    rc, out = run("timeout 30 oes-hwaccel status", 40)
    raw["status"] = out
    g = []
    for label, key in (("GPU(界面显示)", "GPU"), ("NPU(应用层)", "NPU"),
                       ("VPU(视频硬解)", "VPU")):
        line = next((l for l in out.splitlines() if l.startswith(label)), "")
        ok = "就绪" in line
        detail = line.split(":", 1)[-1].strip() if ":" in line else line
        g.append((key, "PASS" if ok else "FAIL", detail or "无输出"))
    groups["一、三单元就绪状态"] = g

    # ---------- 2. 内核模块 / 设备节点 ----------
    rc, mods = run("lsmod | grep -iE 'amvdec|venc|codec_io|vdec_bridge|galcore|mpgpu|oes_'", 20)
    rc, devs = run("ls /dev/video* /dev/HevcEnc /dev/galcore 2>/dev/null", 20)
    raw["modules"] = mods
    raw["devices"] = devs
    g = []
    need_mods = {
        "VPU 解码": ["amvdec_mh264_v4l", "amvdec_h265_v4l", "amvdec_vp9_v4l"],
        "VPU 编码": ["oes_venc_m2m"],
        "VPU 桥梁": ["oes_vdec_bridge3"],
        "NPU": ["galcore"],
        "GPU": ["mali_kbase"],
    }
    # GPU 用 oesgpu 实测为准（mali_kbase 可能被 lsmod 截断）
    rc_gpu, gpu_out = run("timeout 20 oesgpu", 30)
    for label, mods_need in need_mods.items():
        if label == "GPU":
            ok = "mali_kbase" in gpu_out or "mali_kbase" in mods
            detail = "mali_kbase 已加载（oesgpu 实测）" if ok else "mali_kbase 未检出"
        else:
            missing = [m for m in mods_need if m not in mods]
            ok = not missing
            detail = "全部在列" if ok else "缺失: " + ", ".join(missing)
        g.append((label + "模块", "PASS" if ok else "FAIL", detail))
    nodes = devs.split()
    for label, node in (("解码节点", "/dev/video26"), ("编码节点", "/dev/video0"),
                        ("NPU 节点", "/dev/galcore"), ("HEVC 编码节点", "/dev/HevcEnc")):
        g.append((label, "PASS" if node in nodes else "FAIL",
                  "存在" if node in nodes else "缺失 " + node))
    groups["二、内核模块与设备节点"] = g

    # ---------- 3. VPU 解码端到端 ----------
    rc, out = run("timeout 75 /usr/local/bin/oes-vpu-verify", 90)
    raw["vpu_verify"] = out
    verdict = "VPU_READY" in out
    g = []
    g.append(("VPU 端到端硬解", "PASS" if verdict else "FAIL",
              "VERDICT=VPU_READY" if verdict else "未拿到 VPU_READY（rc=%s）" % rc))
    fmt = next((l.strip() for l in out.splitlines() if "解码格式模块" in l), "")
    g.append(("解码格式 7/7", "PASS" if "7/7" in fmt else "WARN", fmt or "未检出格式清单"))
    bridge = next((l.strip() for l in out.splitlines() if "vdec_bridge3" in l), "")
    g.append(("全格式名字桥接", "PASS" if "OK" in bridge else "WARN", bridge or "未检出"))
    g.append(("解码 hang", "PASS" if "vdec 报错/hang 次数: 0" in out else "WARN",
              "0 次" if "hang 次数: 0" in out else "存在报错，见原始输出"))
    groups["三、VPU 解码全通"] = g

    # ---------- 4. NPU 端到端 ----------
    rc, out = run("timeout 75 oes-npu-verify", 90)
    raw["npu_verify"] = out
    verdict = "VERDICT=NPU_READY" in out
    g = []
    g.append(("NPU 端到端推理", "PASS" if verdict else "FAIL",
              "VERDICT=NPU_READY" if verdict else "未拿到 NPU_READY（rc=%s）" % rc))
    ms = [l.strip() for l in out.splitlines() if "推理耗时" in l]
    g.append(("推理耗时", "PASS" if ms else "WARN",
              ("; ".join(ms[:3]) if ms else "未检出")))
    g.append(("galcore hang", "PASS" if "hang 次数 : 0" in out else "WARN",
              "0 次" if "hang 次数 : 0" in out else "存在 hang"))
    groups["四、NPU 全通"] = g

    # ---------- 5. 编码能力矩阵 ----------
    rc, out = run("timeout 200 oes-enc-probe", 220)
    raw["enc_probe"] = out
    g = []
    rows = {}
    for l in out.splitlines():
        ls = l.strip()
        for k in ("h264_8bit", "h264_10bit", "hevc_8bit", "hevc_10bit"):
            if ls.startswith(k):
                rows[k] = ls
    expect = {
        "h264_8bit": ("PASS", "H.264 8bit 是生产转码主路径，必须可用"),
        "hevc_8bit": ("PASS", "HEVC 8bit 冷态可用（不承诺持续会话）"),
        "h264_10bit": ("FAIL", "10bit 编码无微码，FAIL 属能力边界、非故障"),
        "hevc_10bit": ("FAIL", "10bit 编码无微码，FAIL 属能力边界、非故障"),
    }
    for k, (want, note) in expect.items():
        s = rows.get(k, "")
        got = "PASS" if "PASS" in s else "FAIL" if "FAIL" in s else "WARN"
        # 对 10bit：FAIL 是预期；PASS 反而是意外
        ok = (got == want) if k.endswith("10bit") else (got == "PASS")
        g.append((k, "PASS" if ok else "WARN", (s or "未检出") + " | " + note))
    groups["五、编码能力（与能力声明对照）"] = g

    # ---------- 6. GPU ----------
    rc, out = run("timeout 20 oesgpu", 30)
    raw["gpu"] = out
    g = []
    g.append(("Mali GPU 节点", "PASS" if "/dev/mali0" in out and "存在" in out else "WARN",
              "mpgpu 口径（厂商不导出 DRM）"))
    g.append(("应用层 GL", "INFO", "llvmpipe 软渲染，非故障；界面/面板走 mpgpu"))
    groups["六、GPU 状态"] = g

    # ---------- 7. 桌面面板 / 前端注入 ----------
    rc, svc = run("systemctl is-active oes-panel.service", 15)
    # ★ v6.3.8：前端注入是改 chunk 文件名（-oesNN 后缀），不是改目录名。
    #   旧判据找 www*-oes* 目录，永远是空的 ⇒ 误报「未检出注入目录」。
    #   改看 assets 里的 *-oesNN.js 数量 + oes-www-patch.log 的实际结论。
    rc2, www = run("ls /usr/trim/www/assets/*-oes*.js 2>/dev/null | head -3", 15)
    rc3, wwwlog = run("tail -1 /var/log/oes-www-patch.log 2>/dev/null", 15)
    g = []
    g.append(("面板服务", "PASS" if svc.strip() == "active" else "WARN",
              "oes-panel.service = " + (svc.strip() or "未知")))
    www_ok = bool(www.strip())
    g.append(("前端注入", "PASS" if www_ok else "WARN",
              ("已注入 %s …（chunk -oesNN）" % www.strip().splitlines()[0].split("/")[-1]) if www_ok
              else "未检出 -oesNN chunk（fnOS 升级后可能需重注）"))
    if wwwlog.strip():
        g.append(("前端注入日志", "PASS" if ("注入态" in wwwlog and "符号齐全" in wwwlog) else "INFO",
                  wwwlog.strip()[-100:]))
    groups["七、面板与前端注入"] = g

    # ---------- 8. 飞牛应用适配：影视 / 相册 ----------
    # 硬件"探针全通"不等于"飞牛应用在用"。影视走 mediasrv 的 GPU 加速链路
    # （mediasrv.conf 的 gpu.enable 开关 + 启动日志的 gpu enable 判定 + 进程内
    # 的 LD_PRELOAD 注入链），相册走 NPU（人脸/属性）+ 硬解缩略图。这里补上
    # 应用级的判据：mediasrv 一旦把 gpu.enable 回写成 false，硬件检测全绿
    # 但影视转码仍然走软编。
    g = []
    rc, msvc = run("systemctl is-active mediasrv", 15)
    g.append(("mediasrv 服务", "PASS" if msvc.strip() == "active" else "FAIL",
              "mediasrv.service = " + (msvc.strip() or "未知")))
    rc, mconf = run("cat /usr/trim/etc/mediasrv.conf 2>/dev/null", 10)
    gen = None
    try:
        gen = json.loads(mconf).get("gpu", {}).get("enable")
    except Exception:
        pass
    # ★ v6.3.8：gpu.enable 不再无条件 true，按 /dev/dri 能力决定。
    #   无 /dev/dri（厂商 mali_kbase 栈）时须为 false，影视走软解+硬编，
    #   否则 4K H.265 会走原生 G12B 链（DRM PRIME + Vulkan）报 errno -22。
    has_dri = os.path.exists("/dev/dri/renderD128")
    expect_gpu = has_dri
    want = "true" if expect_gpu else "false"
    gpu_ok = (gen is expect_gpu)
    g.append(("影视 GPU 加速开关", "PASS" if gpu_ok else "FAIL",
              "mediasrv.conf gpu.enable=%s（%s ⇒ 应为 %s，%s）" % (
                  gen,
                  "有 /dev/dri，走原生 G12B 硬链" if expect_gpu else "无 /dev/dri，影视走软解+硬编",
                  want,
                  "符合能力" if gpu_ok else "与能力不匹配")))
    rc, gelog = run("grep -E 'gpu enable:' /usr/trim/logs/mediasrv.log 2>/dev/null | tail -1", 10)
    expect_log = "gpu enable: true" if expect_gpu else "gpu enable: false"
    g.append(("mediasrv 识别硬件加速", "PASS" if expect_log in gelog else "FAIL",
              (gelog.strip()[-160:] if gelog.strip() else "未检出 gpu enable 日志")))
    rc, sock = run("ls /run/mediasrv.socket /var/run/mediasrv.socket 2>/dev/null | head -1", 10)
    g.append(("mediasrv 转码 socket", "PASS" if sock.strip() else "FAIL",
              sock.strip() or "缺失（影视通过 /run/mediasrv.socket 调转码）"))
    rc, psout = run("ps -eo args 2>/dev/null | grep -E 'trim-media|trim-photos' | grep -v grep", 15)
    for label, pat in (("飞牛影视进程", "trim-media"), ("飞牛相册进程", "trim-photos")):
        ok = pat in psout
        g.append((label, "PASS" if ok else "WARN",
                  "运行中" if ok else "未发现 %s 进程" % pat))
    # 影视硬解/硬编注入链：mediasrv 进程的 LD_PRELOAD 是否真的挂上
    # ★ v6.3.8：进程名不是 mediasrv —— mediasrv 由 oes-mediasrv-run 包着跑
    #   （真实命令行是 ld-linux... /usr/trim/bin/mediasrv），pidof mediasrv 取不到 PID，
    #   导致这里曾误报「影视走软解」。改用 systemd 的 MainPID；并以 /proc/<pid>/maps
    #   为准（maps 证明 .so 真的被映射进进程，比 environ 里的 LD_PRELOAD 更权威）。
    rc, mpid = run("systemctl show -p MainPID --value mediasrv", 10)
    mpid = mpid.strip()
    if not mpid or not mpid.isdigit() or mpid == "0":
        rc, mpid = run("pgrep -f '/usr/trim/bin/mediasrv' | head -1", 10)
        mpid = mpid.strip()
    chain = ""
    maps = ""
    if mpid.isdigit():
        rc, chain = run("tr '\\0' '\\n' < /proc/%s/environ 2>/dev/null | strings | grep '^LD_PRELOAD='" % mpid, 10)
        rc, maps = run("grep -oE '/usr/local/oes-hwaccel/lib/oes_[a-z_]*\\.so' /proc/%s/maps 2>/dev/null | sort -u" % mpid, 10)
    has_dec = "oes_hwdec_inject" in chain or "oes_hwdec_inject" in maps
    has_enc = "oes_hwenc_redirect" in chain or "oes_hwenc_redirect" in maps
    g.append(("影视硬解注入链", "PASS" if has_dec else "WARN",
              ("已挂 oes_hwdec_inject（进程 %s，maps 实测）" % mpid) if has_dec
              else "mediasrv 未挂 oes_hwdec_inject（影视走软解）"))
    g.append(("影视硬编重定向", "PASS" if has_enc else "WARN",
              ("已挂 oes_hwenc_redirect（进程 %s，maps 实测）" % mpid) if has_enc
              else "mediasrv 未挂 oes_hwenc_redirect（影视软编）"))
    npu_ok = "VERDICT=NPU_READY" in raw.get("npu_verify", "")
    g.append(("相册 AI 加速（NPU）", "PASS" if npu_ok else "WARN",
              "NPU_READY（相册人脸/属性识别走 NPU）" if npu_ok else "NPU 未就绪，相册 AI 回退 CPU"))
    groups["八、飞牛应用适配（影视 / 相册）"] = g

    return groups, raw


def summarize(groups):
    n_pass = n_warn = n_fail = 0
    for items in groups.values():
        for _, st, _ in items:
            if st == "PASS":
                n_pass += 1
            elif st == "WARN":
                n_warn += 1
            elif st == "FAIL":
                n_fail += 1
    if n_fail == 0 and n_warn <= 2:
        verdict = "全通（可正常使用）"
    elif n_fail == 0:
        verdict = "基本正常（有提示项）"
    elif n_fail <= 2:
        verdict = "部分异常（需排查 FAIL 项）"
    else:
        verdict = "异常较多（建议按报告逐项修复）"
    return verdict, n_pass, n_warn, n_fail


def report_text(groups, raw, verdict, counts, version, kern):
    n_pass, n_warn, n_fail = counts
    now = datetime.datetime.now().strftime("%Y-%m-%d %H:%M:%S")
    L = []
    L.append("=" * 66)
    L.append("          OES/P 全硬件加速包 · 硬件全通检测报告")
    L.append("=" * 66)
    L.append("生成时间  : " + now)
    L.append("包版本    : " + version)
    L.append("内核      : " + kern)
    L.append("总体结论  : " + verdict)
    L.append("统计      : 通过 %d / 提示 %d / 异常 %d" % (n_pass, n_warn, n_fail))
    L.append("")
    L.append("判定说明：")
    L.append("  PASS = 正常；WARN = 提示/非故障边界；FAIL = 异常需排查")
    L.append("  10bit 编码的 FAIL 属芯片能力边界（无微码），不是故障。")
    L.append("  「能硬解」≠「能实时转码」：4K Main10 可硬解但端到端约 11fps。")
    L.append("")
    for gname, items in groups.items():
        L.append("-" * 66)
        L.append(gname)
        L.append("-" * 66)
        for name, st, detail in items:
            L.append("  [%-4s] %-18s %s" % (st, name, detail))
        L.append("")
    L.append("-" * 66)
    L.append("与 README 能力声明的对照结论")
    L.append("-" * 66)
    L.append("  声明：VPU 解码 H.264/HEVC/VP9 4K 直解（7/7 格式自检）")
    L.append("  声明：VPU 编码 H.264 1080p≈48fps；HEVC 8bit 冷态可用")
    L.append("  声明：NPU 推理 5.7~5.9ms；GPU 走 mpgpu 口径")
    L.append("  声明：10bit 编码 / 4K 编码 / AV1 硬解不支持（芯片硬上限）")
    L.append("   Above 各项若与实测 PASS/FAIL 不一致，以本报告实测为准，")
    L.append("   并据此更新 README 的「已知限制」与第九节实测清单。")
    L.append("")
    L.append("=" * 66)
    L.append("原始探针输出（供深入排查）")
    L.append("=" * 66)
    for k, label in (("status", "oes-hwaccel status"), ("vpu_verify", "oes-vpu-verify"),
                     ("npu_verify", "oes-npu-verify"), ("enc_probe", "oes-enc-probe"),
                     ("gpu", "oesgpu"), ("modules", "lsmod"), ("devices", "设备节点")):
        L.append("")
        L.append(">>> " + label)
        L.append(raw.get(k, "").rstrip() or "(无输出)")
    L.append("")
    L.append("=" * 66)
    L.append("报告结束 · 可直接在飞牛文件管理中下载此 txt 发回排查")
    return "\n".join(L)


def main():
    as_json = "--json" in sys.argv
    groups, raw = collect()
    verdict, n_pass, n_warn, n_fail = summarize(groups)
    version, kern = ver(), kernel()
    text = report_text(groups, raw, verdict, (n_pass, n_warn, n_fail), version, kern)

    # v6.3.1：--json 模式此前不落盘 ⇒ 面板「下载报告 txt」永远拿到历史旧文件。
    # 现在无论哪种模式，都先把最新报告写到可下载目录。
    try:
        for _d in REPORT_DIRS:
            if os.path.isdir(_d) and os.access(_d, os.W_OK):
                _fp = os.path.join(_d, "OES硬件全通检测报告.txt")
                with open(_fp, "w", encoding="utf-8") as _f:
                    _f.write(text)
                break
    except Exception:
        pass

    if as_json:
        out = {
            "verdict": verdict,
            "pass": n_pass, "warn": n_warn, "fail": n_fail,
            "version": version, "kernel": kern,
            "groups": {g: [{"name": n, "status": s, "detail": d} for n, s, d in v]
                       for g, v in groups.items()},
            "report": text,
        }
        print(json.dumps(out, ensure_ascii=False))
        return

    # 选一个可写且用户能下载的目录
    path = None
    for d in REPORT_DIRS:
        if os.path.isdir(d) and os.access(d, os.W_OK):
            path = os.path.join(d, "OES硬件全通检测报告.txt")
            try:
                open(path, "w", encoding="utf-8").write(text)
                break
            except Exception:
                path = None
    if not path:
        path = "/tmp/OES硬件全通检测报告.txt"
        open(path, "w", encoding="utf-8").write(text)
    print(path)


if __name__ == "__main__":
    main()

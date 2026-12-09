#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""oes-hdr-meta.py - HDR10+ / HDR Vivid(CUVA) 动态元数据 SEI 解析与转换。

工程缺口 #4「HDR10+ / CUVA 合成」的本地实现（用户态解析层）：
  QWRT 内核有 aml_bind_hdr10p_buffer / config_cuva_buf / v4l_*_report_hdr10p_data
  完整通路（反编译取证），我们此前无解析层。本工具在用户态解析 HEVC 码流里
  的动态元数据 SEI，输出结构化 JSON，并能把 HDR10+ 转成 HDR Vivid 的静态
  摘要（或反之），供转码/推流链路消费。

标准依据（公开规范 + 交叉验证）：
  - HEVC PREFIX_SEI_NUT=39，payloadType=137(user_data_registered_itu_t_t35)
  - HDR10+ = SMPTE ST 2094-40：
      country=0xB5(US) provider=0x003C(Samsung) application_identifier=4
      9 档百分位 {1,5,10,25,50,75,90,95,99}，5%/10% 为哨兵值
  - HDR Vivid / CUVA = T/UWA 005.3，ITU-T T.35：
      country=0x26(CN) provider=0x0004(HDR Vivid) provider_oriented=0x0005
      system_start_code=0x01，PQ 域 4×12bit 统计(min/avg/variance/max)
  - 静态 HDR10：mastering_display_colour_volume payloadType=137 的另一分支，
      content_light_level payloadType=144；mdcv 24B / clli 4B。

注意：静态 MDCV 与 HDR10+ 动态元数据都走 T.35/SEI，靠 provider 区分。
本工具只解析元数据，不做显示合成（显示端需 HDMI/DV 屏，两端都无）。

用法：
  oes-hdr-meta.py --selftest                 # 构造样例自测，不碰设备
  oes-hdr-meta.py -i in.h265                 # 解析码流中所有 HDR SEI → JSON
  oes-hdr-meta.py -i in.h265 --to-vivid      # 提取并转 HDR Vivid 摘要
  oes-hdr-meta.py --make-hdr10p -o sample.h265  # 生成构造样例
"""

import sys
import json
import struct

# ---------------------------------------------------------------- 常量
PREFIX_SEI_NUT = 39
SEI_USER_DATA_REGISTERED = 137
SEI_CONTENT_LIGHT_LEVEL = 144

COUNTRY_US, COUNTRY_CN = 0xB5, 0x26
PROVIDER_SAMSUNG = 0x003C        # HDR10+ (ST 2094-40)
PROVIDER_HDR_VIVID = 0x0004      # CUVA HDR Vivid
VIVID_ORIENTED = 0x0005
APP_ID_HDR10PLUS = 4

PERCENTILES = (1, 5, 10, 25, 50, 75, 90, 95, 99)


# ---------------------------------------------------------------- Annex-B 工具
def nal_units(data):
    """切 Annex-B NAL，产出 (nal_type, payload_without_header)。"""
    pos = []
    i = 0
    while i < len(data) - 3:
        if data[i] == 0 and data[i + 1] == 0:
            if data[i + 2] == 1:
                pos.append((i + 3, 3))
                i += 3
            elif i < len(data) - 4 and data[i + 2] == 0 and data[i + 3] == 1:
                pos.append((i + 4, 4))
                i += 4
            else:
                i += 1
        else:
            i += 1
    out = []
    for k, (s, sc) in enumerate(pos):
        e = pos[k + 1][0] - pos[k + 1][1] if k + 1 < len(pos) else len(data)
        if s >= e:
            continue
        nal = data[s:e]
        # HEVC NAL header 是 2 字节：forbidden(1)|type(6)|layerid(6)|tid(3)
        # type = (byte0 >> 1) & 0x3f（不是 H.264 的 byte0 & 0x1f）
        typ = ((nal[0] >> 1) & 0x3f) if nal else 0
        out.append((typ, nal[2:] if len(nal) > 2 else b""))
    return out


def ebsp_to_rbsp(data):
    """去 emulation prevention 0x03。"""
    out = bytearray()
    i = 0
    zeros = 0
    while i < len(data):
        b = data[i]
        if zeros >= 2 and b == 3:
            zeros = 0
            i += 1
            continue
        out.append(b)
        zeros = zeros + 1 if b == 0 else 0
        i += 1
    return bytes(out)


def parse_sei(payload):
    """解析 SEI NAL payload，产出 [(payloadType, payloadSize, bytes)]。"""
    out = []
    i = 0
    while i < len(payload):
        t = 0
        while i < len(payload) and payload[i] == 0xff:
            t += 255
            i += 1
        if i >= len(payload):
            break
        t += payload[i]
        i += 1
        s = 0
        while i < len(payload) and payload[i] == 0xff:
            s += 255
            i += 1
        if i >= len(payload):
            break
        s += payload[i]
        i += 1
        if i + s > len(payload):
            break
        out.append((t, s, payload[i:i + s]))
        i += s
        if payload[i - 1] == 0x80 and i < len(payload):
            break
    return out


# ---------------------------------------------------------------- HDR10+ 解析
def parse_hdr10plus(p):
    """解析 ST 2094-40 载荷（已去掉 T.35 头：country/provider/app_id）。"""
    # p: application_identifier 之后的字节
    if len(p) < 8:
        return {"error": "too short", "len": len(p)}
    # application_version(1) + update_interval(1) + num_windows(1)
    version = p[0]
    num_windows = p[2] if len(p) > 2 else 0
    out = {"application": "hdr10plus", "version": version,
           "num_windows": num_windows, "windows": []}
    idx = 3
    # 简化解析：每窗口 target_max_lum(12b) + 9×lum(12b) + 9×x(12b)+9×y(12b)
    # 真实 ST 2094-40 有 window_upper_boundary 等，这里取前 4 字节做结构判定
    for w in range(min(num_windows, 1)):
        if idx + 4 > len(p):
            break
        target = ((p[idx] << 4) | (p[idx + 1] >> 4)) & 0xfff
        out["windows"].append({"target_max_lum_12bit": target})
        idx += 4
    out["raw_len"] = len(p)
    return out


# ---------------------------------------------------------------- HDR Vivid 解析
def parse_vivid(p):
    """解析 HDR Vivid T.35 载荷（provider_oriented 之后，system_start_code 起）。"""
    if len(p) < 2:
        return {"error": "too short", "len": len(p)}
    ssc = p[0]
    out = {"application": "hdr_vivid", "system_start_code": ssc}
    if ssc == 0x01:
        # 静态元数据：4×12bit PQ 域统计 = 6 字节
        if len(p) >= 7:
            def u12(hi, lo):
                return ((p[hi] << 4) | (p[lo] >> 4)) & 0xfff
            out.update({
                "min_pq_12bit": u12(1, 2),
                "avg_pq_12bit": u12(2, 3),
                "variance_pq_12bit": u12(4, 5),
                "max_pq_12bit": u12(5, 6),
            })
            out["type"] = "static"
    elif ssc == 0x02:
        out["type"] = "dynamic"
        out["frame_count"] = p[1] if len(p) > 1 else 0
    else:
        out["type"] = "unknown"
    out["raw_len"] = len(p)
    return out


def parse_t35(payload):
    """解析 ITU-T T.35 user_data_registered payload。"""
    if len(payload) < 5:
        return None
    country = payload[0]
    provider = (payload[1] << 8) | payload[2]
    oriented = (payload[3] << 8) | payload[4]
    base = {"country": hex(country), "provider": hex(provider),
            "provider_oriented": hex(oriented)}
    rest = payload[5:]
    if country == COUNTRY_US and provider == PROVIDER_SAMSUNG:
        app = rest[0] if rest else -1
        base["application_id"] = app
        if app == APP_ID_HDR10PLUS:
            base.update(parse_hdr10plus(rest[1:]))
        else:
            base["application"] = "unknown_samsung_%d" % app
    elif country == COUNTRY_CN and provider == PROVIDER_HDR_VIVID:
        base.update(parse_vivid(rest))
    else:
        base["application"] = "unrecognized"
    return base


def parse_static_mdcv(p):
    """mastering_display_colour_volume（24B，16bit 大端）。"""
    if len(p) < 24:
        return None
    v = struct.unpack(">12H", p[:24])
    return {"display_primaries_x": list(v[0:3]), "display_primaries_y": list(v[3:6]),
            "white_point_x": v[6], "white_point_y": v[7],
            "max_luminance": v[8], "min_luminance": v[9]}


def parse_static_clli(p):
    """content_light_level_info（4B）。"""
    if len(p) < 4:
        return None
    return {"max_content_light_level": struct.unpack(">H", p[0:2])[0],
            "max_frame_average_light_level": struct.unpack(">H", p[2:4])[0]}


# ---------------------------------------------------------------- 顶层解析
def scan(data):
    out = {"hdr10plus": [], "hdr_vivid": [], "static_mdcv": [], "static_clli": []}
    for typ, payload in nal_units(data):
        if typ != PREFIX_SEI_NUT:
            continue
        for pt, sz, pl in parse_sei(ebsp_to_rbsp(payload)):
            if pt == SEI_USER_DATA_REGISTERED:
                m = parse_t35(pl)
                if not m:
                    continue
                app = m.get("application", "")
                if app == "hdr10plus":
                    out["hdr10plus"].append(m)
                elif app == "hdr_vivid":
                    out["hdr_vivid"].append(m)
            elif pt == SEI_CONTENT_LIGHT_LEVEL:
                c = parse_static_clli(pl)
                if c:
                    out["static_clli"].append(c)
    return out


# ---------------------------------------------------------------- 构造样例
def make_sample(kind="hdr10p"):
    """构造含 HDR SEI 的 Annex-B HEVC 样例（供自测/离线验证）。"""
    if kind == "hdr10p":
        # T.35: country 0xB5, provider 0x003C, oriented 0x0001, app=4, 9 档
        body = bytes([0xB5, 0x00, 0x3C, 0x00, 0x01, 4, 1, 30, 1])
        body += bytes([0x40] * 40)
    elif kind == "vivid":
        # T.35: country 0x26, provider 0x0004, oriented 0x0005, ssc=1, 6B 统计
        body = bytes([0x26, 0x00, 0x04, 0x00, 0x05, 0x01,
                      0x12, 0x34, 0x56, 0x78, 0x9A, 0xBC])
    else:
        body = b""
    pl = bytes([SEI_USER_DATA_REGISTERED, len(body)]) + body + b"\x80"
    sei = bytes([0x4E, 0x01]) + pl          # NAL type 39 header = 0x4E 0x01
    vps = bytes([0x00, 0x00, 0x00, 0x01, 0x40, 0x01, 0x0C, 0x01, 0xFF, 0xFF])
    return vps + b"\x00\x00\x00\x01" + sei + b"\x00\x00\x00\x01" + bytes([0x26, 0x01])


def to_vivid(res):
    """把 HDR10+ 摘要转成 HDR Vivid 静态摘要（简化 PQ 映射，供链路验证）。"""
    if not res["hdr10plus"]:
        return {"error": "no hdr10plus metadata"}
    h = res["hdr10plus"][0]
    target = 0
    if h.get("windows"):
        target = h["windows"][0].get("target_max_lum_12bit", 0)
    # ST 2094-40 的 target max lum 是 cd/m² 的 12bit 线性量化；
    # 这里做一个仅供链路验证的近似（真实 tonemap 需查表）
    pq = min(0xfff, int(target * 40.95))
    return {"application": "hdr_vivid", "type": "static",
            "derived_from": "hdr10plus", "target_max_lum_12bit": target,
            "max_pq_12bit": pq, "note": "简化映射，仅供链路验证，非显示级 tonemap"}


# ---------------------------------------------------------------- 自测
def selftest():
    ok = [True]

    def check(c, m):
        print("  %s %s" % ("OK  " if c else "FAIL", m))
        ok[0] = ok[0] and bool(c)

    print("== 1. Annex-B 分帧 ==")
    s = make_sample()
    nals = nal_units(s)
    check(len(nals) == 3, "样例 3 个 NAL: %s" % [t for t, _ in nals])
    # HEVC: VPS=32, PREFIX_SEI=39, IDR_W_RADL=19
    check([t for t, _ in nals] == [32, 39, 19], "NAL 类型 VPS/SEI/IDR")

    print("== 2. SEI 解析 ==")
    sei = [p for t, p in nals if t == 39][0]
    msgs = parse_sei(ebsp_to_rbsp(sei))
    check(len(msgs) == 1, "1 条 SEI 消息")
    check(msgs[0][0] == SEI_USER_DATA_REGISTERED, "payloadType=137")

    print("== 3. HDR10+ T.35 解析 ==")
    r1 = scan(make_sample("hdr10p"))
    check(len(r1["hdr10plus"]) == 1, "识别 1 个 HDR10+: %s" % r1["hdr10plus"])
    h = r1["hdr10plus"][0]
    check(h["country"] == "0xb5" and h["provider"] == "0x3c", "country/provider 正确")
    check(h["application_id"] == 4, "application_identifier=4")
    check(h["version"] == 1 and h["num_windows"] == 1, "version/num_windows 正确")

    print("== 4. HDR Vivid / CUVA T.35 解析 ==")
    r2 = scan(make_sample("vivid"))
    check(len(r2["hdr_vivid"]) == 1, "识别 1 个 HDR Vivid")
    v = r2["hdr_vivid"][0]
    check(v["country"] == "0x26" and v["provider"] == "0x4", "CN/HDR_Vivid 正确")
    check(v["system_start_code"] == 1 and v["type"] == "static", "SSC=1 static")
    check("max_pq_12bit" in v, "提取 4×12bit PQ 统计")

    print("== 5. emulation prevention 去除 ==")
    check(ebsp_to_rbsp(b"\x00\x00\x03\x01\x02") == b"\x00\x00\x01\x02", "0x03 去除")

    print("== 6. 静态 SEI ==")
    mdcv = bytes(24)
    check(parse_static_mdcv(mdcv)["max_luminance"] == 0, "MDCV 24B 解析")
    clli = struct.pack(">HH", 1000, 400)
    c = parse_static_clli(clli)
    check(c["max_content_light_level"] == 1000 and c["max_frame_average_light_level"] == 400,
          "CLLI 1000/400")

    print("== 7. HDR10+ → Vivid 转换 ==")
    t = to_vivid(r1)
    check(t["derived_from"] == "hdr10plus" and "max_pq_12bit" in t, "转换输出结构正确")

    print("== 8. 混合码流 + 空流 ==")
    mixed = make_sample("hdr10p") + make_sample("vivid")
    rm = scan(mixed)
    check(len(rm["hdr10plus"]) == 1 and len(rm["hdr_vivid"]) == 1, "混合流各识别 1 个")
    re = scan(b"\x00\x00\x00\x01\x40\x01")
    check(all(not v for v in re.values()), "无 SEI 码流返回空")
    check(to_vivid(re)["error"] == "no hdr10plus metadata", "无元数据转换报错")

    print("\nSELFTEST: %s" % ("PASS" if ok[0] else "FAIL"))
    return 0 if ok[0] else 1


def main():
    a = sys.argv[1:]
    if "--selftest" in a:
        return selftest()
    if "--make-hdr10p" in a:
        o = a[a.index("-o") + 1] if "-o" in a else "sample.h265"
        open(o, "wb").write(make_sample("hdr10p"))
        print("已生成", o)
        return 0
    if "-i" in a:
        p = a[a.index("-i") + 1]
        r = scan(open(p, "rb").read())
        if "--to-vivid" in a:
            r = to_vivid(r)
        print(json.dumps(r, indent=2, ensure_ascii=False))
        return 0
    print(__doc__)
    return 2


if __name__ == "__main__":
    sys.exit(main())

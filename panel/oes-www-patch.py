#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""oes-www-patch.py —— 飞牛原生界面「GPU/VPU 对半环」注入器（v5.9.33）

做四件事（全部在暂存副本上做，失败不碰线上）：
  1) 资源管理分块 assets/ResourceMonitor-*.js：注入取数 hook + 左右对半环（68px，对齐原生 Kn）
     + VPU 页签；
  2) 主包 assets/index-*.js：注入状态栏磁贴对半环（64px，对齐原生 rw），
     只给组件入口加「可选分支」（oesgpu 缺省走原逻辑），不动原有函数体；
  3) assets 整目录换名（-oesNN），绕开飞牛 immutable 缓存（14 天），用户普通刷新即见；
  4) 打 stored zip 覆盖 /usr/trim/share/.restore/www.zip，写脏 index.html 触发守护整站还原。

用法：
  oes-www-patch.py prep        安装前对齐基线（系统升级过会重建原厂快照，旧代归档）
  oes-www-patch.py apply       注入并上线（幂等）
  oes-www-patch.py apply --defer  只准备恢复源、**不碰线上 www**，留待开机补齐
  oes-www-patch.py boot        开机补齐（由 oes-www-boot.service 在 trim_nginx 之前调用）
  oes-www-patch.py status      查看当前状态
  oes-www-patch.py revert      撤回（换名 -revNN，重新上线原版外观）
  oes-www-patch.py restore     还原为原厂（卸载时调用，跨代快照自动作废）

【为什么要有 --defer / boot（v6.2.10 真机事故）】
  飞牛的 trim_nginx 会对 /usr/trim/www 做完整性监视：一旦 index.html 被改写，
  它自己打印 "nginx will stop serve because some file has been modified" 然后退出
  （Restart=always，5s 重启 + 重建 worker），实测全站 HTTP 中断 13~17 秒。
  原来安装回调里同步 apply ⇒ 写脏 index.html ⇒ 正在轮询升级进度的应用中心立刻
  抓到 fetch 失败，弹出「无法更新 / Failed to fetch」——升级其实成功了，但用户看到红框。
  现在安装期只更新恢复源（不影响正在服务的 www），真正的铺设挪到开机、
  在 trim_nginx 启动之前完成：那时没有任何人访问，用户完全无感。
"""
import glob, hashlib, io, json, os, re, shutil, stat, subprocess, sys, time, traceback, zipfile

WWW = os.environ.get('OES_WWW', '/usr/trim/www')
# v6.2.1：暂存目录**不再写死 /vol1/1000**。OES Plus 上 /vol1 是根分区的绑定挂载，
#   连 root 都写不进去（Operation not permitted），旧写死值让 copytree 直接抛错，
#   整个前端注入静默失败（只留一句 rc=1），飞牛界面看不到 GPU/VPU 环（设备2 实测）。
#   现在由 _pick_stage() 逐个探测「真写得进」的目录。
STAGE = os.environ.get('OES_STAGE', '/vol1/1000/OES/backup-www/stage')
REST = os.environ.get('OES_RESTORE', '/usr/trim/share/.restore/www.zip')
SUF = os.environ.get('OES_SUF', '-oes34')
DRY = os.environ.get('OES_DRY', '') == '1'
LOG = os.environ.get('OES_PATCH_LOG', '/var/log/oes-www-patch.log')
# 延迟上线的待办标记：安装期写，开机期 oes-www-boot.service 消费
FLAG = os.environ.get('OES_WWW_FLAG', '/etc/oes-hwaccel/www-apply-pending')
DEFER = '--defer' in sys.argv

# ---------------- 注入片段（与 v5.9.33 上机验证代码一致，勿手改） ----------------
A_INSERT = ';k();var Y=({children:e,className:t})'
A_RING = '(0,R.jsx)(Kn,{percent:ee(t.gpu)})'
A_TAB = ',r},[t,n,e])'
A_Y2 = 'H();var Y2=({label:e=``,percent:t=0,text:n=``})=>{let r='
A_GPU = '(0,F.jsx)(Y2,{label:`GPU`,percent:n||0,text:m})'

HOOK = 'var OesVpuUrls = () => {\n  /* 首选同源静态 JSON：/appui/oes-panel/status.json（由 oes-panel 服务实时写入 tmpfs，\n     nginx 用现成的 /appui alias 提供，不占额外端口、不改 nginx 配置）。\n     兜底直连 9099（局域网或已放行该端口时可用）。 */\n  var q = `?_=` + Date.now();\n  var u = [`/appui/oes-panel/status.json` + q];\n  var h = (location.hostname || `127.0.0.1`).replace(/^\\[/, ``).replace(/\\]$/, ``);\n  u.push((h.indexOf(`:`) >= 0 ? `http://[` + h + `]:9099` : `http://` + h + `:9099`) + `/api/status`);\n  return u\n};\nvar OesVpuUseData = () => {\n  var [e, t] = (0, L.useState)({ load: 0, fps: 0, active: !1, codec: ``, w: 0, h: 0, channels: 0 });\n  (0, L.useEffect)(() => {\n    var n = !0, pref = 0;\n    var a = () => {\n      var us = OesVpuUrls(), i = pref % us.length;\n      fetch(us[i], { cache: `no-store` })\n        .then(r => r.ok ? r.json() : Promise.reject())\n        .then(d => { pref = i; return d })\n        .then(d => d.vpu || d)\n        .then(d => { n && d && typeof d.load === `number` && t(d) })\n        .catch(() => { pref = (i + 1) % us.length })\n    };\n    a();\n    var iv = setInterval(a, 2e3);\n    return () => { n = !1, clearInterval(iv) }\n  }, []);\n  return e\n};\n'

ARC68 = 'var OesArc=({p:e,dir:n,color:t})=>{var q=Math.max(0,Math.min(100,Number(e)||0)),cx=34,cy=34,r=30,g=4,rad=a=>a*Math.PI/180,a0=n>0?270+g:270-g,span=(180-2*g)*q/100,a1=n>0?a0+span:a0-span,x0=cx+r*Math.cos(rad(a0)),y0=cy+r*Math.sin(rad(a0)),x1=cx+r*Math.cos(rad(a1)),y1=cy+r*Math.sin(rad(a1));return q<=0?null:(0,R.jsx)(`path`,{d:`M ${x0.toFixed(2)} ${y0.toFixed(2)} A ${r} ${r} 0 0 ${n>0?1:0} ${x1.toFixed(2)} ${y1.toFixed(2)}`,fill:`none`,stroke:t,strokeWidth:8,strokeLinecap:`butt`})};'

RING68 = 'var OesGpuVpuRing=({percent:e})=>{var d=OesVpuUseData(),g=Math.max(0,Math.min(100,Number(d&&d.gpu)||0)),p=Math.max(0,Math.min(100,Number(d&&d.load)||0)),C1=`#3573f0`,C2=`#12b5a5`,T1=`#dbe4fd`,T2=`#cfeeea`;return (0,R.jsxs)(`svg`,{width:68,height:68,viewBox:`0 0 68 68`,style:{display:`block`},children:[(0,R.jsx)(`title`,{children:`左：GPU 真实占用 ${Math.round(g)}%（无客户端时为 0，不受 NPU 拉频影响） / 右：VPU 硬解占用 ${Math.round(p)}%`}),(0,R.jsx)(OesArc,{p:100,dir:-1,color:T1}),(0,R.jsx)(OesArc,{p:100,dir:1,color:T2}),(0,R.jsx)(OesArc,{p:g,dir:-1,color:C1}),(0,R.jsx)(OesArc,{p:p,dir:1,color:C2}),(0,R.jsx)(`text`,{x:21,y:31,textAnchor:`middle`,fontSize:8.8,fontWeight:700,fill:C1,children:`GPU`}),(0,R.jsx)(`text`,{x:21,y:43.4,textAnchor:`middle`,fontSize:12.6,fontWeight:700,fill:C1,children:Math.round(g)+`%`}),(0,R.jsx)(`text`,{x:47,y:31,textAnchor:`middle`,fontSize:8.8,fontWeight:700,fill:C2,children:`VPU`}),(0,R.jsx)(`text`,{x:47,y:43.4,textAnchor:`middle`,fontSize:12.6,fontWeight:700,fill:C2,children:Math.round(p)+`%`})]})};'

ARC64 = 'var OesArc1=({p:e,dir:n,color:t})=>{var q=Math.max(0,Math.min(100,Number(e)||0)),cx=32,cy=32,r=29,g=4,rad=a=>a*Math.PI/180,a0=n>0?270+g:270-g,span=(180-2*g)*q/100,a1=n>0?a0+span:a0-span,x0=cx+r*Math.cos(rad(a0)),y0=cy+r*Math.sin(rad(a0)),x1=cx+r*Math.cos(rad(a1)),y1=cy+r*Math.sin(rad(a1));return q<=0?null:(0,F.jsx)(`path`,{d:`M ${x0.toFixed(2)} ${y0.toFixed(2)} A ${r} ${r} 0 0 ${n>0?1:0} ${x1.toFixed(2)} ${y1.toFixed(2)}`,fill:`none`,stroke:t,strokeWidth:6,strokeLinecap:`butt`})};'

RING64 = 'var OesBarRing=({percent:e=0})=>{var s=(0,P.useState)({g:0,p:0}),v=s[0],st=s[1];(0,P.useEffect)(()=>{var on=!0,f=()=>{fetch(`/appui/oes-panel/status.json?_=`+Date.now(),{cache:`no-store`}).then(r=>r.ok?r.json():Promise.reject()).then(d=>{on&&d&&st({g:typeof d.gpu===`number`?d.gpu:0,p:typeof d.load===`number`?d.load:0})}).catch(()=>{})};f();var iv=setInterval(f,2e3);return()=>{on=!1,clearInterval(iv)}},[]);var g=Math.max(0,Math.min(100,Number((v&&v.g)||e)||0)),p=Math.max(0,Math.min(100,Number((v&&v.p)||0)||0)),C1=`#3573f0`,C2=`#12b5a5`,T1=`#dbe4fd`,T2=`#cfeeea`;return (0,F.jsxs)(`svg`,{width:64,height:64,viewBox:`0 0 64 64`,style:{display:`block`,flex:`none`},children:[(0,F.jsx)(`title`,{children:`左：GPU 真实占用 `+Math.round(g)+`% / 右：VPU 硬解占用 `+Math.round(p)+`%`}),(0,F.jsx)(OesArc1,{p:100,dir:-1,color:T1}),(0,F.jsx)(OesArc1,{p:100,dir:1,color:T2}),(0,F.jsx)(OesArc1,{p:g,dir:-1,color:C1}),(0,F.jsx)(OesArc1,{p:p,dir:1,color:C2}),(0,F.jsx)(`text`,{x:21,y:29,textAnchor:`middle`,fontSize:7.6,fontWeight:700,fill:C1,children:`GPU`}),(0,F.jsx)(`text`,{x:21,y:40.4,textAnchor:`middle`,fontSize:10.2,fontWeight:700,fill:C1,children:Math.round(g)+`%`}),(0,F.jsx)(`text`,{x:43,y:29,textAnchor:`middle`,fontSize:7.6,fontWeight:700,fill:C2,children:`VPU`}),(0,F.jsx)(`text`,{x:43,y:40.4,textAnchor:`middle`,fontSize:10.2,fontWeight:700,fill:C2,children:Math.round(p)+`%`})]})};'

TAIL = 'var OesVpuRow = ({ k: e, v: t }) => (0, R.jsxs)(`div`, {\n  style: {\n    display: `flex`, alignItems: `center`, justifyContent: `space-between`,\n    padding: `12px 0`, fontSize: 14,\n    borderBottom: `1px solid var(--semi-color-border,#e9ebef)`\n  },\n  children: [\n    (0, R.jsx)(`span`, { style: { color: `var(--semi-color-text-2,#8a9199)` }, children: e }),\n    (0, R.jsx)(`span`, { style: { fontWeight: 600, color: `var(--semi-color-text-0,#1a1a1a)` }, children: t })\n  ]\n});\nvar OesVpuTab = () => {\n  var e = OesVpuUseData(),\n      act = !!(e && e.active),\n      pct = (e && e.load) || 0;\n  return (0, R.jsxs)(`div`, { style: { display: `flex`, flexDirection: `column`, gap: 16, paddingBottom: 24 }, children: [\n    (0, R.jsxs)(`div`, {\n      style: {\n        display: `flex`, alignItems: `center`, gap: 32, borderRadius: 16,\n        border: `1px solid var(--semi-usage-border-color-border,#e9ebef)`,\n        background: `var(--semi-color-bg-2,#fff)`, padding: `28px 32px`\n      },\n      children: [\n        (0, R.jsx)(`div`, { style: { flex: `none`, width: 132, height: 132 }, children: (0, R.jsx)(Kn, { percent: pct }) }),\n        (0, R.jsxs)(`div`, { style: { display: `flex`, flexDirection: `column`, flex: 1, minWidth: 0 }, children: [\n          (0, R.jsx)(`div`, { style: { fontSize: 18, fontWeight: 600, marginBottom: 8, color: `var(--semi-color-text-0,#1a1a1a)` }, children: `VPU 硬解占用` }),\n          (0, R.jsx)(OesVpuRow, { k: `编码格式`, v: act ? (e.codec || ``).toUpperCase() : `-` }),\n          (0, R.jsx)(OesVpuRow, { k: `分辨率`, v: act ? `${e.w} × ${e.h}` : `-` }),\n          (0, R.jsx)(OesVpuRow, { k: `实测帧率`, v: `${(e && e.fps) || 0} fps` }),\n          (0, R.jsx)(OesVpuRow, { k: `解码通道`, v: `${(e && e.channels) || 0}` })\n        ] })\n      ]\n    }),\n    (0, R.jsx)(`div`, {\n      style: { fontSize: 12, color: `var(--semi-color-text-2,#8a9199)` },\n      children: `占用 = 实测解码帧率 ÷ 该分辨率下硬件峰值帧率；数据取自 /sys/class/vdec 实时帧计数。`\n    })\n  ] })\n};\n'

# ---------------- 工具 ----------------
NEW_MAIN = {}


def log(m):
    line = '[www-patch] ' + m
    print(line, flush=True)
    try:
        with io.open(LOG, 'a', encoding='utf-8') as f:
            f.write(time.strftime('%F %T ') + m + '\n')
    except Exception:
        pass


def read(p):
    return io.open(p, encoding='utf-8', errors='surrogateescape').read()


def write(p, s):
    io.open(p, 'w', encoding='utf-8', errors='surrogateescape', newline='').write(s)


def assets(root=None):
    return os.path.join(root or STAGE, 'assets')


def _pick_stage():
    """挑一个**真写得进去**的暂存目录（优先数据盘，最后退 /var/tmp）。

    判定不看 [ -w ]（root 恒为真），而是真的写 3 字节再复核大小 —— 与安装器
    v6.2.1 备份区选盘同一套判据：伪卷（设备号与 / 相同）上的目录会报 EPERM
    却仍能建出 0 字节文件，只有写后校验才靠得住。
    """
    cands = []
    env = os.environ.get('OES_STAGE')
    if env:
        cands.append(env)
    cands += ['/vol1/1000/OES/backup-www/stage',
              '/vol2/1000/OES/backup-www/stage',
              '/vol3/1000/OES/backup-www/stage',
              '/vol4/1000/OES/backup-www/stage',
              '/var/tmp/oes-www-stage']
    root_dev = os.stat('/').st_dev
    for c in cands:
        try:
            parent = os.path.dirname(c)
            if parent and os.path.isdir(parent) and os.stat(parent).st_dev == root_dev and c.startswith('/vol'):
                continue          # 伪卷：数据盘目录却落在根分区上
            os.makedirs(c, exist_ok=True)
            t = os.path.join(c, '.oes_wtest')
            with io.open(t, 'w') as f:
                f.write('oes')
            ok = os.path.getsize(t) == 3
            try:
                os.unlink(t)
            except Exception:
                pass
            if ok:
                return c
        except Exception:
            continue
    return None


def stage_copy():
    global STAGE
    st = _pick_stage()
    if not st:
        raise SystemExit('无可用暂存目录（/vol1-4 与 /var/tmp 均写不进）')
    if st != STAGE:
        log('暂存目录改用 %s（原 %s 不可写）' % (st, STAGE))
    STAGE = st
    if os.path.isdir(STAGE):
        shutil.rmtree(STAGE)
    shutil.copytree(WWW, STAGE, symlinks=True)
    n = sum(len(fs) for _, _, fs in os.walk(STAGE))
    log('已复制 %s -> %s（%d 文件）' % (WWW, STAGE, n))


def find_main(root=None):
    """从 index.html 里解析入口主包名，退化到 assets 里最大的 index-*.js"""
    idx = os.path.join(root or STAGE, 'index.html')
    if os.path.exists(idx):
        m = re.search(r'assets/(index-[A-Za-z0-9_.-]+\.js)', read(idx))
        if m:
            p = os.path.join(assets(root), m.group(1))
            if os.path.exists(p):
                return p
    cands = glob.glob(os.path.join(assets(root), 'index-*.js'))
    if not cands:
        return None
    return max(cands, key=os.path.getsize)


def patch_chunk():
    """给资源管理分块注入环与页签；返回 (路径, 是否本次改动)"""
    js = sorted(glob.glob(os.path.join(assets(), 'ResourceMonitor-*.js')))
    if not js:
        return None, False
    for p in js:
        s = read(p)
        if 'OesGpuVpuRing' in s:
            log('分块已注入：%s' % os.path.basename(p))
            return p, False
    for p in js:
        s = read(p)
        if s.count(A_INSERT) != 1 or s.count(A_RING) != 1 or s.count(A_TAB) != 1:
            continue
        s2 = s.replace(A_INSERT, A_INSERT.replace(';k();', ';k();' + HOOK + ARC68 + RING68 + TAIL, 1), 1)
        s2 = s2.replace(A_RING, '(0,R.jsx)(OesGpuVpuRing,{percent:ee(t.gpu)})', 1)
        s2 = s2.replace(A_TAB,
                        ',r.push({key:`oes-vpu`,title:`VPU`,component:(0,R.jsx)(OesVpuTab,{})}),r},[t,n,e])', 1)
        assert 'OesVpuTab' in s2 and 'OesGpuVpuRing' in s2
        write(p, s2)
        log('分块已注入[旧结构]：%s（%d -> %d B）' % (os.path.basename(p), len(s.encode()), len(s2.encode())))
        return p, True
    for p in js:
        s = read(p)
        if s.count(N_RING) != 1 or s.count(N_TAB) != 1 or s.count(N_DEF) != 1:
            continue
        # v6.2.6：VPU 页签复用飞牛原生面积图。GPUChart 是通用组件（{data,type,index,color}），
        # type 不含点号时取 payload.engine[type] ⇒ 喂 engine.vpu 即可，样式与 GPU 页签完全一致。
        # 这里填 STAGE 里的实际文件名；后续 rename_all 会连同 import 一起加 -oesNN 后缀。
        _gc = ''
        _gcs = glob.glob(os.path.join(assets(), 'GPUChart-*.js'))
        if _gcs:
            _gc = os.path.basename(max(_gcs, key=os.path.getsize))
            log('[VPU] 复用原生图表组件：%s' % _gc)
        else:
            log('[VPU] 未找到 GPUChart 分块，VPU 页签降级为无曲线（仅显示参数）')
        # 占位符必须落在字符串字面量里。裸标识符（GPUChart-x.js）语法完全合法，
        # 但运行时是 ReferenceError，整个分块执行失败 ⇒ 资源管理显示「网络异常」。
        # v6.2.6 修复：成对替换 + 硬断言，绝不把裸文件名写进代码。
        _hook = (NEW_HOOK
                 .replace('`./__GPUC__`', '`./%s`' % _gc)
                 .replace('`__GPUC__`', '`%s`' % _gc))
        if '__GPUC__' in _hook or 'OesVpuChart1102=`' not in _hook:
            log('[VPU] !! 图表占位符替换异常（_gc=%r），VPU 页签降级为无曲线' % _gc)
            _hook = (NEW_HOOK
                     .replace('`./__GPUC__`', '``')
                     .replace('`__GPUC__`', '``'))
        s2 = s.replace(N_DEF, _hook + N_DEF, 1)
        s2 = s2.replace(N_RING, 'className:`relative size-[68px] shrink-0`,children:(0,z.jsx)(OesGpuVpuRing1102,{})', 1)
        s2 = s2.replace(N_TAB, 'n&&r.push({key:`oes-vpu`,title:`VPU`,component:(0,z.jsx)(OesVpuTab1102,{})}),' + N_TAB, 1)
        assert 'OesGpuVpuRing1102' in s2 and 'OesVpuTab1102' in s2
        write(p, s2)
        log('分块已注入[新结构1102]：%s（%d -> %d B）' % (os.path.basename(p), len(s.encode()), len(s2.encode())))
        return p, True
    # ---- fnOS 1.2.1202 ----
    for p in js:
        s = read(p)
        if s.count(X_RING) != 1 or s.count(X_TAB) != 1:
            continue
        _gc = ''
        _gcs = glob.glob(os.path.join(assets(), 'GPUChart-*.js'))
        if _gcs:
            _gc = os.path.basename(max(_gcs, key=os.path.getsize))
            log('[VPU] 复用原生图表组件：%s' % _gc)
        else:
            log('[VPU] 未找到 GPUChart 分块，VPU 页签降级为无曲线（仅显示参数）')
        _hook = (_alias1202(NEW_HOOK)
                 .replace('`./__GPUC__`', '`./%s`' % _gc)
                 .replace('`__GPUC__`', '`%s`' % _gc))
        if '__GPUC__' in _hook or 'var OesVpuChart1202=`' not in _hook:
            log('[VPU] !! 图表占位符替换异常（_gc=%r），VPU 页签降级为无曲线' % _gc)
            _hook = (_alias1202(NEW_HOOK)
                     .replace('`./__GPUC__`', '``')
                     .replace('`__GPUC__`', '``'))
        # 追加到模块末尾（语句边界安全），再替换两个使用点
        s2 = (s if s.endswith('\n') else s + '\n') + ';' + _hook
        s2 = s2.replace(X_RING, 'children:(0,R.jsx)(OesGpuVpuRing1202,{})', 1)
        s2 = s2.replace(X_TAB, X_TAB.replace(
            ',r}', ',r.push({key:`oes-vpu`,title:`VPU`,component:(0,R.jsx)(OesVpuTab1202,{})}),r}'), 1)
        assert 'OesGpuVpuRing1202' in s2 and 'OesVpuTab1202' in s2
        write(p, s2)
        log('分块已注入[新结构1202]：%s（%d -> %d B）' % (os.path.basename(p), len(s.encode()), len(s2.encode())))
        return p, True
    return None, False


def patch_main(main, chunk):
    """给主包加状态栏对半环（可选分支），并确保引用的是已注入的分块"""
    s = read(main)
    changed = False
    if 'OesBarRing' not in s:
        if s.count(A_Y2) == 1 and s.count(A_GPU) == 1:
            s = s.replace(A_Y2,
                          'H();' + ARC64 + RING64 +
                          'var Y2=({label:e=``,percent:t=0,text:n=``,oesgpu:o})=>{if(o)return(0,F.jsx)(OesBarRing,{percent:t});let r=',
                          1)
            s = s.replace(A_GPU, '(0,F.jsx)(Y2,{label:`GPU`,percent:n||0,text:m,oesgpu:!0})', 1)
            changed = True
        elif s.count(A_H2) == 1 and s.count(A_GPU1102) == 1:
            # 1.2.1102：组件重命名为 H2，直接替换 GPU 调用点，不动 H2 函数体
            s = s.replace(A_H2, ARC64_1102 + RING64_1102 + A_H2, 1)
            s = s.replace(A_GPU1102, '(0,I.jsx)(OesBarRing,{percent:n||0})', 1)
            changed = True
            log('主包已注入状态栏对半环[1102/H2 结构]')
        elif s.count(X_MAIN_DEF) == 1 and s.count(X_MAIN_GPU) == 1:
            # 1.2.1202：磁贴组件由 H2 改名为 B2，jsx 别名仍是 I、React 仍是 F
            s = s.replace(X_MAIN_DEF, ARC64_1102 + RING64_1102 + X_MAIN_DEF, 1)
            s = s.replace(X_MAIN_GPU, '(0,I.jsx)(OesBarRing,{percent:n||0})', 1)
            changed = True
            log('主包已注入状态栏对半环[1202/B2 结构]')
        else:
            log('主包无可用锚点（Y2=%d H2=%d GPU旧=%d 新=%d）：跳过状态栏磁贴，资源管理环仍注入'
                % (s.count(A_Y2), s.count(A_H2), s.count(A_GPU), s.count(A_GPU1102)))
            NEW_MAIN['skip_main'] = True
            return True
    cn = os.path.basename(chunk)
    refs = set(re.findall(r'ResourceMonitor-[A-Za-z0-9_.-]+\.js', s))
    for r in refs:
        if r != cn:
            s = s.replace(r, cn)
            changed = True
            log('主包引用改指已注入分块：%s -> %s' % (r, cn))
    if changed:
        write(main, s)
        log('主包已注入状态栏对半环：%s' % os.path.basename(main))
    else:
        log('主包已注入过：%s' % os.path.basename(main))
    return changed


# ---- fnOS 1.2.1102 新结构锚点 ----
N_RING = "className:`relative size-[68px] shrink-0`,children:(0,z.jsx)(Gn,{percent:Fe(t.gpu)})"
N_TAB = "n&&r.push({key:S.NPU,title:e(`performance.tabs.npu`),component:(0,z.jsx)(Dn,{})}),r}"
N_DEF = "var X=({children:e,className:t})=>"
NEW_HOOK = 'var OesVpuBase1102=()=>{var h=(location.hostname||`127.0.0.1`).replace(/^\\[/,``).replace(/\\]$/,``);return h.indexOf(`:`)>=0?`http://[`+h+`]:9099`:`http://`+h+`:9099`};\nvar OesVpuUrls1102=()=>{var q=`?_=`+Date.now();var u=[`/appui/oes-panel/status.json`+q];u.push(OesVpuBase1102()+`/api/status`);return u};\nvar OesVpuData1102=()=>{var se=(0,R.useState)({load:0,gpu:0,fps:0,active:!1,codec:``,w:0,h:0,channels:0,depth:8,hist:[]}),v=se[0],set=se[1];(0,R.useEffect)(()=>{var on=!0,pref=0;var f=()=>{var us=OesVpuUrls1102(),i=pref%us.length;fetch(us[i],{cache:`no-store`}).then(r=>r.ok?r.json():Promise.reject()).then(d=>{pref=i;return d}).then(d=>{var x=d.vpu||d,g=(typeof d.gpu===`number`)?d.gpu:0;on&&typeof x.load===`number`&&set({load:x.load,gpu:g,fps:x.fps||0,active:!!x.active,codec:x.codec||``,w:x.w||0,h:x.h||0,channels:x.channels||0,depth:x.depth||8,hist:x.hist||[]})}).catch(()=>{pref=(i+1)%us.length})};f();var iv=setInterval(f,2e3);return()=>{on=!1,clearInterval(iv)}},[]);return v};\nvar OesArc1102=({p:e,dir:n,color:t})=>{var q=Math.max(0,Math.min(100,Number(e)||0)),cx=34,cy=34,r=30,g=4,rad=a=>a*Math.PI/180,a0=n>0?270+g:270-g,span=(180-2*g)*q/100,a1=n>0?a0+span:a0-span,x0=cx+r*Math.cos(rad(a0)),y0=cy+r*Math.sin(rad(a0)),x1=cx+r*Math.cos(rad(a1)),y1=cy+r*Math.sin(rad(a1));return q<=0?null:(0,z.jsx)(`path`,{d:`M ${x0.toFixed(2)} ${y0.toFixed(2)} A ${r} ${r} 0 0 ${n>0?1:0} ${x1.toFixed(2)} ${y1.toFixed(2)}`,fill:`none`,stroke:t,strokeWidth:8,strokeLinecap:`butt`})};\nvar OesGpuVpuRing1102=()=>{var d=OesVpuData1102(),g=Math.max(0,Math.min(100,d.gpu||0)),p=Math.max(0,Math.min(100,d.load||0)),C1=`#3573f0`,C2=`#12b5a5`,T1=`#dbe4fd`,T2=`#cfeeea`;return(0,z.jsxs)(`svg`,{width:68,height:68,viewBox:`0 0 68 68`,style:{display:`block`,flex:`none`},children:[(0,z.jsx)(`title`,{children:`左：GPU 真实占用 ${Math.round(g)}% / 右：VPU 硬解占用 ${Math.round(p)}%`}),(0,z.jsx)(OesArc1102,{p:100,dir:-1,color:T1}),(0,z.jsx)(OesArc1102,{p:100,dir:1,color:T2}),(0,z.jsx)(OesArc1102,{p:g,dir:-1,color:C1}),(0,z.jsx)(OesArc1102,{p:p,dir:1,color:C2}),(0,z.jsx)(`text`,{x:21,y:31,textAnchor:`middle`,fontSize:8.8,fontWeight:700,fill:C1,children:`GPU`}),(0,z.jsx)(`text`,{x:21,y:43.4,textAnchor:`middle`,fontSize:12.6,fontWeight:700,fill:C1,children:Math.round(g)+`%`}),(0,z.jsx)(`text`,{x:47,y:31,textAnchor:`middle`,fontSize:8.8,fontWeight:700,fill:C2,children:`VPU`}),(0,z.jsx)(`text`,{x:47,y:43.4,textAnchor:`middle`,fontSize:10.6,fontWeight:700,fill:C2,children:Math.round(p)+`%`})]})};\nvar OesVpuRow1102=({k:e,v:t})=>(0,z.jsxs)(`div`,{style:{display:`flex`,alignItems:`center`,justifyContent:`space-between`,padding:`12px 0`,fontSize:14,borderBottom:`1px solid var(--semi-color-border,#e9ebef)`},children:[(0,z.jsx)(`span`,{style:{color:`var(--semi-color-text-2,#8a9199)`},children:e}),(0,z.jsx)(`span`,{style:{fontWeight:600},children:t})]});\nvar OesVpuChart1102=`__GPUC__`?(0,R.lazy)(()=>import(`./__GPUC__`)):null;var OesVpuTab1102=()=>{var d=OesVpuData1102(),a=!!d.active,h=d.hist||[];var data=h.map(function(x){var t=new Date((x[0]||0)*1000),p2=function(n){return(`0`+n).slice(-2)};return{time:p2(t.getHours())+`:`+p2(t.getMinutes())+`:`+p2(t.getSeconds()),engine:{vpu:x[1]||0}}});var pct=Math.round(d.load||0);return (0,z.jsxs)(`div`,{style:{display:`flex`,flexDirection:`column`,gap:18,paddingBottom:24},children:[(0,z.jsxs)(`div`,{style:{display:`flex`,alignItems:`center`,justifyContent:`space-between`,paddingTop:4},children:[(0,z.jsx)(`div`,{style:{fontSize:16,fontWeight:600},children:`VPU 硬解占用`}),(0,z.jsx)(`div`,{style:{fontSize:12,color:`var(--semi-color-text-2,#8a9199)`},children:a?((d.codec||``).toUpperCase()+` `+d.w+`×`+d.h):`空闲`})]}),(0,z.jsx)(`div`,{style:{height:283,width:`100%`},children:OesVpuChart1102?(0,z.jsx)(R.Suspense,{fallback:(0,z.jsx)(`div`,{style:{height:283}}),children:(0,z.jsx)(OesVpuChart1102,{data:data,type:`vpu`,index:9,color:`#12b5a5`})}):(0,z.jsx)(`div`,{style:{display:`flex`,alignItems:`center`,justifyContent:`center`,height:283,fontSize:13,color:`var(--semi-color-text-2,#8a9199)`},children:`图表组件不可用（当前系统未提供）`})}),(0,z.jsxs)(`div`,{style:{display:`flex`,gap:56},children:[(0,z.jsxs)(`div`,{style:{display:`flex`,flexDirection:`column`,gap:4,borderLeft:`3px solid #12b5a5`,paddingLeft:10},children:[(0,z.jsx)(`div`,{style:{fontSize:12,color:`var(--semi-color-text-2,#8a9199)`},children:`VPU 占用`}),(0,z.jsx)(`div`,{style:{fontSize:20,fontWeight:700,color:`#12b5a5`},children:pct+`%`})]}),(0,z.jsxs)(`div`,{style:{display:`flex`,flexDirection:`column`,gap:4,borderLeft:`3px solid #3573f0`,paddingLeft:10},children:[(0,z.jsx)(`div`,{style:{fontSize:12,color:`var(--semi-color-text-2,#8a9199)`},children:`实测帧率`}),(0,z.jsx)(`div`,{style:{fontSize:20,fontWeight:700,color:`#3573f0`},children:(d.fps||0)+` fps`})]})]}),(0,z.jsxs)(`div`,{style:{borderRadius:12,border:`1px solid var(--semi-color-border,#e9ebef)`,padding:`4px 20px`},children:[(0,z.jsx)(OesVpuRow1102,{k:`编码格式`,v:a?(d.codec||``).toUpperCase():`-`}),(0,z.jsx)(OesVpuRow1102,{k:`分辨率`,v:a?(d.w+` × `+d.h):`-`}),(0,z.jsx)(OesVpuRow1102,{k:`位深`,v:a?((d.depth||8)+` bit`):`-`}),(0,z.jsx)(OesVpuRow1102,{k:`解码通道`,v:`${d.channels||0}`})]}),(0,z.jsx)(`div`,{style:{fontSize:12,color:`var(--semi-color-text-2,#8a9199)`},children:`占用 = 实测解码帧率 ÷ 该分辨率下硬件峰值帧率；曲线为近 2.5 分钟采样（0.5s 一点），数据取自 /sys/class/vdec。`})]})};'

# ---- fnOS 1.2.1102 状态栏锚点（组件被重命名为 H2，旧 Y2 锚点已失效）----
A_H2 = 'var H2=({label:e=``,percent:t=0,text:n=``})=>{'
A_GPU1102 = '(0,I.jsx)(H2,{label:`GPU`,percent:n||0,text:m})'
# 主包的 React 别名为 F、jsx runtime 别名为 I（分块里是 R/z），环几何与原生 width:64/strokeWidth:6 对齐
ARC64_1102 = ARC64.replace('(0,F.jsx)', '(0,I.jsx)')
RING64_1102 = ('var OesBarRing=({percent:e=0})=>{var s=(0,F.useState)({g:0,p:0}),v=s[0],st=s[1];'
 '(0,F.useEffect)(()=>{var on=!0,pref=0;var base=()=>{var h=(location.hostname||`127.0.0.1`).replace(/^\\[/,``).replace(/\\]$/,``);'
 'return h.indexOf(`:`)>=0?`http://[`+h+`]:9099`:`http://`+h+`:9099`};'
 'var f=()=>{var us=[`/appui/oes-panel/status.json?_=`+Date.now(),base()+`/api/status?_=`+Date.now()],i=pref%us.length;'
 'fetch(us[i],{cache:`no-store`}).then(r=>r.ok?r.json():Promise.reject()).then(d=>{pref=i;return d})'
 '.then(d=>{var x=d.vpu||d;on&&st({g:typeof d.gpu===`number`?d.gpu:0,p:typeof x.load===`number`?x.load:0})})'
 '.catch(()=>{pref=(i+1)%us.length})};f();var iv=setInterval(f,2e3);return()=>{on=!1,clearInterval(iv)}},[]);'
 'var g=Math.max(0,Math.min(100,Number((v&&v.g)||e)||0)),p=Math.max(0,Math.min(100,Number((v&&v.p)||0)||0)),'
 'C1=`#3573f0`,C2=`#12b5a5`,T1=`#dbe4fd`,T2=`#cfeeea`;'
 'return(0,I.jsxs)(`svg`,{width:64,height:64,viewBox:`0 0 64 64`,style:{display:`block`,flex:`none`},children:['
 '(0,I.jsx)(`title`,{children:`左：GPU 真实占用 `+Math.round(g)+`% / 右：VPU 硬解占用 `+Math.round(p)+`%`}),'
 '(0,I.jsx)(OesArc1,{p:100,dir:-1,color:T1}),(0,I.jsx)(OesArc1,{p:100,dir:1,color:T2}),'
 '(0,I.jsx)(OesArc1,{p:g,dir:-1,color:C1}),(0,I.jsx)(OesArc1,{p:p,dir:1,color:C2}),'
 '(0,I.jsx)(`text`,{x:21,y:27,textAnchor:`middle`,fontSize:7.6,fontWeight:700,fill:C1,children:`GPU`}),'
 '(0,I.jsx)(`text`,{x:21,y:38.4,textAnchor:`middle`,fontSize:10.2,fontWeight:700,fill:C1,children:Math.round(g)+`%`}),'
 '(0,I.jsx)(`text`,{x:43,y:27,textAnchor:`middle`,fontSize:7.6,fontWeight:700,fill:C2,children:`VPU`}),'
 '(0,I.jsx)(`text`,{x:43,y:38.4,textAnchor:`middle`,fontSize:10.2,fontWeight:700,fill:C2,children:Math.round(p)+`%`})]})};')

# ---- fnOS 1.2.1202 新结构锚点（2026-12-02，主包 index-ChoLSUiy.js / 分块 ResourceMonitor-BgXxMQkX.js）----
# 与 1102 的四处差异，任何一处照抄都会炸：
#   1) 分块里 React 别名是 **L**、jsx runtime 是 **R**（1102 恰好相反：R=React、z=jsx）。
#      1102 的片段直接拿来用会变成 R.useState ⇒ undefined ⇒ 整个分块执行失败 ⇒「网络异常」。
#   2) 环的使用点：`children:(0,R.jsx)(Gn,{percent:Fe(t.gpu)})`。Gn 同时被 CPU/内存/磁盘用
#      （percent:n.all||0 / r / He(i)），只有带 Fe(t.gpu) 的这一处是 GPU 卡片，必须精确匹配。
#   3) NPU 页签的枚举别名由 S.NPU 改为 m.NPU。
#   4) 状态栏磁贴组件由 H2 改名为 B2（jsx 仍是 I、React 仍是 F，所以 64px 片段可直接复用）。
# 组件定义改为**追加到模块末尾**：Gn 处在 `var a=...,Gn=...` 的声明列表中间，
# 往它前面插语句会变成 `,var ...` 直接语法错。var 声明会提升、模块求值早于任何渲染，
# 因此追加在 `export{...};` 之后，渲染时一定已赋值。
X_RING = 'children:(0,R.jsx)(Gn,{percent:Fe(t.gpu)})'
X_TAB = 'n&&r.push({key:m.NPU,title:e(`performance.tabs.npu`),component:(0,R.jsx)(Dn,{})}),r}'
X_MAIN_DEF = 'var B2=({label:e=``,percent:t=0,text:n=``})=>{'
X_MAIN_GPU = '(0,I.jsx)(B2,{label:`GPU`,percent:n||0,text:m})'


def _alias1202(src):
    """把按 1102 别名（R=React / z=jsx）写的片段转成 1202 的别名（L=React / R=jsx）。"""
    out = src.replace('1102', '1202')
    for a, b in (('(0,R.useState)', '(0,L.useState)'), ('(0,R.useEffect)', '(0,L.useEffect)'),
                 ('(0,R.lazy)', '(0,L.lazy)'), ('R.Suspense', 'L.Suspense'),
                 ('(0,z.jsx', '(0,R.jsx')):
        out = out.replace(a, b)
    assert 'z.jsx' not in out and 'R.useState' not in out and 'R.Suspense' not in out
    return out


EXTS = 'js|css|png|svg|woff2?|ttf|otf|eot|jpg|jpeg|webp|gif|json|wasm|ico'
TOK = re.compile(r'[A-Za-z0-9_@.+-]+\.(?:' + EXTS + r')')
TEXT_EXT = ('.js', '.css', '.html', '.json', '.txt', '.webmanifest')


def strip_suf(stem):
    while True:
        m = re.search(r'-(?:o\d+|oes\d+|rev\d+)$', stem)
        if not m:
            return stem
        stem = stem[:m.start()]


def rename_all(suf):
    """assets 全部换名并级联改写引用；返回 {旧名: 新名}"""
    A = assets()
    names = sorted(f for f in os.listdir(A) if os.path.isfile(os.path.join(A, f)))
    mapping = {}
    for f in names:
        st, ex = os.path.splitext(f)
        mapping[f] = strip_suf(st) + suf + ex
    if len(set(mapping.values())) != len(mapping):
        log('!! 换名后出现重名，放弃换名')
        return {}
    for new in mapping.values():
        if os.path.exists(os.path.join(A, new)) and new not in mapping:
            log('!! 目标名已存在：%s，放弃换名' % new)
            return {}
    hits = 0
    for root, dirs, files in os.walk(STAGE):
        for f in files:
            if not f.lower().endswith(TEXT_EXT):
                continue
            p = os.path.join(root, f)
            try:
                t = read(p)
            except Exception:
                continue
            t2 = TOK.sub(lambda m: mapping.get(m.group(0), m.group(0)), t)
            if t2 != t:
                hits += 1
                write(p, t2)
    for old, new in mapping.items():
        os.rename(os.path.join(A, old), os.path.join(A, new))
    log('换名完成：%d 个文件，改写 %d 个文本文件（后缀 %s）' % (len(mapping), hits, suf))
    return mapping


def fix_mode():
    for root, dirs, files in os.walk(STAGE):
        try:
            os.chmod(root, 0o755)
        except Exception:
            pass
        for f in files:
            try:
                os.chmod(os.path.join(root, f), 0o644)
            except Exception:
                pass


def pack(dst):
    n = skip = 0
    with zipfile.ZipFile(dst, 'w', zipfile.ZIP_STORED, allowZip64=True) as z:
        for root, dirs, files in os.walk(STAGE):
            rel = os.path.relpath(root, STAGE)
            rel = '' if rel == '.' else rel
            if rel:
                zi = zipfile.ZipInfo(rel + '/')
                zi.external_attr = (stat.S_IFDIR | 0o755) << 16
                z.writestr(zi, b'')
            for f in sorted(files):
                p = os.path.join(root, f)
                if os.path.islink(p) and not os.path.exists(p):
                    skip += 1
                    continue
                try:
                    data = open(p, 'rb').read()
                except OSError:
                    skip += 1
                    continue
                zi = zipfile.ZipInfo((rel + '/' + f) if rel else f)
                zi.external_attr = (stat.S_IFREG | 0o644) << 16
                zi.compress_type = zipfile.ZIP_STORED
                z.writestr(zi, data)
                n += 1
    log('已打包 %s（文件=%d 跳过=%d 大小=%d）' % (dst, n, skip, os.path.getsize(dst)))
    return n


def syntax_guard():
    """上线前自检（v6.2.3 新增）：注入位置 / 引用名 / 模块语法 三重校验。

    v6.2.2 的教训：hook 被插在 `var X=({...})=>` 之后，形成 `=>var ...`，
    整个 ResourceMonitor 分块变成语法错误 ⇒ 浏览器加载失败 ⇒ 资源管理应用报
    「网络异常」，而当时只校验了字符串存在性（对半环=是），没发现模块根本跑不起来。
    """
    bad = []
    js = sorted(glob.glob(os.path.join(assets(), 'ResourceMonitor-*.js')))
    for p in js:
        b = os.path.basename(p)
        s = read(p)
        if '=>var ' in s:
            bad.append('%s: 注入位置错误（=>var）' % b)
        for stale in ('OesGpuVpuRing2,', 'OesVpuTab2,'):
            if stale in s:
                bad.append('%s: 组件引用名未对齐（%s）' % (b, stale))
        if 'oes-vpu' in s:
            if not re.search(r'jsx\)\(OesGpuVpuRing\d*,', s):
                bad.append('%s: 环引用缺失' % b)
            if not re.search(r'jsx\)\(OesVpuTab\d*,', s):
                bad.append('%s: VPU 页签引用缺失' % b)
            # v6.2.13：1202 的 React 别名是 L（1102 是 R）。这一条只能靠符号判，
            # 语法校验看不出来——R.useState 语法完全合法，运行时才 undefined。
            if 'OesGpuVpuRing1202' in s and ('(0,R.useState)' in s or '(0,L.useState)' not in s):
                bad.append('%s: 1202 别名错位（React 应为 L）' % b)
            # v6.2.6：VPU 页签复用原生面积图，这里三查：占位符已替换、组件已定义、
            # 动态 import 指向的分块真实存在（否则 React.lazy 会 reject ⇒ 页签整块崩）。
            if '__GPUC__' in s:
                bad.append('%s: 图表占位符 __GPUC__ 未替换' % b)
            if not re.search(r'var OesVpuChart\d*=', s):
                bad.append('%s: VPU 图表组件定义缺失' % b)
            # 文件名必须落在字符串字面量里。裸写 GPUChart-x.js 语法合法但运行时 ReferenceError，
            # 整个分块执行失败 ⇒ 资源管理「网络异常」（2026-11-30 真机事故，语法校验拦不住）。
            if not re.search(r'var OesVpuChart\d*=\`', s):
                bad.append('%s: 图表组件文件名未加引号（会致 ReferenceError）' % b)
            for _m in re.findall(r'import\(`\./([^`]+)`\)', s):
                if not os.path.exists(os.path.join(assets(), _m)):
                    bad.append('%s: VPU 图表分块不存在（%s）' % (b, _m))
    mains = sorted(glob.glob(os.path.join(assets(), 'index-*.js')))
    for p in mains:
        b = os.path.basename(p)
        s = read(p)
        if 'OesBarRing' in s:
            if 'var OesBarRing=' not in s:
                bad.append('%s: 状态栏环定义缺失' % b)
            if 'jsx)(OesBarRing,{percent:' not in s:
                bad.append('%s: 状态栏环引用缺失' % b)
    node = shutil.which('node')
    if node:
        code = ("const vm=require('vm'),fs=require('fs');"
                "try{new vm.SourceTextModule(fs.readFileSync(process.argv[1],'utf8'));}"
                "catch(e){console.log('FAIL '+e.message);process.exit(1)}")
        for p in js + mains:
            try:
                r = subprocess.run([node, '--experimental-vm-modules', '-e', code, p],
                                   stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=90)
                if r.returncode != 0:
                    msg = (r.stdout or b'').decode('utf-8', 'replace').strip()[:120]
                    bad.append('%s: ESM 语法错误 %s' % (os.path.basename(p), msg))
            except Exception as ex:
                bad.append('%s: 语法校验异常 %s' % (os.path.basename(p), ex))
    return bad


def install_zip():
    tmp = REST + '.oesnew'
    if os.path.exists(tmp):
        os.remove(tmp)
    pack(tmp)
    os.chmod(tmp, 0o644)
    try:
        shutil.chown(tmp, 'root', 'root')
    except Exception:
        pass
    shutil.move(tmp, REST)
    log('恢复源已更新：%s' % REST)


def trigger():
    idx = os.path.join(WWW, 'index.html')
    if not os.path.exists(idx):
        log('!! 未找到 %s，无法触发守护' % idx)
        return
    with open(idx, 'ab') as f:
        f.write(b' ')
    log('已写脏 index.html，等待守护整站还原')


def verify(timeout=90):
    newm = NEW_MAIN.get('main')
    want = os.path.join(WWW, 'assets', newm) if newm else None
    t0 = time.time()
    files = 0
    while time.time() - t0 < timeout:
        files = sum(len(fs) for _, _, fs in os.walk(WWW))
        if (want and os.path.exists(want)) and files >= 1400:
            break
        time.sleep(3)
    skip = NEW_MAIN.get('skip_main')
    ok_main = bool(want and os.path.exists(want)) or skip
    log('还原完成：文件=%d 新主包=%s' % (files, '在' if ok_main else '缺'))
    if not ok_main or files < 1400:
        return 1
    ch = glob.glob(os.path.join(WWW, 'assets', 'ResourceMonitor-*.js'))
    has_ring = any(('OesGpuVpuRing' in read(p)) or ('OesGpuVpuRing2' in read(p)) for p in ch)
    m = read(want) if (want and os.path.exists(want)) else ''
    has_bar = 'OesBarRing' in m
    log('校验：状态栏环=%s 资源管理环=%s' % ('是' if has_bar else '原生', '是' if has_ring else '否'))
    return 0 if has_ring else 1


def purge_stale():
    """清掉线上属于**其他代际**的带后缀文件（v6.2.8）。

    背景：每次注入按 -oesNN 整目录换名（绕飞牛 immutable 缓存），但 apply 只改名、
    不回收上一代的 -oesMM 文件。若某次部署没走「整站还原」而是就地覆盖，
    上一代那 400+ 个文件就会永久躺在 assets 里：不被任何页面引用、白占空间，
    还会让「线上是否注入态」的判断变模糊（restore 看到带后缀就以为要剥离）。

    安全边界（三条，任一不满足就完全不动手）：
      1. 线上必须已经有**当前代**主包（index-*-<SUF>.js），否则说明新代还没生效，
         此时删旧代会把正在被 index.html 引用的文件删掉 ⇒ 白屏；
      2. 只动 assets 目录（飞牛的哈希产物只在这里）；
      3. 只删文件名带 -oesNN/-revNN 且后缀**不等于**当前 SUF 的，当前代一个不碰。
    """
    a = assets(WWW)
    if not os.path.isdir(a):
        return 0
    try:
        names = os.listdir(a)
    except OSError:
        return 0
    if not any(n.startswith('index-') and n.endswith(SUF + '.js') for n in names):
        return 0
    n = 0
    for fn in names:
        m = SUF_RE.search(fn)
        if not m or m.group(0) == SUF:
            continue
        p = os.path.join(a, fn)
        if not os.path.isfile(p):
            continue
        try:
            os.remove(p)
            n += 1
        except OSError:
            pass
    if n:
        log('已清理上一代前端文件 %d 个（当前代 %s）' % (n, SUF))
    return n


def _live_is_injected():
    """线上 www 是否已经是「本代后缀 + 本包注入符号齐全」的状态。

    v6.2.10 起卸载在升级链路上不再还原线上前端，安装侧就会直接面对一份**已注入**的
    www。此时若再走完整 apply，STAGE 是从已注入副本复制的，patch_chunk/patch_main
    会二次叠加 hook（=>var 这类结构会立刻炸），所以必须先判、判到就整个跳过。
    判据与 verify() 的成功判据一致：只要这三条齐了，界面就是好的。
    """
    try:
        idx = read(os.path.join(WWW, 'index.html'))
    except Exception:
        return False
    if SUF not in idx:
        return False
    mains = glob.glob(os.path.join(assets(WWW), 'index-*' + SUF + '.js'))
    if not mains:
        return False
    if not any('OesBarRing' in read(p) for p in mains):
        return False
    ch = glob.glob(os.path.join(assets(WWW), 'ResourceMonitor-*' + SUF + '.js'))
    if not ch:
        ch = glob.glob(os.path.join(assets(WWW), 'ResourceMonitor-*.js'))
    return any('OesGpuVpuRing' in read(p) for p in ch)


def apply():
    if not os.path.isdir(assets(WWW)):
        log('%s 不是飞牛 www 目录，跳过' % WWW)
        return 0
    if _live_is_injected():
        # 已经在目标态：既不重复注入，也绝不改写 index.html（改它会让 trim_nginx 自毁）
        log('线上已是当前代注入态（后缀 %s、注入符号齐全）⇒ 不重复注入、不改写线上' % SUF)
        if not _live_is_restore():
            # 恢复源没跟上（例如被某次还原换成了原厂包）：从线上重打一份，
            # 否则下次整站还原会把注入冲掉。这一步只写 .restore/www.zip，不碰 www。
            try:
                stage_copy()
                install_zip()
            except Exception as e:
                log('!! 按线上重建恢复源失败（不影响线上界面）：%s' % e)
        _rm_flag()
        return 0
    stage_copy()
    chunk, _ = patch_chunk()
    if not chunk:
        log('!! 未找到可注入的 ResourceMonitor 分块（版本差异），本次不改线上')
        return 1
    main = find_main()
    if not main:
        log('!! 未找到主包 index-*.js，本次不改线上')
        return 1
    patch_main(main, chunk)
    mapping = rename_all(SUF)
    if not mapping:
        return 1
    for old, new in mapping.items():
        if new.startswith('index-') and new.endswith('.js'):
            NEW_MAIN['main'] = new
    bad = syntax_guard()
    if bad:
        log('!! 注入自检未通过，放弃上线（线上保持原样）：' + ' | '.join(bad))
        return 1
    fix_mode()
    if DRY:
        log('DRY 模式：不打包、不上线')
        return 0
    install_zip()
    if DEFER:
        # v6.2.10：绝不在此刻写线上 www。写 index.html 会让 trim_nginx 自毁重启，
        # 全站 HTTP 断十几秒 ⇒ 正在轮询的应用中心弹「Failed to fetch」。
        _write_flag()
        log('--defer：恢复源已就绪；本次不碰线上 www，由开机（trim_nginx 之前）补齐')
        return 0
    trigger()
    rc = verify()
    # 新代已生效后回收上一代（内部会自查「线上是否已是当前代」，不满足则完全不动手）
    try:
        purge_stale()
    except Exception as e:
        log('!! 清理上一代前端文件失败（不影响本次上线）：%s' % e)
    return rc


def status():
    if not os.path.isdir(assets(WWW)):
        log('无 %s' % assets(WWW))
        return 1
    main = find_main(WWW)
    m = read(main) if main else ''
    log('主包：%s  状态栏环=%s' % (os.path.basename(main) if main else '-', '是' if 'OesBarRing' in m else '否'))
    for p in sorted(glob.glob(os.path.join(assets(WWW), 'ResourceMonitor-*.js'))):
        s = read(p)
        log('分块：%s  对半环=%s  VPU页签=%s' % (os.path.basename(p),
                                            '是' if 'OesGpuVpuRing' in s else '否',
                                            '是' if 'oes-vpu' in s else '否'))
    return 0


def revert():
    if not os.path.isdir(assets(WWW)):
        return 0
    stage_copy()
    main = find_main()
    if not main:
        return 1
    s = read(main)
    stock = None
    for p in sorted(glob.glob(os.path.join(assets(), 'ResourceMonitor-*.js'))):
        if 'OesGpuVpuRing' not in read(p):
            stock = os.path.basename(p)
            break
    if stock:
        for r in set(re.findall(r'ResourceMonitor-[A-Za-z0-9_.-]+\.js', s)):
            if r != stock:
                s = s.replace(r, stock)
        write(main, s)
        log('主包引用已指回原版分块：%s' % stock)
    mapping = rename_all('-rev33')
    if not mapping:
        return 1
    for old, new in mapping.items():
        if new.startswith('index-') and new.endswith('.js'):
            NEW_MAIN['main'] = new
    fix_mode()
    if DRY:
        return 0
    install_zip()
    trigger()
    return verify()


# ---------------- restore：把注入过的前端还原成**原厂**（卸载时调用） ----------------
# 背景（2026-11-30 真机缺陷）：卸载回调只认旧版 oes-resmon-patch.py，
# 不知道新版「注入 + 整目录换名 -oesNN」的做法，结果应用卸掉了、前端补丁还在，
# 首页和资源管理的 GPU/VPU 半环一直留着，用户说「压根没滚回飞牛原始状态」。
#
# 还原分两条路：
#   ① 快照优先：安装时若恢复源是干净的，会另存 www-orig.zip；卸载直接用它，逐字节等于原厂。
#   ② 反向剥离：没有快照时，按注入器写入的确切片段反向删除（切片法，不走正则），
#      并把 -oesNN / -revNN 后缀从文件名与文件内引用里去掉。
# 两条路都带硬校验：还原后不得残留任何 Oes* 注入符号、不得残留后缀文件名，
# 任一不过就**放弃上线并保持原样**，绝不写坏。
SUF_RE = re.compile(r'-(?:oes|rev)\d+')
GUARD_SYMS = ('OesBarRing', 'OesVpuBase', 'OesVpuTab', 'OesVpuData', 'OesGpuVpuRing',
              'OesArc1', 'OesVpuRow', 'oes-vpu')
SNAP = os.environ.get('OES_SNAPSHOT', '/vol1/1000/OES/backup-www/www-orig.zip')

# ---------------- 前端「代际基线」管理（v6.2.6） ----------------
# 背景（2026-11-30 用户提出）：装了本包**不卸载**直接升级飞牛系统，再装新版包时，
#   www-orig.zip 这份"原厂快照"属于**旧系统版本**。旧逻辑是「快照存在就永不更新」，
#   restore() 也只判「存在 + 无后缀」就无条件使用 ⇒ 卸载时把旧版前端写回恢复源，
#   守护整站还原后前端降级，与新版后端版本错配（白屏 / 接口 404 / 功能消失）。
# 解法：给前端建立"代际指纹" = 系统版本 + 主包名集合（去 -oesNN 后缀）。
#   只有**同代**快照才允许用于还原；跨代快照一律归档留档、另立新基线。
#   prep() 在每次安装的注入之前跑一遍，把基线对齐到当前系统的原厂前端。
BASE_ST = os.environ.get('OES_BASE_STATE', '/var/lib/oes-hwaccel/www-baseline.json')
ARCH_DIR = os.environ.get('OES_ARCH_DIR', os.path.dirname(SNAP))
_MAIN_RE = re.compile(r'(^|/)assets/index-[^/]+\.js$')


def _sysver():
    """当前飞牛系统版本（1.2.1102 这种），取不到就 unknown。"""
    for p in ('/usr/trim/etc/version', '/etc/trim-version'):
        try:
            ls = io.open(p, encoding='utf-8', errors='ignore').read().strip().splitlines()
            if ls and ls[0].strip():
                return ls[0].strip()
        except Exception:
            pass
    return 'unknown'


def _mains(names):
    """zip 条目名 → 主包集合（去 -oesNN/-revNN 后缀）。跨代比对的唯一依据。"""
    out = set()
    for n in names:
        if _MAIN_RE.search(n):
            out.add(re.sub(r'-(?:oes|rev)\d+', '', n))
    return tuple(sorted(out))


def _brief(mains):
    """把主包名缩成 hash 片段，便于日志里一眼比对代际。"""
    return ','.join(os.path.basename(m).replace('index-', '').replace('.js', '')
                    for m in mains) or '-'


def _zip_names(path):
    try:
        with zipfile.ZipFile(path) as z:
            return z.namelist()
    except Exception as e:
        log('读不了 zip（%s）：%r' % (path, e))
        return []


def _dirty_zip(path):
    """zip 是否注入态：有 -oesNN 条目，或主包含 Oes 符号。返回 True/False/None(不可读)。"""
    names = _zip_names(path)
    if not names:
        return None
    if any(SUF_RE.search(n) for n in names):
        return True
    try:
        with zipfile.ZipFile(path) as z:
            for n in names:
                if _MAIN_RE.search(n) and b'OesBarRing' in z.read(n):
                    return True
    except Exception:
        pass
    return False


def _online_dirty():
    """线上 www 是否注入态。返回 True/False/None(目录不可读)。"""
    if not os.path.isdir(assets(WWW)):
        return None
    try:
        if any(SUF_RE.search(n) for n in os.listdir(assets(WWW))):
            return True
    except Exception:
        return None
    main = find_main(WWW)
    if not main or not os.path.exists(main):
        return None
    s = read(main)
    return any(sym in s for sym in ('OesBarRing', 'OesVpuBase', 'OesVpuTab'))


def _md5(path):
    h = hashlib.md5()
    with open(path, 'rb') as f:
        while True:
            b = f.read(1 << 20)
            if not b:
                break
            h.update(b)
    return h.hexdigest()


def _same_zip(a, b):
    """大小不同直接判否；大小相同再比 md5（68M 全量 md5 在 A311D 上约 1~2s，仅必要时走）。"""
    try:
        if os.path.getsize(a) != os.path.getsize(b):
            return False
    except Exception:
        return False
    return _md5(a) == _md5(b)


def _read_state():
    try:
        with io.open(BASE_ST, encoding='utf-8') as f:
            return json.load(f)
    except Exception:
        return {}


def _write_state(d):
    try:
        os.makedirs(os.path.dirname(BASE_ST), exist_ok=True)
        tmp = BASE_ST + '.tmp'
        with io.open(tmp, 'w', encoding='utf-8') as f:
            json.dump(d, f, ensure_ascii=False, indent=1, sort_keys=True)
        os.replace(tmp, BASE_ST)
    except Exception as e:
        log('基线状态写入失败：%r' % e)


def _snap_valid(verbose=True):
    """快照能否用于**当前**系统：存在 + 干净 + 主包集合与恢复源同代。"""
    if not os.path.exists(SNAP):
        verbose and log('基线检查：快照不存在')
        return False
    if os.path.exists(REST) and os.path.abspath(SNAP) == os.path.abspath(REST):
        verbose and log('基线检查：快照与恢复源同一文件，不可作基线')
        return False
    sn = _zip_names(SNAP)
    if not sn:
        return False
    if any(SUF_RE.search(n) for n in sn):
        verbose and log('基线检查：快照本身是注入态（带后缀），作废')
        return False
    rn = _zip_names(REST)
    if not rn:
        verbose and log('基线检查：恢复源不可读，无法判定代际')
        return False
    a, b = _mains(sn), _mains(rn)
    if a != b:
        verbose and log('基线检查：快照与当前前端**不同代**（快照 %s / 当前 %s），快照作废'
                        % (_brief(a), _brief(b)))
        return False
    verbose and log('基线检查：快照与当前前端同代（主包 %s）' % _brief(a))
    return True


def _trim_archive(keep=3):
    try:
        fs = sorted(glob.glob(os.path.join(ARCH_DIR, 'www-orig.*.zip')),
                    key=os.path.getmtime, reverse=True)
        for p in fs[keep:]:
            os.unlink(p)
            log('归档超过 %d 份，移除最旧：%s' % (keep, os.path.basename(p)))
    except Exception:
        pass


def _adopt(src, why):
    """把 src（干净原厂 zip）立为当前系统代的基线；旧代快照归档，不删。"""
    try:
        os.makedirs(ARCH_DIR, exist_ok=True)
    except Exception:
        pass
    old = _read_state()
    if os.path.exists(SNAP) and not _same_zip(SNAP, src):
        om = _mains(_zip_names(SNAP))
        tag = '%s-%s' % (old.get('sysver') or 'old',
                         (_brief(om).replace(',', '_') or 'x'))
        arc = os.path.join(ARCH_DIR, 'www-orig.%s.zip' % tag)
        try:
            if os.path.exists(arc):
                os.unlink(arc)
            shutil.move(SNAP, arc)
            log('旧代快照已归档：%s（系统 %s / 主包 %s）'
                % (os.path.basename(arc), old.get('sysver') or '?', _brief(om)))
        except Exception as e:
            log('!! 旧快照归档失败（%r），改为直接覆盖' % e)
    tmp = SNAP + '.tmp'
    shutil.copyfile(src, tmp)
    os.chmod(tmp, 0o644)
    try:
        shutil.chown(tmp, 'root', 'root')
    except Exception:
        pass
    os.replace(tmp, SNAP)
    st = {'sysver': _sysver(),
          'mains': list(_mains(_zip_names(SNAP))),
          'rest_size': os.path.getsize(REST) if os.path.exists(REST) else 0,
          'why': why, 'at': time.strftime('%F %T')}
    _write_state(st)
    log('新基线已建立：%s（系统 %s / 主包 %s）—— %s'
        % (os.path.basename(SNAP), st['sysver'], _brief(st['mains']), why))
    _trim_archive()
    return 0


def _strip_to_dir(src, work):
    """反向剥离 src 里的注入片段与后缀，产物落在 work。返回 (ok, hits)。

    与 restore() 的剥离口径完全一致：切片法删定义段 + 还原调用点 + 去后缀，
    最后硬校验「无后缀文件名、无 Oes 符号」，任一不过就返回 False（产物不可信）。
    """
    if os.path.isdir(work):
        shutil.rmtree(work)
    os.makedirs(work)
    with zipfile.ZipFile(src) as z:
        z.extractall(work)
    hits = {}
    for root, _dirs, files in os.walk(work):
        for fn in files:
            if not fn.lower().endswith(('.js', '.css', '.html', '.json', '.txt', '.webmanifest')):
                continue
            fp = os.path.join(root, fn)
            b = open(fp, 'rb').read()
            nb, h = _uninject(b)
            for k in h:
                hits[k] = hits.get(k, 0) + 1
            nb = SUF_RE.sub('', nb.decode('utf-8', 'surrogateescape')).encode('utf-8', 'surrogateescape')
            if nb != b:
                open(fp, 'wb').write(nb)
    n_ren = 0
    for root, _dirs, files in os.walk(work):
        for fn in files:
            if SUF_RE.search(fn):
                a = os.path.join(root, fn)
                b = os.path.join(root, SUF_RE.sub('', fn))
                if not os.path.exists(b):
                    os.rename(a, b)
                    n_ren += 1
    bad = []
    for root, _dirs, files in os.walk(work):
        for fn in files:
            fp = os.path.join(root, fn)
            rel = os.path.relpath(fp, work)
            if SUF_RE.search(rel):
                bad.append('残留后缀 %s' % rel)
            elif fn.lower().endswith(('.js', '.css', '.html', '.json')):
                b = open(fp, 'rb').read()
                for sym in GUARD_SYMS:
                    if sym.encode() in b:
                        bad.append('%s 残留 %s' % (rel, sym))
                        break
    log('剥离结果：命中 %s，改后缀 %d 个，校验问题 %d 项'
        % (hits or '无', n_ren, len(bad)))
    for x in bad[:8]:
        log('   - %s' % x)
    return (not bad), hits


def _baseline_from_online():
    """线上已是原厂态时，用它重打一份干净 zip 当基线（防恢复源残留旧注入）。"""
    work = os.path.join(_pick_stage(), 'baseline-work')
    if os.path.isdir(work):
        shutil.rmtree(work)
    shutil.copytree(WWW, work, symlinks=True)
    for root, _dirs, files in os.walk(work):
        for fn in files:
            if SUF_RE.search(fn):
                a = os.path.join(root, fn)
                b = os.path.join(root, SUF_RE.sub('', fn))
                if not os.path.exists(b):
                    os.rename(a, b)
    tmp = SNAP + '.adopt'
    _pack_dir(work, tmp)
    shutil.rmtree(work, ignore_errors=True)
    try:
        rc = _adopt(tmp, '线上前端为原厂态，按线上目录重建基线')
    finally:
        try:
            os.unlink(tmp)
        except Exception:
            pass
    return rc


def prep():
    """安装前调用：把基线对齐到当前系统这一代，再决定能否注入。

    决策表（d_rest = 恢复源是否注入态，d_on = 线上是否注入态）：
      A 恢复源干净          → 系统升级已重置前端/首次安装：当前恢复源即新代原厂 ⇒ 立为基线
      B 恢复源脏 + 线上干净 → 系统只还原了目录没换 zip：按线上目录重建基线
      C 两者都脏            → 同代重装（最常见）：快照同代就沿用，否则剥离恢复源得基线
    任一环节失败都返回非 0，调用方据此跳过注入（硬解/NPU 不受影响），绝不硬上。
    """
    if not os.path.isdir(assets(WWW)):
        log('prep：%s 不是飞牛 www 目录，跳过前端' % WWW)
        return 1
    if not os.path.exists(REST):
        log('prep：恢复源不存在（%s），跳过前端' % REST)
        return 1

    d_rest = _dirty_zip(REST)
    d_on = _online_dirty()
    _txt = {True: '注入态', False: '原厂', None: '不可读'}
    log('prep：系统 %s｜恢复源 %s｜线上 %s'
        % (_sysver(), _txt[d_rest], _txt[d_on]))

    # A. 恢复源干净 —— 系统升级把前端重置成新版原厂了（或首次安装）
    if d_rest is False:
        if os.path.exists(SNAP) and _same_zip(SNAP, REST):
            log('prep：快照与当前恢复源逐字节相同，沿用')
            _write_state({'sysver': _sysver(),
                          'mains': list(_mains(_zip_names(SNAP))),
                          'rest_size': os.path.getsize(REST),
                          'why': '与当前恢复源相同，沿用', 'at': time.strftime('%F %T')})
        else:
            _adopt(REST, '系统前端为原厂态（升级已重置或首次安装），以当前恢复源为基线')
        return 0

    # B. 恢复源脏但线上干净 —— 系统只还原了目录、没换 zip
    if d_rest is True and d_on is False:
        log('prep：恢复源仍是旧注入态但线上已回原厂，按线上目录重建基线')
        return _baseline_from_online()

    # C. 都在注入态 —— 同代重装
    if _snap_valid():
        cur_mains = list(_mains(_zip_names(SNAP)))
        st = _read_state()
        if st.get('sysver') != _sysver() or list(st.get('mains') or []) != cur_mains:
            _write_state({'sysver': _sysver(), 'mains': cur_mains,
                          'rest_size': os.path.getsize(REST),
                          'why': '同代重装，沿用现有基线',
                          'at': time.strftime('%F %T')})
            log('prep：基线记录已对齐（系统 %s / 主包 %s）'
                % (_sysver(), _brief(cur_mains)))
        else:
            log('prep：沿用现有同代基线，无需改动')
        return 0

    log('prep：快照不可用，剥离当前恢复源以取得干净基线')
    work = os.path.join(_pick_stage(), 'baseline-strip')
    ok, _h = _strip_to_dir(REST, work)
    if not ok:
        shutil.rmtree(work, ignore_errors=True)
        log('prep：!! 剥离后校验不过，拒绝把不可信的产物当基线')
        return 1
    tmp = SNAP + '.strip'
    _pack_dir(work, tmp)
    shutil.rmtree(work, ignore_errors=True)
    try:
        rc = _adopt(tmp, '同代重装且快照缺失/失效，由反向剥离重建基线')
    finally:
        try:
            os.unlink(tmp)
        except Exception:
            pass
    return rc


def _cut_between(b, start, end):
    i = b.find(start)
    if i < 0:
        return b, False
    j = b.find(end, i)
    if j <= i:
        return b, False
    return b[:i] + b[j:], True


def _uninject(b):
    """按注入片段反向删除；返回 (bytes, 命中)。"""
    hits = []
    b, ok = _cut_between(b, b'var OesVpuBase1102=', b'var X=({children:e,className:t})=>')
    if ok:
        hits.append('hook1102')
    b, ok = _cut_between(b, b'var OesVpuUrls', b';k();var Y=({children:e,className:t})')
    if ok:
        hits.append('hook-old')
    for inj, nat in (
        (b'(0,z.jsx)(OesGpuVpuRing1102,{})', b'(0,z.jsx)(Gn,{percent:Fe(t.gpu)})'),
        (b'(0,R.jsx)(OesGpuVpuRing,{percent:ee(t.gpu)})', b'(0,R.jsx)(Kn,{percent:ee(t.gpu)})'),
        (b'(0,R.jsx)(OesGpuVpuRing,{})', b'(0,R.jsx)(Kn,{percent:ee(t.gpu)})'),
    ):
        if inj in b:
            b = b.replace(inj, nat)
            hits.append('ring')
    for inj in (b'n&&r.push({key:`oes-vpu`,title:`VPU`,component:(0,z.jsx)(OesVpuTab1102,{})}),',
                b',{key:`oes-vpu`,title:`VPU`,component:(0,z.jsx)(OesVpuTab,{})}'):
        if inj in b:
            b = b.replace(inj, b'')
            hits.append('tab')
    b, ok = _cut_between(b, b'var OesArc1=', b'var H2=({label:')
    if ok:
        hits.append('bar-block')
    b, ok = _cut_between(b, b'H();' + b'var OesArc1=', b'var Y2=({label:')
    if ok:
        hits.append('bar-old')
    for inj, nat in (
        (b'(0,I.jsx)(OesBarRing,{percent:n||0})', b'(0,I.jsx)(H2,{label:`GPU`,percent:n||0,text:m})'),
        (b'(0,F.jsx)(OesBarRing,{percent:t})', b'(0,F.jsx)(Y2,{label:`GPU`,percent:n||0,text:m,oesgpu:!0})'),
        (b'(0,F.jsx)(Y2,{label:`GPU`,percent:n||0,text:m,oesgpu:!0})', b'(0,F.jsx)(Y2,{label:`GPU`,percent:n||0,text:m})'),
    ):
        if inj in b:
            b = b.replace(inj, nat)
            hits.append('bar-call')
    # 兜底：残留的 Oes* 定义整段（从 var Oes 到下一个 var X=/var H2= 之类）
    return b, hits


def _pack_dir(root, out):
    with zipfile.ZipFile(out, 'w', zipfile.ZIP_STORED, allowZip64=True) as z:
        for d, dirs, files in os.walk(root):
            dirs.sort(); files.sort()
            rel = os.path.relpath(d, root)
            if rel != '.':
                zi = zipfile.ZipInfo(rel.replace(os.sep, '/') + '/')
                zi.external_attr = (stat.S_IFDIR | 0o755) << 16
                z.writestr(zi, b'')
            for fn in files:
                fp = os.path.join(d, fn)
                arc = os.path.relpath(fp, root).replace(os.sep, '/')
                zi = zipfile.ZipInfo(arc)
                zi.external_attr = (stat.S_IFREG | 0o644) << 16
                with open(fp, 'rb') as f:
                    z.writestr(zi, f.read())


def restore():
    src = os.environ.get('OES_REST_SRC', REST)
    if not os.path.exists(src):
        log('!! 恢复源不存在：%s' % src)
        return 1

    # ⓿ 幂等短路：恢复源已是原厂态就别再折腾
    #    卸载时如果系统早已被飞牛升级重置过，恢复源本来就是新的原厂 zip，
    #    此时再"剥离 + 打包 + 写脏"只会白触发一次整站还原（1405 文件全量重写）。
    if _dirty_zip(src) is False:
        d_on = _online_dirty()
        if d_on is False:
            log('恢复源与线上均为原厂态，无需还原（幂等，未改动任何文件）')
            return 0
        log('恢复源已是原厂态，但线上仍带注入痕迹，触发一次整站还原')
        if DRY:
            log('（dry-run，未改动线上）')
            return 0
        trigger()
        return _verify_restored()

    # ① 同代干净快照直接用（跨代/缺失/带后缀一律不认，见 _snap_valid）
    if os.path.abspath(src) == os.path.abspath(REST) and _snap_valid(verbose=True):
        log('使用同代原厂快照：%s' % SNAP)
        if DRY:
            log('（dry-run，未改动线上）')
            return 0
        tmp = REST + '.oesnew'
        shutil.copyfile(SNAP, tmp)
        os.chmod(tmp, 0o644)
        try:
            shutil.chown(tmp, 'root', 'root')
        except Exception:
            pass
        shutil.move(tmp, REST)
        log('恢复源已换回原厂 zip：%s' % REST)
        trigger()
        return _verify_restored()

    # ② 反向剥离（与 prep 共用同一套切片规则）
    log('无同代快照，改走反向剥离')
    work = os.path.join(_pick_stage(), 'restore-work')
    ok, _hits = _strip_to_dir(src, work)
    if not ok:
        shutil.rmtree(work, ignore_errors=True)
        log('!! 还原校验失败，放弃上线（线上保持原样）')
        return 1
    if DRY:
        log('（dry-run，未改动线上）')
        shutil.rmtree(work, ignore_errors=True)
        return 0

    tmp = REST + '.oesnew'
    _pack_dir(work, tmp)
    os.chmod(tmp, 0o644)
    try:
        shutil.chown(tmp, 'root', 'root')
    except Exception:
        pass
    # 剥离产物就是"当前系统这一代"的原厂前端，顺手立为新基线，
    # 这样下次 restore 能直接走快照路径而不是再剥一遍。
    try:
        _adopt(tmp, '卸载时反向剥离得到，立为当前代基线')
    except Exception as e:
        log('建立基线失败（不影响本次还原）：%r' % e)
    shutil.move(tmp, REST)
    shutil.rmtree(work, ignore_errors=True)
    log('恢复源已换回原厂内容：%s' % REST)
    trigger()
    return _verify_restored()


def _verify_restored(timeout=None):
    if timeout is None:
        try:
            timeout = int(os.environ.get('OES_VERIFY_WAIT', '90'))
        except Exception:
            timeout = 90
    t0 = time.time()
    files = 0
    # 注意：这里必须校验**线上 WWW**，不是 STAGE。
    # restore 路径不做 stage_copy()，STAGE 可能不存在（旧代码在这里会 FileNotFoundError）；
    # 更糟的是 STAGE 若恰好残留着安装期的副本，校验的就成了过期副本、结论失真。
    live = assets(WWW)

    def _left():
        try:
            return [n for n in os.listdir(live) if SUF_RE.search(n)]
        except Exception:
            return []

    while time.time() - t0 < timeout:
        files = sum(len(fs) for _r, _d, fs in os.walk(WWW))
        left = _left()
        if files >= 1400 and not left:
            break
        time.sleep(3)
    left = _left()
    log('还原完成：文件=%d 带后缀=%d' % (files, len(left)))
    bad = 0
    for p in glob.glob(os.path.join(live, '*.js')):
        s = read(p)
        if 'OesBarRing' in s or 'OesVpuTab' in s or 'OesVpuBase' in s:
            bad += 1
    log('校验：注入符号残留文件=%d 带后缀文件=%d' % (bad, len(left)))
    return 0 if (files >= 1400 and not left and bad == 0) else 1


# ============================ 延迟上线：安装期只备料，开机期再铺设 ============================
def _write_flag():
    d = os.path.dirname(FLAG)
    try:
        if d and not os.path.isdir(d):
            os.makedirs(d)
    except Exception:
        pass
    try:
        with io.open(FLAG, 'w', encoding='utf-8') as f:
            f.write('%s deferred-apply\n' % time.strftime('%F %T'))
    except Exception as e:
        log('!! 写待办标记失败（%s）：下次开机不会自动补齐' % e)


def _rm_flag():
    try:
        os.unlink(FLAG)
    except Exception:
        pass


def _zip_entry_md5(zf, name, bufsz=1 << 20):
    h = hashlib.md5()
    with zf.open(name) as f:
        while True:
            b = f.read(bufsz)
            if not b:
                break
            h.update(b)
    return h.hexdigest()


def _live_is_restore():
    """线上 www 是否已经是恢复源（REST）描述的那一份内容。

    判据只有两条，够用且不易误判：
      ① index.html 与 zip 内同名条目逐字节相同（守护还原后必然如此）；
      ② zip 内所有 assets/index-*<SUF>.js 在线上都实际存在。
    注意不能用「zip 文件字节」来比：install_zip() 每次重新打包，条目时间戳会变，
    但内容一致，用文件字节比会对不上，导致每次开机都白铺一遍。
    """
    try:
        zf = zipfile.ZipFile(REST)
    except Exception as e:
        log('boot：恢复源不可读（%s）' % e)
        return False
    try:
        names = zf.namelist()
        if 'index.html' not in names:
            log('boot：恢复源内没有 index.html，判定为不一致')
            return False
        live_idx = os.path.join(WWW, 'index.html')
        if not os.path.isfile(live_idx):
            return False
        if _md5(live_idx) != _zip_entry_md5(zf, 'index.html'):
            return False
        mains = [n for n in names
                 if n.startswith('assets/index-') and n.endswith(SUF + '.js')]
        if not mains:
            # 恢复源本身是原厂包 ⇒ 没有「注入完毕」这回事，交给正常流程
            return False
        return all(os.path.isfile(os.path.join(WWW, n)) for n in mains)
    finally:
        try:
            zf.close()
        except Exception:
            pass


def _extract_rest():
    """把恢复源直接铺到线上 www（调用方必须保证 trim_nginx 尚未启动）。"""
    root = os.path.abspath(WWW)
    zf = zipfile.ZipFile(REST)
    n = 0
    try:
        for info in zf.infolist():
            fn = info.filename
            if not fn or fn.endswith('/'):
                continue
            dst = os.path.abspath(os.path.join(root, fn))
            if not dst.startswith(root + os.sep):
                log('!! 跳过可疑条目（越界）：%s' % fn)
                continue
            d = os.path.dirname(dst)
            if d and not os.path.isdir(d):
                os.makedirs(d)
            with zf.open(info) as src, open(dst, 'wb') as out:
                shutil.copyfileobj(src, out, 1 << 20)
            try:
                mode = (info.external_attr >> 16) & 0o7777
                if mode:
                    os.chmod(dst, mode)
            except Exception:
                pass
            n += 1
    finally:
        try:
            zf.close()
        except Exception:
            pass
    log('boot：已从恢复源铺设 %d 个文件到 %s' % (n, WWW))
    return n


def boot():
    """开机补齐（oes-www-boot.service，Before=trim_nginx.service）。

    没有待办标记 ⇒ 立刻返回 0（日常开机零开销、绝不碰 www）。
    有标记：线上已达目标就只清标记；没达就用恢复源铺一遍。
    此刻 nginx 还没起来，所以不存在「写脏被自毁」的问题，用户也看不到中断。
    """
    if not os.path.exists(FLAG):
        return 0
    if not os.path.isfile(REST):
        log('boot：有标记但恢复源缺失，保留标记等下次开机')
        return 1
    if not os.path.isdir(assets(WWW)):
        log('boot：%s 不是飞牛 www 目录，丢弃标记' % WWW)
        _rm_flag()
        return 1
    if _live_is_restore():
        log('boot：线上已是目标状态（守护已按恢复源还原）⇒ 零写入，仅清标记')
        _rm_flag()
        return 0
    log('boot：线上未达目标状态 ⇒ 在 trim_nginx 启动前铺设（无中断）')
    try:
        _extract_rest()
    except Exception as e:
        log('!! boot 铺设失败：%s' % e)
        return 1
    try:
        purge_stale()
    except Exception as e:
        log('!! boot 清理上一代前端失败（不影响）：%s' % e)
    files = sum(len(fs) for _r, _d, fs in os.walk(WWW))
    ok = files >= 1400 and _live_is_restore()
    log('boot 校验：文件=%d 与恢复源一致=%s' % (files, '是' if ok else '否'))
    if ok:
        _rm_flag()
        return 0
    return 1


if __name__ == '__main__':
    cmd = sys.argv[1] if len(sys.argv) > 1 else 'apply'
    try:
        sys.exit({'apply': apply, 'prep': prep, 'status': status,
                  'revert': revert, 'restore': restore,
                  'boot': boot}.get(cmd, status)())
    except SystemExit:
        raise
    except BaseException:
        # 异常以前只打到 stdout，安装日志里只剩一句 rc=1，排不出原因（设备2 教训）
        log('!! 失败：\n' + traceback.format_exc())
        sys.exit(1)

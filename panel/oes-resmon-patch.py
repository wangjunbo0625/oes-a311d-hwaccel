#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""把 VPU 注入飞牛「资源管理」（/usr/trim/www/assets/ResourceMonitor-*.js）
   v5.9.27 方案：GPU 卡片占用环左右对半（左 GPU / 右 VPU）+ 新增 VPU 页签；不新增卡片。
用法：
  oes-resmon-patch.py apply    注入（幂等）
  oes-resmon-patch.py restore  从备份恢复
  oes-resmon-patch.py status   查看状态
说明：飞牛系统更新会重写 /usr/trim/www，更新后重装本应用包即可自动重新注入。
"""
import glob, io, os, shutil, sys

WWW = '/usr/trim/www'
BASE = '/usr/local/oes-hwaccel/panel'
BACKUP = os.path.join(BASE, 'backup')
INJ = os.path.join(BASE, 'oes_vpu_inject.js')
MARK = 'OES VPU 注入段'

# 注入锚点（飞牛 1.2.1011 版本资源管理 chunk 中稳定存在的代码片段）
A_INSERT = ';k();var Y=({children:e,className:t})'
A_RING = '(0,R.jsx)(Kn,{percent:ee(t.gpu)})'
A_TAB = ',r},[t,n,e])'

RING_NEW = '(0,R.jsx)(OesGpuVpuRing,{percent:ee(t.gpu)})'
TAB_PUSH = ',r.push({key:`VPU`,title:`VPU`,component:(0,R.jsx)(OesVpuTab,{})}),r},[t,n,e])'


def chunk_files():
    return sorted(glob.glob(os.path.join(WWW, 'assets', 'ResourceMonitor-*.js')))


def log(m):
    print('[resmon-patch] ' + m)


def apply():
    files = chunk_files()
    if not files:
        log('未找到 ResourceMonitor chunk，跳过（可能非飞牛系统或版本差异）')
        return 0
    if not os.path.exists(INJ):
        log('缺少注入脚本 %s' % INJ)
        return 1
    inj = io.open(INJ, encoding='utf-8').read()
    ok = 0
    for f in files:
        s = io.open(f, encoding='utf-8').read()
        if MARK in s:
            log('已注入过：%s' % os.path.basename(f))
            ok += 1
            continue
        if A_INSERT not in s or A_RING not in s or A_TAB not in s:
            log('锚点不匹配，跳过：%s（版本差异，需人工核对）' % os.path.basename(f))
            continue
        os.makedirs(BACKUP, exist_ok=True)
        bak = os.path.join(BACKUP, os.path.basename(f) + '.orig')
        if not os.path.exists(bak):
            shutil.copy2(f, bak)
        s2 = s.replace(A_INSERT, ';' + inj + '\nk();var Y=({children:e,className:t})', 1)
        s2 = s2.replace(A_RING, RING_NEW, 1)
        s2 = s2.replace(A_TAB, TAB_PUSH, 1)
        io.open(f, 'w', encoding='utf-8', newline='').write(s2)
        os.chmod(f, 0o644)
        try:
            shutil.chown(f, 'root', 'root')
        except Exception:
            pass
        log('已注入：%s' % os.path.basename(f))
        ok += 1
    return 0 if ok else 1


def restore():
    if not os.path.isdir(BACKUP):
        log('无备份目录，跳过')
        return 0
    n = 0
    for bak in glob.glob(os.path.join(BACKUP, 'ResourceMonitor-*.js.orig')):
        name = os.path.basename(bak)[:-5]
        dst = os.path.join(WWW, 'assets', name)
        shutil.copy2(bak, dst)
        os.chmod(dst, 0o644)
        try:
            shutil.chown(dst, 'root', 'root')
        except Exception:
            pass
        log('已恢复：%s' % name)
        n += 1
    if not n:
        log('没有可恢复的备份')
    return 0


def reapply():
    restore()
    return apply()


def status():
    for f in chunk_files():
        s = io.open(f, encoding='utf-8').read()
        ring = 'OesGpuVpuRing,{percent:ee(t.gpu)}' in s
        tab = 'OesVpuTab,{}' in s
        log('%s  注入=%s  对半环=%s  VPU页签=%s  大小=%d'
            % (os.path.basename(f), '是' if MARK in s else '否',
               '是' if ring else '否', '是' if tab else '否', len(s)))
    return 0


if __name__ == '__main__':
    cmd = sys.argv[1] if len(sys.argv) > 1 else 'apply'
    sys.exit({'apply': apply, 'restore': restore, 'reapply': reapply, 'status': status}.get(cmd, status)())

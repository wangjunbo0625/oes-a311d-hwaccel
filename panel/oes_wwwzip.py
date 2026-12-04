#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""从 /usr/trim/www 重建 www.zip（stored 无压缩，与原包一致），
其中 assets/ResourceMonitor-*.js 换成打过 VPU 补丁的版本（/tmp/oesdeploy/rm_patched.js）。
适配任意 chunk 文件名（飞牛升级后 hash 会变）。"""
import glob, os, sys, zipfile, time

SRC = '/usr/trim/www'
DSTDIR = '/vol1/1000/OES/backup-www'
DST = DSTDIR + '/www_new.zip'
PATCHED = '/tmp/oesdeploy/rm_patched.js'

patch_files = [os.path.basename(p) for p in glob.glob(os.path.join(SRC, 'assets', 'ResourceMonitor-*.js'))]
if not patch_files:
    print('WARN: www 下没有 ResourceMonitor chunk，将整体原样打包')
if not os.path.isfile(PATCHED):
    print('ERROR: patched js missing:', PATCHED)
    sys.exit(1)

patched = open(PATCHED, 'rb').read()
print('patched js size=%d, chunks=%s' % (len(patched), patch_files))

os.makedirs(DSTDIR, exist_ok=True)
n_files = n_dirs = n_skip = 0
replaced = False
try:
    with zipfile.ZipFile(DST, 'w', zipfile.ZIP_STORED, allowZip64=True) as z:
        for root, dirs, files in os.walk(SRC):
            rel = os.path.relpath(root, SRC)
            rel = '' if rel == '.' else rel
            for d in dirs:
                arc = (rel + '/' + d).lstrip('/') + '/'
                zi = zipfile.ZipInfo(arc, time.localtime(os.stat(os.path.join(root, d)).st_mtime)[:6])
                zi.external_attr = (0o40755 << 16) | 0x10
                z.writestr(zi, b'')
                n_dirs += 1
            for f in files:
                p = os.path.join(root, f)
                arc = (rel + '/' + f).lstrip('/')
                if not os.path.exists(p):  # 悬空符号链接/缺失文件
                    print('SKIP (missing):', arc)
                    n_skip += 1
                    continue
                try:
                    if rel == 'assets' and f in patch_files:
                        data = patched
                        replaced = True
                    else:
                        with open(p, 'rb') as fp:
                            data = fp.read()
                    zi = zipfile.ZipInfo(arc, time.localtime(os.stat(p).st_mtime)[:6])
                except OSError as e:  # 极小概率：列举后被并发删除/替换
                    print('SKIP (io):', arc, e)
                    n_skip += 1
                    continue
                zi.external_attr = 0o100644 << 16
                z.writestr(zi, data)
                n_files += 1
except Exception as e:
    print('ERROR while writing zip:', e)
    sys.exit(2)

print('zip written: %d files, %d dirs, skipped=%d, %d bytes, replaced_patch=%s'
      % (n_files, n_dirs, n_skip, os.path.getsize(DST), replaced))
sys.exit(0 if replaced or not patch_files else 3)

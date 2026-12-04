#!/bin/bash
# fpk 打包器（参数化版本，可在任意目录执行）
#
# 用法：
#   BASE=/path/to/payload OUT=/path/to/output bash packaging/pack.sh
#   DRY=1 BASE=... bash packaging/pack.sh        # 只做只读校验
#
# 载荷目录（BASE）必须包含：
#   manifest  cmd/install_callback  cmd/uninstall_callback  app/  config
#   ICON.PNG  ICON_256.PNG（图标可缺，缺则自动跳过并在 fpk 里留警告）
#
# 说明：fpk 本质是 **gzip 压缩的 tar**，裸 tar 会被应用中心拒（错误码 10111）。
set -u

HERE="$(cd "$(dirname "$0")" && pwd)"
BASE="${BASE:-$(cd "$HERE/.." && pwd)/payload}"
OUT="${OUT:-$(cd "$BASE/.." && pwd)}"
STEM="${OES_STEM:-OES∕P-hwaccel}"

[ -f "$BASE/manifest" ] || { echo "!! 缺 $BASE/manifest"; exit 1; }
cd "$BASE" || exit 1

VER=$(sed -n '1p' manifest | sed -n 's/^version="\([^"]*\)"$/\1/p')
[ -n "$VER" ] || { echo "!! manifest 第 1 行读不到 version=\"x.y.z\""; exit 1; }
echo "版本: $VER"

case "$STEM" in
  ''|*/*|*\\*|*:*|*' ') echo "!! stem 含非法字符（不能有 / \\ : 或空格）：[$STEM]"; exit 1 ;;
esac

# ---------- manifest 硬校验 ----------
# 这些规则来自实际踩坑：应用中心详情页解析器不认跨行 desc；desc 超 2116B 会被截断；
# appname 是升级链主键，改了就变成"另一个应用"，老版本永远不会被判定为可升级。
python3 - "$VER" <<'PY' || exit 1
import sys
ver = sys.argv[1]
raw = open('manifest', 'rb').read()
lines = raw.split(b'\n')
assert 10 <= raw.count(b'\n') <= 40, 'manifest 行数异常: %d' % raw.count(b'\n')
assert lines[0] == ('version="%s"' % ver).encode(), 'version 行不符: %s' % lines[0]
kv = {}
for L in lines:
    s = L.decode('utf-8')
    if '="' in s:
        kv[s.split('="', 1)[0]] = s
for need in ('appname', 'display_name', 'desc', 'changelog', 'arch', 'os_min_version'):
    assert need in kv, 'manifest 缺字段: %s' % need
assert b'\n' not in lines[2], 'desc 内含换行（详情页解析器不支持跨行，介绍会整段消失）'
assert len(lines[2]) + 1 <= 2116, 'desc 超长 %d B（上限 2116）' % (len(lines[2]) + 1)
print('manifest OK  行=%d  desc=%dB  appname=%s'
      % (len(lines) - 1, len(lines[2]) + 1, kv['appname']))
PY

# 脚本体检
for s in cmd/install_callback cmd/uninstall_callback; do
  [ -f "$s" ] && { bash -n "$s" || { echo "!! $s 语法错误"; exit 1; }; }
done
echo "回调语法 OK"

if [ "${DRY:-0}" = "1" ]; then
  echo "[DRY] 将产出: $OUT/${STEM}.v${VER}.fpk"
  exit 0
fi

# ---------- 打 app.tgz ----------
[ -d app ] || { echo "!! 缺 app/ 目录"; exit 1; }
rm -f app.tgz.new
tar czf app.tgz.new -C app . || { echo "!! app.tgz 打包失败"; exit 1; }
mv -f app.tgz.new app.tgz && chmod 0644 app.tgz
echo "app.tgz 条目=$(tar tzf app.tgz | wc -l)  大小=$(stat -c%s app.tgz)"

# ---------- 打 fpk ----------
F="$OUT/${STEM}.v${VER}.fpk"
ITEMS="manifest cmd config app.tgz"
for i in ICON.PNG ICON_256.PNG; do [ -f "$i" ] && ITEMS="$ITEMS $i"; done
[ -f ICON.PNG ] || echo "  注意：缺 ICON.PNG，安装后应用中心可能显示默认图标"

rm -f "$F"
tar --numeric-owner -czf "$F" $ITEMS || { echo "!! fpk 打包失败"; exit 1; }
chmod 0644 "$F"
echo "---"
echo "产物: $F"
stat -c 'size=%s' "$F"
md5sum "$F"
echo "条目=$(tar tzf "$F" | wc -l)"
tar xzOf "$F" manifest | grep -o 'version="[^"]*"' | head -1

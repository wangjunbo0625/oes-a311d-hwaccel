#!/bin/bash
# 幂等守护：确保 mediasrv.conf 的 gpu.enable=false（trim-media 启动会回写成 true）
CONF=/usr/trim/etc/mediasrv.conf
[ -f "$CONF" ] || exit 0
grep -q '"enable":false' "$CONF" && exit 0
cp "$CONF" "$CONF.bak-guard" 2>/dev/null
sed -i 's/"enable":true/"enable":false/' "$CONF"
logger -t oes-conf-guard "mediasrv.conf gpu.enable reset to false"

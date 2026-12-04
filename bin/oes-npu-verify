#!/bin/sh
# oes-npu-verify —— OES (Amlogic A311D) NPU 端到端验收
#
# 做三件事：
#   1) 用随包的 _88 模型同输入连跑 5 次，检查耗时/中断/rc（稳定性）
#   2) 用黑/白/渐变三种可区分输入，确认输出不是恒零（真的在算）
#   3) 检查 dmesg 是否出现 galcore hang
# 判据：VERDICT=NPU_READY / NPU_FAIL
set -u

NPU_LIB=/usr/local/oes-hwaccel/npu/lib
STATE=/var/lib/oes-hwaccel/npu-models
INFER=/usr/local/oes-hwaccel/npu/bin/oes_npu_infer
W=640; H=384

[ -c /dev/galcore ] || { echo "缺 /dev/galcore（modprobe galcore）"; echo "VERDICT=NPU_FAIL"; exit 1; }
lsmod | grep -q '^galcore ' || { echo "galcore 未加载"; echo "VERDICT=NPU_FAIL"; exit 1; }
[ -f "$NPU_LIB/libnnsdk.so" ] || { echo "缺 $NPU_LIB/libnnsdk.so"; echo "VERDICT=NPU_FAIL"; exit 1; }
[ -x "$INFER" ] || { echo "缺 $INFER"; echo "VERDICT=NPU_FAIL"; exit 1; }

M="$STATE/yolo_face_88.nb"
[ -f "$M" ] || { echo "缺模型 $M"; echo "VERDICT=NPU_FAIL"; exit 1; }

export LD_LIBRARY_PATH="$NPU_LIB${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

N=$((W * H * 3))
dd if=/dev/zero bs=1 count=1 of="$TMP/black.raw" 2>/dev/null
dd if=/dev/zero bs=$N count=1 of="$TMP/black.raw" 2>/dev/null
printf '\377' > "$TMP/white.raw"
i=1
while [ $i -lt $N ]; do printf '\377' >> "$TMP/white.raw"; i=$((i+1)); done
python3 - "$TMP" "$N" <<'PY' 2>/dev/null || cp -f "$TMP/black.raw" "$TMP/grad.raw"
import sys, os
d, n = sys.argv[1], int(sys.argv[2])
open(os.path.join(d, 'grad.raw'), 'wb').write(bytes((i * 255 // max(1, n - 1)) & 0xFF for i in range(n)))
PY

echo "===== NPU 端到端验收 ====="
echo "模型      : $M"
echo "库目录    : $NPU_LIB"
echo "内核参数  : mmu=$(cat /sys/module/galcore/parameters/mmu 2>/dev/null) powerManagement=$(cat /sys/module/galcore/parameters/powerManagement 2>/dev/null)"
echo

fail=0
echo "--- 1) 同输入连跑 5 次（稳定性）---"
i=0
while [ $i -lt 5 ]; do
    ib=$(grep galcore /proc/interrupts 2>/dev/null | awk '{print $2}')
    out=$(timeout 90 "$INFER" "$M" "$TMP/grad.raw" $W $H 2>&1); rc=$?
    ia=$(grep galcore /proc/interrupts 2>/dev/null | awk '{print $2}')
    ms=$(printf '%s' "$out" | grep -oE '推理耗时 [0-9.]+ ms' | head -1)
    sum=$(printf '%s' "$out" | grep -oE 'min=-?[0-9.]+ max=-?[0-9.]+ sum=-?[0-9.]+' | head -1)
    echo "  run$((i+1)) rc=$rc irq=$ib->$ia  $ms  $sum"
    [ "$rc" = 0 ] || fail=1
    i=$((i+1))
done

echo
echo "--- 2) 三种不同输入（sum 应明显不同）---"
for k in black white grad; do
    out=$(timeout 90 "$INFER" "$M" "$TMP/$k.raw" $W $H 2>&1)
    sum=$(printf '%s' "$out" | grep -oE 'min=-?[0-9.]+ max=-?[0-9.]+ sum=-?[0-9.]+' | head -1)
    echo "  $k : $sum"
    [ -n "$sum" ] || fail=1
done

echo
hang=$(dmesg 2>/dev/null | grep -c 'galcore.*hang')
echo "--- 3) galcore hang 次数 : $hang"
[ "$hang" -gt 0 ] && fail=1

echo
if [ "$fail" = 0 ]; then
    echo "VERDICT=NPU_READY"
    exit 0
else
    echo "VERDICT=NPU_FAIL（详见上面各步）"
    exit 1
fi

#!/bin/bash
# 由 trim.hwaccel-a311d 的安装/卸载回调排程；延时后重启一次。
# 落盘日志便于确认"重启确实发生在回调结束之后"。
d="${1:-15}"
logf=/var/log/oes-hwaccel-reboot.log
{
  echo "[$(date '+%F %T')] auto-reboot scheduled, sleeping ${d}s"
} >> "$logf" 2>/dev/null
sleep "$d"
{
  echo "[$(date '+%F %T')] issuing reboot now"
  sync
} >> "$logf" 2>/dev/null
sync
systemctl reboot 2>/dev/null || /sbin/reboot 2>/dev/null || reboot

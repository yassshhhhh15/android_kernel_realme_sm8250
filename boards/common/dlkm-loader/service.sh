#!/system/bin/sh
case "$(uname -r)" in
  6.18.*) ;;
  *) exit 0 ;;
esac

LOGTAG="sm8250_618_dlkm"

stop vendor.qrtr-ns 2>/dev/null || true

tries=0
while [ "$tries" -lt 25 ]; do
  [ -e /dev/adsprpc-smd ] && [ -e /dev/sdsprpc-smd ] && [ -e /dev/sensors ] && break
  tries=$((tries + 1))
  sleep 1
done

for dev in /dev/sensors /dev/adsprpc-smd /dev/adsprpc-smd-secure /dev/sdsprpc-smd /dev/sdsprpc-smd-secure; do
  [ -e "$dev" ] || continue
  restorecon "$dev" 2>/dev/null || true
done

mkdir -p /data/vendor/sensors/scripts
chmod 0755 /data/vendor/sensors/scripts
if [ -d /vendor/etc/sensors/scripts ]; then
  for script in /vendor/etc/sensors/scripts/*; do
    [ -f "$script" ] || continue
    cp -f "$script" /data/vendor/sensors/scripts/
  done
  chmod 0660 /data/vendor/sensors/scripts/* 2>/dev/null || true
fi

setprop persist.vendor.sensors.allow_non_default_discovery true
for svc in vendor.sensors vendor.sensors-hal-2-0-multihal; do
  st="$(getprop "init.svc.$svc")"
  if [ "$st" = "stopped" ]; then
    setprop ctl.start "$svc"
  fi
done

# Optional KSU-only fallback if another KSU module spoofed vbmeta.device_state
# to locked before fps_hal finished Goodix calibration; core kernel CONFIG_CMDLINE
# already provides androidboot.vbmeta.device_state=unlocked natively.
RP="/data/adb/ksu/bin/resetprop"
if [ -x "$RP" ] && grep -q "androidboot.verifiedbootstate=orange" /proc/cmdline 2>/dev/null; then
  bc_wait=0
  while [ "$bc_wait" -lt 30 ]; do
    [ "$(getprop sys.boot_completed)" = "1" ] && break
    bc_wait=$((bc_wait + 1))
    sleep 1
  done
  sleep 2
  if [ "$(getprop vendor.fingerprint.cali)" != "1" ]; then
    orig_vs="$(getprop ro.boot.vbmeta.device_state)"
    "$RP" ro.boot.vbmeta.device_state unlocked 2>/dev/null || true
    stop fps_hal 2>/dev/null || true
    sleep 1
    start fps_hal 2>/dev/null || true
    w=0
    while [ "$w" -lt 8 ]; do
      [ "$(getprop vendor.fingerprint.cali)" = "1" ] && break
      w=$((w + 1))
      sleep 1
    done
    [ -n "$orig_vs" ] && "$RP" ro.boot.vbmeta.device_state "$orig_vs" 2>/dev/null || true
    log -t "$LOGTAG" "fp cali bootstrap done: cali=$(getprop vendor.fingerprint.cali) vbmeta=$(getprop ro.boot.vbmeta.device_state)"
  fi
fi

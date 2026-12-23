#!/system/bin/sh
case "$(uname -r)" in
  6.18.*) ;;
  *) exit 0 ;;
esac

MODDIR="${0%/*}"
LOGTAG="sm8250_618_dlkm"

load_mod() {
  ko="$1"
  modname="$2"
  [ -f "$ko" ] || return 0
  if [ -d "/sys/module/$modname" ]; then
    log -t "$LOGTAG" "$modname already loaded"
    return 0
  fi
  if err=$(insmod "$ko" 2>&1); then
    log -t "$LOGTAG" "loaded $ko"
  else
    log -p e -t "$LOGTAG" "failed to load $ko: $err"
  fi
}

load_mod "$MODDIR/modules/msm-vidc.ko" "msm_vidc"
load_mod "$MODDIR/modules/camera.ko" "camera"

for dev in /dev/video* /dev/media* /dev/v4l-subdev*; do
  [ -e "$dev" ] || continue
  restorecon "$dev" 2>/dev/null || true
done

if [ -e /dev/goodix_fp ]; then
  chown system:system /dev/goodix_fp 2>/dev/null || true
  chmod 0660 /dev/goodix_fp 2>/dev/null || true
  restorecon /dev/goodix_fp 2>/dev/null || true
fi
if [ -e /dev/oplus_display ]; then
  chown system:system /dev/oplus_display 2>/dev/null || true
  chmod 0666 /dev/oplus_display 2>/dev/null || true
  restorecon /dev/oplus_display 2>/dev/null || true
fi
if [ -d /sys/kernel/oplus_display ]; then
  chown -R system:system /sys/kernel/oplus_display 2>/dev/null || true
  chmod 0664 /sys/kernel/oplus_display/* 2>/dev/null || true
  restorecon -R /sys/kernel/oplus_display 2>/dev/null || true
fi

RP=""
for p in /system/bin/resetprop /data/adb/ksu/bin/resetprop; do
  [ -x "$p" ] && RP="$p" && break
done
if [ -n "$RP" ] && grep -q "androidboot.verifiedbootstate=orange" /proc/cmdline 2>/dev/null; then
  "$RP" ro.boot.vbmeta.device_state unlocked 2>/dev/null || true
  log -t "$LOGTAG" "set ro.boot.vbmeta.device_state=unlocked for Goodix cali init"
fi

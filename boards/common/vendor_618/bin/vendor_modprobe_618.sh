#!/vendor/bin/sh
# Strictly gate Linux 6.18 module loading; safe no-op on 5.15 / 4.19.
read -r linux label release rest < /proc/version || exit 1
case "$linux $label $release" in
    'Linux version 6.18.'*)
        exec /vendor/bin/modprobe "$@"
        ;;
esac
exit 0

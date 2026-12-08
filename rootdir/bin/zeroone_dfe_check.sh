#!/system/bin/sh
#
# Picks the fstab that init.target.rc's "mount_all --late" uses for /data.
#
# Recovery's "Format data & change encryption" writes /metadata/zeroone/dfe
# after formatting /data. When it is there, and the ROM ships the unencrypted
# variant of the fstab ("<fstab>.dfe"), point ro.zeroone.data_fstab at it.
# Otherwise do nothing: init falls back to the default (encrypted) fstab.
#
# $1: default fstab, e.g. /vendor/etc/fstab.qcom

fstab="$1"

if [ -n "$fstab" ] && [ -f /metadata/zeroone/dfe ] && [ -f "$fstab.dfe" ]; then
    setprop ro.zeroone.data_fstab "$fstab.dfe"
fi

exit 0

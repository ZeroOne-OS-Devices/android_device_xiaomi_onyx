#!/system/bin/sh
#
# Picks the fstab that init.target.rc's "mount_all --late" uses for /data.
#
# Recovery's "Format data & change encryption" writes /metadata/zeroone/dfe
# after formatting /data. When it is there, and the ROM ships the unencrypted
# variant of the fstab ("<fstab>.dfe"), point ro.zeroone.data_fstab at it.
# Otherwise do nothing: init falls back to the default (encrypted) fstab.
#
# A system update keeps part of itself in a file on /data, and maps its blocks
# while /data is mounted. That needs /data to be on device-mapper, which it is
# with encryption (dm-default-key). Without it the same is done with a device
# that passes everything on unchanged (dm-linear, "<fstab>.dfe.dm"). Nothing is
# written: /data can be mounted with and without it. If it can't be made, /data
# is mounted directly, and only updates while Android runs do not work.
#
# $1: default fstab, e.g. /vendor/etc/fstab.qcom

fstab="$1"
userdata=/dev/block/by-name/userdata
# The name fs_mgr uses for the same purpose
wrapper=userdata-wrapper

wrap_userdata() {
    [ -f "$fstab.dfe.dm" ] || return 1
    sectors=$(blockdev --getsz $userdata)
    case "$sectors" in
        ""|0|*[!0-9]*) return 1 ;;
    esac
    dmctl create $wrapper linear 0 "$sectors" $userdata 0 && return 0
    # Never leave a half-made one behind
    dmctl delete $wrapper
    return 1
}

if [ -n "$fstab" ] && [ -f /metadata/zeroone/dfe ] && [ -f "$fstab.dfe" ]; then
    if wrap_userdata; then
        setprop ro.zeroone.data_fstab "$fstab.dfe.dm"
    else
        setprop ro.zeroone.data_fstab "$fstab.dfe"
    fi
fi

exit 0

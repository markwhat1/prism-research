#!/bin/sh
# ILCE-6400 FW 2.00 (8.2.6.0) SD worker of the standalone and the joint form, started
# by mlv2_sd_boot_hook.so through /etc/ld.so.preload. The joint hook acts only in
# /setting/a6400_usb_debugd.elf; the standalone one (built with
# MLV2_TARGET_ILCE6400_STANDALONE) also in /usr/bin/im.elf. The package builder pins the
# archive digest with "set -- <digest>" right after this header
# (tools/research/package_mlv2_sd.py convention).
#
# Persistent state (spec markwhat1/a6400-wifi#65, decision 5). The worker's only
# /setting writes are mlv2_sd_strikes, mlv2_sd_boot.log and their .tmp
# replacements. mlv2_sd_strikes holds one decimal integer and a newline: starts
# that passed the strike check and have not yet stayed up the clear interval.
# At 2 the worker stops before guard install, so an unattended restart loop
# ends after two tries. Recovery after a strike stop is a supervised reset of
# that file (write 0) once the cause is fixed; removing and reinserting the
# card does not reset strikes. mlv2_sd_boot.log gets one "<boot id> <OUTCOME>"
# line per event and, unlike the receipt in /tmp_bt, survives cleanup and a
# battery pull.
set -eu
[ "$#" -eq 1 ] || exit 2
digest=$1
bb=/bin/busybox
stage=/tmp_bt/mlv2
mods=/tmp_bt/mods
reader=/setting/mlv2_card_read.elf
setting=/setting
proc=/proc
card_dev=/dev/mmca1
guard=./guard
clear_secs=60
host=0
# Host mode is for tests/mlv2_sd_boot_harness.py only: the hook starts this
# worker with PATH alone in its environment. Every path above and the clear
# interval then come from MLV2_SD_HOST_*, and the worker refuses to start,
# before any external command, unless all of them are set.
case "${MLV2_SD_HOST:-}" in
    '') ;;
    1)
        host=1
        bb=${MLV2_SD_HOST_BUSYBOX:?host mode needs MLV2_SD_HOST_BUSYBOX}
        stage=${MLV2_SD_HOST_STAGE:?host mode needs MLV2_SD_HOST_STAGE}
        mods=${MLV2_SD_HOST_MODS:?host mode needs MLV2_SD_HOST_MODS}
        reader=${MLV2_SD_HOST_READER:?host mode needs MLV2_SD_HOST_READER}
        setting=${MLV2_SD_HOST_SETTING:?host mode needs MLV2_SD_HOST_SETTING}
        proc=${MLV2_SD_HOST_PROC:?host mode needs MLV2_SD_HOST_PROC}
        card_dev=${MLV2_SD_HOST_CARD_DEV:?host mode needs MLV2_SD_HOST_CARD_DEV}
        guard=${MLV2_SD_HOST_GUARD:?host mode needs MLV2_SD_HOST_GUARD}
        clear_secs=${MLV2_SD_HOST_CLEAR_SECS:?host mode needs MLV2_SD_HOST_CLEAR_SECS}
        case "$clear_secs" in *[!0-9]*) exit 2 ;; esac
        ;;
    *) exit 2 ;;
esac
strikes_file=$setting/mlv2_sd_strikes
boot_log=$setting/mlv2_sd_boot.log
# Boot id for the log: the first 8 characters of the kernel's boot_id, else
# /proc/uptime's first field.
boot_id=$("$bb" cut -c1-8 "$proc/sys/kernel/random/boot_id" 2>/dev/null) || boot_id=""
if [ -z "$boot_id" ]; then
    boot_id=$("$bb" cut -d' ' -f1 "$proc/uptime" 2>/dev/null) || boot_id=""
fi
[ -n "$boot_id" ] || boot_id=unknown
if "$bb" timeout 1 "$bb" true >/dev/null 2>&1; then
    run_tmo() { "$bb" timeout 8 "$@"; }
elif "$bb" timeout -t 1 "$bb" true >/dev/null 2>&1; then
    run_tmo() { "$bb" timeout -t 8 "$@"; }
else
    run_tmo() { "$@"; }
fi
verify_tar() {
    case "$digest" in
        [0-9a-f]*)
            if [ "${#digest}" -eq 64 ]; then
                actual=$("$bb" sha256sum card.tar 2>/dev/null | "$bb" cut -d' ' -f1) || return 1
            elif [ "${#digest}" -eq 40 ]; then
                actual=$("$bb" sha1sum card.tar 2>/dev/null | "$bb" cut -d' ' -f1) || return 1
            else
                return 1
            fi
            [ "$actual" = "$digest" ]
            ;;
        *) return 1 ;;
    esac
}
# Appends "<boot id> <OUTCOME>" to the boot log. Before an append would take the
# log past 8 KiB it keeps the newest 4 KiB of complete lines: the last 4097 bytes
# less their first line, which is either partial or, when the cut falls on a
# line boundary, only the newline that ends the older line. A failed log write
# never stops the worker.
sd_log() {
    log_line="$boot_id $1"
    if [ -e "$boot_log" ]; then
        log_size=$("$bb" wc -c < "$boot_log" 2>/dev/null) || log_size=""
        log_size=${log_size##* }
        case "$log_size" in '' | *[!0-9]*) log_size=0 ;; esac
        if [ $((log_size + ${#log_line} + 1)) -gt 8192 ]; then
            if ! { "$bb" tail -c 4097 "$boot_log" | "$bb" sed 1d > "$boot_log.tmp"; } ||
                ! [ -s "$boot_log.tmp" ] || ! "$bb" mv -f "$boot_log.tmp" "$boot_log"; then
                "$bb" rm -f "$boot_log.tmp" 2>/dev/null || :
            fi
        fi
    fi
    echo "$log_line" >> "$boot_log" || :
}
# Prints the strike count. A missing file is 0. An unreadable or empty file, a
# malformed one (anything but decimal digits without a leading zero) or one out
# of range (over 99) fails.
read_strikes() {
    if [ ! -e "$strikes_file" ]; then
        echo 0
        return 0
    fi
    strikes_text=$("$bb" cat "$strikes_file" 2>/dev/null) || return 1
    case "$strikes_text" in
        [0-9] | [1-9][0-9]) echo "$strikes_text" ;;
        *) return 1 ;;
    esac
}
# Checked strike write: temporary file, rename, sync, read-back. Any failed
# step fails the write.
write_strikes() {
    if ! echo "$1" > "$strikes_file.tmp" ||
        ! "$bb" mv -f "$strikes_file.tmp" "$strikes_file"; then
        "$bb" rm -f "$strikes_file.tmp" 2>/dev/null || :
        return 1
    fi
    "$bb" sync || return 1
    strikes_back=$("$bb" cat "$strikes_file" 2>/dev/null) || return 1
    [ "$strikes_back" = "$1" ]
}
# Whole seconds since boot.
uptime_secs() {
    up=$("$bb" cut -d' ' -f1 "$proc/uptime" 2>/dev/null) || return 1
    up=${up%%.*}
    case "$up" in '' | *[!0-9]*) return 1 ;; esac
    echo "$up"
}
# Start time of process $1 (field 22 of /proc/<pid>/stat, clock ticks after
# boot). With the PID it names one process: a reused PID starts later.
proc_start() {
    pstat=$("$bb" cat "$proc/$1/stat" 2>/dev/null) || return 1
    pstat=${pstat##*") "}
    set -f
    # Word splitting is wanted: fields 3 and up become $1 and up.
    # shellcheck disable=SC2086
    set -- $pstat
    set +f
    [ "$#" -ge 20 ] || return 1
    case "${20}" in '' | *[!0-9]*) return 1 ;; esac
    echo "${20}"
}
# Whether the guard run that began after line $1 of the receipt failed to attach
# to a thread (-93) and then detached from every thread it had stopped. The
# guard ignores a failed detach there, so its RESUME line has to say 0.
freeze_missed() {
    case "$1" in '' | *[!0-9]*) return 1 ;; esac
    guard_out=$("$bb" tail -n "+$(($1 + 1))" receipt) || return 1
    echo "$guard_out" | "$bb" grep -qx 'MLV2_RESULT=-93 freeze' &&
        echo "$guard_out" | "$bb" grep -qx 'RESUME count=[0-9][0-9]* result=0'
}
# The card's block device; a host-mode fake device is a plain file.
card_dev_present() {
    if [ "$host" -eq 1 ]; then
        [ -e "$card_dev" ]
    else
        [ -b "$card_dev" ]
    fi
}

remaining=5
while ! "$bb" grep -q ' /tmp_bt tmpfs rw[, ]' "$proc/mounts"; do
    if [ "$remaining" -le 0 ]; then
        "$bb" mount -t tmpfs -o size=4096k tmpfs /tmp_bt 2>/dev/null || true
        break
    fi
    remaining=$((remaining - 1))
    "$bb" sleep 1
done
"$bb" grep -q ' /tmp_bt tmpfs rw[, ]' "$proc/mounts" || exit 0
umask 077
"$bb" mkdir "$stage" || exit 0
owns_mods=0
guard_started=0
# 1 from the counted strike to guard install: an exit in between logs its outcome
# in cleanup, so no strike goes without a log line.
staging=0
find_im_pid() {
    found=""
    for c in "$proc"/[0-9]*/comm; do
        name=$("$bb" cat "$c" 2>/dev/null) || continue
        [ "$name" = "im.elf" ] || continue
        p="${c#"$proc"/}"
        p="${p%/comm}"
        if [ -n "$found" ]; then return 1; fi
        found="$p"
    done
    [ -n "$found" ] || return 1
    echo "$found"
}
cleanup() {
    if [ "$staging" -eq 1 ]; then sd_log MLV2_SD_STAGE_FAILED; fi
    if [ "$guard_started" -eq 1 ]; then
        : > "$stage/sd-disabled"
    else
        if [ "$owns_mods" -eq 1 ]; then
            "$bb" rm -rf "$mods"
        fi
        "$bb" rm -f "$stage/core.bin" "$stage/receipt" "$stage/sd-managed"
    fi
    "$bb" rm -rf "$stage/card.tar" "$stage/guard" "$stage/mlv2.req" "$stage/check.log" \
        "$stage"/*.mod "$stage"/*.rle "$stage/sabin" "$stage/grain"
    if [ "$guard_started" -eq 0 ]; then "$bb" rmdir "$stage"; fi
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM
exec > "$stage/receipt" 2>&1

remaining=120
im_pid=""
while :; do
    if card_dev_present && im_pid=$(find_im_pid) &&
        "$bb" grep -q '/libtestcmd\.so$' "$proc/$im_pid/maps" &&
        "$bb" grep -q '/viewUnified2\.so$' "$proc/$im_pid/maps"; then
        break
    fi
    if [ "$remaining" -eq 0 ]; then
        echo MLV2_SD_NOT_READY
        sd_log MLV2_SD_NOT_READY
        exit 0
    fi
    remaining=$((remaining - 1))
    "$bb" sleep 1
done
# The im.elf this start is for; the strike clear needs the same one throughout.
im_start=$(proc_start "$im_pid") || im_start=""

card_tries=20
while :; do
    rc=0
    run_tmo "$reader" || rc=$?
    if [ "$rc" -eq 0 ]; then break; fi
    if [ "$rc" -ne 3 ] || [ "$card_tries" -le 0 ]; then
        echo MLV2_SD_PACKAGE_UNAVAILABLE
        sd_log MLV2_SD_PACKAGE_UNAVAILABLE
        exit 0
    fi
    card_tries=$((card_tries - 1))
    "$bb" sleep 1
done
cd "$stage"
# The outcome goes to the /setting log only: a full /tmp_bt is one cause, and the
# receipt is there. Not a strike: guard install has not been tried.
if ! verify_tar ||
    ! "$bb" tar -xf card.tar ||
    ! "$bb" rm -f card.tar ||
    ! "$bb" chmod 700 guard; then
    sd_log MLV2_SD_UNPACK_FAILED
    exit 1
fi
rc=0
"$guard" check mlv2.req > check.log || rc=$?
"$bb" cat check.log || :
if [ "$rc" -eq 0 ] &&
    ! "$bb" grep -q '^STATE hooks=stock v1_build=-1 shim=zero$' check.log; then
    rc=1
fi
"$bb" rm -f check.log || :
if [ "$rc" -ne 0 ]; then
    sd_log MLV2_SD_GUARD_CHECK_FAILED
    exit "$rc"
fi
# Strike counter. It protects only against failures after its increment:
# failures in the preload, the reader, the extraction or guard check happen
# before it and are not counted.
if ! strikes=$(read_strikes); then
    sd_log MLV2_SD_STRIKE_STOP
    exit 1
fi
if [ "$strikes" -ge 2 ]; then
    sd_log MLV2_SD_STRIKE_STOP
    exit 0
fi
# A card pulled by now costs no strike.
if ! run_tmo "$reader" --present; then
    echo MLV2_SD_PACKAGE_UNAVAILABLE
    sd_log MLV2_SD_PACKAGE_UNAVAILABLE
    exit 0
fi
if ! write_strikes $((strikes + 1)); then
    sd_log MLV2_SD_STRIKE_STOP
    exit 1
fi
staging=1
if [ ! -d "$mods" ]; then
    "$bb" mkdir "$mods"
    owns_mods=1
fi
for item in *.mod *.rle sabin grain; do
    [ -e "$item" ] || continue
    "$bb" mv -f "$item" "$mods/$item"
done
: > sd-managed
# Again right before guard install, which must not run with the card gone.
if ! run_tmo "$reader" --present; then
    staging=0
    echo MLV2_SD_PACKAGE_UNAVAILABLE
    sd_log MLV2_SD_PACKAGE_UNAVAILABLE
    exit 0
fi
guard_started=1
staging=0
# One retry, in the same start and on the same strike, when the guard could not
# stop every im.elf thread and let them all go again: nothing was written then.
# The guard exits 1 for every failure, so this run's lines in the receipt tell.
rc=0
receipt_lines=$("$bb" wc -l < receipt) || receipt_lines=""
"$guard" install mlv2.req || rc=$?
if [ "$rc" -ne 0 ] && freeze_missed "${receipt_lines##* }"; then
    "$bb" sleep 1
    # The card may have gone during the wait. The strike of this start stays.
    if ! run_tmo "$reader" --present; then
        echo MLV2_SD_PACKAGE_UNAVAILABLE
        sd_log MLV2_SD_PACKAGE_UNAVAILABLE
        exit 0
    fi
    if [ -n "$im_start" ] && [ "$(proc_start "$im_pid" || true)" = "$im_start" ]; then
        sd_log MLV2_SD_GUARD_RETRY
        rc=0
        "$guard" install mlv2.req || rc=$?
    fi
fi
if [ "$rc" -ne 0 ]; then
    sd_log MLV2_SD_GUARD_FAILED
    exit "$rc"
fi
installed_at=$(uptime_secs) || installed_at=""
"$bb" rm -f card.tar guard mlv2.req
echo MLV2_SD_INSTALLED
sd_log MLV2_SD_INSTALLED

validate_returned_card() {
    "$bb" rm -f card.tar
    if run_tmo "$reader" && verify_tar; then
        "$bb" rm -f card.tar
        return 0
    fi
    "$bb" rm -f card.tar
    return 1
}

# Strike clear: once the same im.elf (same PID and start time, checked on every
# pass) has stayed up clear_secs after guard install, write 0 the checked way
# and log it, at most once per boot. If im.elf exits or its identity changes
# first, the strikes stay.
clear_pending=0
if [ -n "$im_start" ] && [ -n "$installed_at" ]; then clear_pending=1; fi
while [ "$("$bb" cat "$proc/$im_pid/comm" 2>/dev/null || true)" = im.elf ]; do
    if [ "$clear_pending" -eq 1 ]; then
        if [ "$(proc_start "$im_pid" || true)" != "$im_start" ]; then
            clear_pending=0
        elif now=$(uptime_secs) && [ $((now - installed_at)) -ge "$clear_secs" ]; then
            clear_pending=0
            if write_strikes 0; then sd_log MLV2_SD_STRIKES_CLEARED; fi
        fi
    fi
    if [ -e sd-disabled ]; then
        # Wait for the menu to finish OFF and retire the Mods root. A rapid
        # reinsertion must not cancel a pending disable or a failed rollback.
        if [ -e sd-stopped ] && validate_returned_card; then
            "$bb" rm -f sd-stopped sd-disabled
            echo MLV2_SD_REACTIVATED
            sd_log MLV2_SD_REACTIVATED
        fi
    elif ! run_tmo "$reader" --present; then
        "$bb" rm -f sd-stopped
        : > sd-disabled
        echo MLV2_SD_PACKAGE_UNAVAILABLE
        sd_log MLV2_SD_PACKAGE_UNAVAILABLE
    fi
    "$bb" sleep 2
done

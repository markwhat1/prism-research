#!/bin/sh
# DIAGNOSTIC worker for ILCE-6400 FW 2.00, markwhat1/a6400-wifi#73. Never ship it.
#
# Do the install's writes freeze the camera when the worker never reads the card after
# them? This is sd_boot_ilce6400_stop_only.sh with the shipped MLV2.TAR, whose guard does
# install the patches; tests/test_mlv2_sd_boot_patch_exit.py holds every other change.
# The worker records every im.elf thread at 5, 30 and 90 s, then the loader's log, and
# ends. The patches stay until a battery pull. It never clears its strike.
#
# One stop: a start that finds the record, any strike or no strike file ends before the
# guard call. The record never passes 64 KiB. In /setting only it, mlv2_sd_strikes,
# mlv2_sd_boot.log and the .tmp of the last two are written.
#
# Thread lines: tid state utime stime start wchan TracerPid SigPnd SigBlk name. Times are
# clock ticks; signal masks are hex without leading zeros.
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
host=0
# Host mode is for tests/mlv2_sd_boot_harness.py only: every path above then comes
# from MLV2_SD_HOST_*, and all of them must be set.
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
        ;;
    *) exit 2 ;;
esac
strikes_file=$setting/mlv2_sd_strikes
boot_log=$setting/mlv2_sd_boot.log
record=$setting/mlv2_patch_exit.txt
record_cap=65536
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
# log past 8 KiB it keeps the newest 4 KiB of complete lines. A failed log write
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
# Prints the strike count. An unreadable, empty or malformed file, or a count over
# 99, fails.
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
# Checked strike write: temporary file, rename, sync, read-back.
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
# Start time of process $1 (field 22 of its stat). With the PID it names one process.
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
# Sets up_now to the uptime in seconds with two decimals. Starts no process.
read_up() {
    read -r up_now _ < "$proc/uptime" || up_now=unknown
}
# Size of file $1; an unreadable one counts as a full record.
size_of() {
    size=$("$bb" wc -c < "$1" 2>/dev/null) || size=""
    size=${size##* }
    case "$size" in '' | *[!0-9]*) size=$record_cap ;; esac
    echo "$size"
}
# Reads stat, wchan and status of every im.elf thread into RAM file $1 with one
# grep, thread by thread in that order, so that it is quick before the stop.
# A thread that ends meanwhile makes grep fail, so only an empty result is a failure.
capture() {
    files=""
    for t in "$proc/$im_pid/task"/*; do files="$files $t/stat $t/wchan $t/status"; done
    # Word splitting is wanted: the paths hold no blanks.
    # shellcheck disable=SC2086
    "$bb" grep -h -e '^[0-9][0-9]* (' -e '^[^:]*$' -e '^SigPnd:' -e '^ShdPnd:' \
        -e '^SigBlk:' -e '^TracerPid:' $files > "$1" 2>/dev/null || :
    [ -s "$1" ]
}
# A part of the record is lost. Later samples are still tried, but this start never
# logs MLV2_SD_RECORD_DONE and exits nonzero.
record_failed=0
lost() {
    if [ "$record_failed" -eq 0 ]; then sd_log MLV2_SD_RECORD_FAILED; fi
    record_failed=1
}
# Sets hex to the mask that ends status line $1, without leading zeros.
mask() {
    hex=${1##*[!0-9a-f]}
    hex=${hex#"${hex%%[!0]*}"}
    hex=${hex:-0}
}
emit() {
    [ -n "$tid" ] || return 0
    threads=$((threads + 1))
    echo "$tid $state $ut $st $start $wchan $trc $pnd $blk $name"
}
# Prints one line per thread of a capture on stdin, then the count and the signals
# pending for the whole process.
format() {
    tid="" threads=0 shd=-
    while IFS= read -r raw; do
        case "$raw" in
            SigPnd:*) mask "$raw"; pnd=$hex ;;
            ShdPnd:*) mask "$raw"; shd=$hex ;;
            SigBlk:*) mask "$raw"; blk=$hex ;;
            TracerPid:*) trc=${raw##*[!0-9]} ;;
            [0-9]*" ("*)
                emit
                tid=${raw%% *}
                name=${raw#*"("}
                name=${name%")"*}
                wchan=- pnd=- blk=- trc=-
                set -f
                # shellcheck disable=SC2086
                set -- ${raw##*") "}
                set +f
                state=${1:--} ut=${12:--} st=${13:--} start=${20:--}
                ;;
            *) wchan=$raw ;;
        esac
    done
    emit
    echo "END threads=$threads shdpnd=$shd"
}
# Appends the RAM file "part" to the record and syncs. If that, $2 bytes kept free
# for later parts and 512 for notes would pass the cap, it appends a note instead:
# a part is whole or absent. Only the 5 s sample and the kernel messages may be absent.
put_part() {
    part_size=$(size_of part)
    if [ $(($(size_of "$record") + part_size + $2 + 512)) -gt "$record_cap" ]; then
        echo "SKIPPED $1 bytes=$part_size" > part || lost
        case "$1" in 5 | kernel) ;; *) lost ;; esac
    fi
    "$bb" cat part >> "$record" || lost
    "$bb" sync || lost
}
# Writes the capture in "raw", taken at uptime $2, as sample $1.
put_sample() {
    im=gone
    if now_start=$(proc_start "$im_pid"); then
        im=same
        if [ "$now_start" != "$im_start" ]; then im=changed; fi
    fi
    { echo "SAMPLE $1 up=$2 im=$im"; format < raw; } > part || lost
    "$bb" rm -f raw || :
    keep=0
    # The 5 s sample gives way to the 30 and 90 s ones.
    if [ "$1" = 5 ]; then keep=$(($(size_of part) * 9 / 4)); fi
    put_part "$1" "$keep"
}
# Sleeps until $1 whole seconds after the guard returned; $2 is the plain wait for
# an unreadable uptime.
wait_until() {
    pause=$2
    if now=$(uptime_secs) && [ -n "$stop_at" ]; then pause=$((stop_at + 1 + $1 - now)); fi
    if [ "$pause" -gt 0 ]; then "$bb" sleep "$pause" || :; fi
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
record_open=0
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
        # No stop was tried, so this start's header must not use up the record.
        if [ "$record_open" -eq 1 ]; then "$bb" rm -f "$record"; fi
    fi
    "$bb" rm -rf "$stage/card.tar" "$stage/guard" "$stage/mlv2.req" "$stage/check.log" \
        "$stage"/*.mod "$stage"/*.rle "$stage/sabin" "$stage/grain" \
        "$stage/raw" "$stage/part"
    if [ "$guard_started" -eq 0 ]; then "$bb" rmdir "$stage"; fi
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM
exec > "$stage/receipt" 2>&1

read_up
up_worker=$up_now
if [ -e "$record" ]; then
    sd_log MLV2_SD_RECORD_EXISTS
    exit 0
fi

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
# One counted strike, or no strike file, is enough to end here.
if ! [ -f "$strikes_file" ] || ! strikes=$(read_strikes); then
    sd_log MLV2_SD_STRIKE_STOP
    exit 1
fi
if [ "$strikes" -ne 0 ]; then
    sd_log MLV2_SD_STRIKE_STOP
    exit 0
fi
# A card pulled by now costs no strike.
if ! run_tmo "$reader" --present; then
    echo MLV2_SD_PACKAGE_UNAVAILABLE
    sd_log MLV2_SD_PACKAGE_UNAVAILABLE
    exit 0
fi
if [ -z "$im_start" ]; then
    lost
    exit 1
fi
# The sync of the strike write covers this header. A record that ends after it
# means the guard never came back.
read_up
record_open=1
if ! echo "MLV2_PATCH_EXIT 1 boot=$boot_id pid=$im_pid start=$im_start up_worker=$up_worker up_header=$up_now" > "$record"; then
    sd_log MLV2_SD_RECORD_NO_SPACE
    exit 1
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
# The baseline goes before the card check, so that the check and the guard call stay
# next to each other. It waits in RAM until the guard is back.
read_up
up_base=$up_now
if ! capture raw; then
    staging=0
    lost
    exit 1
fi
# Again right before guard install, which must not run with the card gone.
if ! run_tmo "$reader" --present; then
    staging=0
    echo MLV2_SD_PACKAGE_UNAVAILABLE
    sd_log MLV2_SD_PACKAGE_UNAVAILABLE
    exit 0
fi
# The two files that keep a later start from a second stop.
if ! [ -s "$strikes_file" ] || ! [ -s "$record" ]; then
    staging=0
    lost
    exit 1
fi
guard_started=1
staging=0
# No retry here: it would read the card and stop im.elf a second time.
rc=0
receipt_lines=$("$bb" wc -l < receipt) || receipt_lines=""
receipt_lines=${receipt_lines##* }
read_up
up_before=$up_now
"$guard" install mlv2.req || rc=$?
read_up
stop_at=${up_now%%.*}
case "$stop_at" in '' | *[!0-9]*) stop_at="" ;; esac
# From here on nothing reads the card. A failed guard run is sampled too: it may have
# stopped some of the threads.
if [ "$rc" -eq 0 ]; then
    sd_log MLV2_SD_PATCHED
else
    sd_log MLV2_SD_GUARD_FAILED
fi
{
    echo "GUARD rc=$rc up_before=$up_before up_after=$up_now"
    "$bb" tail -n "+$((${receipt_lines:-0} + 1))" receipt
} > part || lost
"$bb" grep -q '^MLV2_RESULT=' part || lost
put_part guard 0
"$bb" rm -f card.tar guard mlv2.req || :
put_sample baseline "$up_base"
last=0
for at in 5 30 90; do
    wait_until "$at" $((at - last))
    last=$at
    read_up
    capture raw || lost
    put_sample "$at" "$up_now"
done
# Did the hooks run without a MENU press? The shim logs core_load to RAM when they do.
{
    echo "HOOKS files:" *
    if [ -e "$mods/mod_loader.log" ]; then
        "$bb" dd if="$mods/mod_loader.log" bs=2048 count=1 2>/dev/null && echo
    else
        echo "no mod_loader.log"
    fi
} > part || lost
put_part hooks 0
room=$((record_cap - $(size_of "$record") - 1024))
if [ "$room" -gt 16384 ]; then room=16384; fi
if [ "$room" -ge 1024 ]; then
    { echo "KERNEL last=$room"; "$bb" dmesg | "$bb" tail -c "$room"; echo; } > part || lost
    put_part kernel 0
else
    echo "SKIPPED kernel room=$room" > part || lost
    put_part kernel 0
fi
read_up
word=DONE
if [ "$record_failed" -ne 0 ]; then word=FAILED; fi
echo "$word up=$up_now" > part || lost
put_part done 0
if [ "$record_failed" -eq 0 ]; then
    sd_log MLV2_SD_RECORD_DONE
elif [ "$rc" -eq 0 ]; then
    rc=1
fi
"$bb" sync || :
exit "$rc"

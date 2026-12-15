#!/usr/bin/env bash
# Spec #65 check (markwhat1/a6400-wifi #65, fork only): check.toml's `quick`
# pytest step, and the shared settings scripts/spec65_check_full.sh and
# scripts/spec65_scripts.sh source.
#
# Usage: bash scripts/spec65_pytest.sh [--pytest-flag ...] [PATH | NODE_ID ...]
#   check.py appends the test files it picked (`check merge` reruns failing node
#   IDs the same way). Words starting with `-` go to pytest as they are, so give
#   a flag's value in --name=value form.
#
# - Drops the script-style suites in SPEC65_SCRIPT_SUITES: they read argv at
#   import or need a build directory, so pytest must never collect them.
#   check.toml's [run] runs them through scripts/spec65_scripts.sh.
# - Exits 0 when no pytest path is left.
# - Deselects the known baseline failures in SPEC65_BASELINE_DESELECT, the one
#   list both check wrappers read, and fails when pytest's deselected count is
#   not the number of those IDs the given paths cover: an ID that no longer
#   exists, or any other deselection, fails the step.
# - Puts the ARM cross toolchain on PATH first: without it the ARM-built tests
#   skip, and the baseline in check.toml was measured with it.
source "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)/_common.sh"

SPEC65_ROOT=$REPO_ROOT

# Every test-level node ID that fails at base (475d1fb33, cad-doctor, ticket
# #66) when its file runs on its own, outside spec #65. 60 IDs; the reason
# heads each group.
SPEC65_BASELINE_DESELECT=(
    # Unicorn harness: unhandled lseek (syscall 19, 0x13) from the ARM-built mod
    # code. These run only with arm-linux-gnueabi-gcc on PATH and skip without.
    "tests/test_mlv2_excl_and_composable.py::TestCine422BitrateBoostAndDcv::test_cine422_and_bitrate_boost_composable_both_orders"
    "tests/test_mlv2_excl_and_composable.py::TestCine422BitrateBoostAndDcv::test_cine422_dcv_own_mount_preserves_foreign_bind_mount"
    "tests/test_open_gate_32_mod.py::TestOpenGateModPackagingAndSyntheticUnicorn::test_full_smnu_matrix_and_relocatability_at_two_bases"
    "tests/test_open_gate_32_mod.py::TestOpenGateModPackagingAndSyntheticUnicorn::test_ilce_6100_build_refuses_other_bodies"
    "tests/test_bitrate_boost_mod.py::TestBitrateBoostMutation::test_wrong_address_builds_write_nothing"
    "tests/test_movie_nr_mod.py::TestMovieNrMutation::test_wrong_camshadow_slot_build_writes_nothing"
    "tests/test_movie_nr_mod.py::TestMovieNrMutation::test_wrong_got_slot_build_writes_nothing"
    # Host ffmpeg 6.1.1 decodes the clip as 875000 us; the test expects 1000000.
    "tests/test_verify_open_gate.py::OpenGateTests::test_decodes_all_frames_of_a_square_pixel_3_to_2_clip"
    # Environment: Claude Code's rm-guard is the first rm on PATH in a Claude
    # shell. The test's sandbox `rm` wrapper execs it, the guard execs the next
    # rm on the sandbox PATH (that same wrapper), and each run hits its 30 s
    # timeout. They pass where no rm-guard is on PATH.
    "tests/test_wifisync_scripts.py::WifiSyncApBehaviourTest::test_bw_cap_refused_even_down_brings_the_chip_back_up"
    "tests/test_wifisync_scripts.py::WifiSyncApBehaviourTest::test_bw_cap_refused_while_up_is_set_down_then_up"
    "tests/test_wifisync_scripts.py::WifiSyncApBehaviourTest::test_sta_association_that_never_completes_fails_fast"
    "tests/test_wifisync_scripts.py::WifiSyncApBehaviourTest::test_sta_dhcp_wait_gets_only_what_the_association_left"
    "tests/test_wifisync_scripts.py::WifiSyncApBehaviourTest::test_sta_joined_with_an_address_is_up"
    "tests/test_wifisync_scripts.py::WifiSyncApBehaviourTest::test_sta_uses_busyboxs_udhcpc_applet"
    "tests/test_wifisync_scripts.py::WifiSyncApBehaviourTest::test_sta_with_static_ip_needs_no_dhcp_client"
    "tests/test_wifisync_scripts.py::WifiSyncApBehaviourTest::test_sta_without_an_address_fails_and_stops_udhcpc"
    "tests/test_wifisync_scripts.py::WifiSyncApBehaviourTest::test_sta_without_wpa_cli_unconfirmed_fails"
    "tests/test_wifisync_scripts.py::WifiSyncApBehaviourTest::test_up_ap_brings_the_ap_up_whatever_the_config_says"
    "tests/test_wifisync_scripts.py::WifiSyncApBehaviourTest::test_up_fails_without_wpa_supplicant"
    "tests/test_wifisync_scripts.py::WifiSyncApBehaviourTest::test_up_says_which_tuning_was_not_applied"
    "tests/test_wifisync_scripts.py::WifiSyncApBehaviourTest::test_up_starts_new_logs"
    "tests/test_wifisync_scripts.py::WifiSyncApBehaviourTest::test_up_succeeds_with_wpa_supplicant"
    "tests/test_wifisync_scripts.py::WifiSyncApBehaviourTest::test_up_tunes_buffers_and_says_so"
    "tests/test_wifisync_scripts.py::WifiSyncApBehaviourTest::test_up_with_wpa_cli_asks_it_as_before"
    "tests/test_wifisync_scripts.py::WifiSyncApBehaviourTest::test_up_with_wpa_cli_still_logs_a_wait_that_ran_out"
    "tests/test_wifisync_scripts.py::WifiSyncApBehaviourTest::test_up_without_wpa_cli_needs_the_daemon_alive"
    "tests/test_wifisync_scripts.py::WifiSyncApBehaviourTest::test_up_without_wpa_cli_reads_operstate"
    "tests/test_wifisync_scripts.py::WifiSyncApBehaviourTest::test_up_without_wpa_cli_reads_the_supplicant_log"
    "tests/test_wifisync_scripts.py::WifiSyncApBehaviourTest::test_up_without_wpa_cli_unconfirmed_is_not_a_failure"
    "tests/test_wifisync_scripts.py::WifiSyncApBehaviourTest::test_width_20_narrows_bw_cap_to_20"
    "tests/test_wifisync_scripts.py::WifiSyncApBehaviourTest::test_width_40_narrows_bw_cap_before_the_ap_starts"
    "tests/test_wifisync_scripts.py::WifiSyncApBehaviourTest::test_width_80_leaves_the_chips_bw_cap_alone"
    "tests/test_wifisync_scripts.py::WifiSyncApBehaviourTest::test_width_80_undoes_a_narrowing_left_by_an_earlier_up"
    "tests/test_wifisync_scripts.py::WifiSyncApBehaviourTest::test_width_80_without_a_bw_cap_answer_changes_nothing"
    "tests/test_wifisync_scripts.py::WifiSyncApEmbeddedBehaviourTest::test_bw_cap_refused_even_down_brings_the_chip_back_up"
    "tests/test_wifisync_scripts.py::WifiSyncApEmbeddedBehaviourTest::test_bw_cap_refused_while_up_is_set_down_then_up"
    "tests/test_wifisync_scripts.py::WifiSyncApEmbeddedBehaviourTest::test_sta_association_that_never_completes_fails_fast"
    "tests/test_wifisync_scripts.py::WifiSyncApEmbeddedBehaviourTest::test_sta_dhcp_wait_gets_only_what_the_association_left"
    "tests/test_wifisync_scripts.py::WifiSyncApEmbeddedBehaviourTest::test_sta_joined_with_an_address_is_up"
    "tests/test_wifisync_scripts.py::WifiSyncApEmbeddedBehaviourTest::test_sta_uses_busyboxs_udhcpc_applet"
    "tests/test_wifisync_scripts.py::WifiSyncApEmbeddedBehaviourTest::test_sta_with_static_ip_needs_no_dhcp_client"
    "tests/test_wifisync_scripts.py::WifiSyncApEmbeddedBehaviourTest::test_sta_without_an_address_fails_and_stops_udhcpc"
    "tests/test_wifisync_scripts.py::WifiSyncApEmbeddedBehaviourTest::test_sta_without_wpa_cli_unconfirmed_fails"
    "tests/test_wifisync_scripts.py::WifiSyncApEmbeddedBehaviourTest::test_up_ap_brings_the_ap_up_whatever_the_config_says"
    "tests/test_wifisync_scripts.py::WifiSyncApEmbeddedBehaviourTest::test_up_fails_without_wpa_supplicant"
    "tests/test_wifisync_scripts.py::WifiSyncApEmbeddedBehaviourTest::test_up_says_which_tuning_was_not_applied"
    "tests/test_wifisync_scripts.py::WifiSyncApEmbeddedBehaviourTest::test_up_starts_new_logs"
    "tests/test_wifisync_scripts.py::WifiSyncApEmbeddedBehaviourTest::test_up_succeeds_with_wpa_supplicant"
    "tests/test_wifisync_scripts.py::WifiSyncApEmbeddedBehaviourTest::test_up_tunes_buffers_and_says_so"
    "tests/test_wifisync_scripts.py::WifiSyncApEmbeddedBehaviourTest::test_up_with_wpa_cli_asks_it_as_before"
    "tests/test_wifisync_scripts.py::WifiSyncApEmbeddedBehaviourTest::test_up_with_wpa_cli_still_logs_a_wait_that_ran_out"
    "tests/test_wifisync_scripts.py::WifiSyncApEmbeddedBehaviourTest::test_up_without_wpa_cli_needs_the_daemon_alive"
    "tests/test_wifisync_scripts.py::WifiSyncApEmbeddedBehaviourTest::test_up_without_wpa_cli_reads_operstate"
    "tests/test_wifisync_scripts.py::WifiSyncApEmbeddedBehaviourTest::test_up_without_wpa_cli_reads_the_supplicant_log"
    "tests/test_wifisync_scripts.py::WifiSyncApEmbeddedBehaviourTest::test_up_without_wpa_cli_unconfirmed_is_not_a_failure"
    "tests/test_wifisync_scripts.py::WifiSyncApEmbeddedBehaviourTest::test_width_20_narrows_bw_cap_to_20"
    "tests/test_wifisync_scripts.py::WifiSyncApEmbeddedBehaviourTest::test_width_40_narrows_bw_cap_before_the_ap_starts"
    "tests/test_wifisync_scripts.py::WifiSyncApEmbeddedBehaviourTest::test_width_80_leaves_the_chips_bw_cap_alone"
    "tests/test_wifisync_scripts.py::WifiSyncApEmbeddedBehaviourTest::test_width_80_undoes_a_narrowing_left_by_an_earlier_up"
    "tests/test_wifisync_scripts.py::WifiSyncApEmbeddedBehaviourTest::test_width_80_without_a_bw_cap_answer_changes_nothing"
)

SPEC65_SCRIPT_SUITES=(
    tools/native_camera/mlv2/test_mlv2_guard_host.py
    tools/native_camera/mlv2/test_mlv2_unicorn.py
    mods/wifisync/test_wifisync_host.py
)

# CC: ~/.local/bin/cc on this machine is not a compiler.
SPEC65_PY=(env CC=/usr/bin/gcc uv run --no-project --with pytest --with pyelftools
    --with unicorn --with capstone --with pillow python)

# The last pytest summary line spec65_pytest saw (`N passed, M skipped ... in Ts`).
SPEC65_SUMMARY=""

spec65_toolchain() {
    command -v arm-linux-gnueabi-gcc >/dev/null && return 0
    local env_sh=${SPEC65_ARMTC_ENV:-$HOME/Claude-Code/_scratch/a6400-office/armtc/env.sh}
    if [[ ! -f $env_sh ]]; then
        echo "spec65: no arm-linux-gnueabi-gcc on PATH and no $env_sh;" \
            "set SPEC65_ARMTC_ENV to the ARM toolchain's env.sh" >&2
        return 1
    fi
    # shellcheck source=/dev/null
    . "$env_sh"
}

# tests/test_liveview_quality_mod.py compiles with the first `cc` on PATH, and
# in a Claude shell that is ~/.local/bin/cc, a launcher, not a compiler. This
# puts a `cc` that is /usr/bin/gcc first; every other command resolves as before.
spec65_host_cc() {
    local bin=$SPEC65_ROOT/artifacts/spec65-check/bin
    [[ -x /usr/bin/gcc ]] || return 0
    mkdir -p "$bin" && ln -sfn /usr/bin/gcc "$bin/cc" || return 1
    PATH=$bin:$PATH
}

# How many baseline IDs the given paths cover: a path that is the ID, one of its
# parent node IDs, its file, or a folder above it.
spec65_covered() {
    local id arg n=0
    for id in "${SPEC65_BASELINE_DESELECT[@]}"; do
        for arg in "$@"; do
            arg=${arg#./}
            arg=${arg%/}
            if [[ $arg == . || $id == "$arg" || $id == "$arg"::* || $id == "$arg"/* ]]; then
                n=$((n + 1))
                break
            fi
        done
    done
    echo "$n"
}

# Fails, naming each, when a baseline ID no longer collects. It collects the
# IDs' files, not the IDs: one ID pytest cannot find stops the whole collection.
spec65_ids_exist() {
    local out="" id file files=() missing=0
    for id in "${SPEC65_BASELINE_DESELECT[@]}"; do
        file=${id%%::*}
        [[ -f $SPEC65_ROOT/$file && " ${files[*]} " != *" $file "* ]] && files+=("$file")
    done
    if ((${#files[@]})); then
        out=$(cd "$SPEC65_ROOT" && "${SPEC65_PY[@]}" -m pytest -q --collect-only -p no:cacheprovider \
            "${files[@]}" 2>&1)
    fi
    for id in "${SPEC65_BASELINE_DESELECT[@]}"; do
        if ! grep -qxF "$id" <<<"$out"; then
            echo "spec65: FAIL: baseline ID no longer exists: $id"
            missing=1
        fi
    done
    return "$missing"
}

spec65_pytest() {
    local flags=() paths=() arg file suite script id
    for arg in "$@"; do
        if [[ $arg == -* ]]; then
            flags+=("$arg")
            continue
        fi
        file=${arg%%::*}
        file=${file#./}
        script=0
        for suite in "${SPEC65_SCRIPT_SUITES[@]}"; do
            [[ $file == "$suite" ]] && script=1
        done
        if ((script)); then
            echo "spec65 pytest: dropped $arg (script-style suite; check.toml [run] runs it)"
        else
            paths+=("$arg")
        fi
    done
    if ((${#paths[@]} == 0)); then
        echo "spec65 pytest: no pytest files left; nothing to run"
        return 0
    fi
    spec65_toolchain || return 1
    spec65_host_cc || return 1
    local deselect=() want got log rc
    for id in "${SPEC65_BASELINE_DESELECT[@]}"; do
        deselect+=(--deselect "$id")
    done
    want=$(spec65_covered "${paths[@]}")
    # tee writes our own stdout as it is (never reopened through /dev/fd, which
    # truncates a log file the caller redirected to) and keeps a copy to read.
    mkdir -p "$SPEC65_ROOT/artifacts/spec65-check" || return 1
    log=$(mktemp "$SPEC65_ROOT/artifacts/spec65-check/pytest-XXXXXX.log") || return 1
    (
        set -o pipefail
        cd "$SPEC65_ROOT" &&
            "${SPEC65_PY[@]}" -m pytest -q -p no:cacheprovider "${deselect[@]}" "${flags[@]}" \
                "${paths[@]}" 2>&1 | tee "$log"
    )
    rc=$?
    SPEC65_SUMMARY=$(grep -E '\bin [0-9.]+s\b' "$log" | tail -n 1)
    rm -f "$log"
    got=$(grep -oE '[0-9]+ deselected' <<<"$SPEC65_SUMMARY" | grep -oE '[0-9]+')
    got=${got:-0}
    if ((got != want)); then
        echo "spec65 pytest: FAIL: pytest deselected $got, expected $want (the baseline IDs" \
            "these paths cover): an ID in SPEC65_BASELINE_DESELECT no longer exists, or" \
            "something else deselected a test"
        ((rc)) || rc=1
    fi
    return "$rc"
}

if [[ ${BASH_SOURCE[0]} == "$0" ]]; then
    spec65_pytest "$@"
    exit
fi

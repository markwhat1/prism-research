#!/usr/bin/env bash
# Spec #65 check (markwhat1/a6400-wifi #65, fork only): check.toml's `full`.
#
# Runs the three upstream structural checks (AGENTS.md section 4), then pytest
# over tests/ through scripts/spec65_pytest.sh, which deselects exactly the
# baseline IDs in SPEC65_BASELINE_DESELECT, and prints pytest's skip count.
# PRISM_DOC_TESTS=1 runs the doc pins, as upstream CI does. pytest, not
# `unittest discover`: unittest cannot deselect, and check.py reads its skip cap
# from pytest's summary line. The [run] suites are not called here:
# `check.py full` runs each [run] command once after this script.
set -uo pipefail
source "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)/_common.sh"
cd "$REPO_ROOT"
# shellcheck source=scripts/spec65_pytest.sh
. scripts/spec65_pytest.sh

# A renamed or removed baseline ID fails here, before the long run.
spec65_ids_exist || exit 1

failed=()
structural() {
    echo "\$ python -m $*"
    "${SPEC65_PY[@]}" -m "$@" || failed+=("$1")
}
structural tools.research.ci_check --summary
structural tools.research.knowledge_map check
structural tools.research.claim_coverage --check

export PRISM_DOC_TESTS=1
spec65_pytest -rs tests || failed+=(pytest)

skipped=$(grep -oE '[0-9]+ skipped' <<<"$SPEC65_SUMMARY" | grep -oE '[0-9]+')
echo "spec65 full: pytest skipped ${skipped:-0} (check.toml max_skips caps it)"
if ((${#failed[@]})); then
    echo "spec65 full: FAIL: ${failed[*]}"
    exit 1
fi
echo "spec65 full: structural checks and pytest pass"

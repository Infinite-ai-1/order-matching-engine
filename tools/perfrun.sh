#!/usr/bin/env bash
# perfrun.sh -- the only way to produce numbers CLAUDE.md's "Benchmark
# protocol" calls comparable. Verifies this machine is actually configured
# the way BLUEPRINT.md 2.1/3.4's topology assumes (isolated cores 2-5,
# invariant TSC, performance governor, hugepages, mlockall headroom, empty
# SMT sibling on the matcher core), stamps an environment fingerprint into
# the results file, then runs micro_bench and replay_bench (all three
# standard mixes) pinned to that topology and records the output.
#
# Policy (CLAUDE.md's own precedent for a gate that can't run somewhere:
# "skipped loudly, not silently" -- applied here one level up, at
# measurement time rather than gate time): if ANY required check fails,
# this script refuses to write a results file that claims verified
# numbers. It prints exactly what failed and exits nonzero. Pass
# --allow-unverified to still run the benches for local dev smoke-testing;
# the results file is then stamped verified:false so nothing downstream
# (ci/latency_gate.sh) can mistake it for a real baseline candidate.
#
# Usage:
#   tools/perfrun.sh [--out DIR] [--ops N] [--rate N] [--seed HEX]
#                     [--micro-min-time Ns] [--bin-dir DIR] [--allow-unverified]
#
# BLUEPRINT.md 2.1 topology this script pins to:
#   core 2: gateway (replay_bench's generator/submit thread)
#   core 3: matcher (replay_bench's MatcherLoop thread)
#   cores 0-1: housekeeping/IRQs, left to the OS
#   core 3's SMT sibling: must be empty (BLUEPRINT.md 2.1: "a sibling
#     thread halves the matcher's L1/uop cache")
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"

GATEWAY_CORE=2
MATCHER_CORE=3
OUT_DIR=""
OPS=500000
RATE=200000
SEED="5eed5eed5eed5eed"
MICRO_MIN_TIME="1s"
BIN_DIR=""
ALLOW_UNVERIFIED=0

while [[ $# -gt 0 ]]; do
  case "$1" in
    --out) OUT_DIR="$2"; shift 2 ;;
    --ops) OPS="$2"; shift 2 ;;
    --rate) RATE="$2"; shift 2 ;;
    --seed) SEED="$2"; shift 2 ;;
    --micro-min-time) MICRO_MIN_TIME="$2"; shift 2 ;;
    --bin-dir) BIN_DIR="$2"; shift 2 ;;
    --gateway-core) GATEWAY_CORE="$2"; shift 2 ;;
    --matcher-core) MATCHER_CORE="$2"; shift 2 ;;
    --allow-unverified) ALLOW_UNVERIFIED=1; shift ;;
    -h|--help) sed -n '2,30p' "$0"; exit 0 ;;
    *) echo "perfrun.sh: unknown argument: $1" >&2; exit 2 ;;
  esac
done

FAILURES=()
fail() { FAILURES+=("$1"); echo "  [FAIL] $1" >&2; }
ok()   { echo "  [ OK ] $1" >&2; }

echo "== perfrun.sh: verifying environment against BLUEPRINT.md 2.1/3.4 ==" >&2

# --- OS check ----------------------------------------------------------
OS="$(uname -s)"
if [[ "${OS}" != "Linux" ]]; then
  fail "not running on Linux (uname -s = '${OS}'); BLUEPRINT.md 3.4's pinning/hugepage/mlockall/governor stack is Linux-only, there is no equivalent on this platform to verify"
else
  ok "running on Linux"
fi

# --- invariant TSC -------------------------------------------------------
if [[ "${OS}" == "Linux" && -r /proc/cpuinfo ]]; then
  if grep -qm1 'constant_tsc' /proc/cpuinfo && grep -qm1 'nonstop_tsc' /proc/cpuinfo; then
    ok "constant_tsc + nonstop_tsc present in /proc/cpuinfo"
  else
    fail "constant_tsc / nonstop_tsc not both present in /proc/cpuinfo -- without an invariant TSC the cycle numbers are fiction (BLUEPRINT.md 3.1)"
  fi
else
  fail "cannot read /proc/cpuinfo to check constant_tsc/nonstop_tsc"
fi

# --- isolated cores ------------------------------------------------------
ISOLATED=""
if [[ -r /sys/devices/system/cpu/isolated ]]; then
  ISOLATED="$(cat /sys/devices/system/cpu/isolated 2>/dev/null || true)"
fi
if [[ -z "${ISOLATED}" ]]; then
  fail "no cores reported under /sys/devices/system/cpu/isolated -- expected isolcpus to cover cores ${GATEWAY_CORE},${MATCHER_CORE} per BLUEPRINT.md 3.4's kernel cmdline (isolcpus=domain,managed_irq,2-5 nohz_full=2-5 rcu_nocbs=2-5)"
else
  ok "isolated cores: ${ISOLATED}"
fi

# --- governor --------------------------------------------------------------
GOV_BAD=0
for c in "${GATEWAY_CORE}" "${MATCHER_CORE}"; do
  gov_path="/sys/devices/system/cpu/cpu${c}/cpufreq/scaling_governor"
  if [[ -r "${gov_path}" ]]; then
    gov="$(cat "${gov_path}")"
    if [[ "${gov}" != "performance" ]]; then
      fail "core ${c}: cpufreq governor is '${gov}', expected 'performance' (BLUEPRINT.md 3.4: run-to-run variance should be measurement, not DVFS)"
      GOV_BAD=1
    fi
  else
    fail "core ${c}: no cpufreq scaling_governor sysfs node (cpufreq driver not present, or core doesn't exist)"
    GOV_BAD=1
  fi
done
[[ "${GOV_BAD}" -eq 0 ]] && ok "governor 'performance' on cores ${GATEWAY_CORE},${MATCHER_CORE}"

# --- hugepages ------------------------------------------------------------
HUGEPAGES_TOTAL=0
if [[ -r /sys/kernel/mm/hugepages/hugepages-2048kB/nr_hugepages ]]; then
  HUGEPAGES_TOTAL="$(cat /sys/kernel/mm/hugepages/hugepages-2048kB/nr_hugepages)"
fi
if [[ "${HUGEPAGES_TOTAL}" -gt 0 ]]; then
  ok "2M hugepages configured: ${HUGEPAGES_TOTAL}"
else
  fail "no 2M hugepages configured (/sys/kernel/mm/hugepages/hugepages-2048kB/nr_hugepages is 0 or missing) -- BLUEPRINT.md 3.4 expects default_hugepagesz=2M hugepages=512 on the kernel cmdline; the 64 MiB order slab wants hugepage backing"
fi

# --- mlockall headroom ------------------------------------------------------
MEMLOCK_LIMIT="$(ulimit -l 2>/dev/null || echo 0)"
if [[ "${MEMLOCK_LIMIT}" == "unlimited" ]]; then
  ok "RLIMIT_MEMLOCK is unlimited"
else
  # 64 MiB slab + 2 MiB ladder + ring pages, comfortably under 128 MiB;
  # require a real headroom rather than merely nonzero.
  if [[ "${MEMLOCK_LIMIT}" =~ ^[0-9]+$ ]] && [[ "${MEMLOCK_LIMIT}" -ge 131072 ]]; then
    ok "RLIMIT_MEMLOCK = ${MEMLOCK_LIMIT} KiB (>= 128 MiB headroom)"
  else
    fail "RLIMIT_MEMLOCK too low (ulimit -l = '${MEMLOCK_LIMIT}' KiB) for mlockall(MCL_CURRENT|MCL_FUTURE) to hold the order slab + ladder without risking a page fault later (BLUEPRINT.md 3.4); raise it via /etc/security/limits.conf or run as a user/cgroup with adequate memlock"
  fi
fi

# --- SMT sibling of matcher core is empty -----------------------------------
SIBLING_PATH="/sys/devices/system/cpu/cpu${MATCHER_CORE}/topology/thread_siblings_list"
if [[ -r "${SIBLING_PATH}" ]]; then
  SIBLINGS="$(cat "${SIBLING_PATH}")"
  SIBLING_COUNT="$(echo "${SIBLINGS}" | tr ',' '\n' | wc -l)"
  if [[ "${SIBLING_COUNT}" -le 1 ]]; then
    ok "matcher core ${MATCHER_CORE} has no SMT sibling (SMT off or single-thread core)"
  else
    ALL_OFFLINE=1
    for sib in $(echo "${SIBLINGS}" | tr ',' '\n'); do
      [[ "${sib}" == "${MATCHER_CORE}" ]] && continue
      sib_online="/sys/devices/system/cpu/cpu${sib}/online"
      if [[ ! -r "${sib_online}" ]] || [[ "$(cat "${sib_online}")" != "0" ]]; then
        ALL_OFFLINE=0
      fi
    done
    if [[ "${ALL_OFFLINE}" -eq 1 ]]; then
      ok "matcher core ${MATCHER_CORE}'s SMT sibling(s) are offline"
    else
      fail "matcher core ${MATCHER_CORE}'s SMT sibling is online (thread_siblings_list=${SIBLINGS}) -- BLUEPRINT.md 2.1: 'leave the matcher core's SMT sibling empty', offline it (echo 0 > .../cpuN/online)"
    fi
  fi
else
  fail "cannot read ${SIBLING_PATH} to check matcher core's SMT sibling state"
fi

VERIFIED=1
if [[ "${#FAILURES[@]}" -gt 0 ]]; then
  VERIFIED=0
  echo "" >&2
  echo "== perfrun.sh: ${#FAILURES[@]} check(s) failed -- environment does NOT match BLUEPRINT.md 2.1/3.4 ==" >&2
  if [[ "${ALLOW_UNVERIFIED}" -eq 0 ]]; then
    echo "Refusing to produce a results file that would claim verified numbers." >&2
    echo "Fix the environment, or pass --allow-unverified for a local dev smoke run" >&2
    echo "(the output will be stamped verified:false and rejected by ci/latency_gate.sh)." >&2
    exit 1
  fi
  echo "--allow-unverified passed: continuing, output will be stamped verified:false." >&2
else
  echo "== perfrun.sh: all checks passed ==" >&2
fi

# --- locate binaries ---------------------------------------------------
if [[ -z "${BIN_DIR}" ]]; then
  for cand in "${REPO_ROOT}/build/release" "${REPO_ROOT}/build/dev" "${REPO_ROOT}/build"; do
    if [[ -x "${cand}/bench/micro_bench" && -x "${cand}/bench/replay_bench" ]]; then
      BIN_DIR="${cand}/bench"
      break
    fi
  done
fi
if [[ -z "${BIN_DIR}" || ! -x "${BIN_DIR}/micro_bench" || ! -x "${BIN_DIR}/replay_bench" ]]; then
  echo "perfrun.sh: could not find micro_bench/replay_bench (looked in ${BIN_DIR:-<default search>}); pass --bin-dir explicitly" >&2
  exit 1
fi
MICRO_BENCH="${BIN_DIR}/micro_bench"
REPLAY_BENCH="${BIN_DIR}/replay_bench"

# --- results output ------------------------------------------------------
TIMESTAMP="$(date -u +%Y%m%dT%H%M%SZ)"
if [[ -z "${OUT_DIR}" ]]; then
  OUT_DIR="${REPO_ROOT}/bench/results/${TIMESTAMP}"
fi
mkdir -p "${OUT_DIR}"

GIT_SHA="$(git -C "${REPO_ROOT}" rev-parse HEAD 2>/dev/null || echo unknown)"
GIT_DIRTY="$(git -C "${REPO_ROOT}" diff --quiet 2>/dev/null && echo clean || echo dirty)"
CPU_MODEL="$(grep -m1 'model name' /proc/cpuinfo 2>/dev/null | cut -d: -f2- | sed 's/^ //' || echo unknown)"
KERNEL="$(uname -r 2>/dev/null || echo unknown)"

FINGERPRINT_FILE="${OUT_DIR}/fingerprint.json"
cat > "${FINGERPRINT_FILE}" <<EOF
{
  "timestamp_utc": "${TIMESTAMP}",
  "git_sha": "${GIT_SHA}",
  "git_dirty": "${GIT_DIRTY}",
  "hostname": "$(hostname 2>/dev/null || echo unknown)",
  "cpu_model": "${CPU_MODEL}",
  "kernel": "${KERNEL}",
  "os": "${OS}",
  "gateway_core": ${GATEWAY_CORE},
  "matcher_core": ${MATCHER_CORE},
  "isolated_cores": "${ISOLATED}",
  "hugepages_2m_total": ${HUGEPAGES_TOTAL},
  "memlock_limit_kib": "${MEMLOCK_LIMIT}",
  "verified": $( [[ "${VERIFIED}" -eq 1 ]] && echo true || echo false )
}
EOF
echo "wrote ${FINGERPRINT_FILE}" >&2

# --- micro_bench: per-op-class steady-state numbers (mean/median, not
# tails -- see bench/micro_bench.cpp's own header for why tails come from
# replay_bench instead) ------------------------------------------------
# --benchmark_repetitions + --benchmark_report_aggregates_only=false: a
# single Google Benchmark run reports one aggregate real_time per
# benchmark, not a distribution. Repeating N times and keeping every
# repetition's own real_time gives ci/latency_gate.sh something to take
# p50/p99 across -- a repetition-level proxy for tail behavior, coarser
# than replay_bench's genuine per-call percentiles (see
# bench/micro_bench.cpp's header), but better than a single mean.
echo "== running micro_bench ==" >&2
"${MICRO_BENCH}" --benchmark_min_time="${MICRO_MIN_TIME}" \
    --benchmark_repetitions=15 \
    --benchmark_report_aggregates_only=false \
    --benchmark_format=json \
    --benchmark_out="${OUT_DIR}/micro_bench.json" \
    --benchmark_out_format=json

# --- replay_bench: true p50/p90/p99/p99.9/max ("e2e"), one run per
# standard mix, pinned to the topology above -----------------------------
for mix in add-heavy cancel-heavy cross-heavy; do
  echo "== running replay_bench mix=${mix} ==" >&2
  "${REPLAY_BENCH}" --ops="${OPS}" --rate="${RATE}" --mix="${mix}" --seed="${SEED}" \
      --gateway-core="${GATEWAY_CORE}" --matcher-core="${MATCHER_CORE}" \
      | tee "${OUT_DIR}/replay_${mix}.txt"
done

echo "" >&2
echo "== perfrun.sh: done. results in ${OUT_DIR} (verified=${VERIFIED}) ==" >&2

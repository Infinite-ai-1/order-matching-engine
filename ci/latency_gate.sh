#!/usr/bin/env bash
# latency_gate.sh -- CLAUDE.md "Latency regression gate": runs the bench
# suite (via tools/perfrun.sh) and compares p50/p99 per op class against
# bench/baselines.json with a 10% tolerance band. Regressions fail CI.
#
# Policy, straight from CLAUDE.md: "Never run the gate on shared/
# virtualized runners; if none is available, the gate is skipped loudly,
# not silently." This script treats two conditions as "no gate available,
# skip loudly" -- exit 0, but with an unmissable banner, never a quiet
# pass:
#   1. tools/perfrun.sh couldn't verify the environment against
#      BLUEPRINT.md 2.1/3.4 (unpinned topology, shared runner, no invariant
#      TSC, etc. -- see perfrun.sh's own checks).
#   2. bench/baselines.json is still status:"PENDING" (nothing verified to
#      compare against yet).
# Only once both a verified run AND a verified baseline exist does this
# script do a real comparison, which CAN fail the build (exit 1).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
BASELINES="${REPO_ROOT}/bench/baselines.json"

RESULTS_DIR=""
TOLERANCE_PCT=""
PERFRUN_ARGS=()

while [[ $# -gt 0 ]]; do
  case "$1" in
    --results) RESULTS_DIR="$2"; shift 2 ;;
    --tolerance-pct) TOLERANCE_PCT="$2"; shift 2 ;;
    --bin-dir) PERFRUN_ARGS+=(--bin-dir "$2"); shift 2 ;;
    -h|--help)
      echo "usage: ci/latency_gate.sh [--results DIR] [--tolerance-pct N] [--bin-dir DIR]"
      echo "  --results DIR   reuse an existing tools/perfrun.sh output dir instead of running it"
      exit 0 ;;
    *) echo "latency_gate.sh: unknown argument: $1" >&2; exit 2 ;;
  esac
done

if ! command -v jq >/dev/null 2>&1; then
  echo "latency_gate.sh: jq is required to parse bench/baselines.json and perfrun.sh's JSON output, but is not installed" >&2
  exit 1
fi

skip_loudly() {
  echo "" >&2
  echo "############################################################" >&2
  echo "# LATENCY GATE SKIPPED -- NOT A PASS, NOT A FAILURE" >&2
  echo "# Reason: $1" >&2
  echo "############################################################" >&2
  echo "" >&2
  exit 0
}

# --- baseline must exist and be verified first: no point running the
# (expensive, environment-sensitive) bench suite just to discover there's
# nothing to compare it against. -----------------------------------------
if [[ ! -f "${BASELINES}" ]]; then
  skip_loudly "bench/baselines.json does not exist"
fi
BASELINE_STATUS="$(jq -r '.status // "MISSING"' "${BASELINES}")"
if [[ "${BASELINE_STATUS}" != "VERIFIED" ]]; then
  skip_loudly "bench/baselines.json status is '${BASELINE_STATUS}', not VERIFIED -- $(jq -r '.note // "no note provided"' "${BASELINES}")"
fi
if [[ -n "${TOLERANCE_PCT}" ]]; then
  : # explicit override
else
  TOLERANCE_PCT="$(jq -r '.protocol.tolerance_pct // 10' "${BASELINES}")"
fi

# --- get a verified perfrun.sh result, either reused or freshly run ------
if [[ -z "${RESULTS_DIR}" ]]; then
  RESULTS_DIR="${REPO_ROOT}/bench/results/gate-$(date -u +%Y%m%dT%H%M%SZ)"
  echo "latency_gate.sh: running tools/perfrun.sh -> ${RESULTS_DIR}" >&2
  if ! "${SCRIPT_DIR}/../tools/perfrun.sh" --out "${RESULTS_DIR}" "${PERFRUN_ARGS[@]}"; then
    skip_loudly "tools/perfrun.sh could not verify this environment against BLUEPRINT.md 2.1/3.4 (unpinned topology, shared/virtualized runner, or similar -- see its output above); this is expected on any runner that isn't the designated bare-metal perf box"
  fi
fi

FINGERPRINT="${RESULTS_DIR}/fingerprint.json"
if [[ ! -f "${FINGERPRINT}" ]]; then
  skip_loudly "no fingerprint.json found in ${RESULTS_DIR} -- perfrun.sh did not complete"
fi
if [[ "$(jq -r '.verified' "${FINGERPRINT}")" != "true" ]]; then
  skip_loudly "${RESULTS_DIR}/fingerprint.json is stamped verified:false -- this run does not match BLUEPRINT.md's topology and cannot be gated on"
fi

echo "latency_gate.sh: verified run + verified baseline, comparing (tolerance=${TOLERANCE_PCT}%)" >&2

# --- extract observed p50/p99 per op class --------------------------------
# micro_bench: repetition-level proxy percentiles (see tools/perfrun.sh's
# own comment on this limitation) across the N raw (non-aggregate)
# repetitions Google Benchmark reported for each benchmark name.
declare -A NAME_TO_CLASS=(
  [BM_AddPassive]=add_passive
  [BM_CancelRandom]=cancel
  [BM_Cross1Level]=cross_1lvl
  [BM_AggressiveSweep3Levels]=sweep_3lvl
)

percentile_from_list() {
  # args: space-separated numbers (already sorted ascending), fraction (0..1)
  local -a vals=($1)
  local frac="$2"
  local n="${#vals[@]}"
  if [[ "${n}" -eq 0 ]]; then echo "0"; return; fi
  local idx
  idx=$(awk -v f="${frac}" -v n="${n}" 'BEGIN { i = int(f * (n - 1)); print i }')
  echo "${vals[$idx]}"
}

declare -A OBSERVED_P50
declare -A OBSERVED_P99

MICRO_JSON="${RESULTS_DIR}/micro_bench.json"
if [[ -f "${MICRO_JSON}" ]]; then
  for bm_name in "${!NAME_TO_CLASS[@]}"; do
    class="${NAME_TO_CLASS[${bm_name}]}"
    samples_sorted="$(jq -r --arg n "${bm_name}" \
        '[.benchmarks[] | select(.run_type=="iteration" and .name==$n) | .real_time] | sort | @sh' \
        "${MICRO_JSON}" | tr -d "'")"
    if [[ -z "${samples_sorted}" ]]; then
      echo "latency_gate.sh: WARNING -- no repetition samples for ${bm_name} in ${MICRO_JSON}, skipping ${class}" >&2
      continue
    fi
    OBSERVED_P50[${class}]="$(percentile_from_list "${samples_sorted}" 0.50)"
    OBSERVED_P99[${class}]="$(percentile_from_list "${samples_sorted}" 0.99)"
  done
else
  echo "latency_gate.sh: WARNING -- ${MICRO_JSON} not found, micro_bench op classes will be skipped" >&2
fi

for mix_class in "add-heavy:e2e_add_heavy" "cancel-heavy:e2e_cancel_heavy" "cross-heavy:e2e_cross_heavy"; do
  mix="${mix_class%%:*}"
  class="${mix_class##*:}"
  replay_file="${RESULTS_DIR}/replay_${mix}.txt"
  if [[ ! -f "${replay_file}" ]]; then
    echo "latency_gate.sh: WARNING -- ${replay_file} not found, skipping ${class}" >&2
    continue
  fi
  # "corrected  p50=   215.0ns p90=   449.2ns p99=3204975.0ns ..." -- the
  # %8.1f field width right-pads with spaces after '=', so the value must
  # be trimmed, not assumed adjacent to '='. Note "p50"/"p90" themselves
  # contain digits, so a bare [0-9.]+ scan over the whole match (rather
  # than an anchored sed strip of the known "pNN=" prefix) would also pick
  # up those label digits.
  line="$(grep '^corrected' "${replay_file}")"
  OBSERVED_P50[${class}]="$(echo "${line}" | grep -oE 'p50=[[:space:]]*[0-9.]+ns' | sed -E 's/^p50=[[:space:]]*//; s/ns$//')"
  OBSERVED_P99[${class}]="$(echo "${line}" | grep -oE '(^|[^.0-9])p99=[[:space:]]*[0-9.]+ns' | sed -E 's/^.*p99=[[:space:]]*//; s/ns$//')"
done

# --- compare against baseline ± tolerance ---------------------------------
FAILED=0
printf "%-18s %12s %12s %10s   %12s %12s %10s\n" \
    "op_class" "base_p50" "obs_p50" "delta%" "base_p99" "obs_p99" "delta%"
for class in add_passive cancel cross_1lvl sweep_3lvl e2e_add_heavy e2e_cancel_heavy e2e_cross_heavy; do
  base_p50="$(jq -r --arg c "${class}" '.op_classes[$c].p50_ns' "${BASELINES}")"
  base_p99="$(jq -r --arg c "${class}" '.op_classes[$c].p99_ns' "${BASELINES}")"
  obs_p50="${OBSERVED_P50[${class}]:-}"
  obs_p99="${OBSERVED_P99[${class}]:-}"

  if [[ -z "${obs_p50}" || -z "${obs_p99}" || "${base_p50}" == "null" || "${base_p99}" == "null" ]]; then
    printf "%-18s %12s %12s %10s   %12s %12s %10s\n" "${class}" "${base_p50}" "${obs_p50:-n/a}" "n/a" "${base_p99}" "${obs_p99:-n/a}" "n/a"
    continue
  fi

  d50="$(awk -v b="${base_p50}" -v o="${obs_p50}" 'BEGIN { printf "%.1f", (o - b) / b * 100 }')"
  d99="$(awk -v b="${base_p99}" -v o="${obs_p99}" 'BEGIN { printf "%.1f", (o - b) / b * 100 }')"
  printf "%-18s %12s %12s %9s%%   %12s %12s %9s%%\n" "${class}" "${base_p50}" "${obs_p50}" "${d50}" "${base_p99}" "${obs_p99}" "${d99}"

  over_tol_50="$(awk -v d="${d50}" -v t="${TOLERANCE_PCT}" 'BEGIN { print (d > t) ? 1 : 0 }')"
  over_tol_99="$(awk -v d="${d99}" -v t="${TOLERANCE_PCT}" 'BEGIN { print (d > t) ? 1 : 0 }')"
  if [[ "${over_tol_50}" -eq 1 || "${over_tol_99}" -eq 1 ]]; then
    echo "  ^ REGRESSION: ${class} exceeds +${TOLERANCE_PCT}% tolerance" >&2
    FAILED=1
  fi
done

if [[ "${FAILED}" -eq 1 ]]; then
  echo "" >&2
  echo "latency_gate.sh: FAILED -- one or more op classes regressed beyond the ${TOLERANCE_PCT}% tolerance band." >&2
  echo "If this regression is an intentional, understood tradeoff, or the numbers above are an" >&2
  echo "improvement, update bench/baselines.json in the SAME PR (CLAUDE.md's own rule)." >&2
  exit 1
fi

echo "" >&2
echo "latency_gate.sh: PASSED -- within ${TOLERANCE_PCT}% tolerance of bench/baselines.json." >&2

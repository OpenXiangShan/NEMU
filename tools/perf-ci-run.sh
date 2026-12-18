#!/usr/bin/env bash
#***************************************************************************************
# Copyright (c) 2026 Institute of Computing Technology, Chinese Academy of Sciences
#
# NEMU is licensed under Mulan PSL v2.
# You can use this software according to the terms and conditions of the Mulan PSL v2.
# You may obtain a copy of Mulan PSL v2 at:
#          http://license.coscl.org.cn/MulanPSL2
#
# THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
# EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
# MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
#
# See the Mulan PSL v2 for more details.
#**************************************************************************************/

set -euo pipefail

target_id=""
target_name=""
defconfig=""
suite="default"
mode="all"
workloads=""
dynamorio_dir=""
out_dir=""
use_runner=false
extra_defconfig=""
extra_label=""
extra_jit=false
base_sha=""
base_ref=""
repeats=3
repo_dir=""

usage() {
  cat <<'EOF'
Usage: tools/perf-ci-run.sh --id ID --name NAME --defconfig DEFCONFIG
                            --suite SUITE --workloads DIR --out-dir DIR [options]

Build and benchmark one CI performance target, optionally measuring the PR
base commit in parallel on the same host for paired DynamoRIO comparison, and
optionally measuring an accelerated defconfig (e.g. FastREF).

Options:
  --id ID                   Target identifier (e.g. xs, ref_so, xsai_blas).
  --name NAME               Display name for logs (e.g. "XS Interpreter").
  --defconfig NAME          Defconfig to build and benchmark.
  --suite SUITE             Workload suite: default or xsai-blas.
  --mode MODE               Execution mode: all (default), dr, or native.
                            - all:    writes performance_<id>.tsv (+ baseline/extra)
                            - dr:     writes performance_<id>_dr.tsv (+ baseline)
                            - native: writes performance_<id>_native.tsv (+ extra)
  --workloads DIR           Workload directory.
  --dynamorio-dir DIR       Extracted DynamoRIO directory (required unless --mode native).
  --out-dir DIR             Output directory for TSV metrics.
  --use-runner              Benchmark via tools/ref-so-runner/runner (Ref SO mode).
  --extra-defconfig NAME    Optional accelerated defconfig (e.g. FastREF).
  --extra-label LABEL       Display label for the accelerated target.
  --extra-jit               Enable CONFIG_RISCV_JIT=y for the extra target.
  --base-sha SHA            PR base commit SHA for paired same-host baseline DR.
  --base-ref REF            PR base branch name (informational).
  --repeats N               Number of native repetitions for median (default: 3).
  --repo-dir DIR            Repository root (default: current directory).
  -h, --help                Show this help.
EOF
}

require_value() {
  if [ "$#" -lt 2 ] || [ -z "$2" ]; then
    echo "Missing value for $1" >&2
    exit 2
  fi
}

while [ "$#" -gt 0 ]; do
  case "$1" in
    --id)
      require_value "$@"
      target_id="$2"
      shift 2
      ;;
    --name)
      require_value "$@"
      target_name="$2"
      shift 2
      ;;
    --defconfig)
      require_value "$@"
      defconfig="$2"
      shift 2
      ;;
    --suite)
      require_value "$@"
      suite="$2"
      shift 2
      ;;
    --mode)
      require_value "$@"
      mode="$2"
      shift 2
      ;;
    --workloads)
      require_value "$@"
      workloads="$2"
      shift 2
      ;;
    --dynamorio-dir)
      if [ "$#" -lt 2 ]; then
        echo "Missing value for $1" >&2
        exit 2
      fi
      dynamorio_dir="$2"
      shift 2
      ;;
    --out-dir)
      require_value "$@"
      out_dir="$2"
      shift 2
      ;;
    --use-runner)
      use_runner=true
      shift
      ;;
    --extra-defconfig)
      if [ "$#" -lt 2 ]; then
        echo "Missing value for $1" >&2
        exit 2
      fi
      extra_defconfig="$2"
      shift 2
      ;;
    --extra-label)
      if [ "$#" -lt 2 ]; then
        echo "Missing value for $1" >&2
        exit 2
      fi
      extra_label="$2"
      shift 2
      ;;
    --extra-jit)
      extra_jit=true
      shift
      ;;
    --base-sha)
      if [ "$#" -lt 2 ]; then
        echo "Missing value for $1" >&2
        exit 2
      fi
      base_sha="$2"
      shift 2
      ;;
    --base-ref)
      if [ "$#" -lt 2 ]; then
        echo "Missing value for $1" >&2
        exit 2
      fi
      base_ref="$2"
      shift 2
      ;;
    --repeats)
      require_value "$@"
      repeats="$2"
      shift 2
      ;;
    --repo-dir)
      require_value "$@"
      repo_dir="$2"
      shift 2
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      echo "Unknown argument: $1" >&2
      usage >&2
      exit 2
      ;;
  esac
done

case "$mode" in
  all|dr|native)
    ;;
  *)
    echo "Invalid --mode value: $mode (expected all, dr, or native)" >&2
    exit 2
    ;;
esac

if [ -z "$target_id" ] || [ -z "$target_name" ] || [ -z "$defconfig" ] ||
   [ -z "$workloads" ] || [ -z "$out_dir" ]; then
  echo "Missing required arguments." >&2
  usage >&2
  exit 2
fi

if [ "$mode" != "native" ] && [ -z "$dynamorio_dir" ]; then
  echo "--dynamorio-dir is required when --mode is $mode" >&2
  exit 2
fi

if ! [[ "$repeats" =~ ^[1-9][0-9]*$ ]]; then
  echo "Invalid --repeats value: $repeats" >&2
  exit 2
fi

repo_dir="${repo_dir:-$PWD}"
repo_dir=$(realpath "$repo_dir")
workloads=$(realpath "$workloads")
if [ "$mode" != "native" ]; then
  dynamorio_dir=$(realpath "$dynamorio_dir")
fi
out_dir=$(realpath -m "$out_dir")
benchmark_script="${repo_dir}/tools/perf-benchmark.sh"

if [ ! -x "$benchmark_script" ]; then
  echo "Benchmark script not found or not executable: $benchmark_script" >&2
  exit 1
fi

mkdir -p "$out_dir"

case "$mode" in
  all)
    curr_tsv="${out_dir}/performance_${target_id}.tsv"
    ;;
  dr)
    curr_tsv="${out_dir}/performance_${target_id}_dr.tsv"
    ;;
  native)
    curr_tsv="${out_dir}/performance_${target_id}_native.tsv"
    ;;
esac
base_tsv="${out_dir}/baseline_${target_id}.tsv"
extra_tsv="${out_dir}/performance_${target_id}_extra.tsv"

rm -f "$curr_tsv"
if [ "$mode" != "native" ]; then
  rm -f "$base_tsv"
fi
if [ "$mode" != "dr" ]; then
  rm -f "$extra_tsv"
fi

baseline_parent=""
baseline_dir=""
baseline_created=false

cleanup_baseline() {
  if [ "$baseline_created" = true ] && [ -n "$baseline_dir" ]; then
    if git -C "$repo_dir" worktree remove --force "$baseline_dir" >/dev/null 2>&1; then
      baseline_created=false
    else
      echo "Warning: failed to remove temporary baseline worktree: $baseline_dir" >&2
    fi
  fi
  if [ "$baseline_created" = false ] && [ -n "$baseline_parent" ] && [ -d "$baseline_parent" ]; then
    rmdir "$baseline_parent" >/dev/null 2>&1 || rm -rf "$baseline_parent"
    baseline_parent=""
  fi
}

trap cleanup_baseline EXIT

common_args=(
  --defconfig "$defconfig"
  --workloads "$workloads"
  --suite "$suite"
)
if [ "$mode" != "native" ]; then
  common_args+=(--dynamorio-dir "$dynamorio_dir")
fi
if [ "$use_runner" = true ]; then
  common_args+=(
    --binary "${repo_dir}/tools/ref-so-runner/runner"
    --runner-arg --fail-on-max-instructions
  )
fi

run_baseline=false
base_extra_args=()

if [ "$mode" != "native" ] && [ -n "$base_sha" ]; then
  if [ -n "${GITHUB_ACTIONS:-}" ]; then
    git config --global --add safe.directory "$repo_dir"
  fi

  echo "Preparing perf baseline from commit ${base_sha}${base_ref:+ (${base_ref})}"
  if ! git -C "$repo_dir" cat-file -e "${base_sha}^{commit}" 2>/dev/null; then
    git -C "$repo_dir" fetch --depth=1 origin "$base_sha"
  fi
  tmp_root="${RUNNER_TEMP:-${TMPDIR:-/tmp}}"
  baseline_parent=$(mktemp -d "${tmp_root%/}/nemu-perf-baseline.XXXXXX")
  baseline_dir="${baseline_parent}/worktree"
  if [ -n "${GITHUB_ACTIONS:-}" ]; then
    git config --global --add safe.directory "$baseline_dir"
  fi
  git -C "$repo_dir" worktree add --detach "$baseline_dir" "$base_sha"
  baseline_created=true
  git -C "$baseline_dir" submodule update --init --recursive --depth=1

  # Reuse pre-populated resource/ source checkouts in the baseline worktree to
  # avoid redundant external git clones during paired builds.
  for res_rel in resource/softfloat/repo resource/LibCheckpoint resource/gcpt_restore; do
    if [ -d "${repo_dir}/${res_rel}" ] && [ ! -L "${repo_dir}/${res_rel}" ] && [ ! -e "${baseline_dir}/${res_rel}" ]; then
      mkdir -p "$(dirname "${baseline_dir}/${res_rel}")"
      cp -a "${repo_dir}/${res_rel}" "${baseline_dir}/${res_rel}"
      git -c safe.directory='*' -C "${baseline_dir}/${res_rel}" clean -fdx >/dev/null 2>&1 || true
    fi
  done

  if [ -f "${baseline_dir}/configs/${defconfig}" ]; then
    run_baseline=true
  elif [ "$defconfig" = "riscv64-xs-ref-perf_defconfig" ] &&
       [ -x "${baseline_dir}/tools/ref-so-runner/gen-xs-ref-perf-defconfig.sh" ]; then
    run_baseline=true
    base_extra_args=(--defconfig-gen-script
      "$(realpath "${baseline_dir}/tools/ref-so-runner/gen-xs-ref-perf-defconfig.sh")")
  else
    echo "Skipping baseline comparison: ${defconfig} is not available in ${base_sha}" >&2
    cleanup_baseline
  fi
fi

if [ "$mode" = "native" ]; then
  "$benchmark_script" --repo-dir "$repo_dir" "${common_args[@]}" \
    --native-only --repeats "$repeats" \
    --title "Current Native - ${target_name}" \
    --metrics-output "$curr_tsv"
elif [ "$run_baseline" = true ]; then
  # Build both targets upfront, then run Current and Baseline DynamoRIO in parallel
  # on the same host to eliminate cross-runner drift.
  "$benchmark_script" --repo-dir "$repo_dir" "${common_args[@]}" --build-only
  "$benchmark_script" --repo-dir "$baseline_dir" "${common_args[@]}" \
    ${base_extra_args[@]+"${base_extra_args[@]}"} \
    --build-only

  half_jobs=$(( ($(nproc) + 1) / 2 ))
  "$benchmark_script" --repo-dir "$repo_dir" "${common_args[@]}" \
    --skip-build --dr-only --dr-jobs "$half_jobs" \
    --title "Current - ${target_name}" \
    --metrics-output "$curr_tsv" &
  cur_pid=$!

  "$benchmark_script" --repo-dir "$baseline_dir" "${common_args[@]}" \
    --skip-build --dr-only --dr-jobs "$half_jobs" \
    --title "Baseline - ${target_name}" \
    --metrics-output "$base_tsv" &
  base_pid=$!

  cur_rc=0
  base_rc=0
  wait "$cur_pid" || cur_rc=$?
  wait "$base_pid" || base_rc=$?
  if [ "$cur_rc" -ne 0 ] || [ "$base_rc" -ne 0 ]; then
    echo "Parallel DynamoRIO run failed (current=${cur_rc}, baseline=${base_rc})" >&2
    exit 1
  fi

  cleanup_baseline

  if [ "$mode" = "all" ]; then
    # Run native median strictly serially on an idle host.
    "$benchmark_script" --repo-dir "$repo_dir" "${common_args[@]}" \
      --skip-build --native-only --repeats "$repeats" \
      --title "Current Native - ${target_name}" \
      --merge-metrics "$curr_tsv" \
      --metrics-output "$curr_tsv"
  fi
elif [ "$mode" = "dr" ]; then
  "$benchmark_script" --repo-dir "$repo_dir" "${common_args[@]}" \
    --dr-only --dr-jobs "$(nproc)" \
    --title "Current - ${target_name}" \
    --metrics-output "$curr_tsv"
else
  "$benchmark_script" --repo-dir "$repo_dir" "${common_args[@]}" \
    --dr-jobs "$(nproc)" --repeats "$repeats" \
    --title "Current - ${target_name}" \
    --metrics-output "$curr_tsv"
fi

if [ "$mode" != "dr" ] && [ -n "$extra_defconfig" ]; then
  extra_args=(
    --repo-dir "$repo_dir"
    --defconfig "$extra_defconfig"
    --workloads "$workloads"
    --suite "$suite"
    --native-only
    --repeats "$repeats"
    --title "${target_name} - ${extra_label:-Extra}"
    --metrics-output "$extra_tsv"
  )
  if [ "$extra_jit" = true ]; then
    extra_args+=(--jit)
  fi
  if [ "$use_runner" = true ]; then
    extra_args+=(
      --binary "${repo_dir}/tools/ref-so-runner/runner"
      --runner-arg --fast
      --runner-arg --fail-on-max-instructions
    )
  fi
  "$benchmark_script" "${extra_args[@]}"
fi

if [ ! -s "$curr_tsv" ]; then
  echo "Expected current metrics TSV not produced: $curr_tsv" >&2
  exit 1
fi
if [ "$run_baseline" = true ] && [ ! -s "$base_tsv" ]; then
  echo "Expected baseline metrics TSV not produced: $base_tsv" >&2
  exit 1
fi
if [ "$mode" != "dr" ] && [ -n "$extra_defconfig" ] && [ ! -s "$extra_tsv" ]; then
  echo "Expected extra metrics TSV not produced: $extra_tsv" >&2
  exit 1
fi

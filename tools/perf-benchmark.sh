#!/usr/bin/env bash
#***************************************************************************************
# Copyright (c) 2026 Institute of Computing Technology, Chinese Academy of Sciences
#
# NEMU is licensed under Mulan PSL v2.
# You can use this software according to the terms and conditions of the Mulan PSL v2.
# You may obtain a copy of the Mulan PSL v2 at:
#          http://license.coscl.org.cn/MulanPSL2
#
# THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
# EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
# MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
#
# See the Mulan PSL v2 for more details.
#**************************************************************************************/

set -euo pipefail

export NEMU_HOME="${NEMU_HOME:-$PWD}"

defconfig=""
title=""
repo_dir=""
workloads="${CI_WORKLOADS:-./workloads}"
dynamorio_dir="DynamoRIO-Linux-11.3.0-1"
output=""
metrics_output=""
merge_metrics=""
include_linux=true
suite="default"
binary=""
runner_args=()
build_only=false
skip_build=false
dr_only=false
native_only=false
enable_jit=false
native_repeats=""
dr_jobs=""
defconfig_patch=""
defconfig_gen_script=""
patched_defconfig=""
defconfig_backup=""
defconfig_backup_dir=""
prepared_defconfig_target=""

usage() {
  cat <<'EOF'
Usage: tools/perf-benchmark.sh --defconfig DEFCONFIG [options]

Build one NEMU defconfig, run the CI performance workload set, and emit a
markdown table and/or TSV metrics file for that build.

Options:
  --defconfig NAME      Defconfig to build, such as riscv64-xs_defconfig.
  --title TITLE         Markdown section title. Defaults to the defconfig name.
  --workloads DIR       Workload directory. Defaults to $CI_WORKLOADS or ./workloads.
  --dynamorio-dir DIR   Extracted DynamoRIO directory.
  --output FILE         Optional markdown report path (defaults to performance_results.md
                        when --metrics-output is not set).
  --metrics-output FILE Optional TSV metrics output for CI comparison.
  --merge-metrics FILE  Merge native/DR metrics into an existing metrics TSV (must exist).
  --repo-dir DIR        NEMU repository directory. Defaults to the current dir.
  --binary FILE         Executable to benchmark. Defaults to build/riscv64-nemu-interpreter.
  --runner-arg ARG      Extra argument passed to --binary before -b IMAGE (repeatable).
  --suite NAME          Workload suite to run: default or xsai-blas.
  --build-only          Build the target binary and exit without running workloads.
  --skip-build          Reuse an already-built binary without rebuilding.
  --dr-only             Run only DynamoRIO instruction counting (skip native runs).
  --native-only         Run only native throughput measurements (skip DynamoRIO).
  --jit                 Enable CONFIG_RISCV_JIT=y (and NEMU_JIT=1) for this build.
  --repeats N           Native repetitions per workload (default: 1; 3 with --native-only).
  --dr-jobs N           Parallel workers for DynamoRIO runs (default: nproc).
  --defconfig-patch FILE
                        Apply a patch to configs/DEFCONFIG before building.
  --defconfig-gen-script FILE
                        Generate configs/DEFCONFIG before building.
  --no-linux            Skip the linux/hello system workload.
  -h, --help            Show this help.
EOF
}

cleanup() {
  if [ -n "$defconfig_backup" ] && [ -n "$patched_defconfig" ] && [ -f "$defconfig_backup" ]; then
    cp "$defconfig_backup" "$patched_defconfig"
  elif [ -n "$patched_defconfig" ] && [ -f "$patched_defconfig" ]; then
    rm -f "$patched_defconfig"
  fi
  if [ -n "$defconfig_backup_dir" ] && [ -d "$defconfig_backup_dir" ]; then
    rm -rf "$defconfig_backup_dir"
  fi
}

require_value() {
  if [ "$#" -lt 2 ] || [ -z "$2" ]; then
    echo "Missing value for $1" >&2
    exit 2
  fi
}

while [ "$#" -gt 0 ]; do
  case "$1" in
    --defconfig)
      require_value "$@"
      defconfig="$2"
      shift 2
      ;;
    --title)
      require_value "$@"
      title="$2"
      shift 2
      ;;
    --workloads)
      require_value "$@"
      workloads="$2"
      shift 2
      ;;
    --dynamorio-dir)
      require_value "$@"
      dynamorio_dir="$2"
      shift 2
      ;;
    --output)
      require_value "$@"
      output="$2"
      shift 2
      ;;
    --metrics-output)
      require_value "$@"
      metrics_output="$2"
      shift 2
      ;;
    --merge-metrics)
      require_value "$@"
      merge_metrics="$2"
      shift 2
      ;;
    --repo-dir)
      require_value "$@"
      repo_dir="$2"
      shift 2
      ;;
    --binary)
      require_value "$@"
      binary="$2"
      shift 2
      ;;
    --runner-arg)
      require_value "$@"
      runner_args+=("$2")
      shift 2
      ;;
    --suite)
      require_value "$@"
      suite="$2"
      shift 2
      ;;
    --build-only)
      build_only=true
      shift
      ;;
    --skip-build)
      skip_build=true
      shift
      ;;
    --dr-only)
      dr_only=true
      shift
      ;;
    --native-only)
      native_only=true
      shift
      ;;
    --jit)
      enable_jit=true
      shift
      ;;
    --repeats)
      require_value "$@"
      native_repeats="$2"
      shift 2
      ;;
    --dr-jobs)
      require_value "$@"
      dr_jobs="$2"
      shift 2
      ;;
    --defconfig-patch)
      require_value "$@"
      defconfig_patch="$2"
      shift 2
      ;;
    --defconfig-gen-script)
      require_value "$@"
      defconfig_gen_script="$2"
      shift 2
      ;;
    --no-linux)
      include_linux=false
      shift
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

if [ -z "$defconfig" ]; then
  echo "Missing required --defconfig" >&2
  usage >&2
  exit 2
fi

if [ "$build_only" = true ] && [ "$skip_build" = true ]; then
  echo "Use either --build-only or --skip-build, not both" >&2
  exit 2
fi

if [ "$dr_only" = true ] && [ "$native_only" = true ]; then
  echo "Use either --dr-only or --native-only, not both" >&2
  exit 2
fi

if [ -z "$native_repeats" ]; then
  if [ "$native_only" = true ]; then
    native_repeats=3
  else
    native_repeats=1
  fi
fi

if ! [[ "$native_repeats" =~ ^[1-9][0-9]*$ ]]; then
  echo "Invalid --repeats value: $native_repeats" >&2
  exit 2
fi

if [ -z "$dr_jobs" ]; then
  dr_jobs="$(nproc)"
fi

if ! [[ "$dr_jobs" =~ ^[1-9][0-9]*$ ]]; then
  echo "Invalid --dr-jobs value: $dr_jobs" >&2
  exit 2
fi

if [ -z "$output" ] && [ -z "$metrics_output" ] && [ "$build_only" = false ]; then
  output="performance_results.md"
fi

repo_dir="${repo_dir:-$PWD}"
repo_dir=$(realpath "$repo_dir")
if [ "$build_only" = false ]; then
  workloads=$(realpath "$workloads")
fi
if [ "$build_only" = false ] && [ "$native_only" = false ]; then
  dynamorio_dir=$(realpath "$dynamorio_dir")
fi
if [ -n "$output" ]; then
  output=$(realpath -m "$output")
fi
if [ -n "$metrics_output" ]; then
  metrics_output=$(realpath -m "$metrics_output")
fi
if [ -n "$merge_metrics" ]; then
  if [ ! -f "$merge_metrics" ]; then
    echo "Merge metrics file not found: $merge_metrics" >&2
    exit 1
  fi
  merge_metrics=$(realpath "$merge_metrics")
fi
if [ -n "$defconfig_patch" ]; then
  defconfig_patch=$(realpath "$defconfig_patch")
fi
if [ -n "$defconfig_gen_script" ]; then
  defconfig_gen_script=$(realpath "$defconfig_gen_script")
fi
export NEMU_HOME="$repo_dir"

if [ -z "$title" ]; then
  title="$defconfig"
fi

drrun="${dynamorio_dir}/bin64/drrun"
inscount="${dynamorio_dir}/samples/bin64/libinscount.so"

binary="${binary:-${repo_dir}/build/riscv64-nemu-interpreter}"
binary=$(realpath -m "$binary")

if [ "$build_only" = false ] && [ "$native_only" = false ]; then
  if [ ! -x "$drrun" ]; then
    echo "DynamoRIO drrun not found or not executable: $drrun" >&2
    exit 1
  fi
  if [ ! -f "$inscount" ]; then
    echo "DynamoRIO inscount client not found: $inscount" >&2
    exit 1
  fi
fi

if [ -n "$defconfig_patch" ] && [ ! -f "$defconfig_patch" ]; then
  echo "Defconfig patch not found: $defconfig_patch" >&2
  exit 1
fi

if [ -n "$defconfig_gen_script" ] && [ ! -x "$defconfig_gen_script" ]; then
  echo "Defconfig generation script not found or not executable: $defconfig_gen_script" >&2
  exit 1
fi

case "$suite" in
  default|xsai-blas)
    ;;
  *)
    echo "Unknown workload suite: $suite" >&2
    exit 1
    ;;
esac

if [ -n "$defconfig_patch" ] && [ -n "$defconfig_gen_script" ]; then
  echo "Use either --defconfig-patch or --defconfig-gen-script, not both" >&2
  exit 1
fi

trap cleanup EXIT

PERF_CC_OPT_FLAGS="-march=x86-64-v3 -mtune=generic -ftree-vectorize"

configure_perf_flags() {
  sed -i 's/CONFIG_CC_NATIVE_ARCH=y/# CONFIG_CC_NATIVE_ARCH is not set/g' .config
  if [ "$enable_jit" = true ]; then
    sed -i 's/^# CONFIG_RISCV_JIT is not set/CONFIG_RISCV_JIT=y/' .config
    grep -qx 'CONFIG_RISCV_JIT=y' .config || echo 'CONFIG_RISCV_JIT=y' >> .config
  fi
  # Re-sync include/config/auto.conf so Makefile observes disabled CONFIG_CC_NATIVE_ARCH.
  ./tools/kconfig/build/conf -s --syncconfig Kconfig
  if grep -qx 'CONFIG_CC_NATIVE_ARCH=y' include/config/auto.conf; then
    echo "Failed to disable CONFIG_CC_NATIVE_ARCH in include/config/auto.conf" >&2
    exit 1
  fi
  if [ "$enable_jit" = true ] && ! grep -qx 'CONFIG_RISCV_JIT=y' include/config/auto.conf; then
    echo "Failed to enable CONFIG_RISCV_JIT in include/config/auto.conf" >&2
    exit 1
  fi
}

prepare_existing_defconfig_update() {
  prepared_defconfig_target="$repo_dir/configs/$defconfig"

  if [ ! -f "$prepared_defconfig_target" ]; then
    echo "Defconfig not found: $prepared_defconfig_target" >&2
    exit 1
  fi

  if [ -z "$defconfig_backup" ]; then
    defconfig_backup_dir=$(mktemp -d)
    defconfig_backup="$defconfig_backup_dir/$(basename "$prepared_defconfig_target")"
    patched_defconfig="$prepared_defconfig_target"
    cp "$prepared_defconfig_target" "$defconfig_backup"
  fi
}

apply_defconfig_patch() {
  prepare_existing_defconfig_update
  if ! command -v patch >/dev/null 2>&1; then
    echo "patch command not found" >&2
    exit 1
  fi

  if ! patch --dry-run --silent -d "$repo_dir" -p1 < "$defconfig_patch" >/dev/null; then
    echo "Failed to apply defconfig patch: $defconfig_patch" >&2
    exit 1
  fi
  patch --batch --silent -d "$repo_dir" -p1 < "$defconfig_patch" >/dev/null
}

prepare_generated_defconfig() {
  prepared_defconfig_target="$repo_dir/configs/$defconfig"

  if [ -z "$patched_defconfig" ]; then
    patched_defconfig="$prepared_defconfig_target"
    if [ -f "$prepared_defconfig_target" ]; then
      defconfig_backup_dir=$(mktemp -d)
      defconfig_backup="$defconfig_backup_dir/$(basename "$prepared_defconfig_target")"
      cp "$prepared_defconfig_target" "$defconfig_backup"
    fi
  fi
}

apply_defconfig_gen_script() {
  prepare_generated_defconfig
  "$defconfig_gen_script" "$prepared_defconfig_target"
}

build_perf_binary() {
  make clean-all
  if [ -n "$defconfig_patch" ]; then
    apply_defconfig_patch
  fi
  if [ -n "$defconfig_gen_script" ]; then
    apply_defconfig_gen_script
  fi
  make "$defconfig"
  configure_perf_flags
  existing_opt_flags=$(sed -nE 's/^CONFIG_CC_OPT_FLAGS="(.*)"$/\1/p' include/config/auto.conf)
  effective_opt_flags="${existing_opt_flags:+${existing_opt_flags} }${PERF_CC_OPT_FLAGS}"
  # Pass CONFIG_CC_OPT_FLAGS unquoted on the make command line so both current
  # and historical baseline Makefiles apply multi-word flags without quote errors.
  make -j "$(nproc)" CONFIG_CC_OPT_FLAGS="$effective_opt_flags"
  if [ "$(basename "$binary")" = "runner" ] && [ -f "$(dirname "$binary")/runner.c" ]; then
    make -C "$(dirname "$binary")"
  fi
  if [ ! -x "$binary" ]; then
    echo "Benchmark binary not found or not executable: $binary" >&2
    exit 1
  fi
}

cd "$repo_dir"

if [ "$skip_build" = false ]; then
  build_perf_binary
elif [ ! -x "$binary" ]; then
  echo "Benchmark binary not found or not executable: $binary" >&2
  exit 1
fi

if [ "$build_only" = true ]; then
  exit 0
fi

python3 - \
  "$title" \
  "$defconfig" \
  "$binary" \
  "$workloads" \
  "$suite" \
  "$include_linux" \
  "$drrun" \
  "$inscount" \
  "$output" \
  "$metrics_output" \
  "$merge_metrics" \
  "$dr_only" \
  "$native_only" \
  "$native_repeats" \
  "$dr_jobs" \
  -- \
  ${runner_args[@]+"${runner_args[@]}"} <<'PY'
import concurrent.futures
import csv
import os
import re
import statistics
import subprocess
import sys
from pathlib import Path

sep_idx = sys.argv.index("--")
fixed_args = sys.argv[1:sep_idx]
runner_args = sys.argv[sep_idx + 1 :]

(
    title,
    defconfig,
    binary,
    workloads_dir,
    suite,
    include_linux_str,
    drrun,
    inscount,
    output_path,
    metrics_output_path,
    merge_metrics_path,
    dr_only_str,
    native_only_str,
    native_repeats_str,
    dr_jobs_str,
) = fixed_args

include_linux = include_linux_str == "true"
dr_only = dr_only_str == "true"
native_only = native_only_str == "true"
native_repeats = int(native_repeats_str)
dr_jobs = int(dr_jobs_str)
workloads_root = Path(workloads_dir)

DEFAULT_SINGLE_TESTS = [
    ("bitmanip.bin", "am/misc-tests/bin/bitmanip.bin"),
    ("coremark-riscv64-xs-rv64gc-o2.bin", "am/coremark/bin/coremark-riscv64-xs-rv64gc-o2.bin"),
    ("coremark-riscv64-xs-rv64gc-o3.bin", "am/coremark/bin/coremark-riscv64-xs-rv64gc-o3.bin"),
    ("coremark-riscv64-xs-rv64gcb-o3.bin", "am/coremark/bin/coremark-riscv64-xs-rv64gcb-o3.bin"),
    ("amtest-riscv64-xs.bin", "am/misc-tests/bin/amtest-riscv64-xs.bin"),
    ("aliastest-riscv64-xs.bin", "am/misc-tests/bin/aliastest-riscv64-xs.bin"),
    ("softprefetchtest-riscv64-xs.bin", "am/misc-tests/bin/softprefetchtest-riscv64-xs.bin"),
    ("zacas-riscv64-xs.bin", "am/misc-tests/bin/zacas-riscv64-xs.bin"),
]

RVV_SUITE_TESTS = [
    "am/riscv-vector-tests/bin/vfadd.vf-0.bin",
    "am/riscv-vector-tests/bin/vfsub.vf-0.bin",
    "am/riscv-vector-tests/bin/vslide1down.vx-0.bin",
    "am/riscv-vector-tests/bin/vor.vi-0.bin",
    "am/riscv-vector-tests/bin/vlse32.v-0.bin",
    "am/riscv-vector-tests/bin/vluxei32.v-0.bin",
    "am/riscv-vector-tests/bin/vsuxei32.v-0.bin",
    "am/riscv-vector-tests/bin/vlsseg4e32.v-0.bin",
]

RVH_SUITE_TESTS = [
    "linux/kvmtool/fw_payload.bin",
]

XSAI_BLAS_TESTS = [
    ("gemm_i8_f32_case8", "bin/gemm_i8_f32_case8.bin"),
    ("gemm_tile_stream", "bin/gemm_tile_stream.bin"),
]

# Ordered list of (row_name, [rel_paths], is_suite)
rows_spec = []
if suite == "default":
    for name, rel in DEFAULT_SINGLE_TESTS:
        rows_spec.append((name, [rel], False))
    rows_spec.append(("rvv-workload-suite", RVV_SUITE_TESTS, True))
    rows_spec.append(("rvh-workload-suite", RVH_SUITE_TESTS, True))
    if include_linux:
        rows_spec.append(("linux-hello", ["linux/hello/fw_payload.bin"], False))
elif suite == "xsai-blas":
    for name, rel in XSAI_BLAS_TESTS:
        rows_spec.append((name, [rel], False))

# Verify all workload images exist upfront.
for row_name, rel_paths, _ in rows_spec:
    for rel in rel_paths:
        img = workloads_root / rel
        if not img.is_file():
            sys.exit(f"Workload not found for {row_name}: {img}")

# Load and strictly validate --merge-metrics upfront before spending time running workloads.
existing_rows = {}
if merge_metrics_path:
    mpath = Path(merge_metrics_path)
    if not mpath.is_file():
        sys.exit(f"Merge metrics file not found: {mpath}")
    with open(mpath, newline="", encoding="utf-8") as fp:
        for row in csv.DictReader(fp, delimiter="\t"):
            name = row.get("test")
            if not name:
                sys.exit(f"Empty test name in merge metrics file: {mpath}")
            if name in existing_rows:
                sys.exit(f"Duplicate test '{name}' in merge metrics file: {mpath}")
            existing_rows[name] = row
    expected_names = {row_name for row_name, _, _ in rows_spec}
    missing = sorted(expected_names - set(existing_rows.keys()))
    if missing:
        sys.exit(f"Merge metrics file {mpath} is missing expected rows: {', '.join(missing)}")

RE_ANSI = re.compile(r"\x1b\[[0-9;]*[A-Za-z]")
RE_GUEST = re.compile(r"total guest instructions\s*=\s*([0-9,]+)(?=\s|$)")
RE_HOST = re.compile(r"Instrumentation results:\s*([0-9,]+)(?=\s|$)")
RE_TIME_US = re.compile(r"host time spent\s*=\s*([0-9,]+)(?=\s|$)")
RE_SIM_FREQ = re.compile(r"simulation frequency\s*=\s*([0-9,]+)(?=\s|$)")


def parse_last_int(pattern, text):
    matches = pattern.findall(RE_ANSI.sub("", text))
    if not matches:
        return None
    return int(matches[-1].replace(",", ""))


def output_tail(text, max_lines=30):
    return "\n".join(text.splitlines()[-max_lines:])


def run_cmd(cmd, label):
    env = dict(os.environ)
    env["LC_ALL"] = "C"
    proc = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env)
    text = proc.stdout.decode("latin1", errors="ignore")
    if proc.returncode != 0:
        raise RuntimeError(f"{label} failed (exit {proc.returncode}):\n{output_tail(text)}")
    return text


def target_cmd(image_path):
    return [binary, *runner_args, "-b", str(image_path)]


def run_dr_image(rel_path):
    img = workloads_root / rel_path
    text = run_cmd([drrun, "-c", inscount, "--", *target_cmd(img)], f"DR {rel_path}")
    guest = parse_last_int(RE_GUEST, text)
    host = parse_last_int(RE_HOST, text)
    if guest is None or guest <= 0 or host is None or host <= 0:
        raise RuntimeError(
            f"Failed to parse positive DR instruction counts for {rel_path} "
            f"(guest={guest}, host={host}):\n{output_tail(text)}"
        )
    return rel_path, guest, host


def run_native_image(rel_path):
    img = workloads_root / rel_path
    text = run_cmd(target_cmd(img), f"Native {rel_path}")
    guest = parse_last_int(RE_GUEST, text)
    time_us = parse_last_int(RE_TIME_US, text)
    freq = parse_last_int(RE_SIM_FREQ, text)
    if guest is None or guest <= 0:
        raise RuntimeError(
            f"Failed to parse positive guest instructions for {rel_path}:\n{output_tail(text)}"
        )
    if freq is None or freq <= 0:
        if time_us is not None and time_us > 0:
            freq = guest * 1_000_000.0 / time_us
        else:
            raise RuntimeError(
                f"Failed to parse positive native throughput/time for {rel_path} "
                f"(time_us={time_us}, freq={freq}):\n{output_tail(text)}"
            )
    if time_us is None or time_us <= 0:
        time_us = max(1, round(guest * 1_000_000.0 / freq))
    return guest, time_us, float(freq)


# Phase A: Parallel DynamoRIO instruction counting (Longest-Job-First scheduling).
dr_by_image = {}
if not native_only:
    heavy_priority = {
        "linux/kvmtool/fw_payload.bin": 0,
        "linux/hello/fw_payload.bin": 1,
        "bin/gemm_i8_f32_case8.bin": 1,
        "bin/gemm_tile_stream.bin": 2,
    }
    unique_images = []
    seen = set()
    for _, rel_paths, _ in rows_spec:
        for rel in rel_paths:
            if rel not in seen:
                seen.add(rel)
                unique_images.append(rel)
    unique_images.sort(key=lambda r: (heavy_priority.get(r, 10), r))

    print(f"::group::{title} - DynamoRIO ({len(unique_images)} images, {dr_jobs} workers)", flush=True)
    with concurrent.futures.ThreadPoolExecutor(max_workers=dr_jobs) as pool:
        futures = {pool.submit(run_dr_image, rel): rel for rel in unique_images}
        for fut in concurrent.futures.as_completed(futures):
            rel, guest, host = fut.result()
            dr_by_image[rel] = (guest, host)
            print(f"  [DR] {rel}: guest={guest:,} host={host:,}", flush=True)
    print("::endgroup::", flush=True)

# Phase B: Strictly serial native throughput runs (require all repeats valid).
native_by_row = {}
if not dr_only:
    print(f"::group::{title} - Native ({len(rows_spec)} rows, {native_repeats}x median)", flush=True)
    for row_name, rel_paths, is_suite in rows_spec:
        samples = []
        for rep in range(1, native_repeats + 1):
            if not is_suite:
                guest, _, freq = run_native_image(rel_paths[0])
                samples.append((guest, freq))
            else:
                tot_guest = 0
                tot_time_us = 0
                for rel in rel_paths:
                    guest, time_us, _ = run_native_image(rel)
                    tot_guest += guest
                    tot_time_us += time_us
                if tot_guest <= 0 or tot_time_us <= 0:
                    raise RuntimeError(
                        f"Invalid suite totals for {row_name} repeat {rep}: "
                        f"guest={tot_guest}, time_us={tot_time_us}"
                    )
                samples.append((tot_guest, tot_guest * 1_000_000.0 / tot_time_us))

        if len(samples) != native_repeats:
            raise RuntimeError(
                f"Expected {native_repeats} valid native samples for {row_name}, got {len(samples)}"
            )
        median_freq = statistics.median(freq for _, freq in samples)
        best_sample = min(samples, key=lambda s: abs(s[1] - median_freq))
        median_guest = best_sample[0]

        native_by_row[row_name] = (median_guest, median_freq)
        print(f"  [Native] {row_name}: {median_freq / 1e6:.2f} MIPS", flush=True)
    print("::endgroup::", flush=True)


def fmt_sci(value):
    if value is None or value == "" or value == "N/A":
        return "N/A"
    return f"{float(value):.3e}"


def fmt_raw(value):
    return "N/A" if value is None else str(value)


results = []
for row_name, rel_paths, _ in rows_spec:
    if not native_only:
        guest = sum(dr_by_image[rel][0] for rel in rel_paths)
        host = sum(dr_by_image[rel][1] for rel in rel_paths)
        est = 4e9 * 2.5 / host * guest
    elif row_name in existing_rows:
        ex = existing_rows[row_name]
        guest = ex.get("guest_instructions")
        host = ex.get("host_instructions")
        est = ex.get("estimated_host_throughput")
        try:
            if float(guest) <= 0 or float(host) <= 0 or float(est) <= 0:
                raise ValueError("non-positive")
        except (TypeError, ValueError):
            sys.exit(
                f"Merge metrics row '{row_name}' is missing valid DR instruction/throughput fields"
            )
    else:
        guest = native_by_row[row_name][0]
        host = None
        est = None

    if not dr_only:
        native_guest, actual = native_by_row[row_name]
    elif row_name in existing_rows:
        ex = existing_rows[row_name]
        actual = ex.get("actual_nemu_throughput")
        native_guest = ex.get("native_guest_instructions")
        if actual in ("", "N/A"):
            actual = None
        if native_guest in ("", "N/A"):
            native_guest = None
    else:
        native_guest = None
        actual = None

    results.append((row_name, guest, host, est, actual, native_guest))

if output_path:
    out_file = Path(output_path)
    out_file.parent.mkdir(parents=True, exist_ok=True)
    with open(out_file, "w", encoding="utf-8") as fp:
        fp.write(f"### {title}\n\n")
        fp.write(f"Defconfig: `{defconfig}`\n\n")
        fp.write(f"Binary: `{binary}`\n\n")
        fp.write("| Workload | Instr. | Host Instr. | Est. MIPS | Real MIPS |\n")
        fp.write("|---|---:|---:|---:|---:|\n")
        for row_name, guest, host, est, actual, _ in results:
            est_mips = f"{float(est) / 1e6:.2f}" if est not in (None, "", "N/A") else "N/A"
            act_mips = f"{float(actual) / 1e6:.1f}" if actual not in (None, "", "N/A") else "N/A"
            fp.write(
                f"| {row_name} | {fmt_sci(guest)} | {fmt_sci(host)} | {est_mips} | {act_mips} |\n"
            )
        fp.write("\n")
        fp.write("* Host Instr. is measured by DynamoRIO's inscount client.\n")
        if suite == "default":
            fp.write("* rvv-workload-suite aggregates selected AM riscv-vector-tests binaries.\n")
            fp.write("* rvh-workload-suite runs the nested Linux/kvmtool guest to exercise the H extension and two-stage translation.\n")
        fp.write("* Est. MIPS assumes a fixed 4GHz CPU and IPC=2.5 (10 GIPS / (Host/Guest)).\n")
        fp.write(f"* Real MIPS is the {native_repeats}-run native median and may vary with host CPU performance.\n")

if metrics_output_path:
    mfile = Path(metrics_output_path)
    mfile.parent.mkdir(parents=True, exist_ok=True)
    with open(mfile, "w", encoding="utf-8") as fp:
        fp.write(
            "test\tguest_instructions\thost_instructions\testimated_host_throughput\t"
            "actual_nemu_throughput\tnative_guest_instructions\n"
        )
        for row_name, guest, host, est, actual, native_guest in results:
            fp.write(
                f"{row_name}\t{fmt_raw(guest)}\t{fmt_raw(host)}\t{fmt_raw(est)}\t"
                f"{fmt_raw(actual)}\t{fmt_raw(native_guest)}\n"
            )
PY

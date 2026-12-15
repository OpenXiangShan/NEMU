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

report_mode=false
repo=""
head_sha=""
base_sha=""
base_pr=""
sections=()

# Legacy single-section arguments.
title=""
defconfig=""
current=""
baseline=""
extra=""
extra_label=""

usage() {
  cat <<'EOF'
Usage:
  Single-section mode:
    tools/perf-compare.sh --title TITLE --current FILE [--baseline FILE]
                          [--defconfig NAME] [--extra FILE] [--extra-label LABEL]

  Unified multi-target report mode:
    tools/perf-compare.sh --report [--repo OWNER/REPO] [--head-sha SHA]
                          [--base-sha SHA] [--base-pr NUM]
                          --section "TITLE|DEFCONFIG|CURRENT_TSV|BASELINE_TSV|EXTRA_TSV|EXTRA_LABEL" [...]

Read current, optional baseline, and optional extra (e.g. FastREF or JIT) TSV
files produced by perf-benchmark.sh and write markdown tables to stdout.
CURRENT_TSV may be a single merged TSV or "DR_TSV,NATIVE_TSV".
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
    --report)
      report_mode=true
      shift
      ;;
    --repo)
      require_value "$@"
      repo="$2"
      shift 2
      ;;
    --head-sha)
      require_value "$@"
      head_sha="$2"
      shift 2
      ;;
    --base-sha)
      require_value "$@"
      base_sha="$2"
      shift 2
      ;;
    --base-pr)
      require_value "$@"
      base_pr="$2"
      shift 2
      ;;
    --section)
      require_value "$@"
      sections+=("$2")
      shift 2
      ;;
    --title)
      require_value "$@"
      title="$2"
      shift 2
      ;;
    --defconfig)
      require_value "$@"
      defconfig="$2"
      shift 2
      ;;
    --current)
      require_value "$@"
      current="$2"
      shift 2
      ;;
    --baseline)
      require_value "$@"
      baseline="$2"
      shift 2
      ;;
    --extra)
      require_value "$@"
      extra="$2"
      shift 2
      ;;
    --extra-label)
      require_value "$@"
      extra_label="$2"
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

if [ "$report_mode" = true ]; then
  if [ "${#sections[@]}" -eq 0 ]; then
    echo "--report requires at least one --section" >&2
    usage >&2
    exit 2
  fi
else
  if [ -z "$title" ] || [ -z "$current" ]; then
    usage >&2
    exit 2
  fi
  sections=("${title}|${defconfig}|${current}|${baseline}|${extra}|${extra_label}")
fi

python3 - "$report_mode" "$repo" "$head_sha" "$base_sha" "$base_pr" "${sections[@]}" <<'PY'
import csv
import sys
from pathlib import Path

report_mode = sys.argv[1] == "true"
repo = sys.argv[2]
head_sha = sys.argv[3]
base_sha = sys.argv[4]
base_pr = sys.argv[5]
raw_sections = sys.argv[6:]

# Put steady heavy / system / vector workloads first, then small AM microtests.
WORKLOAD_ORDER = {
    "coremark-riscv64-xs-rv64gc-o2.bin": 0,
    "coremark-riscv64-xs-rv64gc-o3.bin": 1,
    "coremark-riscv64-xs-rv64gcb-o3.bin": 2,
    "linux-hello": 3,
    "rvh-workload-suite": 4,
    "rvv-workload-suite": 5,
    "bitmanip.bin": 6,
    "zacas-riscv64-xs.bin": 7,
    "amtest-riscv64-xs.bin": 8,
    "softprefetchtest-riscv64-xs.bin": 9,
    "aliastest-riscv64-xs.bin": 10,
}

SUMMARY_MIN_INSTR = 1_000_000


def parse_int(value):
    if value in (None, "", "N/A"):
        return None
    return int(float(value))


def parse_float(value):
    if value in (None, "", "N/A"):
        return None
    return float(value)


def read_metrics(path, required=False, label="metrics"):
    if not path:
        if required:
            sys.exit(f"Missing required {label} TSV path.")
        return {}
    tsv_path = Path(path)
    if not tsv_path.is_file():
        if required:
            sys.exit(f"Required {label} TSV not found: {path}")
        return {}
    rows = {}
    with open(tsv_path, newline="", encoding="utf-8") as fp:
        reader = csv.DictReader(fp, delimiter="\t")
        if not reader.fieldnames or "test" not in reader.fieldnames:
            sys.exit(f"Invalid {label} TSV header (missing 'test' column): {path}")
        for row in reader:
            name = (row.get("test") or "").strip()
            if not name:
                sys.exit(f"Empty test name in {label} TSV: {path}")
            if name in rows:
                sys.exit(f"Duplicate test '{name}' in {label} TSV: {path}")
            rows[name] = {
                "guest_instructions": parse_int(row.get("guest_instructions")),
                "host_instructions": parse_int(row.get("host_instructions")),
                "estimated_host_throughput": parse_float(row.get("estimated_host_throughput")),
                "actual_nemu_throughput": parse_float(row.get("actual_nemu_throughput")),
                "native_guest_instructions": parse_int(row.get("native_guest_instructions")),
            }
    if not rows:
        sys.exit(f"Empty {label} TSV: {path}")
    return rows


def require_positive(value, field, test_name, path):
    if value is None or value <= 0:
        sys.exit(f"Missing or non-positive {field} for '{test_name}' in {path}")


def short_name(test_name):
    name = test_name
    if name.endswith(".bin"):
        name = name[:-4]
    name = name.replace("-riscv64-xs-", "-")
    if name.endswith("-riscv64-xs"):
        name = name[: -len("-riscv64-xs")]
    return name


def fmt_count(value):
    if value is None:
        return "N/A"
    abs_v = abs(value)
    for unit, scale in (("B", 1e9), ("M", 1e6), ("K", 1e3)):
        if abs_v >= scale:
            scaled = value / scale
            if scaled >= 100:
                return f"{scaled:.0f}{unit}"
            if scaled >= 10:
                return f"{scaled:.1f}{unit}"
            return f"{scaled:.2f}{unit}"
    return str(value)


def fmt_est_mips(instr_per_s):
    if instr_per_s is None:
        return "N/A"
    mips = instr_per_s / 1e6
    if mips >= 100:
        return f"{mips:.1f}"
    return f"{mips:.2f}"


def fmt_actual_mips(instr_per_s):
    if instr_per_s is None:
        return "N/A"
    return f"{instr_per_s / 1e6:.1f}"


def fmt_summary_mips(instr_per_s):
    if instr_per_s is None:
        return "N/A"
    mips = instr_per_s / 1e6
    if mips >= 100:
        return f"{mips:.0f}"
    return f"{mips:.1f}"


def est_pct_change(curr_est, base_est):
    if curr_est is None or base_est in (None, 0):
        return None
    return (curr_est - base_est) * 100.0 / base_est


def fmt_pct(pct, highlight=True):
    if pct is None:
        return "N/A"
    if abs(pct) < 0.005:
        return "+0.00%"
    text = f"{pct:+.2f}%"
    if not highlight:
        return text
    if pct <= -1.0:
        return f"🔴 **{text}**"
    if pct >= 1.0:
        return f"🟢 **{text}**"
    if abs(pct) >= 0.5:
        return f"**{text}**"
    return text


def fmt_range_mips(values):
    valid = [v for v in values if v is not None]
    if not valid:
        return "—"
    lo, hi = min(valid), max(valid)
    return f"{fmt_summary_mips(lo)} ~ {fmt_summary_mips(hi)}"


def fmt_range_pct(values):
    valid = [v for v in values if v is not None]
    if not valid:
        return "—"
    lo, hi = min(valid), max(valid)
    s_lo = "+0.00%" if abs(lo) < 0.005 else f"{lo:+.2f}%"
    s_hi = "+0.00%" if abs(hi) < 0.005 else f"{hi:+.2f}%"
    text = f"[{s_lo}, {s_hi}]"
    if lo <= -1.0:
        return f"🔴 **{text}**"
    if hi >= 1.0 and lo > -0.5:
        return f"🟢 **{text}**"
    if max(abs(lo), abs(hi)) >= 0.5:
        return f"**{text}**"
    return text


def fmt_range_ratio(values):
    valid = [v for v in values if v is not None]
    if not valid:
        return ""
    lo, hi = min(valid), max(valid)
    return f"{lo:.2f}× ~ {hi:.2f}×"


def fmt_commit_link(sha):
    short = sha[:8]
    if repo:
        return f"[`{short}`](https://github.com/{repo}/commit/{sha})"
    return f"`{short}`"


def fmt_pr_link(pr_num):
    if repo:
        return f"[#{pr_num}](https://github.com/{repo}/pull/{pr_num})"
    return f"#{pr_num}"


def extra_col_header(label):
    if label == "FastREF":
        return "FastREF MIPS *(vs Ref)*"
    if label == "JIT":
        return "JIT MIPS *(vs Default)*"
    if label:
        return f"{label} MIPS"
    return "Accelerated MIPS"


def ordered_tests(current_rows):
    indexed = list(enumerate(current_rows.keys()))
    indexed.sort(key=lambda item: (WORKLOAD_ORDER.get(item[1], 100 + item[0]), item[0]))
    return [name for _, name in indexed]


def read_current_metrics(spec, sec_title):
    paths = [p.strip() for p in spec.split(",") if p.strip()]
    if not paths:
        sys.exit(f"Missing required current TSV path for '{sec_title}'.")
    if len(paths) == 1:
        return read_metrics(paths[0], required=True, label=f"current ({sec_title})")
    if len(paths) != 2:
        sys.exit(
            f"Expected 1 TSV or 'DR_TSV,NATIVE_TSV' for '{sec_title}', got: {spec}"
        )
    dr_path, native_path = paths
    dr_rows = read_metrics(dr_path, required=True, label=f"current DR ({sec_title})")
    native_rows = read_metrics(
        native_path, required=True, label=f"current native ({sec_title})"
    )
    missing_native = [t for t in dr_rows if t not in native_rows]
    missing_dr = [t for t in native_rows if t not in dr_rows]
    if missing_native:
        sys.exit(
            f"Native TSV {native_path} for '{sec_title}' is missing workloads: "
            f"{', '.join(missing_native)}"
        )
    if missing_dr:
        sys.exit(
            f"DR TSV {dr_path} for '{sec_title}' is missing workloads: "
            f"{', '.join(missing_dr)}"
        )
    merged = {}
    for test_name, dr_row in dr_rows.items():
        nat_row = native_rows[test_name]
        merged[test_name] = {
            "guest_instructions": dr_row["guest_instructions"],
            "host_instructions": dr_row["host_instructions"],
            "estimated_host_throughput": dr_row["estimated_host_throughput"],
            "actual_nemu_throughput": nat_row["actual_nemu_throughput"],
            "native_guest_instructions": nat_row["native_guest_instructions"]
            or nat_row["guest_instructions"],
        }
    return merged


parsed_sections = []
for raw in raw_sections:
    parts = raw.split("|")
    while len(parts) < 6:
        parts.append("")
    sec_title, sec_defconfig, sec_curr, sec_base, sec_extra, sec_extra_label = parts[:6]
    curr_rows = read_current_metrics(sec_curr, sec_title)
    base_rows = read_metrics(sec_base, required=False, label=f"baseline ({sec_title})")
    extra_rows = read_metrics(
        sec_extra, required=bool(sec_extra), label=f"extra ({sec_title})"
    )

    for test_name, row in curr_rows.items():
        require_positive(row["guest_instructions"], "guest_instructions", test_name, sec_curr)
        if report_mode:
            require_positive(
                row["estimated_host_throughput"],
                "estimated_host_throughput",
                test_name,
                sec_curr,
            )
            require_positive(
                row["actual_nemu_throughput"],
                "actual_nemu_throughput",
                test_name,
                sec_curr,
            )
        elif (
            (row["estimated_host_throughput"] is None or row["estimated_host_throughput"] <= 0)
            and (row["actual_nemu_throughput"] is None or row["actual_nemu_throughput"] <= 0)
        ):
            sys.exit(
                f"Missing positive throughput metrics for '{test_name}' in {sec_curr}"
            )

    for test_name, row in base_rows.items():
        require_positive(row["guest_instructions"], "guest_instructions", test_name, sec_base)
        require_positive(
            row["estimated_host_throughput"],
            "estimated_host_throughput",
            test_name,
            sec_base,
        )

    if extra_rows:
        missing_extra = [t for t in curr_rows if t not in extra_rows]
        if missing_extra:
            sys.exit(
                f"Extra TSV {sec_extra} for '{sec_title}' is missing workloads: "
                f"{', '.join(missing_extra)}"
            )
        for test_name in curr_rows:
            ext_row = extra_rows[test_name]
            ext_guest = ext_row["native_guest_instructions"] or ext_row["guest_instructions"]
            require_positive(ext_guest, "guest_instructions", test_name, sec_extra)
            require_positive(
                ext_row["actual_nemu_throughput"],
                "actual_nemu_throughput",
                test_name,
                sec_extra,
            )

    parsed_sections.append(
        {
            "title": sec_title,
            "defconfig": sec_defconfig,
            "current": curr_rows,
            "baseline": base_rows,
            "extra": extra_rows,
            "extra_label": sec_extra_label or ("Extra" if extra_rows else ""),
        }
    )

if not parsed_sections:
    sys.exit("No readable performance metrics TSV files found.")

any_baseline = any(bool(s["baseline"]) for s in parsed_sections)
any_extra = any(bool(s["extra"]) for s in parsed_sections)

# Emit unified summary in report mode.
if report_mode:
    print("## NEMU Performance Summary")
    print()
    if base_sha:
        baseline_ref = fmt_commit_link(base_sha)
        if base_pr:
            baseline_ref += f" ({fmt_pr_link(base_pr)})"
        print(f"Baseline: {baseline_ref}")
        print()
    elif head_sha:
        print(f"Commit: {fmt_commit_link(head_sha)}")
        print()

    headers = ["Target", "Est. MIPS"]
    aligns = ["---", "---:"]
    if any_baseline:
        headers.append("Est. MIPS Change")
        aligns.append("---:")
    headers.append("Real MIPS")
    aligns.append("---:")
    if any_extra:
        headers.append("Accelerated MIPS")
        aligns.append("---:")
    print("| " + " | ".join(headers) + " |")
    print("|" + "|".join(aligns) + "|")

    for sec in parsed_sections:
        tests = ordered_tests(sec["current"])
        summary_tests = [
            t for t in tests
            if (sec["current"][t]["guest_instructions"] or 0) >= SUMMARY_MIN_INSTR
        ]

        est_vals = [sec["current"][t]["estimated_host_throughput"] for t in summary_tests]
        actual_vals = [sec["current"][t]["actual_nemu_throughput"] for t in summary_tests]
        pct_vals = [
            est_pct_change(
                sec["current"][t]["estimated_host_throughput"],
                sec["baseline"].get(t, {}).get("estimated_host_throughput"),
            )
            for t in tests
        ]

        row_cells = [f"**{sec['title']}**", fmt_range_mips(est_vals)]
        if any_baseline:
            row_cells.append(fmt_range_pct(pct_vals))
        row_cells.append(fmt_range_mips(actual_vals))
        if any_extra:
            if sec["extra"] and summary_tests:
                extra_vals = [
                    sec["extra"].get(t, {}).get("actual_nemu_throughput")
                    for t in summary_tests
                ]
                ratios = []
                for t in summary_tests:
                    ev = sec["extra"].get(t, {}).get("actual_nemu_throughput")
                    av = sec["current"][t]["actual_nemu_throughput"]
                    if ev is not None and av not in (None, 0):
                        ratios.append(ev / av)
                mips_rng = fmt_range_mips(extra_vals)
                ratio_rng = fmt_range_ratio(ratios)
                tag = sec["extra_label"]
                if mips_rng == "—":
                    extra_cell = "—"
                elif ratio_rng:
                    extra_cell = f"{tag}: {mips_rng} ({ratio_rng})"
                else:
                    extra_cell = f"{tag}: {mips_rng}"
                row_cells.append(extra_cell)
            else:
                row_cells.append("—")
        print("| " + " | ".join(row_cells) + " |")

    print()
    print("* **Est. MIPS** = `4 GHz × 2.5 IPC × Instr. / Host Instr. / 10⁶` (`Host Instr.` by DynamoRIO `inscount`; positive change = faster).")
    print("* **Real MIPS** and **Accelerated MIPS** are 3-run native medians on the CI runner.")
    note_range = "* MIPS ranges cover workloads with `≥ 1M` instructions"
    if any_baseline:
        note_range += "; Est. MIPS Change covers all workloads."
    else:
        note_range += "."
    print(note_range)
    print()

# Emit per-target detail tables.
for idx, sec in enumerate(parsed_sections):
    if idx > 0:
        print()
    has_base = bool(sec["baseline"])
    has_extra = bool(sec["extra"])
    print(f"### {sec['title']}")
    print()
    if sec["defconfig"]:
        cfgs = " / ".join(f"`{c.strip()}`" for c in sec["defconfig"].split(",") if c.strip())
        print(f"Defconfig: {cfgs}")
        print()

    headers = ["Workload", "Instr."]
    aligns = ["---", "---:"]
    if has_base:
        headers.append("Est. MIPS *(Base → Curr)*")
    else:
        headers.append("Est. MIPS")
    aligns.append("---:")
    headers.append("Real MIPS")
    aligns.append("---:")
    if has_extra:
        headers.append(extra_col_header(sec["extra_label"]))
        aligns.append("---:")

    print("| " + " | ".join(headers) + " |")
    print("|" + "|".join(aligns) + "|")

    for test in ordered_tests(sec["current"]):
        row = sec["current"][test]
        base = sec["baseline"].get(test, {})
        ext = sec["extra"].get(test, {}) if has_extra else {}

        curr_guest = row["guest_instructions"]
        guest_str = fmt_count(curr_guest)

        curr_est = row["estimated_host_throughput"]
        base_est = base.get("estimated_host_throughput")
        if has_base:
            if base_est is not None and curr_est is not None:
                pct = est_pct_change(curr_est, base_est)
                est_cell = f"{fmt_est_mips(base_est)} → {fmt_est_mips(curr_est)} ({fmt_pct(pct)})"
            else:
                est_cell = fmt_est_mips(curr_est)
        else:
            est_cell = fmt_est_mips(curr_est)

        curr_actual = row["actual_nemu_throughput"]
        cells = [short_name(test), guest_str, est_cell, fmt_actual_mips(curr_actual)]

        if has_extra:
            ext_actual = ext.get("actual_nemu_throughput")
            if ext_actual is not None and curr_actual not in (None, 0):
                ext_cell = f"{fmt_actual_mips(ext_actual)} ({ext_actual / curr_actual:.2f}×)"
            else:
                ext_cell = fmt_actual_mips(ext_actual)
            cells.append(ext_cell)

        print("| " + " | ".join(cells) + " |")
PY

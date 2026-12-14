#!/usr/bin/env bash
set -uo pipefail

INFO="\033[1m"
ERROR="\033[1;31m"
GOOD="\033[1;32m"
NC="\033[0m"

shard_index=1
shard_total=1
jobs=""
list_only=false

usage() {
  cat <<'EOF'
Usage: scripts/compilation-test.sh [--shard INDEX/TOTAL] [--jobs N] [--list]

Compile all configs/riscv64-*defconfig targets (or one round-robin shard).

Options:
  --shard INDEX/TOTAL   1-based shard selector, e.g. 1/4 (default: 1/1).
  --jobs N              Parallel make jobs (default: nproc).
  --list                Print selected defconfigs and exit without compiling.
  -h, --help            Show this help.
EOF
}

while [ "$#" -gt 0 ]; do
  case "$1" in
    --shard)
      if [ "$#" -lt 2 ] || [[ ! "$2" =~ ^([1-9][0-9]{0,5})/([1-9][0-9]{0,5})$ ]]; then
        echo "Invalid --shard value: ${2:-} (expected INDEX/TOTAL, e.g. 1/4)" >&2
        exit 2
      fi
      shard_index="${BASH_REMATCH[1]}"
      shard_total="${BASH_REMATCH[2]}"
      if [ "$shard_index" -gt "$shard_total" ]; then
        echo "Invalid --shard value: index $shard_index > total $shard_total" >&2
        exit 2
      fi
      shift 2
      ;;
    --jobs)
      if [ "$#" -lt 2 ] || [[ ! "$2" =~ ^[1-9][0-9]{0,5}$ ]]; then
        echo "Invalid --jobs value: ${2:-}" >&2
        exit 2
      fi
      jobs="$2"
      shift 2
      ;;
    --list)
      list_only=true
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

export NEMU_HOME="${NEMU_HOME:-$PWD}"
if [ ! -f "$NEMU_HOME/src/nemu-main.c" ]; then
  echo -e "${ERROR}NEMU_HOME=$NEMU_HOME is not a NEMU repo${NC}" >&2
  exit 1
fi

if [ -z "$jobs" ]; then
  jobs="$(nproc)"
fi

export LC_ALL=C
shopt -s nullglob
all_configs=(configs/riscv64-*defconfig)
shopt -u nullglob
if [ "${#all_configs[@]}" -eq 0 ]; then
  echo -e "${ERROR}No riscv64-*defconfig files found in configs directory.${NC}" >&2
  exit 1
fi

selected_configs=()
for idx in "${!all_configs[@]}"; do
  if [ $(( (idx % shard_total) + 1 )) -eq "$shard_index" ]; then
    selected_configs+=("${all_configs[$idx]}")
  fi
done

if [ "${#selected_configs[@]}" -eq 0 ]; then
  echo -e "${ERROR}Shard ${shard_index}/${shard_total} selected 0 configurations (total=${#all_configs[@]}).${NC}" >&2
  exit 1
fi

if [ "$list_only" = true ]; then
  printf '%s\n' "${selected_configs[@]}"
  exit 0
fi

failed_configs=()
echo -e "${INFO}Start compilation test shard ${shard_index}/${shard_total} (${#selected_configs[@]}/${#all_configs[@]} configs, -j${jobs})${NC}"

if ! make clean-all; then
  echo -e "${ERROR}Failed to run make clean-all${NC}" >&2
  exit 1
fi

for config_path in "${selected_configs[@]}"; do
  config=$(basename "$config_path")
  echo "::group::$config"
  echo -e "${INFO}Building configuration: $config${NC}"

  if ! make clean; then
    echo -e "${ERROR}Failed to clean before $config${NC}"
    echo "::endgroup::"
    failed_configs+=("$config")
    continue
  fi
  if ! make "$config"; then
    echo -e "${ERROR}Failed to setup configuration $config${NC}"
    echo "::endgroup::"
    failed_configs+=("$config")
    continue
  fi

  if ! make -j"$jobs"; then
    echo -e "${ERROR}Compilation failed for configuration: $config${NC}"
    echo "::endgroup::"
    failed_configs+=("$config")
    continue
  fi

  echo -e "${GOOD}Successfully built: $config${NC}"
  echo "::endgroup::"
done

if [ "${#failed_configs[@]}" -ne 0 ]; then
  echo -e "${ERROR}The following configurations failed to build:${NC}"
  for failed_config in "${failed_configs[@]}"; do
    echo "$failed_config"
  done
  exit 1
fi

echo -e "${GOOD}All ${#selected_configs[@]} configurations in shard ${shard_index}/${shard_total} built successfully.${NC}"

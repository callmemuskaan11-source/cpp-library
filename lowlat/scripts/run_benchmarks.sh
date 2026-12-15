#!/usr/bin/env bash
set -Eeuo pipefail

usage() {
    cat <<'HELP'
Usage: run_benchmarks.sh [options] [all|timer|timer_stage63|spsc|spsc_stage62|pool|logger]

  --build-dir DIR    CMake build directory (default: <repo>/build-benchmarks)
  --results-dir DIR  Parent for unique fresh runs (default: <repo>/benchmark-runs)
  --jobs N           Build parallelism (default: 2)
  --timeout SECONDS  Wall-clock limit for each benchmark (default: 900)
  --build-only       Configure and link selected targets without measuring
  -h, --help         Show this help

Relative directory arguments are resolved from your current directory.
spsc preserves the legacy one-way workload; spsc_stage62 runs five
throughput and ping-pong strategies and validates the new evidence.
timer_stage63 measures steady_clock against TSC reads and brackets.

Existing affinity variables LOWLAT_PIN, LOWLAT_PRODUCER_CPU,
LOWLAT_CONSUMER_CPU and LOWLAT_POOL_CPU are inherited.
HELP
}

die() { printf 'run_benchmarks: %s\n' "$*" >&2; exit 2; }

root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd -P)
build_dir=$root/build-benchmarks
results_dir=$root/benchmark-runs
jobs=2
seconds=900
build_only=0
selection=
while (($#)); do
    case $1 in
        --build-dir|--results-dir|--jobs|--timeout)
            (($# >= 2)) && [[ -n $2 && $2 != --* ]] || die "$1 requires a value"
            case $1 in
                --build-dir) build_dir=$2 ;;
                --results-dir) results_dir=$2 ;;
                --jobs) jobs=$2 ;;
                --timeout) seconds=$2 ;;
            esac
            shift 2 ;;
        --build-only) build_only=1; shift ;;
        -h|--help) usage; exit 0 ;;
        all|timer|timer_stage63|spsc|spsc_stage62|pool|logger)
            [[ -z $selection ]] || die 'select only one benchmark or all'
            selection=$1; shift ;;
        *) die "unknown argument: $1" ;;
    esac
done
[[ $jobs =~ ^[1-9][0-9]*$ ]] || die '--jobs requires a positive integer'
[[ $seconds =~ ^[1-9][0-9]*$ ]] || die '--timeout requires positive integer seconds'
selection=${selection:-all}
benchmarks=("$selection")
if [[ $selection == all ]]; then
    benchmarks=(timer spsc pool logger)
elif [[ $selection == spsc_stage62 ]]; then
    benchmarks=(spsc)
fi
targets=()
for name in "${benchmarks[@]}"; do targets+=("bench_$name"); done
for tool in cmake git python3 timeout flock sha256sum; do
    command -v "$tool" >/dev/null || die "missing dependency: $tool"
done

archive=$root/lowlat/docs/benchmarks
# Resolve existing symlinks and nonexistent suffixes before creating anything.
build_dir=$(realpath -m -- "$build_dir")
results_dir=$(realpath -m -- "$results_dir")
for directory in "$build_dir" "$results_dir"; do
    case $directory in
        "$archive"|"$archive"/*) die 'use a directory outside the historical benchmark archive' ;;
    esac
done
git_commit=$(git -C "$root" rev-parse HEAD)
git_status=$(git -C "$root" status --short --branch)
mkdir -p -- "$results_dir"
run_dir=$(mktemp -d -- "$results_dir/fresh-$(date -u +%Y%m%dT%H%M%SZ)-XXXXXXXX")
printf 'Fresh results: %s\n' "$run_dir"

stage=setup
completed=0
finish() {
    local rc=$? manifest_rc=0 result=incomplete
    trap - EXIT
    if (( rc == 0 && completed == 1 )); then result=complete; fi
    printf 'kind=fresh\nselection=%s\nbuild_only=%s\nresult=%s\nstage=%s\nexit_code=%s\n' \
        "$selection" "$build_only" "$result" "$stage" "$rc" > "$run_dir/status.txt"
    (
        cd -- "$run_dir"
        find . -type f ! -path './SHA256SUMS' -print0 |
            LC_ALL=C sort -z | xargs -0 -r sha256sum > SHA256SUMS
    ) || manifest_rc=$?
    if (( manifest_rc != 0 )); then
        printf 'Manifest generation failed\n' >&2
        printf 'result=incomplete\nstage=manifest\nexit_code=%s\n' "$manifest_rc" > "$run_dir/status.txt"
        if (( rc == 0 )); then rc=$manifest_rc; fi
    fi
    if (( rc != 0 )); then printf 'Run failed at %s (exit %s)\n' "$stage" "$rc" >&2; fi
    exit "$rc"
}
trap finish EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
printf 'step\texit_code\n' > "$run_dir/exit-status.tsv"

# Capture workspace state before building and retain the environment that
# influences affinity. Per-worker verification comes from benchmark output.
{
    printf 'timestamp_utc=%s\n' "$(date -u +%FT%TZ)"
    printf 'build_type=Release\ncxx_standard=17\nlowlat_sanitize=off\n'
    printf 'selection=%s\nbenchmark_timeout_seconds=%s\n' "$selection" "$seconds"
    printf 'git_commit=%s\n' "$git_commit"
    printf '\n[git status]\n%s\n' "$git_status"
    printf '\n[kernel]\n'; uname -a
    if [[ $(uname -r) =~ [Mm]icrosoft|[Ww][Ss][Ll] || -n ${WSL_INTEROP:-} ]]; then
        printf 'wsl_detected=yes\n'
    else
        printf 'wsl_detected=no\n'
    fi
    printf '\n[os]\n'
    if [[ -r /etc/os-release ]]; then cat /etc/os-release; fi
    printf '\n[topology]\n'; command -v lscpu >/dev/null && lscpu || :
    printf '\n[available CPUs]\n'
    if [[ -r /proc/self/status ]]; then sed -n '/^Cpus_allowed_list:/p' /proc/self/status; fi
    printf '\n[requested affinity and output environment]\n'
    for variable in LOWLAT_PIN LOWLAT_PRODUCER_CPU LOWLAT_CONSUMER_CPU LOWLAT_POOL_CPU TMPDIR; do
        printf '%s=%q\n' "$variable" "${!variable-<unset>}"
    done
    printf '\n[frequency controls, read only]\n'
    found=0
    for path in /sys/devices/system/cpu/cpufreq/policy*/scaling_{driver,governor,min_freq,max_freq} \
                /sys/devices/system/cpu/cpufreq/boost /sys/devices/system/cpu/intel_pstate/no_turbo; do
        if [[ -r $path ]]; then printf '%s=' "$path"; cat -- "$path"; found=1; fi
    done
    if (( ! found )); then printf 'No readable guest governor or turbo controls\n'; fi
    printf '\n[CMake]\n'; cmake --version
} > "$run_dir/environment.txt" 2>&1

run_step() {
    local step=$1 rc=0
    shift
    stage=$step
    { printf '(cd %q &&' "$PWD"; printf ' %q' "$@"; printf ')\n'; } >> "$run_dir/commands.sh"
    "$@" > "$run_dir/$step.stdout.log" 2> "$run_dir/$step.stderr.log" || rc=$?
    printf '%s\t%s\n' "$step" "$rc" >> "$run_dir/exit-status.tsv"
    return "$rc"
}

mkdir -p -- "$build_dir"
# Serialize cooperating runners sharing this build tree until measurements end.
exec 9>"$build_dir/.lowlat-benchmarks.lock"
flock -n 9 || die "build directory is in use: $build_dir"

run_step configure cmake -S "$root/lowlat" -B "$build_dir" -G 'Unix Makefiles' \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_STANDARD=17 -DCMAKE_CXX_EXTENSIONS=OFF \
    -DLOWLAT_BUILD_BENCHMARKS=ON -DLOWLAT_SANITIZE= -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
run_step build cmake --build "$build_dir" --config Release --parallel "$jobs" --target "${targets[@]}"

stage=build-metadata
cp -- "$build_dir/compile_commands.json" "$run_dir/"
python3 - "$build_dir" "${benchmarks[@]}" > "$run_dir/compiler-and-link.txt" <<'PY'
import json
from pathlib import Path
import re
import shlex
import subprocess
import sys

build = Path(sys.argv[1])
entries = json.loads((build / "compile_commands.json").read_text())
for name in sys.argv[2:]:
    source = f"bench_{name}.cpp"
    matches = [entry for entry in entries if Path(entry["file"]).name == source]
    if len(matches) != 1:
        raise SystemExit(f"Expected one compiler command for {source}")
    entry = matches[0]
    args = shlex.split(entry["command"])
    optimization = [arg for arg in args if re.fullmatch(r"-O(?:[0-9]|fast|g|s|z)?", arg)]
    required = {"-std=c++17", "-DNDEBUG", "-Wall", "-Wextra", "-Wpedantic", "-Werror"}
    link = (build / f"benchmarks/CMakeFiles/bench_{name}.dir/link.txt").read_text()
    if (not required.issubset(args) or not optimization or optimization[-1] not in ("-O2", "-O3")
            or any("fsanitize" in flag for flag in (*args, *shlex.split(link)))):
        raise SystemExit(f"Unexpected optimization, warnings, or sanitizer flags for {source}")
    print(f"[{name}]")
    print(entry["command"])
    print(link, end="")
    if name == sys.argv[2]:
        print(subprocess.check_output([args[0], "--version"], text=True), end="")
PY
{
    grep -E '^(CMAKE_BUILD_TYPE|CMAKE_CXX_COMPILER|LOWLAT_BUILD_BENCHMARKS|LOWLAT_SANITIZE):' \
        "$build_dir/CMakeCache.txt"
    grep 'Google Benchmark version:' "$run_dir/configure.stdout.log" || :
    if command -v ldd >/dev/null; then
        for name in "${benchmarks[@]}"; do
            printf '\n[%s runtime linkage]\n' "$name"
            ldd "$build_dir/benchmarks/bench_$name" || :
        done
    fi
    if command -v getconf >/dev/null; then getconf GNU_LIBC_VERSION || :; fi
    if command -v dpkg-query >/dev/null; then dpkg-query -W libc6 libstdc++6 libgcc-s1 || :; fi
} >> "$run_dir/environment.txt" 2>&1

if (( ! build_only )); then
    cd -- "$run_dir"
    for name in "${benchmarks[@]}"; do
        args=()
        launch=()
        case $name in
            spsc)
                mode=legacy
                output=spsc.json
                if [[ $selection == spsc_stage62 ]]; then
                    mode=stage62
                    output=spsc_stage62_runs.json
                fi
                launch=(env "LOWLAT_SPSC_MODE=$mode")
                args=(--benchmark_min_warmup_time=0 "--benchmark_out=$output" --benchmark_out_format=json) ;;
            pool)
                args=(--benchmark_min_warmup_time=0 "--benchmark_out=$name.json" --benchmark_out_format=json) ;;
            logger) args=(logger) ;;
        esac
        run_step "$name" "${launch[@]}" timeout --kill-after=15s "${seconds}s" "$build_dir/benchmarks/bench_$name" "${args[@]}"
    done
    if [[ $selection == timer_stage63 ]]; then
        run_step timer_disassembly objdump -Cd --no-show-raw-insn "$build_dir/benchmarks/bench_timer_stage63"
        mv -- timer_disassembly.stdout.log timer_stage63_disassembly.txt
        run_step timer_report python3 "$root/lowlat/scripts/timer_stage63_report.py" "$run_dir"
    fi
    if [[ $selection == spsc_stage62 ]]; then
        run_step spsc_report python3 "$root/lowlat/scripts/spsc_stage62_report.py" "$run_dir"
    fi
fi
stage=done
completed=1

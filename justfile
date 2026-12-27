# Stress firmware and host tool for the Kvasir USB device (kvasir_devices/src/kvasir/Devices/USB)
# on the controllers it has a backend for.
#
#   just                                  # this list
#   just build-all                        # tty and bulk, all variants, both boards
#   just board=pico build tty             # one main, all four variants, one board
#   just board=pico2 flash bulk           # write bulk_release_log over the pico2's J-Link
#   just host-build                       # the host tools usbstress and usblog (build_host/)
#   just board=pico2 usblog sanitize      # read the log main's log over the board's own USB
#   just board=pico2 test bulk all        # run every suite against the flashed device
#
# THREE BOARDS, one build tree each:
#
#   pico    Raspberry Pi Pico   (RP2040)   build_pico/
#   pico2   Raspberry Pi Pico 2 (RP2350)   build_pico2/
#   samd21  ATSAMD21G18A                   build_samd21/   (an Adafruit ItsyBitsy M0 Express)
#
# None has a J-Link by default: `just board=pico2 probe=<nickname or serial> flash bulk` names it once, the tree keeps
# it, and a board without a name is not flashed.
#
# Any RP2350A board with a 12 MHz crystal runs the pico2 image, e.g. an Adafruit Feather RP2350 (its LED is GPIO7, so
# the heartbeat on GPIO25 does not show).
#
# `just` itself: `sudo pacman -S just` (or `cargo install just`).

set shell := ["bash", "-euo", "pipefail", "-c"]
# Assignments are evaluated when a recipe uses them: the compiler/library mapping (fw.py config) starts python only
# for a recipe that needs a tree, never for a root recipe that merely loads this module.
set lazy := true

root := source_directory()
self := source_file()   # not justfile(): that names the ROOT justfile when loaded as a module
tree := parent_directory(root)

# Kvasir_SDK: $KVASIR_ROOT, else the sibling checkout, else a shallow clone of master (no submodules) in .kvasir_sdk/ -
# only for its tools (fw.py, tidy.py, kvasir_bench.py), which recipes need before CMake runs; CMake fetches its own copy
# into the tree's _deps. `just clean-all` removes the clone, the next recipe clones master again.
sibling_sdk := tree / "Kvasir_SDK"
kvasir_root := env('KVASIR_ROOT', if path_exists(sibling_sdk / "tools" / "fw.py") == "true" { sibling_sdk } else { root / ".kvasir_sdk" })
# The shared guard and build-all filter (Kvasir_SDK/tools/fw.py), from the SDK this tree builds with
fw := shell('[ -f "$1/tools/fw.py" ] || [ "$1" != "$2" ] || git clone --quiet --depth 1 https://github.com/kvasir-io/Kvasir_SDK.git "$1" >&2; echo "$1/tools/fw.py"', kvasir_root, root / ".kvasir_sdk")
chip_root := env('CHIP_ROOT', tree / 'chip_rp2350')
chip_root_rp2040 := env('CHIP_ROOT_RP2040', tree / 'chip_rp2040')
chip_root_samd21 := env('CHIP_ROOT_SAMD21', tree / 'chip_atsamd21')

board := ""
boards_list := "pico pico2 samd21"
# The boards test-all flashes and tests: the ones that have a probe on the bench (see above - the
# Pico's went to the samd21 on 2026-09-20).
bench_boards := "pico2 samd21"

# The board every single-board recipe acts on
sel := if board == "" { "pico2" } else { board }
build_boards := if board == "" { boards_list } else { board }
test_boards := if board == "" { bench_boards } else { board }

variants := "debug release release_log sanitize"
default_variant := "release_log"
mains := "tty bulk log logb logmix"
# The mains usbstress drives (`test`, `test-all`); the log mains are read with `usblog` instead.
stress_mains := "tty bulk"

is_rp2040 := if sel == "pico" { "yes" } else { "no" }

# The chip package for the selected board
board_chip := if sel == "samd21" { chip_root_samd21 } else if is_rp2040 == "yes" { chip_root_rp2040 } else { chip_root }
# Both roots or none: the SDK checkout and the board's chip package go to CMake together; without them (a lone clone:
# the tools clone in .kvasir_sdk/ has no submodules and never goes to CMake) CMakeLists.txt fetches both and kvasir_devices.
siblings := if kvasir_root != root / ".kvasir_sdk" { path_exists(board_chip) } else { "false" }

# The ARM compiler: clang (the default) or gcc. `just compiler=gcc build-all` here, or KVASIR_COMPILER=gcc in the
# environment (the work tree's `just compiler=gcc build` sets it for every module). A gcc build has trees of its
# own - the clang tree's name with _gcc - so both stay configured side by side.
compiler := env('KVASIR_COMPILER', 'clang')
# The C and C++ libraries: llvm (libc++ + llvm-libc, clang's default) or newlib (libstdc++ + newlib, gcc's default).
# `just libs=newlib build-all` here, or KVASIR_LIBS in the environment (the work tree's `just libs=newlib build`).
# The compiler's own default keeps the tree name above; the other one adds _newlib (clang) or _llvm (gcc): build,
# build_newlib, build_gcc, build_gcc_llvm.
libs := env('KVASIR_LIBS', if compiler == "gcc" { "newlib" } else { "llvm" })
compiler_suffix := shell('python3 -B "$1" config --compiler "$2" --libs "$3" suffix', fw, compiler, libs)
compiler_flag := shell('python3 -B "$1" config --compiler "$2" --libs "$3" cmake-flags', fw, compiler, libs)
build_dir := root / "build_" + sel + compiler_suffix

# Which J-Link the board is on: a nickname or a serial number. No default: a J-Link moves between boards, and a name kept
# here writes the image to whatever board it is on now. Given once, the tree keeps it (_jlink).
probe := ""

# The board on a Kvasir debug probe instead of that J-Link: usb, usb:<serial>, net, net:<name or serial>,
# host:<address>[:<port>], or jlink for the J-Link again (the SDK's KVASIR_DEBUG_PROBE; empty there = the J-Link).
# The tree's cache is the record, this variable a wish: given (`just debug_probe=usb ... cycle`, `just ... set-probe usb`)
# it is applied to the tree, new or not, and said; not given, the tree stays where it is - through `reconfigure` too.
# flash, reset, log and cycle follow the tree.
debug_probe := ""
# What the tree's cache says, read before the call's first recipe runs (just evaluates assignments first): `clean`
# takes the cache, and the configure behind it puts the tree on the same probe.
tree_debug_probe := shell('sed -n "s/^KVASIR_DEBUG_PROBE:[A-Z]*=//p" "$1/CMakeCache.txt" 2>/dev/null || true', build_dir)

# SWD clock in kHz, empty = the probe's maximum. The Pico needs 2 MHz: faster, connects fall back to RUN-pin resets
# and reboots after an announced reset end in the Rescue-DP park.
swd_speed := env('SWD_SPEED', if sel == "pico" { "2000" } else { "" })

host_build_dir := root / "build_host"
usbstress := host_build_dir / "usbstress"

# This list, with examples. `just` on its own.
default:
    @just --list --unsorted
    @echo ""
    @echo "BOARDS    {{ boards_list }}   (currently: {{ sel }} -> {{ build_dir }})"
    @echo "MAINS     {{ mains }}"
    @echo "VARIANTS  {{ variants }}"

# Wipe a build tree the checkout outgrew: a moved source directory, a recorded dependency checkout (any *_ROOT in
# the cache) that no longer exists, a tree configured with another generator (every recipe here drives Ninja), or a
# configure that never finished (an interrupted one leaves a CMakeCache.txt without CMAKE_PROJECT_NAME). Without
# this CMake refuses outright: "the current CMakeCache.txt directory ... is different than the directory".
# Kvasir_SDK/tools/fw.py guard.
[private]
guard:
    @python3 -B "{{ fw }}" guard --tree "{{ build_dir }}" --source "{{ root }}" {{ if siblings == "true" { "--expect CHIP_ROOT='" + board_chip + "'" } else { "" } }}

# Configure the selected board's tree if it is not configured yet
configure: guard
    #!/usr/bin/env bash
    set -euo pipefail
    case " {{ boards_list }} " in *" {{ sel }} "*) ;; *) echo "unknown board '{{ sel }}'; known: {{ boards_list }}" >&2; exit 1 ;; esac
    if [ -f "{{ build_dir }}/CMakeCache.txt" ]; then
        cached_speed=$(sed -n 's/^SWD_SPEED:STRING=//p' "{{ build_dir }}/CMakeCache.txt")
        if [ "$cached_speed" != '{{ swd_speed }}' ]; then
            echo "==> {{ build_dir }}: SWD speed '${cached_speed:-maximum}' -> '{{ if swd_speed == "" { "maximum" } else { swd_speed } }}'"
            cmake -S "{{ root }}" -B "{{ build_dir }}" -DSWD_SPEED='{{ swd_speed }}' >/dev/null
        fi
        # And a debug_probe= given for a tree that exists (Kvasir_SDK/tools/fw.py): applied and said.
        python3 -B "{{ fw }}" debug-probe --tree "{{ build_dir }}" --want '{{ debug_probe }}'
        exit 0
    fi
    # The probe a new tree is on: debug_probe, else what the tree said before it was wiped (Kvasir_SDK/tools/fw.py).
    debug_probe=$(python3 -B "{{ fw }}" debug-probe --first --tree "{{ build_dir }}" --want '{{ debug_probe }}' --before '{{ tree_debug_probe }}')
    roots=()
    if [ "{{ siblings }}" = true ]; then
        roots=(-DKVASIR_ROOT="{{ kvasir_root }}" -DCHIP_ROOT="{{ board_chip }}")
        if [ "{{ is_rp2040 }}" = yes ]; then
            just --justfile "{{ self }}" chip-check "{{ board_chip }}"
        fi
    else
        echo "==> no sibling checkouts; FetchContent will clone into {{ build_dir }}/_deps"
    fi
    # CC/CXX are for the NATIVE sub-builds (uc_log_printer, svd_converter); the ARM
    # toolchain file is chosen by the SDK from COMPILE_TARGET.
    env CC=clang CXX=clang++ cmake -S "{{ root }}" -B "{{ build_dir }}" -G Ninja \
        {{ compiler_flag }} \
        -DUSB_PLAYGROUND_BOARD={{ sel }} \
        "${roots[@]}" \
        -DUSE_FORCE_FETCH=ON \
        ${debug_probe:+-DKVASIR_DEBUG_PROBE="$debug_probe"} \
        {{ if probe == "" { "" } else { "-DJLINK_PROBE='" + probe + "'" } }} \
        -DSWD_SPEED='{{ swd_speed }}'

# A dangling link fails as a missing header minutes into a build. The links into
# kvasir_work's top-level checkouts are the root's `just link` / `just repair`.
# Check an RP2040 package's rp_common and cortex_common before configuring against it
chip-check chip=chip_root_rp2040:
    #!/usr/bin/env bash
    set -euo pipefail
    for p in src/chip/rp_common core/src/cortex_common; do
        [ -d "{{ chip }}/$p" ] || { echo "{{ chip }}/$p is missing or dangling:" \
            "run 'just repair' in the kvasir_work root" >&2; exit 1; }
    done

# Put the tree on a Kvasir debug probe - usb, usb:<serial>, net, net:<name or serial>, host:<address>[:<port>] - or back on its J-Link (jlink); nothing is wiped
set-probe where: configure
    @python3 -B "{{ fw }}" debug-probe --tree "{{ build_dir }}" --want '{{ where }}' --report

# Wipe the selected tree and configure it again
reconfigure: clean configure

# Build one main, all four variants. e.g. `just board=pico build tty`
build main: configure
    cmake --build "{{ build_dir }}" --target {{ main }}

# One board, every main in every variant. Silence is the pass condition.
[private]
build-one: configure
    exec python3 -B "{{ fw }}" build-all --tree "{{ build_dir }}" --ok "{{ sel }}: {{ mains }} built warning-free in all four variants" -- {{ mains }}

# Every main, all variants, on every board. board=X narrows it to one.
build-all:
    #!/usr/bin/env bash
    set -uo pipefail
    failed=()
    for b in {{ build_boards }}; do
        echo "==> board $b"
        just --justfile "{{ self }}" board="$b" build-one || failed+=("$b")
    done
    [ ${#failed[@]} -eq 0 ] || { echo "FAILED: ${failed[*]}" >&2; exit 1; }
    echo "{{ build_boards }}: {{ mains }} built warning-free in all four variants"

# Configure every board's tree without building
configure-all:
    #!/usr/bin/env bash
    set -uo pipefail
    failed=()
    for b in {{ build_boards }}; do
        echo "==> board $b"
        just --justfile "{{ self }}" board="$b" configure || failed+=("$b")
    done
    [ ${#failed[@]} -eq 0 ] && echo "{{ build_boards }}: configured" \
        || { echo "FAILED: ${failed[*]}" >&2; exit 1; }

# ---------------------------------------------------------------------------
# The board
# ---------------------------------------------------------------------------

# Which J-Link the board is on, asked before anything touches it (Kvasir_SDK/tools/fw.py): `just probe=<nickname or
# serial> ...` puts the tree on it, and there it stays; no name anywhere is refused
[private]
_jlink: configure
    @python3 -B "{{ fw }}" jlink --tree "{{ build_dir }}" --want '{{ probe }}'

# Build one main's variant and write it to the selected board over its J-Link
flash main variant=default_variant: _jlink
    cmake --build "{{ build_dir }}" --target flash_{{ main }}_{{ variant }}

# Flash a main and restart the headless log printer on it. The inner loop.
cycle main variant=default_variant: _jlink
    BUILD_DIR="{{ build_dir }}" "{{ root }}/devcycle.sh" {{ main }} {{ variant }}

# Show a main's last N log lines
readlog main lines="60":
    BUILD_DIR="{{ build_dir }}" T={{ main }}_release_log "{{ root }}/readlog.sh" {{ lines }}

# Run uc_log_printer against a flashed main's log
log main variant=default_variant: _jlink
    cmake --build "{{ build_dir }}" --target log_{{ main }}_{{ variant }}

# Reset the selected board through its probe
reset: _jlink
    cmake --build "{{ build_dir }}" --target reset

# ---------------------------------------------------------------------------
# The host side
# ---------------------------------------------------------------------------

# Build the host tool usbstress (native, libusb-1.0 and Boost.Asio)
host-build:
    #!/usr/bin/env bash
    set -uo pipefail
    # Release with its asserts (-O3, no NDEBUG), as CI builds it; a tree configured otherwise before (RelWithDebInfo)
    # is switched in place, once
    ra=(-DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_FLAGS_RELEASE=-O3)
    dir="{{ host_build_dir }}"
    if [ ! -f "$dir/CMakeCache.txt" ]; then
        cmake -S "{{ root }}/host" -B "$dir" -G Ninja "${ra[@]}" || exit 1
    elif ! grep -qxF CMAKE_BUILD_TYPE:STRING=Release "$dir/CMakeCache.txt" \
        || ! grep -qxF CMAKE_CXX_FLAGS_RELEASE:STRING=-O3 "$dir/CMakeCache.txt"; then
        cmake "$dir" "${ra[@]}" > /dev/null || exit 1
    fi
    exec python3 -B "{{ fw }}" build-all --tree "{{ host_build_dir }}" --ok "usbstress, usblog and the host tests built warning-free"

# The host tests (usblog's decoder, the firmware's log backend on the host), e.g. before a hardware run
host-test: host-build
    ctest --test-dir "{{ host_build_dir }}" --output-on-failure -j{{ num_cpus() }}

# Read the log main's log over the board's own USB (no J-Link), decoded with the variant's catalog. ARGS go to
# usblog: --seconds N, --expect-counter 'SOAK\|[TI]\|(\d+)', --csv FILE, --record RAW, --quiet
usblog variant=default_variant *ARGS: host-build
    "{{ host_build_dir }}/usblog" --catalog "{{ build_dir }}/log_{{ variant }}_string_constants.json" {{ ARGS }}

# Run suites against the flashed main on the selected board, e.g. `just board=pico test tty all`.
# `all` resets the board over its J-Link once at the start and again after a suite that failed, so
# a device one suite broke does not fail the next ones - while a suite that leaves the device
# subtly wrong without noticing is caught by the one after it. `--soak` as ARGS runs everything
# four times as long.
test main suite="all" *ARGS: host-build _jlink
    #!/usr/bin/env bash
    set -uo pipefail
    mkdir -p "{{ root }}/results"
    log="{{ root }}/results/{{ sel }}-{{ main }}-{{ suite }}.txt"
    : >"$log"
    if [ "{{ suite }}" != all ]; then
        "{{ usbstress }}" {{ main }} --board {{ sel }} {{ suite }} {{ ARGS }} 2>&1 | tee -a "$log"
        exit "${PIPESTATUS[0]}"
    fi
    failed=()
    reset_board() { cmake --build "{{ build_dir }}" --target reset >/dev/null 2>&1; sleep 2; }
    reset_board
    started=$SECONDS
    for s in $("{{ usbstress }}" --list); do
        "{{ usbstress }}" {{ main }} --board {{ sel }} "$s" {{ ARGS }} 2>&1 | grep -v "^ALL PASSED\|FAILED CHECK\|^$" | tee -a "$log"
        if [ "${PIPESTATUS[0]}" -ne 0 ]; then
            failed+=("$s")
            reset_board
        fi
    done
    echo "{{ main }} on {{ sel }}: $((SECONDS - started)) s" | tee -a "$log"
    if [ ${#failed[@]} -eq 0 ]; then
        echo "ALL PASSED" | tee -a "$log"
    else
        echo "FAILED SUITES: ${failed[*]}" | tee -a "$log"
        exit 1
    fi

# Every main on every bench board: flash, then every suite. No log printer is attached: its
# J-Link reconnects reset the target.
#
# The variant is `sanitize` unless told otherwise: that is the build to JUDGE A CHANGE with (UBSan,
# the integer checks, libc++'s hardening in debug mode). Its reports go to the log, which nobody
# reads here, so the run ends by reading the report counter over the probe: a report fails it.
# `just test-all release_log` is for the throughput numbers only (RESULTS.md) - and only those
# numbers are worth anything from it; sanitize's MiB/s are not comparable.
test-all variant="sanitize":
    #!/usr/bin/env bash
    set -uo pipefail
    failed=()
    bench="{{ kvasir_root }}/tools/kvasir_bench.py"
    for b in {{ test_boards }}; do
        for m in {{ stress_mains }}; do
            echo "==> $b $m ({{ variant }})"
            just --justfile "{{ self }}" board="$b" flash "$m" "{{ variant }}" \
                && just --justfile "{{ self }}" board="$b" test "$m" all \
                || failed+=("$b-$m")
            if [ "{{ variant }}" = sanitize ]; then
                dir=$(just --justfile "{{ self }}" board="$b" _build-dir)
                python3 "$bench" ub "$dir" "${m}_sanitize" || failed+=("$b-$m-sanitizer")
            fi
        done
    done
    [ ${#failed[@]} -eq 0 ] || { echo "FAILED: ${failed[*]}" >&2; exit 1; }
    echo "{{ variant }}: every suite passed on {{ test_boards }}"

[private]
_build-dir:
    @echo "{{ build_dir }}"

# ---------------------------------------------------------------------------

# The sources clang-format governs
[private]
sources:
    @find "{{ root }}/src" "{{ root }}/protocol" "{{ root }}/host/src" \( -name '*.hpp' -o -name '*.cpp' \) -print | sort

# List the sources clang-format would rewrite
format-check:
    #!/usr/bin/env bash
    set -euo pipefail
    mapfile -t files < <(just --justfile "{{ self }}" sources)
    dirty=()
    for f in "${files[@]}"; do
        clang-format --dry-run --Werror "$f" >/dev/null 2>&1 || dirty+=("$f")
    done
    if [ ${#dirty[@]} -eq 0 ]; then echo "${#files[@]} files, all formatted"; exit 0; fi
    printf 'would reformat (%d of %d):\n' "${#dirty[@]}" "${#files[@]}"
    printf '  %s\n' "${dirty[@]#{{ root }}/}"
    exit 1

# Rewrite those sources in place
format:
    #!/usr/bin/env bash
    set -euo pipefail
    mapfile -t files < <(just --justfile "{{ self }}" sources)
    clang-format -i "${files[@]}"
    echo "formatted ${#files[@]} files"

# Remove the selected board's tree
clean:
    rm -rf "{{ build_dir }}"

# Remove every build tree and the cloned SDK tools (.kvasir_sdk/)
clean-all:
    #!/usr/bin/env bash
    set -euo pipefail
    shopt -s nullglob
    rm -rf "{{ root }}"/build_* "{{ root }}/docker_build" "{{ root }}/.kvasir_sdk"
    echo "build trees and the cloned SDK tools removed"

# --- clang-tidy ----------------------------------------------------------------

# Kvasir_SDK/tools/tidy.py with the SDK's .clang-tidy; a source is tidied once per core, from the first tree that has
# it. Findings in this repository fail, the libraries' count as foreign. `just tidy --changed`, `just tidy --fix`,
# `--audit <check>`, `--only '<glob>'`. Configure a board first (`just board=<b> configure`) to include it.
# clang-tidy over every configured clang board tree (exit 0 clean, 1 findings)
[positional-arguments]
tidy *args:
    #!/usr/bin/env bash
    set -euo pipefail
    trees=()
    while read -r t; do trees+=(--tree "$t"); done < <(just --justfile "{{ source_file() }}" tidy-trees)
    [ ${#trees[@]} -gt 0 ] || { echo "no configured clang tree: just configure first" >&2; exit 2; }
    exec python3 -B "{{ kvasir_root }}/tools/tidy.py" "${trees[@]}" --repo "{{ root }}" \
        {{ if path_exists(tree / "tools" / "tidy_keep_workspace.toml") == "true" { "--overlay '" + tree / "tools" / "tidy_keep_workspace.toml" + "'" } else { "" } }} "$@"

# The configured clang board trees `tidy` reads, one per line (the workspace's `just tidy` collects them)
tidy-trees:
    #!/usr/bin/env bash
    set -euo pipefail
    for b in pico2 pico samd21; do
        d=$(KVASIR_COMPILER=clang KVASIR_LIBS=llvm just --justfile "{{ source_file() }}" --set board "$b" --evaluate build_dir)
        [ ! -f "$d/compile_commands.json" ] || echo "$d"
    done

# usb_playground: lab notebook for Claude

USB test firmwares + the `usbstress` host tool: one tree, several boards (`board=pico`, `board=pico2`, `board=samd21`),
several mains, the suites that measure them. Numbers and open bugs: `RESULTS.md`.

**This project's half of the notebook: what is only true here goes here, same turn, short, dated, concrete.**
Whole-bench facts (kvasir_bench.py, printer, RTT, libraries, general traps) go to the `kvasir-*` skill that the routing
table of `../CLAUDE.md` names - load the skill for the area before flashing or debugging here.

## Boards, targets and the suites

- `just board=pico flash tty` (no printer), `just board=pico cycle tty` (flash through the target's printer, which
  stays), `just board=pico readlog tty 200` (last lines; CSV last column = message, the one before `uc_time` in ns).
  That is a tree on a J-Link.
- **A tree on a Kvasir debug probe** (2026-12-06; simulated probe only, no board run yet): `just board=pico2 set-probe
  usb` (`usb:<serial>`, `net`, `net:<name>`, `host:<address>[:<port>]`; back: `set-probe jlink`), or the same wish
  for one call, `just board=pico2 debug_probe=usb cycle tty` - applied to the tree, new or not, and said; the cache
  is the record and `reconfigure` keeps it. Without the justfile: `cmake -DKVASIR_DEBUG_PROBE=usb build_pico2`.
  There `flash` goes through the target's printer when one runs (else `uc_log_probe_tool`), `cycle` is
  `kvasir_bench.py cycle` (flash through the target's printer, which stays; none there: one is started headless,
  after the headless printers surely on that probe are ended - a window that holds the probe, or a printer that may
  be another board's, is a refusal, exit 4, nothing stopped) and `readlog` reads the running printer's history -
  **nothing is killed or flushed**. `--jlink` / `probe=` for such a tree is refused (it names a J-Link:
  the other board). The suites (`test`, `test-all`) flash through the tree's `flash_<target>` as before.
  kvasir-bench/trees.md.
- **`board=samd21` (2026-09-20, first contact)**: `just board=samd21 flash tty sanitize`, `just board=samd21 test tty
  all`, `just board=samd21 test-all`; tree `build_samd21`, targets `tty_*`/`bulk_*` (on no probe now: root board table). Enumerated first
  try, `Usb::selfTest()` ok seven times (`kvasir_bench.py log build_samd21 tty_sanitize`).
- `just test-all` flashes and tests the bench boards, results in `results/`; compare throughput lines with the last
  run. Since 2026-09-20 `pico2` and `samd21` (the Pico's probe went to the SAM D21), both green that day: pico2 75 s +
  112 s, samd21 172 s (tty) + 316 s (bulk) sanitize, 0 sanitizer reports; samd21 green since day one.
- A tree remembers its probe in its CMakeCache: `just probe=<name>` changes it, given once (a moved board used to
  be flashed through the old probe); no board has a default probe since 2026-12-25.
- usbstress `suspend`/`unplug` SKIP unless `usb_playground/udev/99-usb-playground.rules` is installed (sysfs writes).
- `--only <text>` runs one check of a suite; delays are seeded: a failure at "round 25" has the same abort timing
  every run - a reproducer.
- **Reboot with `run_low`, no printer attached** (pico2, 2026-09-20, twice: idle at 12:59, mid `tty` reconfig): the
  RUN pin from outside - probes just replugged into another hub; rerun passed. Read the FAIL line's reset cause before
  blaming firmware.
- **Pico (RP2040), first run 2026-10-02 night** (the board is on no probe now: root board table):
  196 PASS, 0 UB; `bulk` green after the fix below; `tty` fails only `badrequests` "control reads aborted
  mid-transfer" round 25 (LIBUSB_ERROR_OVERFLOW), deterministic (seeded). Cause (`Kvasir::Trace::Ring` in rp_common's
  backend: SETUP fields, the abort's EP_ABORT_DONE spin, each EP0 arm): host abandons GET_DESCRIPTOR(configuration)
  after packet 1 (64 bytes, DATA1) was armed, sends the next SETUP and at once an IN; the controller answers from the
  still-AVAILABLE stale packet before the ISR revokes it (abort waited 447 polls: it was going out). On a SETUP the
  controller clears only the stall arms (RP2040 datasheet 4.1.2.5, md l.22330-22336); stale packet 1 has the right
  answer's DATA1 PID. Fix: rp_common `backend.hpp` revokes EP0 first thing in the interrupt when SETUP_REQ is pending
  (bulk: 0/3 -> 10/10 on that check); tty still loses the race - software narrows the window, cannot close it. Open:
  why tty's ISR is later than on 2026-09-18 (passed then). Picotool `reboot -u/-a` failed once ("device not found"
  after 26 s, tty), passed next run.

## What was measured

- **CPU cost of a data path: `usbstress <main> --board B cpu`** (2026-09-20; `src/CpuMeter.hpp`, protocol 12). Device
  counts main-loop *idle* turns and USB interrupt entries + cycles (SysTick CVR: one load, core cycles on both boards;
  the M0+ has no DWT CYCCNT, and `Kvasir::Startup::IsrProfiler`'s dozen atomics cost more than the interrupt). Idle
  turns under load / idle = core share left. Per path: MiB/s, CPU %, interrupt share, cycles/byte, irq/s, bytes/irq.
  No printer on the probe meanwhile.
- **Count interrupt entries first** (2026-09-20): SAM D21 showed 2 008 irq/s on an IDLE bus (two per frame), 36 000
  to 119 000 /s under traffic at 2 to 8 BYTES each, 34 to 88 % of the core. Probe: `mem16 0x4100501C 1` = INTFLAG
  `0015` on an active bus, INTENSET 0x41005018 = `0018`. `INTFLAG.SUSPEND` is NOT cleared by the module on wakeup,
  whatever figure 32-8 says - the register description ("cleared by writing a one") is right. The WAKEUP branch
  re-enabled the suspend interrupt, which fired at once and enabled WAKEUP, which the next token set. Fixed in
  chip_atsam_common `usb/Backend.hpp`: 1 irq/s idle, host to device 0.023 -> 0.110 MiB/s (sanitize), 0.175 -> 0.480
  (release_log). **Figure vs register description: read the register.**
- **"USB is slow": measure the main loop before the driver** (SAM D21, 2026-09-20). `kvasir_bench.py peek <build>
  <target> turns` (`StressApp`'s counter; any loop counter works, `peek` costs nothing) twice, 10 s apart, during a
  host throughput test: 131 turns/s loaded vs 26 900 idle - one message per turn, 7.6 ms, exactly the host's
  per-message time -> the firmware's per-byte work. Driver cleared by the `fast` suite (`FastIn` fills from the
  interrupt: 0.727 MiB/s one endpoint, 1.098 MiB/s two = full-speed bus limit, as on the RP boards).
- **Arming one packet at a time idles the wire for an interrupt round trip** (FastIn, SAM D21, 2026-09-20): one
  endpoint 0.732 MiB/s, two 1.098 (a second only helps if the first idles); 83 us per packet vs 55.5 us wire. The SAM
  takes a whole transfer and packetises it (`tryTransferInPlace`, up to `EP::MaxTransfer` = 512, one interrupt at the
  end; the RP's `QueueDepth 2` hides the same gap): 0.732 -> 0.932 MiB/s, ~12 000 -> ~1 900 interrupts/s. Traps:
  **bus master** - data in RAM (not a constexpr flash table), word aligned, else `tryTransferInPlace` silently returns
  false; a cancel can drop a partly-sent transfer - ask `EP::sentOfCancelled()` before advancing counters. **Hub/host
  problem or this: compare one endpoint with two.**
- **A loop that ends only when a buffer is full never ends against a fast reader** (same day,
  `StressApp::sendLibStream`): main loop never saw the new mode; looked like the stack replaying data after a halt
  clear. 0.2 s of NOT reading before the halt clear stopped the stream. Reproduce with a dozen lines of pyusb before
  reading stack code.
- **`bulk midstream` "halt clears between reads" lost a message on the SAM D21 - fixed 2026-10-01** (ItsyBitsy,
  ATSAMD21G18A rev D; failed every run since the in-place IN transfers, HEAD too). `send()` from the main loop armed
  the next transfer between the module's completion (BK1RDY cleared, TRCPT1 set) and its interrupt; `freeBuffers()`
  looked at BK1RDY only. A CLEAR_HALT then made `cancel()` read the OLD TRCPT1 as "the new one went out": neither
  replayed nor sent (1-byte message: next read +1; a 512: +10 = 512 mod 251). Fix in chip_atsam_common
  `usb/Backend.hpp`: an IN bank is free only once its completion was reported (`!withController() &&
  !completionPending()`), as `armReceive()` did for OUT; midstream 5/5 (failed every run before). Found with a frozen
  `Kvasir::Trace::Ring` of every arm (size, first pattern byte: device stream continuous) + a backend ring (EPINTFLAG,
  EPSTATUS, PCKSIZE at arm, interrupt, cancel; frozen 30 events after the first 1-byte cancel) showing `ARM trcpt1=1
  bk1rdy=1` right before the CANCEL. Pattern is mod 251: a mismatch's offset = bytes missing mod 251.
- **PCKSIZE.MULTI_PACKET_SIZE of an IN bank DOES count what went out (DS40001882L 32.6.2.10)** (2026-10-01,
  ItsyBitsy rev D; corrects a same-afternoon note saying 0 - read in the interrupt after whole transfers, likely after
  a re-arm). 512 armed, host reading 64 at a time: MPS 64 / 128 / 192; a CLEAR_HALT re-armed the 320 unsent bytes from
  +192, the host went on at byte 192, nothing twice. New midstream check "halt clears between short reads,
  mid-transfer" (reads of 64..448 bytes, a CLEAR_HALT after each; the others read 4096, never stopping mid-transfer).
  Mutant `sentOfCancelled()` = 0 fails it on all three flows. Probe: read the bank at `descriptorTable + ep*0x20 +
  0x10` (`llvm-nm`) with the printer's `read` between pyusb reads.

## The log over the board's own USB (2026-10-10)

- **`log` main + `usblog` host tool** (plans/usb_log_backend/PLAN.md): vendor bulk IN interface (class 255,
  bInterfaceProtocol 0x4C, 2e8a:0009 like bulk), no J-Link. `src/UsbLog.hpp` = uc_log ComBackend (HWConfig picks it
  with `USB_PLAYGROUND_LOG_OVER_USB`, log main only); `host/src/usblog.cpp` reads with libusb, decodes with
  uc_log/remote_fmt as libraries (`add_subdirectory(... SYSTEM)` of the sibling, else fetched) - no printer, no uc_log
  change. **usblog stays standalone here** (dominic, 2026-10-11): linking uc_log/remote_fmt is fine, no usblog code or
  shared helpers move into Kvasir_SDK/uc_log. Run: `just board=pico2 flash log sanitize`, `just board=pico2 usblog
  sanitize [--expect-counter 'SOAK\|[TI]\|(\d+)'] [--seconds N] [--record raw]`; soak load: `kvasir_bench.py poke
  build_pico2 log_sanitize Soak::linesPerTurn 8` / `Soak::isrPeriodUs 100`.
- **Loss accounting**: per-channel sequence number in every packet, taken by dropped records too - the gap is exact
  wherever it was lost (queue full, too big, bytes dropped at a bus reset, host stopped reading). A drop at the END of
  a burst: `pump()` sends a length-0 marker. Restart vs gap: the header's run id (.noInit counter), not the number
  going down. Mutants the host tests kill: in the PLAN.
- **Start usblog before the board boots** to count everything: a reader's first packet per channel only sets the
  number ("N went out before the first one this reader saw").
- **libusb: no timeout on the bulk IN transfers** - a timed-out one is cancelled, partial bytes vs the next transfer
  are the kernel's business; `pump()` flushes, so each ends by itself.
- Host tests: `just host-test` (build_host); CI `.github/workflows/ci.yml` (gcc + clang, lone checkout).
- **usblog reads a catalog once** (2026-10-19, refactor 5.13): `remote_fmt::readCatalogFile` (glaze; was three
  nlohmann parses), `SignatureTable::fromSites`; refuses a catalog without "Sites".
- **Image identity (2026-10-10)**: each run starts with a hello (channel 0x80: image CRC from IMAGE_CRC's descriptor),
  repeated each second; `usblog --build <tree>` decodes a run only with the catalog whose `_flash.hex` has that CRC,
  `--catalog X` refuses other images, records wait for the hello. A catalog without "Sites" (build in progress) is
  skipped; its "FrameCheck" picks the frame kind (0x57 + CRC-8 or 0x58).
- **Transition scenarios**: `tools/usblog_scenarios.py --board pico|pico2 --scenario all|mix|<name> --runs N` (resets
  of three kinds swept by lines, reader restarts, stalls, port disable, authorized, runtime suspend, image A/B flashes,
  levels; mix = logmix with printer + usblog); one JSON line per run in `--out` (default build_host/usblog_scenarios/).
  Traps: a leftover reader holds the interface (`usblog`: "cannot claim ... (another reader?)"); write `disable` via
  `.../usb1-portN/disable` (the device's `port` link is gone while off); a poke whose write reboots an RP2040 at once
  parks it in the boot ROM (kvasir-bench). Two log-main boards on the host: `--serial` (the harness does).
- **Quiet device + reset**: a reader that saw no record of the old run sees no restart, only the new run's first
  record. Expect restarts only under load.

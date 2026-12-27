#!/usr/bin/env python3
"""The USB log's transitions, scripted.

Each scenario repeats one disturbance with its timing swept in steps, while `usblog` reads the `log` main's log, and
judges every run exactly: usblog's exit code (a counter step the announced losses do not explain, a record that does
not decode, a sequence going back within a run, a run decoded with another image's strings all fail it) plus what the
scenario expects (restarts seen, boot lines received, nothing lost where nothing may be lost).

    tools/usblog_scenarios.py --board pico --scenario reset-sysresetreq --runs 20
    tools/usblog_scenarios.py --board pico --scenario all --runs 10

The board is driven over its J-Link (kvasir_bench.py poke: the soak's load, a reset from inside the firmware after a
chosen number of lines) and over sysfs (the USB port, `authorized`, runtime suspend). Results are appended to
<--out>/scenarios_<board>.jsonl (default build_host/usblog_scenarios/).
"""
from __future__ import annotations

import argparse
import json
import os
import re
import signal
import subprocess
import sys
import time
from dataclasses import dataclass, field
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
KV = ROOT.parent
BENCH = KV / "Kvasir_SDK" / "tools" / "kvasir_bench.py"
USBLOG = ROOT / "build_host" / "usblog"
RUNS = ROOT / "build_host" / "usblog_scenarios"   # --out
COUNTER = r"SOAK\|[TI]\|([0-9]+)"
VID_PID = ("2e8a", "0009")

SUMMARY = re.compile(r"usblog: (\d+) records, (\d+) lost, (\d+) bytes skipped, (\d+) resyncs, (\d+) not decoded, "
                     r"(\d+) anomalies, (\d+) of a refused image, (\d+) without a hello, (\d+) hellos"
                     r"(?:, (\d+) counter lines, (\d+) counter failures)?")
CHANNEL = re.compile(
    r"usblog:   channel (\d+): (\d+) records, (\d+) lost, (\d+) restarts, (\d+) before the first")


@dataclass
class Board:
    name: str
    build: Path
    target: str = "log_sanitize"

    def poke(self, symbol: str, value: int, resets: bool = False) -> None:
        """`resets`: the write makes the board reset, so the read back after it fails - that is no error."""
        r = subprocess.run([sys.executable, str(BENCH), "poke", str(self.build), self.target, symbol, str(value)],
                           capture_output=True, text=True, timeout=60)
        if r.returncode != 0 and not (resets and "wrote" in r.stdout + r.stderr):
            raise RuntimeError(f"poke {symbol}: {r.stdout}{r.stderr}")

    def jlink_reset(self) -> None:
        r = subprocess.run(["cmake", "--build", str(self.build), "--target", "reset"], capture_output=True, text=True,
                           timeout=120)
        if r.returncode != 0:
            raise RuntimeError(f"reset: {r.stdout[-2000:]}{r.stderr[-2000:]}")

    def flash(self, target: str) -> None:
        r = subprocess.run(["cmake", "--build", str(self.build), "--target", f"flash_{target}"], capture_output=True,
                           text=True, timeout=300)
        if r.returncode != 0:
            raise RuntimeError(
                f"flash {target}: {r.stdout[-2000:]}{r.stderr[-2000:]}")
        self.target = target

    def load(self, lines_per_turn: int, isr_us: int) -> None:
        self.poke("Soak::linesPerTurn", lines_per_turn)
        self.poke("Soak::isrPeriodUs", isr_us)


BOARD = ""   # the board this run drives: its log device is "usb_playground log <board>"


def usb_device() -> Path | None:
    for d in Path("/sys/bus/usb/devices").iterdir():
        try:
            if (d / "idVendor").read_text().strip() == VID_PID[0] and \
               (d / "idProduct").read_text().strip() == VID_PID[1] and \
               (d / "product").read_text().strip() == f"usb_playground log {BOARD}":
                return d
        except OSError:
            continue
    return None


def usb_serial() -> str:
    d = wait_device()
    return (d / "serial").read_text().strip()


def port_of(dev: Path) -> Path:
    return (dev / "port").resolve()


def wait_device(timeout: float = 15) -> Path:
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        d = usb_device()
        if d is not None:
            return d
        time.sleep(0.05)
    raise RuntimeError("the log device did not come back")


LIVE: list["Reader"] = []


def stop_all_readers() -> None:
    """A scenario that failed half-way must not leave its usblog holding the interface for the next one."""
    for r in LIVE:
        if r.proc is not None and r.proc.poll() is None:
            r.proc.send_signal(signal.SIGINT)
            try:
                r.proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                r.proc.kill()
    LIVE.clear()


@dataclass
class Reader:
    """usblog in the background: started, judged on stop."""
    build: Path
    tag: str
    proc: subprocess.Popen | None = None
    out: Path = field(init=False)
    err: Path = field(init=False)

    def start(self) -> None:
        RUNS.mkdir(parents=True, exist_ok=True)
        self.out = RUNS / f"{self.tag}.txt"
        self.err = RUNS / f"{self.tag}.err"
        self.proc = subprocess.Popen([str(USBLOG), "--build", str(self.build), "--serial", usb_serial(),
                                      "--expect-counter", COUNTER],
                                     stdout=self.out.open("w"), stderr=self.err.open("w"))
        LIVE.append(self)

    def sessions(self) -> int:
        return self.err.read_text().count("usblog: reading interface")

    def wait_sessions(self, n: int, timeout: float = 20) -> None:
        end = time.monotonic() + timeout
        while self.sessions() < n:
            if time.monotonic() > end:
                raise RuntimeError(
                    f"usblog did not open the device ({self.sessions()} sessions, wanted {n})")
            time.sleep(0.05)

    def lines(self) -> str:
        return self.out.read_text()

    def stop_signal(self, sig: int) -> None:
        assert self.proc is not None
        self.proc.send_signal(sig)

    def stop(self) -> dict:
        assert self.proc is not None
        self.proc.send_signal(signal.SIGINT)
        code = self.proc.wait(timeout=30)
        err = self.err.read_text()
        m = SUMMARY.search(err)
        if m is None:
            return {"exit": code, "summary": None, "err": err[-2000:]}
        keys = ["records", "lost", "skipped", "resyncs", "not_decoded", "anomalies", "refused", "no_hello", "hellos",
                "counter_lines", "counter_failures"]
        summary = {k: int(v) if v is not None else 0 for k,
                   v in zip(keys, m.groups())}
        channels = {int(c[0]): {"records": int(c[1]), "lost": int(c[2]), "restarts": int(c[3]),
                                "before_first": int(c[4])} for c in CHANNEL.findall(err)}
        return {"exit": code, "summary": summary, "channels": channels}


def judge(result: dict, expect_restarts: int | None = None, no_loss: bool = False,
          boot_lines: int | None = None, text: str = "") -> list[str]:
    why: list[str] = []
    if result.get("summary") is None:
        return [f"no summary from usblog (exit {result['exit']}): {result.get('err', '')}"]
    s = result["summary"]
    if result["exit"] != 0:
        why.append(f"usblog exit {result['exit']}")
    for k in ("not_decoded", "anomalies", "refused", "counter_failures"):
        if s[k] != 0:
            why.append(f"{k}={s[k]}")
    restarts = result["channels"].get(0, {}).get("restarts", 0)
    if expect_restarts is not None and restarts != expect_restarts:
        why.append(
            f"restarts on channel 0: {restarts}, expected {expect_restarts}")
    if no_loss and s["lost"] != 0:
        why.append(f"lost={s['lost']} where nothing may be lost")
    if boot_lines is not None:
        # plus the first run's own boot line when the reader saw that run from its first record on (the device keeps
        # its records until a host reads them)
        expected = boot_lines + \
            (1 if result["channels"].get(0, {}).get(
                "before_first", 1) == 0 else 0)
        n = text.count("Boot::logBoot: boot:")
        if n != expected:
            why.append(f"{n} boot lines, expected {expected}")
        # a restart's records before its first one are lost only if the queue overflowed before the host read it:
        # the boot (no load) never fills it
        for m in re.finditer(r"channel (\d+): the target started again; (\d+) log records? before this one lost", text):
            if int(m.group(2)) != 0:
                why.append(
                    f"channel {m.group(1)}: {m.group(2)} records of a new run lost before its first")
    return why


def record(scenario: str, board: str, run: int, param: str, why: list[str], result: dict) -> bool:
    ok = not why
    line = {"time": time.strftime("%F %T"), "scenario": scenario, "board": board, "run": run, "param": param,
            "pass": ok, "why": why, "summary": result.get("summary"), "channels": result.get("channels"),
            "rtt": result.get("rtt")}
    with (RUNS / f"scenarios_{BOARD}.jsonl").open("a") as f:
        f.write(json.dumps(line) + "\n")
    print(
        f"{scenario} #{run} [{param}]: {'PASS' if ok else 'FAIL ' + '; '.join(why)}", flush=True)
    return ok


# ---- the scenarios ----------------------------------------------------------------------------------------------

def scenario_reset(board: Board, runs: int, kind: str) -> tuple[int, int]:
    """T8/T1: a reset while records are in flight. sysresetreq / watchdog: from inside the firmware after a swept
    number of soak lines; jlink: the probe's reset at a swept delay. One usblog for all runs: every reset must show as
    exactly one restart with its boot line, and nothing of a new run may be lost before its first record."""
    passes = 0
    for i in range(runs):
        reader = Reader(board.build, f"{board.name}_reset_{kind}_{i}")
        reader.start()
        reader.wait_sessions(1)
        time.sleep(1.2)                                # the run's hello
        board.load(4, 200)
        # lines into the burst, swept; the 20 000 in front keep the reset ~1.5 s clear of the poke's J-Link session:
        # a probe that talks to an RP2040 while it reboots recovers it through the Rescue DP, which parks core 0 in
        # the boot ROM (CHIP_RESET.HAD_PSM_RESTART, PC 0x30) - a bench effect, kvasir-chip-rp
        after = 20_000 + (i * 37) % 400
        if kind == "jlink":
            time.sleep(0.05 + (i % 20) * 0.05)
            board.jlink_reset()
            param = f"jlink after {0.05 + (i % 20) * 0.05:.2f} s"
        else:
            board.poke("Soak::resetAfterLines", after)
            board.poke("Soak::resetKind", 1 if kind ==
                       "sysresetreq" else 2, resets=True)
            param = f"{kind} after {after} lines"
        reader.wait_sessions(2, timeout=30)
        # boot lines + a hello of the new run
        time.sleep(2.5)
        result = reader.stop()
        why = judge(result, expect_restarts=1,
                    boot_lines=1, text=reader.lines())
        passes += record(f"reset-{kind}", board.name, i, param, why, result)
    return runs, passes


def scenario_reader_restart(board: Board, runs: int) -> tuple[int, int]:
    """T2/T3: usblog stopped and started again mid-burst (the host closes and reopens the interface)."""
    passes = 0
    board.load(4, 200)
    for i in range(runs):
        reader = Reader(board.build, f"{board.name}_reader_{i}")
        reader.start()
        reader.wait_sessions(1)
        dwell = 1.5 + (i % 10) * 0.25
        time.sleep(dwell)
        result = reader.stop()
        time.sleep((i % 6) * 0.1)
        why = judge(result)
        if result.get("summary") and result["summary"]["records"] == 0:
            why.append("no records")
        passes += record("reader-restart", board.name, i,
                         f"dwell {dwell:.2f} s, gap {(i % 6) * 0.1:.1f} s", why, result)
    board.load(0, 0)
    return runs, passes


def scenario_stall(board: Board, runs: int) -> tuple[int, int]:
    """T4: the host stops reading (queue full -> draining -> full)."""
    passes = 0
    board.load(4, 200)
    reader = Reader(board.build, f"{board.name}_stall")
    reader.start()
    reader.wait_sessions(1)
    time.sleep(1.5)
    for i in range(runs):
        stall = 0.05 + (i % 15) * 0.35
        reader.stop_signal(signal.SIGSTOP)
        time.sleep(stall)
        reader.stop_signal(signal.SIGCONT)
        time.sleep(0.7)
    result = reader.stop()
    board.load(0, 0)
    why = judge(result)
    ok = record("stall", board.name, 0,
                f"{runs} stalls of 0.05..5 s", why, result)
    return runs, runs if ok else 0


def scenario_port(board: Board, runs: int, how: str) -> tuple[int, int]:
    """T5/T6: the device taken off the bus (port disable) or unconfigured (authorized=0) mid-transfer."""
    passes = 0
    board.load(4, 200)
    reader = Reader(board.build, f"{board.name}_{how}")
    reader.start()
    reader.wait_sessions(1)
    time.sleep(1.5)
    for i in range(runs):
        dev = wait_device()
        off = 0.1 + (i % 10) * 0.2
        time.sleep((i % 7) * 0.03)
        if how == "port":
            port = port_of(dev) / "disable"
            port.write_text("1")
            time.sleep(off)
            port.write_text("0")
        else:
            auth = dev / "authorized"
            auth.write_text("0")
            time.sleep(off)
            auth.write_text("1")
        reader.wait_sessions(i + 2, timeout=20)
        time.sleep(1.5)
    result = reader.stop()
    board.load(0, 0)
    why = judge(result, expect_restarts=0)
    ok = record(how, board.name, 0,
                f"{runs} times, off 0.1..1.9 s", why, result)
    return runs, runs if ok else 0


def scenario_suspend(board: Board, runs: int) -> tuple[int, int]:
    """T7: runtime suspend while nothing reads, resume when usblog opens it again; the device logs slowly."""
    passes = 0
    dev = wait_device()
    (dev / "power" / "autosuspend_delay_ms").write_text("50")
    (dev / "power" / "control").write_text("auto")
    board.load(1, 0)
    try:
        for i in range(runs):
            reader = Reader(board.build, f"{board.name}_suspend_{i}")
            reader.start()
            reader.wait_sessions(1)
            time.sleep(1.5)
            result = reader.stop()
            time.sleep(0.3 + (i % 5) * 0.2)   # suspended meanwhile
            status = (wait_device() / "power" /
                      "runtime_status").read_text().strip()
            why = judge(result)
            passes += record("suspend", board.name, i,
                             f"runtime_status {status} before reopen", why, result)
    finally:
        board.load(0, 0)
        d = usb_device()
        if d is not None:
            (d / "power" / "control").write_text("on")
    return runs, passes


def scenario_image(board: Board, runs: int) -> tuple[int, int]:
    """T9: a new image flashed while usblog runs: every run decoded with its own image's strings."""
    passes = 0
    reader = Reader(board.build, f"{board.name}_image")
    reader.start()
    for i in range(runs):
        target = "logb_sanitize" if i % 2 == 0 else "log_sanitize"
        board.flash(target)
        wait_device(20)
        time.sleep(2.5)
    result = reader.stop()
    text = reader.lines()
    why = judge(result)
    # each run: its hello named the right catalog, and its IMAGE line is the image's own
    named = re.findall(
        r"run \d+: image 0x[0-9a-f]+, strings from \S*/(\w+?)_string_constants\.json", text)
    images = re.findall(r"IMAGE\|([AB])\|", text)
    expect = ["logb_sanitize" if i %
              2 == 0 else "log_sanitize" for i in range(runs)]
    if named[-runs:] != expect:
        why.append(f"catalogs {named[-runs:]}, expected {expect}")
    if images[-runs:] != ["B" if i % 2 == 0 else "A" for i in range(runs)]:
        why.append(f"IMAGE lines {images[-runs:]}")
    ok = record("image-switch", board.name, 0,
                f"{runs} flashes A/B", why, result)
    board.target = "log_sanitize"
    return runs, runs if ok else 0


def scenario_levels(board: Board, runs: int) -> tuple[int, int]:
    """What the boot logs at each level and from a scope with its own floor, and a function deep in templates:
    the right lines arrive with their level, the compiled-out one never, the long signature becomes the short name and
    module the printer shows."""
    passes = 0
    for i in range(runs):
        reader = Reader(board.build, f"{board.name}_levels_{i}")
        reader.start()
        reader.wait_sessions(1)
        board.jlink_reset()
        reader.wait_sessions(2, timeout=30)
        time.sleep(2.5)
        result = reader.stop()
        text = reader.lines()
        # a quiet device: the reader may see no record of the run before the reset
        why = judge(result)
        want = {
            r"trace \[\] logLevelsAndSignatures: LEVEL\|trace": "trace line with its level",
            r"debug \[\] logLevelsAndSignatures: LEVEL\|debug": "debug line",
            r"error \[\] logLevelsAndSignatures: LEVEL\|error": "error line",
            r" warn \[levelscope\] LevelScope::run: LEVEL\|scoped warn": "the scope's warn line, module levelscope",
            r"info \[deep\.nested\.templates\.holder\] Holder<.*>::say: SIG\|long signature 42 3":
            "the long signature as short name and module",
        }
        for pattern, what in want.items():
            if not re.search(pattern, text):
                why.append(f"missing: {what}")
        if "compiled out" in text:
            why.append("a line below its scope's floor arrived")
        passes += record("levels", board.name, i,
                         "boot after a J-Link reset", why, result)
    return runs, passes


def hello_time(board: Board) -> float:
    """A short-lived usblog that exits at the first hello: its CLOCK_MONOTONIC time (time.monotonic()'s clock)."""
    err = RUNS / f"{board.name}_hello_time.err"
    with err.open("w") as e:
        p = subprocess.Popen([str(USBLOG), "--build", str(board.build), "--serial", usb_serial(),
                              "--exit-after-hello", "--quiet"], stdout=subprocess.DEVNULL, stderr=e)
        try:
            p.wait(timeout=30)
        except subprocess.TimeoutExpired:
            p.send_signal(signal.SIGINT)
            p.wait(timeout=10)
    text = err.read_text()
    m = re.search(r"hello at ([0-9.]+)", text)
    if m is None:
        raise RuntimeError(f"no hello in 30 s; usblog said: {text[-1500:]}")
    return float(m.group(1))


def scenario_attach(board: Board, runs: int, printer_running: bool = False) -> tuple[int, int]:
    """A fresh usblog (a new process, the catalog loaded cold) attaches mid-run, at 0..2.5 s past a hello in 1/8 s
    steps - just before, on and just after the next hello, inside the soak's burst. Pass: nothing decoded before the
    run's hello, nothing reported lost that the reader never saw (the first number is the join point), and from there
    every counter step explained, as always."""
    passes = 0
    if not printer_running:
        # the board may still run another image (a mix scenario's logmix): the pokes need this tree's own symbols
        board.flash("log_sanitize")
        wait_device(20)
        time.sleep(2.0)
    board.load(4, 200)
    # the soak with no reader: the device's queue fills
    time.sleep(3.0)
    for i in range(runs):
        delay = (i % 21) * 0.125
        try:
            t0 = hello_time(board)
        except RuntimeError as e:
            # no hello for a fresh reader: the backend's state goes into the record, and the run fails
            q = subprocess.run([sys.executable, str(BENCH), "peek", str(board.build), board.target,
                                "UsbLog::Backend<.*>::pumped", "UsbLog::Backend<.*>::head", "UsbLog::Backend<.*>::tail",
                                "Soak::threadSent"], capture_output=True, text=True, timeout=60)
            state = (q.stdout + q.stderr).strip().replace("\n", " | ")
            record("attach-midrun" + ("-mix" if printer_running else ""), board.name, i, f"{delay:.3f} s after a hello",
                   [f"no hello for a fresh reader: {e}", state], {"exit": None})
            continue
        time.sleep(max(0.0, t0 + delay - time.monotonic()))
        reader = Reader(
            board.build, f"{board.name}_attach{'_mix' if printer_running else ''}_{i}")
        reader.start()
        reader.wait_sessions(1)
        time.sleep(3.0)
        result = reader.stop()
        why = judge(result)
        text = reader.lines()
        first_line = next((l for l in text.splitlines()
                          if not l.startswith("[usblog]")), "")
        run_line = text.find("[usblog] run ")
        if first_line and run_line != -1 and text.find(first_line) < run_line:
            why.append(
                "a record was printed before its run's hello named the image")
        # a loss announced on top of what the device dropped is the reader's invention: a gap may only be a drop of
        # the device after the join point (the queue was full while nobody read) - and after the join the reader keeps
        # up, so there are no gaps at all once the first queue full of old records is through
        s_ = result.get("summary") or {}
        if s_.get("counter_lines", 0) < 1000:
            why.append(
                f"only {s_.get('counter_lines', 0)} soak lines: the load is not running")
        passes += record("attach-midrun" + ("-mix" if printer_running else ""), board.name, i,
                         f"{delay:.3f} s after a hello", why, result)
        time.sleep(0.5)
    board.load(0, 0)
    return runs, passes


def scenario_attach_mix(board: Board, runs: int) -> tuple[int, int]:
    """Both sinks: usblog attaches mid-run while the printer already runs (attach-midrun with logmix), and the printer
    attaches mid-run while usblog already runs (judged over the printer's new .rttlog from its first line)."""
    board.target = "logmix_sanitize"
    if printer_pid(board) is not None:
        printer(board, "stop")
    board.flash("logmix_sanitize")
    wait_device(20)
    printer(board, "start")
    time.sleep(2.0)
    n1, p1 = scenario_attach(board, runs, printer_running=True)
    # the printer attaches mid-run: usblog runs throughout
    p2 = 0
    board.load(4, 200)
    for i in range(runs):
        printer(board, "stop")
        reader = Reader(board.build, f"{board.name}_printer_attach_{i}")
        reader.start()
        reader.wait_sessions(1)
        time.sleep(1.0 + (i % 21) * 0.125)
        printer(board, "start")
        rtt_file = newest_rttlog(board)
        time.sleep(3.0)
        result = reader.stop()
        why = judge(result)
        rwhy, r = rtt_judge(rtt_file, 0)
        why += rwhy
        result["rtt"] = {k: v for k, v in r.items() if k != "first_failures"}
        p2 += record("printer-attach-midrun", board.name, i, f"printer starts {1.0 + (i % 21) * 0.125:.3f} s in", why,
                     result)
    board.load(0, 0)
    printer(board, "stop")
    board.flash("log_sanitize")
    wait_device(20)
    return n1 + runs, p1 + p2


# ---- both sinks at once: logmix (RTT through the printer AND USB through usblog) ------------------------------

def printer(board: Board, action: str) -> str:
    r = subprocess.run([sys.executable, str(BENCH), "printer", action, str(board.build), board.target],
                       capture_output=True, text=True, timeout=120)
    return r.stdout + r.stderr


def printer_pid(board: Board) -> int | None:
    log_dir = str(board.build / "rtt_log" / board.target)
    for p in Path("/proc").iterdir():
        if not p.name.isdigit():
            continue
        try:
            cmd = (p / "cmdline").read_bytes().split(b"\0")
        except OSError:
            continue
        if cmd and cmd[0].endswith(b"uc_log_printer") and log_dir.encode() in b" ".join(cmd):
            return int(p.name)
    return None


def newest_rttlog(board: Board) -> Path:
    logs = sorted((board.build / "rtt_log" /
                  board.target).glob("*.rttlog"), key=lambda p: p.stat().st_mtime)
    return logs[-1]


def rtt_judge(path: Path, since: int) -> tuple[list[str], dict]:
    sys.path.insert(0, str(Path(__file__).parent))
    import rttlog_check   # noqa: PLC0415
    r = rttlog_check.check(str(path), since)
    why = [
        f"rtt: {r['failures']} counter failures {r['first_failures']}"] if r["failures"] else []
    if r["counter_lines"] == 0:
        why.append("rtt: no counter lines")
    return why, r


def lines_of(path: Path) -> int:
    with path.open() as f:
        return sum(1 for _ in f)


def scenario_mixed(board: Board, runs: int, kind: str) -> tuple[int, int]:
    """Both sinks at once. printer: the printer stopped and started while USB runs; port: USB unplugged while RTT
    runs; reset: SYSRESETREQ with both readers; stall: both readers stopped (SIGSTOP) at once. Each sink judged on its
    own: usblog's exit and counters, and the printer's .rttlog through tools/rttlog_check.py."""
    board.target = "logmix_sanitize"
    if printer_pid(board) is not None:
        printer(board, "stop")
    board.flash("logmix_sanitize")
    wait_device(20)
    printer(board, "start")
    time.sleep(2.0)
    passes = 0
    for i in range(runs):
        rtt_file = newest_rttlog(board)
        rtt_from = lines_of(rtt_file)
        reader = Reader(board.build, f"{board.name}_mix_{kind}_{i}")
        reader.start()
        reader.wait_sessions(1)
        time.sleep(1.5)
        board.load(4, 200)
        time.sleep(1.0)
        expect_restarts = 0
        if kind == "printer":
            printer(board, "stop")
            time.sleep(0.2 + (i % 10) * 0.3)
            printer(board, "start")
            rtt_file = newest_rttlog(board)   # a new printer writes a new file
            rtt_from = 0
            param = f"printer off {0.2 + (i % 10) * 0.3:.1f} s"
        elif kind == "port":
            dev = wait_device()
            port = port_of(dev) / "disable"
            off = 0.1 + (i % 10) * 0.2
            port.write_text("1")
            time.sleep(off)
            port.write_text("0")
            reader.wait_sessions(2, timeout=20)
            param = f"USB off {off:.1f} s"
        elif kind == "reset":
            board.poke("Soak::resetAfterLines", 20_000 + (i * 37) % 400)
            board.poke("Soak::resetKind", 1, resets=True)
            try:
                reader.wait_sessions(2, timeout=20)
            except RuntimeError:
                # no new run: recover the board, and the run fails
                result = reader.stop()
                board.jlink_reset()
                wait_device(20)
                time.sleep(2.0)
                record(f"mix-{kind}", board.name, i, f"sysresetreq after {20_000 + (i * 37) % 400} lines",
                       ["the board did not come back within 20 s of the reset"], result)
                continue
            time.sleep(1.0)
            board.load(4, 200)
            expect_restarts = 1
            param = f"sysresetreq after {20_000 + (i * 37) % 400} lines"
        else:   # stall
            pid = printer_pid(board)
            stall = 0.1 + (i % 10) * 0.4
            assert reader.proc is not None
            reader.proc.send_signal(signal.SIGSTOP)
            if pid:
                os.kill(pid, signal.SIGSTOP)
            time.sleep(stall)
            if pid:
                os.kill(pid, signal.SIGCONT)
            reader.proc.send_signal(signal.SIGCONT)
            param = f"both readers stopped {stall:.1f} s"
        time.sleep(3.0)
        board.load(0, 0)
        time.sleep(1.5)   # the printer drains its rings
        result = reader.stop()
        why = judge(result, expect_restarts=expect_restarts)
        rwhy, r = rtt_judge(rtt_file, rtt_from)
        why += rwhy
        result["rtt"] = {k: v for k, v in r.items() if k != "first_failures"}
        passes += record(f"mix-{kind}", board.name, i, param, why, result)
    printer(board, "stop")
    # the next scenario's pokes use log_sanitize's symbols
    board.flash("log_sanitize")
    wait_device(20)
    return runs, passes


SCENARIOS = {
    "reset-sysresetreq": lambda b, n: scenario_reset(b, n, "sysresetreq"),
    "reset-watchdog": lambda b, n: scenario_reset(b, n, "watchdog"),
    "reset-jlink": lambda b, n: scenario_reset(b, n, "jlink"),
    "reader-restart": scenario_reader_restart,
    "stall": scenario_stall,
    "port": lambda b, n: scenario_port(b, n, "port"),
    "authorized": lambda b, n: scenario_port(b, n, "authorized"),
    "suspend": scenario_suspend,
    "image-switch": scenario_image,
    "levels": scenario_levels,
    "attach-midrun": scenario_attach,
    "mix-printer": lambda b, n: scenario_mixed(b, n, "printer"),
    "mix-port": lambda b, n: scenario_mixed(b, n, "port"),
    "mix-reset": lambda b, n: scenario_mixed(b, n, "reset"),
    "mix-stall": lambda b, n: scenario_mixed(b, n, "stall"),
    "mix-attach": scenario_attach_mix,
}


def main() -> int:
    global BOARD, RUNS
    ap = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--board", required=True,
                    choices=["pico", "pico2", "samd21"])
    ap.add_argument("--scenario", required=True,
                    choices=[*SCENARIOS, "all", "mix"])
    ap.add_argument("--runs", type=int, default=10)
    ap.add_argument("--out", type=Path, default=RUNS,
                    help="where the readers' output and the JSON lines go")
    args = ap.parse_args()
    BOARD = args.board
    RUNS = args.out
    RUNS.mkdir(parents=True, exist_ok=True)
    board = Board(args.board, ROOT / f"build_{args.board}")
    single = [n for n in SCENARIOS if not n.startswith("mix-")]
    names = single if args.scenario == "all" else [n for n in SCENARIOS if n.startswith("mix-")] \
        if args.scenario == "mix" else [args.scenario]
    total = {}
    for name in names:
        try:
            total[name] = SCENARIOS[name](board, args.runs)
        except Exception as e:   # noqa: BLE001 - a scenario that cannot finish is a failure of it
            print(f"{name}: ERROR {e}", flush=True)
            total[name] = (args.runs, 0)
        finally:
            stop_all_readers()
            try:
                board.load(0, 0)
            except Exception:   # noqa: BLE001
                pass
    for name, (n, p) in total.items():
        print(f"== {name}: {p}/{n}")
    return 0 if all(p == n for n, p in total.values()) else 1


if __name__ == "__main__":
    sys.exit(main())

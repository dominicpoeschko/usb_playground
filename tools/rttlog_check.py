#!/usr/bin/env python3
"""The RTT side of a both-sinks run (logmix): the printer's .rttlog checked the way usblog checks USB.

Per RTT channel, the soak's counter (SOAK|T|n on the thread ring, SOAK|I|n on the interrupt ring) must step by one,
or by one plus the records the firmware announced lost in between ("N log records lost on this channel", the
LossPolicy::Counted line, which comes on the ring that lost them). A boot line starts the counting again. Any other
step is a silent loss, a duplicate or a reorder: FAIL. Lines the printer could not decode are counted too.
A new run (a reset) is told per channel by its counter starting at 0 again (the soak's counters are zeroed at boot)
while the target time goes back: the printer merges the rings by time, so a new run's interrupt line can come before
its boot line in the file. A counter that goes back to anything else is a replay of old records: FAIL.

    tools/rttlog_check.py build_pico/rtt_log/logmix_sanitize/<stamp>.rttlog [--since-line N]
Prints one summary line; exit 0 = every step explained.
"""
from __future__ import annotations

import argparse
import csv
import re
import sys

COUNTER = re.compile(r"SOAK\|[TI]\|(\d+)")
LOST = re.compile(r"(\d+) log records lost on this channel")


def check(path: str, since: int = 0) -> dict:
    last: dict[str, int] = {}
    lost_since: dict[str, int] = {}
    last_time: dict[str, int] = {}
    out = {"lines": 0, "counter_lines": 0, "failures": 0, "announced_lost": 0, "boots": 0, "unparsed": 0,
           "first_failures": []}
    with open(path, newline="") as f:
        rows = csv.reader(f)
        next(rows, None)   # header
        for i, row in enumerate(rows):
            if i < since or len(row) < 8:
                continue
            out["lines"] += 1
            channel, message = row[1], row[7]
            t = re.match(r"(\d+)", row[6])
            uc_time = int(t.group(1)) if t else None   # "7940126ns"
            if "boot:" in message and "Boot::logBoot" in row[4]:
                out["boots"] += 1
                continue
            if row[5] == "" and row[6] == "":
                out["unparsed"] += 1
            m = LOST.search(message)
            if m:
                n = int(m.group(1))
                out["announced_lost"] += n
                lost_since[channel] = lost_since.get(channel, 0) + n
                continue
            m = COUNTER.search(message)
            if not m:
                continue
            value = int(m.group(1))
            out["counter_lines"] += 1
            # the time of this channel's last counter line: a new run's first one is earlier
            time_back = uc_time is not None and channel in last_time and uc_time < last_time[
                channel]
            if uc_time is not None:
                last_time[channel] = uc_time
            if value == 0 and time_back:   # this channel's new run
                out["restarts"] = out.get("restarts", 0) + 1
                last.pop(channel, None)
                lost_since.pop(channel, None)
            if channel in last:
                step = value - last[channel]
                allowed = 1 + lost_since.get(channel, 0)
                if step <= 0 or step > allowed:
                    out["failures"] += 1
                    if len(out["first_failures"]) < 5:
                        out["first_failures"].append(f"line {i + 2}: ch {channel} {value} after {last[channel]}, "
                                                     f"{lost_since.get(channel, 0)} announced")
            last[channel] = value
            lost_since[channel] = 0
    return out


def main() -> int:
    ap = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("rttlog")
    ap.add_argument("--since-line", type=int, default=0)
    args = ap.parse_args()
    r = check(args.rttlog, args.since_line)
    print(f"rttlog: {r['lines']} lines, {r['counter_lines']} counter lines, {r['failures']} counter failures, "
          f"{r['announced_lost']} announced lost, {r['boots']} boots, {r['unparsed']} unparsed"
          + ("".join(f"\n  {x}" for x in r["first_failures"])))
    return 0 if r["failures"] == 0 else 1


if __name__ == "__main__":
    sys.exit(main())

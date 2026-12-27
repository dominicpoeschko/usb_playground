# Results, 2026-09-18

Both mains on both boards (Pico / RP2040 on J-Link "EDU", Feather RP2350 as `pico2` on "Base Black"),
every suite. Raw output: `results/<stage>-<board>-<main>-all.txt`. The Pico hangs on a root port, the Feather behind a
high-speed hub - which, as the throughput section says, is the difference that matters most here.

**The last round (the `midstream` suite, the message-size and `flush()` checks in `boundaries`, and
the stack changes they led to) ran on the Pico only** - the RP2350 board was not on the bench. The
changes are in code both chips share, so the `pico2` runs have to be repeated: `just board=pico2
test-all`. A run now takes about 90 s per main instead of six minutes (shorter lengths, `--soak`
brings the old ones back, and the board is reset once per run instead of once per suite).

## The review tasks: before and after

| Suite | head (rp_common HEAD) | prefix (before the review tasks) | current |
|---|---|---|---|
| `desc` | FAIL: bulk EF/EF/01, bcdUSB 2.00, no BOS; GET_DESCRIPTOR(config) STALLs for 9 < wLength < total; ACM caps 0 | FAIL: ACM caps 0 (task 7) | pass |
| `std` | FAIL: GET_CONFIGURATION, SET_CONFIGURATION(5) accepted, GET_STATUS(interface), GET_INTERFACE, SET_FEATURE(HALT) | FAIL: GET_STATUS(interface), GET_INTERFACE, SET_FEATURE(HALT) (task 6); tty pico2: data dead after SET_INTERFACE | pass |
| `boundaries` (was `zlp`) | pass | pass | pass |
| `halt` | FAIL (tty): CDC swallowed the halt clear, toggle out of step, packet lost | pass | pass |
| `resetguard` | FAIL: standard CLEAR_FEATURE to the reset interface reboots into BOOTSEL | pass (one flaky "device disappeared" on pico bulk) | pass |
| `flow` | FAIL: paused device overflows its queue and hangs | FAIL: same (task 1) | pass: 4032 / 16384 bytes accepted, then NAK, nothing lost |
| `reconfig` | FAIL: packet lost after SET_CONFIGURATION, rejected sends | FAIL: same (task 2) | pass, but see the open item below |
| `race` (60 s) | FAIL within seconds | FAIL within seconds (tasks 2-4) | pass: ~6400 messages, ~630 halt clears / reconfigurations |

Task 5 (SET_LINE_CODING without its data stage) cannot be produced from libusb; reviewed only.

## The later suites (current only)

`busreset`, `ctrlstorm`, `duplex`, `throughput`, `fast`, `ttyreopen`, `badrequests`, `picotool` pass
on both boards; `suspend` and `unplug` need the udev rule and report SKIP without it.

## Throughput

Full speed is 12 Mbit/s on the wire; bulk payload can be at most 19 packets of 64 bytes per 1 ms
frame, so **1.216 MB/s = 1.16 MiB/s** is the ceiling. Everything below is payload.

**Where the board is plugged in decides what one endpoint can do.** Behind the high-speed hub a
single endpoint never passed 0.854 MiB/s, whatever the device did, and reaching the bus took two
endpoints striped. On a **root port** one endpoint reaches 1.099 MiB/s by itself - the 0.854 was
the hub's transaction translator, not the host, the chip or the stack. Measure on a root port
before concluding anything about a device.

Device to host unless it says otherwise; root port = Pico (RP2040), hub = Feather (RP2350), and
the chips measure the same when they hang on the same kind of port.

| what | root port | behind the hub | of the ceiling |
|---|---|---|---|
| **one endpoint, `SimpleBulk::Mixin` unframed** (`StreamMixin`) | **1.086 - 1.098** | 0.854 | 94 % |
| one endpoint, continuous stream (`FastIn`, test-only) | 1.099 | 0.854 | 95 % |
| two endpoints striped (`FastIn`, 4 transfers each) | 1.099 | 1.099 | 95 % |
| one endpoint, 4 KiB application messages (`Mixin` framed) | 0.949 - 0.955 | 0.805 | 82 % |
| IN-only interface (`InMixin`, 1 KiB messages) | 0.811 - 0.819 | 0.697 | 70 % |
| CDC-ACM (the `tty` main) | 0.930 | 0.771 | 80 % |
| host to device (`sink`), bulk | 0.479 | 0.814 | |
| echo, round trip (half each way) | 0.40 - 0.44 | 0.43 - 0.51 | |
| `duplex`: source + sink + stream at once | ~1.11 total | ~1.11 total | 96 % |

What each thing is worth, measured rather than guessed (the `fast` suite prints all of it):

- **Both DPRAM buffers have to be armed.** On a root port the host asks for the next packet about
  every 52 us and takes it the moment it is there; an endpoint that arms one buffer at a time NAKs
  every second request and gets two thirds of the bus (0.709 against 1.098 MiB/s). Behind a hub it
  is nearly invisible on a stream (the translator paces the device to 0.854 anyway), which is why
  the first measurements said double buffering buys nothing - but it still shows there wherever a
  packet does not follow the one before it immediately: the IN-only interface went 0.573 -> 0.697
  and CDC-ACM 0.585 -> 0.771 MiB/s on the same hub.
- **The host must keep transfers queued** only when the device sends message by message. On a
  continuous stream one transfer in flight is as good as four, and the transfer size makes no
  difference either (256 B, 4 KiB, 64 KiB all reach the same rate).
- **Message framing costs the rest.** Every application message ends in a short or zero-length
  packet, which ends the host's transfer as well, and the next one starts a frame later. Bigger
  messages do not help, so it is per message, not per byte.
- **Host to device is slower on a root port** (0.479 against 0.814 MiB/s behind the hub): the hub
  buffers a whole frame of OUT packets for the device, the controller does not. So the port that
  is best for reading from the device is the worse one for writing to it.
- **What did not matter, though it sounded likely:** computing the payload in the interrupt (a
  table changed nothing) and the `Last` bit on each packet.

**What an application should use.** There is one bulk interface in the stack now,
`SimpleBulk::Mixin` (`BulkDataAdapter` in `adapter.hpp`), and two flags choose its shape: `Framed`
for messages, `Bidirectional` for an OUT endpoint. `StreamMixin` and `InMixin` are aliases for the
two useful corners. Both shapes share one ring buffer and one interrupt path, so what differs is
only where a packet ends.

For throughput, take the unframed shape: the application writes into the ring (`write()`, with
`writeAvailable()` for how much fits) and the interrupt keeps the endpoint fed from it, so nothing
ends the host's transfer in the middle of the stream. On one endpoint it now reaches the bus,
1.098 MiB/s. `flush()` sends a zero-length packet where the application wants the host's transfer
to end (after a record, say). The framed shape keeps `send()`, all-or-nothing per message, and
pipelines queued messages through the same ring instead of waiting for each one to be acknowledged
(0.955 MiB/s in 4 KiB messages). The OUT direction is the same receive queue with back-pressure in
both shapes.

**What it took to arm both buffers.** `EndpointOps` moved its buffer and PID cursor on when a
packet *completed*. That is right for an OUT endpoint (the cursor says which buffer the CPU reads
next) and for EP0, but an IN endpoint that arms two packets then writes both into the same buffer
with the same PID - which is what corrupted the stream in the first attempt. A double-buffered IN
endpoint now moves its cursor on when a packet is *armed* (`AdvancesOnArm`), and an abort moves it
back by the packets the controller hands back (`rewindArmed`), because those were never sent.

The second attempt broke `race` instead: with two packets in flight an abort dropped more of a
message. The answer was not to arm less but to stop throwing data away - a halt clear is the host
asking for the same bytes again, not a reason to forget them. `clearHalt()` now keeps the ring and
hands the packets the controller gave back over again (they are still in their staging buffers),
while a reconfiguration (SET_CONFIGURATION, SET_INTERFACE) still drops the transfer, because there
the host does not want it any more.

## The SAM D21, first contact (2026-09-20)

An Adafruit ItsyBitsy M0 Express (ATSAMD21G18A, 48 MHz, 32 KB RAM) on the J-Link `EDU`, the SAM
backend's (`chip_atsam_common/usb/Backend.hpp`) first time on hardware. It enumerated on the first
flash; `Usb::selfTest()` answered ok on all seven checks (clocks, out of reset, no
synchronisation pending, pad calibration, enabled, DESCADD, attached), and the first log reads
bus reset, address, configured, line coding, in that order.

**The backend reaches the bus.** The `fast` suite drives the throughput endpoints from the
interrupt (`FastIn`, multi-packet transfers, `release_log`):

| what | samd21 | pico / pico2 (root port) |
|---|---|---|
| one throughput endpoint | 0.727 MiB/s | 1.099 |
| both at once | **1.098 MiB/s** | 1.099 |

That is the full-speed ceiling, on the same controller that the application path leaves at a
fraction of it - so what follows is not the driver.

**What the application path costs on a core without a divider.** The suites' throughput was 6 to
20 times lower than the `fast` numbers, in both builds. `StressApp` counts its loop turns, so
`kvasir_bench.py peek build_samd21 <target> turns` twice during a transfer gives the answer
without a printer: **131 turns/s under load, 26 900 idle** - one message per turn, 7.6 ms a turn,
which is what the host measured per message. The cost was `UsbStress::patternByte`,
`n % 251` on a 64-bit offset, called once per byte: `__aeabi_uldivmod` on a Cortex-M0+. Adler-32
did two 32-bit divisions per byte on the receive side. Counting instead of dividing
(`fillPattern`) and zlib's NMAX block reduction for Adler-32 - the values are unchanged, both
sides of the protocol share the code:

| `release_log` | before | after |
|---|---|---|
| `tty` device to host (`source`, full chunks) | 0.113 MiB/s | **0.411** |
| `tty` host to device (`sink`, checked) | 0.083 | **0.175** |
| `tty` echo, round trip | 0.208 | 0.211 |
| `bulk` device to host, 1 KiB messages | 0.117 | **0.459** |
| `bulk` byte-stream mixin | 0.115 | **0.430** |
| `bulk` host to device (`sink`, checked) | - | 0.183 |

What the board reaches in all, against the 1.16 MiB/s the full-speed bus allows. Both boards
measured on 2026-09-20 with the same host tool, `bulk`.

**The two boards hang on different kinds of port, which decides how the single-endpoint rows may
be read**: the SAM D21 is on a **root port** (`1-10`), the RP2350 **behind a high-speed hub**
(`1-6`, a multi-TT hub on which it is the only full-speed device, so it has a transaction
translator to itself). A full-speed transaction behind a TT is a start-split to the hub, the
full-speed transaction on the downstream wire, and a complete-split to collect it, all on the
125 us microframe grid; one endpoint may have only one transaction outstanding, so it cannot
overlap its own round trip. Measured, that is 71.5 us per 64-byte packet against 55.5 us of wire
time - the 0.854 cap. It is not a device limit and it is not contention: a second endpoint fills
the gap and the pair reaches 1.098, the same as on a root port.

| path | samd21 `release_log` | samd21 `sanitize` | pico2 `release_log` | pico2 `sanitize` | root port, 2026-09-18 |
|---|---|---|---|---|---|
| both throughput endpoints (`FastIn`, from the interrupt) | **1.099** | 0.993 | **1.098** | 1.098 | 1.099 |
| one throughput endpoint | **0.932** | 0.553 | 0.854 (hub TT) | 0.854 | 1.099 |
| one endpoint, application messages | 0.459 - 0.473 | 0.125 | 0.791 - 0.801 | 0.589 | 0.949 - 0.955 |
| the stack's byte-stream mixin | 0.430 - 0.456 | 0.117 | 0.716 - 0.854 | 0.529 - 0.646 | 1.086 - 1.098 |
| CDC-ACM (`tty`), device to host | 0.411 | 0.114 | - | 0.583 | 0.930 |
| host to device (`sink`) | 0.175 - 0.183 | 0.037 | 0.816 | 0.364 | 0.479 |
| echo, round trip | 0.211 | 0.060 | 0.422 | 0.327 | 0.40 - 0.44 |

The `FastIn` rows are of 2026-09-20 **after** the multi-packet change below; before it the SAM
D21 read 0.732 / 0.447 on one endpoint and 1.098 / 0.732 on two. Numbers from runs before that
change are not comparable.

Two things the pair says. **The controllers are equal where the data comes from the interrupt**:
1.098 MiB/s on two endpoints on both, the bus itself. **What separates them is the clock**: every
path that carries application data costs per byte, so the SAM D21 at 48 MHz reaches 0.4 - 0.5
where the RP2350 at 150 MHz reaches 0.8, and the sanitize build (UBSan, the integer checks,
libc++ hardening) costs the SAM D21 about 3.5x against the RP2350's 1.3x - a slow core pays for
instrumentation twice.

The receive side is still ~260 cycles a byte after it, which is the stack's receive queue and the
suite's own checking, not the backend: worth a look when the SAM D21 has to move data, not only
prove it moves. The RP boards never showed any of this - 125/150 MHz and a divider.

**The sanitize build costs this chip about 3.5x** (UBSan, the integer checks, libc++ hardening):
`tty` sanitize after the fix is 0.117 / 0.041 / 0.061 MiB/s against release_log's 0.411 / 0.175 /
0.211. The throughput floors are therefore per board and per build now: the device reports which
of the four it runs (`Stats::variant`, protocol 11) and `throughputFloor()` holds the SAM D21 to
0.15 MiB/s in `release_log` and 0.03 in `sanitize`, the RP boards to 0.2 as before.

**One endpoint was arming 64 bytes at a time** (found and fixed 2026-09-20, `src/FastIn.hpp`).
On a root port the SAM D21 reached 0.732 MiB/s on a single throughput endpoint but 1.098 on two -
and two endpoints only help if the first one is leaving the wire idle. It was: `FastIn::armOne()`
handed the endpoint one 64-byte packet per arm (`EP::tryTransfer`), and the SAM endpoint has
`QueueDepth 1`, so nothing was armed behind it and the wire waited out the whole interrupt round
trip - 83 us per packet against 55.5 us of wire time, ~28 us dead per packet.

The backend could do better all along: `tryTransferInPlace` (chip_atsam_common, `Backend.hpp`)
takes up to `EP::MaxTransfer` = 512 bytes, splits them into packets itself and raises its
completion once, at the end (data sheet DS40001882, 32.6.2.10). kvasir_devices' bulk endpoint
already used it; `FastIn` bypassed that layer. It now picks the path the way `BulkEndpoints.hpp`
does, with `requires { EP::tryTransferInPlace(...) }`, so the RP boards keep the by-packet path
(their `QueueDepth 2` hides the same gap) - their `fast` numbers are unchanged to three decimals.

Two things the multi-packet path needs. The module is a **bus master** and cannot read
`PatternTable` out of flash, and it wants the memory word aligned and left alone for the whole
transfer, so each stream stages its arm in `alignas(4)` RAM of its own (512 bytes; the SAM's
`.stack` section takes whatever RAM is left, 15.8 KB against an 8 KB floor, so it fits). And a
cancel mid-transfer can now drop up to 448 bytes that were counted as sent when they were armed:
`cancelArmed()` asks `EP::sentOfCancelled()` what really went out and takes the rest back off
`offset` and the counter the host reads.

| samd21, one throughput endpoint | before | after |
|---|---|---|
| `release_log` | 0.732 MiB/s | **0.932** |
| `sanitize` | 0.447 | **0.553** |
| both endpoints, `sanitize` | 0.732 | **0.993** |
| interrupts per second at full rate | ~12 000 | ~1 900 |

The gap per arm did not vanish, it moved: 0.932 MiB/s is 524 us per 512-byte arm against 444 us
of wire time, so ~80 us is still spent between transfers (interrupt, the staging copy, the
register writes). Raising `UsbMaxTransfer` above 512 would amortise it further - ~1.01 MiB/s at
1024 - but it also enlarges the staging slot of every bulk endpoint in the stack, so it was left
alone.

## What the work costs the core (2026-09-20, the `cpu` suite)

`usbstress <main> --board B cpu` puts a CPU share next to every data rate. The device counts its
main loop's *idle* turns and its USB interrupt's entries and cycles (`src/CpuMeter.hpp`; the
cycles are the SysTick counter, one load, there on the Cortex-M0+ too, which has no DWT cycle
counter). An idle turn always costs the same, so idle turns under load against those of an idle
device is the share of the core that is left. Both boards on **root ports** of one controller,
the probes on another, no printer attached.

**The meter's first run found an interrupt storm in the SAM backend, not a copy.** An idle bus
took 2 008 interrupts a second - exactly two per frame - and traffic 36 000 to 119 000, at 2 to 8
*bytes* per interrupt and 34 to 88 % of the core. `INTFLAG.SUSPEND` was never cleared: the driver
trusted figure 32-8 ("cleared on wakeup"), the register description says "cleared by writing a
one to the flag", and read over the probe on an active bus the register was `0x15` - SUSPEND, SOF
and WAKEUP all set. Re-enabling the suspend interrupt in the WAKEUP branch therefore fired it at
once, which enabled WAKEUP, which the next token on the bus set, and round again. One write in
`chip_atsam_common/usb/Backend.hpp` (WAKEUP clears SUSPEND with it):

| samd21 `sanitize` | storm | fixed |
|---|---|---|
| interrupts a second, idle bus | 2 008 | **1** |
| device to host, messages | 0.119 MiB/s, 35 964 irq/s | **0.159**, 489 |
| byte-stream mixin | 0.106, 57 910 | **0.175**, 359 |
| from the interrupt (`FastIn`) | 0.555 at 98.6 % CPU | 0.556 at **50.6 %** |
| host to device, checked | 0.023, 118 778 | **0.110**, 1 810 |
| echo | 0.049 | **0.076** |
| the `cpu` suite itself | 345 s | 25 s |

In `release_log` against the numbers further up, which all had the storm in them: messages 0.459
-> **0.601**, byte stream 0.430 -> **0.757**, host to device 0.175 -> **0.480**. Every SAM D21
number in this file from before this section is a number with the storm.

**The table any change to a data path has to beat** (`release_log`):

| path | samd21 MiB/s | CPU | cycles/byte | irq/s | pico2 MiB/s | CPU | cycles/byte | irq/s |
|---|---|---|---|---|---|---|---|---|
| device to host, messages | 0.601 | 83 % | 63 | 1 847 | 0.976 | 54 % | 79 | 16 250 |
| IN-only interface | 0.550 | 83 % | 69 | 2 398 | 0.892 | 52 % | 84 | 15 115 |
| byte-stream mixin | 0.757 | 91 % | 55 | 1 551 | **1.084** | 45 % | 59 | 17 766 |
| from the interrupt (`FastIn`) | 0.941 | 19 % | **9** | 1 928 | **1.084** | 11 % | 15 | 17 767 |
| host to device, checked | 0.480 | **100 %** | 95 | 7 864 | 0.483 | 41 % | 122 | 7 913 |
| echo, each way | 0.301 | 92 % | 139 | 9 728 | 0.412 | 45 % | 155 | 20 267 |

and in `sanitize`, where **both** boards are CPU-bound on every application path (the RP2350 at
150 MHz too: 220 - 290 cycles a byte): samd21 0.159 / 0.154 / 0.175 / 0.556 / 0.110 / 0.076,
pico2 0.619 / 0.592 / 0.651 / 1.084 / 0.481 / 0.342.

What it says:

- **The application paths cost 55 to 95 cycles a byte where the interrupt-fed one costs 9.** That
  difference is the stack's ring, its staging copy and the application's own buffer - the room a
  borrowing interface has. At 48 MHz the bus allows ~42 cycles a byte, so the SAM D21 cannot
  fill it through the ring, and does through `FastIn`.
- **Host to device is 0.48 MiB/s on both boards, and only the SAM D21 is CPU-bound there** (100 %
  against 41 %): on a root port the host side sets that rate (4 KiB synchronous writes), so a
  cheaper receive path will show as CPU on the RP2350 and as CPU *and* rate on the SAM D21.
- **Interrupts: the SAM takes one per 512-byte transfer, the RP one per packet** (1 900 against
  17 800 a second at the same rate), and still the SAM's interrupt share is the larger one - its
  cycles are worth three of the RP's.
- One playground bug on the way: `StressApp::sendLibStream()` looped until the ring was full,
  and a host reading as fast as it wrote kept it from ever being full - a new mode never got
  through (the suite's endless length made that visible). It now leaves the loop for one.

**Stage 2a: the ring copied a byte at a time** (2026-09-20, `Kvasir_SDK` `Atomic/Queue.hpp`).
`push(range)` and `popInto(range)` moved one element per loop turn with a wrap test each - 11
instructions a byte on the Cortex-M0+, and a bulk payload goes through that loop twice on the
way out and twice on the way in. A contiguous range of trivially copyable elements now goes in
at most two runs (`std::copy_n` up to the end of the storage and on from its start); anything
else keeps the loop. No interface changed, nothing about ownership. `release_log`, same ports
before and after (the pico2 had moved to `5-1` in between, whose ceilings are other ones - 0.93
device to host, 0.89 host to device - so its row was taken again with the old queue there):

| path | samd21 before | after | cycles/byte | pico2 before | after | cycles/byte |
|---|---|---|---|---|---|---|
| device to host, messages | 0.601 | **0.890** | 63 -> 37 | 0.781 | **0.884** | 91 -> 68 |
| IN-only interface | 0.550 | **0.794** | 69 -> 43 | 0.749 | 0.787 | 93 -> 73 |
| byte-stream mixin | 0.757 | **1.030** | 55 -> 30 | 0.931 (port) | 0.930 | 61 -> 47 |
| from the interrupt (no ring) | 0.941 | 0.946 | 9 | 0.932 | 0.932 | 15 -> 14 |
| host to device, checked | 0.480 | 0.486 | 95 -> 94 | 0.886 | 0.892 | 87 -> 77 |
| echo, each way | 0.301 | **0.341** | 139 -> 120 | 0.378 | **0.425** | 162 -> 131 |

The SAM D21's byte stream is within 6 % of the bus now, from one endpoint, through the ring. The
row that did not move is the SAM D21's receive side, at 100 % of the core before and after: its
packets are 64 bytes, so the ring's share of a byte was small to begin with, and what is left is
one interrupt per packet, the copy out of the driver's buffer, and the suite checking every byte.
That is the row the multi-packet receive is for.

**Stage 2b: the SAM D21 receives a transfer at a time** (2026-09-20; kvasir_devices
`BulkEndpoints.hpp`, chip_atsam_common `usb/Backend.hpp`, `armReceiveInto`). The module gathers
the packets of an OUT transfer by itself, straight into RAM (32.6.2.8): one interrupt and one
copy into the receive queue per 512 bytes instead of one of each per packet, and the copy out of
the driver's own 64-byte buffer is gone.

What the data sheet leaves open was asked of the silicon first, with no firmware change at all:
the device paused, endpoint 1's OUT bank descriptor rewritten over the probe to a 512-byte arm,
then host writes. **Full packets are acknowledged and only add to BYTE_COUNT - no completion; a
short packet ends the transfer**; the packets land back to back, and behind a short packet's
payload are its two CRC bytes. So a host write of whole packets and nothing behind it (libusb
and cdc_acm send no zero-length packet) sits in the controller. The endpoint therefore:

- takes a transfer back that holds bytes and has not grown for 700 us - the reading side looks,
  the interrupt is only masked for the taking (BK0RDY set, then BYTE_COUNT believed once it has
  held still for 120 us: a packet on the wire at that moment is still acknowledged);
- arms packet by packet after that, where nothing can wait, until four full packets in a row say
  a stream is coming;
- takes what a transfer holds into the queue before a halt clear cancels it, and hands it up
  while halted too - acknowledged bytes are never lost. The host fuzz test found the second half
  of that, once its walk wrote full packets often enough to matter.

The bench found one more thing the data sheet has the other way round. `midstream` failed with
"the device has 576 of the 512 bytes it acknowledged": **a halted endpoint answers STALL and
still writes the packet into a transfer that is open, and counts it** (BYTE_COUNT 256 -> 320 over
the probe; 32.6.2.7 says the data is discarded). `halt()` now takes the transfer back first and
nothing is armed while halted. The fake controller got the silicon's behaviour, which turned the
fuzz test red before the fix - the next controller with that habit is caught on the host.

| samd21 `release_log` | packet by packet | a transfer at a time |
|---|---|---|
| host to device, checked | 0.486 MiB/s, 94 cycles/byte, 7 967 irq/s | **0.845**, **54**, 1 881 |
| echo of 1 KiB messages, each way | 0.341 at 89 % CPU | 0.318 at **66 %** |

Taken again in one sitting with `UsbMaxReceive = 64` as the off switch (the send rows do not
move with it - 0.818 off, 0.811 on - and read lower than the morning's 0.890 either way: a sitting
is only comparable with itself, cycles per byte are what holds): host to device 0.482 off,
**0.846** on; echo 0.332 at 89 % off, 0.311 at 64 % on.

The echo row is the price, and the timeout is its knob: a message of exactly n x 64 bytes waits
for it (2 ms: 0.847 / 0.218; 700 us: 0.845 / 0.318; 300 us: 0.774 / 0.348). Messages that end in
a short packet - nearly everything that is not a test pattern - never wait. RAM: 512 bytes of
staging per bulk OUT endpoint (`UsbMaxReceive`; 64 turns it off). The RP boards cannot do this
(64-byte buffers in DPRAM, RP2350 data sheet 12.7) and keep the packet path, untouched.

**Not built: a borrowing interface** (`sendView()` / `receiveView()`, what the net stack calls
zero copy; decided 2026-09-20). After 2a and 2b the application paths cost 30 to 54 cycles a byte
against 9 from the interrupt, down from 55 to 95: what a borrowed buffer could still take off is
modest and its sure gain is RAM (about 5 KB of application buffers on the SAM D21), paid for with
a lease that has to survive the halt-clear replay. On the RP boards the copy into DPRAM stays
whatever the interface. Not run either: the RP2040 (`board=pico`), which has no probe since the
SAM D21 took it - it builds warning-free and its path is the RP2350's. Known cost left in the
receive path: `takeBackReceive()` holds the interrupt for 120 us (also inside a SET_FEATURE
halt); gcc's `-Wconversion` remarks on `Atomic/Queue.hpp` are on lines older than this work.

**Three things the suites assumed about a board** (all fixed, none of them the driver):

- `midstream` parked 1500 bytes in a paused device and then another 1500. Nothing drains a paused
  device, so both halves have to fit the stack's receive buffer - 4096 bytes on the RP boards,
  1024 here. The halves are a quarter of `Stats::maxMessage` now.
- `boundaries` ended a byte-stream transfer of 1280 bytes through the mixin, whose ring is one
  message long: a transfer longer than the ring can only be a race between the application
  filling it and the endpoint emptying it, and on 1024 bytes the ring ran dry - the host saw the
  transfer end at 1023. The lengths are half the largest message and one more now (2048 / 2049 on
  the RP boards, 512 / 513 here), which is the same check without the race.
- `picotool` needs the RP bootrom's BOOTSEL. The SAM D21 has no ROM bootloader - both requests of
  the reset interface restart the application - so the suite reports SKIP on this board.

With those three, `just board=samd21 test-all` is green: **every suite of both mains in the
`sanitize` build, 0 sanitizer reports** (tty 172 s, bulk 316 s). Everything else had passed on the
first hardware run already: `desc`, `std`, `boundaries`, `halt`,
`resetguard`, `hid`, `flow`, `reconfig`, `busreset`, `ctrlstorm`, `duplex`, `ttyreopen`,
`badrequests`, `race`, and `fast` on `bulk`. `suspend` and `unplug` need the udev rule, which is
not installed on this host.

## Bugs these suites found, beyond the review tasks

- **The sanitize image never enumerated on the Pico (found 2026-09-19, the first time the
  suites ran with it).** `flash_do_cmd_impl` - in RAM, XIP off, reading the flash's unique id
  for the serial number - indexed its spans; with libc++'s hardening `span::operator[]` is a
  function in flash, so the call faulted, and the fault handler being in flash too, the core
  locked up (pc=0xfffffffe). The printer's halt capture showed both functions on the stack.
  Fixed with plain pointers (rp_common `bootrom_functions.hpp`, and the same pattern in
  `Qmi.hpp`). Since then `just test-all` runs the sanitize variant by default and ends each main
  with the sanitizer's report counter: every suite passes on both boards, 0 reports.

- `rp_common/usb` (now `backend.hpp`, `beginControlTransfer`): **a control read the host abandoned
  after its first packet poisoned the next request.** The second packet was still armed when the
  next SETUP came; the handler took it back by rewriting EP0's buffer control, which does not
  revoke a buffer the controller already holds - the next request's IN token was answered with
  the old packet (45 bytes for an 18-byte GET_DESCRIPTOR: a babble or a timeout on the host, while
  the device saw a clean transfer). Endpoint 0 now revokes what it has armed through EP_ABORT
  and waits for EP_ABORT_DONE before it touches the buffer control, as the datasheet asks.
  `badrequests`, "control reads aborted mid-transfer", round 25 - but only since the tty's
  configuration descriptor grew to 109 bytes with the HID interface (2026-09-18): the seeded abort
  delays had never landed between the two packets before. The frozen `prefix` stack fails the
  same way with a descriptor that long, so the bug is as old as the stack. RP2040 only in
  practice: the RP2350 passed. Found with a 24-entry RAM ring of INTS / BUFF_STATUS / EP0's two
  buffer controls per interrupt, dumped over RTT after the second of silence the failure leaves -
  logging from inside the interrupt moved the timing and changed the symptom.

- `adapter.hpp`, found by `boundaries`: **an empty message could wedge a framed endpoint for good.**
  One flag said "a zero-length packet is owed", shared by every queued message. An empty message
  queued behind a message that filled its last packet found the flag already used up: it was taken
  off the queue, never sent, and nothing after it went out either (message 236 of the new
  back-to-back test). What is owed now follows from the message itself - it is still open and has
  nothing left - so there is no flag to get out of step.
- `adapter.hpp`, found by `midstream`: **a halt clear on the OUT endpoint threw away data the device
  had already acknowledged** (it flushed the receive queue), and the endpoint then stayed unarmed
  until the application next touched the queue - a host writing to a paused device after a halt
  clear timed out. A halt clear now keeps the queue and arms again by itself, the same way the IN
  side resumes; only a reconfiguration or a bus reset empties it.
- `adapter.hpp`, by review while chasing the item below: the number of packets with the controller
  was *counted*, one down per buffer-status interrupt. Two packets that go out before the interrupt
  runs raise one bit, so the count could end up one too high for good: the endpoint would fall back
  to a single buffer, and the next halt clear would "replay" a packet sent long ago. The count is
  now asked of the controller (`EndpointOps::freeBuffers()`), also when an abort finishes, so a
  packet that went out while the abort was under way is not sent twice. Not seen failing; one
  register read per packet, no measurable cost (1.098 MiB/s as before).
- The byte stream's `flush()` sent a zero-length packet even behind a short packet, which had
  already ended the host's transfer: the host got an extra, empty transfer. Checked in `boundaries`.

- `bootrom_functions.hpp`: the ROM function lookup used the RP2350 calling convention on the RP2040,
  so every ROM call there (serial number, reboot, BOOTSEL, flash) HardFaulted.
- `adapter.hpp`: a stop cleared the receive queue from the interrupt while the application was
  reading it. The flush is now requested by the interrupt and done by the reading side.
- `base.hpp`: GET_DESCRIPTOR(configuration) ignored the index, answering for index 1 as well.
- `endpointOps.hpp` / `base.hpp`: EP0 kept a buffer armed from a transfer the host abandoned, so
  after about 25 aborted control reads EP0 stopped answering (RP2040). A SETUP now clears both EP0
  buffers, like TinyUSB. Note: the buffer *selection* must not be reset with it - an abandoned
  buffer never completed, so the controller has not toggled it either, and resetting only our side
  wedges the device right after SET_ADDRESS.
- `chip_rp2040/chip.svd`: the double-buffer `Out` registers were at offset 0x00C0 instead of 0x0080,
  so endpoint N's second OUT buffer overlapped endpoint N+1's first IN buffer. Seen as corruption in
  `duplex` on the bulk device (which uses EP1 IN/OUT and EP2 IN at once); the RP2350 SVD was right.

## Windows

The tty is a composite EF/02/01 with an interface association over the two CDC interfaces, which is
what the inbox `usbser.inf` of Windows 10/11 binds to, so the COM port needs no driver there. Both
mains now also carry `WinUsb::Mixin`, which binds WinUSB to the vendor interfaces - on the tty that
is only the picotool reset interface, which would otherwise sit in Device Manager without a driver.
None of this is tested here: it needs a Windows host. `usbstress` only uses libusb and Boost.Asio,
so it can be built there; `desc` and `boundaries` would confirm both bindings.

## Host-tool problems these runs exposed

- **Reads are whole packets.** `midstream` read 5000 bytes of a running stream and closed the
  device; the next suite then lost exactly one 64-byte packet at its first halt clear - but only in
  about two runs of three, and never on its own. 5000 is not a multiple of 64, so the 79th packet
  did not fit the request. To the host controller that is babble: xHCI halts the endpoint and
  hard-resets it, which puts *its* data toggle back to DATA0 without the device hearing of it, and
  Linux remembers to skip the next toggle reset for that endpoint (`EP_HARD_CLEAR_TOGGLE`). That
  next one was the following suite's halt clear: the device went to DATA0, the host did not, and
  the first packet was dropped as a repeat whenever the host happened to sit at DATA1. Device state
  was identical in passing and failing runs, which is what gave it away. `UsbChannel` now always
  asks for whole packets and keeps what the caller did not want for the next read. The older
  `reconfig` and `busreset` reads had the same flaw, hidden by the reconfiguration that followed.
  For an application the lesson is the usual one: read a bulk IN endpoint in multiples of its
  packet size.

- Concurrent reads and writes over libusb's *synchronous* API sometimes returned nothing at all (one
  thread holds the event lock, the others never see their completion). `usbstress` now runs its own
  libusb event thread and submits transfers asynchronously.
- The tty channel needs two descriptors of the same file (a `dup`), one io_context each, for a read
  and a write to run at the same time.
- Zero-length packets ended a read; echo deadlocked on messages larger than the device's receive
  queue; the stream chunks were bigger than its 1 KiB send buffer; the `/dev/serial/by-id` link is
  created by udev a moment after `cdc_acm` binds.

## Open

- **One lost OUT packet after CLEAR_HALT, once (2026-09-19, Pico2, bulk, suite `std`).** In one
  `test-all` run the check "SET_FEATURE(ENDPOINT_HALT) on OUT ... CLEAR_HALT resumes" got 236 of
  300 bytes echoed: the first 64 (one packet) missing, the rest right. Not reproduced: 6 + 8
  standalone runs of `std` passed, the next full `test-all` passed. The firmware of that run
  scanned the whole 460 KB stack in the main loop four times a second (an ill-chosen trace
  example, a ~3 ms stall each; removed); 16 times as many stalls did not reproduce it either, so
  the stall is not shown to be the cause. A first packet that is acknowledged and dropped is what
  a data toggle mismatch looks like - the place to look if it comes back is the window between
  `clearStall()` and the abort's completion in `BulkOutEndpoint::clearHalt()`.


- **A rare crash on the Feather, bulk, during `reconfig`** (twice in about ten runs, at rounds 11 and
  27 of 40): the chip resets with cause `watchdog_timer` and no log. Kvasir's `assert` and its fault
  handler both end in `bkpt`, which locks the core; the bootrom's watchdog then resets the chip
  before the printer can read the RTT buffer, which is why every crash looks like a silent reboot.
  Both playground mains now pause the watchdog at boot (a diagnostic, marked as such) so the next
  one stays put and can be read out with the debugger, and their stack is 16 KiB rather than 8 KiB.
  Not reproduced in 48 runs of `reconfig` and `race` since.
- **One lost 64-byte packet on the tty during `ctrlstorm`**, once, after 4206 messages: an echo came
  back 64 bytes short while EP0 was flooded, with the device alive and its counters clean. Not
  reproduced in another 35000 messages. The post-mortem now also prints the device's byte counters,
  which will say whether the packet was lost on the way in or out, and a short echo now says which
  bytes are missing.

## Not a firmware problem

With the `uc_log` printers attached, heavy USB traffic made the J-Link sessions fail
(`JLINK_IsHalted: -1`); the printer's reconnect resets the target over RUN (reset cause `run_low`).
`test-all` therefore runs without printers; use `cycle` / `readlog` for logs outside a stress run.

`picotool info -F` is not tested: picotool follows the board across the reboot by serial number,
which the Feather's white-labelled bootloader (OTP: `aps-n56-interconnector boot`) changes, and
picotool 2.3.0 asserts afterwards on the RP2040. The `picotool` suite uses `reboot -u -f` and
`reboot -a -f` with bus/address instead.

`ttyreopen`'s break check only proves the host side does not fail: Linux `cdc_acm` sends SEND_BREAK
only when the ACM descriptor advertises break support, which this device does not.

# usb_playground

Stress firmware and a host tool for the Kvasir USB device (`kvasir_devices/src/kvasir/Devices/USB`)
on the RP2040 / RP2350 controller (`chip_rp2350/src/chip/rp_common/usb`: the backend), on the
Raspberry Pi Pico (RP2040) and Pico 2 (RP2350). `src/UsbStack.hpp` is where the build picks its
backend.

## Firmware

| main   | device                                                                   | VID:PID   |
|--------|--------------------------------------------------------------------------|-----------|
| `tty`  | CDC-ACM + picotool reset interface + a HID echo interface                | 2e8a:000a |
| `bulk` | vendor bulk, IN-only and byte stream + reset interface + WinUSB (MS OS 2.0) | 2e8a:0009 |

`bulk` uses one and the same `SimpleBulk::Mixin` three times, with different flags: the data
interface in messages both ways, `InMixin` (messages, device to host only) and `StreamMixin` (a byte
stream both ways). The suites therefore exercise every combination of the mixin's flags.

`bulk` also carries `FastIn::Mixin` (`src/FastIn.hpp`): two device-to-host endpoints built for
throughput, which fill themselves from the interrupt instead of sending application messages.
They reach 1.10 MiB/s, 95 % of what full-speed bulk allows - striped across the two behind a hub,
and either one alone on a root port. The stack's own byte-stream mixin now reaches the same.

Both also carry `TestControl::Mixin` (`src/TestControl.hpp`): vendor requests on EP0 that set the
data channel's mode (echo, sink, source, pause, stream) and read counters. The protocol is
`protocol/UsbStressProtocol.hpp`, shared with the host tool.

The product string is `usb_playground <main> <board>`, so both boards can be plugged in at once.

## Boards

| board    | chip          | backend                                     | largest message | state |
|----------|---------------|---------------------------------------------|-----------------|-------|
| `pico`   | RP2040        | `chip_rp_common/usb` (`Kvasir::USB::Rp`)     | 4096            | on the bench, `test-all` |
| `pico2`  | RP2350        | the same                                    | 4096            | on the bench, `test-all` |
| `samd21` | ATSAMD21G18A  | `chip_atsam_common/usb` (`Kvasir::USB::Sam`) | 1024            | on the bench, `test-all` (since 2026-09-20) |

The mains, `StressApp`, `TestControl` and `FastIn` are the same source on every board. What a
chip decides is in `src/HWConfigRp.hpp` / `src/HWConfigSam.hpp` (clock tree, LED, the
serial number, how to tell that the bus is suspended) and in `src/UsbStack.hpp` (the backend and
what the reset interface does: the SAM D21 has no ROM bootloader, so both of its requests restart
the application, and the `picotool` suite is the RP boards'). The log backend and clock are in
`src/config/` (one config header per board, `CONFIG_HEADER` in CMakeLists.txt).

The **largest message** is the board's, because RAM decides it: the stack's send and receive
buffers, `StressApp`'s buffers and the sizes the suites call "a whole buffer" all follow
`HW::maxMessage`, which the device reports in `Stats::maxMessage`. 4096 bytes
on the RP boards; 1024 on the SAM D21, whose 32 KB hold three bulk interfaces, the application's
buffers and the stack only at that size.

`FastIn` drives the RP controller's two DPRAM buffers and its abort handshake directly; on a
controller where a cancel is done on return (`EP::AsyncCancel` false, the SAM) it keeps to the
backend contract instead, with as many packets armed as the endpoint takes. The interfaces and
endpoint numbers are the same either way, so the host tool's layout holds for every board.

The `samd21` board on the bench is an **Adafruit ItsyBitsy M0 Express**. Its D13 LED is PA17, which is what
`HWConfigSam.hpp` had guessed; it has no crystal, so the DFLL48M runs in USB clock recovery mode.
**Its first 8 KB were a UF2 bootloader, write-protected by the user row's `BOOTPROT` fuse** - a
flash at 0x0000 fails with "sector is locked" until the fuse is cleared (see "The SAM D21 board"
below). The host tool prints a SAM reset cause under an RP name (`resetCauseName`).

What is different about this board, and what the suites do about it:

- **1024-byte messages** (`HW::maxMessage`, 32 KB of RAM): every suite size that means "a whole
  buffer" is derived from `Stats::maxMessage` - the halves `midstream` parks in a paused device
  (a quarter each, so both together fit the receive buffer) and the byte-stream transfers
  `boundaries` flushes (half a message and one more, so the mixin's ring cannot run dry
  mid-transfer).
- **No ROM bootloader**: both requests of the reset interface restart the application, so the
  `picotool` suite reports SKIP.
- **Throughput floors per board and per build** (`throughputFloor()` in `host/src/SuiteSupport.hpp`):
  the device reports which of the four builds it runs (`Stats::variant`, protocol 11), and the SAM
  D21 at 48 MHz is held to 0.15 MiB/s in `release_log` and 0.03 in `sanitize`, where UBSan and
  libc++'s hardening cost it about 3.5x. RESULTS.md has the numbers.

Where a board is plugged in changes the numbers more than anything in the firmware: on a root port
one endpoint reaches the full bus (1.10 MiB/s), behind a high-speed hub the translator caps it at
0.854. RESULTS.md has the table.

## Host tool

`host/` builds `usbstress` (libusb-1.0, Boost.Asio for the tty):

```
usbstress <tty|bulk> [--board pico|pico2|samd21] [--soak] [--seconds N] [--only TEXT] <suite>|all
```

A plain run of every suite takes about a minute and a half per main. `--soak` makes everything four
times as long (the lengths the numbers in RESULTS.md were measured with), `--seconds` sets how long
`race` runs, and `--only` runs just the checks whose name contains the text, to take a failing
suite apart. Every suite prints how long it took.

| suite         | what it proves                                                                                  |
|---------------|-------------------------------------------------------------------------------------------------|
| `desc`        | class triple, bcdUSB 2.01, bmAttributes, GET_DESCRIPTOR wLength handling, ACM caps, BOS + MS OS 2.0 |
| `std`         | GET_STATUS (device, interface, endpoint), GET_CONFIGURATION, GET/SET_INTERFACE, endpoint halt, SET_CONFIGURATION(5) STALLs |
| `boundaries`  | sizes around the 64-byte packet and the 4096-byte buffer; messages of 0 to 4096 bytes with empty ones back to back, each its own transfer; the byte stream's `flush()` ends a transfer exactly once |
| `midstream`   | what a host does in the middle of a transfer, on every IN flow: halt clears, SET_FEATURE(ENDPOINT_HALT) (reads STALL, then go on), reads that all time out after 1 to 3 ms - the pattern must go on without a byte lost or repeated. OUT: data the device acknowledged survives a halt and its clear. The device closed mid-transfer and opened again |
| `halt`        | echo integrity across CLEAR_FEATURE(ENDPOINT_HALT): a halt clear resumes the transfer, it does not lose it |
| `resetguard`  | a standard request to the reset interface does not reboot the board                             |
| `flow`        | 256 KiB into a paused device: back-pressure, nothing lost                                        |
| `reconfig`    | SET_CONFIGURATION again (and via 0) and SET_INTERFACE with data in flight, then echo integrity   |
| `busreset`    | 10 USB port resets with data in flight; every reset seen, no reboot                              |
| `ctrlstorm`   | echo while a second thread floods EP0 with standard and vendor requests                          |
| `duplex`      | 1 MiB each way at once (plus the IN-only stream on bulk), with throughput                        |
| `throughput`  | MiB/s device to host (and the stream), host to device and echo. The host sends the pattern, so the device says where a stream broke, not only that the checksum differs |
| `fast`        | what the endpoints reach and what costs what: stream vs messages, 1 vs 4 transfers in flight  |
| `cpu`         | what each data path costs the core: MiB/s, CPU share, cycles per byte, interrupts a second (`src/CpuMeter.hpp`); no printer on the probe while it runs |
| `hid`         | tty only: the HID interface next to the serial port (`src/HidEcho.hpp`) - 500 output reports come back as input reports, GET_REPORT, SET_IDLE, what has to STALL, halt clears |
| `ttyreopen`   | tty only: open/close cycles with baud changes, SERIAL_STATE notifications reaching the tty's modem lines, a break, data queued while DTR is off |
| `badrequests` | unsupported and malformed requests STALL, 100 control reads aborted mid-transfer, zero-length OUT |
| `picotool`    | `picotool reboot -u -f` / `-a -f` through the reset interface (RP boards; SKIP on `samd21`)      |
| `suspend`     | runtime suspend by the host and resume (needs the udev rule)                                     |
| `unplug`      | deauthorize/authorize and hub-port disable/enable (needs the udev rule)                          |
| `race`        | echo flood with random halt clears and reconfigurations                                          |

A suite that cannot run here says SKIP with the reason; it does not count as a failure.

`just test <main> all` resets the board once, then runs the suites back to back and resets again
only after one that failed. That is on purpose: a suite that leaves the device (or the host
controller) subtly wrong without noticing is caught by the next one. It is how the host tool's own
worst bug was found - see "Reads are whole packets" in RESULTS.md.

The exit code is the number of failed checks.

## Suspend and unplug

These change sysfs attributes (`power/control`, `authorized`, the hub port's `disable`), which
only root may write. Install the rule once and replug the boards:

```
sudo cp udev/99-usb-playground.rules /etc/udev/rules.d/ && sudo udevadm control --reload
```

## Usage

```
just build-all                               # both mains, all variants, both boards
just host-build
just board=pico2 probe=<J-Link> flash bulk   # nickname or serial, the tree keeps it (any RP2350A board, e.g. a Feather)
just board=pico2 flash bulk                  # from then on; a tree without a name is refused
just board=pico2 set-probe usb               # the board on a Kvasir debug probe instead (back: set-probe jlink);
                                             # flash, cycle, readlog and log follow the tree, no printer is killed
just board=pico2 test bulk all               # output also in results/<board>-<main>-<suite>.txt
just test-all                                # the SANITIZE variant (the default): judge a change with this
just test-all release_log                    # only for the throughput numbers
just board=pico test bulk all --soak         # four times as long
just board=pico test bulk midstream --only "byte stream"
```

From the workspace root the module is `usb`: `just usb::build-all`.

## On the bench with kvasir_bench.py

Both mains carry what `Kvasir_SDK/tools/kvasir_bench.py` can use (the usage is in
`kvasir_work/.claude/skills/kvasir-bench/SKILL.md`): the boot line with the previous run's fault
(`Kvasir::Boot::logBoot`), `Usb::selfTest()`, a painted stack (`Kvasir::StackUsage`, `stack`), a small
trace ring of the main loop (`StressApp::LoopTrace`, `trace`), and a hook to fault on request:
write 0xDEADFA17 to `StressApp<...>::benchCrash` over the probe (JLinkExe `w4`), then `crash`
shows what the printer captured and where the fault was. No printer during `just test`/`test-all`.


## The SAM D21 board: the locked first 8 KB

The ItsyBitsy M0 Express ships with a UF2 bootloader in the first 8 KB, and the user row's
`BOOTPROT` fuse write-protects exactly that much: a flash at 0x0000 dies with

```
****** Error: Failed to erase sectors 0 @ address 0x00000000 ((sector is locked))
```

`NVMCTRL.LOCK` (0x41004020) is not the cause - it reads 0xFFFF (every region unlocked). The user
row at 0x00804000 is: `BOOTPROT[2:0] = 2` means 32 rows = 8192 bytes protected (data sheet
DS40001882, table 10-7 and table 22-2; 7 = none). On the bench board the fuse was cleared over the
probe, which erases the bootloader with the next flash. **A copy of the bootloader is in
`doc/itsybitsy-m0-uf2-bootloader-v3.7.0.bin`** if the board should ever have it back (write it
with `loadbin ... 0x00000000` and set `BOOTPROT` again).

The sequence is NVMCTRL's, the same one `Kvasir::Fuses::setFuseBits` uses in firmware
(`chip_atsamd21/src/chip/Fuses.hpp`): `ADDR` is a **half-word offset inside the auxiliary section**
(0x00804000 - 0x00800000) / 2 = 0x2000, then Erase Auxiliary Row, Page Buffer Clear, write the
new user row words, Write Auxiliary Page. As a J-Link command file for
`JLinkExe -USB <your J-Link> -If SWD -Device ATSAMD21G18A -Speed 4000 -CommandFile <file>` (word 0 read back first, only
bits 2:0 changed - everything else in the row has to be written back unchanged):

```
connect
r
h
w2 0x41004018 0x001C          // clear STATUS: NVME, LOCKE, PROGE, LOAD, PRM
w4 0x41004004 0x00040080      // CTRLB: CACHEDIS | MANW
w4 0x4100401C 0x00002000      // ADDR = (0x00804000 - 0x00800000) / 2
w2 0x41004000 0xA505          // CTRLA: CMDEX key | EAR (erase auxiliary row)
Sleep 100
w2 0x41004000 0xA544          // CTRLA: CMDEX key | PBC (page buffer clear)
Sleep 50
w4 0x00804000 0xD800C777      // was 0xD800C772: BOOTPROT 2 -> 7 (none)
w4 0x00804004 0xFFFF005D      // unchanged: BOD33, WDT, LOCK = 0xFFFF
w2 0x41004000 0xA506          // CTRLA: CMDEX key | WAP (write auxiliary page)
Sleep 100
w4 0x41004004 0x00000080      // CTRLB back
mem32 0x00804000 2            // 0xD800C777 0xFFFF005D
mem32 0x41004018 1            // STATUS 0: no NVM error
q
```

## License

MIT, see [LICENSE](LICENSE).

#!/usr/bin/env python3
"""Bench serial watcher for the Heltec V3.4 Gateway and Client.

Holds one or more serial ports open with DTR and RTS released, so opening the
port does not keep resetting the board, writes every line with a wall-clock
timestamp to a log per port, and prints a summary line for every reboot with
the ESP32-S3 reset cause and the firmware's own [Boot] line. A port that
disappears (USB re-enumeration, laptop sleep, cable) is reported as
"USB LOST" and reopened when it returns, which separates PC/power events
from firmware crashes.

    python tools/serial_watch.py COM8 COM10 --log-dir logs/bench
    python tools/serial_watch.py /dev/ttyUSB0 --hours 12

Opening a port resets the board once (Heltec auto-reset circuit); that first
boot is marked as such. Needs pyserial (PlatformIO's Python has it).
"""
import argparse
import datetime
import os
import re
import sys
import threading
import time

try:
    import serial
except ImportError:
    sys.exit("pyserial is required: pip install pyserial (or use PlatformIO's python)")

RESET_CAUSE = re.compile(r"rst:0x([0-9a-f]+) \(([A-Z_]+)\)")
INTERESTING = re.compile(r"\[Boot\]|Guru Meditation|Debug exception reason|abort\(\)|Task watchdog|"
                         r"Brownout|brownout|Backtrace|ELF file SHA256")
LOCK = threading.Lock()


def stamp():
    return datetime.datetime.now().strftime("%Y-%m-%d %H:%M:%S.%f")[:-3]


def say(port, text):
    with LOCK:
        print(f"{stamp()} {port:>6} {text}", flush=True)


def watch(port, log_dir, baud, deadline):
    name = os.path.basename(port).replace(":", "")
    path = os.path.join(log_dir, f"{name}.log")
    first_open = True
    with open(path, "a", encoding="utf-8", errors="replace") as log:
        while time.time() < deadline:
            try:
                link = serial.Serial()
                link.port, link.baudrate, link.timeout = port, baud, 0.5
                link.dtr = False  # set before open: no reset pulse from this tool afterwards
                link.rts = False
                link.open()
            except serial.SerialException as error:
                say(port, f"waiting for port ({error.__class__.__name__})")
                time.sleep(2)
                continue
            say(port, "opened" + (" (this open resets the board once)" if first_open else " again after USB loss"))
            buffer = b""
            try:
                while time.time() < deadline:
                    buffer += link.read(4096)
                    while b"\n" in buffer:
                        raw, buffer = buffer.split(b"\n", 1)
                        line = raw.decode("utf-8", "replace").rstrip("\r")
                        log.write(f"{stamp()} {line}\n")
                        cause = RESET_CAUSE.search(line)
                        if cause:
                            note = " (expected: port just opened)" if first_open else ""
                            say(port, f"REBOOT cause=0x{cause.group(1)} {cause.group(2)}{note}")
                            first_open = False
                        elif INTERESTING.search(line):
                            say(port, line[:160])
                    log.flush()
            except serial.SerialException:
                say(port, "USB LOST: the port vanished (PC sleep, USB power or cable), reopening")
            finally:
                link.close()
            first_open = False


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("ports", nargs="+", help="serial ports, e.g. COM8 COM10")
    parser.add_argument("--log-dir", default="serial-logs")
    parser.add_argument("--baud", type=int, default=115200)
    parser.add_argument("--hours", type=float, default=24.0)
    args = parser.parse_args()
    os.makedirs(args.log_dir, exist_ok=True)
    deadline = time.time() + args.hours * 3600
    threads = [threading.Thread(target=watch, args=(p, args.log_dir, args.baud, deadline), daemon=True)
               for p in args.ports]
    for t in threads:
        t.start()
    say("all", f"logging to {os.path.abspath(args.log_dir)}; Ctrl+C to stop")
    try:
        while any(t.is_alive() for t in threads):
            time.sleep(1)
    except KeyboardInterrupt:
        say("all", "stopped")


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""timesync_feed: keep a MeshCore node's clock set from NTP or from a serial time source.

The node must run firmware with meshcore-timesync. This tool talks to its serial CLI and periodically
sends `set timesync.time <unix seconds>`, timed to arrive as that second begins. While it is being fed,
the node flags its adverts and its neighbours that trust it follow its clock. If the feed stops, the
node stops flagging after an hour.

  # from an NTP server
  timesync_feed.py --node /dev/cu.usbserial-0001 --ntp 192.168.1.5

  # from a clock or GPS receiver that sends NMEA RMC over serial, here at 9600 baud
  timesync_feed.py --node /dev/cu.usbserial-0001 --clock-port /dev/cu.usbserial-FTDI --clock-baud 9600

  # measure how late after the stated second the NMEA line really starts, using an NTP server
  timesync_feed.py --clock-port /dev/cu.usbserial-FTDI --calibrate-ntp 192.168.1.5

Requires Python 3.8+. Talking to serial ports needs pyserial (pip install pyserial); parsing and NTP do not.
"""
import argparse
import datetime as dt
import socket
import struct
import sys
import time

NTP_EPOCH_OFFSET = 2208988800          # seconds from 1900-01-01 to 1970-01-01


# ---------------------------------------------------------------------------------------------------
# time sources
# ---------------------------------------------------------------------------------------------------

def _ntp_to_float(b):
    sec, frac = struct.unpack("!II", b)
    return sec - NTP_EPOCH_OFFSET + frac / 2**32


def _float_to_ntp(t):
    t += NTP_EPOCH_OFFSET
    sec = int(t)
    return struct.pack("!II", sec, int((t - sec) * 2**32))


def sntp_query(host, port=123, timeout=2.0):
    """One SNTP exchange. Returns (offset_seconds, delay_seconds); offset is (server - local)."""
    req = bytearray(48)
    req[0] = (0 << 6) | (4 << 3) | 3            # LI 0, version 4, mode 3 (client)
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        s.settimeout(timeout)
        t1 = time.time()
        s.sendto(bytes(req), (host, port))
        data, _ = s.recvfrom(512)
        t4 = time.time()
    if len(data) < 48:
        raise ValueError("short NTP reply")
    li, mode, stratum = data[0] >> 6, data[0] & 7, data[1]
    if mode != 4:
        raise ValueError("not a server reply")
    if li == 3 or stratum == 0 or stratum > 15:
        raise ValueError("NTP server is not synchronised (stratum %d)" % stratum)
    t2 = _ntp_to_float(data[32:40])
    t3 = _ntp_to_float(data[40:48])
    return ((t2 - t1) + (t3 - t4)) / 2, (t4 - t1) - (t3 - t2)


def ntp_offset(host, port=123, samples=5, timeout=2.0):
    """Best of several samples: the one with the lowest round-trip delay. Returns (offset_s, delay_s)."""
    best = None
    last_err = None
    for _ in range(samples):
        try:
            r = sntp_query(host, port, timeout)
        except (OSError, ValueError) as e:
            last_err = e
            continue
        if best is None or r[1] < best[1]:
            best = r
        time.sleep(0.05)
    if best is None:
        raise RuntimeError("no NTP reply from %s: %s" % (host, last_err))
    return best


def _nmea_body(line, kind):
    """Validate framing and checksum of an NMEA sentence of type `kind` (e.g. 'RMC'); return its fields or None."""
    line = line.strip()
    if not line.startswith("$") or kind not in line[:6]:
        return None
    body, _, chk = line[1:].partition("*")
    if chk:
        calc = 0
        for ch in body:
            calc ^= ord(ch)
        try:
            if int(chk[:2], 16) != calc:
                return None
        except ValueError:
            return None
    return body.split(",")


def parse_nmea_zda(line):
    """$xxZDA,hhmmss[.ss],dd,mm,yyyy,zh,zm -> epoch seconds (float, UTC). None if not a valid ZDA.

    ZDA carries no validity flag: a clock that has lost its reference keeps sending plausible times.
    The local-zone fields are ignored; configure the clock to send UTC.
    """
    f = _nmea_body(line, "ZDA")
    if f is None or len(f) < 5 or len(f[1]) < 6 or len(f[4]) != 4:
        return None
    try:
        hh, mm, ss = int(f[1][0:2]), int(f[1][2:4]), float(f[1][4:])
        whole = int(ss)
        d = dt.datetime(int(f[4]), int(f[3]), int(f[2]), hh, mm, whole, tzinfo=dt.timezone.utc)
    except ValueError:
        return None
    return d.timestamp() + (ss - whole)


def parse_nmea_rmc(line):
    """$xxRMC,hhmmss[.sss],A,...,ddmmyy,... -> epoch seconds (float, UTC). None if not a valid RMC."""
    f = _nmea_body(line, "RMC")
    if f is None:
        return None
    if len(f) < 10 or f[2] != "A" or len(f[1]) < 6 or len(f[9]) != 6:
        return None
    try:
        hh, mm, ss = int(f[1][0:2]), int(f[1][2:4]), float(f[1][4:])
        dd, mo, yy = int(f[9][0:2]), int(f[9][2:4]), int(f[9][4:6])
        whole = int(ss)
        d = dt.datetime(2000 + yy, mo, dd, hh, mm, whole, tzinfo=dt.timezone.utc)
    except ValueError:
        return None
    return d.timestamp() + (ss - whole)


def parse_nmea(line):
    """Either a ZDA or an RMC sentence."""
    t = parse_nmea_zda(line)
    return t if t is not None else parse_nmea_rmc(line)


def parse_strptime(line, fmt):
    """Parse a UTC time string with a strptime format (supports %f). Returns epoch seconds or None."""
    try:
        d = dt.datetime.strptime(line.strip(), fmt)
    except ValueError:
        return None
    return d.replace(tzinfo=dt.timezone.utc).timestamp()


def make_line_parser(fmt, strptime_fmt):
    if fmt == "rmc":
        return parse_nmea_rmc          # only sent while the GPS receiver is locked; status must be 'A'
    if fmt == "zda":
        return parse_nmea_zda          # no validity flag: sent even when the clock has lost its reference
    if fmt == "nmea":
        return parse_nmea
    if fmt == "strptime":
        if not strptime_fmt:
            raise SystemExit("--format strptime needs --strptime-format, e.g. '%Y-%m-%d %H:%M:%S'")
        return lambda line: parse_strptime(line, strptime_fmt)
    raise SystemExit("unknown --format " + fmt)


class SerialClock:
    """Reads timestamped lines from a serial clock. mark = which byte of the line is the on-time mark."""

    def __init__(self, ser, parser, mark="first", line_offset_ms=0.0):
        self.ser, self.parser, self.mark, self.line_offset_ms = ser, parser, mark, line_offset_ms

    def read_time(self, timeout=10.0):
        """Block for the next parseable line. Returns (epoch_ms_at_this_instant_estimate_fn, details).

        The returned callable gives the best estimate of the current true time in epoch ms each time it is
        called, so the caller can evaluate it as late as possible, right before writing to the anchor.
        """
        self.ser.reset_input_buffer()
        deadline = time.monotonic() + timeout
        buf, t_first = bytearray(), None
        while time.monotonic() < deadline:
            b = self.ser.read(1)
            if not b:
                continue
            now = time.monotonic_ns()
            if b in (b"\n", b"\r"):
                if buf:
                    t_mark = t_first if self.mark == "first" else now
                    secs = self.parser(buf.decode("ascii", "replace"))
                    if secs is not None:
                        base_ms = secs * 1000.0 + self.line_offset_ms
                        return (lambda: base_ms + (time.monotonic_ns() - t_mark) / 1e6), bytes(buf).decode("ascii", "replace")
                buf, t_first = bytearray(), None
                continue
            if t_first is None:
                t_first = now
            buf += b
        raise TimeoutError("no valid time line from the clock within %.0fs" % timeout)


# ---------------------------------------------------------------------------------------------------
# anchor CLI
# ---------------------------------------------------------------------------------------------------

class Node:
    def __init__(self, ser):
        self.ser = ser

    def send_time(self, epoch_ms_fn, latency_ms=0.0, timeout=3.0):
        """Wait for the next whole second, then send it. epoch_ms_fn() -> current true epoch ms.

        The node's clock counts whole seconds, so the command is timed to be applied as the second starts.
        """
        self.ser.reset_input_buffer()
        secs = int((epoch_ms_fn() + latency_ms) // 1000) + 1
        while True:
            left = secs * 1000 - (epoch_ms_fn() + latency_ms)
            if left <= 0:
                break
            time.sleep(min(left, 100) / 1000.0)
        self.ser.write(("set timesync.time %d" % secs).encode("ascii") + b"\r")
        return secs, self._read_reply(timeout)

    def _read_reply(self, timeout):
        deadline = time.monotonic() + timeout
        buf = b""
        while time.monotonic() < deadline:
            chunk = self.ser.read(256)
            if chunk:
                buf += chunk
                for ln in buf.replace(b"\r", b"\n").split(b"\n"):
                    ln = ln.strip()
                    if ln.startswith(b"->"):
                        return ln[2:].strip().decode("ascii", "replace")
        raise TimeoutError("no reply from the node (is it running timesync firmware, and is this its CLI port?)")


# ---------------------------------------------------------------------------------------------------
# main
# ---------------------------------------------------------------------------------------------------

def build_parser():
    p = argparse.ArgumentParser(description="Feed time to a MeshCore node from NTP or a serial clock.")
    p.add_argument("--node", help="serial port of the node's CLI (not needed with --dry-run or --calibrate-ntp)")
    p.add_argument("--node-baud", type=int, default=115200)
    src = p.add_mutually_exclusive_group(required=False)
    src.add_argument("--ntp", metavar="HOST", help="read time from this NTP server")
    src.add_argument("--clock-port", metavar="PORT", help="read time from a serial clock on this port")
    p.add_argument("--ntp-port", type=int, default=123)
    p.add_argument("--ntp-samples", type=int, default=5, help="NTP queries per cycle; lowest-delay one wins")
    p.add_argument("--clock-baud", type=int, default=9600)
    p.add_argument("--format", choices=["rmc", "zda", "nmea", "strptime"], default="rmc",
                   help="serial clock line format. rmc (default): NMEA RMC, valid only while the clock is GPS-locked. "
                        "zda: NMEA ZDA. nmea: either. strptime: custom, see --strptime-format")
    p.add_argument("--strptime-format", help="strptime pattern for --format strptime (UTC), e.g. '%%Y-%%m-%%d %%H:%%M:%%S.%%f'")
    p.add_argument("--mark", choices=["first", "last"], default="first",
                   help="which byte of the line is the on-time mark (see your clock's manual)")
    p.add_argument("--line-offset-ms", type=float, default=0.0,
                   help="how long after the time stated in the line the mark byte is sent (NMEA: usually 100-500)")
    p.add_argument("--interval", type=int, default=900, help="seconds between updates (default 900)")
    p.add_argument("--latency-ms", type=float, default=0.0,
                   help="delay between writing the command and the node applying it (USB-serial + node loop); added to the time sent")
    p.add_argument("--calibrate-ntp", metavar="HOST", help="with --clock-port: measure --line-offset-ms by comparing the clock's lines "
                   "with this NTP server and exit")
    p.add_argument("--calibrate-lines", type=int, default=30, help="lines to average for --calibrate-ntp")
    p.add_argument("--once", action="store_true", help="set the time once and exit")
    p.add_argument("--dry-run", action="store_true", help="read the source and print, do not touch the node")
    return p


def open_serial(port, baud, timeout):
    try:
        import serial
    except ImportError:
        raise SystemExit("pyserial is required for serial ports: pip install pyserial")
    return serial.Serial(port, baud, timeout=timeout, write_timeout=2.0)   # never block forever on a dead port


def log(msg):
    print(time.strftime("%H:%M:%S"), msg, flush=True)


def run(args, node_ser=None, clock_ser=None):
    mode = "ntp" if args.ntp else "serial"
    if args.interval >= 3600:
        raise SystemExit("--interval must be under 3600 s: the node forgets the feed after an hour")
    node = None
    if not args.dry_run:
        node = Node(node_ser or open_serial(args.node, args.node_baud, 0.1))

    clock = None
    if mode == "serial":
        clock = SerialClock(clock_ser or open_serial(args.clock_port, args.clock_baud, 0.1),
                            make_line_parser(args.format, args.strptime_format), args.mark, args.line_offset_ms)

    while True:
        try:
            if mode == "ntp":
                off, delay = ntp_offset(args.ntp, args.ntp_port, args.ntp_samples)
                now_fn = lambda off=off: time.time() * 1000.0 + off * 1000.0
                detail = "ntp %s offset=%+.1fms delay=%.1fms" % (args.ntp, off * 1000, delay * 1000)
            else:
                now_fn, line = clock.read_time()
                detail = "clock line %r" % line
            if node is None:
                log("%s -> would send %d (dry run)" % (detail, int((now_fn() + args.latency_ms) // 1000)))
            else:
                secs, reply = node.send_time(now_fn, args.latency_ms)
                log("%s -> set timesync.time %d -> %s" % (detail, secs, reply))
                if not reply.startswith("OK"):
                    log("the node refused the time")
        except (OSError, RuntimeError, TimeoutError) as e:
            log("update failed: %s" % e)
        if args.once:
            return
        time.sleep(args.interval)


def calibrate(args, clock_ser=None):
    """Compare serial lines with NTP from the same clock. Prints the value to use for --line-offset-ms."""
    if not args.clock_port:
        raise SystemExit("--calibrate-ntp needs --clock-port")
    off, delay = ntp_offset(args.calibrate_ntp, args.ntp_port, args.ntp_samples)
    log("NTP %s offset=%+.2fms delay=%.2fms (NTP error bounds this measurement: about +/- delay/2)" % (args.calibrate_ntp, off * 1000, delay * 1000))
    clock = SerialClock(clock_ser or open_serial(args.clock_port, args.clock_baud, 0.1),
                        make_line_parser(args.format, args.strptime_format), args.mark, 0.0)
    diffs = []
    for i in range(args.calibrate_lines):
        now_fn, line = clock.read_time(timeout=15.0)
        diffs.append((time.time() * 1000.0 + off * 1000.0) - now_fn())   # true time minus (stated time + elapsed)
        log("line %d/%d %r  mark is %+.1fms after the stated time" % (i + 1, args.calibrate_lines, line, diffs[-1]))
    mean = sum(diffs) / len(diffs)
    sd = (sum((d - mean) ** 2 for d in diffs) / len(diffs)) ** 0.5
    log("RESULT: mean %.1fms  stdev %.1fms  min %.1fms  max %.1fms over %d lines" % (mean, sd, min(diffs), max(diffs), len(diffs)))
    log("use: --line-offset-ms %.0f --mark %s   (stdev is the serial/OS jitter you can expect per update)" % (mean, args.mark))
    return mean, sd


def main(argv=None):
    p = build_parser()
    args = p.parse_args(argv)
    try:
        if args.calibrate_ntp:
            calibrate(args)
            return 0
        if not (args.ntp or args.clock_port):
            p.error("one of --ntp or --clock-port is required")
        if not args.node and not args.dry_run:
            p.error("--node is required (or use --dry-run)")
        run(args)
    except KeyboardInterrupt:
        pass
    return 0


if __name__ == "__main__":
    sys.exit(main())

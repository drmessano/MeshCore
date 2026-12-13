#!/usr/bin/env python3
"""Tests for zts_feed.py. Uses pseudo-terminals for the anchor and the serial clock and a local fake NTP server.
Run:  python3 tools/test_zts_feed.py      (needs pyserial for the end-to-end tests)
"""
import datetime as dt
import os
import pty
import socket
import sys
import threading
import time
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import zts_feed as zf

try:
    import serial  # noqa: F401
    HAVE_SERIAL = True
except ImportError:
    HAVE_SERIAL = False


def nmea(h, m, s, d, mo, y, status="A"):
    body = "GPRMC,%02d%02d%05.2f,%s,4000.00,N,07500.00,W,0.0,0.0,%02d%02d%02d,,,A" % (h, m, s, status, d, mo, y)
    c = 0
    for ch in body:
        c ^= ord(ch)
    return "$%s*%02X" % (body, c)


def zda(h, m, s, d, mo, y):
    body = "GPZDA,%02d%02d%05.2f,%02d,%02d,%04d,00,00" % (h, m, s, d, mo, y)
    c = 0
    for ch in body:
        c ^= ord(ch)
    return "$%s*%02X" % (body, c)


class FakeNtp(threading.Thread):
    def __init__(self, shift_s=0.0, stratum=1, li=0):
        super().__init__(daemon=True)
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.bind(("127.0.0.1", 0))
        self.port = self.sock.getsockname()[1]
        self.shift, self.stratum, self.li = shift_s, stratum, li
        self.running = True
        self.start()

    def run(self):
        self.sock.settimeout(0.2)
        while self.running:
            try:
                data, addr = self.sock.recvfrom(512)
            except socket.timeout:
                continue
            t = time.time() + self.shift
            rep = bytearray(48)
            rep[0] = (self.li << 6) | (4 << 3) | 4
            rep[1] = self.stratum
            rep[32:40] = zf._float_to_ntp(t)
            rep[40:48] = zf._float_to_ntp(t)
            self.sock.sendto(bytes(rep), addr)

    def stop(self):
        self.running = False
        self.join(1)
        self.sock.close()


class FakeAnchor(threading.Thread):
    """Behaves like the node's serial CLI: replies '  -> text' to each CR-terminated line."""
    def __init__(self, handler):
        super().__init__(daemon=True)
        self.master, slave = pty.openpty()
        self.path = os.ttyname(slave)
        self._slave = slave
        self.handler, self.commands, self.running = handler, [], True
        self.start()

    def run(self):
        buf = b""
        while self.running:
            try:
                d = os.read(self.master, 256)
            except OSError:
                return
            for ch in d:
                buf += bytes([ch])
                if ch == 13:
                    cmd = buf[:-1].decode()
                    buf = b""
                    self.commands.append((cmd, time.time()))
                    reply = self.handler(cmd)
                    if reply is not None:                       # None = stay silent
                        os.write(self.master, b"\n  -> " + reply.encode() + b"\r\n")

    def stop(self):
        self.running = False


class ParserTests(unittest.TestCase):
    def test_nmea_ok(self):
        t = zf.parse_nmea_rmc(nmea(12, 34, 56.5, 15, 6, 25))
        self.assertAlmostEqual(t, dt.datetime(2025, 6, 15, 12, 34, 56, tzinfo=dt.timezone.utc).timestamp() + 0.5, places=3)

    def test_nmea_rejects(self):
        good = nmea(1, 2, 3, 4, 5, 25)
        self.assertIsNone(zf.parse_nmea_rmc(good[:-2] + "00"))                 # bad checksum
        self.assertIsNone(zf.parse_nmea_rmc(nmea(1, 2, 3, 4, 5, 25, "V")))     # no fix
        self.assertIsNone(zf.parse_nmea_rmc("$GPGGA,123519,4807.038,N"))
        self.assertIsNone(zf.parse_nmea_rmc("garbage"))
        self.assertIsNone(zf.parse_nmea_rmc(nmea(1, 2, 3, 32, 5, 25)))         # day 32

    def test_zda_ok(self):
        t = zf.parse_nmea_zda(zda(23, 59, 58.0, 31, 12, 2025))
        self.assertAlmostEqual(t, dt.datetime(2025, 12, 31, 23, 59, 58, tzinfo=dt.timezone.utc).timestamp(), places=3)
        self.assertEqual(zf.parse_nmea(zda(1, 2, 3.5, 4, 5, 2026)), zf.parse_nmea_zda(zda(1, 2, 3.5, 4, 5, 2026)))

    def test_zda_rejects(self):
        good = zda(1, 2, 3, 4, 5, 2025)
        self.assertIsNone(zf.parse_nmea_zda(good[:-2] + "00"))                 # bad checksum
        self.assertIsNone(zf.parse_nmea_zda(zda(1, 2, 3, 31, 2, 2025)))        # 31 Feb
        self.assertIsNone(zf.parse_nmea_zda(zda(25, 2, 3, 4, 5, 2025)))        # hour 25
        self.assertIsNone(zf.parse_nmea_zda(nmea(1, 2, 3, 4, 5, 25)))          # an RMC is not a ZDA
        self.assertIsNone(zf.parse_nmea_zda("$GPZDA,,,,,,*48"))

    def test_format_selection_is_strict(self):
        r, z = nmea(1, 2, 3, 4, 5, 25), zda(1, 2, 3, 4, 5, 2025)
        rmc_only = zf.make_line_parser("rmc", None)
        self.assertIsNotNone(rmc_only(r)); self.assertIsNone(rmc_only(z))     # RMC mode ignores ZDA lines
        zda_only = zf.make_line_parser("zda", None)
        self.assertIsNotNone(zda_only(z)); self.assertIsNone(zda_only(r))
        self.assertIsNone(rmc_only(nmea(1, 2, 3, 4, 5, 25, "V")))             # unlocked RMC (status V) never used
        both = zf.make_line_parser("nmea", None)
        self.assertIsNotNone(both(r)); self.assertIsNotNone(both(z))
        self.assertEqual(zf.build_parser().parse_args(["--clock-port", "x"]).format, "rmc")

    def test_nmea_accepts_both(self):
        self.assertIsNotNone(zf.parse_nmea(zda(1, 2, 3, 4, 5, 2025)))
        self.assertIsNotNone(zf.parse_nmea(nmea(1, 2, 3, 4, 5, 25)))
        self.assertIsNone(zf.parse_nmea("$GPGGA,1,2,3*00"))

    def test_strptime(self):
        t = zf.parse_strptime("2025-06-15 12:00:01.250", "%Y-%m-%d %H:%M:%S.%f")
        self.assertAlmostEqual(t, dt.datetime(2025, 6, 15, 12, 0, 1, tzinfo=dt.timezone.utc).timestamp() + 0.25, places=3)
        self.assertIsNone(zf.parse_strptime("nope", "%Y-%m-%d"))


class NtpTests(unittest.TestCase):
    def test_offset_measured(self):
        s = FakeNtp(shift_s=2.5)
        try:
            off, delay = zf.ntp_offset("127.0.0.1", s.port, samples=3)
            self.assertAlmostEqual(off, 2.5, delta=0.05)
            self.assertLess(delay, 0.1)
        finally:
            s.stop()

    def test_unsynchronised_server_rejected(self):
        for kw in ({"stratum": 0}, {"li": 3}, {"stratum": 16}):
            s = FakeNtp(**kw)
            try:
                with self.assertRaises(RuntimeError):
                    zf.ntp_offset("127.0.0.1", s.port, samples=2, timeout=0.5)
            finally:
                s.stop()

    def test_no_server(self):
        with self.assertRaises(RuntimeError):
            zf.ntp_offset("127.0.0.1", 1, samples=1, timeout=0.2)


@unittest.skipUnless(HAVE_SERIAL, "pyserial not installed")
class EndToEnd(unittest.TestCase):
    def args(self, *extra):
        return zf.build_parser().parse_args(["--once"] + list(extra))

    def test_ntp_to_anchor(self):
        ntp = FakeNtp(shift_s=2.5)
        anchor = FakeAnchor(lambda c: "OK offset=+0ms" if c.startswith("zts time") else "OK")
        try:
            a = self.args("--anchor", anchor.path, "--ntp", "127.0.0.1", "--ntp-port", str(ntp.port), "--latency-ms", "7")
            before = time.time() * 1000
            zf.run(a)
            after = time.time() * 1000
            cmds = [c for c, _ in anchor.commands]
            self.assertEqual(cmds[0], "zts source ntp")
            self.assertEqual(cmds[1], "zts maxage 45")
            self.assertTrue(cmds[2].startswith("zts time "))
            sent = int(cmds[2].split()[2])
            self.assertGreaterEqual(sent, before + 2500 + 7 - 80)
            self.assertLessEqual(sent, after + 2500 + 7 + 80)
        finally:
            ntp.stop(); anchor.stop()

    def test_serial_clock_to_anchor(self):
        anchor = FakeAnchor(lambda c: "OK offset=+1ms" if c.startswith("zts time") else "OK")
        cm, cs = pty.openpty()
        clock_path = os.ttyname(cs)
        stated = dt.datetime(2025, 6, 15, 12, 0, 0, tzinfo=dt.timezone.utc).timestamp()

        def clock():
            time.sleep(0.4)
            os.write(cm, (nmea(12, 0, 0, 15, 6, 25) + "\r\n").encode())

        threading.Thread(target=clock, daemon=True).start()
        try:
            a = self.args("--anchor", anchor.path, "--clock-port", clock_path, "--format", "nmea",
                          "--line-offset-ms", "250", "--interval", "600")
            zf.run(a)
            cmds = [c for c, _ in anchor.commands]
            self.assertEqual(cmds[0], "zts source manual")          # serial default label
            self.assertEqual(cmds[1], "zts maxage 30")              # max(30, 3 * 10 min)
            sent = int(cmds[2].split()[2])
            # stated time + 250 ms mark offset + time spent reading the rest of the line and writing
            self.assertGreaterEqual(sent, stated * 1000 + 250)
            self.assertLessEqual(sent, stated * 1000 + 250 + 400)
        finally:
            anchor.stop()

    def test_zda_clock_to_anchor(self):
        anchor = FakeAnchor(lambda c: "OK offset=+1ms" if c.startswith("zts time") else "OK")
        cm, cs = pty.openpty()
        stated = dt.datetime(2026, 1, 2, 3, 4, 5, tzinfo=dt.timezone.utc).timestamp()

        def clock():
            time.sleep(0.3)
            os.write(cm, (zda(3, 4, 5, 2, 1, 2026) + "\r\n").encode())

        threading.Thread(target=clock, daemon=True).start()
        try:
            a = self.args("--anchor", anchor.path, "--clock-port", os.ttyname(cs), "--format", "zda", "--source", "gps")
            zf.run(a)
            cmds = [c for c, _ in anchor.commands]
            self.assertEqual(cmds[0], "zts source gps")
            sent = int(cmds[2].split()[2])
            self.assertGreaterEqual(sent, stated * 1000)
            self.assertLessEqual(sent, stated * 1000 + 400)
        finally:
            anchor.stop()

    def test_calibrate_finds_the_line_offset(self):
        ntp = FakeNtp()                                   # stands in for the clock's own NTP service
        cm, cs = pty.openpty()
        stop = threading.Event()

        def clock():                                      # sends each second's ZDA 80 ms late, like a real receiver might
            last = None
            while not stop.is_set():
                now = time.time()
                sec = int(now - 0.080)
                if sec != last and now - sec >= 0.080:
                    last = sec
                    t = dt.datetime.fromtimestamp(sec, dt.timezone.utc)
                    os.write(cm, (zda(t.hour, t.minute, t.second, t.day, t.month, t.year) + "\r\n").encode())
                time.sleep(0.002)

        threading.Thread(target=clock, daemon=True).start()
        try:
            a = zf.build_parser().parse_args(["--clock-port", os.ttyname(cs), "--format", "zda", "--calibrate-ntp", "127.0.0.1",
                                              "--ntp-port", str(ntp.port), "--calibrate-lines", "4"])
            mean, sd = zf.calibrate(a)
            self.assertGreater(mean, 60)
            self.assertLess(mean, 130)
            self.assertLess(sd, 30)
        finally:
            stop.set(); ntp.stop()

    def test_custom_source_label_and_maxage(self):
        ntp = FakeNtp()
        anchor = FakeAnchor(lambda c: "OK")
        try:
            a = self.args("--anchor", anchor.path, "--ntp", "127.0.0.1", "--ntp-port", str(ntp.port),
                          "--source", "gps", "--max-age", "120")
            zf.run(a)
            cmds = [c for c, _ in anchor.commands]
            self.assertEqual(cmds[:2], ["zts source gps", "zts maxage 120"])
        finally:
            ntp.stop(); anchor.stop()

    def test_anchor_rejects_config(self):
        ntp = FakeNtp()
        anchor = FakeAnchor(lambda c: "ERR: nope")
        try:
            a = self.args("--anchor", anchor.path, "--ntp", "127.0.0.1", "--ntp-port", str(ntp.port))
            with self.assertRaises(SystemExit):
                zf.run(a)
        finally:
            ntp.stop(); anchor.stop()

    def test_dry_run_never_touches_anchor(self):
        ntp = FakeNtp()
        try:
            a = self.args("--anchor", "/dev/null/does-not-exist", "--ntp", "127.0.0.1", "--ntp-port", str(ntp.port), "--dry-run")
            zf.run(a)    # must not try to open the anchor port
        finally:
            ntp.stop()

    def test_no_configure_sends_only_time(self):
        ntp = FakeNtp()
        anchor = FakeAnchor(lambda c: "OK offset=+0ms")
        try:
            a = self.args("--anchor", anchor.path, "--ntp", "127.0.0.1", "--ntp-port", str(ntp.port), "--no-configure")
            zf.run(a)
            self.assertEqual(len(anchor.commands), 1)
            self.assertTrue(anchor.commands[0][0].startswith("zts time "))
        finally:
            ntp.stop(); anchor.stop()

    def test_silent_anchor_is_reported_not_hung(self):
        ntp = FakeNtp()
        anchor = FakeAnchor(lambda c: None)     # reads everything, never answers
        try:
            a = self.args("--anchor", anchor.path, "--ntp", "127.0.0.1", "--ntp-port", str(ntp.port), "--no-configure")
            t0 = time.time()
            zf.run(a)                           # logs "update failed", returns because of --once
            self.assertLess(time.time() - t0, 10)
        finally:
            ntp.stop(); anchor.stop()


if __name__ == "__main__":
    unittest.main(verbosity=1)

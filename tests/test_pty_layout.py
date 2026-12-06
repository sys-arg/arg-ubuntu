import fcntl
import os
import pty
import re
import select
import shlex
import signal
import struct
import subprocess
import tempfile
import termios
import time
import unittest

from pty_tui_build import TUI_OBJECTS


class LayoutPtyTest(unittest.TestCase):
    def setUp(self):
        build = tempfile.TemporaryDirectory(prefix="arg-tui-")
        self.addCleanup(build.cleanup)
        driver = os.path.join(build.name, "driver")
        libraries = subprocess.check_output(
            ["pkg-config", "--libs", "ncursesw"], text=True
        )
        subprocess.run(
            shlex.split(os.environ.get("CC", "gcc"))
            + ["-std=c11", "-Wall", "-Wextra", "-Iinclude", "-o", driver,
               "tests/pty_layout_driver.c"]
            + TUI_OBJECTS
            + shlex.split(libraries),
            check=True,
        )

        self.master, self.slave = pty.openpty()
        self.addCleanup(os.close, self.master)
        self.addCleanup(os.close, self.slave)
        self.before = termios.tcgetattr(self.slave)
        self.set_size(80, 24)
        env = dict(os.environ, TERM="xterm-256color", LC_ALL="C.UTF-8")
        for key in ("LINES", "COLUMNS"):
            env.pop(key, None)
        self.process = subprocess.Popen(
            [driver], stdin=self.slave, stdout=self.slave, stderr=subprocess.PIPE,
            env=env,
        )
        self.addCleanup(self.finish)
        self.addCleanup(self.process.stderr.close)

    def finish(self):
        if self.process.poll() is None:
            self.process.kill()
            self.process.wait(timeout=5)

    def set_size(self, columns, rows):
        fcntl.ioctl(self.slave, termios.TIOCSWINSZ,
                    struct.pack("HHHH", rows, columns, 0, 0))

    def read_frame(self, expected):
        output = bytearray()
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            ready = select.select([self.master], [], [], 0.15)[0]
            if ready:
                output.extend(os.read(self.master, 65536))
            elif expected in output:
                break
        self.assertIn(expected, output)
        # A split UTF-8 code point or an invalid replacement is a rendering error.
        output.decode("utf-8")
        return bytes(output)

    def key(self, key, expected):
        os.write(self.master, key)
        return self.read_frame(expected)

    def resize(self, columns, rows, expected):
        self.set_size(columns, rows)
        # openpty gives real tty dimensions. Deliver SIGWINCH explicitly because
        # Popen does not make the slave the child's controlling terminal.
        self.process.send_signal(signal.SIGWINCH)
        frame = self.read_frame(expected)
        for row, column in re.findall(rb"\x1b\[(\d+);(\d+)H", frame):
            self.assertLessEqual(int(row), rows)
            self.assertLessEqual(int(column), columns)
        for row in re.findall(rb"\x1b\[(\d+)d", frame):
            self.assertLessEqual(int(row), rows)
        for column in re.findall(rb"\x1b\[(\d+)G", frame):
            self.assertLessEqual(int(column), columns)
        self.assertIsNone(self.process.poll())
        return frame

    def test_menu_resize_and_terminal_restore(self):
        frame = self.read_frame(b"SELECT A FEATURE")
        self.assertIn(b"ACTIVITY LOG", frame)
        self.assertRegex(frame, rb"\d{2}:\d{2}:\d{2} INFO +\x1b\[38;5;254m\x1b\[48;5;233mEvent")
        menu = [frame.index(label) for label in (
            b"Run", b"Weight", b"Monitor", b"Stop", b"Help", b"Exit"
        )]
        self.assertEqual(menu, sorted(menu))
        self.assertIn("한글".encode(), frame)
        self.assertIn(b"Event 79", frame)
        self.assertNotIn(b"Unicode clipping.", frame)
        self.assertIn(b"\x1b[38;5;189m\x1b[48;5;233mARG", frame)
        self.assertIn(b"\x1b[38;5;239m\x1b[48;5;233mqq", frame)
        self.assertIn(b"\x1b[38;5;255m\x1b[48;5;237m> Run", frame)
        self.assertIn(b"\x1b[38;5;250m\x1b[48;5;237mLaunch an agent", frame)
        self.assertIn(b"\x1b[18;29H", frame)
        self.key(b"\x1bOF", b"Exit")
        self.key(b"\x1bOA", b"Help")
        self.key(b"\r", b"Arrow keys")
        frame = self.resize(30, 10, b"Esc: Back")
        self.assertIn(b"Arrow keys", frame)
        frame = self.resize(10, 3, b"ARG / Help")
        self.assertIn(b"Arrow keys", frame)
        self.key(b"\x1bOF", b"Select Ex")
        self.key(b"\x1bOH", b"rrow keys")
        self.key(b"\x1b[6~", b"Esc: retur")
        self.resize(40, 15, b"Esc: return to the main menu")
        self.resize(35, 12, b"Esc: return to the main menu")
        self.resize(60, 20, b"Esc: return to the main menu")
        self.resize(120, 35, b"Agent Resource Governor")
        frame = self.resize(160, 50, b"Esc: return to the main menu")
        self.assertIn(b"Agent Resource Governor", frame)
        # A larger viewport can fit all help text. Page Down must still
        # leave the retained top line in place.
        os.write(self.master, b"\x1b[6~")
        self.assertFalse(select.select([self.master], [], [], 0.3)[0])
        self.key(b"\x1b[5~", b"Arrow keys")
        frame = self.key(b"\x1b", b"ACTIVITY LOG")
        self.assertIn(b"Event 79", frame)
        self.assertIn(b"Unicode clipping.", frame)
        self.assertRegex(frame, rb"\x1b\[48;5;237m> Help")
        self.key(b"\x1bOH", b"Run")
        self.key(b"\x1bOC", b"Weight")
        self.key(b"\x1bOD", b"Run")
        self.key(b"\x1bOB", b"Weight")
        self.key(b"\x1bOF", b"Exit")
        self.key(b"\r", b"\x1b[?1049l")
        self.assertEqual(self.process.wait(timeout=5), 0)
        self.assertEqual(self.process.stderr.read(), b"")
        self.assertEqual(termios.tcgetattr(self.slave), self.before)

    def test_scrolled_log_keeps_anchor_when_new_event_arrives(self):
        self.read_frame(b"Event 79")
        self.key(b"\x1b[5~", b"68")
        self.key(b"\x1b[5~", b"64")
        self.process.send_signal(signal.SIGUSR1)
        frame = self.resize(60, 20, b"Event 62")
        self.assertNotIn(b"New event received", frame)
        frame = self.resize(10, 3, b"Event 62")
        self.assertNotIn(b"New event", frame)
        frame = self.resize(80, 24, b"Event 62")
        self.assertNotIn(b"New event received", frame)
        intermediate = self.key(b"\x1b[6~", b"70")
        self.assertNotIn(b"New event received", intermediate)
        intermediate = self.key(b"\x1b[6~", b"74")
        self.assertNotIn(b"New event received", intermediate)
        frame = self.key(b"\x1b[6~", b"New event received")
        self.assertIn(b"WARN", frame)
        self.key(b"\x1bOF", b"Exit")
        self.key(b"\r", b"\x1b[?1049l")
        self.assertEqual(self.process.wait(timeout=5), 0)
        self.assertEqual(termios.tcgetattr(self.slave), self.before)


if __name__ == "__main__":
    unittest.main()

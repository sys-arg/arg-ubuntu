import fcntl
import os
import pty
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


class ControllerPtyTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        build = tempfile.TemporaryDirectory(prefix="arg-controller-")
        cls.addClassCleanup(build.cleanup)
        cls.driver = os.path.join(build.name, "driver")
        libraries = subprocess.check_output(["pkg-config", "--libs", "ncursesw"], text=True)
        subprocess.run(
            shlex.split(os.environ.get("CC", "gcc"))
            + ["-std=c11", "-Wall", "-Wextra", "-Iinclude", "-o", cls.driver,
               "tests/pty_controller_driver.c",
               "-Wl,--wrap=reset_prog_mode,--wrap=wgetch,--wrap=wrefresh"]
            + TUI_OBJECTS
            + shlex.split(libraries),
            check=True,
        )

    def start(self, mode, driver=None):
        self.master, self.slave = pty.openpty()
        self.addCleanup(os.close, self.master)
        self.addCleanup(os.close, self.slave)
        self.before = termios.tcgetattr(self.slave)
        self.set_size(80, 24)
        read_end, self.commands = os.pipe()
        self.addCleanup(os.close, self.commands)
        env = dict(os.environ, TERM="xterm-256color", LC_ALL="C.UTF-8")
        for key in ("LINES", "COLUMNS"):
            env.pop(key, None)
        try:
            self.process = subprocess.Popen(
                [driver or self.driver, str(read_end), mode], stdin=self.slave, stdout=self.slave,
                stderr=subprocess.PIPE, pass_fds=(read_end,), env=env,
            )
        finally:
            os.close(read_end)
        self.addCleanup(self.process.stderr.close)
        self.addCleanup(self.finish)
        self.read_until(b"SELECT A FEATURE")

    def finish(self):
        if self.process.poll() is None:
            self.process.kill()
            self.process.wait(timeout=5)

    def set_size(self, columns, rows):
        fcntl.ioctl(self.slave, termios.TIOCSWINSZ, struct.pack("HHHH", rows, columns, 0, 0))

    def read_until(self, expected):
        data = bytearray()
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline and expected not in data:
            if select.select([self.master], [], [], 0.1)[0]:
                data.extend(os.read(self.master, 65536))
        self.assertIn(expected, data)
        return bytes(data)

    def drain(self):
        data = bytearray()
        while select.select([self.master], [], [], 0)[0]:
            data.extend(os.read(self.master, 65536))
        return bytes(data)

    def expect_exit(self, trace):
        self.assertEqual(self.process.wait(timeout=5), 0)
        self.assertEqual(self.process.stderr.read(), trace)
        self.assertEqual(termios.tcgetattr(self.slave), self.before)

    def test_revision_resize_and_exit_completion(self):
        self.start("normal")
        os.write(self.master, b"\x1bOF\r")
        self.read_until(b"Stop All and Exit")
        os.write(self.master, b"\x1b")
        self.read_until(b"ACTIVITY LOG")
        os.write(self.commands, b"p")
        self.read_until(b"Exit pending")
        self.set_size(60, 20)
        self.process.send_signal(signal.SIGWINCH)
        self.read_until(b"SELECT A FEATURE")
        self.assertIsNone(self.process.poll())
        os.write(self.commands, b"f")
        self.read_until(b"artially complete")  # curses can reuse the first 'p' in 'pending'
        self.assertIsNone(self.process.poll())
        os.write(self.commands, b"c")
        # Enter the still-responsive Help screen while waiting for permission to close.
        os.write(self.master, b"\x1bOF\x1bOA\r")
        self.read_until(b"How to launch managed programs")
        self.assertIsNone(self.process.poll())
        os.write(self.commands, b"x")
        self.expect_exit(b"released=0 restored=0 failed=0\n")

    def test_restore_resumes_at_new_terminal_size(self):
        self.start("normal")
        os.write(self.commands, b"h")
        self.read_until(b"\x1b[?1049l")
        self.assertEqual(termios.tcgetattr(self.slave), self.before)
        self.set_size(60, 20)
        self.process.send_signal(signal.SIGWINCH)
        os.write(self.commands, b"r")
        self.read_until(b"SELECT A FEATURE")
        os.write(self.commands, b"k")
        self.expect_exit(b"released=1 restored=1 failed=0\n")

    def test_restore_failure_never_resumes_input_or_render(self):
        self.start("fail")
        os.write(self.commands, b"h")
        self.read_until(b"\x1b[?1049l")
        self.drain()
        self.set_size(60, 20)
        self.process.send_signal(signal.SIGWINCH)
        os.write(self.master, b"q")
        os.write(self.commands, b"r")
        self.expect_exit(b"released=1 restored=0 failed=1\n")
        self.assertNotIn(b"\x1b[?1049h", self.drain())

    def test_exit_verification_failure_keeps_tui_for_retry(self):
        self.start("exit-verification", "tests/.build/test_controller")
        os.write(self.master, b"\x1bOF\r")
        self.read_until(b"Stop All and Exit")
        os.write(self.master, b"\x1bOB\r")
        frame = self.read_until(b"Cannot verify arg.slice ownership")
        self.assertNotIn(b"\x1b[?1049l", frame)
        self.assertIsNone(self.process.poll())

        self.set_size(60, 20)
        self.process.send_signal(signal.SIGWINCH)
        self.read_until(b"Cannot verify arg.slice ownership")
        os.write(self.master, b"\x1b")
        self.read_until(b"Close ARG safely")
        os.write(self.master, b"\x1bOF\x1bOA\r")
        self.read_until(b"How to launch managed programs")
        os.write(self.master, b"\x1b")
        self.read_until(b"Close ARG safely")

        os.write(self.commands, b"o")
        self.assertTrue(select.select([self.process.stderr], [], [], 5)[0])
        self.assertEqual(self.process.stderr.readline(), b"ownership restored\n")
        os.write(self.master, b"\x1bOF\r")
        self.read_until(b"Stop All and Exit")
        os.write(self.master, b"\x1bOH\x1bOB\r")
        self.expect_exit(b"")

    def test_input_and_resize_while_process_poll_is_blocked(self):
        self.start("process-poll", "tests/.build/test_controller")
        os.write(self.master, b"\r")
        self.read_until(b"SELECT A GROUP")
        os.write(self.master, b"\r")
        self.read_until(b"Installed / Ready")
        os.write(self.master, b"\r")
        self.read_until(b"Run request: Pending")
        stderr = self.process.stderr
        self.assertTrue(select.select([stderr], [], [], 5)[0])
        self.assertEqual(stderr.readline(), b"poll entered\n")

        self.set_size(60, 20)
        self.process.send_signal(signal.SIGWINCH)
        self.read_until(b"SELECT AN AGENT")
        os.write(self.master, b"\x1b")
        self.read_until(b"Launch a desktop application")
        os.write(self.master, b"\r")
        self.read_until(b"Codex CLI")
        self.assertIsNone(self.process.poll())

        self.set_size(80, 24)
        self.process.send_signal(signal.SIGWINCH)
        self.read_until(b"SELECT AN AGENT")
        os.write(self.commands, b"r")
        self.read_until(b"Succeeded")
        os.write(self.master, b"\x1b")
        self.read_until(b"Launch a desktop application")
        os.write(self.master, b"\x1b")
        self.read_until(b"Close ARG safely")
        os.write(self.master, b"\x1bOF\r")
        self.read_until(b"Stop All and Exit")
        os.write(self.master, b"\x1bOB\r")
        self.read_until(b"Exit pending")
        self.assertIsNone(self.process.poll())
        os.write(self.commands, b"e")
        self.expect_exit(b"")


if __name__ == "__main__":
    unittest.main()

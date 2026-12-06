import os
import pty
import select
import subprocess
import termios
import unittest


class CliTest(unittest.TestCase):
    def run_on_pty(self, *args):
        master, slave = pty.openpty()
        try:
            env = dict(os.environ, TERM="dumb", DBUS_SESSION_BUS_ADDRESS="invalid:")
            return subprocess.run(
                ["./arg", *args],
                stdin=slave,
                capture_output=True,
                env=env,
                timeout=5,
                check=False,
            )
        finally:
            os.close(slave)
            os.close(master)

    def test_help(self):
        result = self.run_on_pty("--help")
        self.assertEqual(result.returncode, 0)
        self.assertIn(b"Usage: arg", result.stdout)
        self.assertEqual(result.stderr, b"")

    def test_help_with_terminal_output(self):
        master, slave = pty.openpty()
        try:
            before = termios.tcgetattr(slave)
            result = subprocess.run(
                ["./arg", "--help"],
                stdin=slave,
                stdout=slave,
                stderr=subprocess.PIPE,
                timeout=5,
                check=False,
            )
            self.assertEqual(result.returncode, 0)
            self.assertEqual(result.stderr, b"")
            self.assertEqual(termios.tcgetattr(slave), before)
            self.assertTrue(select.select([master], [], [], 1)[0])
            self.assertIn(b"Usage: arg", os.read(master, 1024))
        finally:
            os.close(slave)
            os.close(master)

    def test_interactive_mode_requires_terminal_output(self):
        result = self.run_on_pty()
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(result.stdout, b"")
        self.assertIn(b"requires a terminal", result.stderr)

    def test_invalid_option(self):
        result = self.run_on_pty("--invalid")
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(result.stdout, b"")
        self.assertIn(b"invalid arguments", result.stderr)


if __name__ == "__main__":
    unittest.main()

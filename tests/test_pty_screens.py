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

UP, DOWN, RIGHT = b"\x1bOA", b"\x1bOB", b"\x1bOC"
HOME, END = b"\x1bOH", b"\x1bOF"
ENTER, ESC, PAGE_DOWN = b"\r", b"\x1b", b"\x1b[6~"


class ScreensPtyTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        build = tempfile.TemporaryDirectory(prefix="arg-screens-")
        cls.addClassCleanup(build.cleanup)
        cls.driver = os.path.join(build.name, "driver")
        options = subprocess.check_output(
            ["pkg-config", "--cflags", "--libs", "ncursesw"], text=True
        )
        subprocess.run(
            shlex.split(os.environ.get("CC", "gcc"))
            + ["-std=c11", "-Wall", "-Wextra", "-Iinclude", "-o", cls.driver,
               "tests/pty_screens_driver.c", "-Wl,--wrap=wrefresh,--wrap=wgetch"]
            + TUI_OBJECTS + shlex.split(options),
            check=True,
        )

    def start(self, initial="main"):
        self.master, self.slave = pty.openpty()
        self.addCleanup(os.close, self.master)
        self.addCleanup(os.close, self.slave)
        self.before = termios.tcgetattr(self.slave)
        self.size(80, 24)
        reader, self.commands = os.pipe()
        self.addCleanup(os.close, self.commands)
        env = dict(os.environ, TERM="xterm-256color", LC_ALL="C.UTF-8")
        for key in ("LINES", "COLUMNS"):
            env.pop(key, None)
        try:
            self.process = subprocess.Popen(
                [self.driver, str(reader), initial], stdin=self.slave, stdout=self.slave,
                stderr=subprocess.PIPE, pass_fds=(reader,), env=env,
            )
        finally:
            os.close(reader)
        self.addCleanup(self.process.stderr.close)
        self.addCleanup(self.finish)
        self.trace = self.process.stderr.fileno()
        self.buffer = bytearray()
        self.requests = []
        return self.frame("ARG / Setup" if initial == "setup" else "ARG / Main")

    def finish(self):
        if self.process.poll() is None:
            self.process.kill()
            self.process.wait(timeout=5)

    def size(self, columns, rows):
        fcntl.ioctl(self.slave, termios.TIOCSWINSZ,
                    struct.pack("HHHH", rows, columns, 0, 0))

    def resize(self, columns, rows, *expected):
        self.size(columns, rows)
        self.process.send_signal(signal.SIGWINCH)
        return self.frame(*expected, dimensions=(rows, columns))

    def receive(self, deadline):
        while b"\n" not in self.buffer:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                return None
            ready, _, _ = select.select([self.master, self.trace], [], [], remaining)
            if self.master in ready:
                os.read(self.master, 65536)
            if self.trace in ready:
                data = os.read(self.trace, 65536)
                if not data:
                    return None
                self.buffer.extend(data)
        end = self.buffer.index(b"\n")
        line = self.buffer[:end].decode("utf-8", errors="replace").rstrip()
        del self.buffer[:end + 1]
        return line

    def frame(self, *expected, dimensions=None, until_input_idle=False):
        deadline = time.monotonic() + 5
        last = ""
        while (line := self.receive(deadline)) is not None:
            if line.startswith("REQUEST "):
                self.requests.append(line.removeprefix("REQUEST "))
            elif line == "INPUT IDLE" and until_input_idle:
                return
            elif line.startswith("FRAME "):
                rows, columns = map(int, line.split()[1:])
                cells = [self.receive(deadline) for _ in range(rows)]
                self.assertNotIn(None, cells)
                self.assertEqual(self.receive(deadline), "END FRAME")
                last = "\n".join(cells)
                if (not until_input_idle and
                        (dimensions is None or dimensions == (rows, columns)) and
                        all(token in last for token in expected)):
                    return last
            elif line:
                self.fail(f"Unexpected fixture output: {line}")
        description = "idle input" if until_input_idle else f"{expected} at {dimensions}"
        self.fail(f"Expected {description}, got:\n{last}\nRequests: {self.requests}")

    def press(self, keys, *expected):
        os.write(self.master, keys)
        return self.frame(*expected)

    def publish(self, event, *expected):
        os.write(self.commands, event)
        return self.frame(*expected)

    def expect_exit(self, event=b"k"):
        os.write(self.commands, event)
        self.assertEqual(self.process.wait(timeout=5), 0)
        self.assertEqual(termios.tcgetattr(self.slave), self.before)

    def test_run_group_first_and_install_then_controller_resume(self):
        main = self.start()
        menu = [row[1:].split("  ")[0] for row in main.splitlines()[-6:]]
        self.assertEqual(menu, ["Run", "Weight", "Monitor", "Stop", "Help", "Exit"])
        run = self.press(ENTER, "ARG / Run", ">Agent", "|App")
        self.assertNotIn("Codex CLI", run)

        agent = self.press(ENTER, "ARG / Run / Agent", ">Codex CLI",
                           "Claude Code: Installed / Not ready", "xterm is required")
        self.assertNotIn("Google Chrome", agent)
        self.press(DOWN, ">Claude Code")
        self.press(ESC, "ARG / Run / Standard", ">Agent")
        self.press(ENTER, "ARG / Run / Agent", ">Claude Code")
        self.press(UP + ENTER, "ARG / Install and Run", ">Cancel", "Install Codex CLI")
        self.press(DOWN + ENTER, "ARG / Installation", "In progress (37%)", "Waiting for Ready")
        self.publish(b"v", "Installation complete", "Automatic Run: Succeeded")
        self.assertEqual(self.requests, ["one codex resume=1"])
        self.press(ESC, "ARG / Run / Agent", ">Codex CLI", "Codex CLI: Installed / Ready")
        self.press(ESC, "ARG / Run / Standard")
        app = self.press(DOWN + ENTER, "ARG / Run / App", ">Google Chrome", "Visual Studio Code")
        self.assertNotIn("Claude Code", app)
        self.press(ENTER, "Run request: Succeeded")
        self.assertEqual(self.requests, ["one codex resume=1", "run chrome"])
        self.expect_exit()

    def test_run_after_install_and_run_releases_reserved_request(self):
        self.start()
        self.press(ENTER + DOWN + ENTER, "ARG / Run / App", ">Google Chrome")
        self.press(ENTER, "Run request: Succeeded")
        self.assertEqual(self.requests, ["run chrome"])
        self.publish(b"h", "ARG / Run / App", "Run request: Succeeded")

        self.press(ESC, "ARG / Run / Standard", ">App")
        self.press(UP + ENTER + ENTER, "ARG / Install and Run", ">Cancel", "Install Codex CLI")
        self.press(DOWN + ENTER, "ARG / Installation", "Installation request: Accepted, awaiting status")
        expected = ["run chrome", "one codex resume=1"]
        self.assertEqual(self.requests, expected)

        self.press(ESC, "ARG / Run / Agent", ">Codex CLI")
        self.press(ESC, "ARG / Run / Standard", ">Agent")
        self.press(DOWN + ENTER, "ARG / Run / App", ">Google Chrome",
                   "Run request: Accepted, awaiting status")
        self.press(ENTER, "Request: Busy")
        self.assertEqual(self.requests, expected)

        self.publish(b"p", "Run request: Pending", "Automatic Run: Waiting for Ready")
        self.press(ENTER, "Request: Busy", "Run request: Pending")
        self.assertEqual(self.requests, expected)

        self.publish(b"v", "Run request: Succeeded", "Automatic Run: Succeeded")
        self.assertEqual(self.requests, expected)
        self.press(ENTER, "Run request: Succeeded")
        self.assertEqual(self.requests, [*expected, "run chrome"])
        self.expect_exit()

    def test_fixture_submit_enforces_install_and_run_contract(self):
        result = subprocess.run([self.driver, "check-contract"], capture_output=True, text=True,
                                timeout=5)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stderr.splitlines(), [
            "REQUEST run chrome", "REQUEST one codex resume=1", "REQUEST run chrome",
            "REQUEST run chrome", "REQUEST one vscode resume=1", "REQUEST run chrome",
        ])

    def test_vscode_install_and_run_leaves_codex_absent(self):
        self.start()
        self.press(ENTER + DOWN + ENTER, ">Google Chrome", "Visual Studio Code: Not installed")
        self.press(DOWN + ENTER, ">Cancel", "Install Visual Studio Code")
        self.press(DOWN + ENTER, "Visual Studio Code: In progress (37%)", "Automatic Run: Waiting for Ready")
        self.publish(b"v", "Installation complete", "Automatic Run: Succeeded")
        self.press(ESC, ">Visual Studio Code", "Visual Studio Code: Installed / Ready",
                   "Run request: Succeeded")
        self.press(ESC, "ARG / Run / Standard", ">App")
        self.press(UP + ENTER, "ARG / Run / Agent", "Codex CLI: Not installed")
        self.assertEqual(self.requests, ["one vscode resume=1"])
        self.expect_exit()

    def test_setup_install_all_approvals_retry_and_continue(self):
        self.start("setup")
        self.press(ENTER, "Installation in progress", "Codex CLI: In progress (37%)")
        self.publish(b"l", "License approval: Codex CLI", ">Decide Later", "/install/terms")
        self.press(DOWN, ">Approve")
        self.resize(40, 12, ">Approve")
        self.resize(80, 24, ">Approve", "License approval")
        self.press(ENTER, "ARG / Installation / Standard")
        self.publish(b"a", "System package approval", ">Decide Later")
        self.press(END + ENTER, "ARG / Installation / Standard")
        self.publish(b"i", "Installation partially complete", "Host authorization failed", "Retry")
        self.press(DOWN + ENTER, "Visual Studio Code: In progress", "Installation in progress")
        self.publish(b"f", "VS Code tar.gz fallback approval", ">Decide Later")
        self.press(DOWN + ENTER, "ARG / Installation / Standard")
        self.publish(b"v", "Installation complete")
        self.press(ESC, "ARG / Setup")
        self.press(HOME + DOWN + DOWN + ENTER, "ARG / Main", "Activity Log")
        self.assertEqual(self.requests, [
            "all", "approval 101 1 1", "approval 102 1 2", "retry 1 -> 2",
            "approval 103 2 1", "continue",
        ])
        self.expect_exit()

    def test_setup_select_and_individual_install(self):
        self.start("setup")
        self.press(DOWN + ENTER, "ARG / Select Programs", "[ ] xterm", "Required by Codex CLI")
        self.press(DOWN + DOWN + ENTER, ">[x] Codex CLI")
        self.press(DOWN + DOWN + ENTER, ">[x] xterm")
        self.press(HOME + ENTER, "Installation in progress")
        self.publish(b"v", "Installation complete")
        self.press(ESC + ENTER, "ARG / Select Programs", "[ ] Visual Studio Code")
        self.press(DOWN + DOWN + DOWN + ENTER, ">[x] Visual Studio Code")
        self.press(HOME + DOWN + ENTER, "Visual Studio Code: In progress")
        self.assertEqual(self.requests, ["selection codex xterm", "one vscode resume=0"])
        self.expect_exit()

    def test_old_approval_enter_cannot_trigger_retry(self):
        self.start("setup")
        self.press(ENTER, "Installation in progress")
        self.publish(b"l", ">Decide Later")
        self.press(ESC, "ARG / Installation", "Review Approval")
        self.press(DOWN, ">Review Approval")
        self.publish(b"j", ">Review Approval")
        # The fixture publishes Partial after reading the first Enter.
        # The second pair of keys was already queued for the old menu.
        self.press(ENTER + DOWN + ENTER, ">Back", "|Retry", "Installation partially complete")
        self.frame(until_input_idle=True)
        self.assertEqual(self.requests, ["all"])
        self.press(DOWN, ">Retry")
        self.assertEqual(self.requests, ["all"])
        self.press(ENTER, "Visual Studio Code: In progress")
        self.assertEqual(self.requests, ["all", "retry 1 -> 2"])
        self.expect_exit()

    def test_approval_enter_reveals_offscreen_choice_before_submitting(self):
        self.start("setup")
        self.press(ENTER, "Installation in progress")
        self.publish(b"l", ">Decide Later")
        self.resize(40, 6, ">Decide Later")
        self.press(DOWN, ">Approve")
        terms = self.press(PAGE_DOWN, "Review the official installation terms")
        self.assertNotIn(">Approve", terms)
        self.press(ENTER, ">Approve")
        self.assertEqual(self.requests, ["all"])
        self.press(ENTER, "ARG / Installation")
        self.assertEqual(self.requests, ["all", "approval 101 1 1"])
        self.expect_exit()

    def test_weight_custom_bounds_resize_and_policy_diagnostics(self):
        self.start()
        self.press(DOWN + ENTER, ">Weight to App", "Verification: Pending", "Agent applied: 100",
                   "App applied: 250", "Rollback reason: Unavailable", "Previous weight was unreadable")
        self.press(ENTER, "Weight request: Succeeded")
        self.press(DOWN, ">Weight to Agent")
        self.press(ENTER, ">Weight to Agent", "Weight request: Succeeded")
        self.press(DOWN, ">Balanced")
        self.press(ENTER, ">Balanced", "Weight request: Succeeded")
        self.press(DOWN + ENTER, "Draft: Agent 50% / App 50%")
        self.press(RIGHT, "Draft: Agent 51% / App 49%")
        for dimensions in [(10, 3), (40, 15), (30, 10), (80, 24)]:
            self.resize(*dimensions, "Draft:")
        self.press(ESC, "ARG / Weight / Standard", ">Custom", "Desired: Custom (Agent 250 / App 250)")
        self.press(ENTER, "Draft: Agent 50% / App 50%")
        self.press(RIGHT + ENTER, "ARG / Weight / Standard", "Weight request: Succeeded")
        self.assertEqual(self.requests, ["weight 1 0", "weight 2 0", "weight 0 0", "weight 3 51"])
        self.expect_exit()

    def test_monitor_updates_without_keys_or_log_and_preserves_unavailable(self):
        self.start()
        self.press(DOWN + DOWN + ENTER, ">All Groups", "|Agent Group", "|App Group")
        table = self.press(ENTER, "Observed CPU Share", "0 running / 2 monitored", "Warm-up",
                           "1 running / 1 monitored", "Idle / N/A")
        rows = [row for row in table.splitlines() if row.startswith(("|Agent", "|App"))]
        self.assertEqual(len(rows), 2)
        self.publish(b"m", "125.5%", "86.0%", "31.0 MiB")
        self.resize(60, 20, "CPU Usage: 125.5%", "Observed CPU Share: 86.0%", "Memory: 31.0 MiB")
        conflict = self.publish(b"u", "CPU Usage: Unavailable", "Memory: Unavailable")
        self.assertEqual(conflict.count("CPU Usage: Unavailable"), 2)
        agent = self.press(ESC + DOWN + ENTER, "ARG / Agent Group", "Agent: 0 running")
        self.assertNotIn("App: ", agent)
        app = self.press(ESC + DOWN + ENTER, "ARG / App Group", "App: 0 running")
        self.assertNotIn("Agent: ", app)
        self.assertEqual(self.requests, [])
        self.expect_exit()

    def test_stop_reorder_disappearance_availability_and_no_duplicate(self):
        self.start()
        self.press(DOWN * 3 + ENTER, "ARG / Stop", "Failed", "Cleanup Failed")
        self.press(ENTER, "ARG / Confirm Stop", ">Cancel", "0000000000000065")
        self.press(ENTER, "ARG / Stop / Standard")
        self.press(ENTER + DOWN, ">Stop Instance", "0000000000000065")
        self.publish(b"o", ">Stop Instance", "0000000000000065")
        self.resize(10, 3, ">Stop")
        self.resize(80, 24, ">Stop Instance", "0000000000000065")
        self.publish(b"g", ">Stop Instance", "0000000000000065")
        self.press(ENTER, "ARG / Stop / Standard", ">Back")
        self.press(ENTER, "ARG / Main", ">Stop")
        self.assertEqual(self.requests, [])
        self.press(ENTER + HOME + ENTER + DOWN, ">Stop Instance", "00000000000000ca")
        self.publish(b"d", ">Stop Unavailable", "Codex CLI: Unknown")
        self.press(ENTER, "Request: Unavailable")
        self.assertEqual(self.requests, [])
        self.expect_exit()

    def test_stop_acceptance_waits_for_actual_termination(self):
        self.start()
        self.press(DOWN * 3 + ENTER, "ARG / Stop")
        self.press(DOWN + ENTER + DOWN, ">Stop Instance", "00000000000000ca")
        self.publish(b"o", ">Stop Instance", "00000000000000ca")
        self.press(ENTER, "Stop request: Pending", "Cleanup Failed")
        self.press(ENTER, "Request: Unavailable", "Stop request: Pending", "Cleanup Failed")
        self.assertEqual(self.requests, ["stop 202"])
        self.publish(b"t", "Stop request: Succeeded", "0000000000000065")
        self.assertEqual(self.requests, ["stop 202"])
        self.expect_exit()

    def test_help_scroll_exit_cancel_and_partial_retry(self):
        self.start()
        self.press(END + UP + ENTER, "ARG / Help", "Keys and Activity Log")
        self.press(DOWN * 5 + ENTER, "ARG / Help / Topic", "host terminal handles authentication")
        self.resize(20, 6, "ARG / Help")
        scrolled = self.press(PAGE_DOWN, "programs")
        self.resize(10, 3, "ARG / Help")
        self.assertEqual(self.resize(20, 6, "programs"), scrolled)
        self.resize(80, 24, "ARG / Help / Topic", "|Setup can install all eligible targets")
        self.press(ESC, ">Installation", "Keys and Activity Log")
        self.press(ESC + END + ENTER, "ARG / Exit", "Keep Programs", "Stop All and Exit", "Cancel")
        self.press(END + ENTER, "ARG / Main")
        self.assertEqual(self.requests, [])
        self.press(ENTER + HOME + DOWN + ENTER, "Exit request: Pending")
        self.publish(b"e", "Exit request: Partially complete", "One scope is still running",
                     "Scope stop failed")
        self.assertIsNone(self.process.poll())
        self.press(ENTER, "Exit request: Pending")
        self.publish(b"c", "Waiting for terminal cleanup")
        self.assertIsNone(self.process.poll())
        self.assertEqual(self.requests, ["exit 2", "exit 2"])
        self.expect_exit(b"x")

    def test_keep_programs_waits_for_controller(self):
        self.start()
        self.press(END + ENTER + ENTER, "Exit request: Pending")
        self.assertIsNone(self.process.poll())
        self.assertEqual(self.requests, ["exit 1"])
        self.expect_exit()

    def test_return_to_main_while_stop_all_continues(self):
        self.start()
        pending = self.press(END + ENTER + DOWN + ENTER, "Exit request: Pending",
                             ">Return to Main (Stop All continues)",
                             "Stop All continues if you return to Main.")
        self.assertNotIn("Cancel", pending)
        self.press(ENTER, "ARG / Main", "Exit pending (Stop All continues)")
        self.assertEqual(self.requests, ["exit 2"])
        self.publish(b"x", "ARG / Main", "Exit pending (Stop All continues)")
        self.publish(b"s", "ARG / Main", "Exit pending (Stop All continues)")
        self.assertIsNone(self.process.poll())
        self.assertEqual(self.requests, ["exit 2"])
        self.expect_exit(b"c")


if __name__ == "__main__":
    unittest.main()

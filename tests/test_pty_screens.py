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
LEFT = b"\x1bOD"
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
        self.size(80, 30)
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
        return self.frame("INITIAL SETUP" if initial == "setup" else "SELECT A FEATURE")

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
                gauges = []
                line = self.receive(deadline)
                while line and line.startswith("GAUGE "):
                    gauges.append(tuple(map(int, line.split()[1:])))
                    line = self.receive(deadline)
                self.assertEqual(line, "END FRAME")
                last = "\n".join(cells)
                if (not until_input_idle and
                        (dimensions is None or dimensions == (rows, columns)) and
                        all(token in last for token in expected)):
                    self.gauges = gauges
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

    def test_demo_header_and_bottom_menu_reflow(self):
        self.start()
        full = self.resize(104, 34, "SELECT A FEATURE").splitlines()
        self.assertEqual(full[0], "  ARG")
        self.assertEqual(full[1], "  Agent Resource Governor")
        self.assertIn("Custom (Pending) | Active Programs: 2", full[3])
        self.assertEqual(full[4], "  Agent 50% / App 50%")
        self.assertRegex(full[5], r"^  \[=+\|=+\]$")
        self.assertEqual(full[8], "  ACTIVITY LOG")
        self.assertEqual(full[26], "  SELECT A FEATURE")
        self.assertEqual(full[27].index("Launch an agent"), 28)

        compact = self.resize(48, 15, "SELECT A FEATURE").splitlines()
        self.assertEqual(compact[2], "  Agent 50% / App 50%")
        self.assertEqual(compact[5], "  ACTIVITY LOG")
        self.assertEqual(compact[8], "  SELECT A FEATURE")
        self.assertEqual(compact[9], "  > Run")
        self.assertEqual(compact[10], "     Launch an agent or application")
        self.assertEqual(compact[13], "  Down for more items")
        self.press(END, "[Up for more]", "> Exit")
        self.resize(104, 34, "> Exit")
        self.assertEqual(self.requests, [])
        self.expect_exit()

    def test_run_group_first_and_install_then_controller_resume(self):
        main = self.start()
        menu = [row.lstrip(" >").split("  ")[0] for row in main.splitlines()[-7:-1]]
        self.assertEqual(menu, ["Run", "Weight", "Monitor", "Stop", "Help", "Exit"])
        run = self.press(ENTER, "SELECT A GROUP", "> Agent", "  App")
        self.assertNotIn("Codex CLI", run)

        agent = self.press(ENTER, "SELECT AN AGENT", "> Codex CLI",
                           "Claude Code: Installed / Not ready", "xterm is required")
        self.assertNotIn("Google Chrome", agent)
        self.press(DOWN, "> Claude Code")
        self.press(ESC, "SELECT A GROUP", "> Agent")
        self.press(ENTER, "SELECT AN AGENT", "> Claude Code")
        self.press(UP + ENTER, "INSTALL REQUIRED PROGRAMS", "> Cancel", "Install Codex CLI")
        self.press(DOWN + ENTER, "INSTALLATION", "In progress (37%)", "Waiting for Ready")
        self.publish(b"v", "Installation complete", "Automatic Run: Succeeded")
        self.assertEqual(self.requests, ["one codex resume=1"])
        self.press(ESC, "SELECT AN AGENT", "> Codex CLI", "Codex CLI: Installed / Ready")
        self.press(ESC, "SELECT A GROUP")
        app = self.press(DOWN + ENTER, "SELECT AN APPLICATION", "> Google Chrome", "Visual Studio Code")
        self.assertNotIn("Claude Code", app)
        self.press(ENTER, "Run request: Succeeded")
        self.assertEqual(self.requests, ["one codex resume=1", "run chrome"])
        self.expect_exit()

    def test_missing_programs_offer_manual_setup_without_sending_install_requests(self):
        self.start("manual-setup")
        self.press(ENTER + ENTER, "SELECT AN AGENT", "Codex CLI: Not installed")
        codex = self.press(ENTER, "MANUAL SETUP REQUIRED", "Codex CLI is not installed.",
                           "https://learn.chatgpt.com/docs/codex/cli",
                           "https://github.com/sys-arg/arg-ubuntu#readme", "> Back")
        self.assertNotIn("Install and Run", codex)
        self.resize(48, 20, "MANUAL SETUP REQUIRED", "> Back")
        self.resize(80, 30, "MANUAL SETUP REQUIRED", "> Back")
        self.press(DOWN + ENTER, "SELECT AN AGENT", "> Codex CLI")
        self.press(DOWN + ENTER, "MANUAL SETUP REQUIRED", "Claude Code is not installed.",
                   "Run is unsupported", "> Back")
        self.press(ESC, "SELECT AN AGENT", "> Claude Code")
        self.press(ESC + DOWN + ENTER, "SELECT AN APPLICATION", "> Google Chrome")
        chrome = self.press(ENTER, "MANUAL SETUP REQUIRED", "Google Chrome is not installed.",
                            "https://www.google.com/chrome/", "README.md")
        self.assertNotIn("Install and Run", chrome)
        self.press(ESC, "SELECT AN APPLICATION", "> Google Chrome")
        self.press(DOWN + ENTER, "MANUAL SETUP REQUIRED", "Visual Studio Code is not installed.",
                   "Run is unsupported", "> Back")
        self.press(ENTER, "SELECT AN APPLICATION", "> Visual Studio Code")
        self.assertEqual(self.requests, [])
        self.publish(b"b", "Google Chrome: Installed / Ready")
        self.press(UP + ENTER, "Run request: Succeeded")
        self.assertEqual(self.requests, ["run chrome"])
        self.expect_exit()

    def test_run_diagnostics_preserve_presence_and_explain_gui(self):
        self.start("run-diagnostics")
        self.press(ENTER + ENTER, "SELECT AN AGENT", "Codex CLI: Installed / Not ready",
                   "Detected executable: /fixture/codex", "DISPLAY is unset", "GUI terminal",
                   "Installation unknown", "Run unsupported")
        self.press(ENTER, "Request: Unavailable")
        self.assertEqual(self.requests, [])
        self.resize(48, 20, "SELECT AN AGENT", "> Codex CLI")
        self.resize(100, 36, "Detected executable: /fixture/codex", "GUI terminal")
        self.press(ESC + DOWN + ENTER, "SELECT AN APPLICATION", "MVP Run supports",
                   "Visual Studio Code: Not installed (Run unsupported)")
        self.press(ENTER, "Run request: Succeeded")
        self.assertEqual(self.requests, ["run chrome"])
        self.expect_exit()

    def test_run_after_install_and_run_releases_reserved_request(self):
        self.start()
        self.press(ENTER + DOWN + ENTER, "SELECT AN APPLICATION", "> Google Chrome")
        self.press(ENTER, "Run request: Succeeded")
        self.assertEqual(self.requests, ["run chrome"])
        self.publish(b"h", "SELECT AN APPLICATION", "Run request: Succeeded")

        self.press(ESC, "SELECT A GROUP", "> App")
        self.press(UP + ENTER + ENTER, "INSTALL REQUIRED PROGRAMS", "> Cancel", "Install Codex CLI")
        self.press(DOWN + ENTER, "INSTALLATION", "Installation request: Accepted, awaiting status")
        expected = ["run chrome", "one codex resume=1"]
        self.assertEqual(self.requests, expected)

        self.press(ESC, "SELECT AN AGENT", "> Codex CLI")
        self.press(ESC, "SELECT A GROUP", "> Agent")
        self.press(DOWN + ENTER, "SELECT AN APPLICATION", "> Google Chrome",
                   "Run request: Accepted, awaiting status")
        self.press(ENTER, "Request: Busy. Request not accepted. Try again shortly.")
        self.assertEqual(self.requests, expected)

        self.publish(b"p", "Run request: Pending", "Automatic Run: Waiting for Ready")
        self.press(ENTER, "Request: Busy", "Last accepted - Run request: Pending")
        self.assertEqual(self.requests, expected)

        self.publish(b"v", "Last accepted - Run request: Succeeded", "Automatic Run: Succeeded")
        self.assertEqual(self.requests, expected)
        retry = self.press(ENTER, "Run request: Succeeded")
        self.assertNotIn("Request: Busy", retry)
        self.assertNotIn("Last accepted", retry)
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
        self.press(ENTER + DOWN + ENTER, "> Google Chrome", "Visual Studio Code: Not installed")
        self.press(DOWN + ENTER, "> Cancel", "Install Visual Studio Code")
        self.press(DOWN + ENTER, "Visual Studio Code: In progress (37%)", "Automatic Run: Waiting for Ready")
        self.publish(b"v", "Installation complete", "Automatic Run: Succeeded")
        self.press(ESC, "> Visual Studio Code", "Visual Studio Code: Installed / Ready",
                   "Run request: Succeeded")
        self.press(ESC, "SELECT A GROUP", "> App")
        self.press(UP + ENTER, "SELECT AN AGENT", "Codex CLI: Not installed")
        self.assertEqual(self.requests, ["one vscode resume=1"])
        self.expect_exit()

    def test_setup_install_all_approvals_retry_and_continue(self):
        self.start("setup")
        self.press(ENTER, "Installation in progress", "Codex CLI: In progress (37%)")
        self.publish(b"l", "License approval: Codex CLI", "> Decide Later", "/install/terms")
        self.press(DOWN, "> Approve")
        self.resize(40, 12, "> Approve")
        self.resize(80, 24, "> Approve", "License approval")
        self.press(ENTER, "  INSTALLATION\n")
        self.publish(b"a", "System package approval", "> Decide Later")
        self.press(END, "> Decline")
        self.press(ENTER, "  INSTALLATION\n")
        self.publish(b"i", "Installation partially complete", "Host authorization failed", "Retry")
        self.press(DOWN + ENTER, "Visual Studio Code: In progress", "Installation in progress")
        self.publish(b"f", "VS Code tar.gz fallback approval", "> Decide Later")
        self.press(DOWN + ENTER, "  INSTALLATION\n")
        self.publish(b"v", "Installation complete")
        self.press(ESC, "INITIAL SETUP")
        self.press(HOME + DOWN + DOWN + ENTER, "SELECT A FEATURE", "ACTIVITY LOG")
        self.assertEqual(self.requests, [
            "all", "approval 101 1 1", "approval 102 1 2", "retry 1 -> 2",
            "approval 103 2 1", "continue",
        ])
        self.expect_exit()

    def test_setup_select_and_individual_install(self):
        self.start("setup")
        self.press(DOWN + ENTER, "CHOOSE PROGRAMS", "[ ] xterm", "Required by Codex CLI")
        self.press(DOWN + DOWN + ENTER, "> [x] Codex CLI")
        self.press(DOWN + DOWN + ENTER, "> [x] xterm")
        self.press(HOME + ENTER, "Installation in progress")
        self.publish(b"v", "Installation complete")
        self.press(ESC + ENTER, "CHOOSE PROGRAMS", "[ ] Visual Studio Code")
        self.press(DOWN + DOWN + DOWN + ENTER, "> [x] Visual Studio Code")
        self.press(HOME + DOWN + ENTER, "Visual Studio Code: In progress")
        self.assertEqual(self.requests, ["selection codex xterm", "one vscode resume=0"])
        self.expect_exit()

    def test_old_approval_enter_cannot_trigger_retry(self):
        self.start("setup")
        self.press(ENTER, "Installation in progress")
        self.publish(b"l", "> Decide Later")
        self.press(ESC, "INSTALLATION", "Review Approval")
        self.press(DOWN, "> Review Approval")
        self.publish(b"j", "> Review Approval")
        # The fixture publishes Partial after reading the first Enter.
        # The second pair of keys was already queued for the old menu.
        self.press(ENTER + DOWN + ENTER, "> Back", "  Retry", "Installation partially complete")
        self.frame(until_input_idle=True)
        self.assertEqual(self.requests, ["all"])
        self.press(DOWN, "> Retry")
        self.assertEqual(self.requests, ["all"])
        self.press(ENTER, "Visual Studio Code: In progress")
        self.assertEqual(self.requests, ["all", "retry 1 -> 2"])
        self.expect_exit()

    def test_approval_enter_reveals_offscreen_choice_before_submitting(self):
        self.start("setup")
        self.press(ENTER, "Installation in progress")
        self.publish(b"l", "> Decide Later")
        self.resize(40, 6, "> Decide Later")
        self.press(DOWN, "> Approve")
        terms = self.press(PAGE_DOWN, "Review the official installation terms")
        self.assertNotIn("> Approve", terms)
        self.press(ENTER, "> Approve")
        self.assertEqual(self.requests, ["all"])
        self.press(ENTER, "INSTALLATION\n")
        self.assertEqual(self.requests, ["all", "approval 101 1 1"])
        self.expect_exit()

    def test_weight_custom_bounds_resize_and_policy_diagnostics(self):
        self.start()
        self.press(DOWN + ENTER, "> Weight to App", "Verification: Pending", "Agent applied: 100",
                   "App applied: 250", "Rollback reason: Unavailable", "Previous weight was unreadable")
        self.press(ENTER, "Weight request: Succeeded")
        self.press(DOWN, "> Weight to Agent")
        self.press(ENTER, "> Weight to Agent", "Weight request: Succeeded")
        self.press(DOWN, "> Balanced")
        self.press(ENTER, "> Balanced", "Weight request: Succeeded")
        self.press(DOWN + ENTER, "Draft: Agent 50% / App 50%", "> Apply")
        self.press(RIGHT, "Draft: Agent 51% / App 49%", "> Apply")
        self.resize(10, 3, "> Apply")
        for dimensions in [(40, 15), (30, 10), (80, 24)]:
            self.resize(*dimensions, "Draft: Agent 51% / App 49%", "> Apply")
        self.press(ESC, "CPU WEIGHT", "> Custom", "Desired: Custom (Agent 250 / App 250)")
        self.press(ENTER, "Draft: Agent 50% / App 50%", "> Apply")
        self.press(RIGHT + ENTER, "> Custom", "Weight request: Succeeded")
        self.assertEqual(self.requests, ["weight 1 0", "weight 2 0", "weight 0 0", "weight 3 51"])
        self.expect_exit()

    def assert_custom_gauge(self, frame, percent, row, choice):
        lines = frame.splitlines()
        ratio = f"Agent {percent}% / App {100 - percent}%"
        self.assertEqual(lines[row - 1].strip(), ratio)
        self.assertEqual(len(self.gauges), 1)
        self.assertEqual(self.gauges[0], (row, 2, 105))
        bar = lines[row].strip()
        self.assertRegex(bar, r"^\[=*\|=*\]$")
        self.assertEqual(bar.index("|"), 1 + (len(bar) - 3) * percent // 100)
        self.assertIn(f"> {choice}", frame)
        self.assertEqual(self.requests, [])
        return bar

    def test_custom_header_gauge_and_confirmation_keys(self):
        self.start()
        self.press(DOWN + ENTER, "> Weight to App")
        full = self.press(DOWN * 3 + ENTER, "> Apply", "Draft: Agent 50%")
        initial = self.assert_custom_gauge(full, 50, 5, "Apply")
        self.assertIn("Left/Right: Adjust | Up/Down: Select | Enter: Confirm | Esc: Cancel", full)
        self.assertIn("Desired: Custom (Agent 250 / App 250)", full)
        self.assertIn("Verification: Pending", full)
        self.assertIn("Agent applied: 100", full)
        self.assertIn("App applied: 250", full)

        right = self.press(RIGHT * 3, "Draft: Agent 53%", "> Apply")
        edited = self.assert_custom_gauge(right, 53, 5, "Apply")
        self.assertNotEqual(edited, initial)
        down = self.press(DOWN, "> Cancel")
        self.assertEqual(self.assert_custom_gauge(down, 53, 5, "Cancel"), edited)
        self.assertIn("Desired: Custom (Agent 250 / App 250)", down)
        self.assertIn("Agent applied: 100", down)
        self.assertIn("App applied: 250", down)

        self.resize(10, 3, "> Cancel")
        compact = self.resize(48, 15, "> Cancel", "Agent 53% / App 47%")
        self.assert_custom_gauge(compact, 53, 3, "Cancel")
        short = self.resize(30, 10, "> Cancel", "Agent 53% / App 47%")
        self.assert_custom_gauge(short, 53, 2, "Cancel")
        self.resize(48, 15, "> Cancel", "Agent 53% / App 47%")
        left = self.press(LEFT * 3, "Agent 50% / App 50%", "> Cancel")
        self.assert_custom_gauge(left, 50, 3, "Cancel")
        up = self.press(UP, "> Apply")
        self.assert_custom_gauge(up, 50, 3, "Apply")
        self.assert_custom_gauge(self.press(END, "> Apply"), 50, 3, "Apply")
        self.press(DOWN + RIGHT, "> Cancel", "Agent 51% / App 49%")
        cancelled = self.press(ENTER, "> Custom", "Agent 50% / App 50%")
        self.assertNotIn("CUSTOM CPU WEIGHT", cancelled)
        self.assertEqual(self.requests, [])

        self.resize(80, 30, "> Custom")
        self.press(ENTER + RIGHT + DOWN, "> Cancel", "Draft: Agent 51%")
        self.press(ESC, "> Custom", "Agent 50% / App 50%")
        self.assertEqual(self.requests, [])
        self.press(ENTER, "Draft: Agent 50%", "> Apply")
        home_ignored = self.press(DOWN + HOME + LEFT, "> Cancel", "Draft: Agent 49%")
        self.assert_custom_gauge(home_ignored, 49, 5, "Cancel")
        self.press(UP, "> Apply")
        self.press(ENTER, "> Custom", "Weight request: Succeeded")
        self.assertEqual(self.requests, ["weight 3 49"])
        self.expect_exit()

    def test_monitor_updates_without_keys_or_log_and_preserves_unavailable(self):
        self.start()
        self.press(DOWN + DOWN + ENTER, "> All Groups", "  Agent Group", "  App Group")
        table = self.press(ENTER, "Observed CPU Share", "0 running / 2 monitored", "Warm-up",
                           "1 running / 1 monitored", "Idle / N/A")
        rows = [row for row in table.splitlines() if row.lstrip().startswith(("Agent ", "App ")) and "monitored" in row]
        self.assertEqual(len(rows), 2)
        self.publish(b"m", "125.5%", "86.0%", "31.0 MiB", "Before", "55.0%", "45.0%",
                     "After", "22.0%", "78.0%", "100/400")
        self.resize(80, 24, "Before", "After", "22.0%", "78.0%")
        self.resize(60, 20, "CPU Usage: 125.5%", "Observed CPU Share: Agent 86.0%", "Active Memory: 31.0 MiB")
        conflict = self.publish(b"u", "CPU Usage: Unavailable", "Active Memory: Unavailable")
        self.assertEqual(conflict.count("CPU Usage: Unavailable"), 2)
        agent = self.press(ESC + DOWN + ENTER, "AGENT GROUP MONITOR", "Agent | 0 running")
        self.assertNotIn("App | ", agent)
        app = self.press(ESC + DOWN + ENTER, "APP GROUP MONITOR", "App | 0 running")
        self.assertNotIn("Agent | ", app)
        self.assertEqual(self.requests, [])
        self.expect_exit()

    def test_stop_reorder_disappearance_availability_and_no_duplicate(self):
        self.start()
        self.press(DOWN * 3 + ENTER, "STOP A RUNNING PROGRAM", "Failed", "Cleanup Failed")
        self.press(ENTER, "CONFIRM STOP", "> Cancel", "0000000000000065")
        self.press(ENTER, "STOP A RUNNING PROGRAM")
        self.press(ENTER + DOWN, "> Stop Instance", "0000000000000065")
        self.publish(b"o", "> Stop Instance", "0000000000000065")
        self.resize(10, 3, "> Stop")
        self.resize(80, 24, "> Stop Instance", "0000000000000065")
        self.publish(b"g", "> Stop Instance", "0000000000000065")
        self.press(ENTER, "STOP A RUNNING PROGRAM", "> Back")
        self.press(ENTER, "SELECT A FEATURE", "> Stop")
        self.assertEqual(self.requests, [])
        self.press(ENTER + HOME + ENTER + DOWN, "> Stop Instance", "00000000000000ca")
        self.publish(b"d", "> Stop Unavailable", "Codex CLI: Unknown")
        self.press(ENTER, "Request: Unavailable")
        self.assertEqual(self.requests, [])
        self.expect_exit()

    def test_stop_acceptance_waits_for_actual_termination(self):
        self.start()
        self.press(DOWN * 3 + ENTER, "STOP A RUNNING PROGRAM")
        self.press(DOWN + ENTER + DOWN, "> Stop Instance", "00000000000000ca")
        self.publish(b"o", "> Stop Instance", "00000000000000ca")
        self.press(ENTER, "Stop request: Pending", "Cleanup Failed")
        self.press(ENTER, "Request: Unavailable", "Stop request: Pending", "Cleanup Failed")
        self.assertEqual(self.requests, ["stop 202"])
        complete = self.publish(b"t", "Stop request: Succeeded", "> Back", "Codex CLI #1")
        self.assertNotIn("Codex CLI #2", complete)
        self.press(UP, "Execution ID: 00000000000000000000000000000065")
        self.assertEqual(self.requests, ["stop 202"])
        self.expect_exit()

    def test_help_scroll_exit_cancel_and_partial_retry(self):
        self.start()
        self.press(END + UP + ENTER, "HELP", "Keyboard and Display")
        self.press(DOWN * 5 + ENTER, "Installation and Setup", "official installation links")
        self.resize(20, 6, "ARG / HELP")
        scrolled = self.press(PAGE_DOWN, "Install Codex CLI")
        self.resize(10, 3, "ARG / HELP")
        self.assertEqual(self.resize(20, 6, "Install Codex CLI"), scrolled)
        self.resize(80, 24, "Return to help topics", "xterm", "and X11.")
        self.press(ESC, "> Installation", "Keyboard and Display")
        self.press(ESC + END + ENTER, "EXIT ARG", "Keep Programs", "Stop All and Exit", "> Cancel")
        self.press(ENTER, "SELECT A FEATURE")
        self.assertEqual(self.requests, [])
        self.press(ENTER + HOME + DOWN + ENTER, "Exit request: Pending")
        partial = self.publish(b"e", "Exit request: Partially complete", "One scope is still running",
                               "Codex CLI: Lifecycle Stop (result 5, errno 110)",
                               "Current instance status", "Scope stop failed")
        self.assertLess(partial.index("errno 110"), partial.index("Current instance status"))
        self.assertIsNone(self.process.poll())
        self.press(ENTER, "Exit request: Pending")
        self.publish(b"c", "Waiting for terminal cleanup")
        self.assertIsNone(self.process.poll())
        self.assertEqual(self.requests, ["exit 2", "exit 2"])
        self.expect_exit(b"x")

    def test_keep_programs_waits_for_controller(self):
        self.start()
        self.press(END + ENTER + HOME + ENTER, "Exit request: Pending")
        self.assertIsNone(self.process.poll())
        self.assertEqual(self.requests, ["exit 1"])
        self.expect_exit()

    def test_return_to_main_while_stop_all_continues(self):
        self.start()
        pending = self.press(END + ENTER + UP + ENTER, "Exit request: Pending",
                             "> Return to Main",
                             "Stop All continues if you return to Main.")
        self.assertNotIn("Cancel", pending)
        self.press(ENTER, "SELECT A FEATURE", "Exit pending (Stop All continues)")
        self.assertEqual(self.requests, ["exit 2"])
        self.publish(b"x", "SELECT A FEATURE", "Exit pending (Stop All continues)")
        self.publish(b"s", "SELECT A FEATURE", "Exit pending (Stop All continues)")
        self.assertIsNone(self.process.poll())
        self.assertEqual(self.requests, ["exit 2"])
        self.expect_exit(b"c")


if __name__ == "__main__":
    unittest.main()

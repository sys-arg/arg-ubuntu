"""Regression cases for the #23 preflight and read-only evidence collector."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile


HERE = Path(__file__).resolve().parent
ENVIRONMENT = HERE / "check_environment.sh"
COLLECT = HERE / "collect_evidence.sh"


def expect(label, command, env, code, *evidence, stdout=subprocess.PIPE):
    result = subprocess.run(command, env=env, text=True, stdout=stdout,
                            stderr=subprocess.PIPE, timeout=20, check=False)
    output = (result.stdout or "") + result.stderr
    if result.returncode != code or any(item not in output for item in evidence):
        raise AssertionError(f"{label}: expected exit {code} and {evidence!r}, "
                             f"got exit {result.returncode}\n{output}")
    print(f"{label}: exit {code}")
    return result.stdout or ""


def executable(path, source):
    path.write_text(source)
    path.chmod(0o700)


def override(directory, env):
    return {**env, "PATH": f"{directory}:{env['PATH']}"}


def mock_cgroups(root, env):
    mount = root / "mock cgroup"
    bin_dir = root / "mock-bin"
    bin_dir.mkdir()
    scope = "demo-agent.scope"
    parent = Path("test-user/arg.slice")
    agent = parent / "arg-agent.slice"
    app = parent / "arg-app.slice"
    for group, weight in ((parent, None), (agent, 100), (app, 400), (agent / scope, None)):
        group_path = mount / group
        group_path.mkdir(parents=True)
        for name, value in (("cpu.stat", "usage_usec 3000\n"),
                            ("memory.current", "4096\n"),
                            ("cgroup.events", "populated 0\n"), ("cgroup.procs", "")):
            (group_path / name).write_text(value)
        if weight is not None:
            (group_path / "cpu.weight").write_text(f"{weight}\n")

    executable(bin_dir / "findmnt", """#!/usr/bin/python3
import os
print('/ ' + os.environ['MOCK_MOUNT'].replace(' ', chr(92) + 'x20'))
""")
    executable(bin_dir / "stat", "#!/bin/bash\nprintf 'cgroup2fs\\n'\n")
    executable(bin_dir / "systemctl", """#!/usr/bin/python3
import sys
if 'list-units' in sys.argv:
    for unit in ('arg.slice', 'arg-agent.slice', 'arg-app.slice'):
        print(unit, 'loaded active active')
else:
    unit = sys.argv[-1]
    if unit in ('missing.scope', 'partial.scope', 'incomplete.scope', 'wrong-id.scope', 'invalid-state.scope'):
        reported_id = 'other.scope' if unit == 'wrong-id.scope' else unit
        print(f'Id={reported_id}\\nLoadState=not-found')
        if unit == 'partial.scope':
            sys.exit(5)
        if unit == 'invalid-state.scope':
            print('ActiveState=active\\nSubState=running')
        elif unit != 'incomplete.scope':
            print('ActiveState=inactive\\nSubState=dead')
        sys.exit(0)
    group = '/test-user/arg.slice'
    slice_name = 'arg-agent.slice'
    if unit in ('arg-agent.slice', 'arg-app.slice'):
        group += '/' + unit
    elif unit == 'demo-agent.scope':
        group += '/' + slice_name + '/' + unit
    elif unit == 'invalid.scope':
        group += '/arg-agent.slice/../invalid.scope'
    elif unit == 'foreign.scope':
        group = '/test-user/app.slice/foreign.scope'
        slice_name = 'app.slice'
    print(f'Id={unit}\\nLoadState=loaded\\nActiveState=active\\nSubState=running')
    print(f'ControlGroup={group}\\nSlice={slice_name}')
""")
    fixture = {**override(bin_dir, env), "MOCK_MOUNT": str(mount)}
    expect("mock slices and scope", [COLLECT, "--unit", scope], fixture, 0,
           "cpu.weight:\n100", "cpu.weight:\n400", "cpu.stat:\nusage_usec 3000",
           "memory.current:\n4096", "cgroup.events:\npopulated 0", "cgroup.procs:\n<empty>",
           "Unit=demo-agent.scope")
    absent = "Unit not found; no cgroup data available"
    expect("confirmed missing Unit", [COLLECT, "--unit", "missing.scope"], fixture, 1,
           "LoadState=not-found ActiveState=inactive SubState=dead (systemctl exit=0)", absent)
    report = expect("partial Unit response followed by another Unit", [COLLECT, "--unit", "partial.scope",
                    "--unit", scope], fixture, 1,
                    "LoadState=not-found ActiveState=<unavailable> SubState=<unavailable> (systemctl exit=5)",
                    "systemctl show failed; Unit properties could not be confirmed")
    assert absent not in report, report
    _, separator, remaining = report[report.index("systemctl show failed"):].partition(f"Unit={scope}\n")
    assert separator and "cpu.stat:\nusage_usec 3000" in remaining.partition("\nUnit=")[0], report
    for unit in ("incomplete.scope", "wrong-id.scope", "invalid-state.scope"):
        report = expect(f"invalid Unit properties for {unit}", [COLLECT, "--unit", unit], fixture, 1,
                        "systemctl exit=0", "UNAVAILABLE: Unit properties could not be confirmed")
        assert absent not in report, report

    (mount / app / "memory.current").unlink()
    expect("mock path and counter errors", [COLLECT, "--unit", "invalid.scope",
           "--unit", "foreign.scope", "--unit", scope], fixture, 1,
           "invalid ControlGroup path", "outside the expected ARG group hierarchy",
           "memory.current unreadable", "Unit=demo-agent.scope", "cpu.stat:\nusage_usec 3000")

    executable(bin_dir / "date", "#!/bin/bash\nexit 7\n")
    expect("date failure with continued collection", [COLLECT, "--unit", scope], fixture, 1,
           "date could not report EvidenceUTC", "date could not report ReadUTC",
           "Unit=demo-agent.scope", "usage_usec 3000")
    (bin_dir / "date").unlink()
    executable(bin_dir / "stat", "#!/bin/bash\nprintf 'cgroup2fs\\n'\nexit 7\n")
    expect("partially successful stat", [COLLECT], fixture, 1,
           "ControlGroup has no confirmed cgroup v2 directory")
    executable(bin_dir / "findmnt", "#!/bin/bash\nprintf '/ /sys/fs/cgroup\\n'\nexit 7\n")
    expect("partially successful findmnt", [COLLECT], fixture, 1,
           "cgroup v2 mount query failed", "ARG-named Unit inventory", "Unit=arg-agent.slice")
    executable(bin_dir / "systemctl", "#!/bin/bash\nexit 5\n")
    expect("failed inventory", [COLLECT], fixture, 1, "ARG-named Unit inventory failed")
    executable(bin_dir / "git", "#!/bin/bash\nexit 7\n")
    expect("failed Git lookup", [COLLECT], fixture, 1, "Git HEAD cannot be read")
    with open("/dev/full", "w") as full:
        expect("collector /dev/full", [COLLECT], fixture, 1, "Evidence write failed", stdout=full)
        expect("collector help /dev/full", [COLLECT, "--help"], fixture, 1,
               "Evidence write failed", stdout=full)
    for args in (["--pid", "0"], ["--pid"], ["--unit", "*.scope"]):
        expect(f"invalid arguments {args}", [COLLECT, *args], fixture, 2, "Invalid")


def host_cases(root, env):
    probe_tmp = root / "probe-tmp"
    probe_tmp.mkdir()
    env = {**env, "TMPDIR": str(probe_tmp)}

    def preflight(label, environment, code, *evidence, stdout=subprocess.PIPE):
        report = expect(label, [ENVIRONMENT], environment, code, *evidence, stdout=stdout)
        assert not list(probe_tmp.iterdir()), "probe left temporary files"
        return report

    report = preflight("WSL2 user session", env, 0, "systemctl User Manager query: succeeded",
                       "Product user D-Bus (sd_bus_open_user): connected",
                       "Agent X11/XWayland: connection confirmed")
    win_path = shutil.which("code", path=env["PATH"])
    if win_path and (win_path.startswith("/mnt/") or str(Path(win_path).resolve()).startswith("/mnt/")):
        assert any("PATH candidate code:" in line and "Windows drive path" in line
                   for line in report.splitlines())

    invalid_bus = {**env, "DBUS_SESSION_BUS_ADDRESS": f"unix:path={root}/absent-bus"}
    preflight("invalid product bus address", invalid_bus, 1, "systemctl User Manager query: succeeded",
              "Product user D-Bus (sd_bus_open_user) probe failed", "sd_bus_open_user:")
    wayland = {**env, "WAYLAND_DISPLAY": env.get("WAYLAND_DISPLAY", "wayland-0")}
    wayland.pop("DISPLAY", None)
    preflight("Wayland without DISPLAY", wayland, 1, "Agent X11/XWayland: DISPLAY missing",
              "App Wayland:")
    preflight("invalid X11 display", {**env, "DISPLAY": ":987"}, 1,
              "Agent X11/XWayland: xdpyinfo connection check failed")
    preflight("probe temporary directory failure", {**env, "TMPDIR": str(root / "absent")}, 1,
              "Product D-Bus probe preparation failed")

    restricted = root / "restricted"
    restricted.mkdir()
    for name in ("bash", "awk", "uname", "gcc", "as", "ld", "make", "pkg-config", "python3", "findmnt",
                 "cat", "systemctl", "stat", "pgrep", "xterm", "getconf", "dirname", "realpath",
                 "timeout", "mktemp", "rm", "sleep"):
        source = shutil.which(name, path=env["PATH"])
        if not source:
            raise AssertionError(f"Required test command unavailable: {name}")
        (restricted / name).symlink_to(source)
    restricted_env = {**env, "PATH": str(restricted)}
    preflight("missing only systemd-run", restricted_env, 1,
              "systemd-run unavailable on PATH", "Product user D-Bus (sd_bus_open_user): connected")

    systemd_run = shutil.which("systemd-run", path=env["PATH"])
    assert systemd_run, "Required test command unavailable: systemd-run"
    (restricted / "systemd-run").symlink_to(systemd_run)
    xterm = restricted / "xterm"
    real_xterm = xterm.readlink()
    xterm.unlink()
    prerequisites = ("systemd-run: executable found on PATH", "systemctl User Manager query: succeeded",
                     "Product user D-Bus (sd_bus_open_user): connected",
                     "Agent X11/XWayland: connection confirmed")
    missing_xterm = "BLOCKED: xterm not found on PATH; independent Agent terminal is unconfirmed."
    missing_report = preflight("missing only xterm", restricted_env, 1, *prerequisites, missing_xterm)

    xterm.write_text("#!/bin/bash\nexit 99\n")
    xterm.chmod(0o600)
    nonexecutable_xterm = ("BLOCKED: xterm PATH candidate is not an executable regular file; "
                           "independent Agent terminal is unconfirmed.")
    nonexecutable_report = preflight("non-executable xterm", restricted_env, 1, *prerequisites,
                                     f"PATH candidate xterm: path={xterm}", nonexecutable_xterm)
    for report, reason in ((missing_report, missing_xterm), (nonexecutable_report, nonexecutable_xterm)):
        assert [line for line in report.splitlines() if line.startswith("BLOCKED:")] == [reason], report

    xterm.unlink()
    xterm.symlink_to(real_xterm)
    preflight("executable xterm", restricted_env, 0, *prerequisites,
              "xterm: executable regular file found on PATH")

    fake = root / "host-faults"
    fake.mkdir()
    injected = override(fake, env)
    executable(fake / "codex", "#!/bin/bash\nexit 99\n")
    executable(fake / "Code.exe", "#!/bin/bash\nexit 99\n")
    (fake / "code").symlink_to(fake / "Code.exe")
    preflight("program path and origin", injected, 0, "PATH candidate codex:", "origin=Linux-side",
              "PATH candidate code:", "resolved=" + str(fake / "Code.exe"),
              "origin=Windows-style launcher candidate")
    executable(fake / "findmnt", "#!/bin/bash\nprintf '/ /sys/fs/cgroup\\n'\nexit 7\n")
    preflight("preflight partial findmnt output", injected, 1, "cgroup v2 mount query failed",
              "Product user D-Bus (sd_bus_open_user): connected", "Shell CPU affinity:")
    (fake / "findmnt").unlink()
    executable(fake / "uname", "#!/bin/bash\nprintf 'partial\\n'\nexit 7\n")
    preflight("required uname failure", injected, 1, "Kernel release unavailable",
              "Architecture unavailable", "Shell CPU affinity:")
    (fake / "uname").unlink()
    gcc = shutil.which("gcc", path=env["PATH"])
    executable(fake / "gcc", f"#!/bin/bash\n[[ $1 == --version ]] && exec {gcc} --version\nexit 7\n")
    preflight("probe compile failure", injected, 1, "Product D-Bus probe build failed")
    with open("/dev/full", "w") as full:
        preflight("preflight /dev/full", env, 1, "Environment report write failed", stdout=full)

    with subprocess.Popen(["sleep", "2"], env=env) as sleep:
        proc = Path("/proc") / str(sleep.pid)
        ticks = (proc / "stat").read_text().rsplit(") ", 1)[1].split()[19]
        cgroup = next(line for line in (proc / "cgroup").read_text().splitlines() if line.startswith("0::"))
        expect("real PID and empty ARG inventory", [COLLECT, "--external-pid", str(sleep.pid)], env, 0,
               f"StartTimeTicksSinceBoot={ticks}", cgroup, "none listed; no managed integration evidence")
        assert sleep.wait(timeout=5) == 0
    expect("missing Unit and PID", [COLLECT, "--unit", "arg-acceptance-missing.scope",
           "--pid", "2147483647"], env, 1,
           "LoadState=not-found ActiveState=inactive SubState=dead (systemctl exit=0)",
           "Unit not found; no cgroup data available", "exit is unconfirmed")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host", action="store_true", help="also check a clean WSLg general-user session")
    args = parser.parse_args()
    if os.geteuid() == 0:
        parser.error("run as an unprivileged user")
    with tempfile.TemporaryDirectory(prefix="arg49-") as temporary:
        root = Path(temporary)
        mock_cgroups(root, os.environ.copy())
        if args.host:
            host_cases(root, os.environ.copy())


if __name__ == "__main__":
    main()

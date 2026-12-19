#!/usr/bin/env python3
"""Workloads launched inside benchmark or ARG scopes."""

import argparse
import json
import os
import signal
import subprocess
import time
from pathlib import Path

from evidence import process

HERE = Path(__file__).resolve().parent
SECOND = 1_000_000_000


def write_json(path, data):
    temporary = path.with_suffix('.tmp')
    temporary.write_text(json.dumps(data, indent=2) + '\n')
    temporary.replace(path)


def await_file(path, timeout, child=None):
    deadline = time.monotonic() + timeout
    while not path.exists():
        if child is not None and child.poll() is not None:
            raise RuntimeError(f'child exited with status {child.returncode} before {path.name}')
        if time.monotonic() >= deadline:
            raise RuntimeError(f'timed out waiting for {path.name}')
        time.sleep(0.05)
    return path


def sleep_until(deadline):
    time.sleep(max(0, (deadline - time.monotonic_ns()) / SECOND))


def compile_jobs(config, workspace, window):
    with (workspace / 'agent-jobs.jsonl').open('x', buffering=1) as log:
        while time.monotonic_ns() < window['stop_ns']:
            start = time.monotonic_ns()
            job = {'start_ns': start}
            try:
                result = subprocess.run(
                    [config['gcc'], '-std=c11', '-O2', '-Wall', '-Wextra', '-c',
                     str(workspace / 'compile-input.c'), '-o', str(workspace / 'agent-job.o')],
                    timeout=10, check=True,
                )
                job.update(status='ok', returncode=result.returncode)
            except subprocess.TimeoutExpired:
                job.update(status='failed', error='compiler timeout')
            except (subprocess.CalledProcessError, OSError) as error:
                job.update(status='failed', error=str(error))
            job['end_ns'] = time.monotonic_ns()
            log.write(json.dumps(job) + '\n')
            if job['status'] == 'failed':
                raise RuntimeError(job['error'])


def run_spin(workspace, role, window):
    with (workspace / f'{role}-spin.json').open('x') as output, subprocess.Popen(
        [str(workspace / 'spin')], stdin=subprocess.PIPE, stdout=output, text=True,
    ) as child:
        try:
            write_json(workspace / f'{role}-spin-pid.json', {'pid': child.pid})
            timeout = max(1, (window['stop_ns'] - time.monotonic_ns()) / SECOND + 5)
            child.communicate(f"{window['start_ns']} {window['end_ns']} {window['stop_ns']}\n", timeout=timeout)
            if child.returncode != 0:
                raise subprocess.CalledProcessError(child.returncode, child.args)
        finally:
            if child.poll() is None:
                child.kill()


def run(workspace, role):
    config = json.loads((workspace / 'config.json').read_text())
    mode = config[role]
    os.sched_setaffinity(0, {config['cpu']})
    chrome = None
    window = None
    last_chrome_poll_ns = None
    observed_chrome_exit = False
    try:
        ready = {'pid': os.getpid(), 'launcher_pid': os.getpid()}
        if mode == 'chrome':
            profile = workspace / 'chrome-profile'
            profile.mkdir(mode=0o700)
            chrome = subprocess.Popen([
                config['chrome_bin'], f'--user-data-dir={profile}', '--remote-debugging-port=0',
                '--no-first-run', '--no-default-browser-check', '--disable-background-networking',
                '--disable-extensions', '--disable-sync', '--window-size=900,650',
                f"{(HERE / 'app.html').as_uri()}?delay={config['delay_ms']}",
            ])
            ready.update(pid=chrome.pid, chrome_start_ticks=process(chrome.pid)['start_ticks'])
            await_file(profile / 'DevToolsActivePort', 25, chrome)
        write_json(workspace / f'{role}-ready.json', ready)
        window = json.loads(await_file(workspace / 'window.json', 900, chrome).read_text())
        sleep_until(window['warmup_ns'])
        if time.monotonic_ns() >= window['start_ns']:
            raise RuntimeError('workload missed the warmup window')
        if mode == 'spin':
            run_spin(workspace, role, window)
        elif mode == 'compile':
            compile_jobs(config, workspace, window)
        elif chrome is not None:
            while time.monotonic_ns() < window['stop_ns']:
                if (workspace / 'chrome-input-abort.json').exists():
                    raise RuntimeError('Chrome input deadline was uncertain; closing the isolated browser')
                poll_ns = time.monotonic_ns()
                if chrome.poll() is not None:
                    observed_chrome_exit = True
                    raise RuntimeError(f'Chrome exited during the run with status {chrome.returncode}')
                last_chrome_poll_ns = poll_ns
                time.sleep(0.05)
        else:
            sleep_until(window['stop_ns'])
        write_json(workspace / f'{role}-done.json', {'status': 'ok', 'monotonic_ns': time.monotonic_ns()})
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError, KeyboardInterrupt) as error:
        status = {'status': 'failed', 'error': str(error), 'monotonic_ns': time.monotonic_ns()}
        if observed_chrome_exit:
            status['last_alive_ns'] = last_chrome_poll_ns
        write_json(workspace / f'{role}-done.json', status)
        if mode == 'compile' and window is not None and not isinstance(error, KeyboardInterrupt):
            sleep_until(window['stop_ns'])
        raise
    finally:
        if chrome is not None and chrome.poll() is None:
            chrome.terminate()
            try:
                chrome.wait(timeout=4)
            except subprocess.TimeoutExpired:
                chrome.kill()
                chrome.wait()


def interrupt(_signum, _frame):
    raise KeyboardInterrupt('workload interrupted')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('workspace', type=Path)
    parser.add_argument('role', choices=('agent', 'app'))
    args = parser.parse_args()
    signal.signal(signal.SIGTERM, interrupt)
    run(args.workspace.resolve(), args.role)

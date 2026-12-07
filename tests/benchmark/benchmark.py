#!/usr/bin/env python3
"""Issue #24 benchmark runner and read-only ARG measurement tools."""

import argparse
import fcntl
import hashlib
import json
import math
import os
import platform
import random
import re
import shlex
import shutil
import signal
import subprocess
import sys
import time
import uuid
from contextlib import contextmanager
from datetime import datetime, timezone
from pathlib import Path

from chrome_probe import PROBE_READY_SECONDS
from evidence import (CGROUP, PROPERTIES, below, check_pair, chrome_tree, counters, inspect_pair, members, process,
                      reattach_chrome, require, scope_members, settings, systemctl, unit)
from results import (CHROME_SUCCESS_PERCENT, LATENCY_FIELDS, POSITIVE_CONTROL_FIELD,
                     condition_dependent_metrics, contention_failure, controller_metrics, cpu_metrics,
                     digest, exclude, job_metrics, job_row, latency_metrics, measurement_condition_failure,
                     positive_control_failure, read_jsonl, response_validator,
                     set_metrics, spin_metrics, summarize)
from workload import HERE, SECOND, await_file, sleep_until, write_json

ROOT = HERE.parents[1]
POLICIES = ('equal-weight', 'balanced', 'app', 'agent')
# Linux cgroup v2's default, requested explicitly to activate the CPU controller.
DEFAULT_CPU_WEIGHT = 100
EXPERIMENTS = {
    'share': ('spin', 'spin', 'contended'),
    'responsive': ('compile', 'chrome', 'contended'),
    'idle': ('spin', 'idle', 'app-idle'),
}
ERRORS = (OSError, ValueError, RuntimeError, KeyError, TypeError, subprocess.SubprocessError)
GCC_FIELDS = ('agent_completed_jobs', 'agent_jobs_per_s', 'agent_mean_job_ms',
              'agent_failed_jobs', 'agent_boundary_jobs')


def tool(name):
    path = shutil.which(name)
    require(path, f'executable not found: {name}')
    return str(Path(path).absolute())


def file_digest(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def provenance():
    sources = [HERE / name for name in ('benchmark.py', 'workload.py', 'evidence.py', 'results.py',
                                        'spin.c', 'presets.c', 'chrome_probe.py', 'app.html')]
    sources += [ROOT / 'src' / name for name in ('policy_manager.c', 'state_io.c')]
    sources += sorted((ROOT / 'include').glob('*.h'))
    hashes = {str(path.relative_to(ROOT)): file_digest(path) for path in sources}
    git = ['git', '-C', str(ROOT)]
    revision = subprocess.check_output([*git, 'rev-parse', 'HEAD'], text=True).strip()
    status = subprocess.check_output([*git, 'status', '--porcelain=v1', '--untracked-files=all'], text=True)
    return {'benchmark_git_sha': revision, 'files_sha256': hashes, 'content_sha256': digest(hashes),
            'git_status': status.splitlines()}


def incident(record, source, reason, affected, when=None):
    stamp = time.monotonic_ns() if when is None else when
    window = record.get('window')
    phase = 'before-window'
    if window and stamp >= window['end_ns']:
        phase = 'after-window'
    elif window and stamp >= window['start_ns']:
        phase = 'measurement'
    record.setdefault('incidents', []).append({'source': source, 'reason': reason, 'affected': sorted(affected),
                                                'monotonic_ns': stamp, 'phase': phase})
    if record['status'] == 'ok':
        record.update(status='partial', error=reason)


def preflight():
    require(os.getuid() != 0 and os.getuid() == os.geteuid(), 'use an ordinary Ubuntu account')
    require('cpu' in (CGROUP / 'cgroup.controllers').read_text().split(), 'cgroup v2 CPU controller is unavailable')
    manager = dict(line.split('=', 1) for line in systemctl(
        'show', '--property=Version', '--property=ControlGroup',
    ).splitlines())
    path = Path(manager.get('ControlGroup', ''))
    require(path.is_absolute() and '..' not in path.parts, 'user manager ControlGroup is unavailable')
    controllers = (CGROUP / str(path).lstrip('/') / 'cgroup.controllers').read_text().split()
    require('cpu' in controllers, 'cgroup v2 CPU controller is unavailable to the user manager')
    return {
        'distribution': platform.freedesktop_os_release().get('PRETTY_NAME'),
        'kernel': platform.release(), 'architecture': platform.machine(),
        'allowed_cpus': sorted(os.sched_getaffinity(0)),
        'systemd': manager['Version'], 'user_cpu_controller': 'available',
    }


@contextmanager
def exclusive_session(phase_a=False):
    env = preflight()
    runtime = Path(os.environ.get('XDG_RUNTIME_DIR', f'/run/user/{os.getuid()}'))
    require(runtime.is_dir() and runtime.stat().st_uid == os.getuid() and not runtime.stat().st_mode & 0o077,
            'private user runtime directory is unavailable')
    fd = os.open(runtime / 'arg-benchmark.lock', os.O_RDWR | os.O_CREAT | os.O_NOFOLLOW, 0o600)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        if phase_a:
            active = systemctl('list-units', '--state=active,activating', '--no-legend', '--plain',
                               'arg.slice', 'arg-*.slice', 'arg-*.scope', 'argbench*.scope', 'argbench*.slice',
                               'argbench*setup.service')
            require(not active, 'an ARG or earlier benchmark unit is active in this account')
        yield env
    finally:
        os.close(fd)


def metadata(args):
    agent, app, condition = EXPERIMENTS[args.experiment]
    require(args.cpu in os.sched_getaffinity(0), f'CPU {args.cpu} is not allowed')
    require(math.isfinite(args.seconds) and 0.1 <= args.seconds <= 3600, 'seconds must be in [0.1, 3600]')
    require(math.isfinite(args.warmup) and 1 <= args.warmup <= 600, 'warmup must be in [1, 600] seconds')
    gcc = tool('gcc')
    config = {'experiment': args.experiment, 'condition': condition, 'cpu': args.cpu,
              'seconds': args.seconds, 'warmup_s': args.warmup, 'gcc': gcc, 'agent': agent, 'app': app,
              'gcc_version': subprocess.check_output([gcc, '-dumpfullversion'], text=True).strip(),
              'source_revision': subprocess.check_output(['git', '-C', str(ROOT), 'rev-parse', 'HEAD'], text=True).strip()}
    if app == 'chrome':
        require(math.isfinite(args.interval) and 0.1 <= args.interval <= args.seconds,
                'Chrome interval must be at least 0.1 seconds and fit inside the measurement')
        require(math.isfinite(args.delay_ms) and 0 <= args.delay_ms <= 5000, 'Chrome delay must be in [0, 5000] ms')
        config.update(chrome_bin=tool(args.chrome), interval_s=args.interval, delay_ms=args.delay_ms)
        config['chrome_version'] = subprocess.check_output([config['chrome_bin'], '--version'], text=True, timeout=10).strip()
    else:
        require(args.delay_ms == 0, 'positive control requires the responsive experiment')
    return config


def prepare(workspace, config):
    workspace.mkdir(mode=0o700)
    write_json(workspace / 'config.json', config)
    gcc = [config['gcc'], '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror']
    if 'spin' in (config['agent'], config['app']):
        subprocess.run([*gcc, str(HERE / 'spin.c'), '-o', str(workspace / 'spin')], check=True)
    if config['agent'] == 'compile':
        source = workspace / 'compile-input.c'
        with source.open('x') as output:
            output.write('#include <stdint.h>\n')
            for index in range(256):
                output.write(f'uint64_t operation_{index}(uint64_t x) {{\n'
                             f'    for (unsigned i = 0; i < {index + 8}; ++i)\n'
                             f'        x = (x ^ (x >> 7)) * UINT64_C({index * 2 + 3}) + i;\n'
                             '    return x;\n}\n')
    for role in ('agent', 'app'):
        argv = [sys.executable, '-B', str(HERE / 'workload.py'), str(workspace), role]
        launcher = workspace / f'{role}-launch'
        launcher.write_text(f'#!/bin/sh\nexec {shlex.join(argv)}\n')
        launcher.chmod(0o700)
    if 'source_revision' in config:
        identity = provenance()
        require(identity['benchmark_git_sha'] == config['source_revision'], 'benchmark Git HEAD changed during preparation')
        write_json(workspace / 'prepared.json',
                   {'provenance': identity,
                    'files_sha256': {path.name: file_digest(path) for path in sorted(workspace.iterdir())}})


def check_prepared(workspace):
    prepared = json.loads((workspace / 'prepared.json').read_text())
    current = provenance()
    require(all(prepared['provenance'][key] == current[key] for key in ('benchmark_git_sha', 'content_sha256')),
            'benchmark code changed since preparation')
    require(all(file_digest(workspace / name) == expected for name, expected in prepared['files_sha256'].items()),
            'prepared workload or settings changed')
    return current


def presets(workspace, gcc):
    binary = str(workspace / 'presets')
    subprocess.run([gcc, '-std=c11', '-Wall', '-Wextra', '-Werror', '-I', str(ROOT / 'include'),
                    str(HERE / 'presets.c'), str(ROOT / 'src/policy_manager.c'), str(ROOT / 'src/state_io.c'),
                    '-o', binary], check=True)
    return {policy: tuple(map(int, subprocess.check_output([binary, policy], text=True).split()))
            for policy in POLICIES[1:]}


def controller_at(pid, binary):
    result = process(pid)
    require(binary.samefile(Path('/proc') / str(pid) / 'exe'), f'PID {pid} is not the selected ARG executable')
    result['ticks_per_second'] = os.sysconf('SC_CLK_TCK')
    return result


def sample_controller(record, pid, binary, groups=None):
    sample = controller_at(pid, binary)
    if groups is not None:
        arg_slice = '/' + str(Path(groups['parent']).relative_to(CGROUP))
        require(not below(sample['cgroup'], arg_slice), 'Controller is inside the managed ARG slice')
    history = record.setdefault('controller', [])
    initial = history[0] if history else record.get('controller_preflight')
    if initial is not None:
        require(sample['start_ticks'] == initial['start_ticks'], 'Controller PID identity changed')
    history.append(sample)


def arm(workspace, config):
    warmup = time.monotonic_ns() + 500_000_000
    start = warmup + round(config['warmup_s'] * SECOND)
    end = start + round(config['seconds'] * SECOND)
    # Keep the workload and scope alive while checking the end-of-window counters and identities.
    window = {'warmup_ns': warmup, 'start_ns': start, 'end_ns': end, 'stop_ns': end + 5 * SECOND}
    write_json(workspace / 'window.json', window)
    return window


def snapshot(record, name, deadline):
    sleep_until(deadline)
    sample = {}
    record[name] = sample
    for role in ('agent', 'app'):
        group = record['first'][role]['group']
        sample[role] = counters(CGROUP / group['ControlGroup'].lstrip('/'))
    if record['phase'] == 'B':
        scope_sample = record[f'scope_{name}'] = {}
        for role in ('agent', 'app'):
            path = CGROUP / record['first'][role]['scope']['ControlGroup'].lstrip('/')
            scope_sample[role] = counters(path)
        for role in ('agent', 'app'):
            path = CGROUP / record['first'][role]['scope']['ControlGroup'].lstrip('/')
            try:
                memory = int((path / 'memory.current').read_text())
                require(memory >= 0, f'negative memory.current at {path}')
                scope_sample[role]['memory_current_bytes'] = memory
            except (OSError, ValueError, RuntimeError) as error:
                scope_sample[role]['memory_error'] = str(error)
    tolerance = min(250_000_000, round(record['config']['seconds'] * SECOND / 10))
    boundary_reads = [*sample.values(), *record.get(f'scope_{name}', {}).values()]
    require(all(deadline <= entry['read_before_ns'] <= entry['read_after_ns'] <= deadline + tolerance
                for entry in boundary_reads),
            f'{name} counter read missed the measurement window tolerance')


def observe_snapshot(record, name, deadline):
    try:
        snapshot(record, name, deadline)
    except ERRORS as error:
        tolerance = min(250_000_000, round(record['config']['seconds'] * SECOND / 10))
        groups = record.get(name, {})
        groups_ok = len(groups) == 2 and all(
            deadline <= entry['read_before_ns'] <= entry['read_after_ns'] <= deadline + tolerance
            for entry in groups.values())
        affected = (f'{role}_{metric}' for role in ('agent', 'app')
                    for metric in (('scope_usage_usec', 'scope_memory_mib') if groups_ok else
                                   ('cpu_percent', 'observed_share_percent', 'theory_share_percent', 'usage_usec',
                                    'scope_usage_usec', 'scope_memory_mib')))
        affected = tuple(affected)
        exclude(record, affected, str(error), invalid=True)
        incident(record, name, str(error), affected)
        record.setdefault('snapshot_failures', {})[name] = 'scope' if groups_ok else 'group'


def response_attempts(config):
    return round(config['seconds'] * SECOND) // round(config['interval_s'] * SECOND)


def response_metrics(workspace, record):
    config = record['config']
    window = record.get('window', {})
    interval = round(config['interval_s'] * SECOND)
    samples = read_jsonl(workspace / 'app-responses.jsonl', validator=response_validator(window, interval))
    return latency_metrics(samples, response_attempts(config), start_ns=window.get('start_ns'),
                           interval_ns=interval)


def collect_chrome(workspace, record):
    values = response_metrics(workspace, record)
    set_metrics(record, {key: value for key, value in values.items() if key not in LATENCY_FIELDS})
    expected = values['app_expected']
    sufficiently_complete = expected > 0 and values['app_samples'] * 100 >= CHROME_SUCCESS_PERCENT * expected
    reason = None
    if not sufficiently_complete:
        reason = f'Chrome success below {CHROME_SUCCESS_PERCENT}% of scheduled slots'
    abort_path = workspace / 'chrome-input-abort.json'
    abort = json.loads(abort_path.read_text()) if abort_path.exists() else None
    if abort:
        reason = 'uncertain CDP input delivery; isolated browser closed'
    set_metrics(record, {key: values[key] for key in LATENCY_FIELDS}, reason=reason, valid=not abort)
    if reason:
        incident(record, 'Chrome', reason, LATENCY_FIELDS, abort['monotonic_ns'] if abort else None)


def exclude_for_workload(record, role, reason, when=None):
    affected = condition_dependent_metrics(record)
    exclude(record, affected, reason)
    if record['experiment'] == 'share':
        record['contention'] = {'verified': False, 'reason': reason}
    incident(record, role, reason, affected, when)


def worker_completion(path):
    status = json.loads(path.read_text())
    require(isinstance(status, dict) and status.get('status') in ('ok', 'failed'),
            f'{path.name}: invalid worker completion record')
    return status


def completion_time(status, field='monotonic_ns'):
    when = status.get(field)
    return when if type(when) is int and when >= 0 else None


def check_worker_windows(record, window, done):
    record['worker_window_verified'] = True
    for role in ('agent', 'app'):
        status = done.get(role, {})
        when = completion_time(status)
        reason = None
        if when is None or when > time.monotonic_ns():
            reason = f'{role} worker coverage unverified: missing or invalid completion time'
            when = None
        elif when < window['end_ns']:
            reason = f'{role} workload stopped before measurement end'
        elif 'last_alive_ns' in status:
            # A polling observation can bracket a Chrome exit on either side of the boundary.
            last_alive = completion_time(status, 'last_alive_ns')
            if last_alive is None or not window['end_ns'] <= last_alive <= when:
                reason = f'{role} worker coverage unverified at measurement end'
        if reason:
            record['worker_window_verified'] = False
            record.setdefault('worker_window_reason', reason)
            exclude_for_workload(record, role, reason, when)


def collect_gcc(workspace, record, window):
    path = workspace / 'agent-jobs.jsonl'
    if not path.exists():
        reason = 'GCC job log unavailable'
        exclude(record, GCC_FIELDS, reason, invalid=True)
        incident(record, 'GCC', reason, GCC_FIELDS)
        return
    errors = []
    jobs = read_jsonl(path, errors, validator=job_row)
    failure = next((job['end_ns'] for job in jobs if job['status'] == 'failed'), None)
    if errors:
        if failure is not None and failure < window['end_ns']:
            exclude_for_workload(record, 'GCC', 'GCC job failed before measurement end', failure)
        error = errors[0]
        raise ValueError(f"{path.name}:{error['line'] or 1}: {error['type']}: {error['reason']}")
    values = job_metrics(jobs, window)
    set_metrics(record, values)
    if failure is not None and failure < window['end_ns']:
        reason = 'GCC failed before the end of the window; required Agent load ended'
        exclude_for_workload(record, 'GCC', reason, failure)
    elif not values['agent_completed_jobs']:
        reason = 'no complete compiler job in the measurement window'
        exclude(record, GCC_FIELDS, reason)
        incident(record, 'GCC', reason, GCC_FIELDS)


def collect_metrics(workspace, record, window, probe):
    config = record['config']
    done = {}
    for role in ('agent', 'app'):
        try:
            path = workspace / f'{role}-done.json'
            done[role] = status = worker_completion(await_file(path, 17))
            if status['status'] != 'ok':
                incident(record, role, status.get('error', 'worker failed'), (), completion_time(status))
            if config[role] == 'spin':
                require(status['status'] == 'ok', f'{role} C workload did not complete')
                spin = json.loads((workspace / f'{role}-spin.json').read_text())
                set_metrics(record, spin_metrics(role, spin, window))
                record.setdefault('spin_evidence', {})[role] = spin
        except ERRORS as error:
            fields = (f'{role}_spin_iterations', f'{role}_spin_iterations_per_s', f'{role}_worker_cpu_percent')
            if config[role] == 'spin':
                exclude(record, fields, str(error), invalid=True)
            incident(record, role, str(error), fields if config[role] == 'spin' else ())
    if record['experiment'] == 'share':
        failure = contention_failure(record)
        record['contention'] = {'verified': failure is None, 'reason': failure}
        for role in ('agent', 'app'):
            field = f'{role}_worker_cpu_share_percent'
            if failure is None:
                values = [record['metrics'][f'{group}_worker_cpu_percent'] for group in ('agent', 'app')]
                set_metrics(record, {field: record['metrics'][f'{role}_worker_cpu_percent'] * 100 / sum(values)})
        if failure:
            affected = {key for key in record.get('metrics', {})
                        if 'share_percent' in key or '_spin_' in key or
                        (key.endswith('_cpu_percent') and not key.startswith('controller_'))} | {
                        'agent_worker_cpu_share_percent', 'app_worker_cpu_share_percent'}
            exclude(record, affected, failure)
            incident(record, 'CPU contention', failure, affected)
    elif record['experiment'] == 'idle':
        metrics = record['metrics']
        if not metrics.get('agent_spin_iterations') or not metrics.get('agent_worker_cpu_percent'):
            reason = 'Agent did not complete active spin work in the idle comparison'
            affected = ('agent_spin_iterations', 'agent_spin_iterations_per_s',
                        'agent_worker_cpu_percent', 'agent_cpu_percent')
            exclude(record, affected, reason)
            incident(record, 'Agent load', reason, affected)
    if probe is not None:
        try:
            probe.wait(timeout=5)
            collect_chrome(workspace, record)
        except ERRORS as error:
            exclude(record, LATENCY_FIELDS, str(error), invalid=True)
            incident(record, 'Chrome', str(error), LATENCY_FIELDS)
        try:
            collect_gcc(workspace, record, window)
        except ERRORS as error:
            exclude(record, GCC_FIELDS, str(error), invalid=True)
            incident(record, 'GCC', str(error), GCC_FIELDS)
    record['worker_completion'] = done
    check_worker_windows(record, window, done)


def ordinary_evidence(pids, cpu):
    data = []
    for pid in pids:
        item = process(pid)
        path = item['cgroup']
        require(not {'arg.slice', 'arg-agent.slice', 'arg-app.slice'}.intersection(Path(path).parts)
                and not any(part.startswith('argbench') for part in Path(path).parts),
                f'PID {pid} has a managed or benchmark scope')
        for thread in (Path('/proc') / str(pid) / 'task').iterdir():
            try:
                affinity = os.sched_getaffinity(int(thread.name))
            except ProcessLookupError:
                continue
            require(affinity == {cpu}, f'PID {pid} has a thread outside the experimental CPU')
        item['settings'] = settings(CGROUP / path.lstrip('/'), weighted=False)
        require(all(value is None or value.split()[0:1] == ['max'] for value in item['settings']['cpu_max'].values()),
                f'PID {pid} has a CPU quota in its ordinary hierarchy')
        data.append(item)
    return data


def ordinary_identity(items):
    return [(item['pid'], item['start_ticks'], item['cgroup'], item['settings']) for item in items]


@contextmanager
def observer_affinity(cpu):
    original = os.sched_getaffinity(0)
    available = original - {cpu}
    if available:
        os.sched_setaffinity(0, available)
    try:
        yield sorted(available or original)
    finally:
        if available:
            os.sched_setaffinity(0, original)


def await_probe_ready(workspace, deadline, probe):
    marker = workspace / 'probe-ready.json'
    while time.monotonic_ns() < deadline:
        try:
            ready = json.loads(marker.read_text())
            if time.monotonic_ns() >= deadline:
                break
            publication = json.loads((workspace / 'probe-readiness.json').read_text())
        except FileNotFoundError:
            pass
        else:
            observed = time.monotonic_ns()
            if observed >= deadline:
                break
            require(isinstance(ready, dict) and isinstance(publication, dict), 'invalid probe readiness record')
            if publication.get('status') == 'ready':
                completed, published = ready.get('completed_ns'), publication.get('published_ns')
                require(ready.get('status') == 'ok' and completed == publication.get('completed_ns') and
                        type(completed) is int and type(published) is int and 0 <= completed <= published <= observed,
                        'invalid probe completion or publication timestamp')
                return {'deadline_ns': deadline, 'completed_ns': completed, 'published_ns': published,
                        'accepted_ns': observed}
        if probe.poll() is not None:
            raise RuntimeError(f'child exited with status {probe.returncode} before {marker.name} was confirmed')
        sleep_until(min(deadline, time.monotonic_ns() + 50_000_000))
    raise TimeoutError('probe-ready.json was not accepted before the deadline')


def stop_probe(probe):
    if probe.poll() is None:
        probe.terminate()
        try:
            probe.wait(timeout=5)
        except subprocess.TimeoutExpired:
            probe.kill()
            probe.wait()


def finalize_probe_failure(workspace, record, probe, deadline, error):
    # Only the collector writes the final diagnosis once the probe can no longer write.
    stop_probe(probe)
    path = workspace / 'probe-readiness.json'
    try:
        last = json.loads(path.read_text())
    except (OSError, ValueError):
        last = {}
    if not isinstance(last, dict):
        last = {}
    detail = last.get('reason') or last.get('stage')
    reason = f'{error}: {detail}' if detail else str(error)
    failure = dict(last, status='failed', deadline_ns=deadline, reason=reason,
                   last_probe_status=last.get('status'), last_reason=last.get('reason'),
                   collector_error=str(error), collector_timed_out=isinstance(error, TimeoutError))
    write_json(path, failure)
    record['probe_readiness'] = failure
    return reason


def verify_chrome(record, ready, expected, boundary, *, ordinary):
    observation = {'expected_cgroup': expected, 'monotonic_ns': time.monotonic_ns()}
    record.setdefault('chrome_membership', {})[boundary] = observation
    try:
        tree = observation['processes'] = chrome_tree(ready)
        for item in tree:
            require(below(item['cgroup'], expected) and (not ordinary or item['cgroup'] == expected),
                    f'Chrome PID {item["pid"]} is in {item["cgroup"]}, outside {expected}')
        pids = [ready['launcher_pid'], *(item['pid'] for item in tree)]
        if ordinary:
            ordinary_evidence(pids, record['config']['cpu'])
        else:
            observation['members'] = scope_members(expected, record['config']['cpu'], pids)
    except ERRORS as error:
        observation.update(status='failed', reason=str(error))
        raise
    observation['status'] = 'passed'


def measure(workspace, record, scopes, weights, main=None, descriptions=None, controller=None):
    config = record['config']
    checks = record['measurement_checks'] = {key: {'status': 'pending'} for key in ('start', 'end', 'environment')}
    ready = [json.loads(await_file(workspace / f'{role}-ready.json', 35).read_text())
             for role in ('agent', 'app')]
    workload_pids = [entry['pid'] for entry in ready]
    managed = controller is not None
    ordinary = scopes is None
    chrome = config['app'] == 'chrome'
    probe = None
    with observer_affinity(config['cpu']) as affinity, (workspace / 'probe.log').open('x') as log:
        record['observer_cpus'] = affinity
        try:
            if chrome:
                ready_deadline = time.monotonic_ns() + PROBE_READY_SECONDS * SECOND
                probe = subprocess.Popen([sys.executable, '-B', str(HERE / 'chrome_probe.py'), str(workspace),
                                          '--ready-deadline-ns', str(ready_deadline)],
                                         stdout=log, stderr=subprocess.STDOUT)
                try:
                    record['probe_timing'] = await_probe_ready(workspace, ready_deadline, probe)
                except ERRORS as error:
                    reason = finalize_probe_failure(workspace, record, probe, ready_deadline, error)
                    probe = None
                    raise RuntimeError(reason) from error
                if record['phase'] == 'A':
                    app_scope = unit(scopes[1])
                    reentry = record['chrome_reentry'] = {}
                    reattach_chrome(workspace, ready[1], app_scope, descriptions[1], record['parent_unit'],
                                    config['cpu'], reentry)
                chrome_scope = record['launch_cgroup'] if ordinary else unit(scopes[1])['ControlGroup']
            pids = main if main is not None else tuple(workload_pids)
            if ordinary:
                record['ordinary_first'] = ordinary_evidence(pids, config['cpu'])
                locations = {item['cgroup'] for item in record['ordinary_first']}
                require(len(locations) == 1, 'ordinary workloads inherited different cgroups')
                record['baseline_layout'] = locations.pop()
                require(record['baseline_layout'] == record['launch_cgroup'], 'workload left its ordinary launch cgroup')
            else:
                record['first'] = inspect_pair(scopes, workload_pids, pids, config['cpu'],
                                               managed=managed, descriptions=descriptions)
                check_pair(record['first'], record['first'], weights)
                if not managed:
                    require(Path(record['first']['parent']).name == record['parent_unit'],
                            'workload scopes are outside the benchmark parent')
            if managed:
                controller_pid, binary = controller
                sample_controller(record, controller_pid, binary, record['first'])
                record['controller_preflight'] = record['controller'].pop()
            if chrome:
                verify_chrome(record, ready[1], chrome_scope, 'before-window', ordinary=ordinary)
            record['window'] = window = arm(workspace, config)
            if ordinary:
                sleep_until(window['start_ns'])
            else:
                observe_snapshot(record, 'cpu_start', window['start_ns'])
            if managed:
                observe_controller(record, controller_pid, binary, window['start_ns'])
            record['start_members'] = {}
            for index, role in enumerate(('agent', 'app')):
                if config[role] == 'spin':
                    worker = json.loads((workspace / f'{role}-spin-pid.json').read_text())['pid']
                    workload_pids[index] = worker
                members_to_check = sorted({workload_pids[index], pids[index]})
                if ordinary:
                    members_data = ordinary_evidence(members_to_check, config['cpu'])
                    require(all(item['cgroup'] == record['baseline_layout'] for item in members_data),
                            'workload left its ordinary launch cgroup')
                    record['start_members'][role] = members_data
                else:
                    scope = record['first'][role]['scope']['ControlGroup']
                    record['start_members'][role] = scope_members(scope, config['cpu'], members_to_check)
            if chrome:
                verify_chrome(record, ready[1], chrome_scope, 'start', ordinary=ordinary)
            checks['start']['status'] = 'passed'
            if managed or chrome:
                for deadline in range(window['start_ns'] + SECOND, window['end_ns'] - 50_000_000, SECOND):
                    sleep_until(deadline)
                    if managed:
                        observe_controller(record, controller_pid, binary, deadline)
                    if chrome:
                        verify_chrome(record, ready[1], chrome_scope, 'measurement', ordinary=ordinary)
            if ordinary:
                sleep_until(window['end_ns'])
            else:
                observe_snapshot(record, 'cpu_end', window['end_ns'])
            if chrome:
                verify_chrome(record, ready[1], chrome_scope, 'end', ordinary=ordinary)
            if managed:
                observe_controller(record, controller_pid, binary, window['end_ns'])
                collect_controller(record, window)
            if ordinary:
                record['ordinary_last'] = ordinary_evidence(pids, config['cpu'])
                require(ordinary_identity(record['ordinary_first']) == ordinary_identity(record['ordinary_last']),
                        'ordinary workload identity or cgroup changed')
                for index, role in enumerate(('agent', 'app')):
                    final = ordinary_evidence(sorted({workload_pids[index], pids[index]}), config['cpu'])
                    require(ordinary_identity(record['start_members'][role]) == ordinary_identity(final),
                            f'{role} ordinary workload identity or cgroup changed')
                checks['end']['status'] = 'passed'
                exclude(record, ('agent_observed_share_percent', 'app_observed_share_percent',
                                 'agent_cpu_percent', 'app_cpu_percent'),
                        'ordinary launch shares a cgroup; use C-worker CPU metrics')
            else:
                record['last'] = inspect_pair(scopes, [entry['pid'] for entry in ready], pids, config['cpu'],
                                              managed=managed, descriptions=descriptions)
                for index, role in enumerate(('agent', 'app')):
                    require(workload_pids[index] in record['last'][role]['members'], f'{role} workload PID left its scope')
                check_pair(record['first'], record['last'], weights)
                checks['end']['status'] = 'passed'
                failures = record.get('snapshot_failures', {}).values()
                if 'group' not in failures:
                    try:
                        # A scope-only read failure leaves independently sampled group counters usable.
                        source = {key: value for key, value in record.items() if not key.startswith('scope_cpu_')}
                        set_metrics(record, cpu_metrics(source))
                        if managed and 'scope' not in failures:
                            scoped = cpu_metrics(record)
                            set_metrics(record, {key: value for key, value in scoped.items() if '_scope_' in key})
                    except ERRORS as error:
                        incident(record, 'cpu.stat', str(error), ('group or scope CPU', 'scope memory'))
            collect_metrics(workspace, record, window, probe)
            if 'provenance' in record:
                try:
                    check_prepared(workspace)
                except ERRORS as error:
                    checks['environment'].update(status='failed', reason=str(error))
                    exclude(record, record.get('metrics', {}), str(error), invalid=True)
                    raise
                checks['environment']['status'] = 'passed'
        except (Exception, KeyboardInterrupt) as error:
            for boundary in ('start', 'end'):
                if checks[boundary]['status'] == 'pending':
                    checks[boundary].update(status='failed', reason=str(error) or type(error).__name__)
                    break
            raise
        finally:
            if probe is not None:
                stop_probe(probe)


def observe_controller(record, pid, binary, deadline, groups=None):
    try:
        sample_controller(record, pid, binary, record.get('first') if groups is None else groups)
        sample = record['controller'][-1]
        sample.update(deadline_ns=deadline, in_window=False)
        require(deadline <= sample['monotonic_ns'] <= deadline + 250_000_000, 'Controller sample outside boundary')
        sample['in_window'] = True
    except ERRORS as error:
        record.setdefault('controller_errors', []).append(str(error))
        incident(record, 'Controller', str(error), ('Controller CPU', 'Controller RSS'))


def collect_controller(record, window):
    samples = [sample for sample in record.get('controller', []) if sample.get('in_window')]
    try:
        set_metrics(record, controller_metrics(samples))
        if (samples[0]['deadline_ns'], samples[-1]['deadline_ns']) != (window['start_ns'], window['end_ns']):
            exclude(record, (name for name in record['metrics'] if name.startswith('controller_cpu_')),
                    'Controller boundary sample missing or late')
        if record.get('controller_errors'):
            exclude(record, ('controller_rss_mean_mib', 'controller_rss_peak_mib'),
                    'Controller RSS sampling incomplete')
    except ERRORS as error:
        incident(record, 'Controller', str(error), ('Controller CPU', 'Controller RSS'))


PHASE_A_CLEANUP_SECONDS = 10


def cleanup_unit(name, expected, prior, timeout):
    properties = (*PROPERTIES, 'LoadState', 'FragmentPath')
    data = dict(line.split('=', 1) for line in systemctl(
        'show', *(f'--property={key}' for key in properties), '--', name, timeout=timeout,
    ).splitlines())
    require(data.get('Id') == name and all(key in data for key in properties),
            f'cleanup could not query the exact unit {name}')
    if data['LoadState'] == 'not-found':
        require(data['ActiveState'] == 'inactive' and not data['ControlGroup'] and not data['InvocationID'],
                f'cleanup got inconsistent state for absent unit {name}')
        return None
    # Loading a collected slice by name can reconstruct its inactive implicit definition.
    if (name.endswith('.slice') and not data['FragmentPath'] and data['Transient'] == 'no' and
            data['Description'] == f'Slice /{name.removesuffix(".slice")}' and data['Slice'] == '-.slice' and
            data['LoadState'] == 'loaded' and data['ActiveState'] == 'inactive' and
            not data['ControlGroup'] and not data['InvocationID']):
        return None
    group_matches = data['ControlGroup'] == str(expected)
    if prior is None:
        # No launch snapshot was taken. Observe this candidate until it disappears.
        expected_slice = '-.slice' if name.endswith('.slice') else expected.parent.name
        require(data['LoadState'] == 'loaded' and data['Transient'] == 'yes' and data['Slice'] == expected_slice and
                (group_matches or (not data['ControlGroup'] and data['ActiveState'] != 'active')),
                f'cleanup found an unexpected unit or cgroup at {expected}')
        return data
    keys = ('Description', 'Slice', 'Transient', 'InvocationID')
    require(data['LoadState'] == 'loaded' and prior['Id'] == name and
            prior['ControlGroup'] == str(expected) and re.fullmatch(r'[a-fA-F0-9]{32}', prior['InvocationID']) and
            int(prior['InvocationID'], 16) != 0 and all(data[key] == prior[key] for key in keys) and
            (group_matches or (data['ActiveState'] == 'inactive' and not data['ControlGroup'])),
            f'cleanup left {name} in place because ownership or InvocationID could not be verified')
    return data


def cgroup_inode(cgroup):
    try:
        return cgroup.stat().st_ino
    except FileNotFoundError:
        return None


def live_start_ticks(pid):
    try:
        fields = (Path('/proc') / str(pid) / 'stat').read_text().rpartition(')')[2].split()
    except FileNotFoundError:
        return None
    require(len(fields) > 19, f'cleanup could not read PID {pid} identity')
    return None if fields[0] in ('Z', 'X') else int(fields[19])


def cleanup_time_left(deadline, pending):
    remaining = deadline - time.monotonic()
    require(remaining > 0, f'cleanup timed out after {PHASE_A_CLEANUP_SECONDS}s: {", ".join(pending)}')
    return remaining


def cleanup_observation(expected, prior, deadline, seen):
    path = CGROUP / str(expected).lstrip('/')
    state = cleanup_unit(expected.name, expected, prior, cleanup_time_left(deadline, [expected.name]))
    inode = cgroup_inode(path)
    if state and state['InvocationID']:
        invocation = state['InvocationID']
        require(re.fullmatch(r'[a-fA-F0-9]{32}', invocation) and int(invocation, 16) != 0 and
                seen.setdefault('invocation', invocation) == invocation,
                f'cleanup found a replacement InvocationID for {expected.name}')
    if inode is not None:
        require(inode == (prior or {}).get('cgroup_inode', inode) and seen.setdefault('inode', inode) == inode,
                f'cleanup found a replacement cgroup at {expected}')
    return state, inode


def pending_unit(expected, prior, tracked, deadline, seen=None):
    seen = {} if seen is None else seen
    name = expected.name
    path = CGROUP / str(expected).lstrip('/')
    state, inode = cleanup_observation(expected, prior, deadline, seen)
    if inode is None:
        if state is None or (prior is not None and state['ActiveState'] == 'inactive'):
            return None
        return f'{name} is {state["ActiveState"]}'
    try:
        pids = members(path)
        if prior is not None and state is not None:
            tracked.update((pid, started) for pid in pids if (started := live_start_ticks(pid)) is not None)
        groups = sorted(child.name for child in path.iterdir() if child.is_dir()) if name.endswith('.slice') else []
    except FileNotFoundError:
        state, after = cleanup_observation(expected, prior, deadline, seen)
        if after is None and (state is None or (prior is not None and state['ActiveState'] == 'inactive')):
            return None
        return f'{name} changed during cgroup inspection'
    return f'{name} cgroup remains (PIDs={pids}, child cgroups={groups})'


def await_phase_a_cleanup(units, tracked, children, deadline, observed=None):
    observed = {} if observed is None else observed
    pending = ['checking Phase A resources']
    while True:
        cleanup_time_left(deadline, pending)
        pending = [f'launcher PID {child.pid} has not exited' for child in children if child.poll() is None]
        for expected, prior in units.items():
            if reason := pending_unit(expected, prior, tracked, deadline, observed.setdefault(expected, {})):
                pending.append(reason)
        alive = sorted({pid for pid, started in tracked if live_start_ticks(pid) == started})
        if alive:
            pending.append(f'original processes still running: {alive}')
        if not pending:
            cleanup_time_left(deadline, ['verifying final resource absence'])
            return
        time.sleep(min(0.05, cleanup_time_left(deadline, pending)))


def chrome_cleanup_resources(workspace, record, manager):
    tracked = set()
    desktop_scopes = {}
    observations = [record.get('chrome_reentry', {}), *record.get('chrome_membership', {}).values()]
    ready_file = workspace / 'app-ready.json'
    if ready_file.exists():
        ready = json.loads(ready_file.read_text())
        pid, started = ready['pid'], ready['chrome_start_ticks']
        tracked.add((pid, started))
        desktop = manager / 'app.slice'
        for app_id in ('com.google.Chrome', 'org.chromium.Chromium'):
            desktop_scopes[desktop / f'app-{app_id}-{pid}.scope'] = None
        if not any(item.get('processes') for item in observations) and live_start_ticks(pid) == started:
            try:
                tree = chrome_tree(ready)
            except ERRORS:
                if live_start_ticks(pid) == started:
                    raise
            else:
                observations.append({'processes': tree})
    else:
        require(not (workspace / 'chrome-profile/SingletonLock').is_symlink(),
                'cleanup could not identify the isolated Chrome profile owner')
    for observation in observations:
        for item in observation.get('processes', []):
            tracked.add((item['pid'], item['start_ticks']))
            path = Path(item['cgroup'])
            if path.parent == manager / 'app.slice' and path.name.startswith('app-') and path.suffix == '.scope':
                desktop_scopes.setdefault(path, None)
        if source := observation.get('source_scope'):
            desktop_scopes[Path(source['ControlGroup'])] = source
    return desktop_scopes, tracked


def logged_scope(workspace, role, name, expected, description, parent):
    with (workspace / f'{role}.log').open() as stream:
        line = stream.readline().strip()
    launch = re.fullmatch(rf'Running as unit: {re.escape(name)}; invocation ID: ([a-fA-F0-9]{{32}})', line)
    if launch:
        return {'Id': name, 'ControlGroup': str(expected), 'Transient': 'yes', 'Description': description,
                'Slice': parent, 'InvocationID': launch[1]}
    return None


def start_trial_slice(workspace, setup, parent):
    ready = workspace / 'slice-ready'
    # A service outside the trial slice holds its Requires dependency until both scopes join.
    script = ('import os\nfrom pathlib import Path\nfrom time import sleep\n'
              'stat = Path("/proc/self/stat").read_text().rpartition(")")[2].split()\n'
              'staged = Path("slice-ready.tmp")\n'
              'staged.write_text(f"{os.getpid()} {stat[19]} {os.environ[\'INVOCATION_ID\']}\\n")\n'
              'staged.replace("slice-ready")\nwhile not Path("slice-release").exists(): sleep(.05)')
    command = [sys.executable, '-B', '-c', script]
    result = subprocess.run([
        'busctl', '--user', '--timeout=5s', '--', 'call', 'org.freedesktop.systemd1', '/org/freedesktop/systemd1',
        'org.freedesktop.systemd1.Manager', 'StartTransientUnit', 'ssa(sv)a(sa(sv))', setup, 'fail', '8',
        'Type', 's', 'exec', 'Slice', 's', 'app.slice', 'Requires', 'as', '1', parent, 'After', 'as', '1', parent,
        'WorkingDirectory', 's', str(workspace.resolve()),
        'ExecStart', 'a(sasb)', '1', sys.executable, str(len(command)), *command, 'false',
        'RuntimeMaxUSec', 't', '90000000', 'CollectMode', 's', 'inactive-or-failed',
        '1', parent, '2', 'StopWhenUnneeded', 'b', 'true', 'CollectMode', 's', 'inactive-or-failed',
    ], capture_output=True, text=True, timeout=6)
    require(result.returncode == 0, f'could not start trial slice: {result.stderr.strip()}')
    await_file(ready, 10)


def cleanup_snapshot(expected):
    data = unit(expected.name)
    require(data['Transient'] == 'yes' and data['ControlGroup'] == str(expected),
            f'could not snapshot the trial unit {expected.name}')
    inode = cgroup_inode(CGROUP / str(expected).lstrip('/'))
    require(inode is not None, f'could not snapshot the trial cgroup {expected}')
    return dict(data, cgroup_inode=inode)


def finish_phase_a(workspace, record, manager, units, children, pidfds, completed):
    deadline = time.monotonic() + PHASE_A_CLEANUP_SECONDS
    cleanup = []
    observed = {}
    tracked = {(item['pid'], item['start_ticks'])
               for boundary in ('first', 'last') for role in ('agent', 'app')
               for item in record.get(boundary, {}).get(role, {}).get('pids', [])}
    try:
        pid, ticks, invocation = (workspace / 'slice-ready').read_text().split()
        require(pid.isdecimal() and int(pid) > 0 and ticks.isdecimal() and
                re.fullmatch(r'[a-fA-F0-9]{32}', invocation) and int(invocation, 16) != 0,
                'cleanup could not verify the setup service readiness evidence')
        tracked.add((int(pid), int(ticks)))
        observed[manager / 'app.slice' / record['setup_unit']] = {'invocation': invocation}
    except FileNotFoundError:
        pass  # The expected setup and parent paths were registered before launch.
    except ERRORS as error:
        cleanup.append(str(error))
    if record['config']['app'] == 'chrome':
        try:
            desktop_scopes, chrome_pids = chrome_cleanup_resources(workspace, record, manager)
            units.update(desktop_scopes)
            tracked.update(chrome_pids)
        except ERRORS as error:
            cleanup.append(str(error))
    if not completed:
        for fd in pidfds:
            try:
                signal.pidfd_send_signal(fd, signal.SIGTERM)
            except ProcessLookupError:
                pass  # The original child already exited.
            except OSError as error:
                cleanup.append(str(error))
    try:
        await_phase_a_cleanup(units, tracked, children, deadline, observed=observed)
    except ERRORS as error:
        cleanup.append(str(error))
    finally:
        for child in children:
            child.poll()
    return cleanup


def phase_a_trial(workspace, record, weights):
    token = f'argbench{uuid.uuid4().hex[:16]}'
    parent = f'{token}.slice'
    setup = f'{token}setup.service'
    scopes = [f'{token}{role}.scope' for role in ('agent', 'app')]
    descriptions = [f'ARG benchmark {token} {role}' for role in ('agent', 'app')]
    record.update(scopes=scopes, parent_unit=parent, setup_unit=setup, expected_weights=weights)
    manager = Path(systemctl('show', '--property=ControlGroup', '--value'))
    require(manager.is_absolute() and '..' not in manager.parts and manager != Path('/'),
            'could not identify the user manager cgroup')
    parent_path, setup_path = manager / parent, manager / 'app.slice' / setup
    release = workspace / 'slice-release'
    children = []
    pidfds = []
    units = {setup_path: None, parent_path: None}
    completed = False
    try:
        start_trial_slice(workspace, setup, parent)
        units[setup_path] = cleanup_snapshot(setup_path)
        units[parent_path] = cleanup_snapshot(parent_path)
        for index, role in enumerate(('agent', 'app')):
            expected = parent_path / scopes[index]
            units[expected] = None
            command = ['systemd-run', '--user', '--scope', f'--unit={scopes[index]}', f'--slice={parent}',
                       f'--description={descriptions[index]}', f'--property=CPUWeight={weights[index]}']
            if role == 'app' and record['config']['app'] == 'chrome':
                command.append('--property=Delegate=yes')
            with (workspace / f'{role}.log').open('x') as log:
                child = subprocess.Popen([*command, '--', str(workspace / f'{role}-launch')],
                                         stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT)
            children.append(child)
            pidfds.append(os.pidfd_open(child.pid))
            try:
                await_file(workspace / f'{role}-ready.json', 35, child)
            finally:
                units[expected] = logged_scope(workspace, role, scopes[index], expected, descriptions[index], parent)
            snapshot = cleanup_snapshot(expected)
            prior = units[expected]
            require(snapshot['Description'] == descriptions[index] and snapshot['Slice'] == parent and
                    (prior is None or snapshot['InvocationID'] == prior['InvocationID']),
                    f'could not verify launch ownership or InvocationID of {scopes[index]}')
            units[expected] = snapshot
        release.touch()
        measure(workspace, record, scopes, weights, descriptions=descriptions)
        completed = True
    finally:
        cleanup = []
        try:
            try:
                release.touch(exist_ok=True)
            except OSError as error:
                cleanup.append(str(error))
            cleanup.extend(finish_phase_a(workspace, record, manager, units, children, pidfds, completed))
        finally:
            for fd in pidfds:
                os.close(fd)
        if cleanup:
            record['cleanup_errors'] = cleanup


def new_record(phase, experiment, policy, repeat, condition, config, env):
    return {'schema': 2, 'phase': phase, 'experiment': experiment, 'policy': policy, 'repeat': repeat,
            'condition': condition, 'config': config, 'environment': env,
            'created_utc': datetime.now(timezone.utc).isoformat(), 'status': 'ok', 'metrics': {},
            'metric_states': {}}


@contextmanager
def record_trial(workspace, record):
    try:
        yield
    except ERRORS as error:
        record.update(status='failed', error=str(error))
        incident(record, 'collector', str(error), ())
    except KeyboardInterrupt:
        record.update(status='failed', error='interrupted')
        raise
    except Exception as error:
        record.update(status='failed', error=str(error))
        raise
    finally:
        if record.get('cleanup_errors') and record['status'] == 'ok':
            record.update(status='partial', error='systemd cleanup could not be confirmed')
        recovering_responses = record['experiment'] == 'responsive' and 'worker_completion' not in record
        if recovering_responses:
            metrics = record.setdefault('metrics', {})
            if 'app_expected' not in metrics:
                try:
                    collect_chrome(workspace, record)
                except ERRORS as error:
                    exclude(record, LATENCY_FIELDS, str(error), invalid=True)
                    incident(record, 'Chrome recovery', str(error), LATENCY_FIELDS)
            if ('window' in record and 'agent_completed_jobs' not in metrics and
                    (workspace / 'agent-jobs.jsonl').exists()):
                try:
                    collect_gcc(workspace, record, record['window'])
                except ERRORS as error:
                    exclude(record, GCC_FIELDS, str(error), invalid=True)
                    incident(record, 'GCC recovery', str(error), GCC_FIELDS)
        if 'window' in record and 'worker_completion' not in record and record['experiment'] in EXPERIMENTS:
            record['worker_completion'] = done = {}
            for role in ('agent', 'app'):
                try:
                    done[role] = worker_completion(workspace / f'{role}-done.json')
                except ERRORS as error:
                    incident(record, role, str(error), ())
            check_worker_windows(record, record['window'], done)
        recovered_workload_metrics = recovering_responses and any(
            record['metrics'].get(key) is not None for key in LATENCY_FIELDS | set(GCC_FIELDS))
        if 'measurement_checks' in record or recovered_workload_metrics:
            reason = measurement_condition_failure(record)
            if reason:
                affected = (condition_dependent_metrics(record) if 'measurement_checks' in record
                            else LATENCY_FIELDS | set(GCC_FIELDS))
                exclude(record, affected, reason)
                incident(record, 'measurement conditions', reason, affected)
        if record['experiment'] == 'responsive' and record['config'].get('delay_ms'):
            reason = positive_control_failure(record, record['status'])
            set_metrics(record, {POSITIVE_CONTROL_FIELD: int(reason is None)}, reason=reason)
            if reason:
                incident(record, 'Chrome positive control', reason, (POSITIVE_CONTROL_FIELD,))
        default_reason = record.get('error', 'metric unavailable')
        expected = set(record['metrics'])
        if record['experiment'] in ('share', 'idle', 'responsive'):
            for role in ('agent', 'app'):
                expected.update((f'{role}_cpu_percent', f'{role}_observed_share_percent'))
                if record['config'].get(role) == 'spin':
                    expected.update((f'{role}_spin_iterations_per_s', f'{role}_worker_cpu_percent'))
                if record['experiment'] == 'share':
                    expected.update((f'{role}_theory_share_percent', f'{role}_worker_cpu_share_percent'))
        if record['experiment'] == 'responsive':
            expected.update(LATENCY_FIELDS | set(GCC_FIELDS))
        if record.get('controller_mode') in ('managed', 'idle'):
            expected.update(('controller_cpu_seconds', 'controller_cpu_percent',
                             'controller_rss_mean_mib', 'controller_rss_peak_mib'))
        exclude(record, expected - record['metric_states'].keys(), default_reason)
        write_json(workspace / 'trial.json', record)
        print(f'{workspace}: {record["status"]}' + (f' — {record["error"]}' if 'error' in record else ''), flush=True)


def phase_a(args):
    require(args.repeats >= 1, 'at least one repeat is required')
    policies = list(dict.fromkeys(args.policies))
    with exclusive_session(phase_a=True) as env:
        config = metadata(args)
        args.output.mkdir(mode=0o700)
        weights = presets(args.output, config['gcc'])
        weights['equal-weight'] = (DEFAULT_CPU_WEIGHT, DEFAULT_CPU_WEIGHT)
        random.Random(args.seed).shuffle(policies)
        schedule = [policies[index % len(policies):] + policies[:index % len(policies)]
                    for index in range(args.repeats)]
        write_json(args.output / 'schedule.json', {'seed': args.seed, 'policies_in_order': schedule,
                                                  'expected_weights': weights, 'environment': env})
        complete = True
        order = 0
        for repeat, sequence in enumerate(schedule, 1):
            for policy in sequence:
                order += 1
                workspace = args.output / f'{order:03}-{policy}'
                record = new_record('A', args.experiment, policy, repeat, config['condition'], config, env)
                record['order'] = order
                try:
                    prepare(workspace, config)
                except ERRORS as error:
                    if not workspace.is_dir():
                        raise
                    with record_trial(workspace, record):
                        raise error
                else:
                    with record_trial(workspace, record):
                        if 'source_revision' in config:
                            record['provenance'] = check_prepared(workspace)
                        phase_a_trial(workspace, record, weights[policy])
                complete &= record['status'] == 'ok'
                if record.get('cleanup_errors'):
                    return 1
    return 0 if complete else 1


def monitor_evidence(args):
    return {'state': args.monitor_state, 'observation': args.monitor_note, 'recorded_monotonic_ns': time.monotonic_ns()}


def observe(args):
    workspace = args.workspace
    require(not (workspace / 'window.json').exists() and not (workspace / 'trial.json').exists(),
            'this prepared workspace was already used')
    config = json.loads((workspace / 'config.json').read_text())
    require(config['cpu'] in os.sched_getaffinity(0), 'workload CPU is not allowed in this session')
    with exclusive_session() as env:
        record = new_record('B', config['experiment'], args.policy, args.repeat, config['condition'], config, env)
        record.update(controller_mode='managed', product_revision=args.product_revision,
                      monitor=monitor_evidence(args), product_evidence=args.run_evidence,
                      product_binary=str(args.arg_bin))
        with record_trial(workspace, record):
            record['provenance'] = check_prepared(workspace)
            record['product_binary_sha256'] = file_digest(args.arg_bin)
            weights = presets(workspace, config['gcc'])[args.policy]
            record['expected_weights'] = weights
            measure(workspace, record, (args.agent_scope, args.app_scope), weights,
                    main=(args.agent_pid, args.app_pid), controller=(args.controller_pid, args.arg_bin))
    return 0 if record['status'] == 'ok' else 1


def ordinary(args):
    with exclusive_session(phase_a=True) as env:
        config = metadata(args)
        workspace = args.output
        prepare(workspace, config)
        record = new_record('B', args.experiment, 'ordinary', args.repeat, config['condition'], config, env)
        record.update(product_revision=args.product_revision, controller_mode='absent',
                      launch_cgroup=process(os.getpid())['cgroup'])
        with record_trial(workspace, record):
            record['provenance'] = check_prepared(workspace)
            children = []
            try:
                for role in ('agent', 'app'):
                    with (workspace / f'{role}.log').open('x') as log:
                        child = subprocess.Popen([str(workspace / f'{role}-launch')], stdout=log,
                                                 stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL)
                    children.append(child)
                    await_file(workspace / f'{role}-ready.json', 35, child)
                measure(workspace, record, None, None)
            finally:
                for child in reversed(children):
                    if child.poll() is None:
                        try:
                            child.wait(timeout=1)
                        except subprocess.TimeoutExpired:
                            child.terminate()
                            child.wait(timeout=8)
    return 0 if record['status'] == 'ok' else 1


def idle_controller(args):
    require(math.isfinite(args.seconds) and 1 <= args.seconds <= 3600, 'overhead seconds must be in [1, 3600]')
    require(math.isfinite(args.warmup) and 1 <= args.warmup <= 600, 'overhead warmup must be in [1, 600]')
    with exclusive_session() as env:
        workspace = args.output
        workspace.mkdir(mode=0o700)
        record = new_record('B', 'overhead', 'none', args.repeat, 'controller-idle',
                            {'seconds': args.seconds, 'warmup_s': args.warmup}, env)
        record.update(controller_mode='idle', product_revision=args.product_revision, monitor=monitor_evidence(args),
                      product_binary=str(args.arg_bin))
        with record_trial(workspace, record):
            record['provenance'] = provenance()
            record['product_binary_sha256'] = file_digest(args.arg_bin)
            parent = unit('arg.slice')
            path = CGROUP / parent['ControlGroup'].lstrip('/')
            require(parent['Transient'] == 'yes' and parent['Description'] == f'ARG uid-{os.getuid()} arg.slice',
                    'expected ARG-owned parent slice')
            sleep_until(time.monotonic_ns() + round(args.warmup * SECOND))
            start = time.monotonic_ns()
            end = start + round(args.seconds * SECOND)
            record['window'] = {'start_ns': start, 'end_ns': end}
            for deadline in [*range(start, end - 50_000_000, SECOND), end]:
                sleep_until(deadline)
                require(not members(path), 'ARG managed processes appeared during the idle measurement')
                observe_controller(record, args.controller_pid, args.arg_bin, deadline, {'parent': str(path)})
            require(parent == unit('arg.slice'), 'ARG parent changed during the idle measurement')
            collect_controller(record, record['window'])
    return 0 if record['status'] == 'ok' else 1


def workspace_path(path):
    return Path(path).expanduser().resolve()


def positive(value):
    number = int(value)
    if number < 1:
        raise argparse.ArgumentTypeError('expected a positive integer')
    return number


def git_sha(value):
    if not re.fullmatch(r'(?:[a-fA-F0-9]{40}|[a-fA-F0-9]{64})', value):
        raise argparse.ArgumentTypeError('expected a full Git object ID')
    return value.lower()


def workload_options(parser):
    parser.add_argument('experiment', choices=EXPERIMENTS)
    parser.add_argument('--cpu', type=int, required=True)
    parser.add_argument('--seconds', type=float, default=30)
    parser.add_argument('--warmup', type=float, default=5)
    parser.add_argument('--chrome', default='google-chrome')
    parser.add_argument('--interval', type=float, default=0.8)
    parser.add_argument('--delay-ms', type=float, default=0, help='inject a local page stall for a separate positive control')


def product_options(parser):
    parser.add_argument('--controller-pid', type=positive, required=True)
    parser.add_argument('--arg-bin', type=workspace_path, required=True)
    parser.add_argument('--product-revision', type=git_sha, required=True)
    parser.add_argument('--monitor-state', choices=('available', 'warming-up', 'unavailable'), required=True)
    parser.add_argument('--monitor-note', required=True, help='observed Monitor counters or reason for unavailable state')
    parser.add_argument('--repeat', type=positive, default=1)


def exclusive_option(parser):
    parser.add_argument('--exclusive', action='store_true', required=True,
                        help='confirm this account has no overlapping ARG/systemd tests or high-load tasks')


def cli():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest='command', required=True)
    commands.add_parser('preflight', help='read the local systemd and cgroup environment')
    phase = commands.add_parser('phase-a', help='run independent sibling-scope experiments')
    workload_options(phase)
    exclusive_option(phase)
    phase.add_argument('--output', type=workspace_path, required=True)
    phase.add_argument('--policies', choices=POLICIES, nargs='+', default=POLICIES)
    phase.add_argument('--repeats', type=positive, default=3)
    phase.add_argument('--seed', type=int, default=24)
    preparation = commands.add_parser('prepare', help='create one workspace and launchers for actual ARG Run')
    workload_options(preparation)
    preparation.add_argument('--output', type=workspace_path, required=True)
    product = commands.add_parser('observe', help='measure a prepared trial in actual ARG-managed scopes')
    exclusive_option(product)
    product_options(product)
    product.add_argument('--workspace', type=workspace_path, required=True)
    product.add_argument('--agent-pid', type=positive, required=True)
    product.add_argument('--app-pid', type=positive, required=True)
    product.add_argument('--agent-scope', required=True)
    product.add_argument('--app-scope', required=True)
    product.add_argument('--policy', choices=POLICIES[1:], required=True)
    product.add_argument('--run-evidence', required=True, help='observed Run and Applied evidence from the product UI')
    baseline = commands.add_parser('ordinary', help='measure ordinary launches without ARG or new scopes')
    workload_options(baseline)
    exclusive_option(baseline)
    baseline.add_argument('--output', type=workspace_path, required=True)
    baseline.add_argument('--repeat', type=positive, default=1)
    baseline.add_argument('--product-revision', type=git_sha, required=True,
                          help='reference ARG Git SHA; no product is launched')
    idle = commands.add_parser('overhead', help='sample a live Controller without managed programs')
    exclusive_option(idle)
    product_options(idle)
    idle.add_argument('--output', type=workspace_path, required=True)
    idle.add_argument('--seconds', type=float, default=30)
    idle.add_argument('--warmup', type=float, default=5)
    export = commands.add_parser('summarize', help='export graph-ready CSVs from untouched trial records')
    export.add_argument('inputs', type=workspace_path, nargs='+')
    export.add_argument('--output', type=workspace_path, required=True)
    args = parser.parse_args()
    if args.command == 'phase-a':
        return phase_a(args)
    if args.command == 'observe':
        return observe(args)
    if args.command == 'ordinary':
        return ordinary(args)
    if args.command == 'overhead':
        return idle_controller(args)
    if args.command == 'prepare':
        prepare(args.output, metadata(args))
    elif args.command == 'preflight':
        print(json.dumps(preflight(), indent=2))
    else:
        summarize(args.inputs, args.output)
    return 0


if __name__ == '__main__':
    try:
        sys.exit(cli())
    except ERRORS as error:
        sys.exit(str(error))
    except KeyboardInterrupt:
        sys.exit(130)

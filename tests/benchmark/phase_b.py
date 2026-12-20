#!/usr/bin/env python3
"""Issue #24 Phase B: measure the real ARG product without changing its cgroups."""

import argparse
from collections import defaultdict
import csv
import fcntl
import json
import math
import os
from pathlib import Path
import re
import statistics
import subprocess
import sys
import threading
import time
import tomllib

from benchmark import file_digest, preflight
from evidence import below, counters, members, require, settings, systemctl
from phase_b_agent import LocalAgent, bind_worker
from phase_b_host import (POLICIES, ROLES, SLICES, check_weights, chrome_profile, descends, group_path,
                          inventory, managed_groups, matches, no_arg, original_gone, process_state,
                          read_command, runtime_lock, validate_main, verify_roles)
from phase_b_input import ChromeWindow, PageState, page_sample, serve
from results import controller_metrics, digest, job_metrics, latency_metrics, spin_metrics
from workload import await_file, sleep_until, write_json


HERE = Path(__file__).resolve().parent
HEAD = '1667fcc060f4b2cc597f73b61de9fe5fa3bce910'
MASKS = ((2, 4), (2, 4, 6, 8), (2,))
CPU_PROFILES = {'wslg': MASKS, 'utm-6vcpu': ((2, 4), (1, 2, 4, 5), (2,))}
DEFAULT_CODEX = Path('/usr/local/bin/codex')
EXPERIMENTS = {
    'share': ROLES, 'responsive': ROLES, 'idle': ROLES, 'switch': ROLES,
    'agent-only': ('agent',), 'app-only': ('app',), 'controller-idle': (),
}
WEB = ('share', 'responsive', 'switch', 'app-only')
SECOND = 1_000_000_000
CONDITIONS = ('no-arg', *POLICIES)
TRANSITIONS = ('balanced', 'app', 'agent', 'balanced')
CODEX_CONFIG = """model = "benchmark-offline"
model_provider = "arg_benchmark"
check_for_update_on_startup = false
[features]
in_app_updates = false
[model_providers.arg_benchmark]
name = "ARG benchmark local only"
base_url = "http://127.0.0.1:1/v1"
wire_api = "responses"
requires_openai_auth = false
[analytics]
enabled = false
"""


def read_json(path):
    return json.loads(path.read_text())


def append(path, row):
    with path.open('a') as stream:
        stream.write(json.dumps(row) + '\n')


def stage(path):
    path = Path(path).resolve()
    if not re.fullmatch(r'/[A-Za-z0-9/_.-]+', str(path)):
        raise argparse.ArgumentTypeError('use a simple absolute trial path without whitespace')
    return path


def verify_config(root):
    config = read_json(root / 'config.json')
    source = source_hashes()
    require(config['source'] == source, 'Phase B source changed after preparation')
    for path, sha in config['artifacts'].items():
        require(file_digest(root / path) == sha, f'prepared artifact changed: {path}')
    verify_codex_config(root / 'codex/config.toml')
    return config


def verify_codex_config(path):
    parsed = tomllib.loads(path.read_text())
    # The installed UI writes this display preference at first startup.
    tui = parsed.pop('tui', {})
    require(tui in ({}, {'screen_reader_detection_done': True})
            and parsed == tomllib.loads(CODEX_CONFIG), 'isolated Codex execution preferences changed')


def source_hashes():
    names = ('phase_b.py', 'phase_b_host.py', 'phase_b_work.py', 'phase_b_input.py', 'phase_b_page.html', 'phase_b_agent.py', 'phase_b_gcc_guard.c', 'chrome_probe.py',
             'benchmark.py', 'evidence.py', 'results.py', 'workload.py', 'spin.c')
    return {name: file_digest(HERE / name) for name in names}


def cpu_plan(cpus, profile='wslg'):
    allowed = os.sched_getaffinity(0)
    require(tuple(cpus) in CPU_PROFILES[profile] and set(cpus) <= allowed,
            'requested CPU mask is unavailable for this pilot profile')
    siblings = {}
    for cpu in cpus:
        value = (Path('/sys/devices/system/cpu') / f'cpu{cpu}/topology/thread_siblings_list').read_text()
        ids = set()
        for part in value.strip().split(','):
            first, _, last = part.partition('-')
            ids.update(range(int(first), int(last or first) + 1))
        siblings[cpu] = sorted(ids)
    require(all(set(cpus).intersection(values) == {cpu} for cpu, values in siblings.items()),
            'the requested CPUs share an SMT core')
    observers = sorted(allowed - set().union(*(set(ids) for ids in siblings.values())))
    require(observers, 'no observer CPUs outside the selected cores')
    return {'workload': cpus, 'observer': observers, 'thread_siblings': siblings}


def prepare(args):
    root = args.root
    require(root.parent.is_dir() and root.parent.stat().st_uid == os.getuid()
            and not root.parent.stat().st_mode & 0o077, 'use a private series directory (mode 0700)')
    require(1 <= args.warmup <= 60 and 1 <= args.seconds <= 120 and 0 <= args.delay <= 150,
            'invalid warmup, duration or injected delay')
    require(args.repeat >= 1, 'repeat must be positive')
    require(args.purpose != 'main' or (args.warmup, args.seconds, args.delay) == (5, 30, 0),
            'main uses a 5-second warm-up and 30-second measurement without injected delay')
    require(not args.delay or args.experiment == 'responsive' and args.condition == 'balanced' and args.seconds == 30,
            'positive control requires Balanced responsive with a 30-second window')
    require(args.condition != 'no-arg' or args.experiment not in ('switch', 'controller-idle'),
            'this experiment requires the actual Controller')
    require(args.experiment != 'switch' or args.condition == 'balanced', 'switch starts in Balanced')
    cpu_plan(args.cpus, args.host_profile)
    if args.codex_bin is not None:
        require(args.codex_bin.is_absolute() and args.codex_bin.name == 'codex'
                and args.codex_bin.is_file() and os.access(args.codex_bin, os.X_OK),
                'provide the absolute path of an executable named codex')
    root.mkdir(mode=0o700)
    for name in ('home', 'state', 'data', 'config', 'cache', 'codex'):
        (root / name).mkdir(mode=0o700)
    (root / 'codex/config.toml').write_text(CODEX_CONFIG)
    if args.condition == 'no-arg' and 'app' in EXPERIMENTS[args.experiment]:
        (root / 'chrome-profile').mkdir(mode=0o700)
    for source, executable in (('spin.c', 'spin'), ('phase_b_gcc_guard.c', 'gcc-guard')):
        subprocess.run(['/usr/bin/gcc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-O2',
                        str(HERE / source), '-o', str(root / executable)], check=True)
    # Same translation unit as the original fixed GCC workload, with one output per queue.
    with (root / 'compile-input.c').open('x') as output:
        output.write('#include <stdint.h>\n')
        for index in range(256):
            output.write(f'uint64_t operation_{index}(uint64_t x) {{\n'
                         f'    for (unsigned i = 0; i < {index + 8}; ++i)\n'
                         f'        x = (x ^ (x >> 7)) * UINT64_C({index * 2 + 3}) + i;\n'
                         '    return x;\n}\n')
    write_json(root / 'config.json', {
        'revision': HEAD, 'purpose': args.purpose, 'experiment': args.experiment, 'condition': args.condition,
        'cpus': args.cpus, 'warmup': args.warmup, 'seconds': args.seconds, 'interval_ns': 800_000_000,
        'host_profile': args.host_profile, 'codex_bin': str(args.codex_bin or DEFAULT_CODEX),
        'delay_ms': args.delay, 'repeat': args.repeat, 'source': source_hashes(),
        'artifacts': {name: file_digest(root / name) for name in ('spin', 'compile-input.c', 'gcc-guard')},
    })


def prior_clean(root):
    for directory in root.parent.iterdir():
        if directory != root and (directory / 'started.json').exists():
            cleanup = directory / 'cleanup.json'
            require(cleanup.is_file() and read_json(cleanup)['ok'],
                    f'previous trial has no confirmed cleanup: {directory}')


def launch(args):
    root = args.root
    config = verify_config(root)
    prior_clean(root)
    require(not (root / 'trial.json').exists(), 'this trial already has a result')
    codex_bin = Path(config.get('codex_bin', str(DEFAULT_CODEX)))
    path = '/usr/local/bin:/usr/bin:/bin'
    if codex_bin != DEFAULT_CODEX:
        path = f'{codex_bin.parent}:{path}'
    env = {key: os.environ[key] for key in ('DISPLAY', 'WAYLAND_DISPLAY', 'DBUS_SESSION_BUS_ADDRESS',
           'XDG_RUNTIME_DIR', 'XAUTHORITY', 'TERM', 'LANG') if key in os.environ}
    env.update(HOME=str(root / 'home'), XDG_STATE_HOME=str(root / 'state'), XDG_DATA_HOME=str(root / 'data'),
               XDG_CONFIG_HOME=str(root / 'config'), XDG_CACHE_HOME=str(root / 'cache'),
               CODEX_HOME=str(root / 'codex'), PATH=path)
    if config['condition'] == 'no-arg':
        no_arg()
        require(args.role in EXPERIMENTS[config['experiment']], 'select an ordinary Agent or App role')
        if args.role == 'agent':
            argv = ['/usr/bin/xterm', '-T', 'ARG Phase B ordinary Codex', '-e', str(codex_bin)]
        else:
            argv = ['/usr/bin/google-chrome', f'--user-data-dir={root / "chrome-profile"}',
                    '--no-first-run', '--no-default-browser-check', '--new-window', 'https://www.google.com/']
    else:
        no_arg()
        require(args.role == 'controller' and args.arg_bin, 'provide the clean product binary')
        argv = [str(args.arg_bin.resolve(strict=True))]
        os.sched_setaffinity(0, set(cpu_plan(config['cpus'], config.get('host_profile', 'wslg'))['observer']))
    os.chdir(root / 'home')
    os.execve(argv[0], argv, env)


def timeline(config, now):
    warmup, duration = (round(config[name] * SECOND) for name in ('warmup', 'seconds'))
    switch = config['experiment'] == 'switch'
    sequence = TRANSITIONS if switch else (config['condition'],)
    cursor = now + SECOND
    windows = []
    for index, policy in enumerate(sequence):
        settle = 12 * SECOND if index else 0
        start = cursor + settle + warmup
        windows.append({'index': index, 'policy': policy, 'start_ns': start,
                        'end_ns': start + duration, 'transition_start_ns': cursor})
        cursor = start + duration + SECOND
    return windows, {'warmup_ns': now + SECOND, 'start_ns': windows[0]['start_ns'],
                     'end_ns': windows[-1]['end_ns'], 'stop_ns': cursor}


def eligible_bins(values, target=85):
    return len(values) == 5 and sum(value >= target for value in values) >= 4


def contention(experiment, capacity, progress, pressure):
    if experiment in ('agent-only', 'app-only'):
        role = EXPERIMENTS[experiment][0]
        return eligible_bins(capacity[role]) and all(progress[role])
    if experiment in ('share', 'responsive', 'switch'):
        combined = [a + b for a, b in zip(capacity['agent'], capacity['app'], strict=True)]
        return eligible_bins(combined) and all(
            all(progress[role]) and sum(delta > 0 for delta in pressure[role]) >= 4 for role in ROLES)
    return None


def normalized(first, last, cpus):
    elapsed = (last['read_before_ns'] + last['read_after_ns'] -
               first['read_before_ns'] - first['read_after_ns']) / (2 * SECOND)
    delta = last['cpu_stat']['usage_usec'] - first['cpu_stat']['usage_usec']
    require(first['inode'] == last['inode'] and delta >= 0 and elapsed > 0, 'CPU counter or identity changed')
    unit_cpu = delta / (10_000 * elapsed)
    return {'time_usec': delta, 'seconds': elapsed, 'one_cpu_percent': unit_cpu,
            'capacity_percent': unit_cpu / cpus}


def pressure_counter(path):
    pressure = (path / 'cpu.pressure').read_text()
    match = re.search(r'^some .*\btotal=(\d+)$', pressure, re.M)
    require(match, f'{path} lacks CPU PSI some total')
    return int(match[1])


def renderer_evidence(items):
    renderers = {}
    for item in items:
        if Path(item['exe']).name != 'chrome':
            continue
        try:
            if not re.search(r'(?:^|[\x00 ])--type=renderer(?:[\x00 ]|$)', read_command(item['pid'])):
                continue
            task = Path('/proc') / str(item['pid']) / 'task'
            workers = []
            for tid in item['threads']:
                try:
                    if (task / str(tid) / 'comm').read_text().strip().startswith('DedicatedWorker'):
                        workers.append(tid)
                except FileNotFoundError:
                    continue
            if matches(item):
                renderers[item['pid']] = {'start_ticks': item['start_ticks'],
                                          'dedicated_worker_tids': workers}
        except (FileNotFoundError, ProcessLookupError):
            continue
    require(renderers, 'no live Chrome renderer was verified for the active local page')
    return renderers


def agent_progress(root, previous, current, members_by_role, worker):
    # GCC progress is counted using queue logs plus CPU ticks of the same native descendants.
    # This permits a long compile spanning a bin without treating an idle process as progress.
    candidates = {}
    for item in members_by_role:
        if Path(item['exe']).name not in ('spin', 'cc1', 'as', 'gcc', 'x86_64-linux-gnu-gcc-13'):
            continue
        try:
            if descends(item['pid'], worker):
                candidates[item['pid']] = item
        except (FileNotFoundError, ProcessLookupError):
            continue
    progressed = {item['pid'] for item in candidates.values() if
                  item['pid'] in previous and item['start_ticks'] == previous[item['pid']]['start_ticks']
                  and item['cpu_ticks'] > previous[item['pid']]['cpu_ticks']}
    jobs = sum(1 for path in root.glob('gcc-*/jobs.jsonl')
               for line in path.read_text().splitlines(keepends=True) if line.endswith('\n')
               and previous['_time'] < json.loads(line)['end_ns'] <= current)
    return bool(progressed or jobs)


def metrics_for_window(window, boundaries, config, bindings, rows):
    count = len(config['cpus'])
    result, capacity, pressure, progress = {}, {}, {}, {}
    for role in bindings:
        progress[role] = [b['progress'][role] for b in boundaries[1:]]
        if config['condition'] == 'no-arg':
            continue
        points = [b['cpu'][role] for b in boundaries]
        capacity[role] = [normalized(a, b, count)['capacity_percent'] for a, b in zip(points, points[1:])]
        pressure[role] = [b['pressure'][role] - a['pressure'][role] for a, b in zip(boundaries, boundaries[1:])]
        require(all(delta >= 0 for delta in pressure[role]), f'{role} CPU PSI went backwards')
        statistics_ = normalized(points[0], points[-1], count)
        result.update({f'{role}_{key}': value for key, value in statistics_.items()})
    total = sum(result.get(f'{role}_time_usec', 0) for role in ROLES)
    if total and len(bindings) == 2:
        for role in ROLES:
            result[f'{role}_share_percent'] = result[f'{role}_time_usec'] * 100 / total
    if config['condition'] != 'no-arg' and (mode := config['experiment']) != 'controller-idle':
        result['_contention_eligible'] = contention(mode, capacity, progress, pressure)
        if mode == 'idle':
            result['_idle_verified'] = max(capacity['app']) < 1 and all(progress['agent'])
    result['_progress'] = progress
    result['_bins'] = capacity
    result['_psi_usec'] = pressure
    if config['experiment'] == 'responsive':
        interval = config['interval_ns']
        expected = (window['end_ns'] - window['start_ns']) // interval
        timing = latency_metrics(rows, expected, start_ns=window['start_ns'], interval_ns=interval)
        result.update(timing)
        result['_latency_comparable'] = bool(expected and timing['app_samples'] * 100 >= expected * 99
                                              and not any(row.get('abort') for row in rows))
        if config['delay_ms']:
            result['app_positive_control_pass'] = int(
                result['_latency_comparable'] and expected == timing['app_samples'] == 37
                and timing['app_p95_ms'] >= 120 and result.get('_contention_eligible') is True)
    if boundaries[0].get('controller'):
        result.update(controller_metrics([b['controller'] for b in boundaries]))
    return result


def collect_jobs(root, segments, cpus, expected_cgroup):
    jobs = [row for path in sorted(root.glob('gcc-*/jobs.jsonl'))
            for row in map(json.loads, path.read_text().splitlines())]
    for row in jobs:
        queue = row['queue']
        require(type(queue) is int and 0 <= queue < len(cpus) and row['cpu'] == cpus[queue],
                'GCC job queue or CPU changed')
        if row['status'] == 'ok':
            require(row['cgroup'] == expected_cgroup and
                    {line[3] for line in row['compiler_stages'] if int(line[2]) == cpus[queue]} >= {'cc1', 'as'},
                    'GCC job is missing compiler placement evidence')
    for segment in segments:
        window = segment['window']
        queues = {row['queue'] for row in jobs if row['status'] == 'ok'
                  and row['start_ns'] < window['end_ns'] and row['end_ns'] > window['start_ns']}
        segment['metrics'].update(job_metrics(jobs, window), _gcc_queues=sorted(queues))


def collect_spin(root, segment, cpus, expected_cgroup):
    window = segment['window']
    total_ns = 0
    for queue, cpu in enumerate(cpus):
        item = read_json(root / f'spin-{queue}-pid.json')
        stats = read_json(root / f'spin-{queue}.json')
        require(item['cgroup'] == expected_cgroup and item['cpu'] == cpu and all(stats['bins']),
                'C worker identity, placement, or progress was not verified')
        spin_metrics('agent', stats, window)
        total_ns += stats['cpu_ns']
    one_cpu = total_ns * 100 / (window['end_ns'] - window['start_ns'])
    segment['metrics'].update(agent_c_worker_one_cpu_percent=one_cpu,
                              agent_c_worker_capacity_percent=one_cpu / len(cpus))


def controller_sample(controller):
    sample = process_state(controller['pid'])
    require(matches(controller), 'Controller identity changed')
    return {**sample, 'ticks_per_second': os.sysconf('SC_CLK_TCK')}


def confirmations(root, window, config):
    index, policy = window['index'], window['policy']
    if config['condition'] == 'no-arg':
        return None
    if index == 0:
        record = read_json(root / 'started.json')
        return record['tui']
    confirm = read_json(root / f'policy-{index}.json')
    require(confirm['policy'] == policy and window['transition_start_ns'] <= confirm['time_ns'] <= window['start_ns'],
            f'{policy}: missing or late product policy confirmation')
    return confirm


def measure_window(root, config, runtime, window):
    bindings, groups, controller, cpus, state, source = runtime
    start, end = window['start_ns'], window['end_ns']
    rows = []
    errors = []
    stop = threading.Event()

    def input_rows():
        interval = config['interval_ns']
        for i in range((end - start) // interval):
            planned = start + i * interval
            sleep_until(planned)
            if stop.is_set():
                return
            row = {'phase': 'measurement', 'sample_id': i, 'planned_ns': planned}
            try:
                if rows and (rows[-1].get('abort') or rows[-1].get('reason') == 'prior input uncertain'):
                    row.update(status='missing', reason='prior input uncertain')
                else:
                    def verify():
                        item = bindings['app']['main']
                        require(matches(item) and process_state(item['pid'])['cgroup'] == item['cgroup'],
                                'Chrome identity or cgroup changed')
                    row = page_sample(state, source, verify, row, planned + interval)
                rows.append(row)
                append(root / 'responses.jsonl', row)
            except (OSError, RuntimeError) as error:
                errors.append(str(error))
                return

    thread = None
    if config['experiment'] == 'responsive':
        thread = threading.Thread(target=input_rows, daemon=True)
    boundaries = []
    baseline = {}
    try:
        sleep_until(start)
        confirmation = confirmations(root, window, config)
        if thread:
            thread.start()
        for index in range(6):
            target = start + (end - start) * index // 5
            sleep_until(target)
            stamp = time.monotonic_ns()
            require(stamp - target <= 250_000_000, 'counter read missed its interval boundary')
            if groups is not None:
                actual = check_weights(groups, window['policy'])
            else:
                actual = None
            snapshot = {
                'index': index, 'target_ns': target, 'observed_ns': stamp, 'cpu': {}, 'pressure': {},
                'policy': actual, 'controller': controller_sample(controller) if controller else None,
            }
            if groups:
                for role in bindings:
                    path = group_path(groups[role])
                    snapshot['cpu'][role] = counters(path)
                    snapshot['pressure'][role] = pressure_counter(path)
                require(all(0 <= row['read_after_ns'] - target <= 250_000_000 for row in snapshot['cpu'].values()),
                        'CPU counter read missed its interval boundary')
            snapshot['processes'] = verify_roles(bindings, cpus, groups)
            progress = {}
            if 'agent' in bindings:
                running = snapshot['processes']['agent']
                progress['agent'] = bool(index and agent_progress(
                    root, baseline, stamp, running, bindings['agent']['workload']))
                baseline = {item['pid']: item for item in running}
                baseline['_time'] = stamp
            if state:
                with state.lock:
                    require(not state.error and state.seen is not None and stamp - state.seen < SECOND,
                            state.error or 'Chrome page heartbeat missing')
                    latest = state.report['progress']
                    require(state.report.get('visible') is True, 'benchmark page is hidden')
                old = boundaries[-1]['web_progress'] if index else latest
                require(all(a <= b for a, b in zip(old, latest, strict=True)), 'Web Worker progress reset')
                progress['app'] = all(b > a for a, b in zip(old, latest, strict=True))
                snapshot['web_progress'] = latest
                snapshot['chrome_renderers'] = renderer_evidence(snapshot['processes']['app'])
            elif 'app' in bindings:
                progress['app'] = False
            snapshot['progress'] = progress
            append(root / 'boundaries.jsonl', {**snapshot, 'segment': window['index']})
            boundaries.append(snapshot)
        if thread:
            thread.join(1)
            require(not thread.is_alive() and not errors, f'Chrome sampling failed: {errors}')
        evidence = metrics_for_window(window, boundaries, config, bindings, rows)
        return {'window': window, 'tui': confirmation, 'metrics': evidence}
    finally:
        stop.set()
        if thread and thread.is_alive():
            thread.join(1)


def record_versions(bindings, controller):
    result = {'gcc': subprocess.check_output(['/usr/bin/gcc', '-dumpfullversion'], text=True).strip()}
    for role, binding in bindings.items():
        binary = Path(binding['main']['exe'])
        result[f'{role}_binary_sha256'] = file_digest(binary)
        result[f'{role}_version'] = subprocess.check_output([binary, '--version'], text=True, timeout=10).strip()
    if controller:
        result['product_binary_sha256'] = file_digest(Path(controller['exe']))
    return result


def wait_for_chrome(root, state, source, record, timeout, *, activate=False, input_required=False):
    deadline = time.monotonic_ns() + timeout * SECOND
    activation = None
    if activate:
        try:
            source.request_activation()
            activation = 'requested'
        except RuntimeError as error:
            activation = str(error)
    while time.monotonic_ns() < deadline:
        x11 = source.focus_state()
        pointer = source.pointer_state() if input_required else None
        with state.lock:
            require(not state.error, state.error)
            page = state.report.copy()
            fresh = state.seen is not None and time.monotonic_ns() - state.seen < SECOND
        ready = bool(fresh and page.get('visibility_state') == 'visible' and page.get('visible')
                     and page.get('focus') and page.get('action_at_center') and x11['focused']
                     and (not input_required or (pointer['ready'] and page.get('action_under_pointer'))))
        report = {'ready': ready, 'x11': x11, 'page': page, 'fresh': fresh, 'activation': activation,
                  'pointer': pointer, 'observed_ns': time.monotonic_ns()}
        record['chrome_ready'] = report
        write_json(root / 'chrome-readiness.json', report)
        if ready:
            return
        time.sleep(.3)
    raise RuntimeError('local Chrome page did not become visible, focused, and unobscured'
                       + (' with the pointer over the test button' if input_required else ''))


def collect_trial(args, config, record):
    root = args.root
    roles = EXPERIMENTS[config['experiment']]
    managed = config['condition'] != 'no-arg'
    controller, groups, state, server, source = None, None, None, None, None
    cpus = set(config['cpus'])
    agent_connection = None
    if managed:
        require(args.controller_pid and args.arg_bin and args.note, 'provide actual Controller, binary and TUI evidence')
        controller = process_state(args.controller_pid)
        require(controller['exe'] == str(args.arg_bin.resolve(strict=True)), 'Controller executable does not match')
        require(not os.sched_getaffinity(controller['pid']) & cpus, 'launch Controller on observer CPUs')
        groups = managed_groups()
        record['initial_weights'] = check_weights(groups, config['condition'])
    else:
        require(not args.controller_pid and not args.arg_bin, 'ordinary launch cannot include ARG')
        record['empty_arg_slices'] = no_arg()
    pids = {'agent': args.agent_pid, 'app': args.app_pid}
    require({role for role, pid in pids.items() if pid} == set(roles), 'PIDs do not match this experiment')
    bindings = {role: validate_main(role, pids[role], controller, root / 'chrome-profile') for role in roles}
    if 'agent' in bindings:
        bindings['agent']['codex_home'] = str(root / 'codex')
    if 'app' in bindings:
        bindings['app']['app_config'] = str(root / 'config')
    if managed:
        expected = {bindings[role]['scope']['Id'] for role in roles}
        observed = {name for name in inventory() if name.endswith('.scope')}
        require(expected == observed, f'expected only this trial’s managed scopes: {observed}')
        for role in set(ROLES) - set(roles):
            require(not members(group_path(groups[role])), f'expected empty {role} slice')
    record['bindings'] = bindings
    record['controller_identity'] = controller
    write_json(root / 'binding.json', {'roles': bindings, 'controller': controller})
    record['versions'] = record_versions(bindings, controller)
    # Only already verified program families are eligible for affinity setup.
    record['affinity_setup'] = verify_roles(bindings, cpus, groups, pin=True)
    try:
        if config['experiment'] in WEB:
            require(args.window, 'provide the verified Chrome X11 window ID')
            source = ChromeWindow(args.window, pids['app'])
            source.check_owner()
            workers = len(cpus)
            state = PageState(workers, config['delay_ms'])
            server, url = serve(workers, config['delay_ms'], state)
            record['input_method'] = 'X11 XTEST click, trusted DOM click handler entry to next RAF'
            record['chrome_window'] = {'id': args.window, 'pid': pids['app'], 'url': url}
            write_json(root / 'chrome-window.json', record['chrome_window'])
            print(f'Open this URL in the verified test Chrome and keep its page focused: {url}', flush=True)
            input_required = config['experiment'] == 'responsive'
            if input_required:
                print('Leave the pointer over the large test button and release all buttons.', flush=True)
            wait_for_chrome(root, state, source, record, args.focus_timeout,
                            activate=args.activate_test_window, input_required=input_required)
        if 'agent' in roles:
            agent = bindings['agent']
            await_file(root / 'codex/app-server-control/app-server-control.sock', 20)
            deadline = time.monotonic_ns() + 5 * SECOND
            agent_connection = LocalAgent(root, agent['main'], deadline)
            agent['agent_peer'] = agent_connection.peer
            write_json(root / 'binding.json', {'roles': bindings, 'controller': controller})
            record['versions']['agent_peer_binary_sha256'] = file_digest(Path(agent_connection.peer['exe']))
            record['codex_config_sha256'] = file_digest(root / 'codex/config.toml')
            record['agent_delivery'] = 'Codex App Server command/exec, local UNIX WebSocket'
            verify_roles({'agent': agent}, cpus, groups, pin=True)
            _, duration = timeline(config, 0)
            budget = 120_000 + duration['stop_ns'] // 1_000_000
            agent_connection.start_workload(root, budget, time.monotonic_ns() + 5 * SECOND)
            ready = read_json(await_file(root / 'agent-ready.json', 15))
            worker = bind_worker(root, agent_connection.peer, ready)
            agent['workload'] = worker
            record['agent_workload'] = worker
        if state and 'agent' in roles:
            wait_for_chrome(root, state, source, record, 5, input_required=input_required)
        if not managed:
            record['empty_arg_slices_at_start'] = no_arg()
        else:
            check_weights(groups, config['condition'])
        # Verify strict affinity after startup and at every sample. No cgroup mutation is performed.
        record['prepared_members'] = verify_roles(bindings, cpus, groups)
        windows, workload = timeline(config, time.monotonic_ns())
        write_json(root / 'schedule.json', windows)
        write_json(root / 'work-window.json', workload)
        if state:
            sleep_until(workload['warmup_ns'])
            with state.lock:
                state.active = True
        runtime = bindings, groups, controller, cpus, state, source
        for window in windows:
            if window['index']:
                sleep_until(window['transition_start_ns'])
                print(f"Apply {window['policy']} in ARG and record it with confirm --index {window['index']}.",
                      flush=True)
            record['segments'].append(measure_window(root, config, runtime, window))
        if 'agent' in roles:
            done = read_json(await_file(root / 'agent-done.json', 15))
            if config['experiment'] in ('responsive', 'agent-only'):
                collect_jobs(root, record['segments'], config['cpus'], bindings['agent']['main']['cgroup'])
            elif config['experiment'] in ('share', 'idle'):
                collect_spin(root, record['segments'][0], config['cpus'], bindings['agent']['main']['cgroup'])
            record['agent_completion'] = done
            require(done['status'] == 'ok' and done['finished_ns'] >= windows[-1]['end_ns'],
                    'Agent workload failed or ended early')
            outcome = agent_connection.outcome(time.monotonic_ns() + 5 * SECOND)
            record['agent_command_exit'] = outcome.get('result', {}).get('exitCode')
            require(record['agent_command_exit'] == 0, f"Codex command/exec failed: {outcome.get('error')}")
        if not managed:
            no_arg()
    finally:
        if agent_connection:
            agent_connection.close()
        if state:
            with state.lock:
                state.active = False
                state.slot = None
        if server:
            server.shutdown()
            server.server_close()


def run(args):
    root = args.root
    config = verify_config(root)
    require(args.exclusive, 'reserve the Linux user and GUI for this trial')
    require(config['purpose'] == 'smoke' or args.independent_review, 'record completed independent review first')
    if config['condition'] != 'no-arg' and config['purpose'] != 'smoke':
        require(args.monitor_state, 'record whether the actual TUI Monitor screen is active')
    if config['purpose'] == 'main':
        selection = read_json(args.selection) if args.selection else {}
        require(selection.get('selected') == config['cpus']
                and selection.get('host_profile', 'wslg') == config.get('host_profile', 'wslg'),
                'main trial CPU mask must match the predeclared pilot selection')
        if config['experiment'] == 'responsive':
            require(args.positive_control, 'provide a completed Chrome positive control directory')
            positive_control(args.positive_control, config)
    fd = runtime_lock('arg-benchmark.lock', create=True)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        prior_clean(root)
        require(not (root / 'started.json').exists(), 'this trial already started')
        environment = preflight()
        plan = cpu_plan(config['cpus'], config.get('host_profile', 'wslg'))
        os.sched_setaffinity(0, set(plan['observer']))
        write_json(root / 'started.json', {'time_ns': time.monotonic_ns(), 'tui': args.note})
        record = {'phase': 'B-product', 'status': 'failed', 'config': config, 'environment': environment,
                  'cpu_plan': plan, 'independent_review': args.independent_review,
                  'monitor_state': args.monitor_state or 'unspecified', 'segments': []}
        try:
            collect_trial(args, config, record)
            record['status'] = 'ok'
        except (OSError, RuntimeError, ValueError, KeyError, subprocess.SubprocessError, KeyboardInterrupt) as error:
            record['error'] = str(error) or type(error).__name__
        finally:
            if config['experiment'] == 'responsive':
                try:
                    record['chrome_input_summary'] = chrome_input_summary(root, config, record)
                except (OSError, RuntimeError, ValueError, KeyError) as error:
                    record['chrome_input_summary'] = {'error': str(error)}
                    if record['status'] == 'ok':
                        record.update(status='failed', error='could not summarize Chrome input evidence')
            write_json(root / 'trial.json', record)
        print(record.get('error', 'Measurements captured. Confirm actual termination with finalize.'))
        return int(record['status'] != 'ok')
    finally:
        os.close(fd)


def chrome_input_summary(root, config, record):
    path = root / 'responses.jsonl'
    rows = [json.loads(line) for line in path.read_text().splitlines()] if path.exists() else []
    expected = config['seconds'] * SECOND // config['interval_ns']
    metrics = latency_metrics(rows, expected)
    return {**metrics, 'app_dispatched': sum('dispatch_end_ns' in row for row in rows),
            'app_trusted_inputs': sum(row.get('trusted') is True for row in rows),
            'window_armed': (root / 'schedule.json').exists(),
            'app_positive_control_pass': int(bool(config['delay_ms'] and record['status'] == 'ok'
                and record['segments'] and record['segments'][0]['metrics'].get('app_positive_control_pass')))}


def confirm(args):
    config = verify_config(args.root)
    require(config['experiment'] == 'switch' and 1 <= args.index < 4 and args.note,
            'expected switch index and applied TUI evidence')
    window = read_json(args.root / 'schedule.json')[args.index]
    now = time.monotonic_ns()
    require(window['transition_start_ns'] <= now < window['start_ns'], 'outside the planned transition interval')
    policy = window['policy']
    target = args.root / f'policy-{args.index}.json'
    data = {'time_ns': now, 'policy': policy, 'note': args.note, 'actual': check_weights(managed_groups(), policy)}
    with target.open('x') as stream:
        json.dump(data, stream)


def positive_control(root, config):
    control = read_json(root / 'trial.json')
    cleanup = read_json(root / 'cleanup.json')
    settings_ = control['config']
    require(control['status'] == 'ok' and cleanup['ok'] and control.get('independent_review')
            and (settings_['experiment'], settings_['condition'], settings_['delay_ms']) ==
                ('responsive', 'balanced', 150)
            and all(settings_[key] == config[key] for key in
                    ('cpus', 'source', 'warmup', 'seconds', 'interval_ns', 'revision'))
            and settings_.get('host_profile', 'wslg') == config.get('host_profile', 'wslg')
            and settings_.get('codex_bin', str(DEFAULT_CODEX)) == config.get('codex_bin', str(DEFAULT_CODEX))
            and len(control['segments']) == 1
            and control['segments'][0]['metrics'].get('app_positive_control_pass') == 1,
            'Chrome positive control did not pass under the same settings and verified cleanup')


def leftover_profile(binding):
    if not binding.get('profile'):
        return
    path = Path(binding['profile'])
    if binding.get('scope'):
        require(not path.exists() and not path.parent.exists(), f'product Chrome profile still exists: {path}')
    else:
        require(not (path / 'SingletonLock').is_symlink() and not (path / 'SingletonLock').exists(),
                'ordinary Chrome profile still has a SingletonLock')
    # Inspect browser process arguments for a helper with the exact isolated profile.
    for proc in Path('/proc').iterdir():
        if not proc.name.isdigit():
            continue
        try:
            if proc.stat().st_uid == os.getuid() and (proc / 'comm').read_text().strip().startswith('chrome'):
                require(str(path) not in read_command(int(proc.name)), f'isolated Chrome helper remains: {proc.name}')
        except (FileNotFoundError, ProcessLookupError):
            continue


def finalize(args):
    root = args.root
    require((root / 'started.json').exists() and args.note, 'provide the observed Stop/Exit result')
    event = {'time_ns': time.monotonic_ns(), 'stop_outcome': args.note, 'ok': False}
    try:
        binding = read_json(root / 'binding.json')
        known = {row['pid']: row for row in [b['main'] for b in binding['roles'].values()]}
        for role in binding['roles'].values():
            if peer := role.get('agent_peer'):
                known[peer['pid']] = peer
        if binding['controller']:
            known[binding['controller']['pid']] = binding['controller']
        path = root / 'boundaries.jsonl'
        if path.exists():
            for line in path.read_text().splitlines():
                snapshot = json.loads(line)
                for processes in snapshot['processes'].values():
                    for proc in processes:
                        known[proc['pid'], proc['start_ticks']] = proc
        require(all(original_gone(item) for item in known.values()), 'a recorded process identity remains')
        for scope in (b.get('scope') for b in binding['roles'].values()):
            if scope:
                row = dict(line.split('=', 1) for line in systemctl(
                    'show', '-p', 'Id', '-p', 'LoadState', '-p', 'ControlGroup', '-p', 'ActiveState',
                    '-p', 'InvocationID', '--', scope['Id']).splitlines())
                require(row['Id'] == scope['Id'] and row['LoadState'] == 'not-found'
                        and row['ActiveState'] == 'inactive' and not row['ControlGroup']
                        and not group_path(scope).exists(), f"original scope is present or ambiguous: {scope['Id']}")
        for app in binding['roles'].values():
            leftover_profile(app)
        event['empty_arg_slices'] = no_arg()
        event['ok'] = True
    except (OSError, RuntimeError, ValueError, KeyError, subprocess.SubprocessError) as error:
        event['reason'] = str(error)
    append(root / 'cleanup-attempts.jsonl', event)
    write_json(root / 'cleanup.json', event)
    print(event.get('reason', 'Original identities, workload scopes and Controller are gone.'))
    return int(not event['ok'])


def choose(directories, profile='wslg'):
    entries = []
    required = {'agent-only': (1,), 'app-only': (1,), 'responsive': (1, 2)}
    masks = CPU_PROFILES[profile]
    planned = {(mask, name, repeat) for mask in masks for name, repeats in required.items() for repeat in repeats}
    attempted = set()
    for root in directories:
        trial = read_json(root / 'trial.json')
        cleanup = (root / 'cleanup.json').exists() and read_json(root / 'cleanup.json')['ok']
        config = trial['config']
        key = (tuple(config['cpus']), config['experiment'], config['repeat'])
        require(key in planned and key not in attempted and config['purpose'] == 'pilot'
                and config['condition'] == 'balanced' and not config['delay_ms']
                and config.get('host_profile', 'wslg') == profile,
                'unexpected, repeated, or non-pilot input in CPU selection')
        attempted.add(key)
        results = [s['metrics'] for s in trial['segments']]
        valid = (config['purpose'] == 'pilot' and config['condition'] == 'balanced' and not config['delay_ms']
                 and config['experiment'] in required and config['seconds'] == 10 and config['warmup'] == 5
                 and trial['status'] == 'ok' and cleanup and len(results) == 1
                 and results[0].get('_contention_eligible') is True
                 and (config['experiment'] != 'responsive' or results[0].get('_latency_comparable')))
        entries.append({'trial': str(root), 'cpus': config['cpus'], 'experiment': config['experiment'],
                        'repeat': config['repeat'], 'status': trial['status'], 'cleanup': cleanup,
                        'reason': None if valid else (trial.get('error') or
                                   'pilot duration, workload, contention, cleanup, or sample criterion failed'),
                        'eligible': bool(valid)})
    require(attempted == planned, f'pilot schedule is incomplete: {sorted(planned - attempted)}')
    candidates = []
    for mask in masks:
        trials = [entry for entry in entries if tuple(entry['cpus']) == mask and entry['experiment'] in required]
        counts = {scenario: {entry['repeat'] for entry in trials if entry['experiment'] == scenario
                             and entry['eligible']} for scenario in required}
        passed = all(counts[scenario] == set(repeats) for scenario, repeats in required.items())
        candidates.append({'cpus': mask, 'eligible': passed,
                           'valid_repeats': {k: sorted(v) for k, v in counts.items()}})
    return {'host_profile': profile, 'selected': next((c['cpus'] for c in candidates if c['eligible']), None),
            'candidates': candidates, 'trials': entries}


def export(directories, output):
    records, grouped = [], defaultdict(list)
    output.mkdir(mode=0o700)
    for path in directories:
        trial = read_json(path / 'trial.json')
        cleanup = (path / 'cleanup.json').exists() and read_json(path / 'cleanup.json')['ok']
        config = trial['config']
        settings_ = {key: val for key, val in config.items() if key not in ('condition', 'repeat', 'artifacts')}
        settings_['compile_sha'] = config['artifacts']['compile-input.c']
        profile = digest([settings_, trial['environment'], trial['cpu_plan'], trial.get('input_method')])
        for part in trial['segments'] or [{'window': {}, 'metrics': {}}]:
            for key, val in part['metrics'].items() or [('trial', None)]:
                if key.startswith('_'):
                    continue
                reason = trial.get('error') or (None if cleanup else 'cleanup not confirmed')
                if trial['status'] != 'ok':
                    reason = reason or 'trial failed'
                if key in ('app_mean_ms', 'app_p95_ms') and not part['metrics'].get('_latency_comparable'):
                    reason = reason or 'input validation or 99% success failed'
                if key.startswith('agent_') and key in ('agent_jobs_per_s', 'agent_mean_job_ms'):
                    if (len(part['metrics'].get('_gcc_queues', [])) != len(config['cpus'])
                            or part['metrics'].get('agent_failed_jobs')):
                        reason = reason or 'GCC queues did not all progress or logged a failure'
                if key in ('agent_jobs_per_s', 'agent_mean_job_ms', 'app_mean_ms', 'app_p95_ms'):
                    progress = part['metrics'].get('_progress', {})
                    if config['experiment'] == 'responsive' and (
                            any(not all(progress.get(role, [False])) for role in ROLES)
                            or (config['condition'] != 'no-arg' and
                                not part['metrics'].get('_contention_eligible'))):
                        reason = reason or 'responsive trial sustained workload not verified'
                if (key.endswith('_share_percent') and config['experiment'] in ('share', 'responsive', 'switch')
                        and not part['metrics'].get('_contention_eligible')):
                    reason = reason or 'sustained contention not verified'
                if (key.startswith('agent_') and key.endswith(('cpu_percent', 'capacity_percent'))
                        and config['experiment'] == 'idle'
                        and config['condition'] != 'no-arg' and not part['metrics'].get('_idle_verified')):
                    reason = reason or 'App idleness or Agent work progress not verified'
                if key == 'app_positive_control_pass' and reason:
                    val = 0
                valid = type(val) in (int, float) and math.isfinite(val)
                row = dict(trial=str(path), phase='B-product', purpose=config['purpose'],
                           experiment=config['experiment'], cpus=','.join(map(str, config['cpus'])),
                           policy=part['window'].get('policy', config['condition']), repeat=config['repeat'],
                           segment=part['window'].get('index', 0), product_revision=config['revision'],
                           profile_sha=profile, executable_sha=digest(trial.get('versions', {})),
                           interval_ns=config['interval_ns'], delay_ms=config['delay_ms'],
                           monitor_state=trial.get('monitor_state', 'unspecified'),
                           metric=key, value=val, status=trial['status'], cleanup=cleanup, valid=valid,
                           comparable=valid and not reason, excluded_reason=reason or ('' if valid else 'no metric'))
                records.append(row)
                group_fields = ('phase', 'purpose', 'experiment', 'cpus', 'policy', 'segment',
                                'product_revision', 'profile_sha', 'executable_sha', 'interval_ns', 'delay_ms',
                                'monitor_state', 'metric')
                grouped[tuple(row[field] for field in group_fields)].append(row)
    require(records, 'no trials to export')
    with (output / 'trials.csv').open('x', newline='') as stream:
        writer = csv.DictWriter(stream, fieldnames=records[0])
        writer.writeheader()
        writer.writerows(records)
    with (output / 'summary.csv').open('x', newline='') as stream:
        writer = csv.writer(stream)
        writer.writerow([*group_fields, 'n', 'excluded', 'mean', 'sample_stdev'])
        for key, rows in sorted(grouped.items()):
            included = [row['value'] for row in rows if row['comparable']]
            writer.writerow([*key, len(included), len(rows) - len(included), statistics.fmean(included) if included
                             else '', statistics.stdev(included) if len(included) > 1 else ''])


def cli():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest='command', required=True)
    prep = commands.add_parser('prepare')
    prep.add_argument('--root', type=stage, required=True)
    prep.add_argument('--cpus', type=lambda value: list(map(int, value.split(','))), required=True)
    prep.add_argument('--host-profile', choices=CPU_PROFILES, default='wslg')
    prep.add_argument('--codex-bin', type=Path, help='absolute path to the trial Codex installation')
    prep.add_argument('--experiment', choices=EXPERIMENTS, required=True)
    prep.add_argument('--condition', choices=CONDITIONS, required=True)
    prep.add_argument('--purpose', choices=('smoke', 'pilot', 'main'), required=True)
    prep.add_argument('--warmup', type=int, default=5)
    prep.add_argument('--seconds', type=int, default=30)
    prep.add_argument('--delay', type=int, choices=(0, 150), default=0)
    prep.add_argument('--repeat', type=int, default=1)
    launch_command = commands.add_parser('launch')
    launch_command.add_argument('--root', type=stage, required=True)
    launch_command.add_argument('--role', choices=('controller', 'agent', 'app'), required=True)
    launch_command.add_argument('--arg-bin', type=Path)
    collect = commands.add_parser('run')
    collect.add_argument('--root', type=stage, required=True)
    collect.add_argument('--agent-pid', type=int)
    collect.add_argument('--app-pid', type=int)
    collect.add_argument('--controller-pid', type=int)
    collect.add_argument('--arg-bin', type=Path)
    collect.add_argument('--window', type=lambda value: int(value, 0))
    collect.add_argument('--focus-timeout', type=int, choices=range(1, 601), default=75,
                         metavar='SECONDS', help='bounded readiness wait between 1 and 600 seconds')
    collect.add_argument('--activate-test-window', action='store_true',
                         help='request activation of the verified Chrome window once')
    collect.add_argument('--note', help='actual Run, Applied and Monitor observations')
    collect.add_argument('--monitor-state', choices=('active', 'inactive'))
    collect.add_argument('--independent-review')
    collect.add_argument('--selection', type=Path)
    collect.add_argument('--positive-control', type=stage)
    collect.add_argument('--exclusive', action='store_true', required=True)
    marker = commands.add_parser('confirm')
    marker.add_argument('--root', type=stage, required=True)
    marker.add_argument('--index', type=int, required=True)
    marker.add_argument('--note', required=True)
    cleanup = commands.add_parser('finalize')
    cleanup.add_argument('--root', type=stage, required=True)
    cleanup.add_argument('--note', required=True)
    for name in ('select', 'summarize'):
        command = commands.add_parser(name)
        command.add_argument('trials', type=stage, nargs='+')
        command.add_argument('--output', type=stage, required=True)
        if name == 'select':
            command.add_argument('--host-profile', choices=CPU_PROFILES, default='wslg')
    args = parser.parse_args()
    handlers = {'prepare': prepare, 'run': run, 'finalize': finalize, 'launch': launch, 'confirm': confirm}
    try:
        if args.command == 'select':
            with args.output.open('x') as stream:
                json.dump(choose(args.trials, args.host_profile), stream, indent=2)
        elif args.command == 'summarize':
            export(args.trials, args.output)
        else:
            return handlers[args.command](args)
    except (OSError, RuntimeError, ValueError, KeyError, subprocess.SubprocessError) as error:
        parser.exit(1, f'{error}\n')


if __name__ == '__main__':
    sys.exit(cli())

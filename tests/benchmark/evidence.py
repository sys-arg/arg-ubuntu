"""Read cgroup v2, systemd user Unit, and process state for the benchmark."""

import os
import re
import subprocess
import time
from pathlib import Path, PurePosixPath

CGROUP = Path('/sys/fs/cgroup')
PROPERTIES = ('Id', 'ActiveState', 'ControlGroup', 'Transient', 'Description', 'Slice', 'InvocationID')


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def systemctl(*args, timeout=10):
    result = subprocess.run(['systemctl', '--user', *args], text=True, capture_output=True, timeout=timeout)
    require(result.returncode == 0, result.stderr.strip() or f'systemctl {args[0]} failed')
    return result.stdout.strip()


def unit(name):
    require(re.fullmatch(r'[A-Za-z0-9_.:@\\-]+\.(scope|slice|service)', name), f'invalid systemd unit {name!r}')
    values = dict(line.split('=', 1) for line in systemctl(
        'show', *(f'--property={key}' for key in PROPERTIES), '--', name,
    ).splitlines())
    require(values.get('Id') == name and values.get('ActiveState') == 'active', f'{name} is not active')
    path = PurePosixPath(values.get('ControlGroup', ''))
    require(path.is_absolute() and '..' not in path.parts and path.name == name,
            f'{name} lacks an expected ControlGroup')
    return values


def cgroup_path(pid):
    lines = (Path('/proc') / str(pid) / 'cgroup').read_text().splitlines()
    for line in lines:
        if line.startswith('0::/'):
            return line[3:]
    raise RuntimeError(f'PID {pid} has no cgroup v2 membership')


def process(pid):
    home = Path('/proc') / str(pid)
    require(home.stat().st_uid == os.getuid(), f'PID {pid} is not owned by this user')
    before = time.monotonic_ns()
    raw_stat = (home / 'stat').read_text()
    after = time.monotonic_ns()
    stat = raw_stat.rpartition(')')[2].split()
    require(len(stat) >= 22, f'PID {pid} has incomplete stat data')
    require(stat[0] not in ('Z', 'X'), f'PID {pid} has exited')
    return {'pid': pid, 'start_ticks': int(stat[19]), 'cpu_ticks': int(stat[11]) + int(stat[12]),
            'rss_bytes': int(stat[21]) * os.sysconf('SC_PAGE_SIZE'), 'cgroup': cgroup_path(pid),
            'monotonic_ns': (before + after) // 2}


def below(path, parent):
    return PurePosixPath(path).is_relative_to(PurePosixPath(parent))


def members(path):
    result = set()
    for entry in [path / 'cgroup.procs', *path.rglob('*/cgroup.procs')]:
        try:
            result.update(map(int, entry.read_text().split()))
        except FileNotFoundError:
            if entry.parent == path:
                raise
    return sorted(result)


def scope_members(path, cpu, pids):
    observed = members(CGROUP / path.lstrip('/'))
    for pid in pids:
        require(pid in observed and below(cgroup_path(pid), path), f'PID {pid} is outside {path}')
    for pid in observed:
        try:
            for thread in (Path('/proc') / str(pid) / 'task').iterdir():
                try:
                    affinity = os.sched_getaffinity(int(thread.name))
                except ProcessLookupError:
                    continue
                require(affinity == {cpu}, f'TID {thread.name} in {path} has affinity {sorted(affinity)}')
        except FileNotFoundError:
            require(pid not in pids, f'main PID {pid} disappeared')
    return observed


def chrome_process(pid):
    home = Path('/proc') / str(pid)
    try:
        stat = (home / 'stat').read_text().rpartition(')')[2].split()
        if stat[0] in ('Z', 'X'):
            return None
        require(home.stat().st_uid == os.getuid(), f'Chrome PID {pid} is not owned by this user')
        command = (home / 'cmdline').read_bytes()
        kind = re.search(rb'(?:^|[\0 ])--type=([a-z-]+)(?:[\0 ]|$)', command)
        return {'pid': pid, 'ppid': int(stat[1]), 'start_ticks': int(stat[19]),
                'cgroup': cgroup_path(pid), 'affinity': sorted(os.sched_getaffinity(pid)),
                'type': kind[1].decode() if kind else 'browser or helper'}
    except (FileNotFoundError, ProcessLookupError):
        return None


def chrome_tree(ready):
    browser = chrome_process(ready['pid'])
    require(browser and browser['ppid'] == ready['launcher_pid'] and
            browser['start_ticks'] == ready['chrome_start_ticks'],
            'Chrome main PID, parent or start time no longer matches its launcher')
    tree = [browser]
    seen = {browser['pid']}
    for item in tree:
        children = set()
        for entry in (Path('/proc') / str(item['pid']) / 'task').glob('*/children'):
            try:
                children.update(map(int, entry.read_text().split()))
            except (FileNotFoundError, ProcessLookupError):
                continue
        for pid in sorted(children - seen):
            child = chrome_process(pid)
            if child and child['ppid'] == item['pid']:
                tree.append(child)
                seen.add(pid)
    return tree


def restore_chrome_affinity(item, expected, cpu):
    pid = item['pid']
    live = chrome_process(pid)
    if live is None:
        return []  # Chrome may retire a helper during startup.
    require(live['start_ticks'] == item['start_ticks'] and live['cgroup'] == expected,
            f'Chrome PID {pid} identity or destination changed after reattachment')
    fixed = set()
    try:
        for thread in (Path('/proc') / str(pid) / 'task').iterdir():
            tid = int(thread.name)
            try:
                if os.sched_getaffinity(tid) != {cpu} and thread.is_dir():
                    os.sched_setaffinity(tid, {cpu})
                    fixed.add(tid)
            except ProcessLookupError:
                continue
    except FileNotFoundError:
        pass
    return sorted(fixed)


def move_chrome(workspace, ready, destination, browser, escaping, observation):
    source_path = PurePosixPath(browser['cgroup'])
    source_name = source_path.name
    match = rf'app-(?:com\.google\.Chrome|org\.chromium\.Chromium)[a-zA-Z0-9.]*-{browser["pid"]}\.scope'
    expected_path = PurePosixPath(destination['ControlGroup'])
    require(re.fullmatch(match, source_name) and source_path.parent.name == 'app.slice' and
            source_path.parent.parent == expected_path.parent.parent,
            f'Chrome left for an unexpected scope: {source_path}')
    source = unit(source_name)
    require(source['Transient'] == 'yes' and source['ControlGroup'] == str(source_path) and
            source['Slice'] == 'app.slice' and re.fullmatch(r'[a-fA-F0-9]{32}', source['InvocationID']) and
            int(source['InvocationID'], 16) != 0, 'Chrome desktop scope identity could not be verified')
    require((workspace / 'chrome-profile/SingletonLock').readlink().name.rsplit('-', 1)[-1] == str(browser['pid']),
            'isolated Chrome profile owner does not match')
    pids = sorted(item['pid'] for item in escaping)
    source_pids = members(CGROUP / str(source_path).lstrip('/'))
    observation.update(source_scope=source, source_pids=source_pids)
    live = {item['pid']: item for item in chrome_tree(ready)}
    keys = ('ppid', 'start_ticks', 'cgroup')
    require(all(item['cgroup'] == str(source_path) and item['pid'] in live and
                all(item[key] == live[item['pid']][key] for key in keys) for item in escaping) and
            pids == source_pids and unit(source_name) == source and unit(destination['Id']) == destination,
            'Chrome desktop scope contains an unverified process or changed identity')
    call = subprocess.run(['busctl', '--user', 'call', 'org.freedesktop.systemd1', '/org/freedesktop/systemd1',
                           'org.freedesktop.systemd1.Manager', 'AttachProcessesToUnit', 'ssau',
                           destination['Id'], '', str(len(pids)), *map(str, pids)],
                          text=True, capture_output=True, timeout=5)
    require(call.returncode == 0, f'Chrome App scope reattachment failed: {call.stderr.strip()}')
    observation['moved'] = pids


def reattach_chrome(workspace, ready, destination, description, parent, cpu, observation):
    expected = destination['ControlGroup']
    require(destination['Transient'] == 'yes' and destination['Description'] == description and
            PurePosixPath(expected).parent.name == parent and destination['Slice'] == parent and
            re.fullmatch(r'[a-fA-F0-9]{32}', destination['InvocationID']) and
            int(destination['InvocationID'], 16) != 0 and unit(destination['Id']) == destination and
            cgroup_path(ready['launcher_pid']) == expected,
            'benchmark App scope ownership or launcher membership could not be verified')
    tree = chrome_tree(ready)
    observation.update(expected_cgroup=expected, processes=tree, moved=[])
    escaping = [item for item in tree if item['cgroup'] != expected]
    if escaping:
        move_chrome(workspace, ready, destination, tree[0], escaping, observation)
        tree = chrome_tree(ready)
    # Chrome's GPU can start threads with wider masks even if it never left the scope.
    observations = observation['affinity_restored_tids'] = []
    for item in tree:
        observations.extend(restore_chrome_affinity(item, expected, cpu))


def counters(path):
    inode = path.stat().st_ino
    before = time.monotonic_ns()
    lines = (path / 'cpu.stat').read_text().splitlines()
    after = time.monotonic_ns()
    require(inode == path.stat().st_ino, f'{path} changed identity during cpu.stat read')
    stats = {}
    for line in lines:
        fields = line.split()
        require(len(fields) == 2 and fields[0] not in stats and fields[1].isdigit(),
                f'invalid cpu.stat row at {path}: {line!r}')
        stats[fields[0]] = int(fields[1])
    require('usage_usec' in stats, f'{path} cpu.stat lacks usage_usec')
    return {'cpu_stat': stats, 'read_before_ns': before, 'read_after_ns': after, 'inode': inode}


def settings(path, *, weighted):
    quotas = {}
    for parent in (path, *path.parents):
        try:
            quota = (parent / 'cpu.max').read_text().strip()
        except FileNotFoundError:
            require(not weighted or parent != path, f'{path} lacks cpu.max')
            quota = None
        quotas[str(parent.relative_to(CGROUP))] = quota
        if parent == CGROUP:
            break
    try:
        weight = int((path / 'cpu.weight').read_text())
    except FileNotFoundError:
        require(not weighted, f'{path} lacks cpu.weight')
        weight = None
    return {'weight': weight, 'cpu_max': quotas}


def inspect_pair(scope_names, workload_pids, main_pids, cpu, *, managed, descriptions=None):
    require(all(name.endswith('.scope') for name in scope_names), 'expected workload .scope Units')
    scopes = [unit(name) for name in scope_names]
    require(all(item.get('Transient') == 'yes' for item in scopes), 'expected transient workload scopes')
    if descriptions is not None:
        require([item['Description'] for item in scopes] == descriptions, 'benchmark Unit identity mismatch')
    groups = [unit(name) for name in ('arg-agent.slice', 'arg-app.slice')] if managed else scopes
    if managed:
        require(all(group.get('Transient') == 'yes' for group in groups), 'expected ARG transient slices')
    parent_paths = {PurePosixPath(item['ControlGroup']).parent for item in groups}
    require(len(parent_paths) == 1 and groups[0] != groups[1], 'weighted groups are not distinct siblings')
    parent = CGROUP / str(parent_paths.pop()).lstrip('/')
    if managed:
        arg_parent = unit('arg.slice')
        require(parent == CGROUP / arg_parent['ControlGroup'].lstrip('/'), 'unexpected ARG parent slice')
        for item in [arg_parent, *groups, *scopes]:
            expected = f'ARG uid-{os.getuid()} {item["Id"]}'
            invocation = item.get('InvocationID', '')
            require(item.get('Transient') == 'yes' and item.get('Description') == expected and
                    re.fullmatch(r'[a-fA-F0-9]{32}', invocation) and int(invocation, 16) != 0,
                    f'{item["Id"]} does not have ARG owner and invocation evidence')
    output = {}
    for index, role in enumerate(('agent', 'app')):
        scope, group = scopes[index], groups[index]
        group_name, scope_name = group['ControlGroup'], scope['ControlGroup']
        if managed:
            require(scope['Slice'] == group['Id'] and PurePosixPath(scope_name).parent == PurePosixPath(group_name),
                    f'{scope["Id"]} is not directly inside {group["Id"]}')
        group_path = CGROUP / group_name.lstrip('/')
        scope_path = CGROUP / scope_name.lstrip('/')
        pids = sorted({workload_pids[index], main_pids[index]})
        observed = scope_members(scope_name, cpu, pids)
        if managed:
            require((scope_path / 'cgroup.events').read_text().splitlines().count('populated 1') == 1,
                    f'{scope["Id"]} has no workload')
            unexpected = [str(child) for child in group_path.iterdir()
                          if child.is_dir() and child != scope_path and members(child)]
            require(not unexpected and not (group_path / 'cgroup.procs').read_text().strip(),
                    f'{group["Id"]} includes other workloads: {unexpected}')
        output[role] = {'group': group, 'scope': scope, 'pids': [process(pid) for pid in pids],
                        'members': observed, 'group_inode': group_path.stat().st_ino,
                        'scope_inode': scope_path.stat().st_ino,
                        'group_settings': settings(group_path, weighted=True),
                        'scope_settings': settings(scope_path, weighted=not managed)}
    output['parent'] = str(parent)
    group_names = {group['Id'] for group in groups}
    children = [child for child in parent.iterdir() if child.is_dir()]
    require(not (parent / 'cgroup.procs').read_text().strip() and
            not any(members(child) for child in children if child.name not in group_names),
            f'other workloads are present under {parent}')
    output['parent_children'] = sorted(child.name for child in children)
    return output


def check_pair(begin, finish, weights):
    for index, role in enumerate(('agent', 'app')):
        first, last = begin[role], finish[role]
        first_weight, last_weight = first['group_settings']['weight'], last['group_settings']['weight']
        require(first_weight == last_weight, f'{role} CPUWeight changed from {first_weight} to {last_weight}')
        for key in ('group', 'scope', 'group_inode', 'scope_inode', 'group_settings', 'scope_settings'):
            require(first[key] == last[key], f'{role} {key} changed during the trial')
        first_pids = [(p['pid'], p['start_ticks'], p['cgroup']) for p in first['pids']]
        last_pids = [(p['pid'], p['start_ticks'], p['cgroup']) for p in last['pids']]
        require(first_pids == last_pids, f'{role} main/workload PID identity changed')
        if weights is not None:
            require(first_weight == weights[index], f'{role} has unexpected kernel CPUWeight')
        for value in first['scope_settings']['cpu_max'].values():
            if value is None:
                continue
            fields = value.split()
            require(len(fields) == 2 and fields[1].isdigit() and int(fields[1]) > 0,
                    f'{role} has invalid cpu.max: {value!r}')
            require(fields[0] == 'max', f'{role} scope or ancestor is CPU quota limited: {value}')

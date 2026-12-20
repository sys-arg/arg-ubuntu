"""Read and cross-check exact live ARG and ordinary-run ownership."""

import fcntl
import os
from pathlib import Path, PurePosixPath
import re
import subprocess

from evidence import CGROUP, below, cgroup_path, members, process, require, settings, systemctl, unit


ROLES = ('agent', 'app')
SLICES = ('arg.slice', 'arg-agent.slice', 'arg-app.slice')
POLICIES = {'balanced': (100, 100), 'app': (100, 400), 'agent': (400, 100)}
WATCHED = ('arg.slice', 'arg-*.slice', 'arg-*.scope', 'argbench*.scope', 'argbench*.slice', 'argbench*setup.service')


def process_state(pid):
    path = Path('/proc') / str(pid)
    try:
        row = process(pid)
    except RuntimeError:
        state = (path / 'stat').read_text().rsplit(')', 1)[1].split()[0]
        if state in ('Z', 'X'):
            raise ProcessLookupError(f'PID {pid} exited') from None
        raise
    stat = (path / 'stat').read_text().rsplit(')', 1)[1].split()
    require(int(stat[19]) == row['start_ticks'], f'PID {pid} was reused')
    return {**row, 'parent': int(stat[1]), 'exe': str((path / 'exe').readlink())}


def identity(item):
    return item['pid'], item['start_ticks'], item['exe']


def matches(item):
    current = process_state(item['pid'])
    return identity(current) == identity(item) and current['cgroup'] == item['cgroup']


def original_gone(item):
    try:
        raw = (Path('/proc') / str(item['pid']) / 'stat').read_text().rsplit(')', 1)[1].split()
    except FileNotFoundError:
        return True
    return int(raw[19]) != item['start_ticks'] or raw[0] in ('Z', 'X')


def descends(pid, ancestor):
    for _ in range(64):
        if pid <= 1 or (Path('/proc') / str(pid)).stat().st_uid != os.getuid():
            return False
        item = process_state(pid)
        if pid == ancestor['pid']:
            return identity(item) == identity(ancestor)
        pid = item['parent']
    raise RuntimeError('process ancestry exceeded 64 entries')


def children(root):
    known = {root['pid']: root}
    pending = [root]
    for row in pending:
        task = Path('/proc') / str(row['pid']) / 'task'
        for stat in task.glob('*/children'):
            try:
                ids = map(int, stat.read_text().split())
            except FileNotFoundError:
                continue
            for pid in ids:
                if pid in known:
                    continue
                try:
                    item = process_state(pid)
                except (FileNotFoundError, ProcessLookupError):
                    continue
                if item['parent'] == row['pid']:
                    known[pid] = item
                    pending.append(item)
    require(matches(root), 'root process identity changed')
    return known


def verify_threads(item, cpus, *, exact=False, pin=False):
    pid = item['pid']
    def same_process():
        current = process_state(pid)
        return (current['start_ticks'], current['cgroup']) == (item['start_ticks'], item['cgroup'])

    require(same_process(), f'PID {pid} identity changed before affinity check')
    tasks = {}
    task_path = Path('/proc') / str(pid) / 'task'
    for thread in task_path.iterdir():
        tid = int(thread.name)
        try:
            before = thread.joinpath('stat').read_text().rsplit(')', 1)[1].split()[19]
            affinity = os.sched_getaffinity(tid)
            if pin and affinity != cpus:
                require(thread.joinpath('stat').read_text().rsplit(')', 1)[1].split()[19] == before
                        and matches(item), f'TID {tid} identity changed before affinity setup')
                os.sched_setaffinity(tid, cpus)
                affinity = os.sched_getaffinity(tid)
            require(affinity and affinity <= cpus and (not exact or affinity == cpus),
                    f'TID {tid} affinity {sorted(affinity)} is invalid for {sorted(cpus)}')
            require(thread.joinpath('stat').read_text().rsplit(')', 1)[1].split()[19] == before,
                    f'TID {tid} changed during affinity verification')
            tasks[tid] = sorted(affinity)
        except (FileNotFoundError, ProcessLookupError):
            continue
    if pid not in tasks and original_gone(item):
        raise ProcessLookupError(f'PID {pid} exited during the affinity check')
    require(pid in tasks and same_process(), f'PID {pid} disappeared during affinity verification')
    return tasks


def owned(name):
    item = unit(name)
    require(item['Transient'] == 'yes' and item['Description'] == f'ARG uid-{os.getuid()} {name}'
            and re.fullmatch(r'[a-fA-F0-9]{32}', item['InvocationID']) and int(item['InvocationID'], 16),
            f'ARG ownership not confirmed for {name}')
    return item


def group_path(item):
    return CGROUP / item['ControlGroup'].lstrip('/')


def managed_groups():
    parent, agent, app = [owned(name) for name in SLICES]
    require(all(group_path(group).parent == group_path(parent) for group in (agent, app)),
            'ARG weighted groups are not siblings')
    return {'parent': parent, 'agent': agent, 'app': app}


def inventory():
    return [line.split()[0] for line in systemctl(
        'list-units', '--all', '--plain', '--no-legend', *WATCHED).splitlines() if line.split()]


def runtime_lock(name, *, create=False):
    root = Path(os.environ.get('XDG_RUNTIME_DIR', f'/run/user/{os.getuid()}')).resolve(strict=True)
    require(root.stat().st_uid == os.getuid() and not root.stat().st_mode & 0o077,
            'expected private user runtime directory')
    flag = os.O_RDWR | os.O_CREAT if create else os.O_RDONLY
    return os.open(root / name, flag | os.O_NOFOLLOW, 0o600)


def no_arg():
    try:
        fd = runtime_lock('arg/controller.lock')
    except FileNotFoundError:
        fd = None
    if fd is not None:
        try:
            try:
                fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
            except BlockingIOError as error:
                raise RuntimeError('another ARG Controller holds the user lock') from error
        finally:
            os.close(fd)
    pgrep = subprocess.run(['pgrep', '-xu', str(os.getuid()), 'arg'], capture_output=True, text=True, timeout=5)
    require(pgrep.returncode == 1, 'ARG Controller exists or process query failed')
    empty = {}
    for name in inventory():
        row = dict(line.split('=', 1) for line in systemctl(
            'show', '-p', 'Id', '-p', 'LoadState', '-p', 'ActiveState', '-p', 'ControlGroup', '--', name).splitlines())
        require(row['Id'] == name, f'unknown Unit identity for {name}')
        if row['LoadState'] == 'not-found' and row['ActiveState'] == 'inactive':
            require(not row['ControlGroup'], f'{name} still has a ControlGroup')
            continue
        if row['LoadState'] == 'loaded' and row['ActiveState'] == 'inactive':
            require(not row['ControlGroup'], f'{name} still has a ControlGroup')
            require(name in SLICES, f'unexpected inactive benchmark or workload Unit: {name}')
            continue
        require(name in SLICES and row['LoadState'] == 'loaded' and row['ActiveState'] == 'active',
                f'unconfirmed or occupied ARG Unit: {name}')
        item = owned(name)
        path = group_path(item)
        before = path.stat().st_ino
        require('populated 0' in (path / 'cgroup.events').read_text().splitlines()
                and not members(path) and not any(path.rglob('*.scope')),
                f'{name} contains residual workloads')
        require(path.stat().st_ino == before and owned(name) == item, f'{name} changed during empty-slice inspection')
        empty[name] = item
    return empty


def chrome_profile(item):
    args = (Path('/proc') / str(item['pid']) / 'cmdline').read_bytes()
    # Chrome can flatten its process title into one argv entry.
    values = re.findall(rb'(?:^|[\x00 ])--user-data-dir=([^\x00 ]+)', args)
    require(Path(item['exe']).name == 'chrome' and len(values) == 1
            and not re.search(rb'(?:^|[\x00 ])--type=', args),
            'PID is not the Chrome main process with one explicit profile')
    profile = Path(os.fsdecode(values[0]))
    require(profile.is_absolute() and profile.resolve(strict=True) == profile
            and profile.stat().st_uid == os.getuid() and not profile.stat().st_mode & 0o077,
            'Chrome profile is not a verified isolated directory')
    require((profile / 'SingletonLock').readlink().name.rsplit('-', 1)[-1] == str(item['pid']),
            'Chrome profile SingletonLock is owned by another PID')
    return profile


def validate_main(role, pid, controller, ordinary_profile):
    main = process_state(pid)
    profile = None
    if role == 'agent':
        # PR #54 uses the native payload, including the official npm distribution.
        require(Path(main['exe']).name == 'codex' and any(
            Path(item['exe']).name == 'xterm' for item in ancestors(main)),
            'Agent is not the native Codex payload running in xterm')
    else:
        profile = chrome_profile(main)
    if controller is None:
        require(not any(name in PurePosixPath(main['cgroup']).parts for name in SLICES)
                and not any(part.startswith('argbench') for part in PurePosixPath(main['cgroup']).parts),
                f'ordinary {role} is inside an ARG workload hierarchy')
        if profile is not None:
            require(profile == ordinary_profile, 'ordinary Chrome profile is not the prepared profile')
        return {'main': main, 'profile': str(profile) if profile else None}
    name = PurePosixPath(main['cgroup']).name
    product = 'codex' if role == 'agent' else 'chrome'
    require(re.fullmatch(rf'arg-{product}-[a-f0-9]{{32}}\.scope', name)
            and descends(pid, controller), f'{role} does not descend from the actual Controller')
    scope = owned(name)
    require(main['cgroup'] == scope['ControlGroup'] and scope['Slice'] == f'arg-{role}.slice',
            f'{role} does not belong to the expected ARG scope')
    if profile is not None:
        instance = name[len('arg-chrome-'):-len('.scope')]
        require(profile == Path('/run/user') / str(os.getuid()) / 'arg' / f'launch-{instance}' / 'profile',
                'product Chrome profile differs from the verified scope instance')
    return {'main': main, 'scope': scope, 'profile': str(profile) if profile else None}


def uses_codex_home(item, home):
    return has_environment(item, 'CODEX_HOME', home)


def has_environment(item, name, value):
    if not matches(item):
        return False
    environment = (Path('/proc') / str(item['pid']) / 'environ').read_bytes().split(b'\0')
    return os.fsencode(name) + b'=' + os.fsencode(value) in environment and matches(item)


def chrome_crashpad(item, binding):
    main = binding['main']
    executable = Path(main['exe']).with_name('chrome_crashpad_handler')
    if (Path(item['exe']) != executable or item['cgroup'] != main['cgroup']
            or item['start_ticks'] < main['start_ticks']):
        return False
    roots = (Path(binding['profile']), Path(binding['app_config']))
    for arg in read_command(item['pid']).split('\0'):
        if arg.startswith('--database='):
            path = Path(arg.removeprefix('--database='))
            if path.is_absolute() and '..' not in path.parts and any(path.is_relative_to(root) for root in roots):
                return matches(item)
    return has_environment(item, 'XDG_CONFIG_HOME', binding['app_config'])


def ancestors(item):
    for _ in range(48):
        if item['parent'] <= 1:
            break
        item = process_state(item['parent'])
        yield item


def verify_roles(bindings, cpus, groups=None, *, pin=False):
    evidence = {}
    for role, binding in bindings.items():
        main = binding['main']
        family = children(main)
        peer = binding.get('agent_peer')
        if peer:
            family.update(children(peer))
        if groups is not None:
            scope = binding['scope']
            path = group_path(scope)
            group = group_path(groups[role])
            require(owned(scope['Id']) == scope and path.parent == group
                    and 'populated 1' in (path / 'cgroup.events').read_text().splitlines()
                    and 'populated 1' in (group / 'cgroup.events').read_text().splitlines(),
                    f'{role} scope was moved, replaced, or lost its workload')
            scope_pids = members(path)
            for pid in set(family) - set(scope_pids):
                item = family[pid]
                require(pid != main['pid'] and original_gone(item), f'{role} scope leaked descendants')
                del family[pid]
            for pid in set(members(group)) - set(scope_pids):
                try:
                    require(below(cgroup_path(pid), scope['ControlGroup']),
                            f'{role} group contains another managed workload')
                except FileNotFoundError:
                    continue
            for pid in scope_pids:
                if pid not in family:
                    try:
                        other = process_state(pid)
                    except (FileNotFoundError, ProcessLookupError):
                        continue
                    # xterm, the npm wrapper, and systemd-run are parents, not workload descendants.
                    require(descends(main['pid'], other) or (role == 'app' and chrome_crashpad(other, binding)) or
                            (role == 'agent' and Path(other['exe']).name == 'codex'
                             and binding.get('codex_home') and uses_codex_home(other, Path(binding['codex_home']))),
                            f'unverified additional PID {pid} ({Path(other["exe"]).name}, '
                            f'parent {other["parent"]}) in {role} scope')
                    family[pid] = other
        else:
            require(all(item['cgroup'] == main['cgroup'] for item in family.values()),
                    f'ordinary {role} descendant migrated to another cgroup')
        evidence[role] = []
        for item in family.values():
            require(item['cgroup'] == main['cgroup'], f'PID {item["pid"]} left its workload cgroup')
            # Fix the declared mask once before arming. Never widen a worker queue after start.
            try:
                task_masks = verify_threads(item, cpus, exact=(item['pid'] == main['pid']), pin=pin)
            except (FileNotFoundError, ProcessLookupError):
                require(item['pid'] != main['pid'] and original_gone(item),
                        f'{role} main or workload PID could no longer be checked')
                continue
            evidence[role].append({**item, 'threads': task_masks})
    return evidence


def read_command(pid):
    return os.fsdecode((Path('/proc') / str(pid) / 'cmdline').read_bytes())


def check_weights(groups, policy):
    observed = {}
    for role, expected in zip(ROLES, POLICIES[policy], strict=True):
        group = groups[role]
        require(owned(group['Id']) == group, f'{role} slice invocation changed')
        state = settings(group_path(group), weighted=True)
        require(state['weight'] == expected, f'{role} cpu.weight is {state["weight"]}, expected {expected}')
        require(all(value is None or value.split()[0] == 'max' for value in state['cpu_max'].values()),
                f'{role} CPU quota changed the experiment capacity')
        observed[role] = state
    return observed

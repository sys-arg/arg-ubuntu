"""Fixed argv through the already-running, isolated Codex App Server."""

import base64
import hashlib
import json
import os
from pathlib import Path
import socket
import struct
import sys
import time

from chrome_probe import DevTools, read_exact, remaining
from evidence import require
from phase_b_host import children, matches, process_state, uses_codex_home


def worker_argv(root):
    return [sys.executable, '-B', str(Path(__file__).with_name('phase_b_work.py')), str(root)]


def bind_worker(root, peer, ready):
    """Translate the sandbox PID using the verified peer's host-side children."""
    commands = [os.fsencode(word) for word in worker_argv(root)]
    candidates = []
    for pid, item in children(peer).items():
        if item['start_ticks'] != ready['start_ticks'] or item['cgroup'] != peer['cgroup']:
            continue
        proc = Path('/proc') / str(pid)
        try:
            argv = (proc / 'cmdline').read_bytes().rstrip(b'\0').split(b'\0')
            for line in (proc / 'status').read_text().splitlines():
                if line.startswith('NSpid:'):
                    nested_pid = int(line.split()[-1])
                    if argv == commands and nested_pid == ready['pid'] and matches(item):
                        candidates.append(item)
                    break
        except (FileNotFoundError, ProcessLookupError):
            continue
    require(len(candidates) == 1, 'cannot uniquely resolve the sandbox workload to a verified host PID')
    return {**candidates[0], 'sandbox_pid': ready['pid']}


class LocalAgent(DevTools):
    """Reuse WebSocket framing, with a verified local UNIX peer instead of CDP."""

    def __init__(self, root, agent, deadline):
        self.message_id = 0
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        home = root / 'codex'
        try:
            require(matches(agent) and uses_codex_home(agent, home), 'Codex is not isolated to this trial')
            self.sock.settimeout(remaining(deadline))
            self.sock.connect(str(home / 'app-server-control/app-server-control.sock'))
            credentials = self.sock.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, struct.calcsize('3i'))
            pid, uid, _ = struct.unpack('3i', credentials)
            require(uid == os.getuid() and pid > 0, 'unexpected App Server peer credentials')
            self.peer = process_state(pid)
            binary = Path(self.peer['exe'])
            require(binary.name == 'codex' and (binary == Path(agent['exe']) or
                    binary.is_relative_to(home / 'packages/app-server-daemon/releases'))
                    and self.peer['cgroup'] == agent['cgroup'] and uses_codex_home(self.peer, home),
                    'App Server peer is outside the verified Codex instance')
            self.upgrade(deadline)
            reply = self.call('initialize', deadline=deadline,
                              clientInfo={'name': 'arg_benchmark', 'title': 'ARG Benchmark', 'version': '1'})
            require(reply.get('codexHome') == str(home), 'App Server reported a different Codex home')
            self.send(1, b'{"method":"initialized"}', deadline)
            require(matches(self.peer) and matches(agent), 'Codex identity changed during connection')
        except BaseException:
            self.close()
            raise

    def upgrade(self, deadline):
        key = base64.b64encode(os.urandom(16)).decode('ascii')
        accept = base64.b64encode(hashlib.sha1(
            (key + '258EAFA5-E914-47DA-95CA-C5AB0DC85B11').encode()).digest()).decode()
        request = (f'GET / HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n'
                   f'Sec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n')
        self.sock.sendall(request.encode('ascii'))
        headers = bytearray()
        while not headers.endswith(b'\r\n\r\n'):
            require(len(headers) < 8192, 'App Server upgrade response is too large')
            headers.extend(read_exact(self.sock, 1, deadline))
        status, *fields = headers.decode('ascii').split('\r\n')
        values = dict((line.split(':', 1)[0].lower(), line.split(':', 1)[1].strip()) for line in fields if ':' in line)
        require(status.split()[1:2] == ['101'] and values.get('sec-websocket-accept') == accept,
                'App Server WebSocket upgrade failed')

    def start_workload(self, root, budget_ms, deadline):
        require(matches(self.peer), 'App Server peer changed before dispatch')
        self.message_id += 1
        params = {
            'command': worker_argv(root),
            'cwd': str(root),
            'timeoutMs': budget_ms,
            'outputBytesCap': 8192,
            'sandboxPolicy': {'type': 'workspaceWrite', 'writableRoots': [str(root)], 'networkAccess': False},
        }
        self.send(1, json.dumps({'id': self.message_id, 'method': 'command/exec', 'params': params}).encode(),
                  deadline)

    def outcome(self, deadline):
        while time.monotonic_ns() < deadline:
            reply = self.receive(deadline)
            if reply.get('id') == self.message_id:
                return reply
        raise TimeoutError('Codex local workload did not return')

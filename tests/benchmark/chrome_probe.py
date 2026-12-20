#!/usr/bin/env python3
"""Send CDP clicks to the benchmark profile and capture page response timestamps."""

import argparse
import base64
import hashlib
import http.client
import io
import json
import math
import os
import socket
import sys
import time
from pathlib import Path
from urllib.parse import urlsplit

from workload import HERE, SECOND, await_file, sleep_until, write_json

PROBE_READY_SECONDS = 20
POLL_NS = 100_000_000
PAGE_STATE = """(() => {
    const button = document.querySelector('button#action');
    const rect = button?.getBoundingClientRect();
    const style = button && getComputedStyle(button);
    const hit = rect && document.elementFromPoint(rect.left + rect.width / 2, rect.top + rect.height / 2);
    return {
        url: location.href, ready_state: document.readyState,
        visibility_state: document.visibilityState, hidden: document.hidden,
        arm_type: typeof window.arm, button_exists: !!button,
        button_visible: !!(rect?.width && rect?.height && style.visibility === 'visible'
            && style.display !== 'none' && Number(style.opacity) > 0 && button.contains(hit)),
        load_end_ms: performance.getEntriesByType('navigation')[0]?.loadEventEnd ?? null
    };
})()"""


def remaining(deadline):
    seconds = (deadline - time.monotonic_ns()) / SECOND
    if seconds <= 0:
        raise TimeoutError('CDP deadline expired')
    return seconds


def read_exact(sock, size, deadline):
    data = bytearray()
    while len(data) < size:
        sock.settimeout(remaining(deadline))
        chunk = sock.recv(size - len(data))
        if not chunk:
            raise ConnectionError('DevTools closed the connection')
        data.extend(chunk)
    return data


def open_http(port, request, deadline):
    sock = socket.create_connection(('127.0.0.1', port), timeout=remaining(deadline))
    try:
        sock.settimeout(remaining(deadline))
        sock.sendall(request)
        response = bytearray()
        # Do not consume the first WebSocket frame after the upgrade headers.
        while not response.endswith(b'\r\n\r\n'):
            if len(response) >= 65536:
                raise RuntimeError('DevTools response headers are too large')
            response.extend(read_exact(sock, 1, deadline))
        status, _, headers = bytes(response).partition(b'\r\n')
        return sock, status.split()[1:2], http.client.parse_headers(io.BytesIO(headers))
    except BaseException:
        sock.close()
        raise


class DevTools:
    """Minimal WebSocket transport for the loopback DevTools page endpoint."""

    def __init__(self, port, path, deadline):
        self.message_id = 0
        key = base64.b64encode(os.urandom(16)).decode('ascii')
        request = (f'GET {path} HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\n'
                   'Upgrade: websocket\r\nConnection: Upgrade\r\n'
                   f'Sec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n').encode()
        accept = base64.b64encode(hashlib.sha1(
            (key + '258EAFA5-E914-47DA-95CA-C5AB0DC85B11').encode()
        ).digest()).decode()
        self.sock, status, headers = open_http(port, request, deadline)
        if status != [b'101'] or headers.get('Sec-WebSocket-Accept') != accept:
            self.close()
            raise RuntimeError('DevTools WebSocket upgrade failed')

    def close(self):
        self.sock.close()

    def send(self, opcode, payload, deadline):
        length = len(payload)
        header = bytes([0x80 | opcode])
        if length < 126:
            header += bytes([0x80 | length])
        else:
            header += b'\xfe' + length.to_bytes(2, 'big')
        mask = os.urandom(4)
        masked = bytes(value ^ mask[i % 4] for i, value in enumerate(payload))
        self.sock.settimeout(remaining(deadline))
        self.sock.sendall(header + mask + masked)

    def read(self, size, deadline):
        return read_exact(self.sock, size, deadline)

    def receive(self, deadline):
        message = bytearray()
        while True:
            flags, length = self.read(2, deadline)
            if length & 0x80:
                raise RuntimeError('unexpected masked server frame')
            if length >= 126:
                length = int.from_bytes(self.read(2 if length == 126 else 8, deadline), 'big')
            if len(message) + length > 1_000_000:
                raise RuntimeError('DevTools response is too large')
            payload = self.read(length, deadline)
            opcode = flags & 0x0f
            if opcode == 8:
                raise ConnectionError('DevTools closed the WebSocket')
            if opcode == 9:
                self.send(10, payload, deadline)
            if opcode in (0, 1):
                message.extend(payload)
                if flags & 0x80:
                    return json.loads(message)

    def call(self, method, *, deadline=None, **params):
        if deadline is None:
            deadline = time.monotonic_ns() + 2 * SECOND
        self.message_id += 1
        self.send(1, json.dumps({'id': self.message_id, 'method': method, 'params': params}).encode(), deadline)
        while True:
            message = self.receive(deadline)
            if message.get('id') == self.message_id:
                if 'error' in message:
                    raise RuntimeError(f'{method}: {message["error"]}')
                return message['result']

    def evaluate(self, expression, *, deadline=None):
        result = self.call('Runtime.evaluate', deadline=deadline, expression=expression, returnByValue=True)
        if 'exceptionDetails' in result:
            raise RuntimeError('local test page evaluation failed')
        return result['result'].get('value')


def list_targets(port, deadline):
    request = f'GET /json/list HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\nConnection: close\r\n\r\n'
    sock, status, headers = open_http(port, request.encode(), deadline)
    with sock:
        length = int(headers.get('Content-Length', 0))
        if status != [b'200'] or not 0 < length <= 1_000_000:
            raise RuntimeError('invalid DevTools target list response')
        return json.loads(read_exact(sock, length, deadline))


def save_readiness(workspace, report, **updates):
    report.update(updates)
    write_json(workspace / 'probe-readiness.json', report)


def publish_ready(workspace, deadline):
    completed = time.monotonic_ns()
    if completed >= deadline:
        raise TimeoutError('CDP deadline expired before readiness publication')
    marker = workspace / 'probe-ready.json'
    staged = workspace / 'probe-ready.pending.json'
    try:
        write_json(staged, {'status': 'ok', 'completed_ns': completed})
        if time.monotonic_ns() >= deadline:
            raise TimeoutError('probe-ready.json was not published before the deadline')
        staged.replace(marker)
        published = time.monotonic_ns()
        if published >= deadline:
            marker.unlink(missing_ok=True)
            raise TimeoutError('probe-ready.json publication completed after the deadline')
        return completed, published
    finally:
        staged.unlink(missing_ok=True)


def readiness_pause(deadline):
    sleep_until(min(deadline, time.monotonic_ns() + POLL_NS))


def connect(workspace, expected_url, deadline, report):
    active_file = workspace / 'chrome-profile/DevToolsActivePort'
    while True:
        remaining(deadline)
        try:
            address = active_file.read_text().splitlines()
        except FileNotFoundError:
            address = []
        if len(address) >= 2 and address[0].isdigit() and address[1].startswith('/devtools/browser/'):
            port = int(address[0])
            if not 0 < port <= 65535:
                raise RuntimeError('invalid DevTools port')
            break
        readiness_pause(deadline)

    save_readiness(workspace, report, stage='target discovery', reason='benchmark target URL not listed')
    while True:
        remaining(deadline)
        try:
            pages = [entry for entry in list_targets(port, deadline) if entry['type'] == 'page']
        except (ConnectionRefusedError, ConnectionResetError) as error:
            save_readiness(workspace, report, reason=f'DevTools target discovery: {error}')
            readiness_pause(deadline)
            continue
        save_readiness(workspace, report, listed_urls=[page['url'] for page in pages],
                       reason='benchmark target URL not listed')
        for target in pages:
            if target['url'] == expected_url:
                save_readiness(workspace, report, stage='WebSocket upgrade', target_url=target['url'],
                               reason='DevTools WebSocket not connected')
                endpoint = urlsplit(target['webSocketDebuggerUrl'])
                if (endpoint.scheme != 'ws' or endpoint.hostname not in ('127.0.0.1', 'localhost') or
                        endpoint.port != port or not endpoint.path.startswith('/devtools/page/')):
                    raise RuntimeError('unexpected DevTools page endpoint')
                return DevTools(port, endpoint.path, deadline)
        readiness_pause(deadline)


def page_blockers(state, expected_url):
    blockers = []
    if state['url'] != expected_url:
        if state['url'] not in ('', 'about:blank'):
            raise RuntimeError(f"unexpected benchmark document URL {state['url']!r}")
        blockers.append('navigation has not committed to the benchmark page')
    if state['ready_state'] != 'complete':
        blockers.append(f"document.readyState={state['ready_state']}")
    if state['arm_type'] != 'function':
        blockers.append(f"window.arm is {state['arm_type']}")
    if state['hidden'] is not False or state['visibility_state'] != 'visible':
        blockers.append(f"page is hidden or not visible (hidden={state['hidden']}, "
                        f"visibilityState={state['visibility_state']})")
    if not state['button_exists']:
        blockers.append('benchmark button #action is missing')
    elif not state['button_visible']:
        blockers.append('benchmark button #action is not displayed and hittable')
    return blockers


def prepare_probe(workspace, config, deadline):
    expected_url = f"{(HERE / 'app.html').as_uri()}?delay={config['delay_ms']}"
    report = {}
    save_readiness(workspace, report, status='waiting', stage='startup', expected_url=expected_url,
                   deadline_ns=deadline, reason='waiting for a complete DevToolsActivePort')
    cdp = None
    try:
        cdp = connect(workspace, expected_url, deadline, report)
        save_readiness(workspace, report, stage='foreground', reason='Page.bringToFront has not completed')
        cdp.call('Page.bringToFront', deadline=deadline)
        save_readiness(workspace, report, stage='document readiness', reason='document state not yet observed')
        while True:
            remaining(deadline)
            try:
                state = cdp.evaluate(PAGE_STATE, deadline=deadline)
            except RuntimeError as error:
                if not any(message in str(error) for message in
                           ('Execution context was destroyed', 'Cannot find context with specified id',
                            'Cannot find default execution context')):
                    raise
                save_readiness(workspace, report, reason=f'navigation changed the execution context: {error}')
            else:
                report['page'] = state
                blockers = page_blockers(state, expected_url)
                if not blockers:
                    completed, published = publish_ready(workspace, deadline)
                    save_readiness(workspace, report, status='ready', reason=None,
                                   completed_ns=completed, published_ns=published)
                    return cdp
                save_readiness(workspace, report, reason='; '.join(blockers))
            readiness_pause(deadline)
    except (OSError, ValueError, RuntimeError, TypeError, KeyError) as error:
        if cdp is not None:
            cdp.close()
        detail = f"{report['stage']}: {error}"
        if report['reason']:
            detail += f" ({report['reason']})"
        save_readiness(workspace, report, status='failed', reason=detail)
        raise RuntimeError(f'{detail}; last readiness observation: {json.dumps(report)}') from error


def click(cdp, sample, deadline):
    sample['status'] = 'missing'
    position = cdp.evaluate(f'window.arm({sample["sample_id"]})', deadline=deadline)
    if time.monotonic_ns() >= deadline:
        sample['error'] = 'input interval elapsed before dispatch'
        return
    event = {'button': 'left', 'clickCount': 1, **position}
    sample['dispatch_start_ns'] = time.monotonic_ns()
    try:
        cdp.call('Input.dispatchMouseEvent', deadline=deadline, type='mousePressed', **event)
        if time.monotonic_ns() >= deadline:
            raise TimeoutError('mousePressed did not complete before the slot deadline')
        cdp.call('Input.dispatchMouseEvent', deadline=deadline, type='mouseReleased', **event)
        sample['dispatch_end_ns'] = time.monotonic_ns()
        if sample['dispatch_end_ns'] >= deadline:
            raise TimeoutError('mouseReleased did not complete before the slot deadline')
        while time.monotonic_ns() < deadline:
            response = cdp.evaluate('window.response', deadline=deadline)
            if response and response['id'] == sample['sample_id']:
                sample.update(response)
                if 'callback_ms' in response:
                    sample['acknowledged_ns'] = time.monotonic_ns()
                    if sample['acknowledged_ns'] >= deadline:
                        break
                    latency = response['callback_ms'] - response['event_ms']
                    if not math.isfinite(latency) or latency < 0:
                        raise RuntimeError('invalid browser event-to-callback timing')
                    sample.update(status='ok', latency_ms=latency)
                    return
            sleep_until(min(deadline, time.monotonic_ns() + 10_000_000))
        if 'event_ms' not in sample:
            raise TimeoutError('browser delivery of the click could not be confirmed')
    except (OSError, RuntimeError, ValueError, TypeError, KeyError):
        if 'event_ms' not in sample:
            sample['input_uncertain'] = True
        raise
    sample['error'] = 'no frame acknowledgement within the sample interval'


def collect(workspace, ready_deadline_ns):
    config = json.loads((workspace / 'config.json').read_text())
    cdp = prepare_probe(workspace, config, ready_deadline_ns)
    try:
        window = json.loads(await_file(workspace / 'window.json', 85).read_text())
        interval = round(config['interval_s'] * SECOND)
        failure = None
        with (workspace / 'app-responses.jsonl').open('x', buffering=1) as log:
            for phase, first, end in (
                ('warmup', window['warmup_ns'], window['start_ns']),
                ('measurement', window['start_ns'], window['end_ns']),
            ):
                for planned in range(first, end - interval + 1, interval):
                    sample = {'sample_id': planned - window['warmup_ns'], 'phase': phase, 'planned_ns': planned}
                    deadline = planned + interval
                    if not failure:
                        sleep_until(planned)
                    if failure or time.monotonic_ns() >= deadline:
                        sample.update(status='missing', error=failure or 'input interval elapsed before dispatch')
                    else:
                        try:
                            click(cdp, sample, deadline)
                        except (OSError, ValueError, RuntimeError, TypeError, KeyError) as error:
                            failure = str(error)
                            sample.update(status='failed', error=failure)
                            if sample.get('input_uncertain'):
                                write_json(workspace / 'chrome-input-abort.json',
                                           {'monotonic_ns': time.monotonic_ns(), 'sample_id': sample['sample_id'],
                                            'phase': phase, 'error': failure})
                    log.write(json.dumps(sample) + '\n')
        if failure:
            raise RuntimeError(failure)
    finally:
        cdp.close()


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('workspace', type=Path)
    parser.add_argument('--ready-deadline-ns', type=int, required=True)
    args = parser.parse_args()
    try:
        collect(args.workspace, args.ready_deadline_ns)
    except (OSError, ValueError, RuntimeError) as error:
        sys.exit(str(error))

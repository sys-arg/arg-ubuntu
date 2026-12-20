"""Phase B trusted X11 input and an isolated loopback page. No CDP or GUI libraries to install."""

import ctypes as ct
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import math
from pathlib import Path
import secrets
import subprocess
import sys
import threading
import time

from evidence import require


class ClientMessage(ct.Structure):
    _fields_ = [('type', ct.c_int), ('serial', ct.c_ulong), ('send_event', ct.c_int),
                ('display', ct.c_void_p), ('window', ct.c_ulong), ('message_type', ct.c_ulong),
                ('format', ct.c_int), ('data', ct.c_long * 5)]


class XEvent(ct.Union):
    _fields_ = [('client', ClientMessage), ('padding', ct.c_long * 24)]


class X11:
    def __init__(self, window, pid):
        self.window, self.pid = window, pid
        x = self.x = ct.CDLL('libX11.so.6')
        t = self.xtst = ct.CDLL('libXtst.so.6')
        ptr, ul, integer = ct.c_void_p, ct.c_ulong, ct.c_int
        p = ct.POINTER
        for lib, name, result, args in (
            (x, 'XOpenDisplay', ptr, [ct.c_char_p]),
            (x, 'XCloseDisplay', integer, [ptr]),
            (x, 'XDefaultRootWindow', ul, [ptr]),
            (x, 'XInternAtom', ul, [ptr, ct.c_char_p, integer]),
            (x, 'XGetWindowProperty', integer,
             [ptr, ul, ul, ct.c_long, ct.c_long, integer, ul, p(ul), p(integer), p(ul), p(ul), p(ptr)]),
            (x, 'XQueryTree', integer, [ptr, ul, p(ul), p(ul), p(ptr), p(ct.c_uint)]),
            (x, 'XGetInputFocus', integer, [ptr, p(ul), p(integer)]),
            (x, 'XSendEvent', integer, [ptr, ul, integer, ct.c_long, p(XEvent)]),
            (x, 'XQueryPointer', integer, [ptr, ul, p(ul), p(ul), *[p(integer)] * 4, p(ct.c_uint)]),
            (x, 'XGrabServer', integer, [ptr]), (x, 'XUngrabServer', integer, [ptr]),
            (x, 'XSync', integer, [ptr, integer]), (x, 'XFree', integer, [ptr]),
            (t, 'XTestQueryExtension', integer, [ptr, *[p(integer)] * 4]),
            (t, 'XTestFakeButtonEvent', integer, [ptr, ct.c_uint, integer, ul]),
        ):
            fn = getattr(lib, name)
            fn.restype, fn.argtypes = result, args
        self.display = x.XOpenDisplay(None)
        require(self.display, 'X11/XWayland connection unavailable')
        self.root = x.XDefaultRootWindow(self.display)
        self.pid_atom = x.XInternAtom(self.display, b'_NET_WM_PID', 1)
        self.active_atom = x.XInternAtom(self.display, b'_NET_ACTIVE_WINDOW', 1)

    def focused(self):
        return self.focus_state()['focused']

    def focus_state(self):
        focus, revert = ct.c_ulong(), ct.c_int()
        self.x.XGetInputFocus(self.display, ct.byref(focus), ct.byref(revert))
        active = self.property_window(self.root, self.active_atom, 33)
        within = self.window in self.ancestry(focus.value)
        compatible = not active or active == self.window or self.window in self.ancestry(active)
        return {'test_window': self.window, 'active_window': active, 'input_focus': focus.value,
                'focus_within_test_window': within, 'focused': within and compatible}

    def request_activation(self):
        self.check_owner()
        require(self.active_atom, 'X11 window manager does not advertise activation')
        event = XEvent()
        event.client = ClientMessage(33, 0, 1, self.display, self.window, self.active_atom,
                                     32, (ct.c_long * 5)(1, 0, 0, 0, 0))
        mask = (1 << 19) | (1 << 20)  # SubstructureNotifyMask and SubstructureRedirectMask.
        require(self.x.XSendEvent(self.display, self.root, 0, mask, ct.byref(event)),
                'X11 activation request failed')
        self.x.XSync(self.display, 0)

    def close(self):
        self.x.XCloseDisplay(self.display)

    def property_window(self, window, atom, expected_type):
        if not atom:
            return None
        x, d = self.x, self.display
        kind, fmt, count, remaining, buf = ct.c_ulong(), ct.c_int(), ct.c_ulong(), ct.c_ulong(), ct.c_void_p()
        try:
            status = x.XGetWindowProperty(d, window, atom, 0, 1, 0, expected_type,
                                         ct.byref(kind), ct.byref(fmt), ct.byref(count),
                                         ct.byref(remaining), ct.byref(buf))
            if (status == 0 and kind.value == expected_type and fmt.value == 32
                    and count.value == 1 and not remaining.value and buf):
                return ct.cast(buf, ct.POINTER(ct.c_ulong))[0]
        finally:
            if buf:
                x.XFree(buf)

    def check_owner(self):
        require(self.property_window(self.window, self.pid_atom, 6) == self.pid,
                'selected X11 window is not owned by the verified Chrome PID')

    def ancestry(self, window):
        x, d = self.x, self.display
        for _ in range(32):
            if window == self.root or window <= 1:
                return
            yield window
            root, parent, children, count = ct.c_ulong(), ct.c_ulong(), ct.c_void_p(), ct.c_uint()
            ok = x.XQueryTree(d, window, ct.byref(root), ct.byref(parent), ct.byref(children), ct.byref(count))
            if children:
                x.XFree(children)
            require(ok, 'cannot verify X11 window ancestry')
            window = parent.value
        raise RuntimeError('unresolved X11 window ancestry')

    def pointer_state(self):
        x, d = self.x, self.display
        root, child = ct.c_ulong(), ct.c_ulong()
        px, py, local_x, local_y = (ct.c_int() for _ in range(4))
        mods = ct.c_uint()
        windows = []
        target = self.root
        for _ in range(32):
            ok = x.XQueryPointer(d, target, ct.byref(root), ct.byref(child), ct.byref(px), ct.byref(py),
                                 ct.byref(local_x), ct.byref(local_y), ct.byref(mods))
            if not ok or not child.value:
                break
            windows.append(child.value)
            target = child.value
        else:
            raise RuntimeError('unresolved X11 pointer ancestry')
        extension = [ct.c_int() for _ in range(4)]
        xtest = bool(self.xtst.XTestQueryExtension(d, *(ct.byref(value) for value in extension)))
        return {'window_path': windows, 'root_xy': [px.value, py.value], 'state_mask': mods.value,
                'xtest': xtest, 'ready': bool(ok and xtest and self.window in windows and not mods.value & 0x1f00)}

    def click(self, deadline):
        x, d, t = self.x, self.display, self.xtst
        # Serialize focus, hit testing, and the down/up pair against other X clients.
        x.XGrabServer(d)
        try:
            self.check_owner()
            require(self.focused(), 'verified Chrome window is not focused')
            pointer = self.pointer_state()
            require(pointer['ready'], f'X11 pointer is not ready for Chrome window {self.window}: {pointer}')
            before = time.monotonic_ns()
            require(before < deadline, 'slot expired before input')
            down = t.XTestFakeButtonEvent(d, 1, 1, 0)
            # Always pair a successful press with release, including on an expired slot.
            up = t.XTestFakeButtonEvent(d, 1, 0, 0) if down else 0
            x.XSync(d, 0)
            after = time.monotonic_ns()
            require(down and up and after < deadline, 'XTEST delivery uncertain or exceeded slot deadline')
            return before, after
        finally:
            x.XUngrabServer(d)
            x.XSync(d, 0)


class ChromeWindow:
    """Limit native X calls even if the display server stops answering."""

    def __init__(self, window, pid):
        self.window, self.pid = window, pid

    def request(self, operation, deadline):
        timeout = (deadline - time.monotonic_ns()) / 1_000_000_000
        require(timeout > 0, 'slot expired before X11 dispatch')
        try:
            result = subprocess.run([sys.executable, '-B', __file__, operation, str(self.window),
                                     str(self.pid), str(deadline)], text=True, capture_output=True, timeout=timeout)
        except subprocess.TimeoutExpired as error:
            raise RuntimeError('X11 request exceeded its deadline; input is uncertain') from error
        require(result.returncode == 0, result.stderr.strip() or 'X11 request failed')
        return json.loads(result.stdout)

    def check_owner(self):
        self.request('owner', time.monotonic_ns() + 1_000_000_000)

    def focus_state(self):
        return self.request('focus', time.monotonic_ns() + 1_000_000_000)

    def pointer_state(self):
        return self.request('pointer', time.monotonic_ns() + 1_000_000_000)

    def request_activation(self):
        self.request('activate', time.monotonic_ns() + 1_000_000_000)

    def click(self, deadline):
        return self.request('click', deadline)


PAGE = Path(__file__).with_name('phase_b_page.html')


class PageState:
    def __init__(self, workers, delay):
        self.lock = threading.Lock()
        self.workers, self.delay = workers, delay
        self.active = False
        self.slot = None
        self.armed = None
        self.response = None
        self.report = {}
        self.seen = None
        self.document = None
        self.error = None
        self.input_started = False

    def post(self, path, data):
        require(isinstance(data, dict), 'expected object')
        with self.lock:
            now = time.monotonic_ns()
            document = data.get('document')
            require(isinstance(document, str) and 16 <= len(document) <= 80, 'invalid page identity')
            if self.document is None and path == 'progress':
                self.document = document
            require(document == self.document, 'benchmark document changed')
            if path == 'progress':
                progress = data.get('progress')
                require(isinstance(progress, list) and len(progress) == self.workers
                        and all(type(i) is int and i >= 0 for i in progress), 'invalid Web Worker progress')
                self.report, self.seen = data, now
                if self.active and (data.get('visible') is not True or data.get('focus') is not True):
                    self.error = 'local page lost visibility or focus after the workload was armed'
                return
            require(path in ('armed', 'response'), 'unknown page event')
            if self.slot is None or data.get('sample_id') != self.slot:
                return  # A late sample cannot be reassigned to the next slot.
            require(data.get('visible') is True and data.get('focus') is True, 'page is hidden or lacks focus')
            if path == 'armed':
                arm = data.get('arm_ms')
                require(self.armed is None and data.get('hit') is True
                        and type(arm) in (int, float) and math.isfinite(arm) and arm >= 0,
                        'duplicate arm, invalid time or action is obscured')
                self.armed = (now, arm)
            else:
                require(self.response is None and self.armed is not None and self.input_started
                        and data.get('trusted') is True and data.get('target') == 'action'
                        and data.get('event_type') == 'click' and type(data.get('button')) is int
                        and data['button'] == 0 and type(data.get('detail')) is int and data['detail'] > 0,
                        'duplicate response or input was not sent by the slot')
                event, handler, frame = data['event_ms'], data['handler_ms'], data['frame_ms']
                origin = data['origin_ms']
                require(all(type(v) in (int, float) and math.isfinite(v) for v in (origin, event, handler, frame))
                        and origin > 0 and 0 <= event <= handler <= frame, 'invalid DOM timing')
                self.response = {**data, 'received_ns': now, 'latency_ms': frame - handler}


def serve(workers, delay, state):
    token = secrets.token_hex(24)

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def do_GET(self):
            if self.headers.get('Host') != self.server.host or not self.path.startswith(f'/{token}/'):
                self.send_error(404)
            elif self.path == f'/{token}/':
                self.reply('text/html; charset=utf-8', PAGE.read_bytes())
            elif self.path == f'/{token}/state':
                with state.lock:
                    payload = dict(workers=workers, delay=delay, active=state.active, slot=state.slot)
                self.reply('application/json', json.dumps(payload).encode())
            else:
                self.send_error(404)

        def do_POST(self):
            if (self.headers.get('Host') != self.server.host
                    or self.headers.get('Origin') != 'http://' + self.server.host
                    or self.headers.get('Content-Type') != 'application/json'
                    or self.path not in (f'/{token}/progress', f'/{token}/armed', f'/{token}/response')):
                self.send_error(403)
                return
            try:
                length = int(self.headers.get('Content-Length', 0))
                require(0 < length <= 4096, 'invalid page payload length')
                state.post(self.path.rsplit('/', 1)[1], json.loads(self.rfile.read(length)))
            except (ValueError, KeyError, RuntimeError) as error:
                with state.lock:
                    state.error = str(error)
                self.send_error(400)
                return
            self.reply('application/json', b'{}')

        def reply(self, content_type, content):
            self.send_response(200)
            self.send_header('Content-Type', content_type)
            self.send_header('Cache-Control', 'no-store')
            self.send_header('Content-Length', str(len(content)))
            self.end_headers()
            self.wfile.write(content)

    server = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
    server.host = f'127.0.0.1:{server.server_port}'
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return server, f'http://{server.host}/{token}/'


def page_sample(state, source, verify, row, deadline):
    with state.lock:
        state.slot, state.armed, state.response, state.input_started = row['sample_id'], None, None, False
    try:
        arm_deadline = min(deadline, time.monotonic_ns() + 200_000_000)
        while time.monotonic_ns() < arm_deadline:
            with state.lock:
                require(not state.error, state.error)
                if state.armed is not None:
                    armed_ns, arm_ms = state.armed
                    state.input_started = True
                    break
            time.sleep(.005)
        else:
            return {**row, 'status': 'missing', 'reason': 'page did not arm'}
        verify()
        wall_before = time.time_ns()
        before, after = source.click(deadline)
        row.update(dispatch_start_ns=before, dispatch_end_ns=after, arm_received_ns=armed_ns, arm_ms=arm_ms)
        while time.monotonic_ns() < deadline:
            with state.lock:
                require(not state.error, state.error)
                reply = state.response
            if reply is not None and reply['received_ns'] < deadline:
                # Browser arm precedes receipt of its POST. Compare elapsed times, not Chrome's
                # native event clock translated to wall time. Allow 1 ms for browser timer precision.
                row['native_event_wall_minus_dispatch_ms'] = (reply['origin_ms'] + reply['event_ms']
                                                              - wall_before / 1_000_000)
                require(reply['received_ns'] >= before and reply['handler_ms'] >= arm_ms
                        and (reply['handler_ms'] - arm_ms + 1) * 1_000_000 >= before - armed_ns,
                        'DOM click handler ran before the native input for this slot')
                verify()
                return {**row, **reply, 'status': 'ok'}
            time.sleep(.005)
        return {**row, 'status': 'missing', 'reason': 'sent input lacked a timely response', 'abort': True}
    except (OSError, RuntimeError) as error:
        return {**row, 'status': 'failed', 'reason': str(error), 'abort': True}
    finally:
        with state.lock:
            state.slot, state.input_started = None, False


if __name__ == '__main__':
    operation, window, pid, deadline = sys.argv[1:]
    try:
        x11 = X11(int(window), int(pid))
        try:
            if operation == 'owner':
                result = x11.check_owner()
            elif operation == 'focus':
                x11.check_owner()
                result = x11.focus_state()
            elif operation == 'pointer':
                x11.check_owner()
                result = x11.pointer_state()
            elif operation == 'activate':
                result = x11.request_activation()
            elif operation == 'click':
                result = x11.click(int(deadline))
            else:
                raise RuntimeError('unknown X11 operation')
            print(json.dumps(result))
        finally:
            x11.close()
    except (OSError, RuntimeError, ValueError) as error:
        sys.exit(str(error))

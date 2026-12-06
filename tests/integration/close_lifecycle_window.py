"""Opt-in #21 helper: gracefully close this verifier's own Chrome window."""
import ctypes as c
import os
import pathlib
import select
import subprocess
import sys
import time

pid, start = int(sys.argv[1]), int(sys.argv[2])
profile = sys.argv[3]
proc = pathlib.Path('/proc') / str(pid)


def identity():
    fields = (proc / 'stat').read_text().rsplit(')', 1)[1].split()
    uid = int(next(line for line in (proc / 'status').read_text().splitlines()
                   if line.startswith('Uid:')).split()[2])
    assert int(fields[1]) == os.getppid() and int(fields[19]) == start
    assert uid == os.geteuid() and fields[0] not in ('Z', 'X')
    command = (proc / 'cmdline').read_bytes()
    assert ('--user-data-dir=' + profile).encode() in command
    assert pathlib.Path(profile).name == 'profile'
    assert pathlib.Path(profile).parent.name.startswith('launch-')


identity()
fd = os.pidfd_open(pid)
poll = select.poll()
poll.register(fd, select.POLLIN)
assert not poll.poll(0)

x = c.CDLL('libX11.so.6')
x.XOpenDisplay.argtypes = [c.c_char_p]
x.XOpenDisplay.restype = c.c_void_p
x.XDefaultRootWindow.argtypes = [c.c_void_p]
x.XDefaultRootWindow.restype = c.c_ulong
x.XInternAtom.argtypes = [c.c_void_p, c.c_char_p, c.c_int]
x.XInternAtom.restype = c.c_ulong
x.XQueryTree.argtypes = [c.c_void_p, c.c_ulong, c.POINTER(c.c_ulong),
                         c.POINTER(c.c_ulong), c.POINTER(c.POINTER(c.c_ulong)),
                         c.POINTER(c.c_uint)]
x.XGetWindowProperty.argtypes = [c.c_void_p, c.c_ulong, c.c_ulong,
                                 c.c_long, c.c_long, c.c_int, c.c_ulong,
                                 c.POINTER(c.c_ulong), c.POINTER(c.c_int),
                                 c.POINTER(c.c_ulong), c.POINTER(c.c_ulong),
                                 c.POINTER(c.POINTER(c.c_ubyte))]
x.XFree.argtypes = [c.c_void_p]
x.XSendEvent.argtypes = [c.c_void_p, c.c_ulong, c.c_int, c.c_long, c.c_void_p]
x.XSync.argtypes = [c.c_void_p, c.c_int]
x.XCloseDisplay.argtypes = [c.c_void_p]
d = x.XOpenDisplay(None)
assert d
pid_atom = x.XInternAtom(d, b'_NET_WM_PID', 0)
window = None
for _ in range(50):
    identity()
    assert not poll.poll(0)
    root, parent, children, count = c.c_ulong(), c.c_ulong(), c.POINTER(c.c_ulong)(), c.c_uint()
    assert x.XQueryTree(d, x.XDefaultRootWindow(d), c.byref(root), c.byref(parent),
                        c.byref(children), c.byref(count))
    visible = []
    for candidate in list(children[:count.value]):
        kind, fmt, items, remaining = c.c_ulong(), c.c_int(), c.c_ulong(), c.c_ulong()
        value = c.POINTER(c.c_ubyte)()
        result = x.XGetWindowProperty(d, candidate, pid_atom, 0, 1, 0, 0, c.byref(kind),
                                      c.byref(fmt), c.byref(items), c.byref(remaining),
                                      c.byref(value))
        matched = result == 0 and fmt.value == 32 and items.value == 1 and bool(value)
        if matched:
            matched = c.cast(value, c.POINTER(c.c_ulong))[0] == pid
        if value:
            x.XFree(value)
        if not matched:
            continue
        view = subprocess.run(['xwininfo', '-id', str(candidate)], capture_output=True, text=True)
        if view.returncode == 0 and 'Map State: IsViewable' in view.stdout:
            visible.append((candidate, view.stdout))
    x.XFree(children)
    if len(visible) == 1:
        window, description = visible[0]
        print(description, flush=True)
        break
    time.sleep(.1)
assert window is not None, 'Expected one visible window for this verifier-owned Chrome PID'


class Data(c.Union):
    _fields_ = [('b', c.c_char * 20), ('s', c.c_short * 10), ('l', c.c_long * 5)]


class Message(c.Structure):
    _fields_ = [('type', c.c_int), ('serial', c.c_ulong), ('send_event', c.c_int),
                ('display', c.c_void_p), ('window', c.c_ulong),
                ('message_type', c.c_ulong), ('format', c.c_int), ('data', Data)]


identity()
assert not poll.poll(0)
storage = (c.c_long * 24)()
event = c.cast(storage, c.POINTER(Message)).contents
event.type, event.send_event, event.display, event.window = 33, 1, d, window
event.message_type, event.format = x.XInternAtom(d, b'WM_PROTOCOLS', 0), 32
event.data.l[0] = x.XInternAtom(d, b'WM_DELETE_WINDOW', 0)
assert x.XSendEvent(d, window, 0, 0, c.byref(storage))
x.XSync(d, 0)
x.XCloseDisplay(d)
os.close(fd)
print(f'OWN_GUI_CLOSE pid={pid} window={window:#x}', flush=True)

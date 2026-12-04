# SPDX-License-Identifier: GPL-2.0-or-later
"""Stands in for RecompLauncher's achievements channel to test tlg_rl_ach.cpp (rl-ach-test).

    python tests/rl_ach_fake_launcher.py <rl-ach-test exe>

Opens the channel (a byte-mode named pipe on Windows, a Unix socket elsewhere), starts the test with
RL_SESSION set, answers hello with "quiet" and checks what comes back. Our own test, written for
the channel as documented in Recomp Achievements docs/SPEC.md.
"""
import json
import os
import subprocess
import sys
import tempfile
import threading

exe = os.path.abspath(sys.argv[1])
work = tempfile.mkdtemp()
store = os.path.join(work, 'trophies.txt')
with open(store, 'w') as f:
    f.write('# test\n1000 1700000000 Mischief\n')  # an unlock from before this session
got = []


def handle(read_line, write):
    while True:
        raw = read_line()
        if not raw:
            return
        msg = json.loads(raw)
        got.append(msg)
        if msg['t'] == 'hello':
            write(b'{"t":"quiet"}\n')


if os.name == 'nt':
    import ctypes
    from ctypes import wintypes
    k32 = ctypes.WinDLL('kernel32', use_last_error=True)
    k32.CreateNamedPipeW.restype = wintypes.HANDLE
    session = r'\\.\pipe\RecompLauncher-tlgtest-%d' % os.getpid()
    PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE, PIPE_READMODE_BYTE, PIPE_WAIT = 3, 0, 0, 0
    pipe = k32.CreateNamedPipeW(session, PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
                                2, 4096, 4096, 0, None)
    assert pipe != wintypes.HANDLE(-1).value, ctypes.get_last_error()

    def serve():
        k32.ConnectNamedPipe(pipe, None)
        buf = b''

        def read_line():
            nonlocal buf
            while b'\n' not in buf:
                chunk = ctypes.create_string_buffer(4096)
                n = wintypes.DWORD()
                if not k32.ReadFile(pipe, chunk, 4096, ctypes.byref(n), None) or not n.value:
                    return b''
                buf += chunk.raw[:n.value]
            line, buf = buf.split(b'\n', 1)
            return line

        def write(data):
            n = wintypes.DWORD()
            k32.WriteFile(pipe, data, len(data), ctypes.byref(n), None)

        handle(read_line, write)
else:
    import socket
    session = os.path.join(work, 'rl.sock')
    srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    srv.bind(session)
    srv.listen(1)

    def serve():
        conn, _ = srv.accept()
        f = conn.makefile('rwb')

        def write(data):
            f.write(data)
            f.flush()

        handle(lambda: f.readline().rstrip(b'\n'), write)

threading.Thread(target=serve, daemon=True).start()
out = subprocess.run([exe, store], env=dict(os.environ, RL_SESSION=session), capture_output=True, text=True,
                     timeout=30)
print('test printed:', out.stdout.strip())
print('launcher got:', json.dumps(got))
ok = (len(got) >= 3 and got[0]['t'] == 'hello' and got[0]['console'] == 'ps4' and got[0]['memory'] is False
      and {'t': 'native', 'id': 1000, 'earlier': True} in got
      and {'t': 'native', 'id': 1001} in got
      and 'unlock=1 quiet=1' in out.stdout)
print('PASS' if ok else 'FAIL')
sys.exit(0 if ok else 1)

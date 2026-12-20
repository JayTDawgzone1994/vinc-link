"""Measure the native probe only. Optional PTY forwarding is test infrastructure."""

from contextlib import ExitStack
import os
import socket
import subprocess
import sys
import time


def relay(listener, child, deadline):
    import pty
    import select
    import tty

    # Each TCP connection pair owns a fresh private PTY. Never open a named
    # device. Raw mode disables echo, line processing and XON/XOFF.
    for _ in range(2):
        with ExitStack() as resources:
            def accept():
                while time.monotonic() < deadline and child.poll() is None:
                    try:
                        peer, _ = listener.accept()
                    except TimeoutError:
                        continue
                    resources.enter_context(peer)
                    peer.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                    return peer
                raise RuntimeError("missing loopback connection")

            host = accept()
            device = accept()
            master, slave = pty.openpty()
            resources.callback(os.close, master)
            resources.callback(os.close, slave)
            tty.setraw(slave)
            # Feed H -> master -> slave -> D and D -> slave -> master -> H.
            routes = {host.fileno(): master, slave: device.fileno(),
                      device.fileno(): slave, master: host.fileno()}
            pending = {fd: bytearray() for fd in routes}
            for fd in routes:
                os.set_blocking(fd, False)

            while time.monotonic() < deadline:
                if child.poll() is not None:
                    raise RuntimeError("transport probe exited before EOF")
                readable = [src for src, dst in routes.items() if len(pending[dst]) < 4096]
                writable = [fd for fd, data in pending.items() if data]
                reads, writes, _ = select.select(readable, writable, [], 0.2)
                for dst in writes:
                    try:
                        sent = os.write(dst, pending[dst][:17])
                    except BlockingIOError:
                        continue
                    del pending[dst][:sent]
                ended = False
                for src in reads:
                    buf = pending[routes[src]]
                    try:
                        chunk = os.read(src, min(31, 4096 - len(buf)))
                    except BlockingIOError:
                        continue
                    if not chunk:
                        if src != device.fileno() or any(pending.values()):
                            raise RuntimeError("unexpected EOF or unconsumed PTY bytes")
                        host.shutdown(socket.SHUT_WR)
                        ended = True
                        break
                    buf.extend(chunk)
                if ended:
                    break
            else:
                raise TimeoutError("PTY forwarding exceeded deadline")


def windows_usage(child):
    # Test-only process accounting. Framework transport calls only OSAL.
    import ctypes as ct
    from ctypes import wintypes as wt

    class Counters(ct.Structure):
        _fields_ = [("cb", wt.DWORD), ("faults", wt.DWORD),
                    ("peak_working_set", ct.c_size_t), ("other", ct.c_size_t * 7)]

    handle = wt.HANDLE(int(child._handle))
    times = [ct.c_uint64() for _ in range(4)]
    if not ct.windll.kernel32.GetProcessTimes(handle, *(ct.byref(t) for t in times)):
        raise ct.WinError()
    memory = Counters()
    memory.cb = ct.sizeof(memory)
    if not ct.windll.psapi.GetProcessMemoryInfo(handle, ct.byref(memory), memory.cb):
        raise ct.WinError()
    return (times[2].value + times[3].value) / 1e7, memory.peak_working_set


def usage(child):
    if os.name == "nt":
        return windows_usage(child)
    import resource
    stats = resource.getrusage(resource.RUSAGE_CHILDREN)
    scale = 1 if sys.platform == "darwin" else 1024
    return stats.ru_utime + stats.ru_stime, stats.ru_maxrss * scale


def run(probe, mode):
    with ExitStack() as resources:
        args = [probe]
        if mode == "pty":
            listener = resources.enter_context(socket.create_server(("127.0.0.1", 0)))
            listener.settimeout(0.2)
            args.extend(["--relay", str(listener.getsockname()[1])])
        elif mode == "idle":
            args.append("--idle")
        elif mode != "active":
            raise ValueError("unknown mode")

        start = time.monotonic()
        deadline = start + 20
        child = subprocess.Popen(args)
        try:
            if mode == "pty":
                relay(listener, child, deadline)
            status = child.wait(timeout=max(0, deadline - time.monotonic()))
            wall = time.monotonic() - start
            if status:
                raise RuntimeError(f"probe failed ({status})")
            cpu, peak = usage(child)
            print(f"probe_wall_s={wall:.4f} probe_cpu_s={cpu:.4f} "
                  f"process_cpu_pct={100 * cpu / wall:.2f} peak_resident_bytes={peak}")
        finally:
            if child.poll() is None:
                child.kill()
                child.wait(timeout=2)


if __name__ == "__main__":
    run(*sys.argv[1:])

#!/usr/bin/env python3
"""Run existing live verification tests against an isolated local daemon."""
import argparse
import os
import socket
import subprocess
import tempfile
import time
from pathlib import Path

from live_pi import edge_cases, run, soak


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('binary', type=Path)
    parser.add_argument('--soak', type=float, default=3)
    parser.add_argument('--edges', action='store_true')
    args = parser.parse_args()
    binary = args.binary.resolve()
    guard = binary.parent / 'liballoc_guard.so'
    if not guard.is_file():
        raise FileNotFoundError(guard)
    with tempfile.TemporaryDirectory(prefix='netaudio-live-') as home, socket.socket() as reservation:
        reservation.bind(('127.0.0.1', 0))
        port = reservation.getsockname()[1]
        reservation.close()
        env = dict(os.environ, HOME=home, LD_PRELOAD=str(guard))
        with open(Path(home) / 'daemon.log', 'w+b') as log:
            proc = subprocess.Popen(
                [str(binary), '--relaxed', '--port', str(port), '--http-port', '0',
                 '--partial-write', '37', '--verify-ppm', '350'], env=env, stdout=log, stderr=log)
            try:
                for _ in range(100):
                    if proc.poll() is not None:
                        raise RuntimeError('isolated verification daemon exited')
                    try:
                        with socket.create_connection(('127.0.0.1', port), .1):
                            break
                    except OSError:
                        time.sleep(.02)
                else:
                    raise TimeoutError('isolated verification daemon did not start')
                run('127.0.0.1', port, .15)
                if args.edges:
                    edge_cases('127.0.0.1', port)
                if args.soak:
                    soak('127.0.0.1', port, args.soak)
            finally:
                if proc.poll() is None:
                    proc.terminate()
                proc.wait(timeout=10)
                if proc.returncode:
                    log.seek(0)
                    raise RuntimeError(log.read().decode(errors='replace'))


if __name__ == '__main__':
    main()

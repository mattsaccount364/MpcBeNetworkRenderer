#!/usr/bin/env python3
"""Exercise the actual Windows client against an isolated loopback protocol peer."""
import argparse
import os
import select
import socket
import struct
import subprocess
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
PRODUCER = ROOT / 'out' / 'x64' / 'Release' / 'RendererTests.exe'
MAGIC = 0x31414e4d
CONTROL = 384
HEADER = 64


def receive_exact(sock, count):
    data = bytearray()
    while len(data) < count:
        part = sock.recv(count - len(data))
        if not part:
            raise EOFError('peer closed during handshake')
        data.extend(part)
    return data


def run_case(encoding, channels, sample_size, samples, benchmark=False):
    frame_bytes = channels * (2 if encoding in (1, 10, 12) else 3 if encoding == 2 else 4)
    rate = 48000 if encoding == 10 else 192000
    byte_rate = rate * frame_bytes
    expected = bytes((i * 17 + 11) & 255 for i in range(sample_size)) * samples
    with tempfile.TemporaryDirectory(prefix='netaudio-packets-') as home, socket.socket() as listener:
        listener.bind(('127.0.0.1', 0))
        listener.listen(2)
        listener.settimeout(5)
        env = dict(os.environ, LOCALAPPDATA=home)
        proc = subprocess.Popen(
            [str(PRODUCER), '--packet-producer', str(listener.getsockname()[1]), str(encoding),
             str(channels), str(sample_size), str(samples)],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env)
        control = media = None
        started = time.monotonic()
        captured = bytearray()
        records = 0
        try:
            control, _ = listener.accept()
            control.settimeout(5)
            hello = receive_exact(control, CONTROL)
            assert struct.unpack_from('<H', hello, 6)[0] == 1
            struct.pack_into('<H', hello, 6, 10)
            struct.pack_into('<Q', hello, 80 + 9 * 8, 64 * 1024 * 1024)
            control.sendall(hello)
            control.setblocking(False)
            listener.setblocking(False)
            incoming = bytearray()
            payload = bytearray()
            current = None
            generation = 0
            template = hello
            last_stats = 0
            reported = 0
            reported_final = False
            deadline = started + (4 if benchmark else 15)
            while time.monotonic() < deadline:
                if len(captured) == len(expected) and proc.poll() is not None:
                    break
                now = time.monotonic()
                if generation and not reported_final and now - last_stats >= .02:
                    stats = bytearray(template)
                    struct.pack_into('<H', stats, 6, 9)
                    struct.pack_into('<Q', stats, 8, 0)
                    struct.pack_into('<Q', stats, 24, generation)
                    struct.pack_into('<Q', stats, 80, 2)
                    struct.pack_into('<Q', stats, 80 + 2 * 8, time.monotonic_ns())
                    # The receiver is primed and consuming nothing.
                    reported = len(captured)
                    struct.pack_into('<Q', stats, 80 + 4 * 8, reported)
                    struct.pack_into('<Q', stats, 80 + 8 * 8, reported)
                    struct.pack_into('<Q', stats, 80 + 9 * 8, 64 * 1024 * 1024)
                    control.sendall(stats)
                    last_stats = now
                    reported_final = len(captured) == len(expected)
                ready, _, _ = select.select([listener, control] + ([media] if media else []), [], [], .01)
                for sock in ready:
                    if sock is listener:
                        assert media is None
                        media, _ = listener.accept()
                        media.settimeout(5)
                        media_hello = receive_exact(media, CONTROL)
                        assert struct.unpack_from('<H', media_hello, 6)[0] == 1
                        media.setblocking(False)
                    elif sock is control:
                        try:
                            data = control.recv(65536)
                        except (ConnectionResetError, ConnectionAbortedError) as error:
                            stdout, stderr = proc.communicate(timeout=5)
                            if proc.returncode == 0 and captured == expected:
                                return len(captured), time.monotonic() - started, records
                            raise AssertionError(('control reset', proc.returncode, stdout, stderr,
                                                  len(captured))) from error
                        if not data:
                            if len(captured) == len(expected):
                                break
                            raise EOFError('control closed before all bytes arrived')
                        incoming.extend(data)
                        while len(incoming) >= CONTROL:
                            record = bytearray(incoming[:CONTROL])
                            del incoming[:CONTROL]
                            kind = struct.unpack_from('<H', record, 6)[0]
                            if kind == 2:
                                generation = struct.unpack_from('<Q', record, 24)[0]
                                template = bytearray(record)
                                struct.pack_into('<Q', record, 80 + 9 * 8, 64 * 1024 * 1024)
                            if kind == 14:
                                struct.pack_into('<Q', record, 80, struct.unpack_from('<Q', record, 80 + 9 * 8)[0])
                            else:
                                struct.pack_into('<H', record, 6, 10)
                            control.sendall(record)
                    else:
                        data = media.recv(65536)
                        if not data:
                            media.close()
                            media = None
                            continue
                        payload.extend(data)
                        while True:
                            if current is None:
                                if len(payload) < HEADER:
                                    break
                                magic, version, kind, gen, offset, pts, size = struct.unpack_from(
                                    '<IHHQQqI', payload)
                                del payload[:HEADER]
                                assert (magic, version, kind, gen) == (MAGIC, 3, 0x100, generation)
                                assert offset == len(captured)
                                assert 0 < size <= 65536 and size % frame_bytes == 0, (
                                    'unaligned record', encoding, channels, size, frame_bytes)
                                if offset + size > 2 * byte_rate:
                                    assert offset + size - reported <= max(size, byte_rate // 10), (
                                        'too much unconfirmed audio', offset, size, reported)
                                sample_number, sample_offset = divmod(offset, sample_size)
                                expected_pts = ((sample_number * (sample_size // frame_bytes) * 10000000 // rate)
                                                + (sample_offset // frame_bytes) * 10000000 // rate)
                                assert pts == expected_pts, (pts, expected_pts, offset)
                                current = size
                            if len(payload) < current:
                                break
                            captured.extend(payload[:current])
                            del payload[:current]
                            records += 1
                            current = None
                if len(captured) == len(expected) and proc.poll() is not None:
                    break
            if benchmark:
                elapsed = time.monotonic() - started
                assert captured == expected[:len(captured)], 'payload mismatch'
                return len(captured), elapsed, records
            assert len(captured) == len(expected), (len(captured), len(expected))
            assert captured == expected, 'payload mismatch'
            stdout, stderr = proc.communicate(timeout=5)
            assert proc.returncode == 0, (proc.returncode, stdout, stderr)
            return len(captured), time.monotonic() - started, records
        finally:
            if proc.poll() is None:
                proc.terminate()
                proc.communicate(timeout=5)
            if media:
                media.close()
            if control:
                control.close()


def main():
    global PRODUCER
    parser = argparse.ArgumentParser()
    parser.add_argument('--benchmark', action='store_true')
    parser.add_argument('--producer', type=Path, default=PRODUCER)
    args = parser.parse_args()
    PRODUCER = args.producer
    if args.benchmark:
        for label, encoding, sample_size, samples, target in [
                ('8-channel PCM', 3, 1920, 5000, 7680000),
                ('TrueHD carrier', 12, 61440, 500, 3840000)]:
            count, elapsed, records = run_case(encoding, 8, sample_size, samples, True)
            rate = count / elapsed
            print(f'{label} loopback: {rate:.0f} payload bytes/s; {records} records')
            assert rate >= target, (label, rate, target)
        return
    for encoding in range(1, 5):
        for channels in range(1, 9):
            frame = channels * (2 if encoding == 1 else 3 if encoding == 2 else 4)
            size = (65536 // frame + 1) * frame
            count, _, records = run_case(encoding, channels, size, 1)
            assert count == size and records >= 2
    for encoding, channels in [(2, 8), (3, 8)]:
        frame = channels * (3 if encoding == 2 else 4)
        limit = 65536 - 65536 % frame
        for size in (limit, limit + frame, limit * 2 + frame):
            count, _, records = run_case(encoding, channels, size, 2)
            assert count == size * 2 and records == 2 * ((size + limit - 1) // limit)
    # Cross the preroll threshold with both small PCM records and individual
    # encoded records larger than the entire 100 ms send window.
    run_case(1, 1, 3840, 320)
    count, _, records = run_case(10, 2, 65536, 12)
    assert count == 65536 * 12 and records == 12
    print('Windows PCM packet alignment and payload reconstruction passed')


if __name__ == '__main__':
    main()

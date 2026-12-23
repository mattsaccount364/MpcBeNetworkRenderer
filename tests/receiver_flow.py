#!/usr/bin/env python3
"""Receiver pacing and socket-reset regressions; always use isolated simulated output."""
import argparse
import json
import os
from pathlib import Path
import socket
import struct
import subprocess
import tempfile
import threading
import time
import urllib.request

from capture_output import port_number
from headless_live import fixture
from live_pi import (Client, DRAIN, EOS, FLUSH, FORMAT, PAUSE, PROTOCOL_VERSION,
                     RUN, STATS, STOP, wait_for)

LOW_PCM = (1, 32000, 1, 16, 16, 4, 48000)
MAX_PCM = (3, 192000, 8, 32, 24, 0x63f, 48000)
TRUEHD = (12, 192000, 8, 16, 16, 0x63f, 48000)
CAPACITY = 512 * 1024 * 1024


def byte_rate(fmt):
    return fmt[1] * fmt[2] * fmt[3] // 8


def pattern(size):
    return bytes((i * 17 + 3) & 255 for i in range(size))


def crc64(data):
    table = []
    for value in range(256):
        for _ in range(8):
            value = (value >> 1) ^ (0xc96c5795d7870f42 if value & 1 else 0)
        table.append(value)
    crc = 0
    for value in data:
        crc = (crc >> 8) ^ table[(crc ^ value) & 255]
    return crc


class Sender:
    def __init__(self, receiver, fmt, total, body, generation=1, offset=0):
        self.peer = receiver.client.data_socket(generation)
        self.peer.settimeout(10)
        self.stopping = False
        self.error = None

        def send():
            try:
                at = 0
                frame = fmt[2] * fmt[3] // 8
                limit = 65536 - 65536 % frame
                while at < total:
                    body_at = at % len(body)
                    payload = body[body_at:body_at + min(limit, total - at)]
                    position = offset + at
                    header = bytearray(64)
                    struct.pack_into('<IHHQQqIIQ', header, 0, 0x31414e4d, PROTOCOL_VERSION,
                                     0x100, generation, position,
                                     position * 10000000 // byte_rate(fmt), len(payload), 0,
                                     receiver.client.connection)
                    self.peer.sendall(header + payload)
                    at += len(payload)
            except OSError as error:
                if not self.stopping:
                    self.error = error

        self.thread = threading.Thread(target=send)
        receiver.senders.append(self)
        self.thread.start()

    def close(self, reset=False):
        self.stopping = True
        if self.peer is not None:
            if reset:
                self.peer.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack('ii', 1, 0))
            else:
                try:
                    self.peer.shutdown(socket.SHUT_RDWR)
                except OSError:
                    pass
            self.peer.close()
        self.thread.join(timeout=12)
        assert not self.thread.is_alive(), 'sender did not stop'
        self.peer = None


class Receiver:
    def __init__(self, binary, guard):
        self.binary, self.guard = binary, guard
        self.senders = []

    def __enter__(self):
        self.home = tempfile.TemporaryDirectory(prefix='netaudio-flow-')
        self.port, self.http_port = port_number(), port_number()
        while self.http_port == self.port:
            self.http_port = port_number()
        self.proc = subprocess.Popen(
            [self.binary, '--relaxed', '--port', str(self.port), '--http-port', str(self.http_port)],
            env=dict(os.environ, HOME=self.home.name, LD_PRELOAD=self.guard),
            stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        self.client = None
        try:
            for _ in range(150):
                try:
                    self.client = Client('127.0.0.1', self.port)
                    return self
                except ConnectionRefusedError:
                    if self.proc.poll() is not None:
                        raise RuntimeError(self.proc.stderr.read().decode())
                    time.sleep(.02)
            raise AssertionError('isolated receiver did not start')
        except BaseException:
            self.__exit__(None, None, None)
            raise

    def __exit__(self, *_):
        try:
            for sender in self.senders:
                sender.close()
            if self.client:
                self.client.close()
            started = time.monotonic()
            if self.proc.poll() is None:
                self.proc.terminate()
            try:
                _, stderr = self.proc.communicate(timeout=2)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.communicate()
                raise AssertionError('receiver shutdown was delayed')
            assert self.proc.returncode == 0, (self.proc.returncode, stderr.decode())
            assert time.monotonic() - started < 1, 'receiver shutdown was delayed'
        finally:
            self.home.cleanup()

    def diagnostics(self):
        with urllib.request.urlopen(f'http://127.0.0.1:{self.http_port}/api/v1/stats', timeout=2) as reply:
            return json.load(reply)


def timed_command(receiver, kind, generation=1, **kwargs):
    started = time.monotonic()
    result = receiver.client.command(kind, generation=generation, **kwargs)[2]
    assert time.monotonic() - started < 1, ('control delayed by receiver wait', kind)
    return result


def network_task(receiver):
    return next(p for p in Path('/proc', str(receiver.proc.pid), 'task').iterdir()
                if (p / 'comm').read_text().strip() == 'audio-network')


def cpu_ticks(task):
    fields = (task / 'stat').read_text().rsplit(')', 1)[1].split()
    return int(fields[11]) + int(fields[12])


def measure_rate(receiver, fmt, body):
    first = receiver.client.command(STATS)[2]
    task = network_task(receiver)
    before = cpu_ticks(task)
    started = time.monotonic()
    time.sleep(1.2)
    last = receiver.client.command(STATS)[2]
    elapsed = time.monotonic() - started
    received = last[4] - first[4]
    rate = byte_rate(fmt)
    # One complete record of quantization is allowed at the sample boundaries.
    assert 1.4 * rate * elapsed - len(body) <= received <= 2 * rate * elapsed + len(body), (
        'paced receive rate', fmt, received / rate / elapsed)
    assert last[8] > 10 * rate and last[9] == CAPACITY, 'read-ahead was capped at ten seconds'
    cpu = 100 * (cpu_ticks(task) - before) / os.sysconf('SC_CLK_TCK') / elapsed
    print(f'{fmt[0]} / {fmt[1]} Hz: paced intake {received / rate / elapsed:.2f}x, '
          f'network CPU {cpu:.1f}%', flush=True)


def fill_start(receiver, fmt, total, body):
    configured = receiver.client.command(FORMAT, fmt=fmt)[2]
    assert configured[19] == 1 and configured[36] == 3, 'receiver did not select simulated output'
    started = time.monotonic()
    sender = Sender(receiver, fmt, total, body)
    wait_for(receiver.client, lambda s: s[4] >= 10 * byte_rate(fmt), timeout=3)
    assert time.monotonic() - started < 2.5, 'initial ten seconds did not fill freely'
    measure_rate(receiver, fmt, body)
    return sender


def short_tail(receiver, fmt, generation=2, drain=False):
    body = fixture() * 2 if fmt == TRUEHD else pattern(byte_rate(fmt) // 20)
    sender = Sender(receiver, fmt, len(body), body, generation)
    status = wait_for(receiver.client, lambda s: s[4] == len(body), timeout=1)
    assert status[6] == 0, status
    timed_command(receiver, DRAIN if drain else EOS, generation, values=(len(body),))
    timed_command(receiver, RUN, generation)
    done = wait_for(receiver.client, lambda s: s[6] == len(body) and s[0] == (9 if drain else 2))
    assert done[14] == done[15] == crc64(body), 'tail CRC/accounting differs'
    assert done[16] == 0 and done[32] == 1, 'allocation guard failed'
    assert done[11] == done[27] == done[33] == 0, done
    sender.close()
    timed_command(receiver, STOP, generation)


def pacing(binary, guard, fmt):
    with Receiver(binary, guard) as receiver:
        rate = byte_rate(fmt)
        body = fixture() if fmt == TRUEHD else pattern(rate // 100)
        total = rate * (20 if fmt == TRUEHD else 12)
        sender = fill_start(receiver, fmt, total, body)
        if fmt == LOW_PCM:
            wait_for(receiver.client, lambda s: s[4] == total)
            sender.close()
            timed_command(receiver, RUN)
            wait_for(receiver.client, lambda s: s[8] < 8.8 * rate)
            # Refill entirely below ten seconds: an old pacing deadline must not apply.
            started = time.monotonic()
            extra = rate * 4 // 5
            sender = Sender(receiver, fmt, extra, body, offset=total)
            wait_for(receiver.client, lambda s: s[4] == total + extra, timeout=1)
            assert time.monotonic() - started < .3, 'refill below ten seconds remained paced'
        else:
            # Reconnect above the watermark, retaining the committed bytes and pacing.
            session, sequence = receiver.client.session, receiver.client.sequence
            receiver.client.close()
            sender.close()
            time.sleep(.1)
            receiver.client = Client('127.0.0.1', receiver.port, session=session, connection=2,
                                     resume=True)
            receiver.client.sequence = sequence
            accepted = receiver.client.status[4]
            sender = Sender(receiver, fmt, rate * 6, body, offset=accepted)
            measure_rate(receiver, fmt, body)
            timed_command(receiver, RUN)
        time.sleep(.05)
        timed_command(receiver, PAUSE)
        flushed = timed_command(receiver, FLUSH, 2)
        sender.close()
        assert flushed[4] == 0 and flushed[23] == flushed[24] + flushed[25], flushed
        short_tail(receiver, fmt, drain=fmt == LOW_PCM)
        if fmt == LOW_PCM:
            # Large records at the lowest carrier rate leave a 512 ms pacing
            # deadline. Stop and process shutdown must interrupt that wait.
            for generation in (3, 4):
                receiver.client.command(FORMAT, generation=generation, fmt=fmt)
                sender = Sender(receiver, fmt, rate * 14, pattern(65536), generation)
                wait_for(receiver.client, lambda s: s[4] >= 10 * rate)
                if generation == 3:
                    stopped = timed_command(receiver, STOP, generation)
                    assert stopped[23] == stopped[25] and stopped[24] == 0, stopped
                    sender.close()
                else:
                    started = time.monotonic()
                    receiver.proc.terminate()
                    receiver.proc.wait(timeout=1)
                    assert time.monotonic() - started < .3, 'shutdown did not wake paced receiving'


def thread_cpu(task, seconds=.5):
    before, started = cpu_ticks(task), time.monotonic()
    time.sleep(seconds)
    return 100 * (cpu_ticks(task) - before) / os.sysconf('SC_CLK_TCK') / (time.monotonic() - started)


def full_ring(binary, guard):
    with Receiver(binary, guard) as receiver:
        body = pattern(65536)
        sender = fill_start(receiver, MAX_PCM, CAPACITY + len(body), body)
        full = wait_for(receiver.client, lambda s: s[4] == CAPACITY, timeout=65)
        assert full[8] == full[9] == CAPACITY and full[6] == 0, full
        deadline = time.monotonic() + 2
        while time.monotonic() < deadline:
            partial = int(receiver.diagnostics()['diagnostics']['transport_health']['partial_record_bytes'])
            if partial == 64 + len(body):
                break
            time.sleep(.02)
        assert partial == 64 + len(body), 'complete extra record was not retained'
        timed_command(receiver, PAUSE)
        task = network_task(receiver)
        before = thread_cpu(task)
        sender.close(reset=True)
        after = thread_cpu(task)
        assert before < 10 and after < 10, ('full-buffer receiver spun', before, after)
        assert receiver.client.command(STATS)[2][4] == CAPACITY, 'full ring accepted excess data'
        print(f'Full ring: network CPU {before:.1f}%, after peer reset {after:.1f}%', flush=True)
        timed_command(receiver, RUN)
        admitted = wait_for(receiver.client, lambda s: s[4] == CAPACITY + len(body))
        assert admitted[6] >= len(body) and admitted[27] == 0, 'pending record was lost'
        flushed = timed_command(receiver, FLUSH, 2)
        assert flushed[23] == CAPACITY + len(body) == flushed[24] + flushed[25], flushed
        short_tail(receiver, MAX_PCM)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('binary')
    parser.add_argument('guard')
    args = parser.parse_args()
    pacing(args.binary, args.guard, LOW_PCM)
    pacing(args.binary, args.guard, TRUEHD)
    full_ring(args.binary, args.guard)
    print('Receiver pacing, full-buffer reset, cancellation, CRC and allocation checks passed')


if __name__ == '__main__':
    main()

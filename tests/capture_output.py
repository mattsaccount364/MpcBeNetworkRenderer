#!/usr/bin/env python3
"""Capture software output without opening ALSA or a physical HDMI receiver."""
import argparse
import os
import socket
import struct
import subprocess
import tempfile
import time
from pathlib import Path

from headless_live import fixture
from live_pi import (Client, DRAIN, EOS, FLUSH, FORMAT, HELLO, PAUSE, PROTOCOL_VERSION,
                     RUN, STOP, packet, receive, wait_for)

MAGIC = 0x31414e4d
PAUSE_HEADER = struct.pack('<4H', 0xf872, 0x4e1f, 3, 32)


def port_number():
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0))
        return sock.getsockname()[1]


def send_media(client, fmt, data, peer=None, offset=0, generation=1, chunk=3000):
    frame_bytes = fmt[2] * fmt[3] // 8
    chunk = chunk // frame_bytes * frame_bytes
    if peer is None:
        peer = client.data_socket(generation)
    for at in range(0, len(data), chunk):
        body = data[at:at + chunk]
        position = offset + at
        header = bytearray(64)
        struct.pack_into('<IHHQQqIIQ', header, 0, MAGIC, PROTOCOL_VERSION, 0x100, generation, position,
                         (position // frame_bytes) * 10000000 // fmt[1], len(body), 0,
                         client.connection)
        peer.sendall(header + body)
    return peer


def capture(binary, fmt, media, expected_error=0, scenario='normal', replacement=b''):
    port = port_number()
    with tempfile.TemporaryDirectory(prefix='netaudio-capture-') as home:
        path = Path(home) / 'capture.bin'
        env = dict(os.environ, HOME=home)
        proc = subprocess.Popen([binary, str(port), str(path)], stdout=subprocess.DEVNULL,
                                stderr=subprocess.PIPE, env=env)
        client = peer = None
        try:
            for _ in range(100):
                try:
                    client = Client('127.0.0.1', port)
                    break
                except ConnectionRefusedError:
                    if proc.poll() is not None:
                        raise RuntimeError(proc.stderr.read().decode())
                    time.sleep(.02)
            assert client is not None, 'capture listener did not start'
            client.command(FORMAT, fmt=fmt)
            generation = 1
            initial = (media[:-6096] if scenario in ('starvation', 'reconnect')
                       else media[:len(media) // 2] if scenario == 'drain' else media)
            peer = send_media(client, fmt, initial, generation=generation)
            wait_for(client, lambda s: s[4] == len(initial))
            if scenario == 'drain':
                client.command(DRAIN, values=(len(initial),))
            elif scenario not in ('starvation', 'flush', 'reconnect'):
                client.command(EOS, generation=generation, values=(len(media),))
            client.command(RUN, generation=generation, error=expected_error)
            expected = len(media)
            if scenario == 'pause':
                client.command(PAUSE)
                time.sleep(.15)
                client.command(RUN)
            elif scenario == 'gain':
                client.command(12, values=((-10000) & ((1 << 64) - 1),))
            elif scenario == 'starvation':
                wait_for(client, lambda s: s[0] == 9, timeout=8)
                send_media(client, fmt, media[len(initial):], peer, len(initial))
                wait_for(client, lambda s: s[4] == len(media))
                client.command(EOS, values=(len(media),))
            elif scenario == 'reconnect':
                session, sequence = client.session, client.sequence
                client.close()
                peer.close()
                peer = None
                time.sleep(.3)
                client = Client('127.0.0.1', port, session=session, connection=2, resume=True)
                client.sequence = sequence
                assert client.status[4] == len(initial), 'reconnect lost the committed offset'
                peer = send_media(client, fmt, media[len(initial):], offset=len(initial))
                wait_for(client, lambda s: s[4] == len(media))
                client.command(EOS, values=(len(media),))
            elif scenario == 'flush':
                client.command(FLUSH, generation=2)
                peer.close()
                generation = 2
                expected = len(replacement)
                peer = send_media(client, fmt, replacement, generation=generation)
                wait_for(client, lambda s: s[4] == expected)
                client.command(EOS, generation=generation, values=(expected,))
                client.command(RUN, generation=generation)
            elif scenario == 'drain':
                wait_for(client, lambda s: s[6] == len(initial))
                send_media(client, fmt, media[len(initial):], peer, len(initial))
                wait_for(client, lambda s: s[4] == len(media))
                client.command(DRAIN, values=(len(media),))
            if expected_error:
                done = wait_for(client, lambda s: s[0] == 8 and s[27] > 0)
                assert done[4] == len(media) and done[5] == 0, done
            else:
                done = wait_for(client, lambda s: s[6] == expected and
                                (scenario == 'drain' or s[0] == 2),
                                timeout=10)
                assert (scenario == 'drain' or done[14] == done[15]) and done[11] == 0 and done[27] == 0, done
            client.command(STOP, generation=generation)
        finally:
            if peer:
                peer.close()
            if client:
                client.close()
            if proc.poll() is None:
                proc.terminate()
            _, stderr = proc.communicate(timeout=10)
        assert proc.returncode == 0, (proc.returncode, stderr.decode())
        return path.read_bytes()


def ownership(binary):
    port = port_number()
    with tempfile.TemporaryDirectory(prefix='netaudio-owner-') as home:
        proc = subprocess.Popen([binary, str(port), str(Path(home) / 'capture.bin')],
                                stdout=subprocess.DEVNULL, stderr=subprocess.PIPE,
                                env=dict(os.environ, HOME=home))
        client = peer = None
        try:
            for _ in range(100):
                try:
                    client = Client('127.0.0.1', port)
                    break
                except ConnectionRefusedError:
                    if proc.poll() is not None:
                        raise RuntimeError(proc.stderr.read().decode())
                    time.sleep(.02)
            assert client is not None
            client.command(FORMAT)

            def reject():
                with socket.create_connection(('127.0.0.1', port), 5) as contender:
                    contender.settimeout(5)
                    contender.sendall(packet(HELLO, 1, client.session + 1, values=(1, 1)))
                    reply = receive(contender, 384)
                    assert struct.unpack_from('<I', reply, 32)[0] == 4, 'owner was interrupted'

            reject()
            media = bytes(1920)
            peer = send_media(client, (1, 48000, 2, 16, 16, 3, 48000), media)
            wait_for(client, lambda s: s[4] == len(media))
            client.command(DRAIN, values=(len(media),))
            client.command(RUN)
            drained = wait_for(client, lambda s: s[6] == len(media) and s[0] == 9)
            assert drained[11] == 0 and drained[27] == 0, drained
            reject()
            session, sequence = client.session, client.sequence
            client.close()
            peer.close()
            peer = None
            time.sleep(.3)
            reject()
            client = Client('127.0.0.1', port, session=session, connection=2, resume=True)
            client.sequence = sequence
            assert client.status[0] == 9
            client.command(STOP)
            client.close()
            client = None
            time.sleep(.2)
            client = Client('127.0.0.1', port)
            client.command(FORMAT)
            client.command(STOP)
        finally:
            if peer:
                peer.close()
            if client:
                client.close()
            if proc.poll() is None:
                proc.terminate()
            _, stderr = proc.communicate(timeout=10)
        assert proc.returncode == 0, (proc.returncode, stderr.decode())


def burst(kind, payload_bytes, period):
    body = bytes((i * 13 + 19) & 255 for i in range(payload_bytes))
    length = payload_bytes * 8 if kind in (1, 0x0b, 0x0c, 0x0d) else payload_bytes
    header = struct.pack('<4H', 0xf872, 0x4e1f, kind, length)
    assert len(header) + len(body) <= period
    return header + body + bytes(period - len(header) - len(body))


def raw_dts(period, packed, swapped, index):
    blocks = period // 128
    size = (period * 14 // 16 if packed else period) - 1
    count = blocks - 1
    if packed:
        header = bytearray([0x1f, 0xff, 0xe8, 0x00, 0x07, 0xf0 | (count >> 4),
                            ((count & 15) << 2) | (size >> 12), (size >> 4) & 255,
                            (size & 15) << 2, 0x0d])
    else:
        header = bytearray([0x7f, 0xfe, 0x80, 0x01, 0xfc | (count >> 7),
                            ((count & 127) << 2) | (size >> 12), (size >> 4) & 255,
                            (size & 15) << 4, 0x34, 0])
    if swapped:
        for at in range(0, len(header), 2):
            header[at], header[at + 1] = header[at + 1], header[at]
    data = bytearray((i * 13 + 19) & 255 for i in range(period))
    data[:len(header)] = header
    struct.pack_into('<I', data, 16, index)
    return bytes(data)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('binary')
    parser.add_argument('--boundary', action='store_true')
    args = parser.parse_args()
    pcm = (1, 48000, 2, 16, 16, 3, 48000)
    ac3 = (10, 48000, 2, 16, 16, 3, 48000)
    if args.boundary:
        fragment = burst(1, 128, 6144)[:48]
        output = capture(args.binary, ac3, fragment, expected_error=1)
        assert fragment not in output, 'incomplete burst reached the output'
        return
    values = [((i * 73) % 60001) - 30000 for i in range(960)]
    raw = struct.pack('<960h', *values)
    converted = b''.join(struct.pack('<i', value * 65536) for value in values)
    output = capture(args.binary, pcm, raw)
    assert output.count(converted) == 1, 'PCM output differs after conversion or short writes'
    output = capture(args.binary, pcm, raw, scenario='drain')
    assert output.count(converted[:len(converted) // 2]) == 1
    assert output.count(converted[len(converted) // 2:]) == 1
    ownership(args.binary)
    cases = [
        (ac3, burst(1, 128, 6144) * 3),
        (ac3, burst(0x0b, 128, 2048) * 3),
        (ac3, burst(0x0c, 128, 4096) * 3),
        (ac3, burst(0x0d, 128, 8192) * 3),
        ((11, 192000, 2, 16, 16, 3, 48000), burst(0x15, 128, 24576)),
        ((12, 192000, 8, 16, 16, 0x63f, 48000), fixture()),
        ((13, 192000, 8, 16, 16, 0x63f, 48000), burst(0x11, 128, 2048) * 3),
        ((13, 192000, 2, 16, 16, 3, 48000), burst(0x0311, 128, 16384) * 3),
    ]
    for fmt, media in cases:
        output = capture(args.binary, fmt, media)
        assert output.count(media) == 1, ('encoded output changed', fmt)
        fragment = media[:48]
        output = capture(args.binary, fmt, fragment, expected_error=1)
        assert fragment not in output, ('incomplete burst reached the output', fmt)
    capture(args.binary, ac3, burst(1, 128, 6144)[:4], expected_error=1)
    invalid = struct.pack('<4H', 0xf872, 0x4e1f, 1, 65535) + bytes(8)
    assert invalid not in capture(args.binary, ac3, invalid, expected_error=1)
    opaque = bytes((i * 17 + 3) & 255 for i in range(6144))
    assert opaque in capture(args.binary, ac3, opaque), 'opaque compatibility data changed'
    sample = struct.pack('<hh', 16000, -16000)
    output = capture(args.binary, pcm, sample * 105600, scenario='gain')
    full_volume = struct.pack('<ii', 16000 * 65536, -16000 * 65536)
    first = output.find(full_volume)
    last = output.rfind(full_volume)
    assert first >= 0 and last >= first, 'unmuted PCM not captured'
    assert last - first < 48000 * 8, 'cached PCM ignored the volume change'
    transitions = [
        (ac3, 1, 6144, 64),
        (ac3, 0x0d, 8192, 48),
        ((11, 192000, 2, 16, 16, 3, 48000), 0x15, 24576, 64),
        ((12, 192000, 8, 16, 16, 0x63f, 48000), 0x16, 61440, 104),
        ((13, 192000, 8, 16, 16, 0x63f, 48000), 0x0211, 8192, 768),
    ]
    for fmt, kind, period, count in transitions:
        bursts = []
        for i in range(count):
            item = bytearray(burst(kind, 128, period))
            struct.pack_into('<I', item, 8, i + 1)
            bursts.append(bytes(item))
        media = b''.join(bursts)
        scenarios = ('pause', 'starvation', 'reconnect', 'flush') if kind == 1 else ('pause', 'flush')
        for scenario in scenarios:
            replacement = bursts[-1] if scenario == 'flush' else b''
            output = capture(args.binary, fmt, media, scenario=scenario, replacement=replacement)
            positions, ids = [], []
            at = 0
            signature = struct.pack('<3H', 0xf872, 0x4e1f, kind)
            while True:
                at = output.find(signature, at)
                if at < 0:
                    break
                assert at + period <= len(output), (fmt, scenario, 'truncated burst')
                index = struct.unpack_from('<I', output, at + 8)[0] - 1
                assert 0 <= index < count and output[at:at + period] == bursts[index], (
                    fmt, scenario, 'changed or truncated burst')
                positions.append(at)
                ids.append(index)
                at += period
            if scenario != 'flush':
                assert ids == list(range(count)), (fmt, scenario, 'missing or out-of-order bursts')
                if scenario != 'reconnect':
                    assert output.find(PAUSE_HEADER, positions[0] + period, positions[-1]) >= 0, (
                        fmt, scenario, 'no pause carrier between complete bursts')
            else:
                assert ids and ids[-1] == count - 1, (fmt, 'replacement generation missing')
    for packed in (False, True):
        for swapped in (False, True):
            frame = raw_dts(2048, packed, swapped, 1)
            assert frame in capture(args.binary, ac3, frame), ('raw DTS changed', packed, swapped)
            capture(args.binary, ac3, frame[:4], expected_error=1)
    for packed in (False, True):
        period, count = 4096, 96
        frames = [raw_dts(period, packed, True, i + 1) for i in range(count)]
        media = b''.join(frames)
        signature = frames[0][:4]
        for scenario in ('pause', 'starvation', 'reconnect', 'flush'):
            replacement = frames[-1] if scenario == 'flush' else b''
            output = capture(args.binary, ac3, media, scenario=scenario, replacement=replacement)
            positions, ids = [], []
            at = 0
            while True:
                at = output.find(signature, at)
                if at < 0:
                    break
                assert at + period <= len(output), (packed, scenario, 'truncated raw DTS frame')
                index = struct.unpack_from('<I', output, at + 16)[0] - 1
                assert 0 <= index < count and output[at:at + period] == frames[index], (
                    packed, scenario, 'changed or truncated raw DTS frame')
                positions.append(at)
                ids.append(index)
                at += period
            if scenario != 'flush':
                assert ids == list(range(count)), (packed, scenario, 'raw DTS frames out of order')
                if scenario != 'reconnect':
                    assert output.find(PAUSE_HEADER, positions[0] + period, positions[-1]) >= 0, (
                        packed, scenario, 'no pause carrier between complete raw DTS frames')
            else:
                assert ids and ids[-1] == count - 1, (packed, 'replacement raw DTS generation missing')
    print('Captured PCM and encoded output preserved across fragmented records and short writes')


if __name__ == '__main__':
    main()

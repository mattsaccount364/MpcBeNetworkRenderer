#!/usr/bin/env python3
"""Exercise the x86 output callbacks against an isolated loopback receiver."""
import argparse
import os
from pathlib import Path
import select
import socket
import struct
import subprocess
import tempfile
import time
import uuid
import winreg

from live_pi import PROTOCOL_VERSION, receive

MAGIC = 0x31414e4d
CONTROL = 384
HEADER = 64


def remove_test_key(pid, identifier):
    key = f'Software\\MpcNetworkAudioTest-{pid}-{identifier}'
    for path in (key + '\\Software\\MpcNetworkAudio', key + '\\Software', key):
        try:
            winreg.DeleteKey(winreg.HKEY_CURRENT_USER, path)
        except FileNotFoundError:
            pass


def exercise(args, packed24):
    with tempfile.TemporaryDirectory(prefix='monkey-transport-') as home, socket.socket() as listener:
        listener.bind(('127.0.0.1', 0))
        listener.listen(3)
        listener.settimeout(8)
        identifier = uuid.uuid4().hex
        env = dict(os.environ, LOCALAPPDATA=home, MPCNA_TEST_REGISTRY_ID=identifier)
        proc = subprocess.Popen([str(args.tester), '--exercise-24' if packed24 else '--exercise', str(args.plugin),
                                 str(listener.getsockname()[1])],
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env)
        control = media = None
        captured = {}
        volumes = []
        try:
            control, _ = listener.accept()
            control.settimeout(5)
            hello = receive(control, CONTROL)
            assert struct.unpack_from('<H', hello, 6)[0] == 1
            session = struct.unpack_from('<Q', hello, 16)[0]
            connection = struct.unpack_from('<Q', hello, 72)[0]
            template = bytearray(hello)
            generation = struct.unpack_from('<Q', hello, 24)[0]
            accepted = consumed = 0
            state = 0
            playing = False

            def response(source, kind=10, request=None):
                result = bytearray(source)
                struct.pack_into('<H', result, 6, kind)
                if request is not None:
                    struct.pack_into('<Q', result, 8, request)
                struct.pack_into('<QQ', result, 16, session, generation)
                struct.pack_into('<I', result, 32, 0)
                struct.pack_into('<Q', result, 72, connection)
                struct.pack_into('<38Q', result, 80, *([0] * 38))
                struct.pack_into('<Q', result, 80, state)
                struct.pack_into('<Q', result, 80 + 2 * 8, time.monotonic_ns())
                struct.pack_into('<Q', result, 80 + 4 * 8, accepted)
                struct.pack_into('<Q', result, 80 + 5 * 8, consumed)
                struct.pack_into('<Q', result, 80 + 6 * 8, consumed)
                struct.pack_into('<Q', result, 80 + 8 * 8, accepted - consumed)
                struct.pack_into('<Q', result, 80 + 9 * 8, 512 * 1024 * 1024)
                control.sendall(result)

            response(hello)
            control.setblocking(False)
            listener.setblocking(False)
            control_input = bytearray()
            media_input = bytearray()
            media_handshake = False
            current = None
            last_stats = 0
            closed = False
            deadline = time.monotonic() + 30
            while time.monotonic() < deadline:
                now = time.monotonic()
                if generation and now - last_stats >= .02:
                    if playing:
                        consumed = accepted
                    response(template, 9, 0)
                    last_stats = now
                readers = [listener, control] + ([media] if media else [])
                ready, _, _ = select.select(readers, [], [], .01)
                for sock in ready:
                    if sock is listener:
                        if media:
                            media.close()
                        media, _ = listener.accept()
                        media.setblocking(False)
                        media_input.clear()
                        media_handshake = False
                        current = None
                    elif sock is control:
                        try:
                            data = control.recv(65536)
                        except OSError as error:
                            stdout, stderr = proc.communicate(timeout=5)
                            if proc.returncode != 0:
                                raise AssertionError(('control reset', proc.returncode, stdout, stderr,
                                                      state, accepted, consumed)) from error
                            closed = True
                            break
                        if not data:
                            closed = True
                            break
                        control_input.extend(data)
                        while len(control_input) >= CONTROL:
                            record = bytearray(control_input[:CONTROL])
                            del control_input[:CONTROL]
                            kind = struct.unpack_from('<H', record, 6)[0]
                            if kind == 2:
                                generation = struct.unpack_from('<Q', record, 24)[0]
                                template = bytearray(record)
                                accepted = consumed = 0
                                state = 2
                                captured[generation] = bytearray()
                            elif kind == 3:
                                playing = True
                                state = 3
                            elif kind == 4:
                                playing = False
                                state = 6
                            elif kind == 5:
                                generation = struct.unpack_from('<Q', record, 24)[0]
                                accepted = consumed = 0
                                playing = False
                                state = 2
                                captured[generation] = bytearray()
                                if media:
                                    media.close()
                                    media = None
                            elif kind == 6:
                                playing = False
                                state = 0
                            elif kind == 12:
                                volumes.append(struct.unpack_from('<q', record, 80)[0])
                            if kind == 14:
                                struct.pack_into('<Q', record, 80,
                                                 struct.unpack_from('<Q', record, 80 + 9 * 8)[0])
                                control.sendall(record)
                            else:
                                response(record)
                    else:
                        if sock is not media:
                            continue
                        data = media.recv(65536)
                        if not data:
                            media.close()
                            media = None
                            continue
                        media_input.extend(data)
                        if not media_handshake:
                            if len(media_input) < CONTROL:
                                continue
                            assert struct.unpack_from('<H', media_input, 6)[0] == 1
                            del media_input[:CONTROL]
                            media_handshake = True
                        while True:
                            if current is None:
                                if len(media_input) < HEADER:
                                    break
                                magic, version, kind, gen, offset, _, size = struct.unpack_from(
                                    '<IHHQQqI', media_input)
                                del media_input[:HEADER]
                                assert (magic, version, kind, gen) == (MAGIC, PROTOCOL_VERSION, 0x100,
                                                                       generation)
                                assert offset == accepted and size % (6 if packed24 else 4) == 0
                                current = size
                            if len(media_input) < current:
                                break
                            captured[generation].extend(media_input[:current])
                            del media_input[:current]
                            accepted += current
                            current = None
                if closed or proc.poll() is not None:
                    break
            stdout, stderr = proc.communicate(timeout=5)
            assert proc.returncode == 0, (proc.returncode, stdout, stderr)
            sample = bytes((i * 17 + 3) & 255 for i in range(7200 if packed24 else 4800))
            assert list(captured.values()) == [sample * 2, sample], [len(v) for v in captured.values()]
            assert -10000 in volumes and 0 in volumes and any(-10000 < gain < 0 for gain in volumes), volumes
        finally:
            if proc.poll() is None:
                proc.terminate()
                proc.communicate(timeout=5)
            remove_test_key(proc.pid, identifier)
            if media:
                media.close()
            if control:
                control.close()

def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--tester', type=Path, required=True)
    parser.add_argument('--plugin', type=Path, required=True)
    args = parser.parse_args()
    exercise(args, False)
    exercise(args, True)
    with tempfile.TemporaryDirectory(prefix='monkey-abort-') as home, socket.socket() as listener:
        listener.bind(('127.0.0.1', 0))
        listener.listen(1)
        listener.settimeout(8)
        identifier = uuid.uuid4().hex
        env = dict(os.environ, LOCALAPPDATA=home, MPCNA_TEST_REGISTRY_ID=identifier)
        proc = subprocess.Popen([str(args.tester), '--exercise', str(args.plugin),
                                 str(listener.getsockname()[1])],
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env)
        key = f'Software\\MpcNetworkAudioTest-{proc.pid}-{identifier}'
        try:
            with listener.accept()[0] as control:
                control.settimeout(5)
                assert struct.unpack_from('<H', receive(control, CONTROL), 6)[0] == 1
                with winreg.OpenKey(winreg.HKEY_CURRENT_USER, key):
                    pass
        finally:
            if proc.poll() is None:
                proc.terminate()
                proc.communicate(timeout=5)
            remove_test_key(proc.pid, identifier)
        try:
            with winreg.OpenKey(winreg.HKEY_CURRENT_USER, key):
                raise AssertionError('aborted test left registry data')
        except FileNotFoundError:
            pass
    with tempfile.TemporaryDirectory(prefix='monkey-busy-') as home, socket.socket() as listener:
        listener.bind(('127.0.0.1', 0))
        listener.listen(1)
        listener.settimeout(8)
        env = dict(os.environ, LOCALAPPDATA=home)
        proc = subprocess.Popen([str(args.tester), '--expect-busy', str(listener.getsockname()[1])],
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env)
        try:
            with listener.accept()[0] as control:
                control.settimeout(5)
                hello = receive(control, CONTROL)
                assert struct.unpack_from('<H', hello, 6)[0] == 1
                struct.pack_into('<H', hello, 6, 10)
                struct.pack_into('<I', hello, 32, 4)
                control.sendall(hello)
                stdout, stderr = proc.communicate(timeout=5)
                assert proc.returncode == 0, (proc.returncode, stdout, stderr)
        finally:
            if proc.poll() is None:
                proc.terminate()
                proc.communicate(timeout=5)
    print('MediaMonkey callback transport passed')


if __name__ == '__main__':
    main()

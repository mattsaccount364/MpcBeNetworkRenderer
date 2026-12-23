"""Private loopback peers for playback intent and fixed client lifetime regressions."""
import argparse
import json
import os
from pathlib import Path
import selectors
import socket
import struct
import subprocess
import tempfile
import time
import uuid

from live_pi import PROTOCOL_VERSION
from monkey_transport import remove_test_key


class Peer:
    def __init__(self, scenario='endpoint', monkey=False):
        self.scenario, self.monkey = scenario, monkey
        self.selector = selectors.DefaultSelector()
        self.listeners = []
        self.peers = {}
        self.control = None
        self.template = None
        self.session = self.generation = self.connection = 0
        self.accepted = self.marker = self.sequence = 0
        self.state = 2
        self.runs = []
        self.hellos = []
        self.held_run = self.held_rpc = None
        self.faulted = self.paused = self.resuming = False
        self.cut_at = self.pause_at = self.resume_at = 0
        self.last_stats = 0
        for _ in range(2 if scenario == 'endpoint' else 1):
            listener = socket.socket()
            listener.bind(('127.0.0.1', 0))
            listener.listen(8)
            listener.setblocking(False)
            self.listeners.append(listener)
            self.selector.register(listener, selectors.EVENT_READ)

    @property
    def ports(self):
        return [s.getsockname()[1] for s in self.listeners]

    def close_peer(self, sock):
        self.selector.unregister(sock)
        self.peers.pop(sock)
        if sock is self.control:
            self.control = None
        try:
            sock.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        sock.close()

    def close(self):
        for sock in list(self.peers):
            self.close_peer(sock)
        for sock in self.listeners:
            self.selector.unregister(sock)
            sock.close()
        self.selector.close()

    def reply(self, source, kind=10):
        record = bytearray(source)
        struct.pack_into('<H', record, 6, kind)
        struct.pack_into('<Q', record, 16, self.session)
        struct.pack_into('<I', record, 32, 0)
        struct.pack_into('<Q', record, 72, self.connection)
        struct.pack_into('<38Q', record, 80, *([0] * 38))
        values = {0: self.state, 2: time.monotonic_ns(), 4: self.accepted,
                  8: self.accepted, 9: 512 * 1024 * 1024, 26: self.marker,
                  22: time.monotonic_ns(), 36: 3, 37: self.sequence}
        for slot, value in values.items():
            struct.pack_into('<Q', record, 80 + slot * 8, value)
        if kind == 9:
            struct.pack_into('<QQ', record, 8, 0, self.session)
            struct.pack_into('<Q', record, 24, self.generation)
        self.control.sendall(record)

    def command(self, proc, text):
        proc.stdin.write(text + '\n')
        proc.stdin.flush()

    def fault(self, record, proc):
        self.faulted = True
        self.marker = 1
        self.reply(self.template, 9)
        if self.scenario.startswith('drop') or self.scenario == 'shutdown':
            self.cut_at = time.monotonic() + .05
        elif self.monkey:
            self.command(proc, 'p')

    def control_record(self, record, proc):
        kind = struct.unpack_from('<H', record, 6)[0]
        # A ping or telemetry may already be in flight when Stop is acknowledged.
        # The client can close immediately, so don't reply on the retired session.
        if self.template is None and kind in (8, 14):
            return
        if kind == 2:
            self.template = record
            self.generation = struct.unpack_from('<Q', record, 24)[0]
            self.accepted = 0
        elif kind == 3:
            request = struct.unpack_from('<Q', record, 8)[0]
            resumed = self.resuming or (not self.monkey and self.marker == 2 and
                                        all(request != previous for _, previous in self.runs))
            assert not self.paused or resumed, 'Run dispatched while latest intent was Pause'
            self.runs.append((self.connection, struct.unpack_from('<Q', record, 8)[0]))
            if not self.faulted and self.scenario != 'rpc':
                self.held_run = record
                if self.scenario == 'drop_after':
                    self.state = 3
                self.fault(record, proc)
                return
            self.state = 3
            self.sequence += 1
            if self.monkey:
                if self.scenario == 'rpc' and not self.faulted:
                    self.command(proc, 'v')
                elif self.resuming:
                    self.command(proc, 's')
        elif kind == 4:
            first_pause = self.marker != 2
            self.paused = True
            self.state = 6
            if self.held_run and self.scenario == 'late':
                self.reply(self.held_run)  # Reply arrives after the foreground Pause.
                self.held_run = None
            if self.held_rpc:
                self.reply(self.held_rpc)
                self.held_rpc = None
            self.marker = 2
            if self.monkey and first_pause:
                self.resume_at = time.monotonic() + .25
        elif kind == 5:
            self.generation = struct.unpack_from('<Q', record, 24)[0]
            self.accepted = 0
            self.state = 2
            if self.held_run:
                self.reply(self.held_run)
                self.held_run = None
        elif kind == 6:
            self.state = 0
            # The client may close as soon as it reads the Stop reply. End
            # status delivery for this session before acknowledging it.
            self.template = None
        elif kind == 12 and self.scenario == 'rpc' and not self.faulted:
            gain = struct.unpack_from('<q', record, 80)[0]
            if gain:
                self.held_rpc = record
                self.fault(record, proc)
                return
        if kind == 14:
            struct.pack_into('<Q', record, 80, struct.unpack_from('<Q', record, 152)[0])
            self.control.sendall(record)
        else:
            self.reply(record)
        if self.marker and self.template:
            self.reply(self.template, 9)

    def tick(self, proc):
        now = time.monotonic()
        if self.cut_at and now >= self.cut_at:
            self.cut_at = 0
            for sock in list(self.peers):
                self.close_peer(sock)
            if self.monkey:
                self.pause_at = now + .1
        if self.pause_at and now >= self.pause_at:
            self.pause_at = 0
            self.command(proc, 'p')
        if self.resume_at and now >= self.resume_at:
            self.resume_at = 0
            self.resuming = True
            self.command(proc, 'r')
        if self.control and self.template and now - self.last_stats >= .02:
            try:
                self.reply(self.template, 9)
            except OSError:
                self.close_peer(self.control)
            self.last_stats = now
        for key, _ in self.selector.select(.005):
            sock = key.fileobj
            if sock in self.listeners:
                peer, _ = sock.accept()
                peer.setblocking(False)
                self.peers[peer] = dict(role=0, data=bytearray(), need=None,
                                        port=sock.getsockname()[1])
                self.selector.register(peer, selectors.EVENT_READ)
                continue
            if sock not in self.peers:
                continue
            item = self.peers[sock]
            try:
                data = sock.recv(65536)
            except BlockingIOError:
                continue
            except OSError:
                self.close_peer(sock)
                continue
            if not data:
                self.close_peer(sock)
                continue
            item['data'].extend(data)
            while sock in self.peers:
                data = item['data']
                if item['role'] == 2:
                    if item['need'] is None:
                        if len(data) < 64:
                            break
                        assert struct.unpack_from('<H', data, 4)[0] == PROTOCOL_VERSION
                        item['need'] = struct.unpack_from('<I', data, 32)[0]
                        del data[:64]
                    if len(data) < item['need']:
                        break
                    self.accepted += item['need']
                    del data[:item['need']]
                    item['need'] = None
                    continue
                if len(data) < 384:
                    break
                record = bytearray(data[:384])
                del data[:384]
                if not item['role']:
                    item['role'] = struct.unpack_from('<Q', record, 80)[0]
                    if item['role'] == 2:
                        continue
                    self.control = sock
                    self.session, self.generation = struct.unpack_from('<QQ', record, 16)
                    self.connection = struct.unpack_from('<Q', record, 72)[0]
                    paused = bool(struct.unpack_from('<Q', record, 112)[0])
                    self.hellos.append((item['port'], item['role'], paused))
                    if item['role'] == 3:
                        assert paused, 'Reconnect lost the foreground Pause intent'
                        self.paused = True
                    self.template = record
                    self.reply(record)
                else:
                    self.control_record(record, proc)


def exercise(command, scenario, monkey=False):
    peer = Peer(scenario, monkey)
    identifier = uuid.uuid4().hex
    proc = None
    home = tempfile.TemporaryDirectory(prefix='mpcna-intent-')
    try:
        args = command(peer.ports)
        folder = Path(home.name) / 'MpcNetworkAudio' / 'diagnostics' / str(peer.ports[0])
        if '--intent-graph' in args:
            folder.mkdir(parents=True)
            for index in range(8):
                slot = folder / f'timing-{index}.jsonl'
                slot.write_text('old', encoding='ascii')
                os.utime(slot, (1000000000 + index, 1000000000 + index))
        proc = subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE, text=True,
                                env=dict(os.environ, LOCALAPPDATA=home.name,
                                         MPCNA_TEST_REGISTRY_ID=identifier))
        deadline = time.monotonic() + 15
        while proc.poll() is None and time.monotonic() < deadline:
            peer.tick(proc)
        if proc.poll() is None:
            raise AssertionError(('intent test timed out', scenario, peer.runs, peer.marker))
        output, error = proc.communicate(timeout=3)
        assert proc.returncode == 0, (scenario, output, error, peer.runs, peer.marker)
        if '--intent-graph' in args:
            assert len(list(folder.glob('timing-*.jsonl'))) == 8
            assert (folder / 'timing-1.jsonl').read_text() == 'old'
            rows = [json.loads(line) for line in (folder / 'timing-0.jsonl').read_text().splitlines()]
            events = [r['event'] for r in rows]
            runs = [r for r in rows if r['event'] == 'run']
            assert len(runs) == 2 and events[-1] == 'stop', rows
            assert all(r['pid'] == proc.pid and 'display' in r and r['clock'] == 'renderer'
                       for r in runs), runs
            assert 'pause' in events[events.index('run') + 1:] and 'anchor' in events, rows
            assert len({r['session'] for r in rows}) == 1, rows
            if scenario.startswith('drop'):
                assert 'disconnect' in events, rows
        else:
            assert not list(folder.glob('timing-*.jsonl')), 'non-renderer test created a playback trace'
        if scenario == 'endpoint':
            assert [port for port, _, _ in peer.hellos] == [peer.ports[1], peer.ports[0]] * 4
        elif scenario in ('stop', 'flush', 'shutdown'):
            assert len(peer.runs) == 1
        else:
            assert peer.paused and len(peer.runs) == 2, (scenario, peer.runs, output, error)
    finally:
        if proc:
            if proc.poll() is None:
                proc.kill()
                proc.communicate(timeout=3)
            if monkey:
                remove_test_key(proc.pid, identifier)
        peer.close()
        home.cleanup()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--producer', type=Path)
    parser.add_argument('--tester', type=Path)
    parser.add_argument('--plugin', type=Path)
    args = parser.parse_args()
    if args.producer:
        for scenario in ('drop_before', 'drop_after', 'late', 'flush', 'stop', 'shutdown'):
            mode = 'drop' if scenario.startswith('drop') else scenario
            exercise(lambda ports: [str(args.producer), '--intent-peer', str(ports[0]), mode], scenario)
        exercise(lambda ports: [str(args.producer), '--endpoint-peer', *map(str, ports)], 'endpoint')
        renderer = args.producer.with_name('NetworkAudioRenderer.ax')
        for scenario in ('drop_before', 'drop_after', 'late'):
            exercise(lambda ports: [str(args.producer), '--intent-graph', str(renderer),
                                    '127.0.0.1', str(ports[0])], scenario)
        result = subprocess.run([str(args.producer), '--endpoint-stress', str(renderer)],
                                capture_output=True, text=True, timeout=15)
        assert result.returncode == 0, (result.stdout, result.stderr)
    if args.tester:
        for scenario in ('drop_before', 'drop_after', 'late', 'rpc'):
            exercise(lambda ports: [str(args.tester), '--intent', str(args.plugin), str(ports[0])],
                     scenario, monkey=True)
    print('Playback intent, late replies, cancellation, endpoint rebinding and lifetime tests passed')


if __name__ == '__main__':
    main()

"""Real Windows renderer/output ABI with private Pi sinks and loopback fault proxies.

Invoked by mpcna build (both endpoints) and mpcna test recovery. No registration,
player settings, real player process, HDMI device, or regular service is changed.
"""
import concurrent.futures
import json
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile
import threading
import time
import urllib.request
import uuid

from fault_proxy import Proxy
from monkey_transport import remove_test_key

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT))
from mpcna import timing


class Receiver:
    def __init__(self, manifest, fault='none'):
        self.cfg, self.build, self.fault = manifest['config'], manifest['build_id'], fault

    def __enter__(self):
        script = '''
import json,os,socket,subprocess,sys,tempfile,time
from pathlib import Path
base=Path(%r)
def free():
    with socket.socket() as s:
        s.bind(('0.0.0.0',0));return s.getsockname()[1]
port,http=free(),free()
while port==http:http=free()
with tempfile.TemporaryDirectory(prefix='netaudio-recovery-') as home:
    command=[str(base/'mpc-network-audio'),'--relaxed','--port',str(port),'--http-port',str(http)]
    if %r != 'none':command += ['--verify-fault',%r]
    proc=subprocess.Popen(command,env=dict(os.environ,HOME=home,LD_PRELOAD=str(base/'liballoc_guard.so')),
                          stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
    try:
        for _ in range(200):
            if proc.poll() is not None:raise RuntimeError('isolated receiver exited')
            try:
                with socket.create_connection(('127.0.0.1',port),.1):break
            except OSError:time.sleep(.02)
        else:raise RuntimeError('isolated receiver did not start')
        print(json.dumps({'port':port,'http':http}),flush=True)
        sys.stdin.readline()
    finally:
        proc.terminate();proc.wait(timeout=5)
''' % (self.cfg['pi_home'] + '/build/mpc-network-audio/' + self.build, self.fault, self.fault)
        ssh = ['ssh', '-i', self.cfg['identity'], '-o', 'IdentitiesOnly=yes', '-o', 'BatchMode=yes',
               '-o', 'StrictHostKeyChecking=yes', '-o', 'ConnectTimeout=8',
               self.cfg['pi_user'] + '@' + self.cfg['pi_host']]
        self.proc = subprocess.Popen(ssh + ['python3 -u -c ' + shlex.quote(script)], stdin=subprocess.PIPE,
                                     stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        try:
            line = self.proc.stdout.readline()
            if not line:
                _, error = self.proc.communicate(timeout=5)
                raise RuntimeError('isolated receiver failed: ' + error)
            self.info = json.loads(line)
            return self
        except BaseException:
            self.__exit__(None, None, None)
            raise

    def __exit__(self, *_):
        if self.proc.poll() is None:
            try:
                self.proc.stdin.write('stop\n')
                self.proc.stdin.flush()
            except OSError:
                pass
        output, error = self.proc.communicate(timeout=12)
        assert self.proc.returncode == 0, (output, error)

    def get(self, path):
        with urllib.request.urlopen('http://' + self.cfg['pi_host'] + ':' + str(self.info['http']) +
                                    '/api/v1/' + path, timeout=3) as reply:
            return json.load(reply)

    def stats(self):
        return self.get('stats')

    def events(self):
        return self.get('hdmi/events')['events']

    def incidents(self):
        after = '0'
        while True:
            page = self.get('events?after=' + after)
            yield from page['events']
            if not page['events'] or page['events'][-1]['id'] == page['total']:
                return
            after = page['events'][-1]['id']


def graph(server, mode, port=None, admin=None, timeout=95):
    with tempfile.TemporaryDirectory(prefix='renderer-recovery-') as home:
        directory = ROOT / 'out/x64' / server.cfg['configuration']
        command = [str(directory / 'RendererTests.exe'), mode,
                   str(directory / 'NetworkAudioRenderer.ax'),
                   '127.0.0.1' if port else server.cfg['pi_host'], str(port or server.info['port'])]
        if admin:
            command.append(str(admin))
        result = subprocess.run(command, env=dict(os.environ, LOCALAPPDATA=home), capture_output=True,
                                text=True, timeout=timeout)
        if result.returncode == 0 and mode in ('--live', '--recovery'):
            check_timing(Path(home), port or server.info['port'], mode)
        return result


def check_timing(home, port, mode):
    folder = home / 'MpcNetworkAudio' / 'diagnostics' / str(port)
    traces = [timing.read_trace(p) for p in folder.glob('timing-*.jsonl')]
    assert len(traces) == (2 if mode == '--live' else 1), (mode, len(traces))
    for rows in traces:
        assert rows[-1]['event'] == 'stop' and 'display' in rows[-1], rows[-2:]
        runs = [row for row in rows if row['event'] == 'run']
        assert runs and all(row['clock'] == 'renderer' and row['rate'] == 48000 for row in runs)
        assert all(row['qpc_ns'] <= runs[0]['qpc_ns'] + 60_000_000_000
                   for row in rows if row['event'] == 'sample')
    if mode == '--live':
        # Same filter, new playback after Stop. Seeks must not create extra files.
        assert len({next(r['session'] for r in rows if r['event'] == 'run') for rows in traces}) == 2
        events = {r['event'] for rows in traces for r in rows}
        assert {'segment', 'flush', 'end_flush', 'pause', 'anchor'} <= events, events
    else:
        rows = traces[0]
        assert len({r['connection'] for r in rows if r['event'] == 'sample'}) > 1
        assert any(r['event'] == 'disconnect' for r in rows)
        assert any(r['event'] == 'sample' and r['movie_100ns'] and r['consumed_bytes'] for r in rows)
        report = timing.summary(rows)
        print(report, flush=True)
        assert any(.9 < clock / wall < 1.1 and .9 < movie / audio_wall < 1.1 and
                   .9 < frames / 48000 / audio_wall < 1.1
                   for wall, clock, audio_wall, movie, frames in timing.intervals(rows)), report


def healthy(server):
    data = server.stats()
    assert data['diagnostics']['heap_events'] == '0', data
    assert data['transport']['data_errors'] == '0' and data['closed_generation']['balanced'], data
    return data


def renderer_network(manifest, lease=False):
    with Receiver(manifest) as server:
        proxy = Proxy(host=server.cfg['pi_host'], remote_port=server.info['port'])
        try:
            mode = '--lease-recovery' if lease else '--recovery'
            result = graph(server, mode, proxy.port, proxy.admin_port, timeout=140 if lease else 95)
            assert result.returncode == 0, (result.stdout, result.stderr)
            for line in result.stdout.splitlines():
                if line.startswith(('Clock advanced', 'Graph held', 'Recovery progress')):
                    print(line, flush=True)
            time.sleep(.7)  # Let the dashboard publish the final playback snapshot.
            data = healthy(server)
            assert data['diagnostics']['underruns'] == '0', data
            incidents = list(server.incidents())
            events = [e for e in incidents if e['source'] == 'pi']
            lost = [e for e in events if e['cause'] == 'heartbeat stale']
            expired = [e for e in events if e['cause'] == 'session lease expired']
            if lease:
                assert len(lost) == len(expired) == 1, events
                start, end = lost[0], expired[0]
                seconds = (int(end['at_monotonic_ns']) - int(start['at_monotonic_ns'])) / 1e9
                played = (int(end['consumed']) - int(start['consumed'])) / 192000
                assert 60 <= seconds < 61 and abs(played - seconds) < .1, events
                assert int(end['queued']) > 0 and end['state'] == 'playing', end
                assert data['stream']['session'] != start['session'], data
                assert int(data['closed_generation']['consumed_bytes']) > 192000, data
                report = data['playback_test']['last_completed']
                assert report['session'] == start['session'] and report['balanced'], report
                checkpoint = int(end['movie_pts']) / 1e7
                return (f'Pi played {played:.3f}s before lease expiry at {seconds:.3f}s, '
                        f'checkpoint at {checkpoint:.3f}s')
            # A resume is recorded before new data can arrive. Check the
            # disconnected interval, including the case where the queue drained.
            resumed = [e for e in events if e['cause'] == 'resumed']
            assert len(lost) == 2 and len(resumed) >= 2 and not expired, events
            assert len({(e['session'], e['generation']) for e in lost + resumed}) == 1, events
            for start, end, expected in zip(lost, resumed, ('buffering', 'playing')):
                assert start['state'] == 'playing' and end['state'] == expected, (start, end)
                assert int(end['consumed']) > int(start['consumed']), (start, end)
            assert resumed[0]['queued'] == '0' and int(resumed[1]['queued']) > 0, resumed
            # The Pi may finish accepting records already in the two TCP
            # buffers after Windows loses status. Bound the resulting skew.
            pc = next(e for e in incidents if e['source'] == 'windows' and e['cause'] == 'heartbeat stale')
            gap = (int(resumed[0]['consumed']) - int(pc['accepted'])) / 192000
            assert 0 <= gap <= .1, (pc, resumed[0])
            print(f"Pi queue emptied at {int(resumed[0]['movie_pts']) / 1e7:.3f}s, "
                  f"{gap:.3f}s past the last confirmation", flush=True)
        finally:
            proxy.close()
    return 'MPC-BE renderer: 18s/4s silent outages, socket resets, offline pause/play and Stop passed'


def output_recovery(manifest):
    with Receiver(manifest, 'xrun') as server:
        result = graph(server, '--output-recovery', timeout=25)
        assert result.returncode == 0, (result.stdout, result.stderr, server.stats())
        healthy(server)
    with Receiver(manifest, 'disconnect') as server:
        result = graph(server, '--output-recovery', timeout=25)
        # This synthetic graph does not process EC_ERRORABORT like the player.
        # Its reference clock can continue; inspect the actual output state and
        # confirmed byte count to establish that device loss remains latched.
        faulted = server.stats()
        assert faulted['stream']['state'] == 'error' and faulted['diagnostics']['output_error']['code'] == 3, faulted
        assert faulted['system']['process_cpu_percent'] < 10, 'failed output descriptor caused a CPU spin'
        time.sleep(.2)
        assert server.stats()['transport']['consumed_bytes'] == faulted['transport']['consumed_bytes'], 'latched output continued consuming media'
        evidence = server.events()
        assert any(e['kind'] == 'output fault' and e['reason'] == 'HDMI disconnected' for e in evidence), evidence
        # A failed Client can close without sending Stop. Its errored owner must
        # not block this fresh player behind the normal 60-second healthy lease.
        result = graph(server, '--live', timeout=30)
        assert result.returncode == 0, (result.stdout, result.stderr, server.stats())
        healthy(server)
        assert any(e['kind'] == 'output fault' for e in server.events()), 'restart erased original evidence'
    return 'Output: automatic XRUN resync, latched device loss and fresh-player restart passed'


def monkey_network(manifest):
    for bits, outage in ((16, 2), (24, 8)):
        with Receiver(manifest) as server, tempfile.TemporaryDirectory(prefix='monkey-recovery-') as home:
            proxy = Proxy(host=server.cfg['pi_host'], remote_port=server.info['port'])
            identifier = uuid.uuid4().hex
            stopped, fired = threading.Event(), threading.Event()
            failures = []

            def interrupt():
                try:
                    deadline = time.monotonic() + 12
                    while time.monotonic() < deadline and not stopped.is_set():
                        if server.stats()['stream']['state'] == 'playing':
                            proxy.cut(outage)
                            fired.set()
                            return
                        stopped.wait(.02)
                except Exception as error:
                    failures.append(str(error))

            worker = threading.Thread(target=interrupt)
            proc = None
            try:
                worker.start()
                directory = ROOT / 'build/monkey/x86/windows' / server.cfg['configuration']
                proc = subprocess.Popen([str(directory / 'MediaMonkeyOutputTests.exe'),
                                         '--recovery-24' if bits == 24 else '--recovery',
                                         str(directory / 'out_mpcna.dll'), str(proxy.port)],
                                        env=dict(os.environ, LOCALAPPDATA=home, MPCNA_TEST_REGISTRY_ID=identifier),
                                        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
                output, error = proc.communicate(timeout=35)
                assert proc.returncode == 0, (bits, output, error, server.stats())
                assert fired.is_set() and not failures, failures
                data = healthy(server)
                assert int(data['stream']['resumptions']) > 0, data
            finally:
                stopped.set()
                worker.join(4)
                if proc:
                    if proc.poll() is None:
                        proc.kill()
                        proc.communicate()
                    remove_test_key(proc.pid, identifier)
                proxy.close()
    return 'MediaMonkey S16/S24: playing through 2s/8s outages, later writes, pause and flush passed'


def main():
    manifest = json.loads((ROOT / 'build/pi-build.json').read_text(encoding='utf-8-sig'))
    with concurrent.futures.ThreadPoolExecutor(max_workers=3) as pool:
        futures = [pool.submit(renderer_network, manifest, lease=True)]
        futures.extend(pool.submit(test, manifest) for test in (renderer_network, output_recovery, monkey_network))
        failures = []
        for future in concurrent.futures.as_completed(futures):
            try:
                print(future.result(), flush=True)
            except Exception as error:
                failures.append(str(error))
                print('Recovery check failed: ' + str(error), flush=True)
        if failures:
            raise SystemExit(1)


if __name__ == '__main__':
    main()

"""Native Pi integration: fake AVR polling and control during verification audio."""
import argparse
import http.client
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
import socket
import socketserver
import subprocess
import tempfile
import threading
import time
import xml.etree.ElementTree as ET

from live_http import stats, wait_http
from live_pi import Client, FORMAT, RUN, STOP, Producer, wait_for


def unused_port():
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0))
        return sock.getsockname()[1]


def reply(body):
    return b'<?xml version="1.0" encoding="utf-8"?><rx>' + body + b'</rx>'


class AvrHandler(BaseHTTPRequestHandler):
    mode = 'on'
    queries = []
    errors = []

    def log_message(self, *_):
        pass

    def do_POST(self):
        try:
            data = self.rfile.read(int(self.headers['Content-Length']))
            assert data.startswith(b'<?xml ') and data.endswith(b'\r\n'), data
            root = ET.fromstring(data)
            if self.path == '/goform/AppCommand.xml':
                assert [c.text for c in root] == ['GetAllZonePowerStatus', 'GetAllZoneSource', 'GetSurroundModeStatus']
                name = 'basic'
                with self.server.receiver.lock:
                    power = b'ON' if self.server.receiver.main_zone_on else b'OFF'
                    zone2 = b'ON' if self.server.receiver.zone2_on else b'OFF'
                    sound = self.server.receiver.sound.encode()
                body = reply(b'<cmd><zone1>' + power + b'</zone1><zone2>' + zone2 + b'</zone2></cmd>'
                             b'<cmd><zone1><source>SAT/CBL</source></zone1></cmd>'
                             b'<cmd><surround>' + sound + b'</surround></cmd>')
            else:
                assert self.path == '/goform/AppCommand0300.xml'
                name = root.findtext('cmd/name')
                assert name in ('GetAudioInfo', 'GetActiveSpeaker')
                if name == 'GetAudioInfo':
                    with self.server.receiver.lock:
                        sound = self.server.receiver.sound
                    items = ''.join(f'<param name="{key}" control="1">{value}</param>' for key, value in
                                    [('inputmode', 'HDMI'), ('output', 'Speaker'), ('signal', 'DTS:X'),
                                     ('sound', sound), ('fs', '48 kHz')])
                else:
                    items = ''.join(f'<param name="activesp{i}" control="{control}">{code}</param>'
                                    for i, (code, control) in enumerate([
                                        ('SW', 2), ('FL', 2), ('C', 2), ('FR', 2), ('TML', 2),
                                        ('SL', 2), ('SR', 2), ('TMR', 2), ('SBL', 1)]))
                body = reply(f'<cmd><name>{name}</name><list>{items}</list></cmd>'.encode())
            self.queries.append((self.mode, name))
            if self.mode == 'empty':
                body = reply(b'')
            elif self.mode == 'oversize':
                body = b'x' * 20000
            elif self.mode == 'malformed':
                body = body[:-7]
            elif self.mode == 'slow':
                time.sleep(1.3)
            self.send_response(200)
            self.send_header('Content-Type', 'text/xml; charset=utf-8')
            self.end_headers()  # Real Denon uses HTTP/1.0 and EOF, without Content-Length.
            for start in range(0, len(body), 31):
                self.wfile.write(body[start:start + 31])
                self.wfile.flush()
        except (BrokenPipeError, ConnectionResetError):
            pass
        except BaseException as error:
            self.errors.append(repr(error))


def volume_wire(half):
    return f'MV{half // 2:02d}' + ('5' if half % 2 else '')


MODES = {'MSAUTO': 'STEREO', 'MSDOLBY DIGITAL': 'DOLBY AUDIO-DSUR', 'MSDTS SURROUND': 'NEURAL:X',
         'MSAURO2DSURR': 'AURO2DSURR', 'MSSTEREO': 'STEREO', 'MSMCH STEREO': 'MCH STEREO'}


class ControlServer(socketserver.ThreadingTCPServer):
    allow_reuse_address = True
    daemon_threads = True

    def __init__(self):
        super().__init__(('127.0.0.1', 0), ControlHandler)
        self.lock = threading.Lock()
        self.send_lock = threading.Lock()
        self.volume = 101
        self.mute = False
        self.main_zone_on = True
        self.zone2_on = True
        self.pending_power = None
        self.sound = 'DTS:X'
        self.pending_sound = None
        self.maximum = 196
        self.mode = 'normal'
        self.commands = []
        self.connections = []

    def external_volume(self, value):
        with self.lock:
            self.volume = value
        self.emit(volume_wire(value))

    def external_sound(self, value):
        with self.lock:
            self.sound = value
        self.emit('MS' + value)

    def emit(self, line):
        with self.lock:
            peers = list(self.connections)
        for peer in peers:
            try:
                with self.send_lock:
                    peer.sendall((line + '\r').encode())
            except OSError:
                pass


class ControlHandler(socketserver.BaseRequestHandler):
    def handle(self):
        server = self.server
        with server.lock:
            server.connections.append(self.request)
        pending = b''
        hide_power_reply = False
        try:
            with server.send_lock:
                self.request.sendall(b'PWON\rZ2ON\rMVMAX 98\r')
            while True:
                data = self.request.recv(128)
                if not data:
                    return
                pending += data
                while b'\r' in pending:
                    raw, pending = pending.split(b'\r', 1)
                    command = raw.decode('ascii')
                    with server.lock:
                        server.commands.append((time.monotonic(), command))
                        mode = server.mode
                        if command == 'ZM?':
                            if hide_power_reply:
                                continue
                            if server.pending_power and time.monotonic() >= server.pending_power[0]:
                                _, server.main_zone_on = server.pending_power
                                server.pending_power = None
                            response = 'ZMON' if server.main_zone_on else 'ZMOFF'
                        elif command in ('ZMON', 'ZMOFF'):
                            target = command == 'ZMON'
                            if mode == 'delay_power':
                                server.pending_power = (time.monotonic() + .38, target)
                                continue
                            server.main_zone_on = target
                            if mode == 'missing_power_reply':
                                hide_power_reply = True
                                continue
                            response = command
                        elif command == 'MS?':
                            assert server.main_zone_on
                            if server.pending_sound and time.monotonic() >= server.pending_sound[0]:
                                _, server.sound = server.pending_sound
                                server.pending_sound = None
                            response = 'MS' + server.sound
                        elif command in MODES:
                            assert server.main_zone_on
                            response = 'MS' + server.sound  # previous mode event
                            if mode == 'delay_mode':
                                server.pending_sound = (time.monotonic() + .60, MODES[command])
                            elif mode != 'refuse_mode':
                                server.sound = MODES[command]
                        elif command == 'MV?':
                            assert server.main_zone_on, 'volume query while main zone is off'
                            response = volume_wire(server.volume)
                        elif command == 'MU?':
                            assert server.main_zone_on, 'mute query while main zone is off'
                            response = 'MUON' if server.mute else 'MUOFF'
                        elif command.startswith('MV'):
                            value = command[2:]
                            assert len(value) in (2, 3) and value.isdigit()
                            assert len(value) == 2 or value[2] == '5'
                            server.volume = min(int(value[:2]) * 2 + (len(value) == 3), server.maximum)
                            response = volume_wire(server.volume)
                        elif command in ('MUON', 'MUOFF'):
                            server.mute = command == 'MUON'
                            response = command
                        else:
                            raise AssertionError(command)
                    if mode == 'stall' and command == 'MV?':
                        time.sleep(1.4)
                    if mode == 'malformed' and command == 'MV?':
                        response = 'MV999'
                    if mode == 'drop_after' and not command.endswith('?'):
                        return
                    reply = (response + '\r').encode()
                    with server.send_lock:
                        self.request.sendall(reply[:2])
                        self.request.sendall(reply[2:])
        except (OSError, ConnectionResetError):
            pass
        finally:
            with server.lock:
                server.connections.remove(self.request)


def control_request(port, payload, origin=None):
    connection = http.client.HTTPConnection('127.0.0.1', port, timeout=9)
    try:
        body = json.dumps(payload, separators=(',', ':'))
        connection.request('POST', '/api/v1/receiver/control', body,
                           {'Content-Type': 'application/json',
                            'Origin': origin or f'http://127.0.0.1:{port}'})
        response = connection.getresponse()
        response.read()
        return response.status
    finally:
        connection.close()


def exercise_control(http, control):
    wait_http('127.0.0.1', http, lambda d: d['receiver']['control_available'], timeout=8)
    assert control_request(http, {'set_db': -30}, 'http://other') == 403
    assert control_request(http, {'set_db': -30}) == 204
    wait_http('127.0.0.1', http, lambda d: d['receiver']['volume_absolute_half'] == 100)
    assert control_request(http, {'step_db': 1}) == 204
    wait_http('127.0.0.1', http, lambda d: d['receiver']['volume_absolute_half'] == 102)
    control.external_volume(101)
    wait_http('127.0.0.1', http, lambda d: d['receiver']['volume_absolute_half'] == 101)
    assert control_request(http, {'step_db': 5}) == 204
    wait_http('127.0.0.1', http, lambda d: d['receiver']['volume_absolute_half'] == 111)
    for step, expected in ((1, 2), (5, 10)):
        control.external_volume(0)
        wait_http('127.0.0.1', http, lambda d: d['receiver']['volume_absolute_half'] == 0)
        assert control_request(http, {'step_db': step}) == 204
        wait_http('127.0.0.1', http, lambda d: d['receiver']['volume_absolute_half'] == expected)
    control.external_volume(1)
    wait_http('127.0.0.1', http, lambda d: d['receiver']['volume_absolute_half'] == 1)
    assert control_request(http, {'step_db': -1}) == 204
    wait_http('127.0.0.1', http, lambda d: d['receiver']['volume_absolute_half'] == 0)
    assert control_request(http, {'set_db': -79}) == 204
    assert control_request(http, {'set_db': 18}) == 204
    control.external_volume(195)
    wait_http('127.0.0.1', http, lambda d: d['receiver']['volume_absolute_half'] == 195)
    assert control_request(http, {'step_db': 5}) == 204
    wait_http('127.0.0.1', http, lambda d: d['receiver']['volume_absolute_half'] == 196)
    assert control_request(http, {'mute': True}) == 204
    wait_http('127.0.0.1', http, lambda d: d['receiver']['muted'] is True)
    assert control_request(http, {'mute': False}) == 204
    wait_http('127.0.0.1', http, lambda d: d['receiver']['muted'] is False)
    with control.lock:
        control.maximum = 110
    assert control_request(http, {'set_db': 0}) == 422
    wait_http('127.0.0.1', http, lambda d: d['receiver']['volume_absolute_half'] == 110)
    with control.lock:
        control.maximum = 196
        control.mode = 'stall'
        previous_commands = len(control.commands)
    previous_queries = len(AvrHandler.queries)
    outcome = []
    worker = threading.Thread(target=lambda: outcome.append(control_request(http, {'step_db': 1})))
    worker.start()
    wait_for_control = time.monotonic() + 2
    while time.monotonic() < wait_for_control:
        with control.lock:
            if any(name == 'MV?' for _, name in control.commands[previous_commands:]):
                break
        time.sleep(.01)
    else:
        raise AssertionError('step request did not query the receiver')
    assert control_request(http, {'mute': True}) == 409
    worker.join(6)
    assert outcome == [503], outcome
    wait_http('127.0.0.1', http, lambda d: d['receiver']['status'] == 'ready' and
              len(AvrHandler.queries) > previous_queries, timeout=8)
    with control.lock:
        control.mode = 'normal'
    wait_http('127.0.0.1', http, lambda d: d['receiver']['control_available'], timeout=9)
    with control.lock:
        control.mode = 'drop_after'
    assert control_request(http, {'set_db': -20}) == 504
    with control.lock:
        control.mode = 'stall'
        sent = [name for _, name in control.commands]
        previous_commands = len(control.commands)
    deadline = time.monotonic() + 8
    while time.monotonic() < deadline:
        with control.lock:
            if any(name == 'MV?' for _, name in control.commands[previous_commands:]):
                break
        time.sleep(.01)
    else:
        raise AssertionError('receiver did not reconnect')
    time.sleep(.55)
    reconnecting = stats('127.0.0.1', http)['receiver']
    assert not reconnecting['control_available'] and reconnecting['volume_absolute_half'] is None
    with control.lock:
        control.mode = 'normal'
    wait_http('127.0.0.1', http, lambda d: d['receiver']['control_available'] and
              d['receiver']['volume_absolute_half'] == 120, timeout=9)
    with control.lock:
        control.mode = 'malformed'
    wait_http('127.0.0.1', http, lambda d: d['receiver']['status'] == 'ready' and
              not d['receiver']['control_available'], timeout=8)
    with control.lock:
        control.mode = 'normal'
    wait_http('127.0.0.1', http, lambda d: d['receiver']['control_available'], timeout=9)
    with control.lock:
        commands = list(control.commands)
    assert [name for _, name in commands].count('MV60') == 1, commands
    for (before, _), (after, _) in zip(commands, commands[1:]):
        assert after - before >= .045, commands
    assert {'MV00', 'MV50', 'MV51', 'MV555', 'MV01', 'MV05', 'MV98', 'MUON', 'MUOFF'} <= set(sent), sent


def exercise_modes(http, control):
    def expect(key):
        return wait_http('127.0.0.1', http, lambda d: d['receiver']['sound_mode_key'] == key and
                         d['receiver']['mode_control_available'], timeout=8)['receiver']

    assert expect(None)['sound_mode'] == 'DTS:X'
    assert control_request(http, {'sound_mode': 'STEREO\rZMOFF'}) == 400
    assert control_request(http, {'sound_mode': 'auto'}, 'http://other') == 403
    with control.lock:
        assert not any(c.startswith('MS') for _, c in control.commands)
        control.mode = 'delay_mode'
    assert control_request(http, {'sound_mode': 'dolby_surround'}) == 204
    assert expect('dolby_surround')['sound_mode'] == 'DOLBY AUDIO-DSUR'
    with control.lock:
        assert sum(c == 'MS?' for _, c in control.commands) >= 2
        control.mode = 'normal'
    for key in ('neural_x', 'auro_2d', 'multi_ch_stereo', 'stereo'):
        assert control_request(http, {'sound_mode': key}) == 204
        expect(key)
    control.external_sound('DOLBY AUDIO-DD+DSUR')
    expect('dolby_surround')
    assert control_request(http, {'sound_mode': 'auto'}) == 202
    expect('stereo')  # Auto may report the decoder, no sticky Auto claim.
    with control.lock:
        control.mode = 'refuse_mode'
    assert control_request(http, {'sound_mode': 'neural_x'}) == 422
    expect('stereo')
    with control.lock:
        control.mode = 'drop_after'
    assert control_request(http, {'sound_mode': 'auro_2d'}) == 504
    with control.lock:
        control.mode = 'normal'
    expect('auro_2d')
    with control.lock:
        commands = list(control.commands)
    assert [c for _, c in commands if c.startswith('MS') and c != 'MS?'] == [
        'MSDOLBY DIGITAL', 'MSDTS SURROUND', 'MSAURO2DSURR', 'MSMCH STEREO', 'MSSTEREO', 'MSAUTO',
        'MSDTS SURROUND', 'MSAURO2DSURR']
    for (before, _), (after, _) in zip(commands, commands[1:]):
        assert after - before >= .045, commands


def exercise_power(http, control):
    assert stats('127.0.0.1', http)['stream']['state'] == 'playing'
    assert control_request(http, {'power': False}, 'http://other') == 403
    assert control_request(http, {'power': False, 'zone': 2}) == 400
    with control.lock:
        first = len(control.commands)
    assert control_request(http, {'power': False}) == 204
    standby = wait_http('127.0.0.1', http, lambda d: d['receiver']['status'] == 'standby', timeout=8)
    receiver = standby['receiver']
    assert receiver['main_zone_power'] == 'off' and receiver['power_control_available']
    assert receiver['fresh'] and receiver['active_speakers'] == []
    assert 'TML' in receiver['configured_speakers']
    assert not receiver['control_available'] and receiver['volume_absolute_half'] is None
    assert control_request(http, {'mute': True}) == 503
    assert not receiver['mode_control_available']
    assert control_request(http, {'sound_mode': 'stereo'}) == 503
    assert standby['stream']['state'] == 'playing'
    with control.lock:
        control.mode = 'delay_power'
    assert control_request(http, {'power': True}) == 204
    awake = wait_http('127.0.0.1', http, lambda d: d['receiver']['control_available'], timeout=8)
    assert awake['receiver']['main_zone_power'] == 'on'
    assert awake['receiver']['volume_absolute_half'] == 120
    with control.lock:
        control.mode = 'missing_power_reply'
        sent = [name for _, name in control.commands[first:]]
    off, on = sent.index('ZMOFF'), sent.index('ZMON')
    assert sent[off + 1:on] and set(sent[off + 1:on]) == {'ZM?'}, sent
    assert sent[on + 1:].count('ZM?') >= 2, sent
    assert control_request(http, {'power': False}) == 504
    disconnected = stats('127.0.0.1', http)['receiver']
    assert not disconnected['power_control_available'] and disconnected['main_zone_power'] is None
    assert control_request(http, {'power': True}) == 503
    with control.lock:
        control.mode = 'normal'
    reconnected = wait_http('127.0.0.1', http, lambda d: d['receiver']['main_zone_power'] == 'off',
                            timeout=8)
    assert reconnected['receiver']['power_control_available']
    assert not reconnected['receiver']['control_available']
    with control.lock:
        assert control.zone2_on
        sent = [name for _, name in control.commands[first:]]
    assert [name for name in sent if name in ('ZMON', 'ZMOFF')] == ['ZMOFF', 'ZMON', 'ZMOFF'], sent
    assert not any(name.startswith(('PW', 'Z2', 'Z3')) for name in sent), sent


def run(binary, guard):
    # Strict CLI validation must fail before opening sockets or starting workers.
    for args in [('--denon-host', '239.0.0.1'), ('--denon-host', 'receiver.local'),
                 ('--denon-port', '0'), ('--denon-port', '65536'),
                 ('--denon-control-port', '0'), ('--denon-control-port', '65536'),
                 ('--denon-subwoofers', '5')]:
        result = subprocess.run([binary, *args], capture_output=True, timeout=4)
        assert result.returncode == 2, (args, result)
    server = ThreadingHTTPServer(('127.0.0.1', 0), AvrHandler)
    control = ControlServer()
    server.receiver = control
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    control_thread = threading.Thread(target=control.serve_forever, daemon=True)
    control_thread.start()
    client = producer = daemon = None
    try:
        audio, http = unused_port(), unused_port()
        while http == audio:
            http = unused_port()
        with tempfile.TemporaryDirectory(prefix='netaudio-avr-') as home:
            daemon = subprocess.Popen([binary, '--relaxed', '--port', str(audio), '--http-port', str(http),
                                       '--denon-host', '127.0.0.1', '--denon-port', str(server.server_port),
                                       '--denon-control-port', str(control.server_address[1]),
                                       '--denon-subwoofers', '2'], stderr=subprocess.PIPE,
                                      env=dict(os.environ, HOME=home, LD_PRELOAD=guard))
            for _ in range(100):
                try:
                    first = stats('127.0.0.1', http)
                    break
                except OSError:
                    time.sleep(.03)
            else:
                raise AssertionError('private receiver did not start')
            current = wait_http('127.0.0.1', http, lambda d: d['receiver']['status'] == 'ready')
            avr = current['receiver']
            assert avr['fresh'] and avr['power'] == 'on' and avr['input_format'] == 'DTS:X', avr
            assert avr['physical_subwoofers'] == 2 and avr['subwoofer_count_source'] == 'configuration'
            assert 'SBL' in avr['configured_speakers'] and 'SBL' not in avr['active_speakers']
            assert {'TML', 'TMR', 'SW'} <= set(avr['active_speakers']) and avr['sample_rate_hz'] == 48000
            client = Client('127.0.0.1', audio)  # Explicit verification; never ALSA/HDMI.
            fmt = (1, 48000, 2, 16, 16, 3, 48000)
            client.command(FORMAT, fmt=fmt)
            producer = Producer(client, 1, fmt, seconds=120)
            wait_for(client, lambda s: s[8] >= 2 * 192000)
            client.command(RUN)
            exercise_control(http, control)
            exercise_modes(http, control)
            during = stats('127.0.0.1', http)
            assert during['stream']['state'] == 'playing' and during['diagnostics']['heap_events'] == '0'
            for mode in ('empty', 'oversize', 'malformed', 'slow'):
                previous = int(stats('127.0.0.1', http)['receiver']['failures'])
                AvrHandler.mode = mode
                failed = wait_http('127.0.0.1', http, lambda d: int(d['receiver']['failures']) > previous, timeout=8)
                assert failed['receiver']['status'] == 'unavailable' and not failed['receiver']['fresh']
                assert not failed['receiver']['control_available']
                assert not failed['receiver']['mode_control_available']
                assert control_request(http, {'sound_mode': 'stereo'}) == 503
                assert failed['receiver']['power_control_available']
                assert failed['receiver']['sample_age_ms'] is not None, 'last-known timestamp must survive failure'
                assert failed['stream']['state'] == 'playing' and failed['transport']['data_errors'] == '0'
                assert failed['diagnostics']['heap_events'] == '0', failed['diagnostics']
            AvrHandler.mode = 'on'
            wait_http('127.0.0.1', http, lambda d: d['receiver']['status'] == 'ready', timeout=8)
            exercise_power(http, control)
            assert not AvrHandler.errors, AvrHandler.errors
            final = stats('127.0.0.1', http)
            assert final['stream']['state'] == 'playing' and final['diagnostics']['heap_events'] == '0'
            assert final['transport']['data_errors'] == '0' and final['diagnostics']['underruns'] == '0'
    finally:
        if producer:
            producer.close()
        if client:
            client.command(STOP)
            client.close()
        if daemon:
            daemon.terminate()
            _, log = daemon.communicate(timeout=5)
            assert daemon.returncode == 0, log
        server.shutdown()
        server.server_close()
        thread.join(2)
        control.shutdown()
        control.server_close()
        control_thread.join(2)
    print('Receiver status and control: isolated polling, sound modes, power, volume/mute, failures and allocation passed')


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('binary')
    parser.add_argument('guard')
    args = parser.parse_args()
    run(args.binary, args.guard)

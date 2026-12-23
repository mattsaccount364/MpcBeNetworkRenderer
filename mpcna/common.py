"""Shared paths, configuration, command execution, and local state."""
from contextlib import contextmanager
from datetime import datetime, timezone
import hashlib
import ipaddress
import json
import os
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parent.parent
BUILD = ROOT / 'build'
STORE = Path(os.environ.get('LOCALAPPDATA', BUILD)) / 'MpcNetworkAudio'
RELEASES = STORE / 'releases'
STATE = STORE / 'management.json'
CATALOG = STORE / 'versions.json'
CLSID = r'Software\Classes\CLSID\{3a260af5-04e6-4b41-9907-202e8fc61ac5}\InprocServer32'
SETTINGS = r'Software\MpcNetworkAudio'
ID_PATTERN = r'[A-Za-z0-9][A-Za-z0-9._-]{0,127}'


def utc():
    return datetime.now(timezone.utc).strftime('%Y%m%dT%H%M%S%fZ')


def valid_id(value):
    if not isinstance(value, str) or not re.fullmatch(ID_PATTERN, value):
        raise ValueError('Invalid release ID')
    return value


def read_json(path, default=None):
    try:
        return json.loads(Path(path).read_text(encoding='utf-8-sig'))
    except FileNotFoundError:
        return default


def write_json(path, value):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = path.with_suffix(path.suffix + '.tmp')
    temporary.write_text(json.dumps(value, indent=2) + '\n', encoding='utf-8')
    temporary.replace(path)


def config():
    result = read_json(ROOT / 'mpcna.json')
    result.update(read_json(ROOT / 'mpcna.local.json', {}))
    result['identity'] = str(Path(result['identity']).expanduser().resolve())
    if not re.fullmatch(r'[A-Za-z0-9_.-]+', result['pi_user']):
        raise ValueError('Invalid pi_user')
    if not re.fullmatch(r'[A-Za-z0-9_.:-]+', result['pi_host']):
        raise ValueError('Invalid pi_host')
    home = result['pi_home']
    if not re.fullmatch(r'/home/[A-Za-z0-9_.-]+', home):
        raise ValueError('pi_home must be an absolute /home/<user> path')
    for port in ('audio_port', 'http_port'):
        if type(result[port]) is not int or not 1 <= result[port] <= 65535:
            raise ValueError(port + ' must be in 1..65535')
    if result['audio_port'] == result['http_port']:
        raise ValueError('Audio and HTTP ports must differ')
    if result['configuration'] not in ('Debug', 'Release'):
        raise ValueError('configuration must be Debug or Release')
    if type(result['hdmi_dtshd_capable']) is not bool:
        raise ValueError('hdmi_dtshd_capable must be true or false')
    host = result['denon_host']
    if not isinstance(host, str):
        raise ValueError('denon_host must be an IPv4 address or empty')
    if host:
        try:
            address = ipaddress.IPv4Address(host)
        except ipaddress.AddressValueError as error:
            raise ValueError('denon_host must be an IPv4 address or empty') from error
        if address.is_multicast or int(address) in (0, 0xffffffff) or int(address) >> 24 >= 224:
            raise ValueError('denon_host must be a unicast IPv4 address')
    if type(result['denon_port']) is not int or not 1 <= result['denon_port'] <= 65535:
        raise ValueError('denon_port must be in 1..65535')
    if type(result['denon_subwoofers']) is not int or not 0 <= result['denon_subwoofers'] <= 4:
        raise ValueError('denon_subwoofers must be in 0..4 (0 means unknown)')
    return result


def run(arguments, *, capture=False, env=None, cwd=ROOT, **kwargs):
    args = [str(a) for a in arguments]
    result = subprocess.run(args, cwd=cwd, env=env, text=True,
                            stdout=subprocess.PIPE if capture else None,
                            check=True, **kwargs)
    return result.stdout.strip() if capture else result


def sha256(path):
    with Path(path).open('rb') as source:
        return hashlib.file_digest(source, 'sha256').hexdigest()


def checked_file(path, expected):
    if sha256(path) != expected:
        raise RuntimeError(f'SHA-256 mismatch: {path}')
    return Path(path)


def state():
    return read_json(STATE, {'current': {}, 'history': []})


@contextmanager
def management_lock():
    """OS-released byte lock; a crashed process cannot leave a stale lock."""
    import msvcrt
    STORE.mkdir(parents=True, exist_ok=True)
    with (STORE / 'management.lock').open('a+b') as handle:
        handle.seek(0, 2)
        if handle.tell() == 0:
            handle.write(b'0')
            handle.flush()
        handle.seek(0)
        try:
            msvcrt.locking(handle.fileno(), msvcrt.LK_NBLCK, 1)
        except OSError as error:
            raise RuntimeError('Another management command is running.') from error
        try:
            yield
        finally:
            handle.seek(0)
            msvcrt.locking(handle.fileno(), msvcrt.LK_UNLCK, 1)


def targets(value):
    return ['windows', 'pi'] if value == 'all' else [value]

"""Self-contained Pi half of the CLI; transferred over SSH, standard library only."""
import base64
import contextlib
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import sys
import tarfile
import time
import urllib.request

SERVICE = 'mpc-network-audio.service'
ID_RE = r'[A-Za-z0-9][A-Za-z0-9._-]{0,127}'


def sha(path):
    with Path(path).open('rb') as file:
        return hashlib.file_digest(file, 'sha256').hexdigest()


def command(*args, capture=False):
    result = subprocess.run([str(a) for a in args], check=True, text=True,
                            stdout=subprocess.PIPE if capture else sys.stderr)
    return result.stdout.strip() if capture else None


def read(path, default=None):
    try:
        return json.loads(Path(path).read_text())
    except FileNotFoundError:
        return default


def save(path, value):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    temp = path.with_suffix('.tmp')
    temp.write_text(json.dumps(value, indent=2) + '\n')
    temp.replace(path)


def paths(p):
    import pwd
    home = Path(p['pi_home'])
    if str(home) != pwd.getpwnam(p['pi_user']).pw_dir:
        raise RuntimeError('Configured Pi home does not match the service user')
    base = home / '.local/share/mpc-network-audio'
    return home, base


def release_path(base, release_id):
    if not isinstance(release_id, str) or not re.fullmatch(ID_RE, release_id):
        raise ValueError('Invalid release ID')
    return base / 'releases' / release_id


def statistics(p, port=None):
    with urllib.request.urlopen(f"http://127.0.0.1:{port or p['http_port']}/api/v1/stats", timeout=3) as reply:
        return json.load(reply)


def idle(p):
    try:
        stream = statistics(p)['stream']
        if stream['connected'] or stream['state'] != 'idle':
            raise RuntimeError('Pi playback is busy; close the movie first.')
    except (OSError, ValueError, KeyError):
        if subprocess.run(['systemctl', 'is-active', '--quiet', SERVICE]).returncode == 0:
            raise RuntimeError('Running service health is unavailable; cannot establish idle playback.')


def verify_files(folder):
    manifest = read(folder / 'manifest.json')
    if not manifest:
        raise RuntimeError('Release manifest is missing')
    for name, expected in manifest['artifacts'].items():
        if Path(name).name != name or sha(folder / name) != expected:
            raise RuntimeError('Release artifact hash mismatch: ' + name)
    return manifest


def wait_healthy(p, manifest):
    deadline = time.monotonic() + 30
    while True:
        try:
            service = statistics(p)['service']
            if not manifest.get('baseline') and service.get('release_id') != manifest['release_id']:
                raise RuntimeError('Unexpected running release identity')
            return
        except (OSError, ValueError, KeyError, RuntimeError):
            if time.monotonic() >= deadline:
                raise RuntimeError('Service failed its 30-second health check')
            time.sleep(.25)


def unit_text(p, base):
    template = p['unit_template']
    template = re.sub(r'^User=.*$', 'User=' + p['pi_user'], template, flags=re.M)
    template = re.sub(r'^ExecStart=.*$', 'ExecStart=' + str(base / 'current/mpc-network-audio') +
                      f" --port {p['audio_port']} --http-port {p['http_port']}" +
                      (' --hdmi-dtshd-capable' if p['hdmi_dtshd_capable'] else '') +
                      (f" --denon-host {p['denon_host']} --denon-port {p['denon_port']}"
                       f" --denon-subwoofers {p['denon_subwoofers']}" if p['denon_host'] else ''),
                      template, flags=re.M)
    return template


def unchanged(p, base, folder, manifest):
    current = read(base / 'deployment.json', {}).get('current')
    if (current != folder.name or (base / 'current').resolve() != folder.resolve()
            or (base / 'pending.json').exists()):
        return False
    try:
        service = statistics(p)['service']
        return bool(manifest.get('baseline') or service.get('release_id') == current)
    except (OSError, ValueError, KeyError):
        return False


def snapshot(p, base):
    """Import the installed baseline once, without touching its running process."""
    state_file = base / 'deployment.json'
    existing = read(state_file, {})
    if existing.get('current'):
        return existing['current']
    unit = Path('/etc/systemd/system') / SERVICE
    if not unit.exists():
        return None
    info = command('systemctl', 'show', SERVICE, '-p', 'ExecStart', '--value', capture=True)
    match = re.search(r'path=([^ ;]+)', info)
    binary = Path(match[1]) if match else Path(p['pi_home']) / '.local/bin/mpc-network-audio'
    folder = release_path(base, p['release_id'])
    folder.mkdir(parents=True, exist_ok=False)
    shutil.copy2(binary, folder / 'mpc-network-audio')
    original = unit.read_text()
    (folder / 'original.service').write_text(original)
    # Baseline uses the saved binary too; only its executable path is normalized.
    normalized = re.sub(r'^ExecStart=.*$', 'ExecStart=' + str(base / 'current/mpc-network-audio'),
                        original, flags=re.M)
    (folder / SERVICE).write_text(normalized)
    dropins = {f.name: f.read_text() for f in unit.with_name(SERVICE + '.d').glob('*.conf')}
    save(folder / 'dropins.json', dropins)
    manifest = {'release_id': p['release_id'], 'baseline': True, 'version': None,
                'source_sha256': None, 'original_binary': str(binary),
                'environment': command('uname', '-a', capture=True),
                'artifacts': {name: sha(folder / name) for name in
                              ('mpc-network-audio', SERVICE, 'dropins.json', 'original.service')}}
    save(folder / 'manifest.json', manifest)
    save(state_file, {'current': p['release_id'], 'previous': None, 'history': []})
    return p['release_id']


def switch_files(base, folder, unit_path):
    verify_files(folder)
    temp = base / 'current.new'
    temp.unlink(missing_ok=True)
    temp.symlink_to(folder, target_is_directory=True)
    temp.replace(base / 'current')
    unit_path = Path(unit_path)
    temp_unit = unit_path.with_suffix('.service.new')
    shutil.copyfile(folder / SERVICE, temp_unit)
    temp_unit.chmod(0o644)
    temp_unit.replace(unit_path)
    drop_dir = unit_path.with_name(unit_path.name + '.d')
    desired = read(folder / 'dropins.json', {})
    if drop_dir.exists():
        for item in drop_dir.glob('*.conf'):
            if item.name not in desired:
                item.unlink()
    for name, content in desired.items():
        if not re.fullmatch(r'[A-Za-z0-9_.-]+\.conf', name):
            raise ValueError('Invalid drop-in name')
        drop_dir.mkdir(exist_ok=True)
        (drop_dir / name).write_text(content)


def activate(p, base):
    if os.geteuid() != 0:
        raise RuntimeError('Use the Windows CLI; activation requires sudo.')
    folder = release_path(base, p['release_id'])
    manifest = verify_files(folder)
    if not p.get('allow_interruption'):
        idle(p)
    state_file = base / 'deployment.json'
    prior = read(state_file, {'current': None, 'previous': None, 'history': []})
    old = prior['current']
    if unchanged(p, base, folder, manifest):
        return {'current': old, 'unchanged': True}
    save(base / 'pending.json', {'before': old, 'after': p['release_id']})
    try:
        switch_files(base, folder, Path('/etc/systemd/system') / SERVICE)
        command('systemctl', 'daemon-reload')
        command('systemctl', 'enable', SERVICE)
        command('systemctl', 'restart', SERVICE)
        wait_healthy(p, manifest)
        prior.update(current=p['release_id'], previous=old)
        prior['history'].append({'at': time.time(), 'release_id': p['release_id'], 'status': 'active'})
        save(state_file, prior)
        (base / 'pending.json').unlink(missing_ok=True)
        return prior
    except BaseException:
        if old:
            switch_files(base, release_path(base, old), Path('/etc/systemd/system') / SERVICE)
            command('systemctl', 'daemon-reload')
            command('systemctl', 'restart', SERVICE)
            wait_healthy(p, verify_files(release_path(base, old)))
        else:
            command('systemctl', 'disable', '--now', SERVICE)
            (Path('/etc/systemd/system') / SERVICE).unlink(missing_ok=True)
            (base / 'current').unlink(missing_ok=True)
            command('systemctl', 'daemon-reload')
        (base / 'pending.json').unlink(missing_ok=True)
        raise


def verification(p, home):
    state_dir = home / '.local/state/mpc-network-audio'
    state_dir.mkdir(parents=True, exist_ok=True)
    pidfile = state_dir / 'verification.json'
    saved = read(pidfile)
    if saved:
        cmd = Path('/proc') / str(saved['pid']) / 'cmdline'
        if cmd.exists() and cmd.read_bytes():
            args = cmd.read_bytes().split(b'\0')
            if args[0].decode() != saved['binary'] or b'48210' not in args:
                raise RuntimeError('Saved verification PID belongs to another process')
            os.kill(saved['pid'], signal.SIGTERM)
            for _ in range(100):
                if not cmd.exists() or not cmd.read_bytes():
                    break
                time.sleep(.05)
            else:
                raise RuntimeError('Verification daemon did not stop')
        pidfile.unlink()
    if p['operation'] == 'stop':
        return {'verification': 'stopped'}
    build = home / 'build/mpc-network-audio' / p['build_id']
    binary = build / 'mpc-network-audio'
    env = dict(os.environ, LD_PRELOAD=str(build / 'liballoc_guard.so'))
    with (build / 'verification.log').open('ab') as log:
        child = subprocess.Popen([str(binary), '--relaxed', '--port', '48210', '--http-port', '48211',
                                  '--partial-write', '37', '--verify-ppm', '350'],
                                 env=env, stdin=subprocess.DEVNULL, stdout=log, stderr=log,
                                 start_new_session=True)
    time.sleep(.3)
    if child.poll() is not None:
        raise RuntimeError('Verification daemon failed; inspect verification.log')
    save(pidfile, {'pid': child.pid, 'binary': str(binary)})
    return {'verification': 'started', 'pid': child.pid, 'http_port': 48211}


def main(action, p):
    home, base = paths(p)
    if action == 'doctor':
        return {'system': command('uname', '-a', capture=True),
                'tools': {name: shutil.which(name) for name in ('cmake', 'ninja', 'g++', 'python3', 'sudo')},
                'alsa_headers': Path('/usr/include/alsa/asoundlib.h').exists(),
                'compiler': command('g++', '--version', capture=True).splitlines()[0]}
    if action == 'status':
        result = {'deployment': read(base / 'deployment.json'), 'pending': read(base / 'pending.json'),
                  'releases': [read(f) for f in sorted((base / 'releases').glob('*/manifest.json'))],
                  'systemd': command('systemctl', 'show', SERVICE, '-p', 'ActiveState', '-p', 'MainPID',
                                     '-p', 'NRestarts', capture=True)}
        try:
            stats = statistics(p)
            result.update(service=stats['service'], stream=stats['stream'])
        except OSError as error:
            result['http_error'] = str(error)
        return result
    if action == 'idle':
        idle(p)
        return True
    if action == 'check_release':
        folder = release_path(base, p['release_id'])
        manifest = verify_files(folder)
        return {'unchanged': unchanged(p, base, folder, manifest)}
    if action == 'mkdir':
        for relative in ('src/mpc-network-audio', 'build/mpc-network-audio', '.local/share/mpc-network-audio/manager'):
            (home / relative).mkdir(parents=True, exist_ok=True)
        return True
    if action == 'build':
        build_id = p['build_id']
        if not re.fullmatch(r'[a-f0-9]{16}', build_id):
            raise ValueError('Invalid source build ID')
        source = home / 'src/mpc-network-audio' / build_id
        archive = source.with_suffix('.tar.gz')
        if sha(archive) != p['archive_sha256']:
            raise RuntimeError('Uploaded archive hash mismatch')
        source.mkdir(exist_ok=True)
        with tarfile.open(archive) as package:
            package.extractall(source, filter='data')
        build = home / 'build/mpc-network-audio' / build_id
        command('cmake', '-S', source, '-B', build, '-G', 'Ninja', '-DCMAKE_BUILD_TYPE=Release',
                '-DCMAKE_EXE_LINKER_FLAGS=-rdynamic')
        command('cmake', '--build', build, '-j', '3')
        command('ctest', '--test-dir', build, '--output-on-failure')
        return {'binary_sha256': sha(build / 'mpc-network-audio'),
                'compiler': command('g++', '--version', capture=True).splitlines()[0],
                'cmake': command('cmake', '--version', capture=True).splitlines()[0],
                'tests': 'passed'}
    if action == 'verify':
        return verification(p, home)
    if action == 'snapshot':
        return snapshot(p, base)
    if action == 'stage':
        folder = release_path(base, p['release_id'])
        if folder.exists():
            verify_files(folder)
            return str(folder)
        folder.mkdir(parents=True)
        binary = home / 'build/mpc-network-audio' / p['build_id'] / 'mpc-network-audio'
        if sha(binary) != p['binary_sha256']:
            raise RuntimeError('Build binary changed after testing')
        shutil.copy2(binary, folder / 'mpc-network-audio')
        (folder / SERVICE).write_text(unit_text(p, base))
        current = read(base / 'deployment.json', {}).get('current')
        dropins = read(release_path(base, current) / 'dropins.json', {}) if current else {}
        # New releases use the packaged lock budget. Saved releases retain their
        # original overrides, including when restoring after a failed install.
        dropins = {name: re.sub(r'^[ \t]*LimitMEMLOCK[ \t]*=.*(?:\n|$)', '', text, flags=re.M)
                   for name, text in dropins.items()}
        save(folder / 'dropins.json', dropins)
        shutil.copy2(home / 'src/mpc-network-audio' / p['build_id'] / 'mpcna/pi_host.py', folder / 'manager.py')
        manifest = dict(p['manifest'], artifacts={name: sha(folder / name) for name in
                        ('mpc-network-audio', SERVICE, 'dropins.json', 'manager.py')})
        save(folder / 'manifest.json', manifest)
        check_unit = home / 'build/mpc-network-audio' / p['build_id'] / SERVICE
        check_unit.write_text((folder / SERVICE).read_text().replace(
            str(base / 'current/mpc-network-audio'), str(folder / 'mpc-network-audio')))
        try:
            command('systemd-analyze', 'verify', check_unit)
        finally:
            check_unit.unlink(missing_ok=True)
        return str(folder)
    if action in ('activate', 'uninstall'):
        import fcntl
        base.mkdir(parents=True, exist_ok=True)
        with (base / 'activation.lock').open('a+b') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
            if action == 'activate':
                return activate(p, base)
            if not p.get('allow_interruption'):
                idle(p)
            if os.geteuid() != 0:
                raise RuntimeError('Uninstall requires sudo')
            command('systemctl', 'disable', '--now', SERVICE)
            (Path('/etc/systemd/system') / SERVICE).unlink(missing_ok=True)
            command('systemctl', 'daemon-reload')
            prior = read(base / 'deployment.json', {'history': []})
            prior.update(previous=prior.get('current'), current=None)
            save(base / 'deployment.json', prior)
            return {'uninstalled': True}
    raise ValueError('Unknown Pi action: ' + action)


if __name__ == '__main__':
    try:
        print(json.dumps(main(sys.argv[1], json.loads(base64.b64decode(sys.argv[2]))), indent=2))
    except Exception as error:
        print('Pi management error: ' + str(error), file=sys.stderr)
        sys.exit(1)

"""Windows builds and per-user DirectShow installation."""
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from .common import ROOT, RELEASES, STATE, CLSID, SETTINGS, run, sha256, write_json, checked_file, read_json


def visual_studio():
    where = Path(os.environ.get('ProgramFiles(x86)', r'C:\Program Files (x86)')) / 'Microsoft Visual Studio/Installer/vswhere.exe'
    location = run([where, '-latest', '-products', '*', '-requires', 'Microsoft.Component.MSBuild',
                    '-property', 'installationPath'], capture=True)
    if not location:
        raise RuntimeError('Visual Studio C++ tools were not found.')
    return Path(location)


def cmake():
    return visual_studio() / 'Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin/cmake.exe'


def player_open():
    output = run(['tasklist', '/FI', 'IMAGENAME eq mpc-be64.exe', '/FO', 'CSV', '/NH'], capture=True)
    return 'mpc-be64.exe' in output.lower()


def idle(include_monkey=False):
    if player_open():
        raise RuntimeError('MPC-BE is open. Close it before installation or tests that change registration.')
    if not include_monkey:
        return
    for name in ('MediaMonkey.exe', 'MediaMonkeyEngine.exe', 'MediaMonkeyEmbedded.exe'):
        output = run(['tasklist', '/FI', 'IMAGENAME eq ' + name, '/FO', 'CSV', '/NH'], capture=True)
        if name.lower() in output.lower():
            raise RuntimeError('MediaMonkey is open. Close it before installation.')


def monkey_directory(required=True):
    import winreg
    key = r'Software\Microsoft\Windows\CurrentVersion\Uninstall\MediaMonkey 5_is1'
    locations = []
    for hive in (winreg.HKEY_CURRENT_USER, winreg.HKEY_LOCAL_MACHINE):
        try:
            with winreg.OpenKey(hive, key, 0, winreg.KEY_READ | winreg.KEY_WOW64_32KEY) as item:
                location, _ = winreg.QueryValueEx(item, 'InstallLocation')
                locations.append(Path(location))
        except FileNotFoundError:
            continue
    locations = list(dict.fromkeys(path.resolve() for path in locations))
    if not locations:
        if required:
            raise RuntimeError('MediaMonkey installation not found in the Windows registry.')
        return None
    if len(locations) != 1:
        raise RuntimeError('Multiple MediaMonkey installations found; cannot select a plugin directory.')
    executable = locations[0] / 'MediaMonkey.exe'
    try:
        with executable.open('rb') as binary:
            if binary.read(2) != b'MZ':
                raise RuntimeError('Invalid MediaMonkey executable.')
            binary.seek(0x3c)
            offset = struct.unpack('<I', binary.read(4))[0]
            binary.seek(offset)
            signature, machine = struct.unpack('<4sH', binary.read(6))
            if signature != b'PE\0\0' or machine != 0x14c:
                raise RuntimeError('The installed MediaMonkey executable is not x86.')
    except struct.error as error:
        raise RuntimeError('Invalid MediaMonkey executable.') from error
    directory = locations[0] / 'Plugins'
    if not directory.is_dir():
        raise RuntimeError('MediaMonkey Plugins directory is missing: ' + str(directory))
    return directory


def known_monkey_hashes():
    result = set()
    for path in RELEASES.glob('*/manifest.json'):
        manifest = read_json(path)
        if not isinstance(manifest, dict) or not isinstance(manifest.get('components'), dict):
            raise ValueError('Invalid release manifest: ' + str(path))
        component = manifest['components'].get('windows', {})
        digest = monkey_hash(component)
        if digest:
            result.add(digest)
    return result


def monkey_hash(artifact):
    if not isinstance(artifact, dict) or not isinstance(artifact.get('artifacts', {}), dict):
        raise ValueError('Invalid Windows release artifacts.')
    artifacts = artifact.get('artifacts', {})
    plugin, tester = 'out_mpcna.dll', 'MediaMonkeyOutputTests.exe'
    if (plugin in artifacts) != (tester in artifacts):
        raise ValueError('MediaMonkey plugin and tester must both be present in a release.')
    for name in (plugin, tester):
        if name in artifacts and (not isinstance(artifacts[name], str)
                                  or not re.fullmatch(r'[0-9a-f]{64}', artifacts[name])):
            raise ValueError('Invalid SHA-256 for ' + name)
    return artifacts.get(plugin)


def plugin_target(artifact):
    expected = monkey_hash(artifact)
    directory = monkey_directory(required=bool(expected))
    return directory / 'out_mpcna.dll' if directory else None


def writable_directory(directory):
    import ctypes
    from ctypes import wintypes
    kernel = ctypes.WinDLL('kernel32', use_last_error=True)
    create = kernel.CreateFileW
    create.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, wintypes.LPVOID,
                       wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE]
    create.restype = wintypes.HANDLE
    close = kernel.CloseHandle
    close.argtypes = [wintypes.HANDLE]
    close.restype = wintypes.BOOL
    handle = create(str(directory), 2, 7, None, 3, 0x02000000, None)
    if handle == wintypes.HANDLE(-1).value:
        raise ctypes.WinError(ctypes.get_last_error())
    close(handle)


def plugin_preflight(folder, artifact):
    artifacts = artifact['artifacts']
    expected = monkey_hash(artifact)
    target = plugin_target(artifact)
    if expected:
        checked_file(folder / 'out_mpcna.dll', expected)
        checked_file(folder / 'MediaMonkeyOutputTests.exe', artifacts['MediaMonkeyOutputTests.exe'])
    if target and target.exists():
        if sha256(target) not in known_monkey_hashes():
            raise RuntimeError('Refusing to overwrite an unmanaged MediaMonkey plugin: ' + str(target))
    if target and (expected or target.exists()):
        writable_directory(target.parent)
    return target


def install_plugin(folder, artifact, target):
    artifacts = artifact['artifacts']
    expected = monkey_hash(artifact)
    if not target:
        return
    if not expected:
        if target.exists():
            target.unlink()
        return
    if not target.exists() or sha256(target) != expected:
        temporary = None
        try:
            with tempfile.NamedTemporaryFile(prefix='.out_mpcna-', suffix='.tmp', dir=target.parent,
                                             delete=False) as handle:
                temporary = Path(handle.name)
                with (folder / 'out_mpcna.dll').open('rb') as source:
                    shutil.copyfileobj(source, handle)
            checked_file(temporary, expected)
            temporary.replace(target)
        finally:
            if temporary and temporary.exists():
                temporary.unlink()
    checked_file(target, expected)
    run([folder / 'MediaMonkeyOutputTests.exe', '--load-only', target])


def snapshot_plugin():
    directory = monkey_directory(required=False)
    if not directory:
        return None
    target = directory / 'out_mpcna.dll'
    snapshot = {'target': str(target), 'exists': target.exists()}
    if target.exists():
        digest = sha256(target)
        if digest not in known_monkey_hashes():
            raise RuntimeError('Refusing to replace an unmanaged MediaMonkey plugin: ' + str(target))
        STATE.parent.mkdir(parents=True, exist_ok=True)
        checkpoint = None
        try:
            with tempfile.NamedTemporaryFile(prefix='monkey-before-', suffix='.dll', dir=STATE.parent,
                                             delete=False) as handle:
                checkpoint = Path(handle.name)
                with target.open('rb') as source:
                    shutil.copyfileobj(source, handle)
            checked_file(checkpoint, digest)
        except (OSError, RuntimeError):
            if checkpoint:
                checkpoint.unlink(missing_ok=True)
            raise
        snapshot.update(checkpoint=str(checkpoint), sha256=digest)
    return snapshot


def restore_plugin(snapshot):
    if snapshot is None:
        return
    directory = monkey_directory(required=False)
    if not directory or (directory / 'out_mpcna.dll').resolve() != Path(snapshot['target']).resolve():
        raise RuntimeError('MediaMonkey installation changed during deployment; cannot restore plugin.')
    target = directory / 'out_mpcna.dll'
    known = known_monkey_hashes() | ({snapshot['sha256']} if snapshot['exists'] else set())
    if target.exists() and sha256(target) not in known:
        raise RuntimeError('Refusing to overwrite an unmanaged MediaMonkey plugin: ' + str(target))
    if snapshot['exists']:
        checkpoint = checked_file(plugin_checkpoint(snapshot), snapshot['sha256'])
        temporary = None
        try:
            with tempfile.NamedTemporaryFile(prefix='.out_mpcna-', suffix='.tmp', dir=directory,
                                             delete=False) as handle:
                temporary = Path(handle.name)
                with checkpoint.open('rb') as source:
                    shutil.copyfileobj(source, handle)
            checked_file(temporary, snapshot['sha256'])
            temporary.replace(target)
        finally:
            if temporary and temporary.exists():
                temporary.unlink()
    elif target.exists():
        target.unlink()


def plugin_checkpoint(snapshot):
    checkpoint = Path(snapshot['checkpoint'])
    if checkpoint.parent.resolve() != STATE.parent.resolve() or not checkpoint.name.startswith('monkey-before-'):
        raise ValueError('Invalid MediaMonkey restoration checkpoint.')
    return checkpoint


def discard_plugin_snapshot(snapshot):
    if snapshot and snapshot.get('checkpoint'):
        plugin_checkpoint(snapshot).unlink(missing_ok=True)


def monkey_status():
    directory = monkey_directory(required=False)
    if not directory:
        return {'installation': 'not found'}
    target = directory / 'out_mpcna.dll'
    return {'path': str(target), 'sha256': sha256(target) if target.is_file() else None}


def registration():
    import winreg
    try:
        with winreg.OpenKey(winreg.HKEY_CURRENT_USER, CLSID) as key:
            return winreg.QueryValueEx(key, '')[0]
    except FileNotFoundError:
        return None


def settings():
    import winreg
    values = {}
    try:
        with winreg.OpenKey(winreg.HKEY_CURRENT_USER, SETTINGS) as key:
            for i in range(winreg.QueryInfoKey(key)[1]):
                name, value, kind = winreg.EnumValue(key, i)
                values[name] = {'value': value, 'kind': kind}
    except FileNotFoundError:
        pass
    return values


def restore_settings(values):
    import winreg
    with winreg.CreateKey(winreg.HKEY_CURRENT_USER, SETTINGS) as key:
        existing = [winreg.EnumValue(key, i)[0] for i in range(winreg.QueryInfoKey(key)[1])]
        for name in existing:
            if name not in values:
                winreg.DeleteValue(key, name)
        for name, item in values.items():
            winreg.SetValueEx(key, name, 0, item['kind'], item['value'])


def register(path, uninstall=False):
    exe = Path(os.environ['SystemRoot']) / 'System32/regsvr32.exe'
    run([exe, '/s', *(['/u'] if uninstall else []), path])


def deployment_settings(cfg):
    import winreg
    result = settings()
    result.update(Host={'value': cfg['pi_host'], 'kind': winreg.REG_SZ},
                  Port={'value': cfg['audio_port'], 'kind': winreg.REG_DWORD},
                  Verification={'value': 0, 'kind': winreg.REG_DWORD})
    return result


def snapshot(folder):
    old = registration()
    if not old:
        return None
    folder.mkdir(parents=True)
    shutil.copy2(old, folder / 'NetworkAudioRenderer.ax')
    write_json(folder / 'settings.json', settings())
    return {'baseline': True, 'original_path': old,
            'artifacts': {name: sha256(folder / name) for name in ('NetworkAudioRenderer.ax', 'settings.json')}}


def activate(folder, artifact, tester=None):
    path = checked_file(folder / 'NetworkAudioRenderer.ax', artifact['artifacts']['NetworkAudioRenderer.ax'])
    settings_path = folder / 'settings.json'
    checked_file(settings_path, artifact['artifacts']['settings.json'])
    target = plugin_preflight(folder, artifact)
    register(path)
    restore_settings(json.loads(settings_path.read_text()))
    if Path(registration() or '').resolve() != path.resolve():
        raise RuntimeError('Renderer registration did not select the requested file')
    if tester:
        run([tester, '--registered', path])
    install_plugin(folder, artifact, target)


def unchanged(folder, artifact):
    expected = json.loads((folder / 'settings.json').read_text(encoding='utf-8'))
    registered = registration()
    if not (registered and Path(registered).resolve() == (folder / 'NetworkAudioRenderer.ax').resolve()
            and settings() == expected):
        return False
    expected_plugin = monkey_hash(artifact)
    target = plugin_target(artifact)
    if expected_plugin:
        return bool(target and target.is_file() and sha256(target) == expected_plugin)
    return not target or not target.exists()


def uninstall():
    artifact = {'artifacts': {}}
    target = plugin_preflight(ROOT, artifact)
    current = registration()
    if current:
        register(current, uninstall=True)
    try:
        install_plugin(ROOT, artifact, target)
    except OSError:
        if current:
            register(current)
        raise


def build(cfg, identity=None, integrity=False):
    env = dict(os.environ)
    if identity:
        env['MPCNA_RELEASE_ID'] = identity['release_id']
    configuration = cfg['configuration']
    if integrity:
        directory = ROOT / 'build/integrity/windows'
        tool = cmake()
        run([tool, '-S', ROOT, '-B', directory, '-G', 'Visual Studio 18 2026', '-A', 'x64',
             '-DNETAUDIO_INTEGRITY=ON'], env=env)
        run([tool, '--build', directory, '--config', configuration, '-j', '4'], env=env)
        run([tool.with_name('ctest.exe'), '--test-dir', directory, '-C', configuration,
             '--output-on-failure'], env=env)
        return directory / 'windows' / configuration
    msbuild = visual_studio() / 'MSBuild/Current/Bin/amd64/MSBuild.exe'
    run([msbuild, ROOT / 'MpcNetworkAudio.sln', '/m', '/v:minimal',
         '/p:Configuration=' + configuration, '/p:Platform=x64'], env=env)
    output = ROOT / 'out/x64' / configuration
    run([output / 'CoreTests.exe'])
    run([output / 'RendererTests.exe', '--load-only', output / 'NetworkAudioRenderer.ax'])
    for test in ('windows_packets.py', 'windows_transport.py', 'windows_intent.py'):
        run([sys.executable, ROOT / 'tests' / test, '--producer', output / 'RendererTests.exe'])
    build_monkey(cfg, env)
    return output


def monkey_output(cfg):
    return ROOT / 'build/monkey/x86/windows' / cfg['configuration']


def sanitizer_tests(cfg):
    tool = cmake()
    directory = ROOT / 'build/asan/windows'
    env = dict(os.environ)
    compiler = sorted((visual_studio() / 'VC/Tools/MSVC').glob('*/bin/Hostx64/x64'),
                      key=lambda p: tuple(map(int, p.parents[2].name.split('.'))))[-1]
    env['PATH'] = str(compiler) + os.pathsep + env['PATH']
    run([tool, '-S', ROOT, '-B', directory, '-G', 'Visual Studio 18 2026', '-A', 'x64',
         '-DCMAKE_CXX_FLAGS=/fsanitize=address /Zi /EHsc', '-DCMAKE_EXE_LINKER_FLAGS=/INCREMENTAL:NO /DEBUG',
         '-DCMAKE_SHARED_LINKER_FLAGS=/INCREMENTAL:NO /DEBUG'], env=env)
    run([tool, '--build', directory, '--config', cfg['configuration'], '--target',
         'renderer_tests', '-j', '4'], env=env)
    run([tool.with_name('ctest.exe'), '--test-dir', directory, '-C', cfg['configuration'],
         '-R', '^(renderer_load|windows_intent)$', '--output-on-failure'], env=env)


def build_monkey(cfg, env):
    tool = cmake()
    directory = ROOT / 'build/monkey/x86'
    run([tool, '-S', ROOT, '-B', directory, '-G', 'Visual Studio 18 2026', '-A', 'Win32'], env=env)
    run([tool, '--build', directory, '--config', cfg['configuration'], '--target',
         'MediaMonkeyOutputTests', '-j', '4'], env=env)
    output = monkey_output(cfg)
    tester, plugin = output / 'MediaMonkeyOutputTests.exe', output / 'out_mpcna.dll'
    run([tester, '--load-only', plugin])
    run([sys.executable, ROOT / 'tests/monkey_transport.py', '--tester', tester, '--plugin', plugin])
    run([sys.executable, ROOT / 'tests/windows_intent.py', '--tester', tester, '--plugin', plugin])

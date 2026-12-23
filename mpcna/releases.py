"""Build saved versions and install an explicitly selected version."""
from pathlib import Path
import shutil
import sys
from .common import (ROOT, BUILD, RELEASES, STATE, state, write_json, read_json, valid_id,
                     sha256, checked_file, utc)
from .ssh import Pi
from . import windows
from .build import build
from . import catalog


def helper_path(cfg):
    return (cfg['pi_home'] + '/.local/share/mpc-network-audio/manager/' +
            sha256(ROOT / 'mpcna/pi_host.py')[:16] + '.py')


def prepare_helper(cfg):
    pi = Pi(cfg)
    pi.call('mkdir')
    # Only this internal helper is privileged; it is not a separate user workflow.
    destination = helper_path(cfg)
    pi.upload(ROOT / 'mpcna/pi_host.py', destination)
    return destination


def baseline(cfg, selected):
    saved = state()
    baseline_id = saved.setdefault('baseline', 'baseline-' + utc())
    folder = RELEASES / baseline_id
    manifest = read_json(folder / 'manifest.json', {'release_id': baseline_id, 'baseline': True, 'components': {}})
    for target in selected:
        if target in saved['current'] or target in manifest['components']:
            continue
        if target == 'windows':
            component = windows.snapshot(folder / 'windows')
        else:
            current = Pi(cfg).call('snapshot', release_id=baseline_id)
            component = {'remote_release_id': current} if current else None
        if component:
            manifest['components'][target] = component
            saved['current'][target] = component.get('remote_release_id', baseline_id)
    write_json(folder / 'manifest.json', manifest)
    write_json(STATE, saved)


def build_version(cfg, selected):
    baseline(cfg, selected)
    manifest = build(cfg, selected)
    release_id = valid_id(manifest['release_id'])
    folder = RELEASES / release_id
    folder.mkdir(parents=True, exist_ok=False)
    for target in selected:
        component = manifest['components'][target]
        if target == 'windows':
            output = Path(component['output'])
            checked_file(output / 'NetworkAudioRenderer.ax', component['binary_sha256'])
            destination = folder / 'windows'
            destination.mkdir()
            for name in ('NetworkAudioRenderer.ax', 'RendererTests.exe'):
                shutil.copy2(output / name, destination / name)
            monkey_output = Path(component['monkey_output'])
            checked_file(monkey_output / 'out_mpcna.dll', component['monkey_sha256'])
            for name in ('out_mpcna.dll', 'MediaMonkeyOutputTests.exe'):
                shutil.copy2(monkey_output / name, destination / name)
            write_json(destination / 'settings.json', windows.deployment_settings(cfg))
            component['artifacts'] = {name: sha256(destination / name) for name in
                                      ('NetworkAudioRenderer.ax', 'RendererTests.exe', 'settings.json',
                                       'out_mpcna.dll', 'MediaMonkeyOutputTests.exe')}
        else:
            Pi(cfg).call('stage', release_id=release_id, build_id=component['build_id'],
                         binary_sha256=component['binary_sha256'], manifest=manifest,
                         unit_template=(ROOT / 'packaging/mpc-network-audio.service').read_text(encoding='utf-8'))
    write_json(folder / 'manifest.json', manifest)
    entry = catalog.register(release_id)
    suffix = '' if set(selected) == {'windows', 'pi'} else ' --target ' + selected[0]
    print(f"Saved version {entry['number']} ({'/'.join(selected)}).")
    print(f"Install: .\\mpcna.ps1 deploy {entry['number']}{suffix}")
    return entry['number']


def require_idle(cfg, selected, allow=False):
    if 'windows' in selected:
        windows.idle(include_monkey=True)
    if selected and not allow:
        Pi(cfg).call('idle')


def require_terminal(selected):
    if 'pi' in selected and not sys.stdin.isatty():
        raise RuntimeError('Pi installation needs an interactive Windows terminal for sudo. '
                           'Use build to prepare a saved version without activation.')


def load_release(release_id):
    folder = RELEASES / valid_id(release_id)
    manifest = read_json(folder / 'manifest.json')
    if not manifest or manifest['release_id'] != release_id:
        raise RuntimeError('Release is not available locally: ' + release_id)
    return folder, manifest


def activate_one(cfg, target, release_id, allow=False):
    if target == 'pi':
        Pi(cfg).sudo('activate', helper_path(cfg), release_id=release_id, allow_interruption=allow)
    else:
        folder, manifest = load_release(release_id)
        component = manifest['components']['windows']
        tester = folder / 'windows/RendererTests.exe'
        if tester.exists():
            checked_file(tester, component['artifacts']['RendererTests.exe'])
        windows.activate(folder / 'windows', component, tester if tester.exists() else None)


def recovery_targets(saved):
    return set(saved.get('pending', {}).get('desired', {}))


def transaction(cfg, desired, allow=False, unchanged=()):
    saved = state()
    affected = recovery_targets(saved)
    if not affected.issubset(desired):
        raise RuntimeError('An interrupted installation affects ' + ', '.join(sorted(affected)) +
                           '; deploy the selected version for all affected components (default: both).')
    prior = dict(saved.get('pending', {}).get('before', saved['current']))
    changing = [target for target in desired if target not in unchanged]
    if not changing:
        if saved.get('pending') or any(saved['current'].get(t) != v for t, v in desired.items()):
            checkpoint = saved.get('pending', {}).get('monkey_before')
            saved['current'].update(desired)
            saved.pop('pending', None)
            saved['history'].append({'at': utc(), 'status': 'reconciled', 'releases': desired})
            write_json(STATE, saved)
            windows.discard_plugin_snapshot(checkpoint)
        return
    required = set(changing) | affected
    require_terminal(required)
    require_idle(cfg, required, allow)
    # Write intent before touching either endpoint, so interrupted commands are visible.
    checkpoint = (saved['pending'].get('monkey_before') if saved.get('pending')
                  else windows.snapshot_plugin() if 'windows' in required else None)
    try:
        settings_before = (saved['pending'].get('windows_settings_before') if saved.get('pending')
                           else windows.settings() if 'windows' in required else None)
        saved['pending'] = {'before': prior, 'desired': desired, 'started': utc(),
                            'monkey_before': checkpoint, 'windows_settings_before': settings_before}
        write_json(STATE, saved)
    except BaseException:
        if not affected:
            windows.discard_plugin_snapshot(checkpoint)
        raise
    changed = []
    try:
        # Pi first: cancellation at its sudo prompt cannot change Windows registration.
        for target in ('pi', 'windows'):
            if target not in changing:
                continue
            require_idle(cfg, [target], allow)
            changed.append(target)
            activate_one(cfg, target, desired[target], allow)
        saved['current'].update(desired)
        saved['history'].append({'at': utc(), 'status': 'active', 'releases': desired})
        saved.pop('pending', None)
        write_json(STATE, saved)
    except BaseException as error:
        failures = []
        restoring = set(changed) | affected
        for target in ('windows', 'pi'):
            if target not in restoring:
                continue
            try:
                if target == 'pi':
                    remote = Pi(cfg).call('status')
                    if ((remote.get('deployment') or {}).get('current') == prior.get(target)
                            and not remote.get('pending') and 'service' in remote
                            and 'ActiveState=active' in remote.get('systemd', '')):
                        # Cancelled sudo, or the installer already restored itself.
                        continue
                if prior.get(target):
                    activate_one(cfg, target, prior[target], allow)
                elif target == 'windows':
                    windows.uninstall()
                else:
                    Pi(cfg).sudo('uninstall', helper_path(cfg), allow_interruption=allow)
            except BaseException as restore_error:
                failures.append(f'{target}: {restore_error}')
            if target == 'windows':
                try:
                    windows.restore_plugin(checkpoint)
                except (OSError, ValueError, RuntimeError) as restore_error:
                    failures.append(f'MediaMonkey plugin: {restore_error}')
                if settings_before is not None:
                    try:
                        windows.restore_settings(settings_before)
                    except (OSError, ValueError) as restore_error:
                        failures.append(f'Windows settings: {restore_error}')
        saved['history'].append({'at': utc(), 'status': 'failed', 'releases': desired, 'error': str(error)})
        if failures:
            saved['pending']['restoration_errors'] = failures
        else:
            for target in restoring:
                if target in prior:
                    saved['current'][target] = prior[target]
                else:
                    saved['current'].pop(target, None)
            saved.pop('pending', None)
        write_json(STATE, saved)
        if failures:
            raise RuntimeError('Activation failed; restoration incomplete. Run status and versions, then deploy '
                               'the chosen version for all affected components. ' + '; '.join(failures)) from error
        windows.discard_plugin_snapshot(checkpoint)
        raise
    windows.discard_plugin_snapshot(checkpoint)


def deploy(cfg, selected, number, allow=False):
    entry = catalog.lookup(number)
    release_id = entry['release_id']
    folder, manifest = load_release(release_id)
    if not set(selected).issubset(manifest['components']):
        available = ', '.join(manifest['components'])
        raise RuntimeError(f'Version {number} contains only {available}. Select matching --target components.')
    affected = recovery_targets(state())
    if not affected.issubset(selected):
        raise RuntimeError('Interrupted installation: include all affected components: ' + ', '.join(sorted(affected)))
    unchanged = set()
    # Validate every selected component before switching either endpoint.
    for target in selected:
        component = manifest['components'][target]
        if target == 'windows':
            for name, expected in component['artifacts'].items():
                if Path(name).name != name:
                    raise ValueError('Invalid artifact name')
                checked_file(folder / 'windows' / name, expected)
            if windows.unchanged(folder / 'windows', component):
                unchanged.add(target)
            else:
                windows.plugin_preflight(folder / 'windows', component)
        elif Pi(cfg).call('check_release', release_id=release_id)['unchanged']:
            unchanged.add(target)
    changing = [target for target in selected if target not in unchanged]
    required = set(changing) | (affected if changing else set())
    require_terminal(required)
    require_idle(cfg, required, allow)
    if 'pi' in required:
        prepare_helper(cfg)
    transaction(cfg, {target: release_id for target in selected}, allow, unchanged)
    print(f"Version {number} " + ('installed.' if changing else 'already installed; unchanged.'))

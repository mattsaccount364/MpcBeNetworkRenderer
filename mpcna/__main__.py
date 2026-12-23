"""The single user-facing command parser."""
import argparse
import json
import shutil
import subprocess
import sys
from pathlib import Path
from .common import ROOT, BUILD, RELEASES, STATE, config, targets, management_lock, state, write_json, read_json, utc
from .ssh import Pi
from . import windows
from .releases import build_version, deploy, prepare_helper, helper_path, require_idle, require_terminal
from . import catalog, timing
from .tooling import format_sources, formatter, test, verification


def parser():
    result = argparse.ArgumentParser(prog='mpcna', description='Manage MPC-BE network audio from Windows. Linux work runs on the Raspberry Pi.')
    commands = result.add_subparsers(dest='command', required=True)
    for name in ('build', 'deploy', 'uninstall'):
        command = commands.add_parser(name)
        command.add_argument('--target', choices=('windows', 'pi', 'all'), default='all')
        if name == 'deploy':
            command.add_argument('version', type=positive_version, help='saved version number from versions')
        if name != 'build':
            command.add_argument('--allow-interruption', action='store_true')
    for name in ('status', 'versions', 'doctor'):
        command = commands.add_parser(name)
        if name != 'doctor':
            command.add_argument('--verbose', action='store_true', help='include internal diagnostic identities')
    command = commands.add_parser('timing', help='Compare renderer and audio timing during recent playback starts')
    command.add_argument('--verbose', action='store_true', help='show individual events and samples')
    command = commands.add_parser('format')
    command.add_argument('--check', action='store_true')
    command = commands.add_parser('verify')
    command.add_argument('operation', choices=('start', 'stop'))
    command = commands.add_parser('test')
    command.add_argument('suite', choices=('cli', 'windows', 'pi', 'dashboard', 'integrity', 'recovery'), default='cli', nargs='?')
    command.add_argument('--skip-build', action='store_true')
    command.add_argument('--asan', action='store_true', help='run Windows intent/lifetime checks with AddressSanitizer')
    command.add_argument('--only')
    command.add_argument('--seed', type=int, default=61937)
    command.add_argument('--soak-minutes', type=int, choices=range(0, 1441), metavar='0..1440', default=0)
    command.add_argument('--production-load', action='store_true')
    command.add_argument('--digest', action='store_true')
    return result


def positive_version(text):
    try:
        value = int(text)
        if value > 0:
            return value
    except ValueError:
        pass
    raise argparse.ArgumentTypeError('choose a positive version number from: mpcna versions')


def status(cfg):
    result = {'local': state(), 'windows_renderer': windows.registration(),
              'mediamonkey_plugin': windows.monkey_status()}
    try:
        result['pi'] = Pi(cfg).call('status')
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        result['pi'] = {'unavailable': str(error)}
    return result


def print_status(cfg, verbose=False):
    data = status(cfg)
    if verbose:
        print(json.dumps(data, indent=2))
        return
    entries = catalog.read()['versions']
    labels = {entry['release_id']: 'version ' + str(entry['number']) for entry in entries}
    actual = data['windows_renderer']
    windows_label = 'not registered' if not actual else 'unlisted renderer (run versions)'
    for entry in entries:
        folder = RELEASES / entry['release_id']
        manifest = read_json(folder / 'manifest.json', {})
        component = manifest.get('components', {}).get('windows')
        if component and actual:
            candidates = [folder / 'windows/NetworkAudioRenderer.ax']
            if component.get('original_path'):
                candidates.append(Path(component['original_path']))
            if any(Path(actual).resolve() == path.resolve() for path in candidates):
                windows_label = labels[entry['release_id']]
                break
    print('Windows: ' + windows_label)
    plugin = data['mediamonkey_plugin']
    if plugin.get('installation') == 'not found':
        plugin_label = 'MediaMonkey not found'
    elif not plugin.get('sha256'):
        plugin_label = 'not installed'
    else:
        plugin_label = 'unlisted plugin'
        for entry in entries:
            manifest = read_json(RELEASES / entry['release_id'] / 'manifest.json', {})
            artifacts = manifest.get('components', {}).get('windows', {}).get('artifacts', {})
            if artifacts.get('out_mpcna.dll') == plugin['sha256']:
                plugin_label = labels[entry['release_id']]
                break
    print('MediaMonkey: ' + plugin_label)
    remote = data['pi']
    if 'unavailable' in remote:
        print('Pi: unavailable; local saved versions can still be listed')
    else:
        reported = remote.get('service', {}).get('release_id')
        recorded = (remote.get('deployment') or {}).get('current')
        print('Pi: ' + labels.get(reported or recorded, 'unlisted build (run versions)') +
              (' (recorded)' if not reported else '') + '; ' + remote.get('stream', {}).get('state', 'HTTP unavailable'))
        print('Service: ' + remote['systemd'].replace('\n', ', '))
    pending = data['local'].get('pending')
    if pending or remote.get('pending'):
        print('Interrupted installation recorded. Run versions, then deploy a chosen version for all affected components.')
        if pending:
            print('Affected: ' + ', '.join(pending['desired']))


def dispatch(args, cfg):
    selected = targets(args.target) if hasattr(args, 'target') else None
    if args.command == 'build':
        build_version(cfg, selected)
    elif args.command == 'deploy':
        deploy(cfg, selected, args.version, args.allow_interruption)
    elif args.command == 'format':
        format_sources(cfg, args.check)
    elif args.command == 'verify':
        verification(cfg, args.operation)
    elif args.command == 'test':
        test(cfg, args.suite, args)
    elif args.command == 'status':
        print_status(cfg, args.verbose)
    elif args.command == 'versions':
        catalog.display(args.verbose)
    elif args.command == 'timing':
        timing.display(cfg, args.verbose)
    elif args.command == 'doctor':
        tool, version = formatter(cfg)
        report = {'python': sys.version, 'visual_studio': str(windows.visual_studio()),
                  'cmake': str(windows.cmake()), 'formatter': str(tool), 'formatter_version': version,
                  'ssh': shutil.which('ssh'), 'scp': shutil.which('scp'), 'pi': Pi(cfg).call('doctor')}
        print(json.dumps(report, indent=2))
        if not all(report['pi']['tools'].values()) or not report['pi']['alsa_headers']:
            raise RuntimeError('Missing Pi prerequisites shown above')
    elif args.command == 'uninstall':
        require_terminal(selected)
        require_idle(cfg, selected, args.allow_interruption)
        if 'pi' in selected:
            prepare_helper(cfg)
            Pi(cfg).sudo('uninstall', helper_path(cfg), allow_interruption=args.allow_interruption)
        if 'windows' in selected:
            windows.uninstall()
        saved = state()
        for target in selected:
            if target in saved['current']:
                saved['current'].pop(target)
        saved['history'].append({'at': utc(), 'status': 'uninstalled', 'targets': selected})
        write_json(STATE, saved)
        print('Uninstalled ' + ', '.join(selected) + '; saved releases retained.')


def main():
    args = parser().parse_args()
    try:
        cfg = config()
        if args.command in ('status', 'doctor', 'timing'):
            dispatch(args, cfg)
        else:
            with management_lock():
                dispatch(args, cfg)
        return 0
    except KeyboardInterrupt:
        print('Cancelled. Use status to inspect any interrupted activation.', file=sys.stderr)
        return 130
    except (OSError, ValueError, RuntimeError, subprocess.CalledProcessError) as error:
        print('mpcna: ' + str(error), file=sys.stderr)
        return 1


if __name__ == '__main__':
    sys.exit(main())

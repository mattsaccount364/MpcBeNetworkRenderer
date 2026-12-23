"""Formatting and test entry points owned by the management CLI."""
import json
import os
from pathlib import Path
import shutil
import sys
from .common import ROOT, BUILD, read_json, write_json, run
from . import windows
from .build import pi_build
from .metadata import release_identity
from .ssh import Pi


def formatter(cfg):
    candidates = [cfg.get('clang_format'), shutil.which('clang-format')]
    try:
        candidates.append(windows.visual_studio() / 'VC/Tools/Llvm/x64/bin/clang-format.exe')
    except (OSError, RuntimeError):
        pass
    for path in candidates:
        if path and Path(path).is_file():
            version = run([path, '--version'], capture=True)
            run([path, '-style=file:' + str(ROOT / '.clang-format'), '-dump-config'], capture=True)
            return Path(path), version
    raise RuntimeError('clang-format was not found. Install the Visual Studio LLVM tools or set clang_format in mpcna.local.json.')


def format_sources(cfg, check=False):
    tool, version = formatter(cfg)
    names = run(['git', 'ls-files', '-z'], capture=True).split('\0')
    extensions = {'.c', '.cc', '.cpp', '.cxx', '.h', '.hh', '.hpp', '.hxx', '.inl'}
    files = [ROOT / name for name in names if Path(name).suffix in extensions]
    # Include newly created project sources before their first git add as well.
    for root in ('include', 'pi', 'windows', 'tests'):
        for path in (ROOT / root).rglob('*'):
            if path.suffix in extensions and path not in files:
                files.append(path)
    for offset in range(0, len(files), 32):
        run([tool, '-style=file:' + str(ROOT / '.clang-format'),
             *(['--dry-run', '--Werror'] if check else ['-i']), *files[offset:offset + 32]])
    write_json(BUILD / 'format.json', {'tool': str(tool), 'version': version,
                                     'files': len(files), 'check': check})
    print(f'{version}: {len(files)} sources ' + ('checked' if check else 'formatted'))


def test(cfg, suite, args):
    if args.asan and suite != 'windows':
        raise ValueError('--asan requires test windows')
    if suite == 'cli':
        run([sys.executable, '-m', 'unittest', 'discover', '-s', str(ROOT / 'tests'), '-p', 'test_management.py', '-v'])
    elif suite == 'windows':
        windows.build(cfg)
        if args.asan:
            windows.sanitizer_tests(cfg)
    elif suite == 'pi':
        pi_build(cfg, release_identity())
    elif suite == 'recovery':
        if not args.skip_build:
            windows.build(cfg)
            pi_build(cfg, release_identity())
        run([sys.executable, ROOT / 'tests/recovery_checks.py'])
    elif suite == 'dashboard':
        run(['node', ROOT / 'tests/dashboard_page.test.cjs', 'http://' + cfg['pi_host'] + ':48211'])
    elif suite == 'integrity':
        # The harness temporarily changes per-user registration. Refuse before builds.
        windows.idle()
        Pi(cfg).call('idle')
        if not args.skip_build:
            windows.build(cfg, integrity=True)
            pi_build(cfg, release_identity())
        command = [sys.executable, ROOT / 'tests/integrity_run.py', '--seed', str(args.seed),
                   '--soak-minutes', str(args.soak_minutes)]
        if args.only:
            command += ['--only', args.only]
        if args.production_load:
            command += ['--production-load']
        if args.digest:
            command += ['--digest']
        run(command)


def verification(cfg, operation):
    info = read_json(BUILD / 'pi-build.json')
    if operation == 'start' and not info:
        raise RuntimeError('Build the Pi component first.')
    print(json.dumps(Pi(cfg).call('verify', operation=operation,
                                 build_id=info['build_id'] if info else ''), indent=2))

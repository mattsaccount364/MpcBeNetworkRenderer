"""Installer failures tested without touching the registry, service, or HDMI."""
from pathlib import Path, PurePosixPath
from contextlib import redirect_stdout, redirect_stderr
import io
import json
import tempfile
import unittest
from unittest.mock import patch
from mpcna import common, releases, pi_host, windows, catalog, timing
from mpcna.__main__ import parser
from mpcna.ssh import Pi


class TimingTests(unittest.TestCase):
    @staticmethod
    def sample(second, **overrides):
        row = dict(event='sample', clock='renderer', state=3, age_ns=20_000_000, held=False,
                   paused=False, session=17, generation=2, connection=1, qpc_ns=second * 10**9,
                   pi_ns=second * 10**9 + 41234, reference_100ns=second * 10**7,
                   movie_100ns=second * 10**7, carrier_frames=second * 48000)
        return dict(row, **overrides)

    def test_timing_distinguishes_clock_acceleration_from_audio(self):
        rows = [dict(self.sample(0), event='run', pid=10, utc_ms=1000000000000, rate=48000,
                     encoding=4, channels=2, display='3840x2160@23.976Hz'),
                self.sample(1), self.sample(2, reference_100ns=30_000_000),
                dict(self.sample(3), event='stop', display='3840x2160@59.940Hz')]
        report = timing.summary(rows)
        self.assertIn('Renderer clock 2.000x', report)
        self.assertIn('Audio position 1.000x', report)
        self.assertIn('Carrier 1.000x', report)
        self.assertIn('23.976Hz -> 3840x2160@59.940Hz', report)
        self.assertIn('reference_100ns=30000000', timing.summary(rows, True))
        rows[2] = self.sample(2, age_ns=120_000_000, movie_100ns=19_000_000,
                              carrier_frames=91200)
        self.assertIn('Audio position 1.000x', timing.summary(rows))
        self.assertIn('Carrier 1.000x', timing.summary(rows))

    def test_timing_does_not_bridge_discontinuities(self):
        for change in (dict(paused=True), dict(held=True), dict(state=6), dict(generation=3),
                       dict(session=18), dict(connection=2), dict(clock='other'), dict(age_ns=500_000_000)):
            with self.subTest(change=change):
                self.assertFalse(list(timing.intervals([self.sample(1), self.sample(2, **change)])))
        for event in ('pause', 'flush', 'segment', 'anchor', 'reanchor', 'disconnect', 'run', 'stop'):
            rows = [self.sample(1), {'event': event}, self.sample(2), self.sample(3)]
            self.assertEqual(len(list(timing.intervals(rows))), 1)
        self.assertFalse(list(timing.intervals([self.sample(1), self.sample(6)])))

    def test_timing_cli_live_and_missing_history(self):
        self.assertTrue(parser().parse_args(['timing', '--verbose']).verbose)
        with tempfile.TemporaryDirectory() as directory, patch.object(common, 'STORE', Path(directory)), \
             patch.object(windows, 'settings', return_value={'Port': {'value': 50000}}):
            cfg = {'audio_port': 48200}
            out = io.StringIO()
            with redirect_stdout(out):
                timing.display(cfg)
            self.assertIn('No playback timing traces', out.getvalue())
            root = Path(directory) / 'diagnostics' / '50000'
            root.mkdir(parents=True)
            for i in (0, 1):
                start = dict(self.sample(0), event='run', pid=12 + i, utc_ms=1000000000000 + i,
                             encoding=11, rate=192000, channels=2)
                (root / f'timing-{i}.jsonl').write_text(json.dumps(start) + '\n{"partial":')
            (root / 'timing-2.jsonl').write_text('invalid\n')
            out = io.StringIO()
            with redirect_stdout(out):
                timing.display(cfg)
            self.assertIn('Could not read timing-2', out.getvalue())
            self.assertIn('EAC3  2 carrier channels', out.getvalue())
            self.assertLess(out.getvalue().index('PID 13'), out.getvalue().index('PID 12'))


class ManagementTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.file = self.root / 'state.json'
        self.saved = {'current': {'windows': 'old', 'pi': 'old'}, 'history': []}
        self.cfg = {'pi_user': 'matthew', 'pi_host': '192.168.1.42', 'identity': 'key'}
        common.write_json(self.file, self.saved)
        for module, name, value in ((common, 'STATE', self.file), (releases, 'STATE', self.file),
                                    (windows, 'STATE', self.file),
                                    (releases, 'RELEASES', self.root / 'releases'),
                                    (catalog, 'RELEASES', self.root / 'releases'),
                                    (catalog, 'CATALOG', self.root / 'versions.json')):
            context = patch.object(module, name, value)
            context.start()
            self.addCleanup(context.stop)
        terminal = patch('sys.stdin.isatty', return_value=True)
        terminal.start()
        self.addCleanup(terminal.stop)
        monkey = patch.object(windows, 'monkey_directory', return_value=None)
        monkey.start()
        self.addCleanup(monkey.stop)
        settings = patch.object(windows, 'settings', return_value={})
        settings.start()
        self.addCleanup(settings.stop)
        restore_settings = patch.object(windows, 'restore_settings')
        restore_settings.start()
        self.addCleanup(restore_settings.stop)

    def test_bad_release_ids(self):
        for value in ('../bad', 'a/b', '', '..', '/root', 'x;echo', 'x y'):
            with self.subTest(value=value), self.assertRaises(ValueError):
                common.valid_id(value)

    def test_hash_failure_before_registration(self):
        (self.root / 'NetworkAudioRenderer.ax').write_bytes(b'changed')
        with patch.object(windows, 'register') as register:
            with self.assertRaisesRegex(RuntimeError, 'mismatch'):
                windows.activate(self.root, {'artifacts': {'NetworkAudioRenderer.ax': '0' * 64}})
            register.assert_not_called()

    def test_busy_refusal_before_transaction(self):
        with patch.object(releases, 'require_idle', side_effect=RuntimeError('busy')):
            with self.assertRaisesRegex(RuntimeError, 'busy'):
                releases.transaction(self.cfg, {'pi': 'new'})
        self.assertEqual(common.read_json(self.file), self.saved)

    def test_windows_activation_checks_both_players_and_pi(self):
        with patch.object(windows, 'idle') as idle, patch.object(releases.Pi, 'call') as pi:
            releases.require_idle(self.cfg, ['windows'])
            idle.assert_called_once_with(include_monkey=True)
            pi.assert_called_once_with('idle')
            idle.reset_mock()
            pi.reset_mock()
            releases.require_idle(self.cfg, ['windows'], allow=True)
            idle.assert_called_once_with(include_monkey=True)
            pi.assert_not_called()

    def test_failed_install_restores_both(self):
        calls = []
        def activate(cfg, target, release_id, allow):
            calls.append((target, release_id))
            if target == 'windows' and release_id == 'new':
                raise RuntimeError('COM failed')
        with patch.object(releases, 'require_idle'), patch.object(releases, 'activate_one', side_effect=activate), \
             patch.object(releases.Pi, 'call', return_value={}):
            with self.assertRaisesRegex(RuntimeError, 'COM failed'):
                releases.transaction(self.cfg, {'windows': 'new', 'pi': 'new'})
        self.assertEqual(calls, [('pi', 'new'), ('windows', 'new'), ('windows', 'old'), ('pi', 'old')])
        self.assertEqual(common.read_json(self.file)['current'], self.saved['current'])
        self.assertNotIn('pending', common.read_json(self.file))

    def test_failed_restore_remains_visible(self):
        with patch.object(releases, 'require_idle'), patch.object(releases, 'activate_one', side_effect=RuntimeError('offline')), \
             patch.object(releases.Pi, 'call', return_value={}):
            with self.assertRaisesRegex(RuntimeError, 'restoration incomplete'):
                releases.transaction(self.cfg, {'pi': 'new'})
        self.assertIn('restoration_errors', common.read_json(self.file)['pending'])

    def test_success_records_selected_versions(self):
        with patch.object(releases, 'require_idle'), patch.object(releases, 'activate_one'):
            releases.transaction(self.cfg, {'pi': 'new', 'windows': 'new'})
        saved = common.read_json(self.file)
        self.assertNotIn('previous', saved)
        self.assertEqual(saved['current'], {'pi': 'new', 'windows': 'new'})
        self.assertNotIn('pending', saved)

    def test_pending_requires_all_affected_components(self):
        pending = {'before': self.saved['current'], 'desired': {'windows': 'new', 'pi': 'new'}}
        common.write_json(self.file, dict(self.saved, pending=pending))
        with patch.object(releases, 'activate_one') as activate:
            with self.assertRaisesRegex(RuntimeError, 'all affected'):
                releases.transaction(self.cfg, {'pi': 'chosen'})
            activate.assert_not_called()
        self.assertEqual(common.read_json(self.file)['pending'], pending)

    def test_explicit_selection_completes_interrupted_install(self):
        pending = {'before': self.saved['current'], 'desired': {'windows': 'new', 'pi': 'new'}}
        common.write_json(self.file, dict(self.saved, pending=pending))
        with patch.object(releases, 'require_idle'), patch.object(releases, 'activate_one') as activate:
            releases.transaction(self.cfg, {'windows': 'chosen', 'pi': 'chosen'})
        self.assertEqual([c.args[1:3] for c in activate.call_args_list], [('pi', 'chosen'), ('windows', 'chosen')])
        saved = common.read_json(self.file)
        self.assertEqual(saved['current'], {'pi': 'chosen', 'windows': 'chosen'})
        self.assertNotIn('pending', saved)

    def test_failed_recovery_restores_even_previously_changed_endpoint(self):
        common.write_json(self.file, dict(self.saved, pending={
            'before': self.saved['current'], 'desired': {'windows': 'new', 'pi': 'new'}}))
        calls = []
        def activate(cfg, target, identity, allow):
            calls.append((target, identity))
            if identity == 'chosen':
                raise RuntimeError('new install failed')
        with patch.object(releases, 'require_idle'), patch.object(releases, 'activate_one', side_effect=activate), \
             patch.object(releases.Pi, 'call', return_value={'deployment': {'current': 'chosen'}}):
            with self.assertRaisesRegex(RuntimeError, 'new install failed'):
                releases.transaction(self.cfg, {'windows': 'chosen', 'pi': 'chosen'}, unchanged={'pi'})
        self.assertEqual(calls, [('windows', 'chosen'), ('windows', 'old'), ('pi', 'old')])
        self.assertNotIn('pending', common.read_json(self.file))

    def test_failed_recovery_preserves_original_restoration_checkpoint(self):
        original = {'windows': 'old', 'pi': 'old'}
        common.write_json(self.file, {'current': {'windows': 'partial', 'pi': 'partial'}, 'history': [],
                          'pending': {'before': original, 'desired': {'windows': 'partial', 'pi': 'partial'}}})
        with patch.object(releases, 'require_idle'), \
             patch.object(releases, 'activate_one', side_effect=RuntimeError('offline')), \
             patch.object(releases.Pi, 'call', return_value={}):
            with self.assertRaisesRegex(RuntimeError, 'restoration incomplete'):
                releases.transaction(self.cfg, {'windows': 'chosen', 'pi': 'chosen'})
        self.assertEqual(common.read_json(self.file)['pending']['before'], original)

    def test_sudo_is_direct_terminal(self):
        pi = Pi({'pi_user': 'matthew', 'pi_host': '192.168.1.42', 'identity': 'key'})
        with patch('sys.stdin.isatty', return_value=False), patch('mpcna.ssh.run') as run:
            with self.assertRaisesRegex(RuntimeError, 'interactive terminal'):
                pi.sudo('activate', '/home/matthew/manager.py', release_id='new')
            run.assert_not_called()
        with patch('sys.stdin.isatty', return_value=True), patch('mpcna.ssh.run') as run:
            pi.sudo('activate', '/home/matthew/manager.py', release_id='new')
            args, kwargs = run.call_args
            self.assertIn('-tt', args[0])
            self.assertIn('sudo -- python3', args[0][-1])
            self.assertNotIn('input', kwargs)

    def pi_release(self, release_id):
        folder = self.root / 'releases' / release_id
        folder.mkdir(parents=True)
        (folder / 'mpc-network-audio').write_bytes(b'binary')
        (folder / pi_host.SERVICE).write_text('[Service]\nExecStart=/saved/binary\n')
        common.write_json(folder / 'dropins.json', {'limits.conf': '[Service]\nLimitRTPRIO=40\n'})
        common.write_json(folder / 'manifest.json', {'release_id': release_id,
                          'artifacts': {name: common.sha256(folder / name) for name in
                                        ('mpc-network-audio', pi_host.SERVICE, 'dropins.json')}})
        return folder

    def test_noninteractive_activation_leaves_no_intent(self):
        with patch('sys.stdin.isatty', return_value=False):
            with self.assertRaisesRegex(RuntimeError, 'interactive Windows terminal'):
                releases.transaction(self.cfg, {'pi': 'new'})
        self.assertEqual(common.read_json(self.file), self.saved)

    def test_sudo_cancellation_does_not_retry_unchanged_service(self):
        remote = {'deployment': {'current': 'old'}, 'pending': None, 'service': {}, 'systemd': 'ActiveState=active'}
        with patch.object(releases, 'require_idle'), \
             patch.object(releases, 'activate_one', side_effect=RuntimeError('sudo cancelled')) as activate, \
             patch.object(releases.Pi, 'call', return_value=remote):
            with self.assertRaisesRegex(RuntimeError, 'sudo cancelled'):
                releases.transaction(self.cfg, {'pi': 'new'})
        self.assertEqual(activate.call_count, 1)
        self.assertNotIn('pending', common.read_json(self.file))

    def test_pi_hash_before_switch(self):
        folder = self.pi_release('new')
        (folder / 'mpc-network-audio').write_bytes(b'corrupt')
        with self.assertRaisesRegex(RuntimeError, 'hash mismatch'):
            pi_host.switch_files(self.root, folder, self.root / pi_host.SERVICE)
        self.assertFalse((self.root / 'current').exists())

    def test_pi_staging_uses_packaged_memlock_budget(self):
        old = self.pi_release('old')
        overrides = {'limits.conf': '[Service]\nLimitRTPRIO=40\nLimitMEMLOCK=256M\n',
                     'other.conf': '[Service]\nEnvironment=EXAMPLE=1\n'}
        common.write_json(old / 'dropins.json', overrides)
        manifest = common.read_json(old / 'manifest.json')
        manifest['artifacts']['dropins.json'] = common.sha256(old / 'dropins.json')
        common.write_json(old / 'manifest.json', manifest)
        common.write_json(self.root / 'deployment.json', {'current': 'old'})
        home = self.root / 'home'
        build_id = 'a' * 16
        build = home / 'build/mpc-network-audio' / build_id
        build.mkdir(parents=True)
        binary = build / 'mpc-network-audio'
        binary.write_bytes(b'new binary')
        source = home / 'src/mpc-network-audio' / build_id / 'mpcna'
        source.mkdir(parents=True)
        (source / 'pi_host.py').write_text('# saved manager\n')
        params = {'release_id': 'new', 'build_id': build_id, 'pi_user': 'matthew',
                  'audio_port': 48200, 'http_port': 80, 'hdmi_dtshd_capable': True,
                  'denon_host': '192.168.1.9', 'denon_port': 8080, 'denon_subwoofers': 2,
                  'binary_sha256': common.sha256(binary),
                  'manifest': {'release_id': 'new'},
                  'unit_template': (common.ROOT / 'packaging/mpc-network-audio.service').read_text()}
        unit_text = pi_host.unit_text
        remote_base = PurePosixPath('/home/matthew/.local/share/mpc-network-audio')
        with patch.object(pi_host, 'paths', return_value=(home, self.root)), \
             patch.object(pi_host, 'unit_text', side_effect=lambda p, _: unit_text(p, remote_base)), \
             patch.object(pi_host, 'command') as command:
            pi_host.main('stage', params)
        new = self.root / 'releases/new'
        staged = common.read_json(new / 'dropins.json')
        self.assertEqual(staged['limits.conf'], '[Service]\nLimitRTPRIO=40\n')
        self.assertEqual(staged['other.conf'], overrides['other.conf'])
        self.assertIn('LimitMEMLOCK=1G\n', (new / pi_host.SERVICE).read_text())
        self.assertIn('--hdmi-dtshd-capable', (new / pi_host.SERVICE).read_text())
        self.assertIn('--denon-host 192.168.1.9 --denon-port 8080 --denon-subwoofers 2',
                      (new / pi_host.SERVICE).read_text())
        command.assert_called_once()
        self.assertEqual(command.call_args.args[:2], ('systemd-analyze', 'verify'))
        self.assertEqual(common.read_json(old / 'dropins.json'), overrides)
        self.assertEqual(pi_host.verify_files(old), manifest)
        pi_host.verify_files(new)

    def test_dtshd_capability_configuration(self):
        params = dict(common.read_json(common.ROOT / 'mpcna.json'),
                      unit_template=(common.ROOT / 'packaging/mpc-network-audio.service').read_text())
        base = PurePosixPath('/home/matthew/.local/share/mpc-network-audio')
        params['hdmi_dtshd_capable'] = False
        self.assertNotIn('--hdmi-dtshd-capable', pi_host.unit_text(params, base))
        for invalid in ('true', 1, None):
            with patch.object(common, 'read_json', side_effect=[dict(params, hdmi_dtshd_capable=invalid), {}]):
                with self.assertRaisesRegex(ValueError, 'hdmi_dtshd_capable'):
                    common.config()

    def test_denon_configuration(self):
        params = common.read_json(common.ROOT / 'mpcna.json')
        for key, invalid in [('denon_host','receiver.local'),('denon_host','239.0.0.1'),
                             ('denon_host','0.0.0.0'),('denon_host',None),('denon_port',0),
                             ('denon_port',True),('denon_port',65536),('denon_subwoofers',5),
                             ('denon_subwoofers',True),('denon_subwoofers',-1)]:
            with patch.object(common,'read_json',side_effect=[dict(params,**{key:invalid}),{}]):
                with self.assertRaisesRegex(ValueError,key): common.config()
        params.update(denon_host='', unit_template=(common.ROOT / 'packaging/mpc-network-audio.service').read_text())
        self.assertNotIn('--denon-', pi_host.unit_text(params,PurePosixPath('/home/matthew/mpcna')))

    @unittest.skipIf(__import__('os').name == 'nt', 'Runs natively on Pi')
    def test_pi_files_switch(self):
        folder = self.pi_release('new')
        unit = self.root / pi_host.SERVICE
        pi_host.switch_files(self.root, folder, unit)
        self.assertEqual((self.root / 'current').resolve(), folder.resolve())
        self.assertEqual(unit.read_text(), (folder / pi_host.SERVICE).read_text())
        self.assertIn('40', (unit.with_name(unit.name + '.d') / 'limits.conf').read_text())
        common.write_json(self.root / 'deployment.json', {'current': 'new', 'history': []})
        with patch.object(pi_host.os, 'geteuid', return_value=0), \
             patch.object(pi_host, 'idle'), patch.object(pi_host, 'command') as command, \
             patch.object(pi_host, 'statistics', return_value={'service': {'release_id': 'new'}}):
            self.assertTrue(pi_host.activate({'release_id': 'new'}, self.root)['unchanged'])
            command.assert_not_called()

    @unittest.skipIf(__import__('os').name == 'nt', 'Runs natively on Pi')
    def test_pi_restore_keeps_saved_memlock_override(self):
        old = self.pi_release('old')
        new = self.pi_release('new')
        for folder, text in ((old, '[Service]\nLimitMEMLOCK=256M\n'), (new, '[Service]\n')):
            common.write_json(folder / 'dropins.json', {'limits.conf': text})
            manifest = common.read_json(folder / 'manifest.json')
            manifest['artifacts']['dropins.json'] = common.sha256(folder / 'dropins.json')
            common.write_json(folder / 'manifest.json', manifest)
        unit = self.root / pi_host.SERVICE
        pi_host.switch_files(self.root, new, unit)
        restored = unit.with_name(unit.name + '.d') / 'limits.conf'
        self.assertNotIn('LimitMEMLOCK', restored.read_text())
        pi_host.switch_files(self.root, old, unit)
        self.assertEqual(restored.read_text(), '[Service]\nLimitMEMLOCK=256M\n')
        self.assertEqual((self.root / 'current').resolve(), old.resolve())

    def test_windows_skip_requires_matching_registration_and_settings(self):
        folder = self.root / 'win'
        folder.mkdir()
        common.write_json(folder / 'settings.json', {})
        with patch.object(windows, 'registration', return_value=str(folder / 'NetworkAudioRenderer.ax')), \
             patch.object(windows, 'settings', return_value={}), \
             patch.object(windows, 'monkey_directory', return_value=None):
            self.assertTrue(windows.unchanged(folder, {}))
        with patch.object(windows, 'registration', return_value=str(folder / 'NetworkAudioRenderer.ax')), \
             patch.object(windows, 'settings', return_value={'Port': {'value': 1, 'kind': 4}}):
            self.assertFalse(windows.unchanged(folder, {}))

    def test_plugin_install_and_restore_absence(self):
        release, plugins = self.root / 'release', self.root / 'plugins'
        release.mkdir()
        plugins.mkdir()
        (release / 'out_mpcna.dll').write_bytes(b'new plugin')
        (release / 'MediaMonkeyOutputTests.exe').write_bytes(b'tester')
        artifacts = {name: common.sha256(release / name)
                     for name in ('out_mpcna.dll', 'MediaMonkeyOutputTests.exe')}
        artifact = {'artifacts': artifacts}
        with patch.object(windows, 'monkey_directory', return_value=plugins), \
             patch.object(windows, 'known_monkey_hashes', return_value={artifacts['out_mpcna.dll']}), \
             patch.object(windows, 'writable_directory'), patch.object(windows, 'run') as run:
            target = windows.plugin_preflight(release, artifact)
            windows.install_plugin(release, artifact, target)
            self.assertEqual(target.read_bytes(), b'new plugin')
            run.assert_called_once_with([release / 'MediaMonkeyOutputTests.exe', '--load-only', target])
            old = {'artifacts': {}}
            target = windows.plugin_preflight(release, old)
            windows.install_plugin(release, old, target)
            self.assertFalse(target.exists())

    def test_unmanaged_plugin_is_never_replaced_or_removed(self):
        plugins = self.root / 'plugins'
        plugins.mkdir()
        target = plugins / 'out_mpcna.dll'
        target.write_bytes(b'unmanaged')
        with patch.object(windows, 'monkey_directory', return_value=plugins), \
             patch.object(windows, 'known_monkey_hashes', return_value=set()), \
             patch.object(windows, 'writable_directory'):
            with self.assertRaisesRegex(RuntimeError, 'unmanaged'):
                windows.plugin_preflight(self.root, {'artifacts': {}})
        self.assertEqual(target.read_bytes(), b'unmanaged')

    def test_malformed_plugin_manifest_is_rejected(self):
        for artifacts in ({'out_mpcna.dll': '0' * 64},
                          {'MediaMonkeyOutputTests.exe': '0' * 64},
                          {'out_mpcna.dll': 'invalid', 'MediaMonkeyOutputTests.exe': '0' * 64}):
            with self.subTest(artifacts=artifacts), self.assertRaises(ValueError):
                windows.plugin_preflight(self.root, {'artifacts': artifacts})

    def test_plugin_restoration_uses_exact_prechange_file(self):
        plugins = self.root / 'plugins'
        plugins.mkdir()
        target = plugins / 'out_mpcna.dll'
        target.write_bytes(b'original')
        original = common.sha256(target)
        with patch.object(windows, 'monkey_directory', return_value=plugins), \
             patch.object(windows, 'known_monkey_hashes', return_value={original}):
            snapshot = windows.snapshot_plugin()
            target.unlink()
            windows.restore_plugin(snapshot)
            self.assertEqual(target.read_bytes(), b'original')
            windows.discard_plugin_snapshot(snapshot)
            self.assertFalse(Path(snapshot['checkpoint']).exists())

    def test_failed_install_restores_actual_plugin_not_recorded_version(self):
        plugins = self.root / 'plugins'
        plugins.mkdir()
        target = plugins / 'out_mpcna.dll'
        target.write_bytes(b'actual before')
        hashes = set()
        for value in (b'actual before', b'new', b'recorded prior'):
            target.write_bytes(value)
            hashes.add(common.sha256(target))
        target.write_bytes(b'actual before')

        def activate(cfg, endpoint, identity, allow):
            target.write_bytes(b'new' if identity == 'new' else b'recorded prior')
            if identity == 'new':
                raise RuntimeError('plugin check failed')

        with patch.object(windows, 'monkey_directory', return_value=plugins), \
             patch.object(windows, 'known_monkey_hashes', return_value=hashes), \
             patch.object(windows, 'settings', return_value={'Port': {'value': 1234, 'kind': 4}}), \
             patch.object(windows, 'restore_settings') as restore_settings, \
             patch.object(releases, 'require_idle'), \
             patch.object(releases, 'activate_one', side_effect=activate):
            with self.assertRaisesRegex(RuntimeError, 'plugin check failed'):
                releases.transaction(self.cfg, {'windows': 'new'})
        self.assertEqual(target.read_bytes(), b'actual before')
        restore_settings.assert_called_once_with({'Port': {'value': 1234, 'kind': 4}})
        self.assertFalse(list(self.root.glob('monkey-before-*.dll')))

    def test_pi_health_failure_restores_old(self):
        self.pi_release('old')
        self.pi_release('new')
        common.write_json(self.root / 'deployment.json', {'current': 'old', 'previous': None, 'history': []})
        switches = []
        with patch.object(pi_host.os, 'geteuid', return_value=0, create=True), \
             patch.object(pi_host, 'idle'), patch.object(pi_host, 'command'), \
             patch.object(pi_host, 'switch_files', side_effect=lambda base, folder, unit: switches.append(folder.name)), \
             patch.object(pi_host, 'statistics', side_effect=[OSError('offline'), {'service': {'release_id': 'old'}}]), \
             patch.object(pi_host.time, 'monotonic', side_effect=[0, 31, 40]):
            with self.assertRaisesRegex(RuntimeError, '30-second health'):
                pi_host.activate({'release_id': 'new'}, self.root)
        self.assertEqual(switches, ['new', 'old'])
        self.assertEqual(common.read_json(self.root / 'deployment.json')['current'], 'old')

    def test_production_load_opt_in(self):
        self.assertFalse(parser().parse_args(['test', 'integrity']).production_load)

    def saved_version(self, identity, day=1, components=('windows', 'pi'), baseline=False):
        folder = self.root / 'releases' / identity
        folder.mkdir(parents=True)
        manifest = {'release_id': identity, 'created_utc': f'202601{day:02d}T120000000000Z',
                    'version': '0.1.0', 'baseline': baseline, 'components': {}}
        for target in components:
            if target == 'windows':
                output = folder / target
                output.mkdir()
                (output / 'NetworkAudioRenderer.ax').write_bytes(identity.encode())
                common.write_json(output / 'settings.json', {})
                manifest['components'][target] = {'artifacts': {
                    name: common.sha256(output / name) for name in ('NetworkAudioRenderer.ax', 'settings.json')}}
            else:
                manifest['components'][target] = {'binary_sha256': 'placeholder'}
        common.write_json(folder / 'manifest.json', manifest)
        return folder, manifest

    def test_numbers_never_change_or_get_reused(self):
        first, _ = self.saved_version('first')
        self.saved_version('second', 2)
        initial = {v['release_id']: v['number'] for v in catalog.discover()['versions']}
        self.assertEqual(initial, {'first': 1, 'second': 2})
        (first / 'manifest.json').unlink()
        self.saved_version('third', 3)
        current = {v['release_id']: v['number'] for v in catalog.discover()['versions']}
        self.assertEqual(current, {'first': 1, 'second': 2, 'third': 3})
        self.assertEqual(catalog.lookup(1)['release_id'], 'first')

    def test_versions_offline_sorted_and_baseline_identified(self):
        self.saved_version('first', 1)
        self.saved_version('original', 3, baseline=True)
        self.saved_version('last', 4)
        stream = io.StringIO()
        with patch.object(releases.Pi, 'call', side_effect=AssertionError('must not connect')), redirect_stdout(stream):
            catalog.display()
        rows = stream.getvalue().splitlines()
        self.assertEqual([row.split()[0] for row in rows[1:]], ['3', '2', '1'])
        self.assertIn('original working baseline', rows[-1])
        self.assertNotIn('last', stream.getvalue())  # long identities are diagnostic only

    def test_unknown_number_fails_before_network_or_build(self):
        self.saved_version('first')
        with patch.object(releases, 'build') as build, patch.object(releases.Pi, 'call') as remote:
            with self.assertRaisesRegex(RuntimeError, 'Unknown version'):
                releases.deploy(self.cfg, ['windows', 'pi'], 99)
            build.assert_not_called()
            remote.assert_not_called()

    def test_incomplete_targets_rejected_before_network(self):
        self.saved_version('only-windows', components=('windows',))
        with patch.object(releases.Pi, 'call') as remote:
            with self.assertRaisesRegex(RuntimeError, 'contains only windows'):
                releases.deploy(self.cfg, ['windows', 'pi'], 1)
            remote.assert_not_called()

    def test_corrupted_saved_version_does_not_activate(self):
        folder, _ = self.saved_version('first')
        (folder / 'windows/NetworkAudioRenderer.ax').write_bytes(b'broken')
        with patch.object(releases, 'activate_one') as activate, patch.object(releases.Pi, 'call') as remote:
            with self.assertRaisesRegex(RuntimeError, 'SHA-256 mismatch'):
                releases.deploy(self.cfg, ['windows', 'pi'], 1)
            activate.assert_not_called()
            remote.assert_not_called()

    def test_repeated_deployment_keeps_selection_without_sudo_or_restart(self):
        self.saved_version('old')
        before = self.file.read_bytes()
        with patch.object(windows, 'unchanged', return_value=True), \
             patch.object(releases.Pi, 'call', return_value={'unchanged': True}), \
             patch.object(releases, 'activate_one') as activate, \
             patch.object(releases, 'prepare_helper') as helper, \
             patch.object(releases, 'build') as build, patch('sys.stdin.isatty', return_value=False):
            releases.deploy(self.cfg, ['windows', 'pi'], 1)
            releases.deploy(self.cfg, ['windows', 'pi'], 1)
            activate.assert_not_called()
            helper.assert_not_called()
            build.assert_not_called()
        self.assertEqual(self.file.read_bytes(), before)

    def test_deploy_uses_explicit_number_not_previous_or_list_position(self):
        for day, identity in enumerate(('one', 'two', 'three'), 1):
            self.saved_version(identity, day)
        with patch.object(releases, 'require_idle'), patch.object(releases, 'prepare_helper'), \
             patch.object(releases.Pi, 'call', return_value={'unchanged': False}), \
             patch.object(windows, 'unchanged', return_value=False), \
             patch.object(windows, 'plugin_preflight'), \
             patch.object(releases, 'activate_one') as activate, \
             patch.object(releases, 'build', side_effect=AssertionError('must not build')):
            for number in (3, 1, 2):
                releases.deploy(self.cfg, ['windows', 'pi'], number)
        self.assertEqual([c.args[2] for c in activate.call_args_list], ['three', 'three', 'one', 'one', 'two', 'two'])
        self.assertEqual(common.read_json(self.file)['current'], {'windows': 'two', 'pi': 'two'})

    def test_build_publishes_number_and_prints_install_command(self):
        output = self.root / 'output'
        output.mkdir()
        (output / 'NetworkAudioRenderer.ax').write_bytes(b'built')
        (output / 'RendererTests.exe').write_bytes(b'tester')
        (output / 'out_mpcna.dll').write_bytes(b'plugin')
        (output / 'MediaMonkeyOutputTests.exe').write_bytes(b'plugin tester')
        manifest = {'release_id': 'built', 'version': '0.1.0', 'created_utc': '20260101T120000000000Z',
                    'components': {'windows': {'output': str(output),
                                   'binary_sha256': common.sha256(output / 'NetworkAudioRenderer.ax'),
                                   'monkey_output': str(output),
                                   'monkey_sha256': common.sha256(output / 'out_mpcna.dll')}}}
        stream = io.StringIO()
        with patch.object(releases, 'baseline'), patch.object(releases, 'build', return_value=manifest), \
             patch.object(windows, 'deployment_settings', return_value={}), \
             patch.object(releases, 'activate_one') as activate, redirect_stdout(stream):
            self.assertEqual(releases.build_version(self.cfg, ['windows']), 1)
            activate.assert_not_called()
        self.assertIn('.\\mpcna.ps1 deploy 1 --target windows', stream.getvalue())
        self.assertEqual(catalog.lookup(1)['release_id'], 'built')

    def test_failed_build_does_not_publish_version(self):
        with patch.object(releases, 'baseline'), patch.object(releases, 'build', side_effect=RuntimeError('compiler failed')):
            with self.assertRaisesRegex(RuntimeError, 'compiler failed'):
                releases.build_version(self.cfg, ['windows'])
        self.assertEqual(catalog.discover()['versions'], [])

    def test_cli_requires_number_and_has_no_old_commands(self):
        for arguments in (['deploy'], ['deploy', 'latest'], ['deploy', '0'], ['rollback'],
                          ['releases'], ['deploy', '--stage-only'], ['deploy', '--staged']):
            with self.subTest(arguments=arguments), redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                parser().parse_args(arguments)
        self.assertEqual(parser().parse_args(['deploy', '7']).version, 7)

    @unittest.skipUnless(__import__('os').name == 'nt', 'Windows registry guard')
    def test_private_player_rechecks_before_registry_override(self):
        import sys
        sys.path.insert(0, str(common.ROOT / 'tests'))
        import mpc_control
        with patch.object(mpc_control.subprocess, 'check_output', return_value='"mpc-be64.exe"'), \
             patch.object(mpc_control, 'restore') as restore:
            with self.assertRaisesRegex(RuntimeError, 'refusing temporary'):
                with mpc_control.private_player(self.root / 'player', 'unused.ax', 'host', 48216):
                    self.fail('Busy-player guard did not run')
            restore.assert_not_called()


if __name__ == '__main__':
    unittest.main()

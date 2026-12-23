"""Local Windows and native Raspberry Pi builds. No Linux emulation."""
import io
import json
import tarfile
import sys
from .common import ROOT, BUILD, write_json, sha256, run
from .metadata import source_files, release_identity, source_hash
from .ssh import Pi
from . import windows


def pi_build(cfg, identity):
    if source_hash() != identity['source_sha256']:
        raise RuntimeError('Source changed after release identity was created; build again.')
    build_id = identity['source_sha256'][:16]
    archive = BUILD / 'sources' / (build_id + '.tar.gz')
    archive.parent.mkdir(parents=True, exist_ok=True)
    with tarfile.open(archive, 'w:gz') as package:
        for path in source_files():
            package.add(path, arcname=path.relative_to(ROOT).as_posix(), recursive=False)
        content = json.dumps(identity).encode()
        info = tarfile.TarInfo('build-identity.json')
        info.size = len(content)
        package.addfile(info, io.BytesIO(content))
    pi = Pi(cfg)
    pi.call('mkdir')
    pi.upload(archive, cfg['pi_home'] + '/src/mpc-network-audio/' + build_id + '.tar.gz')
    result = pi.call('build', build_id=build_id, archive_sha256=sha256(archive))
    result.update(build_id=build_id, archive_sha256=sha256(archive))
    write_json(BUILD / 'pi-build.json', dict(config=cfg, identity=identity, **result))
    return result


def build(cfg, selected, identity=None):
    identity = identity or release_identity()
    result = dict(identity, components={})
    if 'windows' in selected:
        output = windows.build(cfg, identity)
        result['components']['windows'] = {
            'output': str(output), 'tests': 'passed',
            'visual_studio': str(windows.visual_studio()),
            'binary_sha256': sha256(output / 'NetworkAudioRenderer.ax'),
            'monkey_output': str(windows.monkey_output(cfg)),
            'monkey_sha256': sha256(windows.monkey_output(cfg) / 'out_mpcna.dll')}
    if 'pi' in selected:
        result['components']['pi'] = pi_build(cfg, identity)
    if set(selected) == {'windows', 'pi'}:
        run([sys.executable, ROOT / 'tests/recovery_checks.py'])
    if source_hash() != identity['source_sha256']:
        raise RuntimeError('Source changed during the build; no release was staged. Build again.')
    write_json(BUILD / 'last-build.json', result)
    return result

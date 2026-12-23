"""Permanent short numbers for immutable saved artifacts. No Pi connection needed."""
from datetime import datetime, timezone
import re
from .common import CATALOG, RELEASES, read_json, write_json, valid_id, state


def read():
    value = read_json(CATALOG, {'next_number': 1, 'versions': []})
    numbers = [v['number'] for v in value['versions']]
    identities = [v['release_id'] for v in value['versions']]
    if (any(type(n) is not int or n < 1 for n in numbers) or len(set(numbers)) != len(numbers)
            or len(set(identities)) != len(identities)
            or type(value['next_number']) is not int or value['next_number'] <= max(numbers, default=0)):
        raise ValueError('Invalid version catalog: ' + str(CATALOG))
    for identity in identities:
        valid_id(identity)
    return value


def created(manifest, file):
    value = manifest.get('created_utc')
    if not value:
        match = re.search(r'\d{8}T\d{6}\d{6}Z', manifest['release_id'])
        value = match[0] if match else datetime.fromtimestamp(
            file.stat().st_mtime, timezone.utc).strftime('%Y%m%dT%H%M%S%fZ')
    datetime.strptime(value, '%Y%m%dT%H%M%S%fZ')
    return value


def discover():
    """Register complete existing manifests once; never renumber removed versions."""
    value = read()
    known = {v['release_id'] for v in value['versions']}
    additions = []
    for file in RELEASES.glob('*/manifest.json'):
        manifest = read_json(file)
        identity = valid_id(manifest['release_id'])
        if identity != file.parent.name:
            raise ValueError('Manifest identity does not match its directory: ' + str(file))
        if identity in known or not manifest['components']:
            continue
        additions.append({'release_id': identity, 'created_utc': created(manifest, file),
                          'product_version': manifest.get('version'),
                          'baseline': bool(manifest.get('baseline')),
                          'components': sorted(manifest['components'])})
    for entry in sorted(additions, key=lambda v: (not v['baseline'], v['created_utc'], v['release_id'])):
        entry['number'] = value['next_number']
        value['next_number'] += 1
        value['versions'].append(entry)
    if additions:
        write_json(CATALOG, value)
    return value


def lookup(number):
    if type(number) is not int or number < 1:
        raise ValueError('Choose a positive version number from: .\\mpcna.ps1 versions')
    for entry in discover()['versions']:
        if entry['number'] == number:
            return entry
    raise RuntimeError(f'Unknown version {number}. Run .\\mpcna.ps1 versions.')


def register(identity):
    return next(v for v in discover()['versions'] if v['release_id'] == identity)


def display(verbose=False):
    versions = sorted(discover()['versions'],
                      key=lambda v: (not v['baseline'], v['created_utc'], v['number']), reverse=True)
    saved = state()
    print('Version  Created (UTC)         Product   Components   Installed (recorded) / notes')
    for entry in versions:
        identity = entry['release_id']
        installed = [name for name, selected in saved['current'].items() if selected == identity]
        notes = installed + (['original working baseline'] if entry['baseline'] else [])
        folder = RELEASES / identity
        manifest = read_json(folder / 'manifest.json')
        if manifest is None:
            notes.append('artifacts missing')
        else:
            for target, component in manifest['components'].items():
                if target == 'windows' and any(not (folder / target / name).is_file()
                                              for name in component.get('artifacts', {})):
                    notes.append('Windows artifacts missing')
        timestamp = datetime.strptime(entry['created_utc'], '%Y%m%dT%H%M%S%fZ').strftime('%Y-%m-%d %H:%M:%S')
        components = '/'.join('Win' if t == 'windows' else 'Pi' for t in entry['components'])
        print(f"{entry['number']:<8} {timestamp}   {entry['product_version'] or '-':<9} {components:<12} {', '.join(notes) or '-'}")
        if verbose:
            print('         Identity: ' + identity)
            if manifest:
                print('         Source:   ' + str(manifest.get('source_sha256', 'unknown')))
    if not versions:
        print('No saved versions. Run .\\mpcna.ps1 build.')
    if saved.get('pending'):
        print('Interrupted installation recorded. Inspect status, then deploy the chosen version for all affected components.')

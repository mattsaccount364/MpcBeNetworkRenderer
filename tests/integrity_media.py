"""Verify the five generated WAVs and download the two local-only clips as needed."""
import array
import hashlib
import html.parser
import json
from pathlib import Path
import struct
import urllib.parse
import urllib.request

ROOT = Path(__file__).resolve().parent.parent
MEDIA = ROOT / 'tests/media'
CACHE = ROOT / 'build/integrity/media'
PINS = json.loads((ROOT / 'tests/integrity_media.json').read_text())
PCM_PARAMETERS = {
    'pcm16': (1, 8, 48000, 16),
    'pcm24': (2, 6, 48000, 16),
    'pcm32': (3, 8, 192000, 16),
    'float': (4, 8, 48000, 16),
    'pcm32-load': (3, 8, 192000, 60),
}
SOURCES = {
    'truehd': ('helicopter.m2ts', 'https://drive.usercontent.google.com/download?'
               'id=0BwxFVkl63-lENElIcC1xTnF2Yk0&export=download&resourcekey=0-1_ByUhiruAwxfSNqW4ryAQ'),
    'dtshd': ('bond-dtshdma.m2ts', 'https://samples.ffmpeg.org/A-codecs/DTS/bond_sample_dtshdma.m2ts'),
}


class DownloadForm(html.parser.HTMLParser):
    def __init__(self):
        super().__init__()
        self.action = None
        self.fields = {}

    def handle_starttag(self, tag, attributes):
        a = dict(attributes)
        if tag == 'form' and a.get('id') == 'download-form':
            self.action = a.get('action')
        if tag == 'input' and a.get('type') == 'hidden' and a.get('name'):
            self.fields[a['name']] = a.get('value', '')


def sha256(path):
    with Path(path).open('rb') as file:
        return hashlib.file_digest(file, 'sha256').hexdigest()


def verify_fixture(name, path):
    path = Path(path)
    with path.open('rb') as file:
        if file.read(128).startswith(b'version https://git-lfs.github.com/spec/v1'):
            if name in SOURCES:
                raise RuntimeError(f'{path.name}: move the stale LFS pointer aside and rerun to download the clip')
            raise RuntimeError(f'{path.name}: Git LFS content is missing; run git lfs pull')
    pin = PINS[name]
    if path.stat().st_size != pin['bytes']:
        raise RuntimeError(f'{path.name}: size differs from the pinned fixture')
    digest = sha256(path)
    if digest != pin['sha256']:
        raise RuntimeError(f'{path.name}: SHA-256 differs from the pinned fixture')
    return digest


def pcm_file(name, encoding, channels, rate, seconds):
    if PCM_PARAMETERS.get(name) != (encoding, channels, rate, seconds):
        raise ValueError(f'{name}: parameters differ from the pinned PCM fixture')
    MEDIA.mkdir(parents=True, exist_ok=True)
    path = MEDIA / PINS[name]['file']
    if not path.exists():
        temporary = path.with_suffix(path.suffix + '.partial')
        try:
            _write_pcm(temporary, encoding, channels, rate, seconds)
            verify_fixture(name, temporary)
            temporary.replace(path)
        finally:
            temporary.unlink(missing_ok=True)
    verify_fixture(name, path)
    return path


def _write_pcm(path, encoding, channels, rate, seconds):
    bits = {1: 16, 2: 24, 3: 32, 4: 32}[encoding]
    frame = channels * bits // 8
    size = seconds * rate * frame
    mask = {2: 3, 6: 0x3f, 8: 0x63f}[channels]
    fmt = struct.pack('<HHIIHHHHI', 0xfffe, channels, rate, rate*frame, frame, bits, 22, bits, mask)
    fmt += struct.pack('<IHH8B', 3 if encoding == 4 else 1, 0, 0x10, 0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71)
    values = [((i*73+c*8191) % 60001)-30000 for i in range(rate) for c in range(channels)]
    if encoding == 1:
        block = array.array('h', values).tobytes()
    elif encoding == 2:
        block = b''.join(int(v*256).to_bytes(3, 'little', signed=True) for v in values)
    elif encoding == 3:
        block = array.array('i', (v*65536 for v in values)).tobytes()
    else:
        block = array.array('f', (v/32768 for v in values)).tobytes()
    with path.open('wb') as file:
        file.write(b'RIFF' + struct.pack('<I', size+60) + b'WAVEfmt ' + struct.pack('<I', 40) +
                   fmt + b'data' + struct.pack('<I', size))
        for _ in range(seconds):
            file.write(block)


def prepare():
    MEDIA.mkdir(parents=True, exist_ok=True)
    CACHE.mkdir(parents=True, exist_ok=True)
    manifest = {}
    for name, (filename, url) in SOURCES.items():
        path = MEDIA / filename
        if not path.exists():
            print('Downloading', filename, flush=True)
            with urllib.request.urlopen(url, timeout=45) as first:
                if 'text/html' in first.headers.get('Content-Type', ''):
                    form = DownloadForm()
                    form.feed(first.read(1048576).decode('utf-8'))
                    if (form.action != 'https://drive.usercontent.google.com/download' or
                            form.fields.get('id') != '0BwxFVkl63-lENElIcC1xTnF2Yk0'):
                        raise RuntimeError('Unexpected public-fixture download page')
                    download = form.action + '?' + urllib.parse.urlencode(form.fields)
                else:
                    download = None
                if download is None:
                    _save(first, path, name)
            if download:
                with urllib.request.urlopen(download, timeout=45) as response:
                    if 'text/html' in response.headers.get('Content-Type', ''):
                        raise RuntimeError('Public fixture returned HTML instead of media')
                    _save(response, path, name)
        digest = verify_fixture(name, path)
        manifest[name] = {'path': str(path), 'sha256': digest, 'bytes': path.stat().st_size,
                          'source': url}
    for name, parameters in PCM_PARAMETERS.items():
        path = pcm_file(name, *parameters)
        manifest[name] = {'path': str(path), 'sha256': PINS[name]['sha256'],
                          'bytes': path.stat().st_size, 'source': 'generated PCM',
                          'parameters': dict(zip(('encoding', 'channels', 'rate', 'seconds'), parameters))}
    (CACHE / 'manifest.json').write_text(json.dumps(manifest, indent=2))
    return manifest


def _save(response, path, name):
    temporary = path.with_suffix('.partial')
    try:
        total = 0
        with temporary.open('wb') as file:
            while data := response.read(1024 * 1024):
                total += len(data)
                if total > 300 * 1024 * 1024:
                    raise RuntimeError('Fixture exceeds the 300 MiB download limit')
                file.write(data)
        if total < 1024 * 1024:
            raise RuntimeError('Fixture unexpectedly small')
        verify_fixture(name, temporary)
        temporary.replace(path)
    finally:
        temporary.unlink(missing_ok=True)


if __name__ == '__main__':
    print(json.dumps(prepare(), indent=2))

"""Independent NAIC reader, PCM reference conversion and final-output oracle."""
import argparse
from collections import defaultdict
import json
import math
from pathlib import Path
import struct
import tempfile

MAGIC = 0x4349414e
INPUT, ADMITTED, OUTPUT, COMMAND, END, DIGEST, WINDOW = range(1, 8)


class CaptureInvalid(AssertionError):
    pass


def validate_capture(path):
    with Path(path).open('rb') as file:
        file.seek(0,2)
        if file.tell()<128:raise CaptureInvalid('capture is empty/truncated')
        file.seek(-128,2);footer=file.read(128)
    if struct.unpack_from('<IHH',footer)!=(MAGIC,1,END):
        raise CaptureInvalid('capture has no clean footer (process may have crashed)')
    lost=struct.unpack_from('<Q',footer,96)[0]
    error=struct.unpack_from('<I',footer,48)[0]
    if lost or error:raise CaptureInvalid(f'capture invalid: {lost} records lost; I/O failure={bool(error)}')


def records(path):
    validate_capture(path)
    ended = False
    expected_sequence = 0
    with Path(path).open('rb') as file:
        while header := file.read(128):
            assert not ended, 'data after capture footer'
            assert len(header) == 128, 'truncated capture header'
            magic, version, kind = struct.unpack_from('<IHH', header)
            assert magic == MAGIC and version == 1, 'unknown capture format'
            size, = struct.unpack_from('<I', header, 52)
            assert size <= 65536, 'capture payload exceeds limit'
            data = file.read(size)
            assert len(data) == size, 'truncated capture payload'
            r = dict(zip(('session', 'generation', 'offset', 'pts', 'aux', 'flags', 'size'),
                         struct.unpack_from('<QQQqQII', header, 8)))
            r.update(kind=kind, data=data, fmt=struct.unpack_from('<7I', header, 56),
                     sequence=struct.unpack_from('<Q', header, 88)[0],
                     monotonic_ns=struct.unpack_from('<Q', header, 112)[0],
                     value0=struct.unpack_from('<Q', header, 96)[0],
                     value1=struct.unpack_from('<Q', header, 104)[0])
            if kind not in (END, DIGEST, WINDOW):
                assert r['sequence'] == expected_sequence, 'missing/reordered capture records'
                expected_sequence += 1
            if kind == END:
                assert r['value0'] == 0 and r['flags'] == 0, ('capture overflow/I/O error', r)
                assert r['value1'] >= expected_sequence, 'inconsistent capture footer'
                ended = True
            yield r
    assert ended, 'capture has no clean footer (process may have crashed)'


def canonical(data, fmt):
    """ALSA S32 reference, independently expressed without calling C++ helpers."""
    encoding, _, channels, bits, *_ = fmt
    assert len(data) % (channels * bits // 8) == 0, 'partial PCM frame'
    if encoding >= 10 or encoding == 3:
        return bytes(data)
    if encoding == 1:
        values = (x[0] * 65536 for x in struct.iter_unpack('<h', data))
    elif encoding == 2:
        return b''.join(b'\0' + data[i:i+3] for i in range(0, len(data), 3))
    elif encoding == 4:
        values = (int(max(-1., min(1., x[0])) * 2147483647) if math.isfinite(x[0]) else 0
                  for x in struct.iter_unpack('<f', data))
    else:
        raise AssertionError(('unknown PCM encoding', encoding))
    return b''.join(struct.pack('<i', value) for value in values)


class Bursts:
    def __init__(self, encoding):
        self.encoding = encoding
        self.buffer = bytearray()
        self.count = 0

    def feed(self, data):
        self.buffer.extend(data)
        while len(self.buffer) >= 8:
            a, b, kind, length = struct.unpack_from('<4H', self.buffer)
            assert (a, b) == (0xf872, 0x4e1f), ('encoded media lacks IEC preamble', self.count)
            code = kind & 31
            if code == 1 and self.encoding == 10:
                period, payload = 6144, (length + 7) // 8
            elif 11 <= code <= 13 and self.encoding == 10:
                period, payload = 2048 << (code - 11), (length + 7) // 8
            elif code == 21 and self.encoding == 11:
                period, payload = 24576, length
            elif code == 22 and self.encoding == 12:
                period, payload = 61440, length
            elif code == 17 and self.encoding == 13:
                subtype = (kind >> 8) & 7
                assert subtype <= 5, 'invalid DTS-HD subtype'
                period, payload = 2048 << subtype, length
            else:
                raise AssertionError(('unrecognized encoded burst', self.encoding, hex(kind)))
            assert 0 < payload <= period - 8, 'invalid encoded payload length'
            if len(self.buffer) < period:
                return
            del self.buffer[:period]
            self.count += 1

    def finish(self):
        assert not self.buffer, ('incomplete encoded burst at transition/EOF', len(self.buffer))


def pause_data(fmt):
    encoding, rate, channels, bits, _, _, encoded_rate = fmt
    frame = channels * bits // 8
    stride = (4 if encoding in (11, 12) else 3) * frame
    size = (rate // 100 * frame) // stride * stride
    data = bytearray(size)
    for at in range(0, size, stride):
        struct.pack_into('<4H', data, at, 0xf872, 0x4e1f, 3, 32)
    struct.pack_into('<H', data, 8, encoded_rate * (size // frame) // rate)
    return bytes(data)


def mismatch(expected, actual, where):
    if expected == actual:
        return
    at = next((i for i, (a, b) in enumerate(zip(expected, actual)) if a != b),
              min(len(expected), len(actual)))
    raise AssertionError(f'{where}: first mismatch +{at}; expected '
                         f'{expected[at:at+24].hex()}, got {actual[at:at+24].hex()}')


def compare(windows, pi, require_drained=True):
    source, admitted, formats = {}, {}, {}
    input_ids = {}
    allow_discard = set()
    flush_cutoff = defaultdict(int)
    command_count = defaultdict(int)
    for r in records(windows):
        key = r['session'], r['generation']
        if r['kind'] == INPUT:
            buf = source.setdefault(key, bytearray())
            origin = key, r['value0']
            if origin not in input_ids:
                assert r['value1'] == 0
                input_ids[origin] = len(buf)
            assert len(buf) == input_ids[origin] + r['value1'], 'input capture ordering'
            buf.extend(r['data'])
            formats[key] = r['fmt']
        elif r['kind'] == ADMITTED:
            buf = admitted.setdefault(key, bytearray())
            assert r['offset'] == len(buf), ('missing/duplicated/reordered admission', key, r['offset'])
            assert input_ids[key, r['value0']] + r['value1'] == len(buf), 'input sample skipped/reordered'
            count=r['size'] or r['aux']
            assert 0<count<=65536, 'invalid admitted range size'
            reference=source[key][len(buf):len(buf)+count]
            assert len(reference)==count, 'admitted range exceeds captured input'
            if r['size']:mismatch(reference, r['data'], 'input to queue')
            buf.extend(reference)
        elif r['kind'] == COMMAND and r['flags'] == 0:
            command_count[r['aux']] += 1
            if r['aux'] in (2, 5):
                flush_cutoff[key[0]]=max(flush_cutoff[key[0]],key[1])
            elif r['aux'] == 6:
                allow_discard.add(key)
        elif r['kind'] == DIGEST:
            raise AssertionError('use compare_digest for a digest recording')
    assert admitted, 'no renderer media captured'
    allow_discard.update(k for k in source if k[1]<flush_cutoff[k[0]])
    expected = {key: canonical(data, formats[key]) for key, data in admitted.items()}
    positions = defaultdict(int)
    canonical_positions = defaultdict(int)
    bursts = {key: Bursts(fmt[0]) for key, fmt in formats.items() if fmt[0] >= 10}
    pause_offset = 0
    paused_bytes = 0
    output_records = 0
    output_writes = 0
    previous_generation = None
    retired = set()
    for r in records(pi):
        key = r['session'], r['generation']
        if r['kind'] == COMMAND and r['aux'] == 2 and r['flags'] == 0:
            pause_offset = 0
        if r['kind'] != OUTPUT:
            continue
        output_records += 1
        output_writes += r['aux'] or 1
        if r['aux']:
            assert 1 <= r['value0'] <= r['value1'] <= 37, 'forced short-write bound violated'
        if not r['flags']:
            if r['fmt'][0] < 10:
                assert not any(r['data']), 'nonzero PCM keepalive could produce static'
            else:
                pause = pause_data(r['fmt'])
                reference = (pause * (2 + (len(r['data']) // len(pause))))[pause_offset:pause_offset+r['size']]
                mismatch(reference, r['data'], 'IEC pause carrier')
                pause_offset = (pause_offset + r['size']) % len(pause)
            paused_bytes += r['size']
            continue
        assert key in expected, ('output contains unknown generation', key)
        if key != previous_generation:
            assert key not in retired, 'old-generation audio reappeared'
            if previous_generation:
                retired.add(previous_generation)
                if previous_generation in bursts: bursts[previous_generation].finish()
            previous_generation = key
        assert r['offset'] == positions[key], ('missing/duplicated/reordered output', key, positions[key], r['offset'])
        at = canonical_positions[key]
        mismatch(expected[key][at:at+r['size']], r['data'], f'Pi output generation {key} byte {at}')
        if key in bursts: bursts[key].feed(r['data'])
        fmt = formats[key]
        input_bytes = r['size'] if fmt[0] >= 10 else r['size'] // 4 * (fmt[3] // 8)
        assert input_bytes % (fmt[2] * fmt[3] // 8) == 0
        positions[key] += input_bytes
        canonical_positions[key] += r['size']
    for key, original in source.items():
        data=admitted.get(key,b'')
        if require_drained or key not in allow_discard:
            assert positions[key] == len(data) == len(original), ('unexplained missing tail/generation', key, positions[key], len(data), len(original))
        if key in bursts: bursts[key].finish()
    assert sum(positions.values()) > 0, 'capture contains no output media'
    return {'passed': True, 'input_bytes': sum(map(len, source.values())),
            'admitted_bytes': sum(map(len, admitted.values())),
            'output_media_input_bytes': sum(positions.values()),
            'output_canonical_bytes': sum(canonical_positions.values()),
            'keepalive_bytes': paused_bytes, 'output_write_records': output_records,
            'output_write_calls': output_writes,
            'generations': len(admitted), 'encoded_bursts': sum(b.count for b in bursts.values()),
            'commands': dict(command_count), 'formats': list({f for f in formats.values()})}


def compare_digest(windows, pi):
    def load(path):
        result = {}
        totals = defaultdict(int)
        for r in records(path):
            if r['kind'] == DIGEST:
                assert r['fmt'][0] >= 10, 'soak digest oracle currently requires encoded media'
                key=r['session'], r['generation'], r['aux']
                blocks=result.setdefault(key,[])
                assert r['offset']==totals[key], 'digest block offset gap'
                assert 0<r['value1']<=65536, 'invalid digest block length'
                if blocks:assert blocks[-1][1]==65536, 'nonfinal partial digest block'
                blocks.append((r['value0'], r['value1']))
                totals[key]+=r['value1']
        return result
    a, b = load(windows), load(pi)
    assert a and b, 'missing soak digests'
    sources={(s,g) for s,g,kind in a if kind==INPUT}
    assert set(a)=={(s,g,kind) for s,g in sources for kind in (INPUT,ADMITTED)}, 'unknown/missing input or admission digest stream'
    assert set(b)=={(s,g,OUTPUT) for s,g in sources}, 'unknown/missing output digest generation'
    total = 0
    for (session, gen, kind), value in a.items():
        if kind != INPUT: continue
        assert a.get((session, gen, ADMITTED)) == value, 'soak input/admission digest mismatch'
        assert b.get((session, gen, OUTPUT)) == value, 'soak output digest mismatch'
        total += sum(n for _,n in value)
    assert total > 0
    return {'passed': True, 'digest_media_bytes': total, 'comparison': '64 KiB block CRC64 + exact byte counts, encoded streams only'}


def make_record(kind, data=b'', seq=0, offset=0, v0=0, v1=0, flags=0, aux=0):
    h = bytearray(128)
    struct.pack_into('<IHHQQQqQII', h, 0, MAGIC, 1, kind, 1, 2, offset, 0, aux, flags, len(data))
    struct.pack_into('<7I', h, 56, 1, 48000, 2, 16, 16, 3, 48000)
    struct.pack_into('<Q', h, 88, seq)
    struct.pack_into('<QQ', h, 96, v0, v1)
    return h + data


def self_test():
    with tempfile.TemporaryDirectory() as directory:
        a, b = Path(directory)/'windows', Path(directory)/'pi'
        data = struct.pack('<8h', 1, 2, -3, -4, 5, 6, -7, -8)
        a.write_bytes(make_record(INPUT, data, v0=1) + make_record(ADMITTED, data, seq=1, v0=1) + make_record(END, seq=2, v1=2))
        correct = canonical(data, (1,48000,2,16,16,3,48000))
        b.write_bytes(make_record(OUTPUT, correct, flags=1) + make_record(END, seq=1, v1=1))
        compare(a,b)
        a.write_bytes(make_record(INPUT, data, v0=1) + make_record(ADMITTED, seq=1, v0=1, aux=len(data)) + make_record(END, seq=2, v1=2))
        compare(a,b)
        mutations = [bytes([correct[0]^1])+correct[1:], correct[8:], correct+correct[:8], correct[8:16]+correct[:8]+correct[16:]]
        for broken in mutations:
            b.write_bytes(make_record(OUTPUT, broken, flags=1) + make_record(END, seq=1, v1=1))
            try: compare(a,b)
            except AssertionError: pass
            else: raise AssertionError('checker accepted a deliberate corruption/drop/duplicate/reorder')
        b.write_bytes(make_record(OUTPUT, correct, flags=1))
        try: compare(a,b)
        except AssertionError: pass
        else: raise AssertionError('checker accepted an unclean capture')
        extra=make_record(INPUT,data,seq=2,v0=2)
        struct.pack_into('<Q',extra,16,3)
        a.write_bytes(make_record(INPUT,data,v0=1)+make_record(ADMITTED,seq=1,v0=1,aux=len(data))+extra+make_record(END,seq=3,v1=3))
        b.write_bytes(make_record(OUTPUT,correct,flags=1)+make_record(END,seq=1,v1=1))
        try:compare(a,b)
        except AssertionError:pass
        else:raise AssertionError('checker ignored an entirely missing generation')
        def digest(kind,value=42):
            h=make_record(DIGEST,v0=value,v1=1024,aux=kind)
            struct.pack_into('<I',h,56,12)
            return h
        a.write_bytes(digest(INPUT)+digest(ADMITTED)+make_record(END))
        b.write_bytes(digest(OUTPUT)+make_record(END))
        compare_digest(a,b)
        b.write_bytes(digest(OUTPUT,43)+make_record(END))
        try:compare_digest(a,b)
        except AssertionError:pass
        else:raise AssertionError('checker accepted a damaged soak block')
    print('Integrity checker rejects changed/missing/duplicated/reordered audio and incomplete recordings.', flush=True)


if __name__ == '__main__':
    parser=argparse.ArgumentParser()
    parser.add_argument('windows', nargs='?'); parser.add_argument('pi', nargs='?')
    parser.add_argument('--transitions', action='store_true'); parser.add_argument('--self-test', action='store_true')
    args=parser.parse_args()
    if args.self_test: self_test()
    else: print(json.dumps(compare(args.windows,args.pi,not args.transitions),indent=2))

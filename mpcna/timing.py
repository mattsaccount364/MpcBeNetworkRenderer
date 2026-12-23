"""Read the local renderer's eight startup traces without contacting a player or Pi."""
from datetime import datetime
import json

from . import common, windows


ENCODINGS = {1: 'PCM S16', 2: 'PCM S24', 3: 'PCM S32', 4: 'PCM float32',
             10: 'AC3/DTS', 11: 'EAC3', 12: 'TrueHD', 13: 'DTS-HD'}


def read_trace(path):
    rows = []
    with path.open('rb') as stream:
        for line in stream:
            if not line.endswith(b'\n'):
                break  # A live or interrupted write can leave the last record incomplete.
            rows.append(json.loads(line))
    return rows


def intervals(rows):
    """Compare only consecutive, fresh, running samples from the same clock epoch."""
    prev = None
    for row in rows:
        if (row['event'] != 'sample' or row['held'] or row['paused'] or row['state'] != 3
                or row['age_ns'] > 250_000_000):
            prev = None
            continue
        if prev and all(row[k] == prev[k] for k in ('session', 'generation', 'connection', 'clock')):
            wall = (row['qpc_ns'] - prev['qpc_ns']) / 1e9
            # Pi status is asynchronous. Correct for its age at both sample boundaries.
            audio_wall = wall - (row['age_ns'] - prev['age_ns']) / 1e9
            if 0 < wall <= 2.5 and audio_wall > 0 and row['pi_ns'] > prev['pi_ns']:
                yield (wall, (row['reference_100ns'] - prev['reference_100ns']) / 1e7,
                       audio_wall, (row['movie_100ns'] - prev['movie_100ns']) / 1e7,
                       row['carrier_frames'] - prev['carrier_frames'])
        prev = row


def summary(rows, verbose=False):
    first = next(r for r in rows if r['event'] == 'run')
    date = datetime.fromtimestamp(first['utc_ms'] / 1000).strftime('%Y-%m-%d %H:%M:%S')
    encoding = ENCODINGS.get(first['encoding'], 'unknown')
    rate = first['rate']
    channels = 'carrier channels' if first['encoding'] >= 10 else 'channels'
    lines = [f"{date}  PID {first['pid']}  session {first['session']}  "
             f"{encoding}  {first['channels']} {channels}  {rate} Hz"]
    screens, clocks = [], []
    for r in rows:
        if 'display' in r and (not screens or screens[-1] != r['display']):
            screens.append(r['display'])
        if r['qpc_ns'] >= first['qpc_ns'] and (not clocks or clocks[-1] != r['clock']):
            clocks.append(r['clock'])
    lines.append('  Windows display ' + ' -> '.join(s or 'unknown' for s in screens) +
                 '  |  Graph clock ' + ' -> '.join(clocks))
    spans = list(intervals(rows))
    if spans:
        wall, reference, audio_wall, movie, frames = map(sum, zip(*spans))
        lines.append(f'  Across {wall:.1f}s of steady playback  |  Renderer clock {reference / wall:.3f}x'
                     f'  |  Audio position {movie / audio_wall:.3f}x  |  Carrier {frames / rate / audio_wall:.3f}x')
    else:
        lines.append('  No consecutive steady playback samples.')
    events = [r['event'] for r in rows]
    lines.append(f"  {events.count('flush')} flushes, {events.count('anchor')} anchors, "
                 f"{events.count('reanchor')} reanchors, {events.count('disconnect')} disconnects"
                 + ('' if events[-1] == 'stop' else '  |  No stop recorded yet'))
    if verbose:
        for r in rows:
            elapsed = (r['qpc_ns'] - first['qpc_ns']) / 1e9
            detail = ' '.join(f'{k}={v}' for k, v in r.items() if k not in ('event', 'qpc_ns'))
            lines.append(f"  {elapsed:+8.3f}s  {r['event']:<10s} {detail}")
    return '\n'.join(lines)


def display(cfg, verbose=False):
    port = windows.settings().get('Port', {}).get('value', cfg['audio_port'])
    folder = common.STORE / 'diagnostics' / str(port)
    reports = []
    for path in folder.glob('timing-[0-7].jsonl'):
        try:
            rows = read_trace(path)
            start = next((r for r in rows if r['event'] == 'run'), None)
            if start:
                reports.append((start['utc_ms'], path, summary(rows, verbose)))
        except (OSError, ValueError, TypeError, KeyError, OverflowError, ZeroDivisionError) as error:
            print(f'Could not read {path.name} ({error})')
    if not reports:
        print(f'No playback timing traces yet in {folder}')
        return
    for _, path, report in sorted(reports, reverse=True):
        print(report)
        if verbose:
            print(' ', path)

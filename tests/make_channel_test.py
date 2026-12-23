#!/usr/bin/env python3
"""Create a 7.1 WAVEFORMATEXTENSIBLE walking-channel test without media libraries."""
import argparse
import math
import struct
from pathlib import Path

parser=argparse.ArgumentParser()
parser.add_argument('output',nargs='?',default='build/channel-test-7.1.wav')
args=parser.parse_args()
path=Path(args.output)
path.parent.mkdir(parents=True,exist_ok=True)
rate=48000
channels=['front left','front right','center','LFE','back left','back right','side left','side right']
# Three seconds per speaker, with silence on either side of a two-second tone.
data_size=8*3*rate*16
fmt=struct.pack('<HHIIHHHHI',0xfffe,8,rate,rate*16,16,16,22,16,0x63f)
fmt+=bytes.fromhex('0100000000001000800000aa00389b71')
with path.open('wb') as out:
    out.write(b'RIFF'+struct.pack('<I',4+8+len(fmt)+8+data_size)+b'WAVE')
    out.write(b'fmt '+struct.pack('<I',len(fmt))+fmt+b'data'+struct.pack('<I',data_size))
    for channel,name in enumerate(channels):
        print(f'{channel*3:2d}-{(channel+1)*3:2d}s: {name}')
        frequency=60 if channel==3 else 440
        block=bytearray()
        for frame in range(3*rate):
            t=frame/rate
            envelope=min(1,max(0,(t-.5)*100),max(0,(2.5-t)*100))
            value=round(math.sin(t*frequency*2*math.pi)*2500*envelope)
            samples=[0]*8
            samples[channel]=value
            block.extend(struct.pack('<8h',*samples))
        out.write(block)
print(path.resolve())

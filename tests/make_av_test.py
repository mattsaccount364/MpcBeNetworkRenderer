"""Generate an indexed, uncompressed AVI with moving video and PCM audio."""
import math,struct
from pathlib import Path
root=Path(__file__).resolve().parent.parent
path=root/'build/network-recovery-test.avi'
if not path.exists():
    width,height,fps,seconds=320,180,25,30
    video_size=width*height*3;audio_size=48000//fps*4;frames=fps*seconds
    def chunk(tag,data):return tag+struct.pack('<I',len(data))+data+(b'\0' if len(data)&1 else b'')
    def listing(tag,data):return chunk(b'LIST',tag+data)
    def stream(kind,handler,scale,rate,length,buffer,sample,rect=(0,0,0,0)):
        return struct.pack('<4s4sIHHIIIIIIIIhhhh',kind,handler,0,0,0,0,scale,rate,0,length,buffer,0xffffffff,sample,*rect)
    main=struct.pack('<14I',1000000//fps,video_size*fps+192000,0,0x10,frames,0,2,video_size,width,height,0,0,0,0)
    video=chunk(b'strh',stream(b'vids',b'DIB ',1,fps,frames,video_size,0,(0,0,width,height)))
    video+=chunk(b'strf',struct.pack('<IiiHHIIiiII',40,width,height,1,24,0,video_size,0,0,0,0))
    audio=chunk(b'strh',stream(b'auds',bytes(4),4,192000,48000*seconds,audio_size,4))
    audio+=chunk(b'strf',struct.pack('<HHIIHH',1,2,48000,192000,4,16))
    header=listing(b'hdrl',chunk(b'avih',main)+listing(b'strl',video)+listing(b'strl',audio))
    index=[]
    with path.open('wb') as file:
        file.write(b'RIFF'+bytes(4)+b'AVI '+header)
        movi=file.tell();file.write(b'LIST'+bytes(4)+b'movi')
        for frame in range(frames):
            row=bytearray(bytes([40,(frame*3)%200,80])*width)
            stripe=(frame*3)%(width-12);row[stripe*3:(stripe+12)*3]=bytes([230])*36
            data=bytes(row)*height
            for tag,payload in [(b'00db',data),(b'01wb',b''.join(struct.pack('<hh',int(math.sin(2*math.pi*440*(frame*(48000//fps)+n)/48000)*2000),0) for n in range(48000//fps)))]:
                index.append(struct.pack('<4sIII',tag,0x10 if tag==b'00db' else 0,file.tell()-(movi+8),len(payload)))
                file.write(chunk(tag,payload))
        movi_end=file.tell();file.write(chunk(b'idx1',b''.join(index)));end=file.tell()
        file.seek(movi+4);file.write(struct.pack('<I',movi_end-movi-8))
        file.seek(4);file.write(struct.pack('<I',end-8))
print(path)

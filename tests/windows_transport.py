#!/usr/bin/env python3
"""A peer that handshakes, then stops responding: Windows must cancel promptly."""
import argparse
import os
import socket
import struct
import subprocess
import threading
import tempfile
import time
from pathlib import Path
from live_pi import receive

listener=socket.socket()
listener.bind(('127.0.0.1',0))
listener.listen(2)
failure=[]
ready=threading.Event()
def peer():
    control=media=None
    try:
        control,_=listener.accept()
        control.settimeout(5)
        data=receive(control,384)  # HELLO
        assert struct.unpack_from('<H',data,6)[0]==1
        struct.pack_into('<H',data,6,10)
        struct.pack_into('<Q',data,80+9*8,1920000)
        control.sendall(data)
        while True:
            data=receive(control,384)
            kind=struct.unpack_from('<H',data,6)[0]
            if kind not in (2,8,14):
                raise AssertionError(('unexpected pre-format message',kind))
            if kind!=14:
                struct.pack_into('<H',data,6,10)
            struct.pack_into('<Q',data,80+9*8,1920000)
            control.sendall(data)
            if kind==2: break
        media,_=listener.accept()
        receive(media,384)
        ready.set()
        time.sleep(4)
    except Exception as error:
        failure.append(error)
    finally:
        if media: media.close()
        if control: control.close()
        listener.close()
thread=threading.Thread(target=peer,daemon=True)
thread.start()
root=Path(__file__).resolve().parent.parent
parser=argparse.ArgumentParser()
parser.add_argument('--producer',type=Path,default=root/'out'/'x64'/'Release'/'RendererTests.exe')
args=parser.parse_args()
start=time.monotonic()
with tempfile.TemporaryDirectory(prefix='netaudio-silent-peer-') as home:
    env=dict(os.environ,LOCALAPPDATA=home)
    result=subprocess.run([str(args.producer),'--silent-peer',str(listener.getsockname()[1])],capture_output=True,text=True,timeout=8,env=env)
elapsed=time.monotonic()-start
assert result.returncode==0 and 1.3<elapsed<3.5, (elapsed,result.stdout,result.stderr)
assert ready.wait(2), 'media handshake did not complete'
assert not failure, failure
print(f'Unresponsive-peer cancellation passed in {elapsed:.3f}s')

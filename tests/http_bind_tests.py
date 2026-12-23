#!/usr/bin/env python3
"""Native Pi integration: HTTP failures must leave the audio listener usable."""
import argparse
import socket
import subprocess
import time
from live_pi import Client, FORMAT, EOS, RUN, STOP

parser=argparse.ArgumentParser()
parser.add_argument('binary')
args=parser.parse_args()
for value in ['-1','65536','xyz','']:
    result=subprocess.run([args.binary,'--http-port',value],capture_output=True,timeout=5)
    assert result.returncode==2,(value,result)

def unused_port():
    with socket.socket() as sock:
        sock.bind(('127.0.0.1',0))
        return sock.getsockname()[1]

with socket.socket() as occupied:
    occupied.bind(('0.0.0.0',0))
    occupied.listen()
    for http_port in [0,occupied.getsockname()[1]]:
        audio_port=unused_port()
        daemon=subprocess.Popen([args.binary,'--relaxed','--port',str(audio_port),'--http-port',str(http_port)],stderr=subprocess.PIPE)
        client=None
        try:
            for _ in range(50):
                try:
                    client=Client('127.0.0.1',audio_port)
                    break
                except ConnectionRefusedError: time.sleep(.02)
            assert client is not None
            client.command(FORMAT)
            client.command(EOS)
            client.command(RUN)
            client.command(STOP)
        finally:
            if client: client.close()
            daemon.terminate()
            _,log=daemon.communicate(timeout=4)
        assert daemon.returncode==0,log
        if http_port: assert b'HTTP dashboard disabled' in log,log
print('HTTP disabled, occupied-port isolation, CLI validation and clean shutdown passed')

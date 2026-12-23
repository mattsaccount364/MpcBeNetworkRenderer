"""Bounded background load. This is a separate process, never a daemon thread."""
import argparse
import hashlib
import json
import multiprocessing
import os
from pathlib import Path
import signal
import time


def cpu(deadline, core, directory):
    def stop(*_):raise KeyboardInterrupt
    signal.signal(signal.SIGTERM,stop)
    os.nice(5)
    os.sched_setaffinity(0,{core})
    block=bytes(65536)
    start=time.process_time();iterations=0
    try:
        while time.monotonic()<deadline:
            hashlib.sha256(block).digest();iterations+=1
    except KeyboardInterrupt:pass
    finally:
        (Path(directory)/f'cpu-{core}.json').write_text(json.dumps(
            {'core':core,'cpu_seconds':time.process_time()-start,'iterations':iterations}))


def main():
    parser=argparse.ArgumentParser();parser.add_argument('seconds',type=float);parser.add_argument('directory')
    args=parser.parse_args()
    directory=Path(args.directory);directory.mkdir(parents=True,exist_ok=True)
    started=time.monotonic();deadline=started+args.seconds
    cores=sorted(os.sched_getaffinity(0))
    children=[multiprocessing.Process(target=cpu,args=(deadline,core,str(directory))) for core in cores[-2:]]
    written=0
    def stop(*_): raise KeyboardInterrupt
    signal.signal(signal.SIGTERM,stop)
    try:
        for child in children: child.start()
        os.nice(10);os.sched_setaffinity(0,set(cores[:-1] or cores))
        block=bytes(65536)
        with (directory/'disk-load.bin').open('wb',buffering=0) as file:
            while time.monotonic()<deadline:
                if file.tell()>=8*1024*1024: file.seek(0)
                file.write(block)
                written+=len(block)
                if written%(2*1024*1024)==0:os.fsync(file.fileno())
                time.sleep(1/32) # bounded 2 MiB/s, rotating over an 8 MiB file
    except KeyboardInterrupt: pass
    finally:
        for child in children:
            if child.is_alive(): child.terminate()
            if child.pid: child.join(3)
        (directory/'disk-load.bin').unlink(missing_ok=True)
        workers=[json.loads(path.read_text()) for path in directory.glob('cpu-*.json')]
        (directory/'load-result.json').write_text(json.dumps({'elapsed_seconds':time.monotonic()-started,
            'disk_bytes_written':written,'workers':workers},indent=2))


if __name__=='__main__': main()

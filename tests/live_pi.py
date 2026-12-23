#!/usr/bin/env python3
"""Exercise the actual Pi daemon over TCP; verification output never opens HDMI."""
import argparse
import json
import socket
import struct
import threading
import time

MAGIC = 0x31414E4D
SIZE = 384
PROTOCOL_VERSION = 3
HELLO, FORMAT, RUN, PAUSE, FLUSH, STOP, EOS, PING, STATS, REPLY = range(1, 11)
DRAIN = 15


def packet(kind, request=0, session=1, generation=1, fmt=(1,48000,2,16,16,3,48000), values=(), connection=1):
    data = bytearray(SIZE)
    struct.pack_into('<IHHQQQI', data, 0, MAGIC, PROTOCOL_VERSION, kind, request, session, generation, 0)
    struct.pack_into('<7I', data, 40, *fmt)
    struct.pack_into('<Q', data, 72, connection)
    struct.pack_into('<38Q', data, 80, *(tuple(values)+(0,)*(38-len(values))))
    return data


def receive(sock, count):
    result = bytearray()
    while len(result) < count:
        chunk = sock.recv(count-len(result))
        if not chunk:
            raise EOFError('server closed connection')
        result.extend(chunk)
    return result


class Client:
    def __init__(self, host, port, verification=True, session=None, connection=1, resume=False, generation=1):
        self.host, self.port = host, port
        self.session = session if session is not None else time.monotonic_ns() & ((1<<64)-1)
        self.socket = socket.create_connection((host,port), 5)
        self.socket.setsockopt(socket.IPPROTO_TCP,socket.TCP_NODELAY,1)
        self.socket.settimeout(5)
        self.lock = threading.Lock()
        self.condition = threading.Condition()
        self.replies = {}
        self.status = (0,)*38
        self.failure = None
        self.closed = False
        self.sequence = 1
        self.connection = connection
        self.socket.sendall(packet(HELLO,1,self.session,generation=generation,values=(3 if resume else 1,int(verification)),connection=self.connection))
        self.reader = threading.Thread(target=self._read,daemon=True)
        self.reader.start()
        self.status = self._wait(1)[2]
        self.heartbeat = threading.Thread(target=self._ping,daemon=True)
        self.heartbeat.start()

    def _read(self):
        try:
            while not self.closed:
                data = receive(self.socket,SIZE)
                _,_,kind,request,_,generation,error = struct.unpack_from('<IHHQQQI',data)
                values = struct.unpack_from('<38Q',data,80)
                with self.condition:
                    if kind == STATS:
                        self.status = values
                    elif kind == REPLY and request:
                        self.replies[request] = (generation,error,values)
                    self.condition.notify_all()
        except Exception as error:
            if not self.closed:
                with self.condition:
                    self.failure = error
                    self.condition.notify_all()

    def _ping(self):
        while not self.closed:
            try:
                with self.lock:
                    self.socket.sendall(packet(PING,session=self.session,values=(time.monotonic_ns(),),connection=self.connection))
            except OSError:
                return
            time.sleep(.3)

    def _wait(self, request, timeout=10):
        deadline = time.monotonic()+timeout
        with self.condition:
            while request not in self.replies:
                if self.failure:
                    raise self.failure
                remaining = deadline-time.monotonic()
                if remaining <= 0:
                    raise TimeoutError(f'request {request}; last status {self.status}')
                self.condition.wait(remaining)
            return self.replies.pop(request)

    def command(self, kind, generation=1, fmt=(1,48000,2,16,16,3,48000), values=(), error=0):
        if kind == EOS and not values: values=(self.command(STATS,generation=generation)[2][4],)
        with self.lock:
            self.sequence += 1
            request = self.sequence
            self.socket.sendall(packet(kind,request,self.session,generation,fmt,values,connection=self.connection))
        reply = self._wait(request)
        assert reply[1] == error, (kind,reply)
        return reply

    def data_socket(self, generation):
        sock = socket.create_connection((self.host,self.port),5)
        sock.setsockopt(socket.IPPROTO_TCP,socket.TCP_NODELAY,1)
        sock.settimeout(2)
        sock.sendall(packet(HELLO,session=self.session,generation=generation,values=(2,),connection=self.connection))
        return sock

    def close(self):
        self.closed = True
        try:
            self.socket.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        self.socket.close()
        self.reader.join(timeout=2)


class Producer:
    def __init__(self, client, generation, fmt, seconds=30, fragmented=False, payload=None):
        self.socket = client.data_socket(generation)
        self.stopping = threading.Event()
        self.failed = None
        self.sent = 0
        self.delivery_enabled = threading.Event()
        self.delivery_enabled.set()
        frame_bytes = fmt[2]*fmt[3]//8
        size = 61440 if fmt[0] >= 10 else fmt[1]//100*frame_bytes
        if payload is None: payload = bytes((i*17+generation)%256 for i in range(size))
        assert len(payload)==size
        total = int(seconds*fmt[1]*frame_bytes)

        def work():
            try:
                while self.sent < total and not self.stopping.is_set():
                    if not self.delivery_enabled.wait(.05):
                        continue
                    count = min(size,total-self.sent)
                    count -= count%frame_bytes
                    header = bytearray(64)
                    pts = (self.sent//frame_bytes)*10000000//fmt[1]
                    struct.pack_into('<IHHQQqII',header,0,MAGIC,PROTOCOL_VERSION,0x100,generation,self.sent,pts,count,0)
                    struct.pack_into('<Q',header,40,client.connection)
                    if fragmented:
                        self.socket.sendall(header[:7])
                        self.socket.sendall(header[7:])
                        self.socket.sendall(payload[:11])
                        self.socket.sendall(payload[11:count])
                    else:
                        self.socket.sendall(header+payload[:count])
                    self.sent += count
            except OSError as error:
                if not self.stopping.is_set():
                    self.failed = str(error)
        self.thread = threading.Thread(target=work,daemon=True)
        self.thread.start()

    def close(self):
        self.stopping.set()
        try:
            self.socket.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        self.socket.close()
        self.thread.join(timeout=3)


def wait_for(client, predicate, timeout=8):
    deadline = time.monotonic()+timeout
    while time.monotonic()<deadline:
        if client.failure:
            raise client.failure
        status = client.command(STATS)[2]
        if predicate(status):
            return status
        time.sleep(.02)
    raise AssertionError(('status timeout',client.status))


def run(host, port, duration, require_guard=True):
    report = []
    for fmt in [(1,48000,2,16,16,3,48000),(3,192000,8,32,24,0x63f,48000),
                (10,48000,2,16,16,3,48000),(11,192000,2,16,16,3,48000),
                (12,192000,8,16,16,0x63f,48000),(13,192000,8,16,16,0x63f,48000),
                (13,192000,2,16,16,3,48000)]:
        client = Client(host,port)
        producer = None
        try:
            client.command(FORMAT,fmt=fmt)
            producer = Producer(client,1,fmt,seconds=max(duration+30,45),fragmented=True)
            wait_for(client,lambda s:s[8]>=fmt[1]*fmt[2]*fmt[3]//8*2)
            start=time.monotonic()
            client.command(RUN)
            time.sleep(duration)
            paused = client.command(PAUSE)[2]
            time.sleep(.25)
            later=client.command(STATS)[2]
            assert later[3] == paused[3], ('movie advanced during keepalive',paused,later)
            assert later[1] > paused[1], 'carrier did not advance on pause'
            assert later[11] == 0, ('underrun',later)
            client.command(RUN)
            time.sleep(.15)
            producer.close()
            flushed=client.command(FLUSH,generation=2)[2]
            assert flushed[23] == flushed[24]+flushed[25], ('closed generation accounting',flushed)
            producer=Producer(client,2,fmt,seconds=3)
            producer.thread.join(timeout=5)
            assert not producer.failed, producer.failed
            wait_for(client,lambda s:s[4]==producer.sent)
            client.command(EOS,generation=2)
            client.command(RUN,generation=2)
            done=wait_for(client,lambda s:s[0]==2 and s[4]>0 and s[4]==s[6],timeout=8)
            assert done[14] == done[15], ('CRC mismatch',done)
            assert done[11] == 0 and done[27] == 0, ('underrun or protocol error',done)
            assert done[16] == 0, ('playback allocations/frees',done)
            assert done[32] == 1 or not require_guard, 'allocation guard was not loaded'
            client.command(STOP,generation=2)
            report.append({'encoding':fmt[0], 'elapsed_seconds':round(time.monotonic()-start,3), 'bytes':done[4], 'crc':hex(done[15]), 'underruns':done[11], 'allocations':done[16], 'guard_active':bool(done[32]), 'realtime':bool(done[17]), 'locked':bool(done[18]), 'max_loop_ns':done[13], 'period_frames':done[34], 'buffer_frames':done[35]})
        finally:
            if producer:
                producer.close()
            client.close()
            time.sleep(.2)
    print(json.dumps({'passed':True,'tests':report},indent=2))


def soak(host, port, seconds, require_guard=True):
    fmt=(3,192000,8,32,24,0x63f,48000)
    client=Client(host,port)
    producer=None
    try:
        client.command(FORMAT,fmt=fmt)
        producer=Producer(client,1,fmt,seconds=seconds+30)
        wait_for(client,lambda s:s[8]>=fmt[1]*32*9)
        client.command(RUN)
        start=time.monotonic()
        # Deliberately stop media delivery; the independent control heartbeat continues.
        producer.delivery_enabled.clear()
        time.sleep(2)
        during=client.command(STATS)[2]
        assert during[11]==0 and during[0]==3, ('stalled network caused dropout',during)
        producer.delivery_enabled.set()
        while time.monotonic()-start<seconds:
            status=client.command(STATS)[2]
            assert status[11]==0 and status[27]==0 and status[0]==3, status
            assert status[16]==0, ('allocation/free during soak',status)
            time.sleep(.25)
        status=client.command(PAUSE)[2]
        assert status[32] or not require_guard, 'allocation guard absent'
        producer.close()
        closed=client.command(STOP)[2]
        assert closed[23]==closed[24]+closed[25], closed
        print(json.dumps({'passed':True,'soak_seconds':round(time.monotonic()-start,3),'accepted_bytes':status[4],
                          'consumed_bytes':status[6],'network_stall_seconds':2,'underruns':status[11],
                          'allocations':status[16],'guard_active':bool(status[32]),'realtime':bool(status[17]),
                          'locked':bool(status[18]),'max_loop_ns':status[13]},indent=2))
    finally:
        if producer: producer.close()
        client.close()


def edge_cases(host, port):
    client=Client(host,port)
    producer=None
    try:
        client.command(FORMAT)
        client.command(EOS)
        client.command(RUN)
        assert client.command(STATS)[2][0]==2, 'empty EOS failed'
        client.command(FLUSH,generation=2)
        producer=Producer(client,2,(1,48000,2,16,16,3,48000),seconds=.12)
        producer.thread.join(3)
        wait_for(client,lambda s:s[4]==producer.sent)
        client.command(EOS,generation=2)
        client.command(RUN,generation=2)
        done=wait_for(client,lambda s:s[0]==2 and s[4]==s[6])
        assert done[4]==23040 and done[14]==done[15] and done[11]==0, done
        producer.close()
        client.command(STOP,generation=2)
    finally:
        if producer: producer.close()
        client.close()
    # Abrupt control loss retains ownership until the same session stops.
    time.sleep(.25)
    client=Client(host,port)
    client.command(FORMAT)
    session,sequence=client.session,client.sequence
    client.close()
    time.sleep(.3)
    with socket.create_connection((host,port),5) as contender:
        contender.sendall(packet(HELLO,1,session+1,values=(1,1)))
        assert struct.unpack_from('<I',receive(contender,SIZE),32)[0] == 4, 'retained owner replaced'
    client=Client(host,port,session=session,connection=2,resume=True)
    client.sequence=sequence
    client.command(STOP)
    client.close()
    time.sleep(.15)
    # Leave a Run RPC pending (no media), then close and immediately open a new
    # graph. Retire the retained owner first; old completions must not reach
    # the new session.
    for _ in range(8):
        client=Client(host,port)
        client.command(FORMAT)
        with client.lock:
            client.sequence+=1
            client.socket.sendall(packet(RUN,client.sequence,client.session))
        session,sequence=client.session,client.sequence
        client.close()
        client=Client(host,port,session=session,connection=2,resume=True)
        client.sequence=sequence
        client.command(STOP)
        client.close()
        client=Client(host,port)
        client.command(FORMAT)
        client.command(STOP)
        client.close()
    print(json.dumps({'passed':True,'edge_cases':['empty EOS','short EOS','retained disconnect','reconnect','8 pending-RPC clean session handoffs']}))


if __name__=='__main__':
    parser=argparse.ArgumentParser()
    parser.add_argument('--host',default='192.168.1.42')
    parser.add_argument('--port',type=int,default=48210)
    parser.add_argument('--duration',type=float,default=1)
    parser.add_argument('--soak',type=float,default=0,help='seconds at maximum PCM bandwidth, including a 2s network stall')
    parser.add_argument('--edges',action='store_true')
    parser.add_argument('--allow-no-guard',action='store_true',help='for the normal systemd service; no-allocation proof requires preload')
    args=parser.parse_args()
    if args.edges: edge_cases(args.host,args.port)
    elif args.soak: soak(args.host,args.port,args.soak,not args.allow_no_guard)
    else: run(args.host,args.port,args.duration,not args.allow_no_guard)

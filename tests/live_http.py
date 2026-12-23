#!/usr/bin/env python3
"""Exercise the dashboard and audio concurrently on the live verification Pi."""
import argparse
import contextlib
import http.client
import io
import json
import socket
import threading
import time
from live_pi import Client, Producer, FORMAT, RUN, PAUSE, FLUSH, STOP, EOS, wait_for, soak


def request_http(host, port, path='/api/v1/stats', method='GET'):
    connection=http.client.HTTPConnection(host,port,timeout=3)
    try:
        connection.request(method,path)
        response=connection.getresponse()
        data=response.read()
        headers=dict(response.getheaders())
        return response.status,headers,data
    finally:
        connection.close()


def stats(host,port):
    status,_,body=request_http(host,port)
    assert status==200,(status,body)
    data=json.loads(body)
    assert data['api_version']==1
    for group,key in [('stream','session'),('stream','generation'),('transport','accepted_bytes'),('diagnostics','carrier_frames')]:
        assert isinstance(data[group][key],str),(group,key,data[group][key])
    return data


def wait_http(host,port,predicate,timeout=5):
    deadline=time.monotonic()+timeout
    while time.monotonic()<deadline:
        data=stats(host,port)
        if predicate(data): return data
        time.sleep(.08)
    raise AssertionError(('HTTP status timeout',data))


def raw(host,port,request):
    with socket.create_connection((host,port),3) as peer:
        peer.settimeout(4)
        peer.sendall(request)
        result=bytearray()
        while True:
            try: data=peer.recv(65536)
            except ConnectionResetError: break
            if not data: break
            result.extend(data)
        return bytes(result)


class Traffic:
    def __init__(self,host,port):
        self.stop=threading.Event()
        self.count=0
        self.errors=[]
        self.threads=[]
        def work():
            while not self.stop.is_set():
                try:
                    data=stats(host,port)
                    assert not data['stream']['snapshot_stale'], data
                    self.count+=1
                except Exception as error:
                    self.errors.append(str(error))
                self.stop.wait(.03)
        for _ in range(4):
            thread=threading.Thread(target=work,daemon=True)
            thread.start()
            self.threads.append(thread)
    def close(self):
        self.stop.set()
        for thread in self.threads: thread.join(4)


def protocol(host,port):
    code,headers,body=request_http(host,port,'/')
    assert code==200 and b'<canvas' in body and b'/api/v1/stats' in body
    assert headers['Cache-Control']=='no-store' and int(headers['Content-Length'])==len(body)
    code,headers,body=request_http(host,port,method='HEAD')
    assert code==200 and not body and int(headers['Content-Length'])>0
    assert headers['Content-Type']=='application/json'
    cases=[(b'POST / HTTP/1.1\r\nHost: pi\r\n\r\n',405),
           (b'GET /missing HTTP/1.1\r\nHost: pi\r\n\r\n',404),
           (b'GET / HTTP/9.9\r\nHost: pi\r\n\r\n',505),
           (b'GET / HTTP/1.1\r\n\r\n',400),
           (b'GET / HTTP/1.1\r\nHost: pi\r\nContent-Length: 2\r\n\r\nxx',400),
           (b'GET / HTTP/1.1\r\nHost: pi\r\nX: '+b'x'*4096,431)]
    for request,expected in cases:
        reply=raw(host,port,request)
        assert reply.startswith(f'HTTP/1.1 {expected} '.encode()),(expected,reply[:100])
    with socket.create_connection((host,port),3) as peer:
        peer.settimeout(4)
        for part in [b'G',b'ET /api/',b'v1/stats HTTP/1.1\r\n',b'Host: pi\r\n',b'\r\n']:
            peer.sendall(part)
            time.sleep(.005)
        assert peer.recv(512).startswith(b'HTTP/1.1 200 ')
    # One incomplete reader must not delay another observer; then its deadline closes it.
    with socket.create_connection((host,port),3) as slow:
        slow.settimeout(7)
        slow.sendall(b'GET / HTTP/1.1\r\nHost:')
        stats(host,port)
        started=time.monotonic()
        assert slow.recv(1)==b''
        assert time.monotonic()-started<6.5


def controls(host,audio_port,http_port):
    results=[]
    for fmt in [(3,192000,8,32,24,0x63f,48000),(12,192000,8,16,16,0x63f,48000)]:
        client=Client(host,audio_port)
        producer=None
        traffic=None
        try:
            client.command(FORMAT,fmt=fmt)
            producer=Producer(client,1,fmt,seconds=40,fragmented=True)
            wait_for(client,lambda s:s[8]>=fmt[1]*fmt[2]*fmt[3]//8*2)
            client.command(RUN)
            traffic=Traffic(host,http_port)
            data=wait_http(host,http_port,lambda d:d['stream']['state']=='playing')
            assert data['stream']['format']['channels']==8 and data['stream']['format']['rate_hz']==192000
            assert data['stream']['format']['carrier']==(fmt[0]>=10)
            assert data['diagnostics']['allocation_guard_active'] and data['diagnostics']['heap_events']=='0',data
            capacity=512*1024*1024
            assert int(data['buffers']['capacity_bytes'])==capacity,data
            rate=fmt[1]*fmt[2]*fmt[3]//8
            assert abs(data['buffers']['capacity_seconds']-capacity/rate)<.001,data
            assert 0<=data['buffers']['read_ahead_seconds']<=data['buffers']['capacity_seconds']+.001
            time.sleep(1)
            before=time.monotonic()
            paused=client.command(PAUSE)[2]
            assert time.monotonic()-before<.5, 'HTTP traffic delayed pause'
            data=wait_http(host,http_port,lambda d:d['stream']['state']=='paused')
            assert int(data['stream']['movie_pts_100ns'])==paused[3]
            carrier=int(data['diagnostics']['carrier_frames'])
            time.sleep(.65)
            later=stats(host,http_port)
            assert later['stream']['movie_pts_100ns']==data['stream']['movie_pts_100ns']
            assert int(later['diagnostics']['carrier_frames'])>carrier
            client.command(RUN)
            producer.close()
            client.command(FLUSH,generation=2)
            producer=Producer(client,2,fmt,seconds=3)
            producer.thread.join(5)
            wait_for(client,lambda s:s[4]==producer.sent)
            client.command(EOS,generation=2)
            client.command(RUN,generation=2)
            done=wait_for(client,lambda s:s[0]==2 and s[4]>0 and s[4]==s[6])
            data=wait_http(host,http_port,lambda d:d['stream']['generation']=='2' and d['transport']['crc_match'] is True)
            assert data['closed_generation']['balanced'] and done[11]==0 and done[12]==0 and done[16]==0,done
            client.command(STOP,generation=2)
            wait_http(host,http_port,lambda d:d['stream']['state']=='idle')
            results.append({'encoding':fmt[0],'requests':traffic.count,'max_wake_ns':done[13],
                            'underruns':done[11],'late_wakes':done[12],'heap_events':done[16]})
            assert not traffic.errors,traffic.errors[:3]
        finally:
            if traffic: traffic.close()
            if producer: producer.close()
            client.close()
            time.sleep(.2)
    return results


def fault_persistence(host,audio_port,http_port):
    client=Client(host,audio_port)
    producer=None
    try:
        client.command(FORMAT)
        producer=Producer(client,1,(1,48000,2,16,16,3,48000),seconds=2.2)
        producer.thread.join(5)
        client.command(RUN)
        data=wait_http(host,http_port,lambda d:d['stream']['state']=='buffering',timeout=8)
        assert data['playback_test']['current']['buffer_starvations']=='1',data
        assert not data['playback_test']['current']['healthy'],data
        client.command(STOP)
        data=wait_http(host,http_port,lambda d:d['playback_test']['last_completed'] is not None)
        assert data['playback_test']['last_completed']['buffer_starvations']=='1',data
    finally:
        if producer: producer.close()
        client.close()
    time.sleep(.2)


def occupied_clients(host,audio_port,http_port):
    # Fill all HTTP slots with incomplete headers while audio continues.
    client=Client(host,audio_port)
    producer=None
    peers=[]
    try:
        fmt=(3,192000,8,32,24,0x63f,48000)
        client.command(FORMAT,fmt=fmt)
        producer=Producer(client,1,fmt,seconds=40)
        wait_for(client,lambda s:s[8]>=fmt[1]*32*8)
        client.command(RUN)
        for _ in range(8):
            peer=socket.create_connection((host,http_port),3)
            peer.sendall(b'GET / HTTP/1.1\r\nHost: pi\r\n')
            peers.append(peer)
        time.sleep(.15)
        with socket.create_connection((host,http_port),3) as extra:
            extra.settimeout(2)
            try:
                extra.sendall(b'GET / HTTP/1.1\r\nHost: pi\r\n\r\n')
                assert not extra.recv(1), 'excess client unexpectedly acquired a slot'
            except ConnectionResetError: pass
        time.sleep(1)
        paused=client.command(PAUSE)[2]
        assert paused[11]==0 and paused[12]==0 and paused[16]==0,paused
        client.command(RUN)
        time.sleep(4.2)
        for peer in peers:
            peer.settimeout(1)
            assert peer.recv(1)==b'', 'slow client deadline not enforced'
        stats(host,http_port)
        client.command(STOP)
    finally:
        for peer in peers: peer.close()
        if producer: producer.close()
        client.close()


if __name__=='__main__':
    parser=argparse.ArgumentParser()
    parser.add_argument('--host',default='192.168.1.42')
    parser.add_argument('--audio-port',type=int,default=48210)
    parser.add_argument('--http-port',type=int,default=48211)
    parser.add_argument('--soak',type=float,default=120)
    args=parser.parse_args()
    protocol(args.host,args.http_port)
    results=controls(args.host,args.audio_port,args.http_port)
    occupied_clients(args.host,args.audio_port,args.http_port)
    traffic=Traffic(args.host,args.http_port)
    soak_output=io.StringIO()
    try:
        with contextlib.redirect_stdout(soak_output):
            soak(args.host,args.audio_port,args.soak)
    finally:
        traffic.close()
    assert not traffic.errors,traffic.errors[:3]
    fault_persistence(args.host,args.audio_port,args.http_port)
    print(json.dumps({'passed':True,'controls':results,'soak':json.loads(soak_output.getvalue()),'soak_http_requests':traffic.count,
                     'http_errors':len(traffic.errors),'intentional_starvations':1},indent=2))

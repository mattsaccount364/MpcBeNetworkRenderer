#!/usr/bin/env python3
"""Automatic headless acceptance, retained diagnostics and paced long-run test.

Synthetic TrueHD carriers contain header fixtures, not a decodable movie. This
test refuses to send them unless the daemon reports headless output.
"""
import argparse
import json
import struct
import time
from live_pi import Client, Producer, FORMAT, RUN, PAUSE, FLUSH, STOP, EOS, PROTOCOL_VERSION, wait_for
from live_http import stats, wait_http, Traffic

TRUEHD=(12,192000,8,16,16,0x63f,48000)
PCM=(1,48000,2,16,16,3,48000)

def fixture():
    data=bytearray(61440)
    struct.pack_into('<4H',data,0,0xf872,0x4e1f,0x16,61424)
    canonical=bytearray(61424)
    canonical[:4]=bytes([7,0x9e,0,3])
    canonical[20:42]=bytes([0,16,0,0,0xf8,0x72,0x6f,0xba,0,0,0,0,0,0,0,0,0,0,0,0,0x40,0x80])
    data[8:61432:2]=canonical[1::2]
    data[9:61432:2]=canonical[::2]
    return bytes(data)

def configure(client,host,http_port,fmt=TRUEHD,generation=1):
    client.command(FORMAT,generation=generation,fmt=fmt)
    data=wait_http(host,http_port,lambda d:d['stream']['output_mode']=='headless')
    assert all(h['connected'] is False for h in data['system']['hdmi']),data
    assert data['diagnostics']['injected_drift_ppm']==0,data
    return data

def controls(host,audio_port,http_port):
    before=stats(host,http_port)['connection_attempts']['rejected']
    client=Client(host,audio_port,verification=False)
    producer=None
    try:
        client.command(13,fmt=(99,48000,2,16,16,3,48000),error=2)
        data=wait_http(host,http_port,lambda d:int(d['connection_attempts']['rejected'])>int(before))
        assert data['connection_attempts']['recent'][-1]['stage']=='probe',data
        client.command(13,fmt=TRUEHD)
        configure(client,host,http_port)
        producer=Producer(client,1,TRUEHD,seconds=40,fragmented=True,payload=fixture())
        wait_for(client,lambda s:s[8]>=2*3072000)
        client.command(RUN)
        time.sleep(.8)
        data=wait_http(host,http_port,lambda d:d['stream']['codec']['atmos'] is True)
        assert data['stream']['codec']['name']=='Dolby TrueHD',data
        assert data['playback_test']['current']['healthy'],data
        assert data['playback_test']['current']['minimum_running_buffer_seconds'] is not None,data
        client.command(PAUSE)
        paused=wait_http(host,http_port,lambda d:d['stream']['state']=='paused')
        time.sleep(.7)
        later=stats(host,http_port)
        assert later['stream']['movie_pts_100ns']==paused['stream']['movie_pts_100ns']
        assert int(later['playback_test']['current']['played_ns'])-int(paused['playback_test']['current']['played_ns'])<100000000
        assert int(later['diagnostics']['carrier_frames'])>int(paused['diagnostics']['carrier_frames'])
        client.command(RUN)
        producer.close()
        client.command(FLUSH,generation=2)
        producer=Producer(client,2,TRUEHD,seconds=3,payload=fixture())
        producer.thread.join(5)
        assert not producer.failed,producer.failed
        wait_for(client,lambda s:s[4]==producer.sent)
        client.command(EOS,generation=2)
        client.command(RUN,generation=2)
        done=wait_for(client,lambda s:s[0]==2 and s[4]>0 and s[4]==s[6])
        assert done[14]==done[15] and done[11]==0 and done[16]==0,done
        client.command(STOP,generation=2)
        data=wait_http(host,http_port,lambda d:d['stream']['output_mode']=='none' and d['playback_test']['last_completed'] is not None)
        result=data['playback_test']['last_completed']
        assert result['healthy'] and result['balanced'] and result['eos_received'],result
        assert int(result['accepted_bytes'])==int(result['consumed_bytes'])+int(result['discarded_bytes']),result
        assert int(result['discarded_bytes'])>0,result
        client.close()
        wait_http(host,http_port,lambda d:not d['stream']['connected'])
        assert stats(host,http_port)['playback_test']['last_completed']==result
        return result
    finally:
        if producer: producer.close()
        client.close()

def failures(host,audio_port,http_port):
    # A bad record before Run must not disappear from the movie-test summary.
    client=Client(host,audio_port,verification=False)
    producer=None
    try:
        configure(client,host,http_port,PCM)
        peer=client.data_socket(1)
        header=bytearray(64)
        struct.pack_into('<IHHQQqII',header,0,0x31414e4d,PROTOCOL_VERSION,0x100,1,999,0,4,0)
        struct.pack_into('<Q',header,40,client.connection)
        peer.sendall(header+bytes(4)); peer.close()
        wait_for(client,lambda s:s[27]==1)
        data=wait_http(host,http_port,lambda d:d['stream']['state']=='error')
        assert data['diagnostics']['output_error']['code']==1,data
        client.command(RUN,error=1)
        client.command(STOP)
    finally:
        if producer: producer.close()
        client.close()
    time.sleep(.25)
    client=Client(host,audio_port,verification=False)
    producer=None
    try:
        configure(client,host,http_port,PCM)
        producer=Producer(client,1,PCM,seconds=2.2)
        producer.thread.join(5)
        client.command(RUN)
        wait_for(client,lambda s:s[0]==9,timeout=8)
        data=wait_http(host,http_port,lambda d:d['playback_test']['current'] and d['playback_test']['current']['buffer_starvations']=='1')
        assert not data['playback_test']['current']['healthy'],data
        assert data['stream']['state']=='buffering',data
        client.command(STOP)
    finally:
        if producer: producer.close()
        client.close()
    time.sleep(.25)
    client=Client(host,audio_port,verification=False)
    producer=None
    try:
        configure(client,host,http_port,PCM)
        producer=Producer(client,1,PCM,seconds=40)
        wait_for(client,lambda s:s[8]>=2*192000)
        client.command(RUN)
        wait_http(host,http_port,lambda d:d['stream']['state']=='playing')
        client.close()
        data=wait_http(host,http_port,lambda d:not d['stream']['connected'] and d['playback_test']['last_completed'] is not None)
        result=data['playback_test']['last_completed']
        assert result['unexpected_disconnects']=='1' and not result['healthy'],result
        return {'intentional_preroll_data_errors':1,'intentional_starvations':1,'intentional_disconnects':1}
    finally:
        if producer: producer.close()
        client.close()

def soak(host,audio_port,http_port,seconds):
    client=Client(host,audio_port,verification=False)
    producer=traffic=None
    try:
        configure(client,host,http_port)
        producer=Producer(client,1,TRUEHD,seconds=seconds+30,payload=fixture())
        wait_for(client,lambda s:s[8]>=3072000*8)
        client.command(RUN)
        traffic=Traffic(host,http_port)
        started=time.monotonic(); stalled=False; progress=started
        while time.monotonic()-started<seconds:
            time.sleep(.2)
            state=client.status
            assert state[0]==3 and state[11]==0 and state[27]==0 and state[16]==0,state
            if not stalled and time.monotonic()-started>min(10,seconds/4):
                producer.delivery_enabled.clear(); time.sleep(2); producer.delivery_enabled.set(); stalled=True
            if time.monotonic()-progress>=60:
                progress=time.monotonic()
                print(json.dumps({'progress_seconds':round(progress-started),'consumed_bytes':state[6],'underruns':state[11],'heap_events':state[16]}),flush=True)
        assert not producer.failed,producer.failed
        producer.close()
        client.command(STOP)
        data=wait_http(host,http_port,lambda d:d['playback_test']['last_completed'] is not None)
        result=data['playback_test']['last_completed']
        assert result['healthy'] and result['balanced'],result
        assert not traffic.errors,traffic.errors[:3]
        assert data['diagnostics']['allocation_guard_active'] and data['diagnostics']['heap_events']=='0',data
        return {'passed':True,'duration_seconds':round(time.monotonic()-started,3),'http_requests':traffic.count,'http_errors':len(traffic.errors),'network_stall_seconds':2,'summary':result}
    finally:
        if traffic: traffic.close()
        if producer: producer.close()
        client.close()

if __name__=='__main__':
    parser=argparse.ArgumentParser()
    parser.add_argument('--host',default='192.168.1.42')
    parser.add_argument('--audio-port',type=int,default=48210)
    parser.add_argument('--http-port',type=int,default=48211)
    parser.add_argument('--soak',type=float,default=0)
    args=parser.parse_args()
    if args.soak: result=soak(args.host,args.audio_port,args.http_port,args.soak)
    else:
        result={'passed':True,'controls':controls(args.host,args.audio_port,args.http_port),'failures':failures(args.host,args.audio_port,args.http_port)}
    print(json.dumps(result,indent=2),flush=True)

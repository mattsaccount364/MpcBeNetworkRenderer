"""Pi resumption: committed offsets, partial records, starvation and idempotence."""
import json,socket,struct,time
from live_pi import Client,packet,receive,FORMAT,RUN,FLUSH,STOP,EOS,PROTOCOL_VERSION,wait_for
from live_http import stats,wait_http

HOST='192.168.1.42';PORT=48210;HTTP=48211
FMT=(12,192000,8,16,16,0x63f,48000)
RATE=3072000

def send_records(client,offset,amount,generation=1,partial=False):
    peer=client.data_socket(generation)
    pattern=bytes(range(256))*240
    end=offset+amount
    while offset<end:
        size=min(61440,end-offset)
        header=bytearray(64)
        struct.pack_into('<IHHQQqIIQ',header,0,0x31414e4d,PROTOCOL_VERSION,0x100,generation,offset,offset//16*10000000//192000,size,0,client.connection)
        peer.sendall(header+pattern[:size]);offset+=size
    if partial:
        header=bytearray(64)
        struct.pack_into('<IHHQQqIIQ',header,0,0x31414e4d,PROTOCOL_VERSION,0x100,generation,offset,offset//16*10000000//192000,61440,0,client.connection)
        peer.sendall(header+pattern[:1234])
    return peer,end

def scenario(seconds,outage,silent=False):
    client=Client(HOST,PORT,verification=True);peer=None
    try:
        client.command(FORMAT,fmt=FMT)
        wait_http(HOST,HTTP,lambda d:d['stream']['output_mode']=='verification')
        peer,end=send_records(client,0,int(seconds*RATE),partial=True)
        wait_for(client,lambda s:s[4]==end)
        client.command(RUN);time.sleep(.2)
        session=client.session
        if silent:
            # Block heartbeats while leaving both sockets open. A normal
            # close takes a different path through the server's control loop.
            with client.lock:time.sleep(outage)
        client.close();peer.close();peer=None
        if not silent:time.sleep(outage)
        disconnected=stats(HOST,HTTP)
        assert disconnected['stream']['session']==str(session) and not disconnected['stream']['control_connected'],disconnected
        assert int(disconnected['transport']['accepted_bytes'])==end,disconnected
        if silent:
            assert disconnected['stream']['state']=='playing',disconnected
            assert (outage-1)*RATE<int(disconnected['transport']['consumed_bytes'])<end,disconnected
        if outage>seconds:assert disconnected['stream']['state']=='buffering',disconnected
        client=Client(HOST,PORT,verification=True,session=session,connection=2,resume=True)
        assert client.status[4]==end,client.status
        peer,total=send_records(client,end,3*RATE)
        wait_for(client,lambda s:s[4]==total)
        client.command(EOS,values=(total,))
        done=wait_for(client,lambda s:s[0]==2 and s[6]==total,timeout=14)
        assert done[14]==done[15] and done[11]==0 and done[27]==0 and done[16]==0,done
        # An obsolete media attachment cannot displace the recovered stream.
        with socket.create_connection((HOST,PORT),3) as stale:
            stale.sendall(packet(1,session=session,values=(2,),connection=1))
            response=receive(stale,384)
            assert struct.unpack_from('<I',response,32)[0]!=0
        assert client.command(9)[2][6]==total
        # Replay a completed Flush RPC after new data arrived: it must not flush twice.
        client.command(FLUSH,generation=2)
        request_id=client.sequence
        peer.close();peer,total2=send_records(client,0,RATE,generation=2)
        wait_for(client,lambda s:s[4]==total2)
        with client.lock:client.socket.sendall(packet(FLUSH,request_id,session,2,connection=2))
        assert client._wait(request_id)[1]==0
        assert client.command(9,generation=2)[2][4]==total2
        client.command(EOS,generation=2,values=(total2,));client.command(RUN,generation=2)
        final=wait_for(client,lambda s:s[0]==2 and s[6]==total2,timeout=5)
        assert final[14]==final[15] and final[16]==0,final
        client.command(STOP,generation=2)
        summary=wait_http(HOST,HTTP,lambda d:d['playback_test']['last_completed'] is not None)['playback_test']['last_completed']
        assert summary['balanced'] and summary['data_errors']=='0',summary
        return {'initial_seconds':seconds,'outage_seconds':outage,'crc_match':True,'heap_events':final[16],'summary':summary}
    finally:
        if peer:peer.close()
        client.close()

if __name__=='__main__':
    results=[]
    for values in [(6,2),(2.2,4)]:
        results.append(scenario(*values));time.sleep(.2)
    print(json.dumps({'passed':True,'scenarios':results},indent=2))

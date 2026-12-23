"""Loopback-only fault injection; never changes network-interface settings."""
import random, selectors, socket, struct, threading, time

class Proxy:
    def __init__(self,host='192.168.1.42',remote_port=48210,port=0,admin_port=0,
                 fragment=False,jitter=0,seed=1):
        self.host,self.remote_port=host,remote_port
        self.lock=threading.Lock();self.pairs=[];self.blocked_until=0;self.stopping=threading.Event()
        self.fragment,self.jitter,self.seed=fragment,jitter,seed
        self.media_paused_until=self.silent_until=0
        self.listener=self.listen(port);self.admin=self.listen(admin_port)
        self.port=self.listener.getsockname()[1];self.admin_port=self.admin.getsockname()[1]
        self.threads=[]
        for method in [self.accept,self.commands]:
            thread=threading.Thread(target=method,daemon=True);thread.start();self.threads.append(thread)
    @staticmethod
    def listen(port):
        sock=socket.socket();sock.setsockopt(socket.SOL_SOCKET,socket.SO_REUSEADDR,1)
        sock.bind(('127.0.0.1',port));sock.listen(16);sock.settimeout(.1);return sock
    def cut(self,seconds,media_only=False):
        with self.lock:
            if not media_only:self.blocked_until=time.monotonic()+seconds
            for a,b,role in list(self.pairs):
                if not media_only or role==2:
                    for sock in [a,b]:
                        try:sock.shutdown(socket.SHUT_RDWR)
                        except OSError:pass
                        sock.close()
    def pause_media(self,seconds):
        """Hold media delivery without disturbing the control connection."""
        with self.lock:self.media_paused_until=time.monotonic()+seconds
    def silence(self,seconds):
        """Stop forwarding both ways without giving either endpoint a FIN or reset."""
        with self.lock:self.silent_until=time.monotonic()+seconds
    def accept(self):
        while not self.stopping.is_set():
            try:peer,_=self.listener.accept()
            except (socket.timeout,OSError):continue
            if time.monotonic()<self.blocked_until:peer.close();continue
            threading.Thread(target=self.relay,args=(peer,),daemon=True).start()
    def relay(self,peer):
        remote=None;pair=None
        try:
            # Don't let a retry through to the Pi during the outage. Never
            # forward a stale hello after the client has given up on it.
            remaining=self.silent_until-time.monotonic()
            if remaining>0:
                self.stopping.wait(remaining)
                return
            peer.settimeout(2);hello=bytearray()
            while len(hello)<384:
                part=peer.recv(384-len(hello))
                if not part:return
                hello.extend(part)
            role=struct.unpack_from('<Q',hello,80)[0]
            rng=random.Random(self.seed)
            remote=socket.create_connection((self.host,self.remote_port),2)
            for sock in [peer,remote]:sock.setsockopt(socket.IPPROTO_TCP,socket.TCP_NODELAY,1);sock.settimeout(20 if role==2 else 2)
            remote.sendall(hello);pair=(peer,remote,role)
            with self.lock:self.pairs.append(pair)
            selector=selectors.DefaultSelector();selector.register(peer,selectors.EVENT_READ,remote);selector.register(remote,selectors.EVENT_READ,peer)
            try:
                while not self.stopping.is_set():
                    for key,_ in selector.select(.05):
                        remaining=self.silent_until-time.monotonic()
                        if remaining>0:
                            self.stopping.wait(remaining)
                            break
                        if role==2 and key.fileobj is peer and time.monotonic()<self.media_paused_until:
                            self.stopping.wait(.01)
                            continue
                        data=key.fileobj.recv(65536)
                        if not data:return
                        if role==2 and key.fileobj is peer and self.fragment:
                            at=0
                            while at<len(data):
                                count=rng.randint(1,8192)
                                key.data.sendall(data[at:at+count]);at+=count
                            # Python's high-resolution sleep avoids Event.wait's
                            # ~15ms Windows timeout rounding at sub-ms jitter.
                            if self.jitter:time.sleep(rng.uniform(0,self.jitter))
                        else:key.data.sendall(data)
            finally:selector.close()
        except OSError:pass
        finally:
            with self.lock:
                if pair in self.pairs:self.pairs.remove(pair)
            peer.close()
            if remote:remote.close()
    def commands(self):
        while not self.stopping.is_set():
            try:peer,_=self.admin.accept()
            except (socket.timeout,OSError):continue
            with peer:
                peer.settimeout(2)
                try:
                    text=peer.recv(128).decode().strip().split()
                    if text[0]=='CUT':self.cut(float(text[1]))
                    elif text[0]=='SILENT':self.silence(float(text[1]))
                    elif text[0]=='MEDIA':self.cut(0,True)
                    else:raise ValueError(text)
                    peer.sendall(b'OK\n')
                except (OSError,ValueError,IndexError):pass
    def close(self):
        self.stopping.set();self.cut(0);self.listener.close();self.admin.close()
        for thread in self.threads:thread.join(2)

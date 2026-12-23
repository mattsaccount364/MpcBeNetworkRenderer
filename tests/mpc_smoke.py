#!/usr/bin/env python3
"""Play the test WAV through a private portable copy of installed MPC-BE 1.9.2.

Uses the registered renderer. Temporarily overrides only its endpoint values,
restores them in finally, and does not open media in the user's existing player.
The Pi binary event log is the independent confirmation of consumed bytes/EOF.
"""
import argparse
import ctypes
from ctypes import wintypes
import os
import shutil
import subprocess
import time
import threading
import winreg
from pathlib import Path

parser=argparse.ArgumentParser()
parser.add_argument('--host',default='192.168.1.42')
parser.add_argument('--port',type=int,default=48210)
parser.add_argument('--controls',action='store_true',help='exercise MPC-BE WM_COPYDATA remote-control API')
parser.add_argument('--headless',action='store_true',help='use ordinary HDMI settings to test automatic headless acceptance')
parser.add_argument('--renderer-dll',help='temporarily load this test renderer; restore the previous COM path afterward')
parser.add_argument('--network-recovery',action='store_true',help='use generated video/PCM AVI and a loopback fault proxy')
args=parser.parse_args()
proxy=None
if args.network_recovery:
    from fault_proxy import Proxy
    proxy=Proxy(remote_port=args.port)
    args.host='127.0.0.1';args.port=proxy.port
user32=ctypes.WinDLL('user32',use_last_error=True)
user32.CreateWindowExW.restype=wintypes.HWND
user32.CreateWindowExW.argtypes=[wintypes.DWORD,wintypes.LPCWSTR,wintypes.LPCWSTR,wintypes.DWORD,
                               ctypes.c_int,ctypes.c_int,ctypes.c_int,ctypes.c_int,wintypes.HWND,wintypes.HMENU,wintypes.HINSTANCE,ctypes.c_void_p]
sink=[]
ready=threading.Event()
def sink_loop():
    window=user32.CreateWindowExW(0,'STATIC','MPC test API sink',0,0,0,0,0,wintypes.HWND(-3),None,None,None)
    sink.append(window)
    ready.set()
    message=wintypes.MSG()
    while user32.GetMessageW(ctypes.byref(message),None,0,0)>0:
        user32.TranslateMessage(ctypes.byref(message))
        user32.DispatchMessageW(ctypes.byref(message))
threading.Thread(target=sink_loop,daemon=True).start()
assert ready.wait(3) and sink[0], 'Could not create API sink'
def api_window(pid):
    windows=[]
    callback_type=ctypes.WINFUNCTYPE(wintypes.BOOL,wintypes.HWND,wintypes.LPARAM)
    def visit(window,_):
        owner=wintypes.DWORD()
        user32.GetWindowThreadProcessId(window,ctypes.byref(owner))
        name=ctypes.create_unicode_buffer(128)
        user32.GetClassNameW(window,name,128)
        if owner.value==pid and name.value=='MPC-BE':
            windows.append(window)
        return True
    user32.EnumWindows(callback_type(visit),0)
    assert len(windows)==1, windows
    return windows[0]
def command(window,kind,text=''):
    class CopyData(ctypes.Structure):
        _fields_=[('kind',ctypes.c_size_t),('size',wintypes.DWORD),('data',ctypes.c_void_p)]
    data=ctypes.create_unicode_buffer(text)
    packet=CopyData(kind,ctypes.sizeof(data),ctypes.cast(data,ctypes.c_void_p))
    reply=ctypes.c_size_t()
    user32.SendMessageTimeoutW.argtypes=[wintypes.HWND,wintypes.UINT,wintypes.WPARAM,wintypes.LPARAM,wintypes.UINT,wintypes.UINT,ctypes.POINTER(ctypes.c_size_t)]
    assert user32.SendMessageTimeoutW(window,0x4a,sink[0],ctypes.addressof(packet),2,10000,ctypes.byref(reply)), ctypes.get_last_error()
    assert reply.value, 'Player rejected API command'
root=Path(__file__).resolve().parent.parent
folder=root/'build'/'mpc-smoke'
folder.mkdir(parents=True,exist_ok=True)
player=folder/'mpc-be64.exe'
shutil.copy2(r'C:\Program Files\MPC-BE x64\mpc-be64.exe',player)
(folder/'mpc-be64.ini').write_text('[Settings]\n[Audio]\nAudioRenderer=@device:sw:{E0F158E1-CB04-11D0-BD4E-00A0C911CE86}\\{3A260AF5-04E6-4B41-9907-202E8FC61AC5}\n',encoding='utf-16')
wav=root/'build'/'channel-test-7.1.wav'
if args.network_recovery:
    subprocess.run([os.sys.executable,str(root/'tests/make_av_test.py')],check=True)
    wav=root/'build/network-recovery-test.avi'
assert wav.exists(), 'Run make_channel_test.py first'
values={'Host':(args.host,winreg.REG_SZ),'Port':(args.port,winreg.REG_DWORD),'Verification':(int(not args.headless),winreg.REG_DWORD)}
with winreg.CreateKey(winreg.HKEY_CURRENT_USER,r'Software\MpcNetworkAudio') as key:
    previous={}
    for name in values:
        try: previous[name]=winreg.QueryValueEx(key,name)
        except FileNotFoundError: previous[name]=None
    process=None
    renderer_key=None;renderer_previous=None
    try:
        if args.renderer_dll:
            renderer_key=winreg.OpenKey(winreg.HKEY_CURRENT_USER,r'Software\Classes\CLSID\{3a260af5-04e6-4b41-9907-202e8fc61ac5}\InprocServer32',0,winreg.KEY_READ|winreg.KEY_SET_VALUE)
            renderer_previous=winreg.QueryValueEx(renderer_key,'')
            winreg.SetValueEx(renderer_key,'',0,winreg.REG_SZ,str(Path(args.renderer_dll).resolve()))
        for name,(value,kind) in values.items(): winreg.SetValueEx(key,name,0,kind,value)
        startup=subprocess.STARTUPINFO()
        startup.dwFlags=subprocess.STARTF_USESHOWWINDOW
        startup.wShowWindow=0
        start=time.monotonic()
        (folder/'renderer-trace.txt').write_text('')
        env=dict(os.environ,MPC_NETWORK_AUDIO_TRACE=str(folder/'renderer-trace.txt'))
        process=subprocess.Popen([str(player),str(wav),'/new','/minimized','/nofocus','/play','/close',
                                  '/audiorenderer','MPC Network Audio Renderer','/slave',str(sink[0])],startupinfo=startup,env=env)
        if args.network_recovery:
            from live_http import wait_http,stats
            live=wait_http('192.168.1.42',48211,lambda d:d['stream']['state']=='playing',timeout=15)
            session=live['stream']['session'];resumptions=int(live['stream']['resumptions'])
            time.sleep(2);proxy.cut(3);time.sleep(7)
            live=wait_http('192.168.1.42',48211,lambda d:d['stream']['state']=='playing' and int(d['stream']['resumptions'])>resumptions,timeout=8)
            assert live['stream']['session']==session,live
            proxy.cut(14);time.sleep(19)
            live=wait_http('192.168.1.42',48211,lambda d:d['stream']['state']=='playing',timeout=8)
            assert live['stream']['session']==session and live['transport']['data_errors']=='0',live
        if args.controls:
            time.sleep(4)
            window=api_window(process.pid)
            command(window,0xA0000005)
            time.sleep(.3)
            command(window,0xA0000004)
            for target in [3,18,1]:
                time.sleep(.6)
                command(window,0xA0002000,str(target))
            time.sleep(.6)
            command(window,0xA0000005)
            command(window,0xA0002000,'10')
            time.sleep(.3)
            command(window,0xA0000004)
            time.sleep(.6)
            command(window,0xA0002000,'20')
        result=process.wait(timeout=90 if args.network_recovery else 45)
        elapsed=time.monotonic()-start
        assert result==0 and (5 if args.controls else 23)<elapsed<(85 if args.network_recovery else 40), (result,elapsed)
        trace=(folder/'renderer-trace.txt').read_text()
        assert 'configure: ok' in trace and 'eos: ok' in trace and 'run: ok' in trace, trace
        if args.controls:
            assert trace.count('new segment: ok')>=5 and trace.count('resume after flush: ok')>=3, trace
            print(f'MPC-BE API pause/resume, forward/backward/paused seeks passed; normal EOF after {elapsed:.3f}s.')
        else:
            print(f'MPC-BE exited normally after {elapsed:.3f}s'+(' after short/long network interruptions with video and PCM.' if args.network_recovery else '.'))
    finally:
        if process and process.poll() is None:
            process.terminate()
            process.wait(5)
        for name,saved in previous.items():
            if saved is None:
                try: winreg.DeleteValue(key,name)
                except FileNotFoundError: pass
            else: winreg.SetValueEx(key,name,0,saved[1],saved[0])
        if renderer_key:
            if renderer_previous:winreg.SetValueEx(renderer_key,'',0,renderer_previous[1],renderer_previous[0])
            renderer_key.Close()
        if proxy:proxy.close()

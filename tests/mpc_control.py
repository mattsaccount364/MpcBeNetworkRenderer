"""Private MPC-BE instance and scoped, recoverable test-renderer registration."""
import contextlib
import atexit
import ctypes
from ctypes import wintypes
import json
import os
from pathlib import Path
import shutil
import subprocess
import threading
import winreg

CLSID = r'Software\Classes\CLSID\{3a260af5-04e6-4b41-9907-202e8fc61ac5}\InprocServer32'
SETTINGS = r'Software\MpcNetworkAudio'
API_PLAY, API_PAUSE, API_STOP, API_SEEK = 0xA0000004, 0xA0000005, 0xA0000006, 0xA0002000
user32 = ctypes.WinDLL('user32', use_last_error=True)
user32.CreateWindowExW.restype = wintypes.HWND
user32.CreateWindowExW.argtypes = [wintypes.DWORD,wintypes.LPCWSTR,wintypes.LPCWSTR,wintypes.DWORD,
    ctypes.c_int,ctypes.c_int,ctypes.c_int,ctypes.c_int,wintypes.HWND,wintypes.HMENU,wintypes.HINSTANCE,ctypes.c_void_p]
_sink, _ready = [], threading.Event()


def acquire_run_lock():
    kernel=ctypes.WinDLL('kernel32',use_last_error=True)
    kernel.CreateMutexW.argtypes=[ctypes.c_void_p,wintypes.BOOL,wintypes.LPCWSTR]
    kernel.CreateMutexW.restype=wintypes.HANDLE
    ctypes.set_last_error(0)
    handle=kernel.CreateMutexW(None,False,'Local\\MpcNetworkAudioIntegrity')
    if not handle or ctypes.get_last_error()==183:
        if handle:kernel.CloseHandle(wintypes.HANDLE(handle))
        raise RuntimeError('An integrity test run is already active')
    atexit.register(kernel.CloseHandle,wintypes.HANDLE(handle))


def recover_previous(root):
    kernel=ctypes.WinDLL('kernel32',use_last_error=True)
    kernel.OpenProcess.argtypes=[wintypes.DWORD,wintypes.BOOL,wintypes.DWORD]
    kernel.OpenProcess.restype=wintypes.HANDLE
    kernel.QueryFullProcessImageNameW.argtypes=[wintypes.HANDLE,wintypes.DWORD,wintypes.LPWSTR,ctypes.POINTER(wintypes.DWORD)]
    for journal in Path(root).glob('*/*/registry-restore.json'):
        pidfile=journal.parent/'player-process.json'
        if pidfile.exists():
            saved=json.loads(pidfile.read_text())
            handle=kernel.OpenProcess(0x1000|0x100000|1,False,saved['pid'])
            if handle:
                try:
                    path=ctypes.create_unicode_buffer(32768);size=wintypes.DWORD(len(path))
                    if kernel.QueryFullProcessImageNameW(handle,0,path,ctypes.byref(size)):
                        expected=str((journal.parent/'mpc-be64.exe').resolve())
                        if os.path.normcase(path.value)==os.path.normcase(expected):
                            kernel.TerminateProcess(wintypes.HANDLE(handle),1)
                            kernel.WaitForSingleObject(wintypes.HANDLE(handle),5000)
                finally:kernel.CloseHandle(wintypes.HANDLE(handle))
            pidfile.unlink()
        restore(journal)


def _sink_loop():
    window = user32.CreateWindowExW(0, 'STATIC', 'Integrity test API sink', 0, 0,0,0,0,
                                  wintypes.HWND(-3), None,None,None)
    _sink.append(window); _ready.set()
    message = wintypes.MSG()
    while user32.GetMessageW(ctypes.byref(message),None,0,0) > 0:
        user32.TranslateMessage(ctypes.byref(message)); user32.DispatchMessageW(ctypes.byref(message))


def api_window(pid):
    windows = []
    callback_type = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)
    def visit(window, _):
        owner = wintypes.DWORD()
        user32.GetWindowThreadProcessId(window, ctypes.byref(owner))
        name = ctypes.create_unicode_buffer(128)
        user32.GetClassNameW(window,name,128)
        if owner.value == pid and name.value == 'MPC-BE': windows.append(window)
        return True
    user32.EnumWindows(callback_type(visit),0)
    assert len(windows)==1, ('private player window not found',pid,windows)
    return windows[0]


def command(pid, kind, text=''):
    if not _ready.is_set():
        threading.Thread(target=_sink_loop,daemon=True).start()
        assert _ready.wait(3) and _sink[0]
    class CopyData(ctypes.Structure):
        _fields_=[('kind',ctypes.c_size_t),('size',wintypes.DWORD),('data',ctypes.c_void_p)]
    data=ctypes.create_unicode_buffer(text)
    packet=CopyData(kind,ctypes.sizeof(data),ctypes.cast(data,ctypes.c_void_p))
    reply=ctypes.c_size_t()
    user32.SendMessageTimeoutW.argtypes=[wintypes.HWND,wintypes.UINT,wintypes.WPARAM,wintypes.LPARAM,
                                       wintypes.UINT,wintypes.UINT,ctypes.POINTER(ctypes.c_size_t)]
    assert user32.SendMessageTimeoutW(api_window(pid),0x4a,_sink[0],ctypes.addressof(packet),2,10000,ctypes.byref(reply)), ctypes.get_last_error()
    assert reply.value, 'private player rejected API command'


def _read(key, name):
    try: return list(winreg.QueryValueEx(key,name))
    except FileNotFoundError: return None


def registered_renderer():
    with winreg.OpenKey(winreg.HKEY_CURRENT_USER,CLSID) as key:
        return Path(winreg.QueryValueEx(key,'')[0])


def restore(journal):
    journal=Path(journal)
    if not journal.exists(): return
    saved=json.loads(journal.read_text())
    for path, values in saved.items():
        with winreg.CreateKey(winreg.HKEY_CURRENT_USER,path) as key:
            for name, item in values.items():
                # Preserve any deliberate concurrent user change.
                if _read(key,name) != item['temporary']: continue
                if item['previous'] is None:
                    try: winreg.DeleteValue(key,name)
                    except FileNotFoundError: pass
                else: winreg.SetValueEx(key,name,0,item['previous'][1],item['previous'][0])
    journal.unlink()


@contextlib.contextmanager
def private_player(folder, renderer, host, port, verification=True):
    # Recheck immediately before each temporary registration override, including
    # when the user opened MPC-BE after the suite's initial preflight.
    running=subprocess.check_output(['tasklist','/FI','IMAGENAME eq mpc-be64.exe','/FO','CSV','/NH'],text=True)
    if 'mpc-be64.exe' in running.lower():
        raise RuntimeError('MPC-BE is open; refusing temporary renderer/settings changes')
    folder=Path(folder);folder.mkdir(parents=True,exist_ok=True)
    journal=folder/'registry-restore.json'
    restore(journal)
    player=folder/'mpc-be64.exe'
    shutil.copy2(r'C:\Program Files\MPC-BE x64\mpc-be64.exe',player)
    (folder/'mpc-be64.ini').write_text(
        '[Settings]\n[Audio]\nVolume=100\nMute=0\nAudioMixer=0\nAudioAutoVolumeControl=0\nAudioGain=0\n'
        'AudioRenderer=@device:sw:{E0F158E1-CB04-11D0-BD4E-00A0C911CE86}\\{3A260AF5-04E6-4B41-9907-202E8FC61AC5}\n'
        '[Filters\\MPC Audio Decoder]\nSPDIF_ac3=1\nHDMI_eac3=1\nHDMI_truehd=1\nSPDIF_dts=1\nHDMI_dtshd=1\n',encoding='utf-16')
    values={SETTINGS:{'Host':[host,winreg.REG_SZ], 'Port':[port,winreg.REG_DWORD],
                      'Verification':[int(verification),winreg.REG_DWORD]},
            CLSID:{'':[str(Path(renderer).resolve()),winreg.REG_SZ]}}
    saved={}
    for path, changes in values.items():
        with winreg.CreateKey(winreg.HKEY_CURRENT_USER,path) as key:
            saved[path]={name:{'previous':_read(key,name),'temporary':value} for name,value in changes.items()}
    journal.write_text(json.dumps(saved,indent=2))
    try:
        for path, changes in values.items():
            with winreg.CreateKey(winreg.HKEY_CURRENT_USER,path) as key:
                for name,(value,kind) in changes.items(): winreg.SetValueEx(key,name,0,kind,value)
        yield player
    finally: restore(journal)


def launch(player, media, capture=None, digest=False):
    if not _ready.is_set():
        threading.Thread(target=_sink_loop,daemon=True).start()
        assert _ready.wait(3) and _sink[0]
    startup=subprocess.STARTUPINFO();startup.dwFlags=subprocess.STARTF_USESHOWWINDOW;startup.wShowWindow=0
    env=dict(os.environ, MPC_NETWORK_AUDIO_TRACE=str(Path(player).parent/'renderer-trace.txt'))
    env.pop('MPC_NETWORK_AUDIO_CAPTURE',None);env.pop('MPC_NETWORK_AUDIO_CAPTURE_DIGEST',None)
    if capture: env['MPC_NETWORK_AUDIO_CAPTURE']=str(capture)
    if digest: env['MPC_NETWORK_AUDIO_CAPTURE_DIGEST']='1'
    process=subprocess.Popen([str(player),str(media),'/new','/minimized','/nofocus','/play','/close',
                             '/audiorenderer','MPC Network Audio Renderer','/slave',str(_sink[0])],env=env,startupinfo=startup)
    (Path(player).parent/'player-process.json').write_text(json.dumps({'pid':process.pid}))
    return process

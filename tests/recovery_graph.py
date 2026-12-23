"""Actual DirectShow renderer through a loopback disconnect proxy."""
import json,subprocess,sys,time
from pathlib import Path
from fault_proxy import Proxy
from live_http import stats
root=Path(__file__).resolve().parent.parent
proxy=Proxy()
try:
    mode='--lease-recovery' if '--lease' in sys.argv else '--recovery'
    result=subprocess.run([str(root/'out/x64/Release/RendererTests.exe'),mode,str(root/'out/x64/Release/NetworkAudioRenderer.ax'),'127.0.0.1',str(proxy.port),str(proxy.admin_port)],timeout=140)
    assert result.returncode==0,result.returncode
    time.sleep(.8)
    data=stats('192.168.1.42',48211)
    assert data['diagnostics']['heap_events']=='0',data
    assert data['diagnostics']['underruns']=='0',data
    assert data['transport']['data_errors']=='0',data
    assert data['closed_generation']['balanced'],data
    print(json.dumps({'passed':True,'stream':data['stream'],'movie_test':data['playback_test'],'diagnostics':data['diagnostics']},indent=2))
finally:proxy.close()

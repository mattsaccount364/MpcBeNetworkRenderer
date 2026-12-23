"""Native Pi fault backends plus the real Windows DirectShow graph."""
import json,subprocess,time,os
from pathlib import Path
from live_http import stats
root=Path(__file__).resolve().parent.parent
manifest=json.loads((root/'build/pi-build.json').read_text(encoding='utf-8-sig'))
base='/home/matthew/build/mpc-network-audio/'+manifest['build_id']
ssh=['ssh','-i',manifest['config']['identity'],'-o','IdentitiesOnly=yes','-o','BatchMode=yes','-o','StrictHostKeyChecking=yes',manifest['config']['pi_user']+'@'+manifest['config']['pi_host']]
results=[]
for fault in os.environ.get('MPC_TEST_FAULTS','eagain,eintr,suspend,xrun,disconnect').split(','):
    script="""import os,subprocess,time
from pathlib import Path
base=Path(%r)
env=dict(os.environ,LD_PRELOAD=str(base/'liballoc_guard.so'))
with open(base/'output-fault.log','ab') as log:
 p=subprocess.Popen([str(base/'mpc-network-audio'),'--relaxed','--port','48214','--http-port','48215','--verify-fault',%r],stdin=subprocess.DEVNULL,stdout=log,stderr=log,env=env,start_new_session=True)
 time.sleep(.3)
 if p.poll() is not None:raise RuntimeError('Fault daemon failed to start')
 print(p.pid)
"""%(base,fault)
    pid=int(subprocess.check_output(ssh+['python3','-'],input=script,text=True).strip())
    try:
        result=subprocess.run([str(root/'out/x64/Release/RendererTests.exe'),'--output-recovery',str(root/'out/x64/Release/NetworkAudioRenderer.ax'),manifest['config']['pi_host'],'48214'],timeout=30)
        assert result.returncode==0,(fault,result.returncode)
        time.sleep(.7)
        data=stats(manifest['config']['pi_host'],48215)
        assert data['diagnostics']['heap_events']=='0',data
        assert data['closed_generation']['balanced'],data
        summary=data['playback_test']['last_completed']
        assert summary and int(summary['consumed_bytes'])>192000,data
        results.append({'fault':fault,'summary':summary,'lifetime':data['diagnostics']['lifetime']})
    finally:
        stop="""import os,signal
from pathlib import Path
p=Path('/proc/%d/cmdline')
if p.exists() and p.read_bytes().split(bytes([0]))[0]==%r.encode():os.kill(%d,signal.SIGTERM)
"""%(pid,base+'/mpc-network-audio',pid)
        subprocess.run(ssh+['python3','-'],input=stop,text=True,check=True)
        time.sleep(.3)
print(json.dumps({'passed':True,'faults':results},indent=2))

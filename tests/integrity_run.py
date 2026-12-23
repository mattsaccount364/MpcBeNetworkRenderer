"""Real MPC-BE -> instrumented renderer -> live ARM64 final-output validation."""
import argparse
import hashlib
from datetime import datetime, timezone
import json
import os
from pathlib import Path
import random
import re
import subprocess
import sys
import time
import traceback

from fault_proxy import Proxy
from integrity_check import CaptureInvalid, compare, compare_digest, self_test
from integrity_media import pcm_file, prepare, sha256
from live_http import Traffic, stats, wait_http
from mpc_control import acquire_run_lock, recover_previous, registered_renderer, private_player, launch, command, API_PLAY, API_PAUSE, API_STOP, API_SEEK

ROOT=Path(__file__).resolve().parent.parent
PORT,HTTP=48216,48217


class Pi:
    def __init__(self,manifest):
        cfg=manifest['config']
        self.host=cfg['pi_host'];self.target=cfg['pi_user']+'@'+self.host
        self.options=['-i',cfg['identity'],'-o','IdentitiesOnly=yes','-o','BatchMode=yes',
                      '-o','StrictHostKeyChecking=yes','-o','ConnectTimeout=8']
        build=manifest['build_id'];assert re.fullmatch('[a-f0-9]{16}',build)
        self.base=cfg['pi_home']+'/build/mpc-network-audio/'+build
        self.source=cfg['pi_home']+'/src/mpc-network-audio/'+build
        self.owner=os.environ.get('COMPUTERNAME','Windows')+':'+hashlib.sha256(str(ROOT).lower().encode()).hexdigest()[:16]
        self.active='/home/matthew/.local/state/mpc-network-audio/integrity/active.json'

    def python(self,script):
        return subprocess.check_output(['ssh',*self.options,self.target,'python3','-'],
                                       input=script,text=True,timeout=30).strip()

    def start(self,directory,digest=False,partial=37):
        binary=self.base+'/integrity_output'
        params={'binary':binary,'directory':directory,'guard':self.base+'/liballoc_guard.so',
                'digest':int(digest),'partial':partial,'active':self.active,'owner':self.owner}
        script='p='+repr(params)+'''\nfrom pathlib import Path
import json,os,subprocess,time
directory=Path(p['directory']);directory.mkdir(parents=True,exist_ok=True)
env=dict(os.environ,LD_PRELOAD=p['guard'])
with (directory/'daemon.log').open('wb') as log:
 child=subprocess.Popen([p['binary'],'48216','48217',str(directory/'pi.naic'),str(p['digest']),str(p['partial']),'350'],
  stdin=subprocess.DEVNULL,stdout=log,stderr=log,env=env,start_new_session=True)
time.sleep(.2)
if child.poll() is not None:raise RuntimeError((directory/'daemon.log').read_text())
Path(p['active']).write_text(json.dumps({'pid':child.pid,'binary':p['binary'],'owner':p['owner']}))
print(child.pid)
'''
        return int(self.python(script))

    def stop(self,pid,binary):
        self.python('p='+repr({'pid':pid,'binary':binary,'active':self.active})+'''\nfrom pathlib import Path
import os,signal,time
cmd=Path('/proc')/str(p['pid'])/'cmdline'
if cmd.exists() and cmd.read_bytes():
 args=cmd.read_bytes().split(bytes([0]))
 if args[0].decode()!=p['binary']:raise RuntimeError('PID owner changed; refusing to stop it')
 os.kill(p['pid'],signal.SIGTERM)
 for _ in range(200):
  if not cmd.exists() or not cmd.read_bytes():break
  time.sleep(.05)
 else:raise RuntimeError('Owned test process did not stop')
import json
active=Path(p['active'])
if active.exists() and json.loads(active.read_text())['pid']==p['pid']:active.unlink()
''')

    def recover(self):
        saved=self.python('p='+repr({'active':self.active,'owner':self.owner})+'''\nfrom pathlib import Path
import json,re
active=Path(p['active'])
if not active.exists():print('null')
else:
 saved=json.loads(active.read_text())
 if saved['owner']!=p['owner']:raise RuntimeError('Another machine owns the active integrity test')
 if not re.fullmatch('/home/matthew/build/mpc-network-audio/[a-f0-9]{16}/integrity_output',saved['binary']):raise RuntimeError('Unexpected test executable in recovery state')
 print(json.dumps(saved))
''')
        saved=json.loads(saved)
        if saved:self.stop(saved['pid'],saved['binary'])

    def copy(self,remote,local):
        subprocess.run(['scp','-q',*self.options,self.target+':'+remote,str(local)],check=True,timeout=120)

    def load(self,directory,seconds):
        binary=self.source+'/tests/integrity_load.py'
        script='p='+repr({'script':binary,'directory':directory,'seconds':seconds})+'''\nfrom pathlib import Path
import subprocess
directory=Path(p['directory']);directory.mkdir(parents=True,exist_ok=True)
with (directory/'load.log').open('wb') as log:
 child=subprocess.Popen(['python3',p['script'],str(p['seconds']),p['directory']],stdin=subprocess.DEVNULL,
  stdout=log,stderr=log,start_new_session=True)
import time
time.sleep(.2)
if child.poll() is not None:raise RuntimeError((directory/'load.log').read_text())
print(child.pid)
'''
        return int(self.python(script))

    def stop_load(self,pid):
        # Verify the script argument as well as the Python interpreter.
        self.python('p='+repr({'pid':pid,'script':self.source+'/tests/integrity_load.py'})+'''\nfrom pathlib import Path
import os,signal,time
cmd=Path('/proc')/str(p['pid'])/'cmdline'
if cmd.exists() and cmd.read_bytes():
 args=cmd.read_bytes().split(bytes([0]))
 if p['script'].encode() not in args:raise RuntimeError('Load PID owner changed')
 os.kill(p['pid'],signal.SIGTERM)
 for _ in range(100):
  if not cmd.exists() or not cmd.read_bytes():break
  time.sleep(.05)
 else:raise RuntimeError('Load process failed to exit')
''')


def alive(process):
    assert process.poll() is None, ('private player exited early',process.returncode)


def run_controls(process,pi,kind,rng,events):
    def act(action,text=''):
        alive(process);command(process.pid,action,text)
        events.append({'at':time.monotonic(),'action':hex(action),'argument':text})
    # Short DTS fixture: keep returning to its beginning while exercising controls.
    target=1 if kind=='dtshd' else 8
    for _ in range(3):
        act(API_PAUSE);time.sleep(rng.uniform(.08,.25))
        act(API_SEEK,str(target));act(API_PLAY);time.sleep(.2)
        act(API_SEEK,'0');time.sleep(.15)
    act(API_PAUSE);act(API_SEEK,'1');time.sleep(.2);act(API_PLAY)
    if kind!='dtshd':
        time.sleep(.25);act(API_STOP);time.sleep(.1);act(API_PLAY)
    events.append({'at':time.monotonic(),'action':'controls-complete'})


def wait_player(process,pi,http,timeout,observations):
    deadline=time.monotonic()+timeout
    while process.poll() is None:
        assert time.monotonic()<deadline, 'private player exceeded case timeout'
        observations.append(stats(pi.host,http))
        time.sleep(.25)
    assert process.returncode==0, ('private player failed',process.returncode)


def validate_stats(observations,expected_starvation=0):
    assert observations, 'no live telemetry collected'
    last=observations[-1]
    for snapshot in observations:
        d=snapshot['diagnostics']
        assert d['underruns']=='0', ('output underrun',snapshot)
        assert snapshot['transport']['data_errors']=='0', ('data error',snapshot)
        assert snapshot['diagnostics']['lifetime']['errors']=='0', ('output fault',snapshot)
        if d.get('allocation_guard_active'):
            assert d['heap_events']=='0', ('playback heap event',snapshot)
    report=last['playback_test']['last_completed'] or last['playback_test']['current']
    assert report and report['balanced'], ('missing/unbalanced movie summary',last)
    assert report['eos_received'] and report['data_errors']=='0' and report['underruns']=='0',report
    assert report['final_generation_crc_match'] is True,report
    starvation=int(report.get('buffer_starvations',report.get('starvations',0)))
    assert starvation<=expected_starvation, ('unexpected buffer starvation',report)
    return report


def case(pi,run_dir,renderer,name,media,kind,scenario,seed,digest=False):
    folder=run_dir/name;folder.mkdir(parents=True,exist_ok=True)
    remote='/home/matthew/.local/state/mpc-network-audio/integrity/'+run_dir.name+'/'+name
    pid=pi.start(remote,digest=digest)
    proxy=process=None
    observations=[];events=[];failure=None
    start=time.monotonic()
    try:
        wait_http(pi.host,HTTP,lambda d:not d['stream']['connected'])
        proxy=Proxy(host=pi.host,remote_port=PORT,fragment=scenario=='network',seed=seed)
        with private_player(folder,renderer,'127.0.0.1',proxy.port) as player:
            process=launch(player,media,folder/'windows.naic',digest)
            playing=wait_http(pi.host,HTTP,lambda d:d['stream']['state']=='playing',timeout=18)
            observations.append(playing)
            assert playing['diagnostics']['injected_drift_ppm']==350, 'capture drift telemetry differs from sink configuration'
            if scenario=='transitions':run_controls(process,pi,kind,random.Random(seed),events)
            elif scenario in ('network','recovery'):
                # Wait for enough actual queued audio rather than assuming the allocation is full.
                wait_http(pi.host,HTTP,lambda d:int(d['transport']['accepted_bytes'])-int(d['transport']['submitted_bytes'])>
                    (3072000 if kind=='truehd' else 6144000)*2,timeout=8)
                if scenario=='network':proxy.jitter=.003
                if scenario=='recovery':
                    proxy.cut(14);events.append({'action':'deliberate-14-second-outage'})
                    time.sleep(16)
                else:
                    proxy.pause_media(.5);events.append({'action':'buffered-media-stall','seconds':.5})
                    time.sleep(.8)
                    proxy.cut(0,True);events.append({'action':'media-socket-reconnect'})
                    time.sleep(.8)
                    if kind=='truehd':
                        command(process.pid,API_PAUSE);time.sleep(.15)
                        proxy.cut(2);events.append({'action':'disconnect-during-pause','seconds':2})
                        time.sleep(.5);command(process.pid,API_PLAY);time.sleep(2.5)
            wait_player(process,pi,HTTP,150,observations)
            time.sleep(.2);observations.append(stats(pi.host,HTTP))
    except Exception as error:
        failure=error
    finally:
        if process and process.poll() is None:
            process.terminate();process.wait(8)
        (folder/'player-process.json').unlink(missing_ok=True)
        if proxy:proxy.close()
        pi.stop(pid,pi.base+'/integrity_output')
        pi.copy(remote+'/pi.naic',folder/'pi.naic')
        pi.copy(remote+'/daemon.log',folder/'daemon.log')
        (folder/'telemetry.json').write_text(json.dumps(observations,indent=2))
        (folder/'actions.json').write_text(json.dumps(events,indent=2))
    if failure:raise failure
    result=(compare_digest(folder/'windows.naic',folder/'pi.naic') if digest else
            compare(folder/'windows.naic',folder/'pi.naic',require_drained=scenario!='transitions'))
    summary=validate_stats(observations,1 if scenario=='recovery' else 0)
    formats=result.get('formats',[])
    if kind in ('truehd','dtshd'):
        if not digest:assert formats and all(f[0]==(12 if kind=='truehd' else 13) for f in formats), ('decoder fell back from bitstream',formats)
        codec=[d['stream'].get('codec') for d in observations if d['stream'].get('codec')]
        result['observed_codec']=codec[-1] if codec else None
        assert result['observed_codec'], 'no positive encoded-header evidence'
        if kind=='truehd':
            assert result['observed_codec']['name']=='Dolby TrueHD' and result['observed_codec']['atmos'] is True,result
        else:assert result['observed_codec']['name']=='DTS-HD MA',result
    result.update(name=name,scenario=scenario,elapsed_seconds=round(time.monotonic()-start,3),
                  summary=summary,seed=seed,media_sha256=sha256(media),capture_scheduling='relaxed',
                  simulated_ppm=350,forced_write_frames=37,artifacts=str(folder))
    (folder/'result.json').write_text(json.dumps(result,indent=2))
    return result


def production(pi,run_dir,renderer,media):
    renderer=registered_renderer()
    before=stats(pi.host,80)
    if before['stream']['connected'] or before['stream']['state']!='idle':
        return {'name':'production-load','status':'pending','reason':'production service is busy'}
    disconnected=pi.python("from pathlib import Path\np=list(Path('/sys/class/drm').glob('card*-HDMI-A-*/status'))\nprint(int(len(p)>=2 and all(x.read_text().strip()=='disconnected' for x in p)))")
    if disconnected!='1':return {'name':'production-load','status':'pending','reason':'HDMI not confirmed disconnected'}
    folder=run_dir/'production-load';folder.mkdir(parents=True,exist_ok=True)
    remote='/home/matthew/.local/state/mpc-network-audio/integrity/'+run_dir.name+'/load'
    observations=[];process=load=traffic=None
    try:
        with private_player(folder,renderer,pi.host,48200,verification=False) as player:
            process=launch(player,media)
            playing=wait_http(pi.host,80,lambda d:d['stream']['state']=='playing',timeout=15)
            assert playing['stream']['output_mode']=='headless',playing
            assert playing['diagnostics']['realtime_enabled'] and playing['diagnostics']['memory_locked'],playing
            load=pi.load(remote,75)
            traffic=Traffic(pi.host,80)
            wait_player(process,pi,80,100,observations)
            time.sleep(.2);observations.append(stats(pi.host,80))
    finally:
        if process and process.poll() is None:process.terminate();process.wait(8)
        (folder/'player-process.json').unlink(missing_ok=True)
        if traffic:traffic.close()
        if load:pi.stop_load(load)
        if load:
            pi.copy(remote+'/load-result.json',folder/'load-result.json')
            pi.copy(remote+'/load.log',folder/'load.log')
        (folder/'telemetry.json').write_text(json.dumps(observations,indent=2))
    summary=validate_stats(observations)
    assert not traffic.errors,traffic.errors
    load_result=json.loads((folder/'load-result.json').read_text())
    assert load_result['elapsed_seconds']>30 and load_result['disk_bytes_written']>32*1024*1024,load_result
    assert len(load_result['workers'])==2 and all(w['cpu_seconds']>10 for w in load_result['workers']),load_result
    return {'name':'production-load','passed':True,'summary':summary,'http_requests':traffic.count,
            'fifo':40,'memory_locked':True,'output':'headless','load':load_result,
            'renderer_sha256':sha256(renderer),'artifacts':str(folder)}


def main():
    parser=argparse.ArgumentParser()
    parser.add_argument('--renderer',default=str(ROOT/'build/integrity/windows/windows/Release/NetworkAudioRenderer.ax'))
    parser.add_argument('--only',help='one case name for targeted reruns')
    parser.add_argument('--seed',type=int,default=61937)
    parser.add_argument('--soak-minutes',type=int,default=0)
    parser.add_argument('--production-load',action='store_true',help='opt in to the installed-service load test; requires disconnected HDMI')
    parser.add_argument('--digest',action='store_true',help='validate bounded capture for one encoded baseline')
    args=parser.parse_args()
    if args.only=='production-load' and not args.production_load:
        parser.error('--only production-load requires --production-load')
    if args.digest and args.only not in ('truehd-baseline','dtshd-baseline'):
        parser.error('--digest requires --only truehd-baseline or dtshd-baseline')
    sys.path.insert(0,str(ROOT))
    from mpcna.common import config
    from mpcna.windows import idle
    from mpcna.ssh import Pi as ManagementPi
    idle();ManagementPi(config()).call('idle')
    acquire_run_lock()
    recover_previous(ROOT/'build/integrity/runs')
    self_test();media=prepare()
    manifest=json.loads((ROOT/'build/pi-build.json').read_text(encoding='utf-8-sig'))
    pi=Pi(manifest)
    pi.recover()
    binary_hashes=json.loads(pi.python('p='+repr(pi.base+'/integrity_output')+'''\nimport hashlib,json
from pathlib import Path
print(json.dumps({'capture':hashlib.sha256(Path(p).read_bytes()).hexdigest(),
 'installed':hashlib.sha256((Path.home()/'.local/share/mpc-network-audio/current/mpc-network-audio' if (Path.home()/'.local/share/mpc-network-audio/current/mpc-network-audio').exists() else Path.home()/'.local/bin/mpc-network-audio').read_bytes()).hexdigest()}))
'''))
    run_dir=ROOT/'build/integrity/runs'/datetime.now(timezone.utc).strftime('%Y%m%dT%H%M%S%fZ')
    run_dir.mkdir(parents=True,exist_ok=True)
    cases=[]
    for name,enc,ch,rate in [('pcm16',1,8,48000),('pcm24',2,6,48000),('pcm32',3,8,192000),('float',4,8,48000)]:
        path=pcm_file(name,enc,ch,rate,16)
        cases.append((name+'-baseline',path,name,'baseline'))
        if name=='pcm32':
            cases.extend([(name+'-transitions',path,name,'transitions'),(name+'-network',path,name,'network')])
    for kind in ('truehd','dtshd'):
        path=Path(media[kind]['path'])
        cases.extend([(kind+'-baseline',path,kind,'baseline'),(kind+'-transitions',path,kind,'transitions')])
        if kind=='truehd':cases.extend([(kind+'-network',path,kind,'network'),(kind+'-recovery',path,kind,'recovery'),
                                       ('truehd-digest',path,kind,'baseline')])
    report={'started_utc':datetime.now(timezone.utc).isoformat(),'seed':args.seed,'pi_build':manifest['build_id'],
            'pi_binary_sha256':binary_hashes,
            'renderer_sha256':sha256(args.renderer),'fixtures':media,'cases':[],'only':args.only,
            'hardware_verified':False,'production_service_restarted':False,'complete':False}
    path=run_dir/'report.json'
    def save():
        report['passed']=report['complete'] and bool(report['cases']) and all(c.get('passed',False) for c in report['cases'])
        path.write_text(json.dumps(report,indent=2))
        lines=['# Cable-free audio integrity report','',f"Passed: {report['passed']}",'',
               'HDMI transmission and AVR decoding were not tested.','']
        for c in report['cases']:
            lines.append(f"- {c['name']}: {'PASS' if c.get('passed') else c.get('status','FAIL')}"+
                         (f" — {c['error']}" if c.get('error') else ''))
        (run_dir/'report.md').write_text('\n'.join(lines)+'\n')
        (ROOT/'build/integrity/latest.json').write_text(json.dumps({'report':str(path)},indent=2))
    try:
        for name,source,kind,scenario in cases:
            if args.only and name!=args.only:continue
            print('Running',name,flush=True)
            try:result=case(pi,run_dir,Path(args.renderer),name,source,kind,scenario,args.seed,digest=args.digest or name=='truehd-digest')
            except Exception as error:
                traceback.print_exc();result={'name':name,'passed':False,'error':str(error),
                    'status':'inconclusive_capture' if isinstance(error,CaptureInvalid) else 'failed'}
            report['cases'].append(result);save()
        if args.production_load and (not args.only or args.only=='production-load'):
            print('Running production-load',flush=True)
            try:result=production(pi,run_dir,Path(args.renderer),pcm_file('pcm32-load',3,8,192000,60))
            except Exception as error:
                traceback.print_exc();result={'name':'production-load','passed':False,'error':str(error)}
            report['cases'].append(result);save()
        if args.soak_minutes:
            # Public clips are short: document the looping coverage rather than
            # claiming a single uninterrupted two-hour source/clock test.
            report['soak_note']='Repeated real TrueHD clip playback; each iteration has its own EOF/session. Not a single continuous movie clock test.'
            deadline=time.monotonic()+args.soak_minutes*60;iteration=0
            while time.monotonic()<deadline:
                iteration+=1;name=f'soak-{iteration:04d}'
                print('Running',name,flush=True)
                result=case(pi,run_dir,Path(args.renderer),name,Path(media['truehd']['path']),'truehd','baseline',args.seed,digest=True)
                report['cases'].append(result);save()
        report['complete']=True
    finally:save()
    print('Report:',path,flush=True)
    assert report['cases'],'no matching cases'
    return 0 if report['passed'] else 1


if __name__=='__main__':sys.exit(main())

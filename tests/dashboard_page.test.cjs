// Runs the embedded page script in a minimal DOM; this is not visual browser QA.
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');
(async () => {
    const response = await fetch((process.argv[2] || 'http://192.168.1.42:48211') + '/api/v1/stats');
    assert.equal(response.status,200);
    const fixture = await response.json();
    const source = fs.readFileSync(path.join(__dirname,'../pi/dashboard.hpp'),'utf8');
    const html = source.match(/R"dashboard\(([\s\S]*)\)dashboard"/)[1];
    const nodes = new Map();
    const context2d = new Proxy({}, {get:(target,key)=>target[key] || ((...args)=>{
        for (const arg of args) if(typeof arg==='number')assert.ok(Number.isFinite(arg),key+' received NaN');
    })});
    const element=()=>({textContent:'',className:'',children:[],dataset:{},style:{},attributes:{},append(...items){this.children.push(...items)},replaceChildren(...items){this.children=[...items]},setAttribute(k,v){this.attributes[k]=v}});
    for(const match of html.matchAll(/\bid="([^"]+)"/g)) nodes.set(match[1],{...element(),textContent:'',className:'',style:{},hidden:false,
        getBoundingClientRect:()=>({width:800,height:175}),getContext:()=>context2d});
    const classes=new Set();
    let fail=false,hdmiPage={total:'0',events:[]},commandStatus=204,commandBody=null,controlGate=null;
    const sandbox={console,AbortSignal,Date,BigInt,Intl,
        document:{getElementById:id=>{assert.ok(nodes.has(id),'Missing element '+id);return nodes.get(id)},
            createElement:()=>element(),
            body:{classList:{add:name=>classes.add(name),toggle:(name,on)=>on?classes.add(name):classes.delete(name)}}},
        window:{devicePixelRatio:1,addEventListener:()=>{}},setTimeout:(_,delay)=>assert.equal(delay,1000),
        fetch:async (url,options={})=>{if(fail)throw Error('offline');if(url==='/api/v1/receiver/control'){commandBody=JSON.parse(options.body);assert.equal(options.method,'POST');assert.equal(options.headers['Content-Type'],'application/json');if(controlGate)await controlGate;return {ok:commandStatus>=200&&commandStatus<300,status:commandStatus}}return {ok:true,json:async()=>url.startsWith('/api/v1/hdmi/events/')?{after:null,followup_pending:true,evidence:'<script>unsafe</script>'}:url.startsWith('/api/v1/hdmi/events')?hdmiPage:fixture}}};
    nodes.get('hdmi-history').append=function(...items){this.children??=[];this.children.push(...items)};
    vm.createContext(sandbox);
    const script=html.match(/<script>([\s\S]*)<\/script>/)[1].replace(/window\.addEventListener\('resize',draw\);poll\(\);/,'globalThis.testPage={render,poll};');
    vm.runInContext(script,sandbox);
    const render=sandbox.testPage.render;
    const powerOn=nodes.get('power-on'),powerOff=nodes.get('power-off');
    function assertPowerState(state){
        assert.equal(powerOn.attributes['aria-pressed'],String(state==='on'));
        assert.equal(powerOff.attributes['aria-pressed'],String(state==='off'));
    }
    assertPowerState(null);
    const modes=['auto','dolby_surround','neural_x','auro_2d','stereo','multi_ch_stereo'];
    function assertModes(selected,enabled){
        for(const mode of modes){
            const button=nodes.get('mode-'+mode);
            assert.equal(button.attributes['aria-pressed'],String(mode===selected),mode);
            assert.equal(button.disabled,!enabled,mode);
        }
    }
    assertModes(null,false);
    fixture.stream.state='playing';fixture.stream.connected=true;fixture.stream.snapshot_stale=false;
    fixture.stream.backend='verification';
    fixture.stream.output_mode='verification';
    fixture.stream.codec={name:'Not yet detected',evidence:'unknown',atmos:null};
    fixture.stream.format={encoding:'TrueHD IEC61937',carrier:true,rate_hz:192000,channels:8,bits:16,valid_bits:16};
    fixture.buffers.read_ahead_seconds=166.25;fixture.buffers.capacity_seconds=175;
    fixture.diagnostics.allocation_guard_active=false;fixture.diagnostics.heap_events=null;
    fixture.diagnostics.lifetime.last_fault=null;
    render(fixture);
    assert.equal(nodes.get('format').textContent,'TrueHD IEC61937');
    assert.equal(nodes.get('format-label').textContent,'Received audio · IEC61937 carrier');
    assert.equal(nodes.get('heap').textContent,'Not instrumented');
    assert.equal(nodes.get('fill').style.width,'95%');
    assert.equal(nodes.get('verification').hidden,false);
    fixture.stream.format.encoding='DTS-HD IEC61937';
    fixture.stream.codec={name:'DTS-HD MA',evidence:'encoded_headers',dtsx:true,dtsx_imax:true,
        sample_rate_hz:48000,sample_rate_kind:'maximum',bit_depth:24,channels:8,
        speaker_positions:['FL','FR','FC','LFE','BL','BR','SL','SR']};
    fixture.diagnostics.hdmi_dtshd_capable=true;
    render(fixture);
    assert.equal(nodes.get('format').textContent,'DTS-HD MA / DTS:X IMAX');
    assert.match(nodes.get('format-detail').textContent,/Coded presentation: 7\.1/);
    assert.match(nodes.get('format-detail').textContent,/48\.0 kHz maximum · 24-bit/);
    assert.match(nodes.get('bits').textContent,/Carrier: 8 channels · 192\.0 kHz/);
    assert.doesNotMatch(nodes.get('bits').textContent,/Atmos|not yet detected/);
    assert.match(nodes.get('hdmi-capability').textContent,/configured for this Denon/);
    const descendants=node=>[node,...(node.children||[]).flatMap(descendants)];
    const tiles=id=>descendants(nodes.get(id)).filter(n=>n.dataset?.channel);
    const speaker=(id,code)=>tiles(id).find(n=>n.dataset.channel===code);
    assert.equal(speaker('stream-room','FL').children[0].textContent,'Front left');
    assert.match(speaker('stream-room','FL').className,/\bon\b/);
    assert.match(speaker('stream-room','FC').attributes['aria-label'],/Center: In stream/);
    fixture.stream.codec.speaker_positions=['FL','FR','FC','LFE','BL','BR','SSL','SSR'];
    fixture.receiver={status:'ready',fresh:true,power:'on',host:'192.168.1.9',sample_age_ms:1000,
        input:'SAT/CBL',input_format:'DTS:X',sound_mode:'DTS:X',sample_rate_hz:48000,physical_subwoofers:2,
        power_control_available:true,main_zone_power:'on',control_available:true,volume_absolute_half:101,muted:false,
        mode_control_available:true,sound_mode_key:null,
        configured_speakers:['FL','C','FR','SW','SL','SR','TML','TMR','SBL'],
        active_speakers:['FL','C','FR','SW','SL','SR','TML','TMR']};
    render(fixture);
    assert.ok(html.indexOf('id="volume-title"')<html.indexOf('aria-label="Stream and receiver channels"'));
    assert.ok(html.indexOf('id="power-off"')<html.indexOf('id="volume-form"'));
    assert.equal(nodes.get('power-reading').textContent,'Main zone on');
    assertPowerState('on');
    assert.match(nodes.get('volume-reading').textContent,/-29\.5 dB · absolute 50\.5 · Unmuted/);
    assertModes(null,true);
    assert.equal(commandBody,null,'rendering the page must not select a mode');
    Object.assign(fixture.receiver,{input_format:'PCM',sound_mode:'Stereo',sound_mode_key:'stereo'});
    render(fixture);
    assertModes('stereo',true);
    assert.match(nodes.get('mode-reading').textContent,/SAT\/CBL · PCM · Sound mode Stereo/);
    for(const mode of modes){
        let finish;
        controlGate=new Promise(resolve=>{finish=resolve});
        const selected=fixture.receiver.sound_mode_key;
        commandStatus=mode==='auto'?202:204;
        const request=nodes.get('mode-'+mode).onclick();
        assertModes(selected,false);
        assert.equal(powerOff.disabled,true);
        await nodes.get('volume-up-5').onclick();
        assert.deepEqual(commandBody,{sound_mode:mode});
        fixture.receiver.sound_mode_key=mode==='auto'?'stereo':mode;
        finish();await request;controlGate=null;
        assertModes(fixture.receiver.sound_mode_key,true);
        if(mode==='auto')assert.match(nodes.get('volume-result').textContent,/Auto requested/);
    }
    commandStatus=422;
    await nodes.get('mode-dolby_surround').onclick();
    assertModes('multi_ch_stereo',true);
    assert.match(nodes.get('volume-result').textContent,/different mode/);
    commandStatus=204;
    Object.assign(fixture.receiver,{input_format:'DTS:X',sound_mode:'DTS:X',sound_mode_key:null});
    render(fixture);
    assertModes(null,true);
    const input=nodes.get('volume-input'),form=nodes.get('volume-form'),event={preventDefault(){}};
    input.value='-80';await form.onsubmit(event);assert.match(nodes.get('volume-result').textContent,/integer/);
    input.value='-20';render(fixture);assert.equal(input.value,'-20');
    await form.onsubmit(event);assert.equal(commandBody.set_db,-20);
    let release;controlGate=new Promise(resolve=>{release=resolve});
    const pending=nodes.get('volume-up-5').onclick();
    assert.equal(nodes.get('volume-up-5').disabled,true);
    assert.equal(nodes.get('power-off').disabled,true);
    await nodes.get('power-off').onclick();
    release();await pending;controlGate=null;
    assert.equal(commandBody.step_db,5);assert.equal(nodes.get('volume-up-5').disabled,false);
    await nodes.get('volume-mute').onclick();assert.equal(commandBody.mute,true);
    commandStatus=504;await nodes.get('volume-down-1').onclick();
    assert.match(nodes.get('volume-result').textContent,/may have applied/);
    assert.equal(nodes.get('volume-down-1').disabled,true);commandStatus=204;render(fixture);
    controlGate=new Promise(resolve=>{release=resolve});
    const poweringOff=nodes.get('power-off').onclick();
    assert.deepEqual(commandBody,{power:false});
    assert.equal(powerOn.disabled,true);
    assert.equal(powerOff.disabled,true);
    assertPowerState('on');
    assert.equal(nodes.get('volume-set').disabled,true);
    Object.assign(fixture.receiver,{main_zone_power:'off',control_available:false});
    release();await poweringOff;controlGate=null;
    assert.equal(nodes.get('power-reading').textContent,'Main zone off');
    assertModes(null,false);
    assertPowerState('off');
    assert.equal(nodes.get('volume-set').disabled,true);
    assert.equal(nodes.get('power-on').disabled,false);
    controlGate=new Promise(resolve=>{release=resolve});
    const poweringOn=nodes.get('power-on').onclick();
    assert.deepEqual(commandBody,{power:true});
    assertPowerState('off');
    Object.assign(fixture.receiver,{main_zone_power:'on',control_available:true});
    release();await poweringOn;controlGate=null;
    assert.equal(nodes.get('power-reading').textContent,'Main zone on');
    assertPowerState('on');
    assert.equal(nodes.get('volume-set').disabled,false);
    fixture.receiver.volume_absolute_half=0;fixture.receiver.muted=true;render(fixture);
    assert.match(nodes.get('volume-reading').textContent,/Minimum.*Muted/);
    fixture.receiver.volume_absolute_half=101;fixture.receiver.muted=false;render(fixture);
    assert.equal(speaker('stream-room','SSL').children[0].textContent,'Direct surround left');
    assert.doesNotMatch(nodes.get('format-detail').textContent,/FL FR|SSL SSR/);
    assert.match(speaker('receiver-room','TML').className,/\bon\b/);
    assert.equal(speaker('receiver-room','TML').children[0].textContent,'Top middle left');
    assert.match(speaker('receiver-room','BL').className,/configured/);
    assert.doesNotMatch(speaker('receiver-room','BL').className,/\bon\b/);
    assert.equal(tiles('receiver-room').filter(n=>n.dataset.channel==='SW').length,1);
    assert.equal(speaker('receiver-room','SW').children[0].textContent,'Subwoofers — 2 physical');
    assert.match(nodes.get('subwoofer-note').textContent,/one shared bass-output indicator/);
    assert.match(nodes.get('receiver-audio').textContent,/Receiving DTS:X · 48.0 kHz/);
    assert.equal(nodes.get('denon-web').href,'http://192.168.1.9:11080/');
    assert.equal(nodes.get('denon-web').hidden,false);
    Object.assign(fixture.receiver,{fresh:false,status:'unavailable',control_available:false,
        power_control_available:false,main_zone_power:null});render(fixture);
    assert.equal(nodes.get('volume-set').disabled,true);
    assert.equal(nodes.get('power-on').disabled,true);
    assert.equal(nodes.get('power-off').disabled,true);
    assert.match(nodes.get('power-reading').textContent,/unavailable/i);
    assertModes(null,false);
    assertPowerState(null);
    assert.ok(tiles('receiver-room').every(n=>!/\bon\b/.test(n.className)));
    assert.match(nodes.get('receiver-status').textContent,/stale/);
    fixture.receiver.fresh=true;fixture.receiver.status='standby';fixture.receiver.power='standby';
    fixture.receiver.active_speakers=[];render(fixture);
    assert.ok(tiles('receiver-room').every(n=>!/\bon\b/.test(n.className)));
    assert.match(nodes.get('receiver-status').textContent,/standby/);
    fixture.stream.codec.speaker_positions=null;render(fixture);
    assert.ok(tiles('stream-room').every(n=>/unknown/.test(n.className)));
    assert.match(nodes.get('stream-channel-status').textContent,/Speaker positions not reported/);
    fixture.stream.codec.speaker_positions=['FL','FR','FC','LFE','BL','BR','SL','SR'];
    fixture.stream.codec.dtsx=null;fixture.stream.codec.dtsx_imax=null;
    render(fixture);
    assert.equal(nodes.get('format').textContent,'DTS-HD MA');
    assert.match(nodes.get('bits').textContent,/DTS:X not yet detected/);
    fixture.stream.format.encoding='AC3/DTS IEC61937';
    fixture.stream.codec={name:'DTS',evidence:'encoded_headers',dts_es_matrix:true,dts_96_24:true,
        channels:6,sample_rate_hz:96000,sample_rate_kind:'actual',bit_depth:24,
        speaker_positions:['FL','FR','FC','LFE','SL','SR']};
    render(fixture);
    assert.equal(nodes.get('format').textContent,'DTS / DTS-ES Matrix / DTS 96/24');
    assert.match(nodes.get('format-detail').textContent,/5\.1/);
    assert.doesNotMatch(nodes.get('bits').textContent,/Atmos|DTS:X/);
    fixture.stream.codec={name:'Dolby Digital',evidence:'encoded_headers',surround_ex:true,
        channels:2,sample_rate_hz:48000,bit_depth:null,speaker_positions:null};
    render(fixture);
    assert.match(nodes.get('format').textContent,/Surround EX indicated/);
    assert.match(nodes.get('format-detail').textContent,/2 channels · 48\.0 kHz · source bit depth unknown/);
    fixture.stream.format.encoding='TrueHD IEC61937';
    fixture.stream.output_mode='headless';
    fixture.stream.codec={name:'Dolby TrueHD',evidence:'encoded_headers',atmos:true};
    render(fixture);
    assert.equal(nodes.get('format').textContent,'Dolby TrueHD / Dolby Atmos');
    assert.match(nodes.get('output-status').textContent,/Headless playback/);
    assert.equal(nodes.get('verification').hidden,false);
    fixture.stream.generation='18446744073709551615';fixture.transport.accepted_bytes='18446744073709551615';
    render(fixture);
    assert.equal(nodes.get('accepted').textContent,BigInt(fixture.transport.accepted_bytes).toLocaleString());
    fixture.stream.state='paused';fixture.diagnostics.allocation_guard_active=true;fixture.diagnostics.heap_events='0';
    render(fixture);
    assert.equal(nodes.get('state').textContent,'paused');assert.equal(nodes.get('heap').textContent,'0 events');
    fixture.stream.snapshot_stale=true;render(fixture);assert.ok(classes.has('stale'));
    Object.assign(fixture.receiver,{main_zone_power:'off',power_control_available:true});
    render(fixture);
    assertPowerState('off');
    fixture.stream.snapshot_stale=false;fail=true;await sandbox.testPage.poll();
    assert.ok(classes.has('stale'));assert.match(nodes.get('connection').textContent,/disconnected/);
    assertPowerState(null);
    assert.ok(powerOn.disabled&&powerOff.disabled);
    fail=false;await sandbox.testPage.poll();assert.ok(!classes.has('stale'));
    assertPowerState('off');
    assert.ok(!powerOn.disabled&&!powerOff.disabled);
    fixture.stream.state='idle';fixture.stream.connected=false;fixture.stream.backend='none';fixture.stream.format=null;
    fixture.stream.output_mode='none';fixture.stream.last_output_mode='headless';
    fixture.diagnostics.realtime_enabled=true;
    fixture.buffers.read_ahead_seconds=fixture.buffers.capacity_seconds=null;
    fixture.system.temperature_celsius=fixture.system.process_cpu_percent=null;
    render(fixture);
    assert.equal(nodes.get('format').textContent,'No active stream');assert.equal(nodes.get('temperature').textContent,'—');
    assert.equal(nodes.get('verification').hidden,true);
    assert.equal(nodes.get('realtime').textContent,'FIFO40 · idle');
    assert.equal(nodes.get('output-status').textContent,'Output idle · last output: headless');
    if(fixture.diagnostics.hdmi){
        fixture.diagnostics.hdmi.ports[0].active=true;
        fixture.diagnostics.hdmi.ports[0].current.receiver='DENON <script>literal</script>';
        render(fixture);
        assert.match(nodes.get('hdmi-ports').textContent,/HDMI0 · ACTIVE AUDIO OUTPUT/);
        assert.match(nodes.get('hdmi-ports').textContent,/<script>literal<\/script>/);
        assert.match(nodes.get('hdmi-ports').textContent,/HDMI1 · not selected/);
        hdmiPage={total:'1',events:[{id:'1',utc_ms:'1790000000000',kind:'DRM reported disconnected',port:0,
            repeats:'1',reason:'ok',simulated:false,original_output_fault:{at_monotonic_ns:'0'}}]};
        await sandbox.testPage.poll();
        const entry=nodes.get('hdmi-history').children.at(-1);
        assert.match(entry.children[0].textContent,/HDMI0 · DRM reported disconnected/);
        entry.open=true;
        await entry.ontoggle();
        await new Promise(resolve=>setImmediate(resolve));
        assert.match(entry.children[2].textContent,/<script>unsafe<\/script>/);
        assert.match(entry.children[2].textContent,/follow-up pending/i);
    }
    console.log('Dashboard script: live schema, carrier labels, 64-bit counts, pause, instrumentation, stale/disconnect/reconnect and idle passed');
})().catch(error=>{console.error(error);process.exitCode=1});

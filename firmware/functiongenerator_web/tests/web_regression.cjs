const {test}=require('node:test');
const assert=require('node:assert/strict');
const fs=require('node:fs');
const vm=require('node:vm');
const path=require('node:path');
function page(fetch=()=>new Promise(()=>{})){
  const elements=new Map(),buttons=[[],[]],points=[],labels=[];
  const ctx=new Proxy({lineTo(x,y){points.push(y)},fillText(text){labels.push(text)}},{get:(o,k)=>o[k]||(()=>{})});
  function element(id){
    if(!elements.has(id))elements.set(id,{value:'1.28',hidden:false,open:false,showModal(){this.open=true},dataset:{},classList:{toggle(){},add(){},remove(){}},listeners:{},addEventListener(type,fn){this.listeners[type]=fn},querySelectorAll(){return []},width:700,height:220,getContext:()=>ctx});
    return elements.get(id);
  }
  for(let i=0;i<2;i++)for(let j=0;j<6;j++){const b=element(`button${i}${j}`);b.dataset.command='a'+j;buttons[i].push(b)}
  const document={getElementById:element,querySelectorAll(selector){const match=selector.match(/data-channel="(\d)"/);return match?buttons[+match[1]]:[]}};
  const context=vm.createContext({document,URLSearchParams,fetch,setTimeout:()=>1,clearTimeout(){},setInterval(){},clearInterval(){},requestAnimationFrame(){}});
  const source=fs.readFileSync(path.join(__dirname,'../include/wavegen_page.h'),'utf8').match(/<script>([\s\S]*?)<\/script>/)[1];
  vm.runInContext(source.replace('loadState();loadEvents();setInterval(loadState,5000);setInterval(loadEvents,2000);',''),context);
  return {run:s=>vm.runInContext(s,context),element,buttons,points,labels};
}
test('controls edit current channel objects after polling or presets replace them',()=>{
  const p=page();p.run('channels=channels.map(c=>({...c}))');
  for(let i=0;i<2;i++){
    p.element('enable'+i).listeners.change({target:{checked:true}});
    assert.equal(p.run(`channels[${i}].enabled`),true);
    for(const [id,field,value] of [['freq','frequency',2.5],['amp','amplitude',65],['offset','offset',40]]){
      p.element(id+i).listeners.input({target:{value:String(value)}});
      assert.equal(p.run(`channels[${i}].${field}`),value);
    }
    p.buttons[i][0].listeners.click();assert.equal(p.run(`channels[${i}].waveform`),'sine');
  }
});
test('preview cycle spacing depends on frequency and enabled phase advances with time',()=>{
  const p=page();p.run("channels[0]={...channels[0],enabled:true,waveform:'sine',frequency:1}");
  function crossings(ys){return ys.slice(1).filter((y,i)=>(y-110)*(ys[i]-110)<0).length}
  p.points.length=0;p.run('draw(0)');const low=crossings(p.points);
  p.points.length=0;p.run('channels[0].frequency=3;draw(0)');assert(crossings(p.points)>low);
  p.run('animatePreview(0);animatePreview(100)');assert(Math.abs(p.run('previewPhase[0]')-.3)<1e-8);assert.equal(p.run('previewPhase[1]'),0);
  p.run("channels[0].waveform='dc';animatePreview(200)");assert(Math.abs(p.run('previewPhase[0]')-.3)<1e-8);
});

test('audio frequency controls submit 20 kHz and reject out-of-range numeric edits',async()=>{
  const requests=[];
  const p=page(async(url,options)=>{
    const params=new URLSearchParams(options.body);requests.push(params);
    return {ok:true,json:async()=>({channel:Number(params.get('channel')),frequency:Number(params.get('frequency'))})};
  });
  for(let i=0;i<2;i++){
    p.element('freqInput'+i).listeners.change({target:{value:'20000'}});
    await new Promise(setImmediate);
    assert.equal(p.run(`channels[${i}].frequency`),20000);
    assert.equal(p.element('freq'+i).value,20000);
    assert.equal(requests.at(-1).get('frequency'),'20000.0');
    for(const value of ['20000.1','0.4','bad','']){
      const target={value};p.element('freqInput'+i).listeners.change({target});
      assert.equal(p.run(`channels[${i}].frequency`),20000);
      assert.equal(target.value,20000);
    }
  }
});

test('audio previews show four cycles and DC disables both frequency controls',()=>{
  const p=page();
  for(const frequency of [20,440,1000,20000]){
    p.run(`channels[0].frequency=${frequency}`);
    assert(Math.abs(p.run('previewWindow(0)*channels[0].frequency')-4)<1e-9);
    assert(p.run('previewWindow(0)*channels[0].frequency/700')<.01);
  }
  assert.equal(p.run('previewWindowLabel(previewWindow(0))'),'200 us');
  p.run("channels[0].waveform='dc';render(0)");
  assert.equal(p.element('freq0').disabled,true);
  assert.equal(p.element('freqInput0').disabled,true);
});
test('analog scope plots millivolt samples against a voltage axis',async()=>{
  const p=page(async url=>{
    assert.equal(url,'/api/scope?unit=mV');
    return {ok:true,json:async()=>({
      sampleRateHzPerChannel:200,sampleCount:3,bufferCapacity:256,
      channels:[{pin:32,samples:[240,2800,1650]}]
    })};
  });
  p.run('scopeSelected.analog.add(32)');
  p.points.length=0;
  await p.run('loadScope()');
  assert.deepEqual(p.labels.filter(label=>label.endsWith(' V')),
    Array.from({length:11},(_,i)=>`${(5-i*0.5).toFixed(1)} V`));
  const gridLines=p.points.slice(11,-2);
  assert.equal(gridLines.length,51);
  gridLines.forEach((y,i)=>assert(Math.abs(y-(24+i*(220-52)/50))<1e-9));
  assert(Math.abs(p.points.at(-1)-(24+(1-1.65/5)*(220-52)))<1e-9);
  assert.match(p.element('scopeLegend').innerHTML,/1\.650 V · range 0\.240–2\.800 V/);
});
test('stale PWM poll cannot reselect a pin after disabling capture',async()=>{
  let resolvePoll;
  const p=page(url=>url==='/api/pwm'?new Promise(resolve=>{resolvePoll=resolve}):Promise.resolve({ok:true}));
  p.run("scopeMode='digital';scopeSelected.digital.add(4)");
  const poll=p.run('loadPwm()');p.run('scopeSelected.digital.delete(4)');await p.run('setPwmCapture(0,false)');
  resolvePoll({ok:true,json:async()=>({channels:[{pin:4,enabled:true}]})});await poll;
  assert.equal(p.run('scopeSelected.digital.has(4)'),false);
});
test('rapid PWM changes are serialized and failed disable restores selection',async()=>{
  const pending=[],p=page((url,options)=>new Promise(resolve=>pending.push({resolve,body:options.body})));
  const enable=p.run('setPwmCapture(0,true)'),disable=p.run('setPwmCapture(0,false)');
  await new Promise(setImmediate);assert.equal(pending.length,1);assert.equal(new URLSearchParams(pending[0].body).get('enabled'),'1');
  pending[0].resolve({ok:true});await enable;await new Promise(setImmediate);
  assert.equal(pending.length,2);assert.equal(new URLSearchParams(pending[1].body).get('enabled'),'0');
  pending[1].resolve({ok:false,status:500});await disable;
  assert.equal(p.run('scopeSelected.digital.has(4)'),true);assert.equal(p.run('pwmBusy[0]'),false);
});

test('splash opens at startup and renders device metadata as text',()=>{
  const p=page();
  assert.equal(p.element('deviceSplash').open,true);
  const state={programName:'Function Generator',firmware:'0.0.7',compiledAt:'Nov 12 2026 18:00:00',macAddress:'AA:BB:CC:DD:EE:FF',wifiConnected:true,wifiSsid:'Lab "A" \\ <img src=x onerror=alert(1)>'};
  p.run(`updateDeviceInfo(${JSON.stringify(state)})`);
  for(const [id,key] of [['splashProgram','programName'],['splashVersion','firmware'],['splashCompiled','compiledAt'],['splashMac','macAddress'],['splashWifi','wifiSsid']])assert.equal(p.element(id).textContent,state[key]);
  assert.equal(p.element('splashWifi').innerHTML,undefined);
});

test('successful state polling populates every splash field',async()=>{
  const state={programName:'Function Generator',firmware:'0.0.8',compiledAt:'Nov 13 2026 20:00:00',macAddress:'AA:BB:CC:DD:EE:FF',wifiConnected:true,wifiSsid:'Lab network',channels:[],timerTicks:1};
  const p=page(async()=>({ok:true,json:async()=>state}));
  await p.run('loadState()');
  for(const [id,key] of [['splashProgram','programName'],['splashVersion','firmware'],['splashCompiled','compiledAt'],['splashMac','macAddress'],['splashWifi','wifiSsid']])assert.equal(p.element(id).textContent,state[key]);
});

test('splash distinguishes disconnected, missing metadata, and request failures',async()=>{
  let reply={ok:false,status:401};
  const p=page(async()=>reply);
  p.run('updateDeviceInfo({wifiConnected:false})');
  assert.equal(p.element('splashWifi').textContent,'Not connected');
  assert.equal(p.element('splashVersion').textContent,'Not reported by firmware');
  await p.run('loadState()');
  assert.match(p.element('splashStatus').textContent,/login rejected/);
  assert.equal(p.element('splashWifi').textContent,'Unavailable');
  reply={ok:false,status:500};await p.run('loadState()');
  assert.match(p.element('splashStatus').textContent,/retrying automatically/);
  reply={ok:true,json:async()=>({firmware:'0.0.8',wifiConnected:true,wifiSsid:'Recovered network',channels:[],timerTicks:1})};
  await p.run('loadState()');
  assert.equal(p.element('splashWifi').textContent,'Recovered network');
  assert.equal(p.element('splashVersion').textContent,'0.0.8');
});



// SPDX-License-Identifier: AGPL-3.0-only
// The home-network UI (main/www/ui.html), run as delivered: status for the LAN, the HomeKit setup
// code only while no controller is paired, unpairing once one is.
import assert from 'node:assert/strict';
import test from 'node:test';
import { loadPage, ok, readPage, rejected, settle } from './page_harness.mjs';

// The QR library exactly as the page embeds it (its module script).
const { html } = readPage('ui.html');
const library = html.slice(html.indexOf('// BEGIN qrcode-generator'), html.indexOf('// END qrcode-generator'));
const { qrcode } = await import('data:text/javascript;base64,' + Buffer.from(library).toString('base64'));

const tokenA = 'a'.repeat(32), tokenB = 'b'.repeat(32);
const status = {
  connected: true, pending: false, storage_error: false, hap_ready: true, paired_controllers: 0,
  ip: '192.0.2.7', operation: 'idle', uptime_ms: 3_723_000, hcp_ready: true, bus_seen: true,
  door_name: '',
  door: { state:'closed', position_200:0, light:false, error:false, age_ms:50 },
  version: 'test', board: 'atoms3_lite_a131', setup_button: 'G41'
};
const pairing = { paired: 0, code: '111-22-333', payload: 'X-HM://0023ISYWYABCD' };
const syslogStatus = {server:'192.0.2.8',port:1514,state:'sending',sent:12,dropped:2,storage_error:false};
const defaultResponse = path => ok(path === '/status' ? { ...status } :
  path === '/session' ? { token: tokenA } : path === '/syslog' ? { ...syslogStatus } : { ...pairing });
const loadUi = (handler, globals = { qrcode }) => loadPage('ui.html', defaultResponse, handler, {
  ...globals, navigator: { languages: ['de-DE'], ...globals.navigator }
});
const pairingPaths = ui => ui.paths().filter(path => path !== '/syslog');

const stableFeed='/ota/stable';
const stableOffer={state:'available',version:'0.7.60',offer:'a'.repeat(64),
  sha256:'b'.repeat(64),elf:'c'.repeat(64),bytes:1250000};
const accepted=()=>({...ok({}),status:202});
function stableUi({enabled=true,offer=stableOffer,moving=false,moveOnInstall=false,prepared=false,
                   changed=false,badScratch=false,lostRestart=false,lostInstall=false,badElf=false,
                   staleRestartProof=false,rollback=false,checkRejected,unrecorded=false,
                   holdInitialCheck=false,progress=false,installError='',otherSession='',locale='en-US'}={}){
 let checks=0,restart=0,scratch=0,install=0,finalReads=0,nonce=0,testNow=0;
 let restartReads=0, lostBeforeAdmission=false, sourceReconciled=false, releaseCheck;
 const runningElf='f'.repeat(64);
 const legacySlot='ota_0',targetSlot='ota_1';
 const ui=loadUi((path,options,fallback)=>{
  const post=options.method==='POST';
  const final=install&&finalReads>(progress?3:1);
  const updated=final&&!rollback;
  const version=updated?stableOffer.version:'0.7.59';
  const slot=updated?targetSlot:legacySlot;
  if(path==='/status')return ok({...status,paired_controllers:1,stable_ota:enabled,version,
    door:{...status.door,state:moving||(moveOnInstall&&checks>0)?'opening':'closed'}});
  if(path==='/session')return ok({token:
    (otherSession==='before'&&checks>0||otherSession==='after'&&restart)?'5'.repeat(32):restart?tokenB:tokenA});
  if(path==='/diagnostics')return ok({version,elf_sha256:
    lostBeforeAdmission&&!sourceReconciled?'6'.repeat(64):updated&&!badElf?stableOffer.elf:runningElf});
  if(path===stableFeed+'/check'&&post){
   checks++;
   if(holdInitialCheck&&checks===1)return new Promise(resolve=>{releaseCheck=()=>resolve(accepted());});
   return checkRejected?{ok:false,status:503,json:async()=>({reason:checkRejected})}:accepted();
  }
  if(path===stableFeed+'/status'&&lostBeforeAdmission&&checks===2)return ok({state:'idle',nonce:0});
  if(path===stableFeed+'/status')return ok(install?{
    state:installError?'error':final?'submitted':'installing',nonce:install,reason:installError
  }:changed&&checks>1?{...offer,offer:'d'.repeat(64)}:offer);
  if(path==='/ota/status'){
   const receiving=progress&&install&&finalReads<3;
   const stale=receiving&&finalReads===0;
   const received=receiving?(finalReads===2?stableOffer.bytes:stableOffer.bytes/2):0;
   if(install)finalReads++;
   return ok({busy:!!install&&!final,pending_verify:!!install&&!final&&!receiving,boot_confirmed:!install||final,
     slot,boot_slot:slot,phase:updated?'confirmed':receiving?'receiving':install&&!final?'probation':'ready',
     received,total:receiving?stableOffer.bytes:0,
     hcp_guard:{nonce:stale?install+1:install,state:install?4:0,retryable:false},
     update_blocked:final&&rollback?'ulp_previous_attempt_failed':
       prepared||scratch?'':'ulp_evidence_or_live_continuity_missing'});
  }
  if(path==='/debug/ulp/restart'&&post){
   restart=Number.parseInt(options.headers['X-ULP-Nonce'],16);
   if(lostRestart)throw new TypeError('connection lost on restart');
   return accepted();
  }
  if(path==='/debug/ulp')return ok({nonce:restart&&staleRestartProof&&restartReads++===0?restart+1:restart,
    software_reset_observed:!!restart,restarted_session:restart?tokenB:''});
  if(path==='/debug/ulp/flash'){
   if(!post)return ok({nonce:scratch,state:!scratch?0:badScratch?7:6,restored:!badScratch,error:badScratch?1:0});
   scratch=Number.parseInt(options.headers['X-ULP-Nonce'],16);return accepted();
  }
  if(path===stableFeed+'/install'&&post){
   if(unrecorded){
    lostBeforeAdmission=true;
    throw new TypeError('connection lost before the device admitted the request');
   }
   install=Number.parseInt(options.headers['X-ULP-Nonce'],16);
   if(lostInstall)throw new TypeError('connection lost on install');
   return accepted();
  }
  return fallback(path);
 },{qrcode,navigator:{languages:[locale]},performance:{now:()=>testNow},
    crypto:{getRandomValues:array=>{array[0]=++nonce;return array;}}});
 return {...ui,advanceTime:ms=>{testNow+=ms;},confirmSource:()=>{sourceReconciled=true;},
  releaseCheck:()=>releaseCheck()};
}
const firmwarePosts=ui=>ui.posts().map(request=>request.path);
async function settleFirmware(ui){
 for(let i=0;i<8;i++){await settle();await ui.expire(1500);}
}

test('stable version click shows a spinner, checks once and exposes the localized offer',async()=>{
 const dev=stableUi({enabled:false});
 await settle();
 assert.equal(dev.element('firmwareUpdate').hidden,true);
 assert.deepEqual(firmwarePosts(dev),[]);
 const ui=stableUi({locale:'de-DE',holdInitialCheck:true});
 await settle();
 ui.element('statusToast').textContent='Die Firmware ist aktuell.';
 await ui.fire('firmwareUpdate:click');
 assert.equal(ui.element('statusToast').textContent,'');
 assert.equal(ui.element('firmwareDialog').open,false);
 assert.equal(ui.element('firmwareUpdate').getAttribute('aria-busy'),'true');
 assert.equal(ui.element('firmwareCheckSpinner').hidden,false);
 assert.equal(ui.element('statusToast').getAttribute('data-visible'),null);
 await ui.fire('firmwareUpdate:click');
 assert.deepEqual(firmwarePosts(ui),[stableFeed+'/check']);
 ui.releaseCheck();await settleFirmware(ui);
 assert.equal(ui.element('firmwareCheckSpinner').hidden,true);
 assert.equal(ui.element('firmwareUpdate').getAttribute('aria-busy'),'false');
 assert.equal(ui.element('firmwareDialog').open,true);
 assert.equal(ui.element('firmwareTitle').textContent,'Version 0.7.60');
 assert.equal(ui.element('firmwareInstall').textContent,'Installieren');
 assert.deepEqual(firmwarePosts(ui),[stableFeed+'/check']);
 assert.deepEqual(Object.entries(ui.posts()[0].options.headers),[['X-Setup-Token',tokenA]]);
 assert.equal(ui.posts()[0].options.body,undefined);
});

test('current firmware shows a short localized toast without opening a dialog',async()=>{
 for(const [locale,expected] of [['en-US','Firmware is up to date.'],['de-DE','Die Firmware ist aktuell.']]){
  const ui=stableUi({locale,offer:{state:'current'}});
  await settle();await ui.fire('firmwareUpdate:click');await settleFirmware(ui);
  assert.equal(ui.element('firmwareDialog').open,false);
  assert.equal(ui.element('firmwareCheckSpinner').hidden,true);
  assert.equal(ui.element('firmwareUpdate').getAttribute('aria-busy'),'false');
  assert.equal(ui.element('statusToast').getAttribute('data-visible'),'true');
  assert.equal(ui.element('statusToast').textContent,expected);
  assert.deepEqual(firmwarePosts(ui),[stableFeed+'/check']);
  await ui.expire(3000);
  assert.equal(ui.element('statusToast').getAttribute('data-visible'),null);
 }
});

test('typed update check refusals stay in the localized toast before polling',async()=>{
 const ui=stableUi({locale:'de-DE',checkRejected:'time_unavailable'});
 await settle();await ui.fire('firmwareUpdate:click');await settleFirmware(ui);
 assert.equal(ui.element('firmwareDialog').open,false);
 assert.equal(ui.element('firmwareCheckSpinner').hidden,true);
 assert.equal(ui.element('firmwareInstall').hidden,true);
 assert.equal(ui.element('statusToast').getAttribute('data-visible'),'true');
 assert.equal(ui.element('statusToast').textContent,'Die Gerätezeit ist noch nicht verfügbar.');
 assert.deepEqual(firmwarePosts(ui),[stableFeed+'/check']);
 assert.ok(!ui.paths().includes(stableFeed+'/status'));
});

test('a non-newer offer is rejected in the toast and never opens the dialog',async()=>{
 const ui=stableUi({offer:{...stableOffer,version:'0.7.59'}});
 await settle();await ui.fire('firmwareUpdate:click');await settleFirmware(ui);
 assert.equal(ui.element('firmwareDialog').open,false);
 assert.equal(ui.element('firmwareInstall').hidden,true);
 assert.equal(ui.element('statusToast').getAttribute('data-visible'),'true');
 assert.equal(ui.element('statusToast').textContent,'The device could not verify the release.');
 assert.deepEqual(firmwarePosts(ui),[stableFeed+'/check']);
});

test('install obtains restart and restored scratch proof with new session and observes final probation',async()=>{
 const ui=stableUi({lostRestart:true,lostInstall:true});
 await settle();
 const toast=ui.element('statusToast'),pageHost=toast.parentElement;
 await ui.fire('firmwareUpdate:click');await settleFirmware(ui);
 assert.equal(toast.parentElement,ui.element('firmwareDialog'));
 await ui.fire('firmwareInstall:click');
 assert.equal(ui.element('firmwareDialog').open,false);
 assert.equal(toast.parentElement,pageHost);
 assert.match(toast.textContent,/Preparing firmware installation/);
 await settleFirmware(ui);
 assert.deepEqual(firmwarePosts(ui),[stableFeed+'/check','/debug/ulp/restart','/debug/ulp/flash',
   stableFeed+'/check',stableFeed+'/install']);
 const [check,restart,flash,recheck,install]=ui.posts();
 assert.equal(check.options.headers['X-Setup-Token'],tokenA);
 assert.equal(restart.options.headers['X-ULP-Nonce'],'00000001');
 assert.equal(restart.options.headers['X-Confirm-ULP-Restart'],'RESTART');
 assert.equal(flash.options.headers['X-Setup-Token'],tokenB);
 assert.equal(flash.options.headers['X-Confirm-ULP-Flash'],'FLASH');
 assert.equal(recheck.options.headers['X-Setup-Token'],tokenB);
 assert.equal(install.options.headers['X-Setup-Token'],tokenB);
 assert.equal(install.options.headers['X-OTA-Offer'],stableOffer.offer);
 assert.equal(install.options.headers['X-Confirm-OTA'],'UPDATE');
 assert.equal(install.options.headers['X-ULP-Nonce'],'00000003');
 assert.equal(install.options.body,undefined);
 assert.match(toast.textContent,/Version 0\.7\.60 installed/);
 assert.equal(toast.getAttribute('data-visible'),'true');
 await ui.expire(3000);
 assert.equal(toast.getAttribute('data-visible'),null);
});

test('firmware progress follows only the confirmed attempt and signed byte total',async()=>{
 const ui=stableUi({prepared:true,progress:true,locale:'de-DE'});
 const toast=ui.element('statusToast'),pageHost=toast.parentElement;
 await settle();await ui.fire('firmwareUpdate:click');await settleFirmware(ui);
 await ui.fire('firmwareInstall:click');await settle();
 assert.equal(ui.element('firmwareDialog').open,false);
 assert.equal(toast.parentElement,pageHost);
 assert.match(toast.textContent,/wird vorbereitet/);
 for(let i=0;i<8;i++)await settle();
 assert.match(toast.textContent,/wird geladen und geprüft/);
 await ui.expire(3000);await settle();
 assert.equal(toast.getAttribute('data-visible'),'true');
 await ui.expire(1500);await settle();
 assert.match(toast.textContent,/50 %/);
 await ui.expire(1500);await settle();
 assert.equal(toast.textContent,'Firmware wird geprüft …');
 await ui.expire(1500);await settle();
 assert.match(toast.textContent,/Bestätigung steht aus/);
 await ui.expire(1500);await settle();
 assert.equal(toast.textContent,'Version 0.7.60 wurde installiert.');
});

test('installer heap refusal is reported below the page after the dialog closes',async()=>{
 const ui=stableUi({prepared:true,installError:'insufficient_memory',locale:'de-DE'});
 await settle();await ui.fire('firmwareUpdate:click');await settleFirmware(ui);
 await ui.fire('firmwareInstall:click');await settleFirmware(ui);
 assert.equal(ui.element('firmwareDialog').open,false);
 assert.equal(ui.element('statusToast').textContent,'Zu wenig freier Speicher für das Firmware-Update.');
 assert.deepEqual(firmwarePosts(ui),[stableFeed+'/check',stableFeed+'/check',stableFeed+'/install']);
});

test('a stale restart nonce cannot permit scratch writes',async()=>{
 const ui=stableUi({staleRestartProof:true});
 await settle();await ui.fire('firmwareUpdate:click');await settleFirmware(ui);
 await ui.fire('firmwareInstall:click');
 for(let i=0;i<8;i++)await settle();
 assert.deepEqual(firmwarePosts(ui),[stableFeed+'/check','/debug/ulp/restart']);
 assert.match(ui.element('statusToast').textContent,/HCP bus/);
 await settleFirmware(ui);
 assert.match(ui.element('statusToast').textContent,/installed/);
});

test('an unrelated LAN session cannot authorize preparation or installation',async()=>{
 for(const otherSession of ['before','after']){
  const ui=stableUi({otherSession});
  await settle();await ui.fire('firmwareUpdate:click');await settleFirmware(ui);
  await ui.fire('firmwareInstall:click');await settleFirmware(ui);
  assert.deepEqual(firmwarePosts(ui),otherSession==='before'?[stableFeed+'/check']:
    [stableFeed+'/check','/debug/ulp/restart']);
  assert.match(ui.element('statusToast').textContent,/device session changed/);
 }
});

test('moving or changing feedback, bad scratch proof and a changed offer prevent install',async()=>{
 for(const [args,count,message] of [
   [{moving:true},1,/stationary door/],
   [{moveOnInstall:true},1,/stationary door/],
   [{badScratch:true},3,/preparation failed/],
   [{changed:true,prepared:true},2,/available release changed/]
 ]){
  const ui=stableUi(args);
  await settle();await ui.fire('firmwareUpdate:click');await settleFirmware(ui);
  if(args.moving)assert.equal(ui.element('firmwareInstall').disabled,true);
  await ui.fire('firmwareInstall:click');await settleFirmware(ui);
  assert.equal(ui.posts().length,count);
  assert.ok(!firmwarePosts(ui).includes(stableFeed+'/install'));
  assert.match(ui.element('statusToast').textContent,message);
 }
});

test('an expired offer requires a new check and a rollback never presents success',async()=>{
 const expired=stableUi();
 await settle();await expired.fire('firmwareUpdate:click');await settleFirmware(expired);
 expired.advanceTime(120000);
 await expired.fire('firmwareInstall:click');await settleFirmware(expired);
 assert.deepEqual(firmwarePosts(expired),[stableFeed+'/check']);
 assert.match(expired.element('statusToast').textContent,/offer expired/);

 const ui=stableUi({prepared:true,rollback:true,lostInstall:true});
 await settle();await ui.fire('firmwareUpdate:click');await settleFirmware(ui);
 await ui.fire('firmwareInstall:click');await settleFirmware(ui);
 assert.deepEqual(firmwarePosts(ui),[stableFeed+'/check',stableFeed+'/check',stableFeed+'/install']);
 assert.match(ui.element('statusToast').textContent,/previous firmware is active/);
});

test('mismatched ELF cannot confirm success and re-opening observes with GET only',async()=>{
 const ui=stableUi({prepared:true,badElf:true,lostInstall:true});
 await settle();await ui.fire('firmwareUpdate:click');await settleFirmware(ui);
 await ui.fire('firmwareInstall:click');await settleFirmware(ui);
 ui.advanceTime(460000);await settleFirmware(ui);
 assert.match(ui.element('statusToast').textContent,/Installation status is unknown/);
 await ui.poll();await ui.fire('firmwareUpdate:click');await settleFirmware(ui);
 assert.equal(ui.element('firmwareDialog').open,false);
 assert.deepEqual(firmwarePosts(ui),[stableFeed+'/check',stableFeed+'/check',stableFeed+'/install']);
});

test('lost unrecorded install consumes its single deadline and can reconcile only with fresh same-source evidence',async()=>{
 const ui=stableUi({prepared:true,unrecorded:true});
 await settle();await ui.fire('firmwareUpdate:click');await settleFirmware(ui);
 await ui.fire('firmwareInstall:click');await settleFirmware(ui);
 const posts=[stableFeed+'/check',stableFeed+'/check',stableFeed+'/install'];
 assert.deepEqual(firmwarePosts(ui),posts);
 assert.equal(ui.element('firmwareDialog').open,false);

 ui.advanceTime(455000);await settleFirmware(ui);await ui.poll();
 assert.match(ui.element('statusToast').textContent,/Installation status is unknown/);
 await ui.fire('firmwareUpdate:click');await settle();
 assert.equal(ui.element('firmwareDialog').open,false);
 assert.match(ui.element('statusToast').textContent,/Installation status is unknown/);
 assert.deepEqual(firmwarePosts(ui),posts);

 ui.confirmSource();
 await ui.fire('firmwareUpdate:click');await settle();
 assert.match(ui.element('statusToast').textContent,/recorded no installation/);
 assert.deepEqual(firmwarePosts(ui),posts);
 assert.equal(ui.element('firmwareInstall').hidden,true);
 await ui.fire('firmwareUpdate:click');await settleFirmware(ui);
 assert.deepEqual(firmwarePosts(ui),[...posts,stableFeed+'/check']);
});

const loadSyslogUi = (post = () => ok({ok:true})) => loadUi((path,options,fallback)=>{
  if(path==='/syslog')return options.method==='POST'?post(options):ok({...syslogStatus});
  return fallback(path);
});
test('Syslog prefills its single target field and leaves it alone while the popup is open',async()=>{
  let port=1514;
  const ui=loadUi((path,options,fallback)=>path==='/syslog'?ok({...syslogStatus,port}):fallback(path));
  await settle();assert.equal(ui.element('syslogSummary').textContent,'UDP aktiv');
  await ui.fire('settingSyslog:click');
  const input=ui.element('syslogTarget');
  assert.equal(input.value,'192.0.2.8:1514');
  assert.equal(ui.element('statusToast').textContent,'');
  assert.doesNotMatch(ui.html,/gesendet ·|verworfen/);
  port=1515;await ui.poll();
  assert.equal(input.value,'192.0.2.8:1514');
  input.value='192.0.2.9:5514';await ui.fire('syslogTarget:input');await ui.poll();
  assert.equal(input.value,'192.0.2.9:5514');
  await ui.fire('syslogCancel:click');await ui.fire('settingSyslog:click');
  assert.equal(input.value,'192.0.2.8:1515');
});
test('Syslog saves IP:PORT with the current session and defaults to 514 for an IP alone',async()=>{
  for(const [input,port] of [['192.0.2.9:5514','5514'],['192.0.2.9','514']]){
    const ui=loadSyslogUi();await settle();await ui.fire('settingSyslog:click');
    ui.element('syslogTarget').value=input;
    await ui.fire('syslogForm:submit');
    assert.equal(ui.posts().length,1);const post=ui.posts()[0];assert.equal(post.path,'/syslog');
    assert.equal(post.options.headers['Content-Type'],'application/x-www-form-urlencoded');
    const body=new URLSearchParams(String(post.options.body));
    assert.deepEqual(Object.fromEntries(body),{server:'192.0.2.9',port,confirm:'SYSLOG',token:tokenA});
    assert.equal(ui.element('statusToast').textContent,'');
  }
});
test('Syslog accepts an empty field to disable forwarding and rejects invalid input without a POST',async()=>{
  const ui=loadSyslogUi();await settle();await ui.fire('settingSyslog:click');
  const input=ui.element('syslogTarget');
  for(const value of ['host.local:514','192.0.2.256:514','224.0.0.1:514','192.0.2.9:0',
    '192.0.2.9:65536','192.0.2.9:','192.0.2.9:514:9',':514']){
    input.value=value;await ui.fire('syslogForm:submit');
    assert.equal(input.getAttribute('aria-invalid'),'true');
    assert.equal(ui.posts().length,0);
  }
  input.value='';await ui.fire('syslogForm:submit');
  assert.equal(ui.posts().length,1);assert.equal(new URLSearchParams(String(ui.posts()[0].options.body)).get('server'),'');
});
test('a lost Syslog save response retains the draft and never replays the change',async()=>{
  const ui=loadSyslogUi(()=>{throw new TypeError('connection lost');});await settle();
  await ui.fire('settingSyslog:click');
  ui.element('syslogTarget').value='192.0.2.9:5514';await ui.fire('syslogTarget:input');
  await ui.fire('syslogForm:submit');await ui.poll();
  assert.equal(ui.posts().length,1);assert.equal(ui.element('syslogTarget').value,'192.0.2.9:5514');
  assert.match(ui.element('statusToast').textContent,/nicht automatisch wiederholt/);
});
test('a Syslog persistence failure preserves the draft and exposes the failure',async()=>{
  const ui=loadSyslogUi(()=>rejected(503,'Syslog persistence failed; refresh status'));await settle();
  await ui.fire('settingSyslog:click');
  ui.element('syslogTarget').value='192.0.2.9:514';await ui.fire('syslogTarget:input');
  await ui.fire('syslogForm:submit');
  assert.equal(ui.posts().length,1);
  assert.equal(ui.element('statusToast').textContent,'Die Syslog-Einstellungen konnten nicht gespeichert werden. Prüfe den Status.');
  assert.equal(ui.element('syslogTarget').value,'192.0.2.9:514');
});

test('diagnosis is on demand and copy and download share only the typed preview',async()=>{
  const copied=[];
  const witness='private-garage-witness';
  const sample={
    schema:1,version:'0.7.57-dev',board:'atoms3_lite_a131',uptime_ms:3_723_000,
    elf_sha256:witness,reset_reason:'task_watchdog',
    heap:{free_internal:42048,minimum_internal:21504,largest_internal:32768,secret:witness},
    hcp:{connected:true,contact_age_ms:42,door_state:'moving_to_half',
      counters:{status_polls:7,crc_errors:0,malformed_frames:2,unknown:witness},
      last_broadcast:{registers:[65535]},transport:{first_error:{hex:witness}}},
    crash:{status:'valid',build_match:'foreign',task:witness,backtrace:[3221226469]},
    monitoring:{limited:false,heap:{history:{bucket_seconds:300,first_bucket:0,
      samples:[[42048,32768],null,[21504,8192]]}}},
    log:{entries:[{text:witness}]},ip:'192.0.2.253',token:tokenB
  };
  const ui=loadUi((path,options,fallback)=>path==='/diagnostics'?ok(sample):
    path==='/status'?ok({...status,network:{ssid:witness,reconnects:3,lease_losses:0}}):fallback(path),
    {qrcode,navigator:{clipboard:{writeText:async value=>copied.push(value)}}});
  await settle();
  assert.ok(!ui.paths().includes('/diagnostics'));
  await ui.fire('settingDiagnosis:click');
  assert.equal(ui.element('settingsDialog').open,true);
  assert.equal(ui.element('diagnosisPanel').hidden,false);
  assert.equal(ui.element('diagnosisHcp').textContent,'Frischer Buskontakt');
  assert.equal(ui.element('diagnosisWifi').textContent,'Verbunden');
  assert.match(ui.element('diagnosisHeapHistory').textContent,/21\.504 B frei · 8\.192 B größter Block · Minima aus 2\/3/);
  assert.match(ui.element('diagnosisHeapHistory').textContent,/Intervallstarts nach 0–10 min Laufzeit/);
  assert.match(ui.element('diagnosisCrash').textContent,/andere Firmware/);
  assert.equal(ui.element('diagnosisCrashHint').hidden,false);
  await ui.poll();
  assert.equal(ui.paths().filter(path=>path==='/diagnostics').length,1);
  assert.equal(ui.posts().length,0);

  const value=ui.element('supportPreview').value;
  assert.match(value,/Firmware: 0\.7\.57-dev/);
  assert.match(value,/HCP-CRC-Fehler: 0/);
  assert.match(value,/WLAN-Neuverbindungen: 3/);
  for(const secret of [witness,status.ip,tokenA,tokenB,'192.0.2.253','moving_to_half','65535','3221226469',pairing.code,pairing.payload]){
    assert.ok(!value.includes(secret));
  }
  assert.equal(decodeURIComponent(ui.element('supportDownload').getAttribute('href').split(',')[1]),value);
  await ui.fire('supportCopy:click');
  assert.deepEqual(copied,[value]);
  assert.match(ui.element('statusToast').textContent,/kopiert/);
  await ui.fire('diagnosisClose:click');
  assert.equal(ui.element('settingsDialog').open,false);
  await ui.fire('settingHomekit:click');
  assert.equal(ui.element('diagnosisPanel').hidden,true);
  assert.equal(ui.element('homekitPanel').hidden,false);
});

test('diagnosis never mixes a new boot report with an earlier boot status',async()=>{
  let session=tokenA,network={reconnects:23,lease_losses:5},finishReport;
  const ui=loadUi((path,options,fallback)=>{
    if(path==='/status')return ok({...status,network});
    if(path==='/session')return ok({token:session});
    if(path==='/diagnostics')return new Promise(resolve=>{finishReport=resolve;});
    return fallback(path);
  });
  await settle();
  await ui.fire('settingDiagnosis:click');
  session=tokenB;
  network={reconnects:1,lease_losses:0};
  const report={schema:1,version:'0.7.57-dev',uptime_ms:120,reset_reason:'software'};
  finishReport(ok(report));
  await settle();
  const preview=ui.element('supportPreview');
  assert.match(preview.value,/Firmware: 0\.7\.57-dev/);
  assert.match(preview.value,/WLAN-Neuverbindungen: Nicht verfügbar/);
  assert.match(preview.value,/WLAN-Verluste der IP-Adresse: Nicht verfügbar/);
  assert.doesNotMatch(preview.value,/WLAN-Neuverbindungen: 23/);

  await ui.poll();
  await ui.fire('diagnosisReload:click');
  finishReport(ok(report));
  await settle();
  assert.match(preview.value,/WLAN-Neuverbindungen: 1/);
  assert.equal(ui.posts().length,0);
});

test('older or malformed diagnostics keep missing fields explicit and offline refresh preserves the preview',async()=>{
  let offline=false;
  const ui=loadUi((path,options,fallback)=>path==='/diagnostics'?
    (offline?rejected(503,'private-error-detail'):ok({
      schema:1,version:'0.7.57-dev\nprivate-field',board:'private-field',reset_reason:'__proto__',
      crash:{status:'valid',task:'private-field'},
      hcp:{connected:'true',contact_age_ms:1.5,counters:{crc_errors:'private-field'}},
      heap:{free_internal:-1},
      monitoring:{heap:{history:{bucket_seconds:300,first_bucket:0,samples:Array(289).fill(null)}}}
    })):fallback(path));
  await settle();
  await ui.fire('settingDiagnosis:click');
  const preview=ui.element('supportPreview'),value=preview.value;
  assert.match(value,/Firmware: Nicht verfügbar/);
  assert.match(value,/HCP-Bus: Nicht verfügbar/);
  assert.match(value,/Interner Heap: Nicht verfügbar/);
  assert.match(value,/Heap-Verlauf dieses Starts: Nicht verfügbar/);
  assert.match(value,/Firmwareabgleich des Dumps: Nicht verfügbar/);
  assert.doesNotMatch(value,/private-field|__proto__/);
  offline=true;
  await ui.fire('diagnosisReload:click');
  assert.match(ui.element('statusToast').textContent,/Sichtbar ist der letzte Bericht/);
  assert.equal(preview.value,value);
  await ui.fire('supportCopy:click');
  assert.match(ui.element('statusToast').textContent,/Bericht markiert/);
  await ui.expire(3000);
  assert.match(ui.element('statusToast').textContent,/Sichtbar ist der letzte Bericht/);
  await ui.fire('diagnosisClose:click');
  assert.equal(ui.element('statusToast').getAttribute('data-visible'),null);
});

test('failed initial diagnostics leaves a preview with explicit unavailable evidence',async()=>{
  const ui=loadUi((path,options,fallback)=>path==='/diagnostics'?rejected(503,'private-error-detail'):fallback(path));
  await settle();
  await ui.fire('settingDiagnosis:click');
  assert.equal(ui.element('diagnosisReload').disabled,false);
  assert.equal(ui.element('supportDetails').hidden,false);
  assert.match(ui.element('statusToast').textContent,/konnte nicht abgerufen werden/);
  assert.match(ui.element('supportPreview').value,/Gerätediagnose: Nicht verfügbar/);
  assert.doesNotMatch(ui.element('supportPreview').value,/private-error-detail/);
});

test('unpaired: the code is shown and fetched with the home-network session token', async () => {
  const ui = loadUi();
  assert.equal(ui.element('pairing').hidden, true);
  assert.equal(ui.element('newCode').disabled, true);
  await settle();
  assert.deepEqual(pairingPaths(ui), ['/status', '/session', '/pairing']);
  assert.equal(ui.calls.find(call => call.path === '/pairing').options.headers['X-Setup-Token'], tokenA);
  assert.equal(ui.element('pairing').hidden, false);
  assert.equal(ui.element('code').textContent, '111-22-333');
  assert.match(ui.element('qr').innerHTML, /^<svg [^>]*viewBox="0 0 29 29"/, 'version 1 plus the quiet zone');
  assert.equal(ui.element('newCode').disabled, false);
  assert.equal(ui.element('homekit').textContent, 'Nicht gekoppelt');
  assert.equal(ui.element('paired').hidden, true);
  assert.equal(ui.element('unpair').disabled, true);
});

test('status is rendered for everyone', async () => {
  const ui = loadUi();
  await settle();
  assert.equal(ui.element('deviceIp').textContent, status.ip);
  assert.equal(ui.element('version').textContent, 'test');
  assert.equal(ui.element('wifi').textContent, 'Verbunden · 192.0.2.7');
  assert.doesNotMatch(ui.html,/id="(?:settingBus|busPanel|uptime)"/);
});

test('the card footer follows the current address and diagnostics links the exact release source', async () => {
  let next = status;
  const ui = loadUi((path, options, fallback) => path === '/status' ? ok({ ...next }) : fallback(path));
  await settle();
  assert.doesNotMatch(ui.html, /<header>|class="product-icon"|class="support-tools"/);
  const card = ui.html.match(/<section id="doorCard"[^>]*>[\s\S]*?<\/section>/)?.[0] ?? '';
  assert.match(card, /<footer class="device-meta">\s*<button id="settingDiagnosis"[^>]*>supramatic-hcp-esp32<\/button>/);
  assert.equal(ui.element('deviceIp').textContent, status.ip);
  assert.equal(ui.element('firmwareSource').hidden, true);
  for (const [patch, shown] of [
    [{ ip: '192.0.2.19', version: '0.7.55-dev' }, '192.0.2.19'],
    [{ connected: false }, ''],
    [{ ip: '0.0.0.0' }, ''],
    [{ ip: undefined }, '']
  ]) {
    next = { ...status, version: '0.7.55-dev', ...patch };
    await ui.poll();
    assert.equal(ui.element('deviceIp').textContent, shown);
    assert.equal(ui.element('deviceIpGroup').hidden, !shown);
    assert.equal(ui.element('version').textContent, '0.7.55-dev');
    assert.equal(ui.element('firmwareSource').getAttribute('href'),
      'https://0bu.github.io/supramatic-hcp-esp32/versions/0.7.55-dev/source.tar.gz');
    assert.equal(ui.element('firmwareSource').hidden, false);
  }
  next = { ...status, version: '../latest' };
  await ui.poll();
  assert.equal(ui.element('firmwareSource').getAttribute('href'), null);
  assert.equal(ui.element('firmwareSource').hidden, true);
});

test('the card preserves saved names and localizes the empty and legacy defaults', async () => {
  for (const [locale, defaultName, title] of [
    ['de-DE', 'Garagentor', 'Garagenkarte umbenennen'],
    ['en-GB', 'Garage door', 'Rename garage card']
  ]) {
    let storedName;
    const openUi = () => loadUi((path, options, fallback) => {
      if (path === '/status') return ok({ ...status, door_name: storedName });
      if (path === '/door-name') {
        storedName = new URLSearchParams(String(options.body)).get('name');
        return ok({ ok:true });
      }
      return fallback(path);
    }, {qrcode,navigator:{languages:[locale]}});
    const ui = openUi();
    await settle();
    assert.equal(ui.element('settingName').textContent,defaultName);
    assert.equal(ui.element('settingName').disabled,true);
    assert.equal(ui.posts().length,0);

    storedName='';
    await ui.poll();
    await ui.fire('settingName:click');
    assert.equal(ui.element('popupTitle').textContent,title);
    assert.equal(ui.element('doorNameInput').getAttribute('placeholder'),defaultName);
    assert.equal(ui.element('doorNameInput').value,'');
    ui.element('doorNameInput').value='  Garage  ';
    await ui.poll();
    assert.equal(ui.element('doorNameInput').value,'  Garage  ');
    await ui.fire('doorNameForm:submit');
    assert.equal(ui.posts().length,1);
    assert.equal(ui.posts()[0].path,'/door-name');
    assert.deepEqual(Object.fromEntries(new URLSearchParams(String(ui.posts()[0].options.body))),
      {name:'Garage',confirm:'NAME',token:tokenA});
    assert.equal(ui.element('settingName').textContent,'Garage');
    assert.equal(ui.element('settingsDialog').open,false);

    const reloaded = openUi();
    await settle();
    assert.equal(reloaded.element('settingName').textContent,'Garage');
    await reloaded.fire('settingName:click');
    assert.equal(reloaded.element('doorNameInput').value,'Garage');
    reloaded.element('doorNameInput').value='';
    await reloaded.fire('doorNameForm:submit');
    assert.equal(storedName,'');
    assert.equal(reloaded.element('settingName').textContent,defaultName);
    const reset = openUi();
    await settle();
    assert.equal(reset.element('settingName').textContent,defaultName);
  }
});

test('an invalid or rejected garage card name keeps the last saved name', async () => {
  const ui = loadUi((path, options, fallback) => path === '/door-name' ?
    rejected(503,'Garage card name persistence failed; refresh status') : fallback(path));
  await settle();
  await ui.fire('settingName:click');
  ui.element('doorNameInput').value='ä'.repeat(25);
  await ui.fire('doorNameForm:submit');
  assert.equal(ui.posts().length,0);
  assert.equal(ui.element('doorNameInput').getAttribute('aria-invalid'),'true');
  ui.element('doorNameInput').value='Freie Garage';
  await ui.fire('doorNameInput:input');
  await ui.fire('doorNameForm:submit');
  assert.equal(ui.posts().length,1);
  assert.equal(ui.element('settingsDialog').open,true);
  assert.equal(ui.element('doorNameInput').value,'Freie Garage');
  assert.equal(ui.element('settingName').textContent,'Garagentor');
  assert.match(ui.element('statusToast').textContent,/Kartenname konnte nicht gespeichert/);
});

test('paired: no code is requested, a shown code leaves the page, and unpairing is offered', async () => {
  let paired = 0;
  const ui = loadUi((path, options, fallback) => path === '/status' ? ok({ ...status, paired_controllers: paired }) : fallback(path));
  await settle();
  assert.equal(ui.element('code').textContent, '111-22-333');
  paired = 1; ui.calls.length = 0;
  await ui.poll();
  assert.deepEqual(pairingPaths(ui), ['/status', '/session']);
  assert.equal(ui.element('pairing').hidden, true);
  assert.equal(ui.element('code').textContent, '—');
  assert.equal(ui.element('qr').innerHTML, '');
  assert.equal(ui.element('newCode').disabled, true);
  assert.equal(ui.element('homekitDetail').textContent, 'Gekoppelt · 1 Controller');
  assert.equal(ui.element('paired').hidden, false);
  assert.equal(ui.element('unpair').disabled, false);
});

test('the HomeKit button unpairs directly once and shows the code', async () => {
  let paired = 1;
  const ui = loadUi((path, options, fallback) => {
    if (options.method === 'POST') { paired = 0; return ok({ ok: true }); }
    return path === '/status' ? ok({ ...status, paired_controllers: paired }) : fallback(path);
  });
  await settle();
  await ui.fire('settingHomekit:click');
  assert.equal(ui.posts().length,0);
  await ui.fire('unpair:click');
  assert.doesNotMatch(ui.html,/id="confirmDialog"/);
  const posts = ui.posts();
  assert.deepEqual(posts.map(c => c.path), ['/unpair']);
  assert.equal(posts[0].options.body.get('confirm'), 'UNPAIR');
  assert.equal(posts[0].options.body.get('token'), tokenA);
  assert.equal(ui.element('statusToast').textContent, '');
  assert.equal(ui.element('paired').hidden, true);
  assert.equal(ui.element('code').textContent, '111-22-333');
});

test('a lost unpair response is never replayed', async () => {
  const ui = loadUi((path, options, fallback) => options.method === 'POST' ? new Promise(() => {}) : path === '/status' ? ok({ ...status, paired_controllers: 1 }) : fallback(path));
  await settle();
  await ui.fire('settingHomekit:click');
  await ui.fire('unpair:click');
  await ui.expire();
  await ui.poll(); await ui.fire('window:online'); await ui.fire('document:visibilitychange');
  assert.deepEqual(ui.posts().map(c => c.path), ['/unpair']);
  assert.match(ui.element('statusToast').textContent, /nicht automatisch wiederholt/);
});

test('pairing between the status and code reads (409) hides the code without an error', async () => {
  const ui = loadUi((path, options, fallback) => path === '/pairing' ? rejected(409, 'Already paired') : fallback(path));
  await settle();
  assert.equal(ui.element('pairing').hidden, true);
  assert.equal(ui.element('statusToast').textContent, '');
});

test('storage faults and HomeKit not ready request no code', async () => {
  for (const [patch, text] of [[{ storage_error: true }, 'Speicherfehler'], [{ hap_ready: false }, 'Wird vorbereitet']]) {
    const ui = loadUi((path, options, fallback) => path === '/status' ? ok({ ...status, ...patch }) : fallback(path));
    await settle();
    assert.deepEqual(pairingPaths(ui), ['/status']);
    assert.equal(ui.element('pairing').hidden, true);
    assert.equal(ui.element('homekit').textContent, text);
  }
});

test('invalid status fails closed and a connection error clears once the device answers', async () => {
  let invalid = true;
  const ui = loadUi((path, options, fallback) => path === '/status' && invalid ? ok({ ...status, paired_controllers: 'x' }) : fallback(path));
  await settle();
  assert.equal(ui.element('pairing').hidden, true);
  assert.equal(ui.element('newCode').disabled, true);
  assert.match(ui.element('statusToast').textContent, /Ungültiger Status/);
  invalid = false; await ui.poll();
  assert.equal(ui.element('statusToast').textContent, '');
  assert.equal(ui.element('pairing').hidden, false);
});

test('a new code is requested once with ROTATE and the current token, then re-read', async () => {
  let code = pairing.code, current = tokenA;
  const ui = loadUi((path, options, fallback) => {
    if (options.method === 'POST') { code = '444-55-666'; current = tokenB; return ok({ ok: true }); }
    if (path === '/session') return ok({ token: current });
    if (path === '/pairing') return ok({ ...pairing, code });
    return fallback(path);
  });
  await settle();
  await ui.fire('newCode:click');
  const posts = ui.posts();
  assert.deepEqual(posts.map(c => c.path), ['/pairing-code']);
  assert.equal(posts[0].options.body.get('confirm'), 'ROTATE');
  assert.equal(posts[0].options.body.get('token'), tokenA);
  assert.equal(ui.element('code').textContent, '444-55-666');
  assert.equal(ui.element('statusToast').textContent, '');
});

test('a lost code-rotation response is never replayed', async () => {
  const ui = loadUi((path, options, fallback) => options.method === 'POST' ? new Promise(() => {}) : fallback(path));
  await settle();
  await ui.fire('newCode:click');
  await ui.expire();
  await ui.poll(); await ui.fire('window:online'); await ui.fire('document:visibilitychange');
  assert.deepEqual(ui.posts().map(c => c.path), ['/pairing-code']);
  assert.match(ui.element('statusToast').textContent, /nicht automatisch wiederholt/);
});

test('hung reads time out and recover', async () => {
  let hang = true;
  const ui = loadUi((path, options, fallback) => hang ? new Promise(() => {}) : fallback(path));
  await settle();
  await ui.expire();
  assert.equal(ui.timers.size, 0);
  assert.match(ui.element('statusToast').textContent, /Zeitüberschreitung/);
  hang = false; await ui.poll();
  assert.equal(ui.element('newCode').disabled, false);
});

test('the QR code carries exactly the setup payload, black on white with a quiet zone', async () => {
  const ui = loadUi();
  await settle();
  const svg = ui.element('qr').innerHTML;
  const reference = qrcode(0, 'M');
  reference.addData(pairing.payload, 'Alphanumeric');
  reference.make();
  const dark = [];
  for (let row = 0; row < reference.getModuleCount(); row++)
    for (let col = 0; col < reference.getModuleCount(); col++)
      if (reference.isDark(row, col)) dark.push(`M${col + 4} ${row + 4}h1v1h-1z`);
  assert.ok(svg.includes(`<path d="${dark.join('')}" fill="#000"/>`), 'every dark module of the payload, offset by four modules');
  assert.ok(svg.includes('<rect width="29" height="29" fill="#fff"/>'));
});

test('no QR code for a malformed payload or without the library; the digits stay', async () => {
  for (const [payload, globals] of [['X-HM://short', { qrcode }], ['X-HM://0023isywyabcd', { qrcode }], [pairing.payload, {}]]) {
    const ui = loadUi((path, options, fallback) => path === '/pairing' ? ok({ ...pairing, payload }) : fallback(path), globals);
    await settle();
    assert.equal(ui.element('qr').innerHTML, '');
    assert.equal(ui.element('code').textContent, '111-22-333');
  }
});


test('normal dashboard polling never collects a support snapshot', async()=>{
 const ui=loadUi();
 await settle();
 assert.equal(ui.element('diagnosisPanel').hidden,true);
 assert.equal(ui.element('supportPreview').value,'');
 assert.ok(!ui.paths().includes('/diagnostics'));
 await ui.poll();
 assert.ok(!ui.paths().includes('/diagnostics'));
});

test('WLAN exposes the IP and a valid mDNS name in its tooltip without a popup',async()=>{
 for(const hostname of ['supramatic-hcp-esp32-ABCDEF123456.local','<script>','',undefined]){
  const ui=loadUi((path,options,fallback)=>path==='/status'?ok({...status,hostname}):fallback(path));
  await settle();
  assert.equal(ui.element('homeAddress').textContent,hostname==='supramatic-hcp-esp32-ABCDEF123456.local'?hostname:'');
  assert.ok(ui.element('wifi').textContent.includes(status.ip));
  await ui.fire('settingWifi:click');
  assert.equal(ui.element('settingsDialog').open,false);
  assert.equal(ui.element('settingWifi').hasAttribute('data-tooltip-open'),true);
 }
});


test('HomeKit setup stays available without button authorization or an elapsed-time limit', async()=>{
 let uptime=0;
 const ui=loadUi((path,options,fallback)=>path==='/status'?ok({...status,uptime_ms:uptime}):fallback(path));
 await settle();
 for(const next of [300001,3600000,86400000]){
  uptime=next;await ui.poll();
  assert.equal(ui.element('pairing').hidden,false);
  assert.equal(ui.element('code').textContent,pairing.code);
  assert.match(ui.element('qr').innerHTML,/^<svg /);
  assert.equal(ui.element('newCode').disabled,false);
 }
 assert.equal(ui.posts().length,0);
 assert.doesNotMatch(ui.html,/id="(?:maintenanceStatus|lockMaintenance)"/);
});





test('OTA panel is not exposed in the home web UI', async () => {
 const ui = loadUi();
 await settle();
 assert.throws(() => ui.element('otaPanel'), /no element #otaPanel/);
 assert.throws(() => ui.element('otaUpload'), /no element #otaUpload/);
 assert.throws(() => ui.element('otaFile'), /no element #otaFile/);
});

test('Matter: commissioned shows active state and allows unpairing via MUNPAIR', async () => {
 let matter = 'active';
 const ui = loadUi((path, options, fallback) => {
  if (options.method === 'POST') { matter = 'closed'; return ok({ ok: true }); }
  return path === '/status' ? ok({ ...status, matter }) : fallback(path);
 });
 await settle();
 assert.equal(ui.element('matter').textContent, 'Verbunden');
 assert.equal(ui.element('matterPaired').hidden, false);
 assert.equal(ui.element('matterPairing').hidden, true);
 assert.equal(ui.element('matterClosed').hidden, true);
 assert.equal(ui.element('matterUnpair').disabled, false);
 assert.equal(ui.element('matterOpen').disabled, true);

 await ui.fire('settingMatter:click');
 assert.equal(ui.posts().length,0);
 await ui.fire('matterUnpair:click');
 const posts = ui.posts();
 assert.deepEqual(posts.map(c => c.path), ['/matter/unpair']);
 assert.equal(posts[0].options.body.get('confirm'), 'MUNPAIR');
 assert.equal(posts[0].options.body.get('token'), tokenA);
 assert.equal(ui.element('statusToast').textContent, '');
 assert.equal(ui.element('matterPaired').hidden, true);
 assert.equal(ui.element('matterClosed').hidden, false);
});

test('Matter: a closed commissioning window offers reopening instead of a dead QR code', async () => {
 const ui = loadUi((path, options, fallback) =>
  path === '/status'
   ? ok({ ...status, matter: 'commissioning', matter_window_open: false })
   : path === '/matter/pairing'
    ? ok({ error: 'Commissioning window is closed' }, 409)
    : fallback(path));
 await settle();
 assert.equal(ui.element('matterPairing').hidden, true);
 assert.equal(ui.element('matterCode').textContent, '—');
 assert.equal(ui.element('matterQr').innerHTML, '');
 assert.equal(ui.element('matterClosed').hidden, false);
 assert.equal(ui.element('matterOpen').disabled, false);
});

test('Matter: commissioning window fetches codes and displays QR', async () => {
 const matterPairing = { code: '3497-283-9124', payload: 'MT:Y.K9042C00KA0648G00' };
 const ui = loadUi((path, options, fallback) => {
  if (path === '/matter/pairing') return ok(matterPairing);
  return path === '/status'
   ? ok({ ...status, matter: 'commissioning', matter_window_open: true })
   : fallback(path);
 });
 await settle();
 assert.deepEqual(pairingPaths(ui), ['/status', '/session', '/pairing', '/matter/pairing']);
 assert.equal(ui.element('matter').textContent, 'Einrichtung läuft');
 assert.equal(ui.element('matterPairing').hidden, false);
 assert.equal(ui.element('matterCode').textContent, '3497-283-9124');
 assert.match(ui.element('matterQr').innerHTML, /^<svg /);
 assert.equal(ui.element('matterPaired').hidden, true);
 assert.equal(ui.element('matterClosed').hidden, true);
});

test('Matter: closed window allows opening via MOPEN', async () => {
 let matter = 'closed';
 const ui = loadUi((path, options, fallback) => {
  if (options.method === 'POST') { matter = 'commissioning'; return ok({ ok: true }); }
  return path === '/status' ? ok({ ...status, matter }) : fallback(path);
 });
 await settle();
 assert.equal(ui.element('matter').textContent, 'Nicht verbunden');
 assert.equal(ui.element('matterClosed').hidden, false);
 assert.equal(ui.element('matterOpen').disabled, false);
 assert.equal(ui.element('matterUnpair').disabled, true);

 await ui.fire('matterOpen:click');
 const posts = ui.posts();
 assert.deepEqual(posts.map(c => c.path), ['/matter/open']);
 assert.equal(posts[0].options.body.get('confirm'), 'MOPEN');
 assert.equal(posts[0].options.body.get('token'), tokenA);
 assert.equal(ui.element('statusToast').textContent, '');
});

test('tapping the door starts, stops, and reverses after observed travel', async () => {
 const door = { ...status.door };
 const ui = loadUi((path, options, fallback) => path === '/status' ?
  ok({ ...status, door:{...door} }) : fallback(path));
 await settle();
 for(const [current,position,label,command] of [
  ['closed',0,'Garagentor öffnen','open'],
  ['opening',80,'Garagentor anhalten','stop'],
  ['stopped',80,'Garagentor schließen','close'],
  ['closing',40,'Garagentor anhalten','stop'],
  ['stopped',40,'Garagentor öffnen','open'],
  ['open',200,'Garagentor schließen','close']
 ]){
  door.state=current;door.position_200=position;
  await ui.poll();
  assert.equal(ui.element('doorArt').getAttribute('aria-label'),label);
  assert.equal(ui.element('statusToast').textContent,'');
  await ui.fire('doorArt:pointerdown',pointer(80));
  await ui.fire('doorArt:pointerup',pointer(82));
  await ui.fire('doorArt:click',{detail:1});
  assert.equal(ui.posts().at(-1).options.body.get('command'),command);
 }
 assert.deepEqual(ui.posts().map(post=>post.options.body.get('command')),['open','stop','close','stop','open','close']);
 assert.equal(ui.posts()[0].options.body.get('token'),tokenA);
 assert.doesNotMatch(ui.html,/id="(?:doorAction|doorClose|doorPct|doorHint|doorState)"/);
});

test('door supports keyboard activation and keeps drive errors visible in the shared toast', async () => {
 const door = { ...status.door };
 const ui = loadUi((path, options, fallback) => path === '/status' ?
  ok({ ...status, door:{...door} }) : fallback(path));
 await settle();
 await ui.fire('doorArt:click',{detail:0});
 assert.equal(ui.posts().length,1);
 assert.equal(ui.posts()[0].options.body.get('command'),'open');
 door.error=true;
 await ui.poll();
 assert.equal(ui.element('statusToast').textContent,'Antriebsfehler');
 await ui.expire(3000);
 assert.equal(ui.element('statusToast').getAttribute('data-visible'),'true');
 assert.equal(ui.element('doorArt').disabled,true);
 await ui.fire('doorArt:click',{detail:0});
 assert.equal(ui.posts().length,1);
});

test('door messages follow only the acknowledged command revision and reported drive evidence',async()=>{
 let now=1000,door={...status.door},uptime=status.uptime_ms;
 const ui=loadUi((path,options,fallback)=>{
  if(path==='/motion')return ok({ok:true,door_revision:47});
  if(path==='/status')return ok({...status,door,uptime_ms:uptime});
  return fallback(path);
 },{qrcode,performance:{now:()=>now}});
 await settle();
 await ui.fire('doorArt:click',{detail:0});
 assert.equal(ui.posts().length,1);
 assert.equal(ui.element('statusToast').textContent,'Auftrag angenommen. Rückmeldung offen.');

 door.command_receipt={revision:46,command:'open',state:'target_observed'};
 await ui.poll();
 assert.equal(ui.element('statusToast').textContent,'Auftrag angenommen. Rückmeldung offen.');
 now+=4000;
 await ui.poll();
 assert.equal(ui.element('statusToast').textContent,'Keine passende Rückmeldung zum Auftrag.');

 door.command_receipt={revision:47,command:'open',state:'staged'};
 await ui.poll();
 assert.equal(ui.element('statusToast').textContent,'Für den HCP-Bus eingeplant. Rückmeldung offen.');
 door={...door,state:'opening',command_receipt:{...door.command_receipt,state:'direction_observed'}};
 await ui.poll();
 assert.equal(ui.element('statusToast').textContent,'Öffnungsbewegung beobachtet.');
 door={...door,state:'open',command_receipt:{...door.command_receipt,state:'target_observed'}};
 await ui.poll();
 assert.equal(ui.element('statusToast').textContent,'Tor als offen gemeldet.');
 door={...door,error:true};
 await ui.poll();
 assert.equal(ui.element('statusToast').textContent,'Antriebsfehler');
 uptime=200;
 door={...door,error:false};
 await ui.poll();
 assert.equal(ui.element('statusToast').textContent,'');
 assert.equal(ui.posts().length,1);
});

test('door status cannot advance the receipt while a different boot session is being read',async()=>{
 let rebooted=false,finishSession;
 const ui=loadUi((path,options,fallback)=>{
  if(path==='/motion')return ok({ok:true,door_revision:1});
  if(path==='/status')return ok({...status,uptime_ms:rebooted?2200:1200,door:rebooted?
   {...status.door,state:'open',command_receipt:{revision:1,command:'open',state:'target_observed'}}:status.door});
  if(path==='/session'&&rebooted)return new Promise(resolve=>{finishSession=resolve;});
  return fallback(path);
 });
 await settle();
 await ui.fire('doorArt:click',{detail:0});
 assert.equal(ui.element('statusToast').textContent,'Auftrag angenommen. Rückmeldung offen.');

 rebooted=true;
 await ui.poll();
 assert.equal(ui.element('statusToast').textContent,'Auftrag angenommen. Rückmeldung offen.');
 finishSession(ok({token:tokenB}));
 await settle();
 assert.equal(ui.element('statusToast').textContent,'');
 assert.equal(ui.posts().length,1);
});

test('an expired or lost door receipt never repeats the original action',async()=>{
 let door={...status.door},sent=0,session=tokenA;
 const ui=loadUi((path,options,fallback)=>{
  if(path==='/motion')return ++sent===1?ok({ok:true,door_revision:51}):Promise.reject(Error('network lost'));
  if(path==='/status')return ok({...status,door});
  if(path==='/session')return ok({token:session});
  return fallback(path);
 });
 await settle();
 await ui.fire('doorArt:click',{detail:0});
 door.command_receipt={revision:51,command:'open',state:'expired'};
 await ui.poll();
 assert.equal(ui.element('statusToast').textContent,'Auftrag abgelaufen. Ausführung nicht bestätigt.');
 session=tokenB;
 await ui.poll();
 assert.equal(ui.element('statusToast').textContent,'');
 await ui.fire('doorArt:click',{detail:0});
 await ui.poll();
 assert.match(ui.element('statusToast').textContent,/nicht automatisch wiederholt/);
 assert.equal(ui.posts().length,2);
});

test('rapid light taps send one explicit target and wait for drive feedback', async () => {
 const door = { ...status.door, light_revision:'4', light_pending:false };
 const ui = loadUi((path, options, fallback) => {
  if(path==='/status')return ok({...status,door:{...door}});
  if(path==='/motion'&&options.method==='POST'){
   door.light_revision='5';door.light_pending=true;door.light_target=true;
   return ok({ok:true,light_revision:'5'});
  }
  return fallback(path);
 });
 await settle();
 for(let i=0;i<3;i++)await ui.fire('doorLight:click');
 assert.equal(ui.posts().length,0);
 assert.equal(ui.element('doorLight').getAttribute('aria-pressed'),'false');
 assert.equal(ui.element('doorLight').getAttribute('aria-busy'),'true');
 await ui.expire();
 assert.deepEqual(ui.posts().map(p=>p.options.body.get('command')),['light_on']);
 assert.equal(ui.posts()[0].options.body.get('token'),tokenA);
 await ui.fire('doorLight:click');
 assert.equal(ui.posts().length,1);
 assert.equal(ui.element('doorLight').disabled,true);
 door.light_pending=false;door.light_target=null;door.light=true;
 await ui.poll();
 assert.equal(ui.element('doorLight').disabled,false);
 assert.equal(ui.element('doorLight').getAttribute('aria-pressed'),'true');
 assert.equal(ui.element('doorLight').getAttribute('aria-busy'),'false');
});

const pointer = (clientY, clientX = 50) => ({ pointerId:1, isPrimary:true, button:0, clientX, clientY });

test('door drag previews travel and submits a single command on release in each direction', async () => {
  for (const [state, start, end, command, pct] of [
    ['closed', 150, 90, 'open', 0], ['open', 35, 110, 'close', 100]
  ]) {
    const door = { state, position_200:pct*2, light:false, error:false, age_ms:50 };
    const ui = loadUi((path, options, fallback) => path === '/status' ?
      ok({ ...status, bus_seen:true, door }) : fallback(path));
    await settle();
    const slats = ui.element('doorSlats').style;
    const originalLift = slats.getPropertyValue('--lift');
    await ui.fire('doorArt:pointerdown', pointer(start));
    await ui.fire('doorArt:pointermove', pointer(end));
    assert.notEqual(slats.getPropertyValue('--lift'), originalLift);
    assert.equal(ui.element('statusToast').textContent,'');
    assert.equal(ui.posts().length, 0);
    await ui.poll();
    assert.notEqual(slats.getPropertyValue('--lift'), originalLift, 'poll preserves preview');
    await ui.fire('doorArt:pointerup', pointer(end));
    await ui.fire('doorArt:click',{detail:1});
    assert.equal(slats.getPropertyValue('--lift'), originalLift);
    assert.deepEqual(ui.posts().map(post => post.options.body.get('command')), [command]);
  }
});

test('door ignores horizontal drags, cancelled pointers and motion observed during a drag', async () => {
  let door = { state:'closed', position_200:0, light:false, error:false, age_ms:50 };
  const ui = loadUi((path, options, fallback) => path === '/status' ?
    ok({ ...status, bus_seen:true, door }) : fallback(path));
  await settle();
  for (const [eventName, event] of [
    ['pointerup', pointer(135)], ['pointerup', pointer(112, 110)], ['pointercancel', pointer(96)]
  ]) {
    await ui.fire('doorArt:pointerdown', pointer(150));
    await ui.fire('doorArt:'+eventName, event);
  }
  await ui.fire('doorArt:pointerdown', pointer(150));
  await ui.fire('doorArt:pointermove', pointer(95));
  door = { ...door, state:'opening', position_200:30 };
  await ui.poll();
  await ui.fire('doorArt:pointerup', pointer(95));
  assert.equal(ui.posts().length, 0);
  assert.equal(ui.element('doorArt').getAttribute('aria-label'), 'Garagentor anhalten');
});

test('door requires current HCP feedback at release', async () => {
  const door = { state:'closed', position_200:0, light:false, error:false, age_ms:50 };
  const ui = loadUi((path, options, fallback) => path === '/status' ?
    ok({ ...status, bus_seen:true, door:{...door} }) : fallback(path));
  await settle();
  await ui.fire('doorArt:pointerdown', pointer(150));
  door.age_ms = 2001;
  await ui.poll();
  await ui.fire('doorArt:pointerup', pointer(90));
  assert.equal(ui.posts().length, 0);
  assert.equal(ui.element('doorArt').disabled, true);
  assert.equal(ui.element('statusToast').textContent,'Tor nicht verfügbar');
});

test('door rechecks a released gesture after an in-flight status read', async () => {
  const door = { state:'closed', position_200:0, light:false, error:false, age_ms:50 };
  let nextStatus, finishRead;
  const ui = loadUi((path, options, fallback) => path === '/status' ?
    nextStatus ?? ok({ ...status, bus_seen:true, door }) : fallback(path));
  await settle();
  await ui.fire('doorArt:pointerdown', pointer(150));
  await ui.fire('doorArt:pointermove', pointer(90));
  nextStatus = new Promise(resolve => { finishRead = resolve; });
  await ui.poll();
  await ui.fire('doorArt:pointerup', pointer(90));
  assert.equal(ui.posts().length, 0);
  finishRead(ok({ ...status, bus_seen:true, door:{ ...door, state:'opening' } }));
  await settle();
  assert.equal(ui.posts().length, 0);
  assert.equal(ui.element('doorArt').getAttribute('aria-label'), 'Garagentor anhalten');
});

test('HTTP 503 backs off periodic polling and recovers on the next window or online event', async () => {
  let shedding = true;
  const ui = loadUi((path, options, fallback) =>
    shedding ? rejected(503, 'Firmware update in progress') : fallback(path));
  await settle();
  const initialCalls = ui.calls.length;
  for (let i = 0; i < 3; i++) await ui.poll();
  assert.equal(ui.calls.length, initialCalls);
  shedding = false;
  await ui.poll();
  assert.ok(ui.calls.length > initialCalls);
  assert.equal(ui.element('statusToast').textContent, '');
});

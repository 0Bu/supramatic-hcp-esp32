// SPDX-License-Identifier: MIT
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
                   disconnected=false,busSeen=!disconnected,doorError=false,doorAgeMs=50,
                   transientBlocked='',
                   changed=false,badScratch=false,lostRestart=false,lostInstall=false,badElf=false,
                   staleRestartProof=false,rollback=false,checkRejected,unrecorded=false,
                   holdInitialCheck=false,holdPreparation=false,progress=false,installError='',otherSession='',locale='en-US'}={}){
 let checks=0,restart=0,scratch=0,install=0,finalReads=0,nonce=0,testNow=0,otaStatusReads=0;
 let restartReads=0, lostBeforeAdmission=false, sourceReconciled=false, releaseCheck;
 let preparationReads=0, releasePreparation;
 const statusDelays=[];
 const runningElf='f'.repeat(64);
 const legacySlot='ota_0',targetSlot='ota_1';
 const ui=loadUi((path,options,fallback)=>{
  const post=options.method==='POST';
  const final=install&&finalReads>(progress?3:1);
  const updated=final&&!rollback;
  const version=updated?stableOffer.version:'0.7.59';
  const slot=updated?targetSlot:legacySlot;
  if(path==='/status'){
   testNow+=statusDelays.shift()??0;
   return ok({...status,paired_controllers:1,stable_ota:enabled,version,
    bus_seen:busSeen,
    door:disconnected?{state:'unknown',position_200:null,target_position_200:null,light:null,
      light_pending:false,light_target:null,light_revision:'0',error:null,age_ms:null,
      command_receipt:null}:{...status.door,state:moving||(moveOnInstall&&checks>0)?'opening':'closed',
      error:doorError,age_ms:doorAgeMs}});
  }
  if(path==='/session')return ok({token:
    (otherSession==='before'&&checks>0||otherSession==='after'&&restart)?'5'.repeat(32):restart?tokenB:tokenA});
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
   const response=ok({busy:!!install&&!final,pending_verify:!!install&&!final&&!receiving,boot_confirmed:!install||final,
     version,elf_sha256:lostBeforeAdmission&&!sourceReconciled?'6'.repeat(64):updated&&!badElf?stableOffer.elf:runningElf,
     slot,boot_slot:slot,phase:updated?'confirmed':receiving?'receiving':install&&!final?'probation':'ready',
     received,total:receiving?stableOffer.bytes:0,
     hcp_guard:{nonce:stale?install+1:install,state:install?4:0,retryable:false},
     update_blocked:final&&rollback?'ulp_previous_attempt_failed':
       transientBlocked&&otaStatusReads++===0?transientBlocked:
       prepared||scratch||disconnected?'':'ulp_evidence_or_live_continuity_missing'});
   if(holdPreparation&&++preparationReads===2)
    return new Promise(resolve=>{releasePreparation=()=>resolve(response);});
   return response;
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
  releasePreparation:()=>releasePreparation(),
  releaseCheck:()=>releaseCheck(),delayStatusReads:(...delays)=>statusDelays.push(...delays)};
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
 const ui=stableUi({lostRestart:true,lostInstall:true,holdPreparation:true});
 await settle();
 const toast=ui.element('statusToast'),pageHost=toast.parentElement;
 await ui.fire('firmwareUpdate:click');await settleFirmware(ui);
 assert.equal(toast.parentElement,ui.element('firmwareDialog'));
 await ui.fire('firmwareInstall:click');
 assert.equal(ui.element('firmwareDialog').open,false);
 assert.equal(toast.parentElement,pageHost);
 assert.match(toast.textContent,/Preparing firmware installation/);
 ui.releasePreparation();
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
 const ui=stableUi({prepared:true,progress:true,holdPreparation:true,locale:'de-DE'});
 const toast=ui.element('statusToast'),pageHost=toast.parentElement;
 await settle();await ui.fire('firmwareUpdate:click');await settleFirmware(ui);
 await ui.fire('firmwareInstall:click');await settle();
 assert.equal(ui.element('firmwareDialog').open,false);
 assert.equal(toast.parentElement,pageHost);
 assert.match(toast.textContent,/wird vorbereitet/);
 ui.releasePreparation();await settle();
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

test('ulp migration requirement renders localized bridge OTA guidance',async()=>{
 for(const [locale,expected] of [
  ['en-US','This update changes the ULP bus kernel and requires a ULP kernel migration (bridge OTA).'],
  ['de-DE','Dieses Update ändert den ULP-Bus-Kernel und erfordert eine ULP-Kernel-Migration (Bridge-OTA).']
 ]){
  const ui=stableUi({offer:{state:'error',reason:'ulp_migration_required'},locale});
  await settle();await ui.fire('firmwareUpdate:click');await settleFirmware(ui);
  assert.equal(ui.element('firmwareDialog').open,false);
  assert.equal(ui.element('statusToast').textContent,expected);
  assert.deepEqual(firmwarePosts(ui),[stableFeed+'/check']);
 }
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
  assert.equal(ui.element('firmwareDialog').open,false);
  assert.match(ui.element('statusToast').textContent,/device session changed/);
 }
});

test('moving, faulted or stale connected feedback still blocks install while disconnected AtomS3 Lite installs without live-bus proofs',async()=>{
 for(const [args,count,message] of [
   [{moving:true},1,/stationary door/],
   [{moveOnInstall:true},1,/stationary door/],
   [{doorError:true},1,/stationary door/],
   [{doorAgeMs:501},1,/stationary door/],
   [{badScratch:true},3,/preparation failed/],
   [{changed:true,prepared:true},2,/available release changed/]
 ]){
  const ui=stableUi(args);
  await settle();await ui.fire('firmwareUpdate:click');await settleFirmware(ui);
  if(args.moving||args.doorError||args.doorAgeMs>500){
   assert.equal(ui.element('firmwareInstall').disabled,true);
   assert.match(ui.element('statusToast').textContent,/stationary door/);
  }
  await ui.fire('firmwareInstall:click');await settleFirmware(ui);
  assert.equal(ui.posts().length,count);
  assert.ok(!firmwarePosts(ui).includes(stableFeed+'/install'));
  assert.match(ui.element('statusToast').textContent,message);
  if(args.moveOnInstall)assert.equal(ui.element('firmwareDialog').open,true);
 }

 const staleFaultUi=stableUi({busSeen:false,doorAgeMs:500});
 await settle();await staleFaultUi.fire('firmwareUpdate:click');await settleFirmware(staleFaultUi);
 assert.equal(staleFaultUi.element('firmwareInstall').disabled,true);
 assert.match(staleFaultUi.element('statusToast').textContent,/stationary door/);

 const ui=stableUi({disconnected:true,transientBlocked:'ulp_bus_quiet_observation_incomplete'});
 await settle();await ui.fire('firmwareUpdate:click');await settleFirmware(ui);
 assert.equal(ui.element('firmwareDialog').open,true);
 assert.equal(ui.element('firmwareInstall').disabled,false);
 assert.doesNotMatch(ui.element('statusToast').textContent,/stationary door/);
 assert.equal(ui.element('statusToast').textContent,'Door unavailable');
 await ui.fire('firmwareInstall:click');await settleFirmware(ui);
 assert.deepEqual(firmwarePosts(ui),[stableFeed+'/check',stableFeed+'/check',stableFeed+'/install']);
 assert.equal(ui.element('statusToast').textContent,'Version 0.7.60 installed.');
});

test('a stale firmware offer rechecks the drive and remains open after a slow response',async()=>{
 const ui=stableUi({prepared:true});
 await settle();await ui.fire('firmwareUpdate:click');await settleFirmware(ui);
 const install=ui.element('firmwareInstall');
 ui.advanceTime(450); // The device reported a 50 ms old stationary sample.
 assert.equal(install.textContent,'Install');
 ui.advanceTime(1);
 await ui.expire(451);
 assert.equal(install.textContent,'Check and install');
 assert.equal(install.disabled,false);
 assert.match(ui.element('statusToast').textContent,/drive status has expired/);
 ui.delayStatusReads(451);
 await ui.fire('firmwareInstall:click');await settleFirmware(ui);
 assert.equal(ui.element('firmwareDialog').open,true);
 assert.deepEqual(firmwarePosts(ui),[stableFeed+'/check']);
 ui.delayStatusReads(450,450); // Both live reads are still valid at the exact boundary.
 await ui.fire('firmwareInstall:click');await settleFirmware(ui);
 assert.deepEqual(firmwarePosts(ui),[stableFeed+'/check',stableFeed+'/check',stableFeed+'/install']);
 assert.equal(ui.element('statusToast').textContent,'Version 0.7.60 installed.');
});

test('delayed drive reads stop firmware probes and final installation',async()=>{
 for(const [options,delays,expected] of [
  [{},[0,451],[]],
  [{},[0,0,0,451],['/debug/ulp/restart']],
  [{prepared:true},[0,451],[stableFeed+'/check']],
  [{disconnected:true},[501],[]]
 ]){
  const ui=stableUi(options);
  await settle();await ui.fire('firmwareUpdate:click');await settleFirmware(ui);
  ui.delayStatusReads(...delays);
  await ui.fire('firmwareInstall:click');await settleFirmware(ui);
  assert.deepEqual(firmwarePosts(ui),[stableFeed+'/check',...expected]);
  assert.match(ui.element('statusToast').textContent,/drive status has expired/);
 }
});

test('closing a firmware offer cancels a pending drive check before installation',async()=>{
 const ui=stableUi({prepared:true});
 await settle();await ui.fire('firmwareUpdate:click');await settleFirmware(ui);
 const checking=ui.fire('firmwareInstall:click');
 await ui.fire('firmwareClose:click');
 await checking;await settleFirmware(ui);
 assert.equal(ui.element('firmwareDialog').open,false);
 assert.deepEqual(firmwarePosts(ui),[stableFeed+'/check']);
 assert.ok(![...ui.timers.values()].some(entry=>entry.ms===451));
});

test('dismissing a stalled firmware preflight releases the UI and ignores its late result',async()=>{
 for(const pathToHold of ['/session','/ota/status','/status']){
  const pendingRead=Promise.withResolvers(), renewal=Promise.withResolvers(), nextCheck=Promise.withResolvers();
  const sample={...status,stable_ota:true,version:'0.7.59',paired_controllers:1};
  let hold='',signal,checks=0,now=0,holdRenewal=false,renewing=false;
  const ui=loadUi((path,options,fallback)=>{
   if(path===hold){
    hold='';signal=options.signal;
    return pendingRead.promise;
   }
   if(path==='/status'){
    if(holdRenewal){holdRenewal=false;renewing=true;return renewal.promise;}
    return ok(sample);
   }
   if(path==='/ota/status')return ok({version:'0.7.59',elf_sha256:'f'.repeat(64),slot:'ota_0',
    boot_slot:'ota_0',boot_confirmed:true,busy:false,pending_verify:false});
   if(path===stableFeed+'/check')return ++checks===1?accepted():nextCheck.promise;
   if(path===stableFeed+'/status')return ok(stableOffer);
   return fallback(path);
  },{qrcode,performance:{now:()=>now}});
  await settle();
  await ui.fire('firmwareUpdate:click');
  hold=pathToHold;
  await ui.fire('firmwareInstall:click');
  assert.equal(signal.aborted,false,pathToHold);
  assert.equal(ui.element('firmwareDialog').open,true);
  if(pathToHold==='/status'){now=2500;holdRenewal=true;}
  await ui.fire('firmwareClose:click');
  assert.equal(signal.aborted,true,pathToHold);
  assert.equal(renewing,pathToHold==='/status');
  if(renewing){
   assert.equal(ui.element('doorArt').disabled,true);
   renewal.resolve(ok(sample));await settle();
  }
  assert.equal(ui.element('doorArt').disabled,false);
  assert.equal(ui.element('firmwareUpdate').disabled,false);
  assert.equal(ui.element('statusToast').textContent,'');
  await ui.fire('firmwareUpdate:click');
  assert.equal(checks,2);
  pendingRead.resolve(rejected(503,'Device status unavailable'));
  await settle();
  assert.equal(ui.element('firmwareUpdate').disabled,true);
  assert.equal(ui.element('firmwareCheckSpinner').hidden,false);
  assert.equal(ui.element('statusToast').textContent,'');
  nextCheck.resolve(accepted());
  await settle();
  assert.equal(ui.element('firmwareDialog').open,true);
  assert.deepEqual(firmwarePosts(ui),[stableFeed+'/check',stableFeed+'/check']);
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
test('Syslog waits for the current target before enabling Save',async()=>{
  let release,reads=0;
  const ui=loadUi((path,options,fallback)=>{
    if(path!=='/syslog')return fallback(path);
    if(++reads===1)return ok({...syslogStatus,port:1514});
    return new Promise(resolve=>{release=()=>resolve(ok({...syslogStatus,port:1515}));});
  });
  await settle();
  await ui.fire('settingSyslog:click');
  assert.equal(ui.element('syslogSave').disabled,true);
  assert.equal(ui.element('syslogTarget').value,'');
  release();await settle();
  assert.equal(ui.element('syslogTarget').value,'192.0.2.8:1515');
  assert.equal(ui.element('syslogSave').disabled,false);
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
test('Syslog saves IP:PORT or hostname:PORT with the current session and defaults to 514',async()=>{
  const maxDomain=`${'a'.repeat(63)}.${'b'.repeat(63)}`;
  for(const [input,expectedServer,port] of [
    ['192.0.2.9:5514','192.0.2.9','5514'],
    ['192.0.2.9','192.0.2.9','514'],
    ['syslog.example.com:5514','syslog.example.com','5514'],
    ['syslog.example.com','syslog.example.com','514'],
    ['Syslog.Example.COM:1514','syslog.example.com','1514'],
    [maxDomain,maxDomain,'514']
  ]){
    const ui=loadSyslogUi();await settle();await ui.fire('settingSyslog:click');
    ui.element('syslogTarget').value=input;
    await ui.fire('syslogForm:submit');
    assert.equal(ui.posts().length,1);const post=ui.posts()[0];assert.equal(post.path,'/syslog');
    assert.equal(post.options.headers['Content-Type'],'application/x-www-form-urlencoded');
    const body=new URLSearchParams(String(post.options.body));
    assert.deepEqual(Object.fromEntries(body),{server:expectedServer,port,confirm:'SYSLOG',token:tokenA});
    assert.equal(ui.element('statusToast').textContent,'');
  }
});
test('Syslog prefills domain names and shows resolving and dns_error states',async()=>{
  for(const [state,label] of [['resolving','DNS wird aufgelöst'],['dns_error','DNS-Fehler']]){
    const ui=loadUi((path,options,fallback)=>path==='/syslog'?ok({server:'syslog.example.com',port:1514,state}):fallback(path));
    await settle();
    assert.equal(ui.element('syslogSummary').textContent,label);
    assert.equal(ui.element('settingSyslog').getAttribute('data-active'),'false');
    await ui.fire('settingSyslog:click');
    assert.equal(ui.element('syslogTarget').value,'syslog.example.com:1514');
  }
});
test('Syslog reflects advisory TCP reachability and specific probe reasons',async()=>{
  for(const [reachable,probeReason,label,active] of [
    [true,'ok','UDP aktiv','true'],
    [false,'pending','UDP · prüfe','false'],
    [false,'refused','UDP · Port geschlossen','false'],
    [false,'timeout','UDP · Timeout','false'],
    [false,'unreachable','UDP · nicht erreichbar','false'],
    [false,undefined,'UDP · keine Antwort','false'],
    [undefined,undefined,'UDP aktiv','true']
  ]){
    const status={server:'syslog.example.com',port:514,state:'sending'};
    if(reachable!==undefined)status.reachable=reachable;
    if(probeReason!==undefined)status.probe_reason=probeReason;
    const ui=loadUi((path,options,fallback)=>path==='/syslog'?ok(status):fallback(path));
    await settle();
    assert.equal(ui.element('syslogSummary').textContent,label);
    assert.equal(ui.element('settingSyslog').getAttribute('data-active'),active);
  }
});
test('Syslog accepts an empty field to disable forwarding and rejects invalid input without a POST',async()=>{
  const ui=loadSyslogUi();await settle();await ui.fire('settingSyslog:click');
  const input=ui.element('syslogTarget');
  const tooLong=`${'a'.repeat(63)}.${'b'.repeat(63)}c:514`;
  for(const value of ['-bad.example.com:514','bad-.example.com:514','bad..example.com:514',
    '.example.com:514','example.com.:514','bad_host.example.com:514','12345:514',tooLong,
    '192.0.2.256:514','224.0.0.1:514','192.0.2.9:0','192.0.2.9:65536','192.0.2.9:',
    '192.0.2.9:514:9',':514']){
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
  assert.match(ui.element('syslogError').textContent,/nicht automatisch wiederholt/);
  assert.equal(ui.element('syslogError').hidden,false);
  assert.equal(ui.element('settingsDialog').open,true);
});
test('a Syslog persistence or preflight failure preserves the draft and shows inline dialog cause',async()=>{
  for(const [code,msg,expected] of [
    [503,'Wi-Fi is not connected','WLAN ist nicht verbunden.'],
    [502,'Syslog DNS lookup failed','Syslog-Hostname konnte nicht aufgelöst werden.'],
    [502,'Syslog connection refused','Syslog-Port hat die Verbindung abgelehnt (Port geschlossen).'],
    [504,'Syslog connection timed out','Zeitüberschreitung bei der Syslog-Verbindungsprüfung.'],
    [502,'Syslog target unreachable','Syslog-Ziel ist nicht erreichbar.'],
    [503,'Syslog persistence failed; refresh status','Die Syslog-Einstellungen konnten nicht gespeichert werden. Prüfe den Status.']
  ]){
    const ui=loadSyslogUi(()=>rejected(code,msg));await settle();
    await ui.fire('settingSyslog:click');
    ui.element('syslogTarget').value='syslog.example.com:514';await ui.fire('syslogTarget:input');
    await ui.fire('syslogForm:submit');
    assert.equal(ui.posts().length,1);
    assert.equal(ui.element('syslogError').textContent,expected);
    assert.equal(ui.element('syslogError').hidden,false);
    assert.equal(ui.element('syslogTarget').getAttribute('aria-invalid'),'true');
    assert.equal(ui.element('syslogTarget').value,'syslog.example.com:514');
    assert.equal(ui.element('settingsDialog').open,true);
    assert.equal(ui.element('syslogSave').textContent,'Speichern');
    await ui.fire('syslogTarget:input');
    assert.equal(ui.element('syslogError').hidden,true);
    assert.equal(ui.element('syslogError').textContent,'');
    assert.equal(ui.element('syslogTarget').getAttribute('aria-invalid'),null);
  }
});
test('Syslog save button shows checking label while preflight request is in flight',async()=>{
  let finish;
  const ui=loadSyslogUi(()=>new Promise(resolve=>{finish=()=>resolve(ok({ok:true}));}));
  await settle();
  await ui.fire('settingSyslog:click');
  ui.element('syslogTarget').value='syslog.example.com:514';
  const submit=ui.fire('syslogForm:submit');
  await settle();
  assert.equal(ui.element('syslogSave').textContent,'Prüfe …');
  finish();
  await submit;
  await settle();
  assert.equal(ui.element('syslogSave').textContent,'Speichern');
  assert.equal(ui.element('settingsDialog').open,false);
});

test('unpaired: the code is shown and fetched with the home-network session token', async () => {
  const ui = loadUi();
  assert.equal(ui.element('pairing').hidden, true);
  assert.equal(ui.element('newCode').disabled, true);
  await settle();
  assert.deepEqual(pairingPaths(ui), ['/status', '/session', '/status', '/session', '/pairing']);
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

test('the footer sits below the card with non-interactive device name, IP and version', async () => {
  let next = status;
  const ui = loadUi((path, options, fallback) => path === '/status' ? ok({ ...next }) : fallback(path));
  await settle();
  assert.doesNotMatch(ui.html, /<header>|class="product-icon"|class="support-tools"|id="(?:settingDiagnosis|diagnosisPanel|firmwareSource)"|\/diagnostics/);
  const card = ui.html.match(/<section id="doorCard"[^>]*>[\s\S]*?<\/section>/)?.[0] ?? '';
  assert.doesNotMatch(card, /<footer class="device-meta">/);
  assert.match(ui.html, /<\/section>\s*<footer class="device-meta">\s*<span id="deviceName">supramatic-hcp-esp32<\/span>/);
  assert.equal(ui.element('deviceName').hidden, false);
  assert.equal(ui.element('deviceIp').textContent, status.ip);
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
  }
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
  const ui = loadUi((path, options, fallback) => path === '/status' ? ok({
    ...status, paired_controllers: paired, homekit_authenticated: true, homekit_serial: 'AABBCCDDEEFF'
  }) : fallback(path));
  await settle();
  assert.doesNotMatch(ui.html, /\(Closure\)|\(Apple Home\)/);
  assert.equal(ui.element('code').textContent, '111-22-333');
  assert.equal(ui.element('qrLink').getAttribute('href'), 'X-HM://0023ISYWYABCD');
  paired = 1; ui.calls.length = 0;
  await ui.poll();
  assert.deepEqual(pairingPaths(ui), ['/status', '/session']);
  assert.equal(ui.element('pairing').hidden, true);
  assert.equal(ui.element('qrLink').getAttribute('href'), null);
  assert.equal(ui.element('code').textContent, '—');
  assert.equal(ui.element('qr').innerHTML, '');
  assert.equal(ui.element('newCode').disabled, true);
  assert.equal(ui.element('homekitDetail').hidden, true);
  assert.equal(ui.element('homekitInfo').hidden, false);
  assert.equal(ui.element('homekitUnpairHint').hidden, false);
  assert.equal(ui.element('homekitStatus').textContent, 'Gekoppelt');
  assert.equal(ui.element('homekitControllers').textContent, '1');
  assert.equal(ui.element('homekitDrive').textContent, 'Verbunden · Geschlossen');
  assert.equal(ui.element('homekitAuthRow').hidden, false);
  assert.equal(ui.element('homekitAuth').textContent, 'Aktiv (authentifiziert)');
  assert.equal(ui.element('homekitSerialRow').hidden, false);
  assert.equal(ui.element('homekitSerial').textContent, 'AABBCCDDEEFF');
  assert.equal(ui.element('paired').hidden, false);
  assert.equal(ui.element('homekitClose').disabled, false);
  assert.equal(ui.element('unpair').disabled, false);
});

test('paired popups omit absent optional fields, show pending HomeKit read, and close without mutating', async () => {
  let auth = false;
  const ui = loadUi((path, options, fallback) => path === '/status'
    ? ok({ ...status, paired_controllers: 2, matter: 'active', ...(auth === undefined ? {} : { homekit_authenticated: auth }) })
    : fallback(path));
  await settle();
  assert.equal(ui.element('homekitAuthRow').hidden, false);
  assert.equal(ui.element('homekitAuth').textContent, 'Wartet auf Abruf');
  assert.equal(ui.element('homekitSerialRow').hidden, true);
  assert.equal(ui.element('matterFabricsRow').hidden, true);

  await ui.fire('settingHomekit:click');
  assert.equal(ui.element('settingsDialog').open, true);
  await ui.fire('homekitClose:click');
  assert.equal(ui.element('settingsDialog').open, false);

  await ui.fire('settingMatter:click');
  assert.equal(ui.element('settingsDialog').open, true);
  await ui.fire('matterClose:click');
  assert.equal(ui.element('settingsDialog').open, false);

  auth = undefined;
  await ui.poll();
  assert.equal(ui.element('homekitAuthRow').hidden, true);
  assert.equal(ui.posts().length, 0);
});

test('QR and Matter closed popups offer copy and close actions cleanly', async () => {
  const copied = [];
  let matter = 'commissioning';
  const matterPairing = { code: '3497-283-9124', payload: 'MT:Y.K9042C00KA0648G00' };
  const ui = loadUi((path, options, fallback) => {
    if (path === '/matter/pairing') return ok(matterPairing);
    if (path === '/status') {
      return ok({
        ...status,
        matter,
        matter_window_open: matter === 'commissioning'
      });
    }
    return fallback(path);
  }, { qrcode, navigator: { clipboard: { writeText: async value => { copied.push(value); } } } });
  await settle();

  await ui.fire('settingHomekit:click');
  assert.equal(ui.element('qrLink').getAttribute('href'), 'X-HM://0023ISYWYABCD');
  await ui.fire('homekitCopyCode:click');
  assert.deepEqual(copied, ['111-22-333']);
  assert.equal(ui.element('statusToast').textContent, 'Setup-Code kopiert.');
  await ui.fire('homekitQrClose:click');
  assert.equal(ui.element('settingsDialog').open, false);

  await ui.fire('settingMatter:click');
  assert.equal(ui.element('matterQrLink').getAttribute('href'), 'MT:Y.K9042C00KA0648G00');
  await ui.fire('matterCopyCode:click');
  assert.deepEqual(copied, ['111-22-333', '3497-283-9124']);
  await ui.fire('matterQrClose:click');
  assert.equal(ui.element('settingsDialog').open, false);

  matter = 'closed';
  await ui.poll();
  assert.equal(ui.element('matterQrLink').getAttribute('href'), null);
  await ui.fire('settingMatter:click');
  assert.equal(ui.element('matterClosed').hidden, false);
  await ui.fire('matterClosedClose:click');
  assert.equal(ui.element('settingsDialog').open, false);
  assert.equal(ui.posts().length, 0);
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


test('normal dashboard polling and stable OTA never call diagnostics', async()=>{
 const ui=loadUi();
 await settle();
 assert.ok(!ui.paths().includes('/diagnostics'));
 await ui.poll();
 assert.ok(!ui.paths().includes('/diagnostics'));
 const stable=stableUi({prepared:true});
 await settle();
 await stable.fire('firmwareUpdate:click');
 await settleFirmware(stable);
 await stable.fire('firmwareInstall:click');
 await settleFirmware(stable);
 assert.ok(!stable.paths().includes('/diagnostics'));
});

test('WLAN exposes the IP and a valid mDNS name in its tooltip without a popup',async()=>{
 for(const hostname of ['supramatic-hcp-esp32.local','supramatic-hcp-esp32-ABCDEF123456.local','<script>','',undefined]){
  const ui=loadUi((path,options,fallback)=>path==='/status'?ok({...status,hostname}):fallback(path));
  await settle();
  const validHost=hostname==='supramatic-hcp-esp32.local'||hostname==='supramatic-hcp-esp32-ABCDEF123456.local';
  assert.equal(ui.element('homeAddress').textContent,validHost?hostname:'');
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
 let fabrics = 2;
 const ui = loadUi((path, options, fallback) => {
  if (options.method === 'POST') { matter = 'closed'; fabrics = 0; return ok({ ok: true }); }
  return path === '/status' ? ok({ ...status, matter, matter_fabrics: fabrics }) : fallback(path);
 });
 await settle();
 assert.equal(ui.element('matter').textContent, 'Verbunden');
 assert.equal(ui.element('matterDetail').hidden, true);
 assert.equal(ui.element('matterInfo').hidden, false);
 assert.equal(ui.element('matterUnpairHint').hidden, false);
 assert.equal(ui.element('matterStatus').textContent, 'Verbunden');
 assert.equal(ui.element('matterEndpoint1').textContent, 'Antriebslicht · Aus');
 assert.equal(ui.element('matterEndpoint2').textContent, 'Garagentor · Geschlossen');
 assert.equal(ui.element('matterEndpoint3').textContent, 'Torposition · 0 %');
 assert.equal(ui.element('matterFabricsRow').hidden, false);
 assert.equal(ui.element('matterFabrics').textContent, '2 gekoppelt');
 assert.equal(ui.element('matterPaired').hidden, false);
 assert.equal(ui.element('matterPairing').hidden, true);
 assert.equal(ui.element('matterClosed').hidden, true);
 assert.equal(ui.element('matterClose').disabled, false);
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
 assert.equal(ui.element('matterInfo').hidden, true);
 assert.equal(ui.element('matterUnpairHint').hidden, true);
 assert.equal(ui.element('matterPaired').hidden, true);
 assert.equal(ui.element('matterClosed').hidden, false);
});

test('Matter: a closed commissioning window offers reopening instead of a dead QR code', async () => {
 const ui = loadUi((path, options, fallback) =>
  path === '/status'
   ? ok({ ...status, matter: 'commissioning', matter_window_open: false })
   : path === '/matter/pairing'
    ? rejected(409, 'Commissioning window is closed')
    : fallback(path));
 await settle();
 assert.ok(!ui.paths().includes('/matter/pairing'));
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
 assert.deepEqual(pairingPaths(ui), ['/status', '/session', '/status', '/session', '/pairing', '/matter/pairing']);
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
 for(const [current,position,label,command,toastText] of [
  ['closed',0,'Garagentor öffnen','open',''],
  ['opening',80,'Garagentor anhalten','stop','Öffnet · 40 %'],
  ['stopped',80,'Garagentor schließen','close',''],
  ['closing',40,'Garagentor anhalten','stop','Schließt · 20 %'],
  ['stopped',40,'Garagentor öffnen','open',''],
  ['open',200,'Garagentor schließen','close','']
 ]){
  door.state=current;door.position_200=position;
  await ui.poll();
  assert.equal(ui.element('doorArt').getAttribute('aria-label'),label);
  assert.equal(ui.element('statusToast').textContent,toastText);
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

test('moving door with drive error keeps stop enabled while blocking drag and stationary motion', async () => {
 let door = { ...status.door, state: 'closing', position_200: 120, error: true, age_ms: 50 };
 const ui = loadUi((path, options, fallback) => path === '/status' ?
  ok({ ...status, door: { ...door } }) : fallback(path));
 await settle();
 assert.equal(ui.element('statusToast').textContent, 'Antriebsfehler');
 assert.equal(ui.element('doorArt').disabled, false);
 assert.equal(ui.element('doorArt').getAttribute('aria-label'), 'Garagentor anhalten');
 assert.equal(ui.element('doorArt').getAttribute('data-grabbable'), null);
 await ui.fire('doorArt:click', { detail: 0 });
 assert.equal(ui.posts().length, 1);
 assert.equal(ui.posts()[0].options.body.get('command'), 'stop');
 // Drag gesture during moving error must not submit a position command.
 await ui.fire('doorArt:pointerdown', { isPrimary: true, button: 0, pointerId: 1, clientX: 80, clientY: 150 });
 await ui.fire('doorArt:pointermove', { isPrimary: true, button: 0, pointerId: 1, clientX: 80, clientY: 90 });
 await ui.fire('doorArt:pointerup', { isPrimary: true, button: 0, pointerId: 1, clientX: 80, clientY: 90 });
 assert.equal(ui.posts().length, 1);
 // Once stationary with the error still present, the door control disables again.
 door = { ...door, state: 'stopped', position_200: 100, error: true };
 await ui.poll();
 assert.equal(ui.element('doorArt').disabled, true);
 assert.equal(ui.element('doorArt').getAttribute('aria-label'), 'Garagentor');
});

test('all bus feedback expires at a combined age of 2000 ms, including time spent waiting for HTTP', async () => {
 let now = 1000, latency = 0;
 let door = { ...status.door, state: 'closed', position_200: 0, error: false, age_ms: 50 };
 const ui = loadUi((path, options, fallback) => {
  if(path!=='/status')return fallback(path);
  now+=latency;
  return ok({ ...status, door: { ...door } });
 }, { qrcode, performance: { now: () => now } });
 await settle();
 now+=1450;
 await ui.expire(1450);
 assert.equal(ui.paths().filter(path=>path==='/status').length,3);
 now+=1950; // 50 ms on the device + 1950 ms in the browser is still valid.
 await ui.fire('doorArt:click', { detail: 0 });
 assert.equal(ui.posts().length,1);
 assert.equal(ui.posts()[0].options.body.get('command'),'open');
 latency=1000;
 await ui.poll();
 now+=951;
 await ui.expire(951);
 assert.equal(ui.element('homekitDrive').textContent,'Nicht verfügbar');
 assert.equal(ui.element('doorArt').disabled,true);
 assert.equal(ui.element('doorLight').disabled,true);
 await ui.fire('doorArt:click', { detail: 0 });
 assert.equal(ui.posts().length,1);
 // Idle renewal preserves 500 ms RTT headroom above the 1500 ms remaining threshold.
 door = { ...status.door, state: 'closed', position_200: 0, error: false, age_ms: 350 };
 latency=100;
 await ui.poll();
 const renewal = [...ui.timers.values()].find(entry => entry.ms === 1050);
 assert.ok(renewal, 'expected idle renewal at 1050 ms instead of 1500 ms');
 const beforeRenew = ui.paths().filter(path => path === '/status').length;
 now+=1050;
 await ui.expire(1050);
 assert.equal(ui.paths().filter(path => path === '/status').length, beforeRenew + 1);
 assert.equal(ui.element('doorArt').disabled, false);
 assert.equal(ui.element('doorLight').disabled, false);
 assert.equal(ui.element('statusToast').textContent, '');
 assert.notEqual(ui.element('homekitDrive').textContent, 'Nicht verfügbar');
 latency=0;
 door = { ...status.door, state: 'closed', position_200: 0, error: false, age_ms: 50 };
 // Aging feedback (1900 ms) is already stale 400 ms later (1900 + 400 = 2300 ms > 2000 ms)
 // and immediately blocks interaction + updates UI while fast-polling at 500 ms.
 door = { ...door, age_ms: 1900 };
 now += 500;
 await ui.poll();
 assert.equal(ui.element('doorArt').disabled, false);
 now += 400; // 1900 + 400 = 2300 ms > 2000 ms combined age.
 await ui.fire('doorArt:click', { detail: 0 });
 assert.equal(ui.posts().length, 1);
 assert.equal(ui.element('doorArt').disabled, true);
 assert.equal(ui.element('statusToast').textContent, 'Tor nicht verfügbar');
 // Pointerdown on expired aging feedback also immediately disables and surfaces unavailable.
 await ui.poll();
 assert.equal(ui.element('doorArt').disabled, false);
 now += 400;
 await ui.fire('doorArt:pointerdown', { isPrimary: true, button: 0, pointerId: 2, clientX: 80, clientY: 150 });
 assert.equal(ui.posts().length, 1);
 assert.equal(ui.element('doorArt').disabled, true);
 assert.equal(ui.element('statusToast').textContent, 'Tor nicht verfügbar');
 // Light-only aging feedback (unknown door state, light valid) still schedules the 500 ms fast-poll
 // and disables doorLight immediately if clicked past 2000 ms combined age.
 door = { ...door, state: 'unknown', light: true, age_ms: 1200 };
 now += 100;
 await ui.expire(500);
 assert.equal(ui.element('doorLight').disabled, false);
 now += 900; // 1200 + 900 = 2100 ms > 2000 ms combined age.
 await ui.fire('doorLight:click');
 assert.equal(ui.posts().length, 1);
 assert.equal(ui.element('doorLight').disabled, true);
 // Re-poll with fresh 1200 ms age, then fast-poll refreshes and sees the now-stale 2400 ms age.
 await ui.poll();
 assert.equal(ui.element('doorLight').disabled, false);
 door = { ...door, age_ms: 2400 };
 now += 500;
 await ui.expire(500);
 assert.equal(ui.element('doorLight').disabled, true);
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
 assert.equal(ui.element('statusToast').textContent,'Öffnet · 0 %');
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

test('endpoint travel watches accept late matching feedback until the travel deadline',async()=>{
 for(const [command,result,arrival,expected] of [
  ['open','target_observed',49000,'Tor als offen gemeldet.'],
  ['close','unknown',16000,'Ausführung nicht bestätigt.'],
  ['open','target_observed',51000,'']
 ]){
  let now=1000;
  const opening=command==='open';
  let door={...status.door,state:opening?'closed':'open',position_200:opening?0:200};
  const ui=loadUi((path,options,fallback)=>{
   if(path==='/motion')return ok({ok:true,door_revision:7});
   if(path==='/status')return ok({...status,door});
   return fallback(path);
  },{qrcode,performance:{now:()=>now}});
  await settle();
  await ui.fire('doorArt:click',{detail:0});
  assert.equal(ui.posts()[0].options.body.get('command'),command);

  now+=4000;
  door.command_receipt={revision:7,command:opening?'close':'open',state:'target_observed'};
  await ui.poll();
  assert.equal(ui.element('statusToast').textContent,'Keine passende Rückmeldung zum Auftrag.');
  now+=9000;
  await ui.poll();
  assert.equal(ui.element('statusToast').textContent,'');

  if(result==='unknown'){
   door={...door,state:'closing',position_200:100,
    command_receipt:{revision:7,command,state:'direction_observed'}};
   await ui.poll();
   assert.equal(ui.element('statusToast').textContent,'Schließt · 50 %');
  }
  now=1000+arrival;
  door={...door,state:result==='unknown'?'stopped':'open',position_200:result==='unknown'?80:200,
   command_receipt:{revision:7,command,state:result}};
  await ui.poll();
  assert.equal(ui.element('statusToast').textContent,expected);
  now+=7999;
  await ui.poll();
  assert.equal(ui.element('statusToast').textContent,expected);
  now+=1;
  await ui.poll();
  assert.equal(ui.element('statusToast').textContent,'');
  assert.equal(ui.posts().length,1);
 }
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

test('a gesture started in one boot session cannot send a command in the next session',async()=>{
 for(const gesture of ['keyboard','drag','lamp']){
  let session=tokenA,finishSession;
  const ui=loadUi((path,options,fallback)=>{
   if(path==='/session'&&session===null)return new Promise(resolve=>{finishSession=resolve;});
   return path==='/session'?ok({token:session}):fallback(path);
  });
  await settle();
  const pointer={pointerId:1,isPrimary:true,button:0,clientX:0,clientY:100};
  if(gesture==='drag')await ui.fire('doorArt:pointerdown',pointer);
  if(gesture==='lamp')await ui.fire('doorLight:click');
  session=null;
  await ui.poll();
  if(gesture==='keyboard')await ui.fire('doorArt:click',{detail:0});
  session=tokenB;
  finishSession(ok({token:session}));
  await settle();
  if(gesture==='drag')await ui.fire('doorArt:pointerup',{...pointer,clientY:45});
  if(gesture==='lamp')await ui.expire(250);
  assert.equal(ui.posts().length,0,gesture);
  await ui.poll();
  assert.equal(ui.element('doorArt').disabled,false,gesture);
  await ui.fire('doorArt:click',{detail:0});
  assert.equal(ui.posts().length,1,gesture);
  assert.equal(ui.posts()[0].options.body.get('token'),tokenB);
 }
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

test('door drag previews travel and submits endpoint or percentage targets on release', async () => {
  for (const [state, start, end, command, pct, toastPct, expectedPos] of [
    ['closed', 150, 20, 'open', 0, '100 %', null],
    ['open', 35, 165, 'close', 100, '0 %', null],
    ['closed', 150, 109, 'position', 0, '33 %', '33'],
    ['closed', 150, 28, 'open', 0, '100 %', null],   // >= 97% snaps to 100%
    ['open', 35, 157, 'close', 100, '0 %', null]     // <= 3% snaps to 0%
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
    assert.equal(ui.element('statusToast').textContent, toastPct);
    assert.equal(ui.element('statusToast').getAttribute('data-visible'), 'true');
    assert.equal(ui.posts().length, 0);
    await ui.poll();
    assert.notEqual(slats.getPropertyValue('--lift'), originalLift, 'poll preserves preview');
    await ui.fire('doorArt:pointerup', pointer(end));
    await ui.fire('doorArt:click',{detail:1});
    assert.equal(slats.getPropertyValue('--lift'), originalLift);
    const body = ui.posts().at(-1).options.body;
    assert.equal(body.get('command'), command);
    assert.equal(body.get('position'), expectedPos);
  }
});

test('door ignores deadband drags at rest, horizontal drags and cancelled pointers, while allowing drag during motion', async () => {
  let door = { state:'stopped', position_200:100, light:false, error:false, age_ms:50 };
  const ui = loadUi((path, options, fallback) => path === '/status' ?
    ok({ ...status, bus_seen:true, door }) : fallback(path));
  await settle();
  // Dragging past 8px and returning within +/-3% deadband at rest sends no command.
  await ui.fire('doorArt:pointerdown', pointer(150));
  await ui.fire('doorArt:pointermove', pointer(120));
  await ui.fire('doorArt:pointerup', pointer(147));
  for (const [eventName, event] of [
    ['pointerup', pointer(112, 110)],
    ['pointercancel', pointer(96)]
  ]) {
    await ui.fire('doorArt:pointerdown', pointer(150));
    await ui.fire('doorArt:'+eventName, event);
  }
  assert.equal(ui.posts().length, 0);

  // Dragging while the door is moving stays active across state updates and submits target on release.
  door = { ...door, state:'opening', position_200:40 };
  await ui.poll();
  await ui.fire('doorArt:pointerdown', pointer(150));
  await ui.fire('doorArt:pointermove', pointer(90)); // 20% + 48% = 68%
  assert.equal(ui.element('statusToast').textContent, '68 %');
  door = { ...door, state:'opening', position_200:50 };
  await ui.poll();
  await ui.fire('doorArt:pointerup', pointer(90));
  assert.equal(ui.posts().length, 1);
  assert.equal(ui.posts()[0].options.body.get('command'), 'position');
  assert.equal(ui.posts()[0].options.body.get('position'), '68');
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
  await ui.fire('doorArt:pointermove', pointer(90)); // 48%
  nextStatus = new Promise(resolve => { finishRead = resolve; });
  await ui.poll();
  await ui.fire('doorArt:pointerup', pointer(90));
  assert.equal(ui.posts().length, 0);
  finishRead(ok({ ...status, bus_seen:true, door:{ ...door, state:'stopped', position_200:96 } }));
  await settle();
  assert.equal(ui.posts().length, 0);
});

test('door popup shows live target progress and fast-polls while moving to a target', async () => {
  let door = { state:'closed', position_200:0, target_position_200:null, light:false, error:false, age_ms:50 };
  let finishMotion;
  const ui = loadUi((path, options, fallback) => {
    if (path === '/motion' && options.method === 'POST') {
      return new Promise(resolve => {
        finishMotion = () => {
          door = { ...door, target_position_200:66, command_receipt:{ revision:9, command:'position', state:'staged' } };
          resolve(ok({ ok:true, door_revision:9 }));
        };
      });
    }
    if (path === '/status') return ok({ ...status, bus_seen:true, door:{...door} });
    return fallback(path);
  });
  await settle();
  const seenToasts = [];
  const toast = ui.element('statusToast');
  const origSetAttr = toast.setAttribute.bind(toast);
  toast.setAttribute = (name, val) => {
    if (name === 'data-visible') seenToasts.push({ visible: val, text: toast.textContent });
    return origSetAttr(name, val);
  };
  await ui.fire('doorArt:pointerdown', pointer(150));
  await ui.fire('doorArt:pointermove', pointer(109)); // 33%
  assert.equal(toast.textContent, '33 %');
  seenToasts.length = 0;
  await ui.fire('doorArt:pointerup', pointer(109));
  // Immediately after pointerup while POST /motion is still in flight, toast never drops out.
  assert.equal(toast.textContent, 'Ziel 33 % · 0 %');
  assert.equal(toast.getAttribute('data-visible'), 'true');
  assert.ok(!seenToasts.some(entry => entry.visible === null), 'toast must not drop out on release');
  finishMotion();
  await settle();
  assert.equal(ui.posts().length, 1);
  assert.equal(toast.textContent, 'Ziel 33 % · 0 %');
  assert.ok(!seenToasts.some(entry => entry.visible === null), 'toast must not drop out during refresh');

  door = { ...door, state:'opening', position_200:36, target_position_200:66,
    command_receipt:{ revision:9, command:'position', state:'direction_observed' } };
  await ui.expire(500);
  assert.equal(toast.textContent, 'Öffnet → 33 % · 18 %');

  door = { ...door, state:'stopped', position_200:66, target_position_200:null,
    command_receipt:{ revision:9, command:'position', state:'target_observed' } };
  await ui.expire(500);
  assert.equal(toast.textContent, '');
  assert.equal(toast.getAttribute('data-visible'), null);
});

test('door positioning formats en-US percentages, handles horizontal fallback, and surfaces late/missing receipts', async () => {
  let door = { state:'opening', position_200:36, target_position_200:null, light:false, error:false, age_ms:50 };
  let nextNow = 1000;
  let motionStatus = 200;
  const ui = loadUi((path, options, fallback) => {
    if (path === '/motion' && options.method === 'POST') {
      if (motionStatus !== 200) return rejected(motionStatus, motionStatus === 400 ? 'Invalid position' : 'Command rejected');
      return ok({ ok:true, door_revision:15 });
    }
    if (path === '/status') return ok({ ...status, bus_seen:true, door:{...door} });
    return fallback(path);
  }, { qrcode, navigator:{ languages:['en-US'] }, performance:{ now:() => nextNow } });
  await settle();
  const slats = ui.element('doorSlats').style;

  // Horizontal fallback during moving drag follows live position(door) rather than stale drag.start.
  await ui.fire('doorArt:pointerdown', pointer(150));
  await ui.fire('doorArt:pointermove', pointer(109));
  assert.equal(ui.element('statusToast').textContent, '51%');
  door = { ...door, position_200:100 }; // 50%
  await ui.poll();
  await ui.fire('doorArt:pointermove', pointer(109, 130)); // horizontal gesture
  assert.equal(slats.getPropertyValue('--lift'), (-50 * 120 / 100) + 'px');
  await ui.fire('doorArt:pointerup', pointer(109, 130));
  assert.equal(ui.posts().length, 0);

  // Moving drag to <=3% issues close; >=97% issues open.
  await ui.fire('doorArt:pointerdown', pointer(50));
  await ui.fire('doorArt:pointermove', pointer(170)); // 50% - 125% -> 0%
  assert.equal(ui.element('statusToast').textContent, '0%');
  await ui.fire('doorArt:pointerup', pointer(170));
  assert.equal(ui.posts().at(-1).options.body.get('command'), 'close');

  // Late failure receipt (> 8 s into travel) still displays for 8 s and fades.
  door = { state:'closed', position_200:0, target_position_200:null, light:false, error:false, age_ms:50 };
  await ui.poll();
  await ui.fire('doorArt:pointerdown', pointer(150));
  await ui.fire('doorArt:pointermove', pointer(109)); // 33%
  assert.equal(ui.element('statusToast').textContent, '33%');
  await ui.fire('doorArt:pointerup', pointer(109));
  door = { ...door, state:'opening', position_200:36, target_position_200:66,
    command_receipt:{ revision:15, command:'position', state:'direction_observed' } };
  await ui.expire(500);
  assert.equal(ui.element('statusToast').textContent, 'Opening → 33% · 18%');
  nextNow = 13000; // 12 s after send (> 8 s)
  door = { ...door, state:'stopped', position_200:40, target_position_200:null,
    command_receipt:{ revision:15, command:'position', state:'expired' } };
  await ui.expire(500);
  assert.equal(ui.element('statusToast').textContent, 'Command expired. Execution unconfirmed.');
  nextNow = 21000; // 8 s after terminal notice shown
  await ui.poll();
  assert.equal(ui.element('statusToast').textContent, '');

  // Missing receipt past 3.5 s waitUntil surfaces commandFeedbackMissing.
  door = { state:'closed', position_200:0, target_position_200:null, light:false, error:false, age_ms:50, command_receipt:null };
  nextNow = 30000;
  await ui.poll();
  await ui.fire('doorArt:pointerdown', pointer(150));
  await ui.fire('doorArt:pointermove', pointer(109));
  await ui.fire('doorArt:pointerup', pointer(109));
  nextNow = 34000;
  await ui.poll();
  assert.equal(ui.element('statusToast').textContent, 'No matching feedback for the command.');

  // HTTP 400 Invalid position and 409 command rejected surface clear messages.
  nextNow = 45000;
  await ui.poll();
  for (const [code, expected] of [
    [400, 'Invalid target position.'],
    [409, 'Command rejected.']
  ]) {
    motionStatus = code;
    await ui.fire('doorArt:pointerdown', pointer(150));
    await ui.fire('doorArt:pointermove', pointer(109));
    await ui.fire('doorArt:pointerup', pointer(109));
    assert.equal(ui.element('statusToast').textContent, expected);
  }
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

test('a same-session door receipt survives a short status, session or visibility interruption', async () => {
  for (const interruption of ['/status', '/session', 'hidden', 'hidden-ack']) {
    let now=1000, failure='', finishAck, finishSession, holdSession=false;
    let door={...status.door};
    const ui=loadUi((path, options, fallback) => {
      if(path===failure)return rejected(503,'Device status unavailable');
      if(path==='/motion'&&interruption==='hidden-ack')
        return new Promise(resolve=>{finishAck=resolve;});
      if(path==='/motion')return ok({ok:true,door_revision:7});
      if(path==='/status')return ok({...status,door});
      if(path==='/session'&&holdSession)return new Promise(resolve=>{finishSession=resolve;});
      return fallback(path);
    }, {qrcode,performance:{now:()=>now}});
    await settle();
    await ui.fire('doorArt:click',{detail:0});
    if(interruption.startsWith('hidden')){
      await ui.setHidden(true);
      if(finishAck){finishAck(ok({ok:true,door_revision:7}));await settle();}
    }else{
      failure=interruption;
      await ui.poll();
      failure='';
    }
    now+=1000;
    door={...door,state:'open',position_200:200,
      command_receipt:{revision:7,command:'open',state:'target_observed'}};
    holdSession=true;
    if(interruption.startsWith('hidden'))await ui.setHidden(false);
    else await ui.fire('window:online');
    assert.equal(ui.element('doorArt').disabled,true,interruption);
    assert.notEqual(ui.element('statusToast').textContent,'Tor als offen gemeldet.',interruption);
    finishSession(ok({token:tokenA}));await settle();
    assert.equal(ui.element('statusToast').textContent,'Tor als offen gemeldet.',interruption);
    await ui.poll(); // Normal renewal retains the last verified status and outcome as a pair.
    assert.equal(ui.element('statusToast').textContent,'Tor als offen gemeldet.',interruption);
    finishSession(ok({token:tokenA}));await settle();
    assert.equal(ui.element('statusToast').textContent,'Tor als offen gemeldet.',interruption);
    assert.equal(ui.posts().length,1,interruption);
  }
});

test('foregrounding starts a new status read and discards late results from the hidden tab', async () => {
  for(const oldPath of ['/status','/session','/pairing','/matter/pairing']){
    let suspend='', finishOld, oldSignal, statusReads=0, finishCurrent;
    let changed=false, holdCurrent=false;
    const ui=loadUi((path,options,fallback)=>{
      if(path==='/status')statusReads++;
      if(path===suspend){suspend='';oldSignal=options.signal;return new Promise(resolve=>{finishOld=resolve;});}
      if(path==='/status'){
        const door=changed?{...status.door,state:'opening',position_200:100}:status.door;
        return ok({...status,door,matter:'commissioning',matter_window_open:true});
      }
      if(path==='/session'&&holdCurrent)return new Promise(resolve=>{finishCurrent=resolve;});
      if(path==='/session'&&changed)return ok({token:tokenB});
      return fallback(path);
    });
    await settle();
    suspend=oldPath;
    await ui.poll();
    const previousReads=statusReads;
    await ui.setHidden(true);
    assert.equal(oldSignal.aborted,true,oldPath);
    changed=true;holdCurrent=true;
    await ui.setHidden(false);
    assert.equal(statusReads,previousReads+1,oldPath);
    assert.equal(ui.element('doorArt').disabled,true,oldPath);
    finishOld(rejected(503,'Device status unavailable'));await settle();
    await ui.poll();
    assert.equal(statusReads,previousReads+1,oldPath); // The current read still owns the poll.
    holdCurrent=false;
    finishCurrent(ok({token:tokenB}));await settle();
    assert.equal(ui.element('doorArt').disabled,false,oldPath);
    assert.equal(ui.element('doorArt').getAttribute('aria-label'),'Garagentor anhalten',oldPath);
    assert.equal(ui.posts().length,0,oldPath);
  }
});

test('a session change between status and token requires another status from the new boot', async () => {
  for(const gap of ['none','hidden','read error']){
    let door={...status.door,state:'opening',position_200:100};
    let session=tokenA, switchAfterStatus=false, holdStatus=false, fail=false, finishRead;
    const ui=loadUi((path,options,fallback)=>{
      if(path==='/session')return ok({token:session});
      if(path!=='/status')return fallback(path);
      if(fail)return rejected(503,'Device status unavailable');
      const sample=ok({...status,door});
      if(switchAfterStatus){
        switchAfterStatus=false;session=tokenB;holdStatus=true;
        door={...door,state:'stopped'};
      }else if(holdStatus)return new Promise(resolve=>{finishRead=()=>resolve(sample);});
      return sample;
    });
    await settle();
    assert.equal(ui.element('doorArt').getAttribute('aria-label'),'Garagentor anhalten');
    if(gap==='hidden')await ui.setHidden(true);
    if(gap==='read error'){fail=true;await ui.poll();fail=false;}
    switchAfterStatus=true;
    if(gap==='hidden')await ui.setHidden(false);
    else await ui.fire('window:online');
    assert.equal(typeof finishRead,'function',gap);
    assert.equal(ui.element('doorArt').disabled,true,gap);
    holdStatus=false;finishRead();await settle();
    assert.equal(ui.element('doorArt').disabled,false,gap);
    // The opening direction from the previous boot must not turn a stopped tap into Close.
    assert.equal(ui.element('doorArt').getAttribute('aria-label'),'Garagentor öffnen',gap);
    assert.equal(ui.posts().length,0,gap);
  }
});

test('a second boot change defers status revalidation until the next poll', async () => {
  const tokenC='c'.repeat(32);
  const sessions=[tokenA,tokenA,tokenB,tokenC];
  const ui=loadUi((path,options,fallback)=>path==='/session'?
    ok({token:sessions.shift()??tokenC}):fallback(path));
  await settle();
  await ui.poll();
  assert.equal(ui.paths().filter(path=>path==='/status').length,4);
  assert.equal(ui.element('doorArt').disabled,true);
  await ui.poll();
  assert.equal(ui.paths().filter(path=>path==='/status').length,5);
  assert.equal(ui.element('doorArt').disabled,false);
  assert.equal(ui.posts().length,0);
});

test('the first boot token cannot authorize the closed-door sample from the previous boot', async () => {
  let first=true, confirmMoving;
  const moving=ok({...status,door:{...status.door,state:'opening',position_200:80}});
  const ui=loadUi((path,options,fallback)=>{
    if(path==='/session')return ok({token:tokenB});
    if(path!=='/status')return fallback(path);
    if(first){first=false;return ok({...status});} // Boot A reported a closed door.
    if(!confirmMoving)return new Promise(resolve=>{confirmMoving=()=>resolve(moving);});
    return moving;
  });
  await settle();
  assert.deepEqual(pairingPaths(ui),['/status','/session','/status']);
  assert.equal(ui.element('doorArt').disabled,true);
  await ui.fire('doorArt:click',{detail:0});
  assert.equal(ui.posts().length,0);
  confirmMoving();await settle();
  assert.equal(ui.element('doorArt').disabled,false);
  assert.equal(ui.element('doorArt').getAttribute('aria-label'),'Garagentor anhalten');
  await ui.poll();
  assert.equal(ui.paths().filter(path=>path==='/status').length,3); // Just one read to renew.
  await ui.fire('doorArt:click',{detail:0});
  assert.equal(ui.posts().length,1);
  assert.equal(ui.posts()[0].options.body.get('command'),'stop');
  assert.equal(ui.posts()[0].options.body.get('token'),tokenB);
});

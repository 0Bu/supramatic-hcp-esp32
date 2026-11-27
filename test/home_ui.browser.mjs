// SPDX-License-Identifier: AGPL-3.0-only
// Offline browser acceptance against the delivered page; never contacts a device.
import assert from 'node:assert/strict';
import fs from 'node:fs/promises';
const {chromium,webkit}=await import(process.env.SUPRAMATIC_PLAYWRIGHT_MODULE||'playwright');
const html=await fs.readFile(new URL('../main/www/ui.html',import.meta.url),'utf8');
const installer=new URL('../installer/',import.meta.url);
const output=new URL('../.cache/ui-followup/',import.meta.url);
const diagnosisReport={
 schema:1,version:'0.7.57-dev',board:'atoms3_lite_a131',elf_sha256:'a'.repeat(64),reset_reason:'power_on',
 hcp:{connected:true,contact_age_ms:30,last_transfer:{prefix:'private-frame'}},
 heap:{free_internal:80000,largest_internal:32000},crash:{status:'valid',build_match:'matching'},
 monitoring:{heap:{history:{bucket_seconds:300,first_bucket:0,samples:[[80000,32000],null,[70000,31000]]}}},
 log:{entries:[{text:'private diagnostic value'}]}
};

async function checkBottomFeedback(page,text,dialogId){
 await page.waitForFunction(expected=>{
  const toast=document.getElementById('statusToast');
  if(toast?.dataset.visible!=='true'||toast.textContent.trim()!==expected)return false;
  const inset=window.innerHeight-toast.getBoundingClientRect().bottom;
  return inset>=0&&inset<=50;
 },text,{timeout:10000});
 assert.equal(await page.locator('#statusToast').count(),1);
 assert.equal(await page.locator('#statusToast').evaluate(e=>getComputedStyle(e).borderTopStyle),'none');
 if(dialogId){
  assert.equal(await page.evaluate(id=>{
   const dialog=document.getElementById(id),toast=document.getElementById('statusToast');
   if(!dialog.open||(!dialog.contains(toast)&&toast.parentElement!==document.body))return false;
   const style=toast.style;
   const previous=style.getPropertyValue('pointer-events');
   const priority=style.getPropertyPriority('pointer-events');
   style.setProperty('pointer-events','auto','important');
   try{
    const rect=toast.getBoundingClientRect();
    return toast.contains(document.elementFromPoint(rect.left+rect.width/2,rect.top+rect.height/2));
   }finally{
    if(previous)style.setProperty('pointer-events',previous,priority);
    else style.removeProperty('pointer-events');
   }
  },dialogId),true,'feedback must paint above the open dialog');
 }
}

async function checkBrowserLanguages(browser,engine){
 const messages={
  en:{door:'Open garage door',title:'Garage door',light:'Light',lightOff:'Off',wifi:'Wi-Fi',diagnosis:'Diagnostics',
   bus:'Fresh bus contact',ready:'Ready',report:'Support report',save:'Save',
   ipv4:'Enter a valid IPv4 address.',busy:'Device is busy. Try again.',
   refreshFailed:'Could not refresh diagnostics. Showing the last report.',
   offline:'Cannot reach device',connection:'Connection lost. Checking again.'},
  de:{door:'Garagentor öffnen',title:'Garagentor',light:'Licht',lightOff:'Aus',wifi:'WLAN',diagnosis:'Diagnose',
   bus:'Frischer Buskontakt',ready:'Bereit',report:'Supportbericht',save:'Speichern',
   ipv4:'Gültige IPv4-Adresse eingeben.',busy:'Gerät ist beschäftigt. Erneut versuchen.',
   refreshFailed:'Diagnose konnte nicht aktualisiert werden. Sichtbar ist der letzte Bericht.',
   offline:'Nicht erreichbar',connection:'Verbindung verloren. Sie wird erneut geprüft.'}
 };
 for(const {locale,languages,language,checkDetails} of [
  {locale:'en-GB',language:'en',checkDetails:true},
  {locale:'fr-FR',languages:['fr-FR','de-AT','en-GB'],language:'de',checkDetails:true},
  {locale:'fr-FR',languages:['fr-FR','en-GB','de-AT'],language:'en'},
  {locale:'fr-FR',languages:['fr-FR','it-IT'],language:'en'}
 ]){
  const context=await browser.newContext({locale,viewport:{width:390,height:844}});
  try{
   const page=await context.newPage();
   if(languages)await page.addInitScript(values=>{
    Object.defineProperty(navigator,'languages',{get:()=>values});
   },languages);
   const errors=[],posts=[],unexpected=[];
   let offline=false,diagnosticsUnavailable=false;
   page.on('pageerror',error=>errors.push(error.message));
   await page.route('**/*',route=>{
    const request=route.request(),url=new URL(request.url());
    assert.equal(url.origin,'http://supramatic.test');
    const path=url.pathname;
    if(request.method()==='POST'&&path==='/syslog'){
     posts.push(Object.fromEntries(new URLSearchParams(request.postData())));
     return route.fulfill({status:503,json:{ok:false,message:'Management busy'}});
    }
    if(path==='/')return route.fulfill({contentType:'text/html',body:html});
    if(path==='/status'){
     if(offline)return route.abort();
     return route.fulfill({json:{connected:true,pending:false,storage_error:false,hap_ready:true,
      paired_controllers:2,ip:'192.0.2.7',version:'0.7.33-dev',hcp_ready:true,bus_seen:true,matter:'active',
      network:{ssid:'Garage <Lab>',standard:'Wi-Fi 4',rssi:-63},
      door:{state:'closed',position_200:0,light:false,error:false,age_ms:30,light_revision:'4'}}});
    }
    if(path==='/session')return route.fulfill({json:{token:'a'.repeat(32)}});
    if(path==='/syslog')return route.fulfill({json:{server:'192.0.2.8',port:514,state:'sending'}});
    if(path==='/diagnostics')return diagnosticsUnavailable
     ?route.fulfill({status:503,json:{}}):route.fulfill({json:diagnosisReport});
    unexpected.push(path);return route.abort();
   });
   await page.goto('http://supramatic.test/');
   const expected=messages[language];
   assert.equal((await page.locator('html').getAttribute('lang')).split('-')[0],language);
   await page.getByRole('button',{name:expected.door,exact:true}).waitFor();
   const name=page.getByRole('heading',{name:expected.title,level:2}).getByRole('button');
   assert.equal(await name.isDisabled(),true,'older firmware without door_name must keep the default without a write');
   await page.getByRole('button',{name:expected.light,exact:true}).waitFor();
   await page.getByRole('button',{name:expected.wifi,exact:true}).waitFor();
   assert.equal(await page.locator('#lightState').textContent(),expected.lightOff);
   const diagnosis=page.locator('footer.device-meta #settingDiagnosis');
   await diagnosis.waitFor();
   assert.equal((await diagnosis.textContent()).trim(),'supramatic-hcp-esp32');
   if(checkDetails){
    await diagnosis.click();
    assert.equal(await page.locator('#popupTitle').innerText(),expected.diagnosis);
    await page.waitForFunction(value=>document.getElementById('diagnosisHcp').textContent===value,expected.bus);
    assert.equal(await page.locator('#diagnosisHomeKit').textContent(),expected.ready);
    assert.equal(await page.evaluate(()=>document.documentElement.scrollWidth<=innerWidth),true);
    await page.locator('#supportDetails summary').click();
    const report=await page.locator('#supportPreview').inputValue();
    assert.ok(report.includes(expected.report));
    assert.match(report,/Firmware: 0\.7\.57-dev/);
    assert.match(report,/Build \(ELF SHA-256\): a{64}/);
    assert.doesNotMatch(report,/private|Garage <Lab>|192\.0\.2\.7/);
    diagnosticsUnavailable=true;
    await page.locator('#diagnosisReload').click();
    await checkBottomFeedback(page,expected.refreshFailed,'settingsDialog');
    assert.equal(await page.locator('#supportPreview').inputValue(),report);
    await page.keyboard.press('Escape');
    await page.getByRole('button',{name:'Syslog',exact:true}).click();
    const target=page.locator('#syslogTarget');
    const save=page.getByRole('button',{name:expected.save,exact:true});
    await target.fill('256.0.2.8');
    await save.click();
    await checkBottomFeedback(page,expected.ipv4,'settingsDialog');
    assert.equal(await target.getAttribute('aria-invalid'),'true');
    assert.deepEqual(posts,[]);
    await target.fill('192.0.2.9:1514');
    await save.click();
    await checkBottomFeedback(page,expected.busy,'settingsDialog');
    assert.deepEqual(posts,[{server:'192.0.2.9',port:'1514',confirm:'SYSLOG',token:'a'.repeat(32)}]);
    await page.keyboard.press('Escape');
    offline=true;
    await page.evaluate(()=>window.dispatchEvent(new Event('online')));
    await page.waitForFunction(value=>document.getElementById('wifi').textContent===value,expected.offline);
    await checkBottomFeedback(page,expected.connection);
   }
   assert.deepEqual(errors,[]);
   assert.deepEqual(unexpected,[]);
  }finally{await context.close();}
 }
 console.log(`${engine}: browser language preference, regional fallback, localized controls, diagnostics and errors passed`);
}

async function checkFirmwareDialog(browser,engine){
 const feed='/ota/stable', token='a'.repeat(32);
 const release={state:'available',version:'0.7.60',offer:'b'.repeat(64),elf:'c'.repeat(64),
  sha256:'d'.repeat(64),bytes:1250000};
 for(const [locale,{install,close,current,checkError,checkReason,preparing,downloading,installed,unknown}] of [
  ['en-US',{install:'Install',close:'Close',current:'Firmware is up to date.',
   checkError:'The release service is unavailable.',checkReason:'release_unavailable',
   preparing:'Preparing firmware installation…',
   downloading:'Downloading and verifying firmware…',installed:'Version 0.7.60 installed.'}],
  ['de-DE',{install:'Installieren',close:'Schließen',current:'Die Firmware ist aktuell.',
   checkError:'Zu wenig freier Speicher für das Firmware-Update.',checkReason:'insufficient_memory',
   preparing:'Firmware-Installation wird vorbereitet …',
   downloading:'Die Firmware wird geladen und geprüft …',installed:'Version 0.7.60 wurde installiert.',
   unknown:'Der Installationsstatus ist unklar. Prüfe den Gerätestatus.'}]
 ]){
  const context=await browser.newContext({locale,viewport:{width:390,height:844}});
  const pendingChecks=[Promise.withResolvers(),Promise.withResolvers()];
  const pendingRecheck=Promise.withResolvers();
  const pendingInstall=Promise.withResolvers();
  const pendingReconciliation=Promise.withResolvers();
  try{
   const page=await context.newPage(), writes=[],errors=[];
   let nonce=0, installNonce=0, checks=0, reconciling=false;
   let received=null;
   page.on('pageerror',error=>errors.push(error.message));
   await page.route('**/*',async route=>{
    const request=route.request(), url=new URL(request.url()), path=url.pathname;
    assert.equal(url.origin,'http://supramatic.test');
    const confirmed=nonce!==0&&received===null;
    const slot=confirmed?'ota_1':'ota_0', version=confirmed?release.version:'0.7.59';
    const fulfill=(json,status=200)=>route.fulfill({status,json});
    if(request.method()==='POST'){
     writes.push(path);
     assert.equal(await request.headerValue('origin'),url.origin);
     assert.equal(await request.headerValue('x-setup-token'),token);
     assert.equal(request.postData(),null);
     if(path===feed+'/check'){
      checks++;
      if(checks<=pendingChecks.length)await pendingChecks[checks-1].promise;
     if(checks===5)await pendingRecheck.promise;
      return fulfill({},202);
     }
     assert.equal(path,feed+'/install');
     assert.equal(await request.headerValue('x-confirm-ota'),'UPDATE');
     assert.equal(await request.headerValue('x-ota-offer'),release.offer);
     const value=await request.headerValue('x-ulp-nonce');
     assert.match(value,/^[0-9a-f]{8}$/);
    installNonce=Number.parseInt(value,16);
    assert.ok(installNonce);
     await pendingInstall.promise;
    if(unknown)return route.abort();
    nonce=installNonce;
    received=250000;
     return fulfill({},202);
    }
    if(path==='/')return route.fulfill({contentType:'text/html',body:html});
    if(path==='/status')return fulfill({connected:true,pending:false,storage_error:false,hap_ready:true,
     paired_controllers:1,stable_ota:true,version,bus_seen:true,ip:'192.0.2.7',
     door:{state:'closed',position_200:0,light:false,error:false,age_ms:50}});
    if(path==='/session')return fulfill({token});
    if(path==='/ota/status')return fulfill({slot,boot_slot:slot,busy:received!==null,pending_verify:false,
     boot_confirmed:true,phase:received!==null?'receiving':confirmed?'confirmed':'ready',
     hcp_guard:{nonce},received,total:release.bytes,update_blocked:''});
    if(path==='/diagnostics')return fulfill({version,elf_sha256:confirmed?release.elf:'f'.repeat(64)});
    if(path===feed+'/status'){
     if(reconciling)await pendingReconciliation.promise;
     const reports=[{state:'idle'},{state:'current'},{state:'error',reason:checkReason}];
     return fulfill(nonce?{state:confirmed?'submitted':'installing',nonce}:reports[checks]??release);
    }
    return fulfill({});
   });
   await page.goto('http://supramatic.test/');
   await checkCardLayout(page,'#firmwareUpdate','0.7.59');
   const trigger=page.locator('footer.device-meta #firmwareUpdate');
   const spinner=page.locator('#firmwareCheckSpinner');
   const dialog=page.locator('#firmwareDialog');
   const statusToast=page.locator('#statusToast');
   assert.equal(await spinner.isVisible(),false);
   const triggerCheck=()=>Promise.all([
    page.waitForRequest(req=>req.method()==='POST'&&new URL(req.url()).pathname===feed+'/check'),
    trigger.click()
   ]);
   await triggerCheck();
   await spinner.waitFor();
   assert.equal(await trigger.getAttribute('aria-busy'),'true');
   assert.equal(await dialog.isVisible(),false);
   pendingChecks[0].resolve();
   await checkBottomFeedback(page,current);
   assert.equal(await spinner.isVisible(),false);
   assert.notEqual(await trigger.getAttribute('aria-busy'),'true');
   assert.equal(await dialog.isVisible(),false);

   await triggerCheck();
   await spinner.waitFor();
   assert.equal((await statusToast.textContent()).trim(),'');
   assert.notEqual(await statusToast.getAttribute('data-visible'),'true');
   assert.equal(await dialog.isVisible(),false);
   pendingChecks[1].resolve();
   await checkBottomFeedback(page,checkError);
   assert.equal(await dialog.isVisible(),false);
   assert.equal(await spinner.isVisible(),false);

   async function verifyOffer(){
    await triggerCheck();
    await dialog.waitFor();
    const version='Version '+release.version;
    assert.equal(await dialog.getByRole('heading',{name:version,exact:true}).count(),1);
    assert.deepEqual((await dialog.innerText()).trim().split(/\n+/).map(line=>line.trim()).sort(),
     [version,close,install].sort());
   }
   await verifyOffer();
   const offersBeforeClose=Array(3).fill(feed+'/check');
   assert.deepEqual(writes,offersBeforeClose);
   await dialog.getByRole('button',{name:close,exact:true}).click();
   assert.equal(await dialog.getAttribute('open'),null);
   assert.deepEqual(writes,offersBeforeClose);

   await verifyOffer();
   assert.deepEqual(writes,Array(4).fill(feed+'/check'));
   await Promise.all([
    page.waitForRequest(req=>req.method()==='POST'&&new URL(req.url()).pathname===feed+'/check'),
    dialog.getByRole('button',{name:install,exact:true}).click()
   ]);
   assert.equal(await dialog.getAttribute('open'),null);
   await checkBottomFeedback(page,preparing);
   assert.deepEqual(writes,Array(5).fill(feed+'/check'));
   const installRequested=page.waitForRequest(req=>req.method()==='POST'&&new URL(req.url()).pathname===feed+'/install');
   pendingRecheck.resolve();
   await installRequested;
   await checkBottomFeedback(page,downloading);
   assert.equal(await dialog.isVisible(),false);
   const expectedPosts=[...Array(5).fill(feed+'/check'),feed+'/install'];
   assert.deepEqual(writes,expectedPosts);
   if(unknown){
    // Expire the observation window without waiting over seven minutes in real time.
    await page.evaluate(()=>{
     const now=performance.now.bind(performance);
     Object.defineProperty(performance,'now',{value:()=>now()+456000});
    });
   }
   pendingInstall.resolve();
   if(unknown){
    await checkBottomFeedback(page,unknown);
    assert.equal(await dialog.isVisible(),false);
    assert.deepEqual(writes,expectedPosts);
    // A later version tap reconciles the one attempt with reads, even if its POST response was lost.
    nonce=installNonce;
    reconciling=true;
    await Promise.all([
     page.waitForRequest(req=>req.method()==='GET'&&new URL(req.url()).pathname===feed+'/status'),
     trigger.click()
    ]);
    assert.equal(await dialog.isVisible(),false);
    assert.deepEqual(writes,expectedPosts);
    pendingReconciliation.resolve();
   }else{
    await checkBottomFeedback(page,'Downloading firmware… 20%');
    received=release.bytes;
    await checkBottomFeedback(page,'Verifying firmware…');
    received=null;
   }
   await checkBottomFeedback(page,installed);
   assert.equal(await dialog.isVisible(),false);
   assert.equal(await statusToast.evaluate(toast=>toast.parentElement===document.body),true);
   assert.deepEqual(writes,expectedPosts);
   assert.deepEqual(errors,[]);
  }finally{
   for(const check of pendingChecks)check.resolve();
   pendingRecheck.resolve();
   pendingInstall.resolve();
   pendingReconciliation.resolve();
   await context.close();
  }
 }
 console.log(`${engine}: minimal bilingual firmware offer, immediate dismissal, bottom-only OTA and read-only reconciliation passed`);
}

async function checkCardLayout(page,versionControl,version,{ip='192.0.2.7',wrap=false}={}){
 const footer=page.locator('#doorCard > footer.device-meta');
 await footer.locator(versionControl).waitFor();
 assert.equal(await page.locator('body > header, .product-icon').count(),0);
 assert.equal(await page.locator('#settingDiagnosis').count(),1);
 assert.equal((await footer.locator('#settingDiagnosis').textContent()).trim(),'supramatic-hcp-esp32');
 assert.equal(await footer.locator('#deviceIp').innerText(),ip);
 assert.ok((await footer.innerText()).replace(/\s+/g,'').includes(`·${ip}·${version}`));
 assert.equal((await footer.locator(versionControl).textContent()).trim(),version);
 const positions=await page.evaluate(()=>{
  const element=selector=>document.querySelector(selector);
  const rect=selector=>element(selector).getBoundingClientRect();
  const card=rect('#doorCard'),meta=rect('footer.device-meta'),rail=rect('.tools');
  const art=rect('#doorArt'),title=rect('#settingName');
  const center=card.left+card.width/2;
  const lines=[];
  for(const selector of ['#settingDiagnosis','#deviceIpGroup','#deviceVersionGroup']){
   const {top,bottom,left,right}=rect(selector),middle=(top+bottom)/2;
   const line=lines.find(line=>Math.abs(line.middle-middle)<1);
   if(line){line.left=Math.min(line.left,left);line.right=Math.max(line.right,right);}
   else lines.push({middle,left,right});
  }
  const titleText=document.createRange();
  titleText.selectNodeContents(element('#settingName'));
  return {cardBottom:card.bottom,metaBottom:meta.bottom,metaTop:meta.top,artTop:art.top,
   titleTop:title.top,titleBottom:title.bottom,cardTop:card.top,titleLines:titleText.getClientRects().length,
   titleCenterDelta:Math.abs((title.left+title.right)/2-center),
   titleRight:title.right,artRight:art.right,railLeft:rail.left,
   controlsBottom:Math.max(rail.bottom,art.bottom),
   lineCenters:lines.map(line=>Math.abs((line.left+line.right)/2-center)),
   tools:[...document.querySelectorAll('.tools button')].map(tool=>tool.getBoundingClientRect().width),
   border:getComputedStyle(element('#doorCard')).borderTopStyle,
   scrollWidth:document.documentElement.scrollWidth};
 });
 assert.ok(positions.metaBottom<positions.cardBottom&&positions.cardBottom-positions.metaBottom<=20,
  'metadata must sit just inside the bottom of the card');
 assert.ok(positions.metaTop>=positions.controlsBottom-1,'metadata must not overlap the art or tools');
 assert.ok(positions.titleCenterDelta<=1&&positions.titleTop>=positions.cardTop&&positions.titleBottom<=positions.artTop+1,
  'the name must sit centered on the card above the drawing');
 assert.ok(Math.max(positions.titleRight,positions.artRight)<=positions.railLeft+1,'the title and art must clear the tool rail');
 assert.ok(positions.tools.every(width=>width>=40),'retain the compact rail target dimensions');
 assert.ok(positions.lineCenters.every(delta=>delta<=1),'every metadata line must be centered');
 assert.equal(positions.lineCenters.length,wrap?2:1);
 if(wrap)assert.ok(positions.titleLines>1,'a wide custom name must wrap above the art');
 assert.equal(positions.border,'none');
 assert.ok(positions.scrollWidth<=page.viewportSize().width);
 assert.equal(await page.locator('#diagnosisPanel #firmwareSource').count(),1);
 assert.equal(await page.locator('#firmwareSource').isVisible(),false);
}

function focusStyle(control){
 return control.evaluate(element=>{
  const style=getComputedStyle(element);
  return {fill:style.backgroundColor,outline:style.outlineStyle,border:style.borderTopStyle,
   focused:element===document.activeElement&&element.matches(':focus-visible')};
 });
}

async function checkFilledFocus(control,idle){
 const state=await focusStyle(control);
 assert.equal(state.focused,true);
 assert.equal(state.outline,'none');
 assert.equal(state.border,'none');
 assert.notEqual(state.fill,idle.fill,'a keyboard-focused control must have a visible focus fill');
}

async function checkCompactCard(browser,engine){
 const context=await browser.newContext({locale:'de-DE',viewport:{width:320,height:720},reducedMotion:'reduce'});
 try{
  const page=await context.newPage();
  const ip='198.51.100.255',version='65535.65535.65535',name='W'.repeat(48);
  await page.route('**/*',route=>{
   const request=route.request();
   const url=new URL(request.url());
   assert.equal(url.origin,'http://supramatic.test');
   assert.equal(request.method(),'GET');
   if(url.pathname==='/')return route.fulfill({contentType:'text/html',body:html});
   if(url.pathname==='/status')return route.fulfill({json:{connected:true,ip,version,
    pending:false,storage_error:false,hap_ready:true,paired_controllers:1,matter:'active',stable_ota:true,door_name:name,bus_seen:true,
    door:{state:'closed',position_200:0,light:false,error:false,age_ms:30}}});
   if(url.pathname==='/session')return route.fulfill({json:{token:'a'.repeat(32)}});
   if(url.pathname==='/syslog')return route.fulfill({json:{state:'disabled'}});
   return route.abort();
  });
  await page.goto('http://supramatic.test/');
  const nameButton=page.getByRole('heading',{name,level:2}).getByRole('button');
  await page.waitForFunction(()=>!document.getElementById('settingName').disabled);
  await checkCardLayout(page,'#firmwareUpdate',version,{ip,wrap:true});
  const idle=await focusStyle(nameButton);
  await page.keyboard.press('Tab');
  await checkFilledFocus(nameButton,idle);
  await page.screenshot({path:new URL(`${engine}-320-compact.png`,output).pathname,fullPage:true});
  if(engine==='chromium'){
   await page.emulateMedia({forcedColors:'active'});
   const wifi=page.locator('#settingWifi');
   const idleWifi=await focusStyle(wifi);
   await page.locator('#doorLight').focus();
   await page.keyboard.press('Tab');
   await checkFilledFocus(wifi,idleWifi);
  }
 }finally{await context.close();}
 console.log(`${engine}: centered card title and wrapped metadata at 320 px with borderless keyboard focus`);
}

async function checkDoorRename(page,posts){
 const name=page.locator('#doorCard h2#doorTitle #settingName');
 const dialog=page.locator('#settingsDialog');
 const panel=dialog.locator('#namePanel');
 const input=panel.locator('#doorNameForm #doorNameInput');
 const initialPosts=posts.length;
 await name.click();
 await panel.waitFor();
 assert.equal(await input.inputValue(),'');
 assert.equal(await input.getAttribute('placeholder'),'Garagentor');
 await input.fill('Ä'.repeat(25));
 await panel.locator('#doorNameSave').click();
 await checkBottomFeedback(page,'Der Name ist zu lang oder enthält ungültige Zeichen.','settingsDialog');
 assert.equal(await input.getAttribute('aria-invalid'),'true');
 assert.equal(posts.length,initialPosts);
 await input.fill('Abgebrochen');
 await panel.locator('#doorNameCancel').click();
 await dialog.waitFor({state:'hidden'});
 assert.equal((await name.textContent()).trim(),'Garagentor');
 assert.equal(posts.length,initialPosts);
 assert.equal(await name.evaluate(element=>element===document.activeElement),true);

 await name.click();
 await panel.waitFor();
 assert.equal(await input.inputValue(),'');
 await input.fill('Seitengarage');
 await panel.locator('#doorNameSave').click();
 await dialog.waitFor({state:'hidden'});
 await page.waitForFunction(()=>document.getElementById('settingName').textContent.trim()==='Seitengarage');
 assert.deepEqual(posts.slice(initialPosts).map(({path,body})=>
  ({path,fields:Object.fromEntries(new URLSearchParams(body))})),[
  {path:'/door-name',fields:{name:'Seitengarage',confirm:'NAME',token:'a'.repeat(32)}}
 ]);
 await page.reload();
 await page.waitForFunction(()=>document.getElementById('settingName').textContent.trim()==='Seitengarage');
 assert.equal(posts.length,initialPosts+1,'loading the persisted name must not write it again');
 await name.click();
 assert.equal(await input.inputValue(),'Seitengarage');
 await input.fill('');
 await panel.locator('#doorNameSave').click();
 await dialog.waitFor({state:'hidden'});
 assert.equal((await name.textContent()).trim(),'Garagentor');
 assert.deepEqual(Object.fromEntries(new URLSearchParams(posts.at(-1).body)),{name:'',confirm:'NAME',token:'a'.repeat(32)});
 await page.reload();
 await page.waitForFunction(()=>!document.getElementById('settingName').disabled);
 assert.equal((await name.textContent()).trim(),'Garagentor');
 assert.equal(posts.length,initialPosts+2,'loading the default name must not write it');
}

function readPalette(page,selectors){
 return page.evaluate(({background,card,muted,primary,secondary,log})=>{
  const style=selector=>getComputedStyle(document.querySelector(selector));
  const colors=selector=>[style(selector).backgroundColor,style(selector).color];
  const sample=document.createElement('span');
  sample.style.color='var(--line)';
  document.body.append(sample);
  const line=getComputedStyle(sample).color;
  sample.remove();
  return {
   scheme:style('html').colorScheme,background:style(background).backgroundColor,
   foreground:style('body').color,muted:style(muted).color,
   gradient:style(card).backgroundImage,line,
   primary:colors(primary),secondary:colors(secondary),log:colors(log)
  };
 },selectors);
}

async function checkInstallerLogo(page,wrapped=false){
 await page.waitForFunction(expectWrap=>{
  const icon=document.querySelector('.installer-logo');
  const title=document.getElementById('installer-title');
  const stack=document.querySelector('.installer-identity').getBoundingClientRect();
  const frame=icon.getBoundingClientRect();
  const sameSize=Math.abs(frame.width-frame.height)<1&&Math.abs(frame.height-stack.height)<1;
  const aligned=Math.abs(frame.top-stack.top)<1&&Math.abs(frame.bottom-stack.bottom)<1;
  const titleWrapped=title.getBoundingClientRect().height>parseFloat(getComputedStyle(title).lineHeight)+1;
  return icon.complete&&icon.naturalWidth>0&&sameSize&&aligned&&(!expectWrap||titleWrapped);
 },wrapped,{timeout:5000});
 assert.equal(await page.evaluate(()=>document.documentElement.scrollWidth<=innerWidth),true);
}

await fs.mkdir(output,{recursive:true});
for(const [engine,type] of [['chromium',chromium],['webkit',webkit]]){
 const browser=await type.launch({headless:true});
 try{
  await checkCompactCard(browser,engine);
  await checkBrowserLanguages(browser,engine);
  await checkFirmwareDialog(browser,engine);
  for(const [width,height,scheme] of [[390,844,'light'],[390,844,'dark'],[1280,1000,'light']]){
   const context=await browser.newContext({locale:'de-DE',viewport:{width,height},colorScheme:scheme,reducedMotion:'reduce'});
   const page=await context.newPage();
   const errors=[],posts=[],unexpected=[];
   page.on('pageerror',e=>errors.push(e.message));
   let door={state:'closed',position_200:0,light:false,error:false,age_ms:30,light_revision:'4',light_pending:false};
   let doorName='';
   const checkStablePolls=width===390&&scheme==='light';
   let offline=false,holdSession=false,releaseSession=null,delaySession=false;
   let statusReads=0;
   await page.route('**/*',async route=>{
    const req=route.request(),url=new URL(req.url());
    assert.equal(url.origin,'http://supramatic.test');
    if(url.pathname==='/')return route.fulfill({contentType:'text/html',body:html});
    if(req.method()==='POST'){
     posts.push({path:url.pathname,body:req.postData()});
     if(url.pathname==='/door-name'){
      doorName=new URLSearchParams(req.postData()).get('name');
      return route.fulfill({json:{ok:true,door_name:doorName}});
     }
     if(url.pathname==='/motion'&&new URLSearchParams(req.postData()).get('command')==='stop'){
      door={...door,command_receipt:{revision:7,command:'stop',state:'staged'}};
      return route.fulfill({json:{ok:true,door_revision:7}});
     }
     return route.fulfill({json:{ok:true,light_revision:'5'}});
    }
    if(url.pathname==='/status'){
     if(offline)return route.abort();
     return route.fulfill({json:{connected:true,pending:false,storage_error:false,hap_ready:true,
      paired_controllers:checkStablePolls?0:2,ip:'192.0.2.7',version:diagnosisReport.version,uptime_ms:3723000+3000*statusReads++,
      hcp_ready:true,bus_seen:true,matter:checkStablePolls?'commissioning':'active',matter_window_open:checkStablePolls,
      network:{ssid:'Garage <Lab>',standard:'Wi-Fi 4',rssi:-63},
      operation:'idle',board:'atoms3_lite_a131',door_name:doorName,door}});
    }
    if(url.pathname==='/session'){
     if(holdSession)await new Promise(resolve=>{releaseSession=resolve;});
     if(delaySession)await new Promise(resolve=>setTimeout(resolve,350));
     return route.fulfill({json:{token:'a'.repeat(32)}});
    }
    if(url.pathname==='/pairing')return route.fulfill({json:{paired:0,code:'111-22-333',payload:'X-HM://0023ISYWYABCD'}});
    if(url.pathname==='/matter/pairing')return route.fulfill({json:{code:'3497-283-9124',payload:'MT:Y.K9042C00KA0648G00'}});
    if(url.pathname==='/syslog')return route.fulfill({json:{server:'192.0.2.8',port:514,state:'sending',sent:5,dropped:0}});
    if(url.pathname==='/diagnostics')return route.fulfill({json:diagnosisReport});
    unexpected.push(url.pathname);return route.abort();
   });
   await page.goto('http://supramatic.test/');
   const art=page.locator('#doorArt');
   await art.waitFor({state:'visible'});
   await page.waitForFunction(()=>!document.getElementById('doorArt').disabled);
   await checkCardLayout(page,'#version',diagnosisReport.version);
   assert.equal((await page.locator('#doorCard h2#doorTitle #settingName').textContent()).trim(),'Garagentor');
   assert.equal(await art.getAttribute('aria-label'),'Garagentor öffnen');
   assert.equal(await page.locator('#lightState').textContent(),'Aus');
   assert.equal(await page.locator('#settingsDialog').isVisible(),false);
   assert.equal(await page.locator('#doorCard').evaluate(e=>getComputedStyle(e,'::before').opacity),'0');
   assert.match(await page.locator('#wifi').textContent(),/Garage <Lab> · Wi-Fi 4 · -63 dBm/);
   assert.equal(await page.locator('#wifiSignal').getAttribute('data-bars'),'3');
   await page.screenshot({path:new URL(`${engine}-${width}-${scheme}-home.png`,output).pathname,fullPage:true});
   await page.locator('#settingWifi').click();
   assert.equal(await page.locator('#settingsDialog').isVisible(),false);
   const diagnosis=page.locator('#settingDiagnosis');
   await diagnosis.click();
   await page.waitForFunction(()=>document.getElementById('diagnosisHcp').textContent.includes('Frischer Buskontakt'));
   const firmwareSource=page.locator('#diagnosisPanel #firmwareSource');
   await firmwareSource.waitFor();
   assert.match(await firmwareSource.getAttribute('href'),/\/versions\/0\.7\.57-dev\/source\.tar\.gz$/);
   assert.equal(await page.locator('#diagnosisHomeKit').textContent(),'Bereit');
   assert.match(await page.locator('#diagnosisHeapHistory').textContent(),/2\/3/);
   assert.equal(await page.locator('#diagnosisHeapGraph').isVisible(),true);
   assert.equal(await page.locator('#diagnosisHeapGraph').evaluate(canvas=>{
    const graph=canvas.getContext('2d');
    const hasMark=x=>graph.getImageData(x,0,2,canvas.height).data.some((value,index)=>index%4===3&&value!==0);
    return hasMark(71)&&!hasMark(215)&&hasMark(359);
   }),true,'a missing heap bucket must leave a visible gap');
   await page.locator('#supportDetails summary').click();
   for(const selector of ['#settingsDialog','#supportPreview']){
    assert.equal(await page.locator(selector).evaluate(e=>getComputedStyle(e).borderTopStyle),'none');
   }
   const preview=await page.locator('#supportPreview').inputValue();
   assert.match(preview,/0\.7\.57-dev/);
   assert.match(preview,/Build \(ELF SHA-256\): a{64}/);
   assert.doesNotMatch(preview,/private|192\.0\.2\.7|Garage <Lab>|X-HM|MT:/);
   const downloading=page.waitForEvent('download');
   await page.locator('#supportDownload').click();
   assert.equal(await fs.readFile(await (await downloading).path(),'utf8'),preview);
   await page.screenshot({path:new URL(`${engine}-${width}-${scheme}-diagnosis.png`,output).pathname,fullPage:true});
   await page.keyboard.press('Escape');
   assert.equal(await diagnosis.evaluate(e=>e===document.activeElement),true);
   assert.equal(posts.length,0,'diagnostics never writes to the device');
   if(checkStablePolls){
    await page.waitForFunction(()=>document.getElementById('statusToast')?.dataset.visible!=='true');
    await page.evaluate(()=>{
     window.idleWrites=[];
     window.idleObserver=new MutationObserver(records=>{
      for(const record of records)window.idleWrites.push([record.target.id,record.type,record.attributeName]);
     });
     window.idleObserver.observe(document.body,{subtree:true,childList:true,attributes:true,characterData:true});
     window.savedCodes=[document.querySelector('#qr svg'),document.querySelector('#matterQr svg')];
    });
    delaySession=true;
    for(let poll=0;poll<2;poll++){
     const response=await page.waitForResponse(res=>new URL(res.url()).pathname==='/matter/pairing');
     await response.finished();
     await page.evaluate(()=>new Promise(resolve=>requestAnimationFrame(()=>requestAnimationFrame(resolve))));
    }
    delaySession=false;
    const idle=await page.evaluate(()=>{
     window.idleObserver.disconnect();
     return {
      writes:window.idleWrites,
      focus:document.activeElement.id,
      sameCodes:window.savedCodes.every((code,index)=>code&&code===document.querySelectorAll('#qr svg, #matterQr svg')[index])
     };
    });
    assert.deepEqual(idle,{writes:[],focus:'settingDiagnosis',sameCodes:true},'unchanged polls must preserve controls, focus and QR nodes');
    console.log(`${engine}: two delayed polling cycles preserved the idle DOM and focus`);
    await checkDoorRename(page,posts);
   }
   await page.evaluate(()=>window.savedSlats=document.getElementById('doorSlats'));
   // Real repeated polling changes feedback without replacing the SVG/control node.
   door={...door,state:'opening',position_200:80,light:true};
   await page.waitForFunction(()=>document.getElementById('doorArt').getAttribute('aria-label')==='Garagentor anhalten');
   await art.click();
   await page.waitForFunction(()=>!document.getElementById('doorArt').disabled);
   assert.equal(new URLSearchParams(posts.at(-1).body).get('command'),'stop');
   await checkBottomFeedback(page,'Für den HCP-Bus eingeplant. Rückmeldung offen.');
   door={...door,state:'stopped',position_200:100,command_receipt:{revision:7,command:'stop',state:'target_observed'}};
   // The receipt becomes visible only after the session check following the status read.
   await checkBottomFeedback(page,'Stillstand beobachtet.');
   await page.waitForFunction(()=>document.getElementById('doorSlats').style.getPropertyValue('--lift')==='-60px');
   assert.equal(await art.getAttribute('aria-label'),'Garagentor schließen');
   assert.equal(await page.evaluate(()=>window.savedSlats===document.getElementById('doorSlats')),true);
   assert.equal(await page.locator('#lightState').textContent(),'An');
   assert.equal(await page.locator('#doorCard').evaluate(e=>getComputedStyle(e,'::before').opacity),'1');
   assert.equal(await page.evaluate(()=>document.documentElement.scrollWidth<=innerWidth),true);
   const focusedSetting=page.locator('#settingWifi');
   const idleSetting=await focusStyle(focusedSetting);
   await page.locator('#doorLight').focus();
   await page.keyboard.press('Tab');
   await checkFilledFocus(focusedSetting,idleSetting);
   if(checkStablePolls){
    for(const [key,title,qr] of [['Homekit','HomeKit','#qr'],['Matter','Matter','#matterQr']]){
     const button=page.locator('#setting'+key);
     await button.click();
     assert.equal(await page.locator('#popupTitle').innerText(),title);
     assert.equal(await page.locator(qr+' svg').isVisible(),true);
     await page.keyboard.press('Escape');
     assert.equal(await page.locator('#settingsDialog').isVisible(),false);
     assert.equal(await button.evaluate(e=>e===document.activeElement),true);
    }
   }else{
    for(const [key,id] of [['Homekit','#unpair'],['Matter','#matterUnpair']]){
     const button=page.locator('#setting'+key);
     await button.click();
     assert.equal(await page.locator(id).isVisible(),true);
     await page.keyboard.press('Escape');
     assert.equal(await page.locator('#settingsDialog').isVisible(),false);
     assert.equal(await button.evaluate(e=>e===document.activeElement),true);
     assert.equal(posts.length,1,'closing the settings sends no unpair request');
    }
   }
   await page.locator('#settingSyslog').click();
   await page.waitForFunction(()=>document.getElementById('syslogTarget').value==='192.0.2.8:514');
   await page.locator('#syslogTarget').fill('192.0.2.19:1514');
   await page.screenshot({path:new URL(`${engine}-${width}-${scheme}-settings.png`,output).pathname,fullPage:true});
   await page.locator('#syslogCancel').click();
   assert.equal(await page.locator('#settingsDialog').isVisible(),false);
   assert.equal(await page.locator('#settingSyslog').evaluate(e=>e===document.activeElement),true);
   await page.locator('#settingSyslog').click();
   await page.waitForFunction(()=>document.getElementById('syslogTarget').value==='192.0.2.8:514');
   await page.locator('#syslogTarget').fill('192.0.2.19:1514');
   await page.locator('#syslogSave').click();
   await page.locator('#settingsDialog').waitFor({state:'hidden'});
   assert.equal(posts.at(-1).path,'/syslog');
   assert.equal(new URLSearchParams(posts.at(-1).body).get('port'),'1514');
   door={...door,state:'unknown',position_200:null,light:null,error:null};
   await page.waitForFunction(()=>document.getElementById('lightState').textContent==='Nicht verfügbar');
   await checkBottomFeedback(page,'Tor nicht verfügbar');
   assert.equal(await page.locator('#doorLight').isDisabled(),true);
   assert.equal(await page.locator('#doorLight').getAttribute('aria-pressed'),'mixed');
   assert.equal(await page.locator('#doorSlats').evaluate(e=>e.style.visibility),'hidden');
   assert.equal(await page.locator('#doorCard').evaluate(e=>getComputedStyle(e,'::before').opacity),'0');
   door={...door,state:'open',position_200:200,light:true,error:false};
   await page.waitForFunction(()=>document.getElementById('doorArt').getAttribute('aria-label')==='Garagentor schließen'&&
    document.getElementById('doorSlats').style.getPropertyValue('--lift')==='-120px');
   // A stalled management response cannot keep stale feedback on the door controls.
   holdSession=true;
   await page.waitForFunction(()=>document.getElementById('doorSlats').style.visibility==='hidden');
   assert.equal(await page.locator('#lightState').textContent(),'Nicht verfügbar');
   assert.equal(await art.isDisabled(),true);
   assert.equal(await page.locator('#doorLight').getAttribute('aria-pressed'),'mixed');
   await page.screenshot({path:new URL(`${engine}-${width}-${scheme}-unavailable.png`,output).pathname,fullPage:true});
   assert.ok(releaseSession,'one session request must be waiting');
   const lateResponse=page.waitForResponse(response=>new URL(response.url()).pathname==='/session');
   holdSession=false;releaseSession();const delivered=await lateResponse;await delivered.finished();
   await page.evaluate(()=>new Promise(resolve=>requestAnimationFrame(()=>requestAnimationFrame(resolve))));
   // Observe the ignored late completion before the next periodic status cycle.
   assert.equal(await art.isDisabled(),true);
   await page.waitForFunction(()=>!document.getElementById('doorArt').disabled);
   offline=true;
   await page.waitForFunction(()=>document.getElementById('wifi').textContent==='Nicht erreichbar');
   assert.equal(await page.locator('#doorSlats').evaluate(e=>e.style.visibility),'hidden');
   assert.equal(await page.locator('#lightState').textContent(),'Nicht verfügbar');
   assert.deepEqual(errors,[]);assert.deepEqual(unexpected,[]);
   if(width===390){
    const flasher=await context.newPage();
    const flasherErrors=[];
    flasher.on('pageerror',error=>flasherErrors.push(error.message));
    const publicPrefix='versions/0.7.60/installer/';
    await flasher.route('http://flasher.test/**',async route=>{
     const requestPath=new URL(route.request().url()).pathname.slice(1);
     const publicMode=requestPath.startsWith(publicPrefix);
     const path=publicMode?requestPath.slice(publicPrefix.length):requestPath;
     if(['manifest.json','artifacts.json','favicon.ico'].includes(path))return route.fulfill({status:404});
     const contentType=path.endsWith('.svg')?'image/svg+xml':path?'text/javascript':'text/html';
     const file=await fs.readFile(new URL(path||'index.html',installer));
     const body=publicMode&&!path?file.toString().replace('data-install-mode="local"','data-install-mode="public"'):file;
     return route.fulfill({contentType,body});
    });
    await flasher.goto('http://flasher.test/');
    const footerLinks=flasher.locator('.installer-footer a:visible');
    assert.deepEqual(await footerLinks.allTextContents(),['AGPL-3.0']);
    await flasher.goto('http://flasher.test/'+publicPrefix);
    await flasher.getByRole('link',{name:'Source code',exact:true}).waitFor();
    assert.deepEqual(await footerLinks.allTextContents(),['AGPL-3.0','Source code']);
    assert.equal(await footerLinks.nth(0).getAttribute('href'),'./LICENSE');
    assert.equal(await footerLinks.nth(1).evaluate(link=>link.href),'http://flasher.test/versions/0.7.60/source.tar.gz');
    await checkInstallerLogo(flasher);
    await flasher.setViewportSize({width:320,height});
    await checkInstallerLogo(flasher);
    const title=flasher.locator('#installer-title');
    await title.evaluate(heading=>{heading.style.fontSize='22px';});
    await checkInstallerLogo(flasher,true);
    await title.evaluate(heading=>{heading.style.removeProperty('font-size');});
    await flasher.setViewportSize({width:1280,height:1000});
    await checkInstallerLogo(flasher);
    await flasher.setViewportSize({width,height});
    await flasher.evaluate(async()=>{
     const {attachSetupCard}=await import(new URL('./setup-card.mjs',location.href));
     const setup=attachSetupCard(document);
     setup.line('SETUP_STATE matter=active wifi=1 saved=1 paired=0 confirmed=0 restored=0 ready=1 error=0');
     setup.line('HOMEKIT_SETUP payload=X-HM://0042WQMBXABCD code=246-81-357');
    });
    assert.equal(await flasher.locator('#setup-homekit-qr').getAttribute('data-state'),'active');
    assert.equal(await flasher.locator('#setup-homekit-qr').evaluate(e=>getComputedStyle(e).backgroundColor),'rgb(255, 255, 255)');
    assert.equal(await flasher.evaluate(()=>matchMedia('(prefers-color-scheme: dark)').matches),scheme==='dark');
    const devicePalette=await readPalette(page,{
     background:'html',card:'.door-card',muted:'.device-meta',primary:'#syslogSave',secondary:'#syslogCancel',log:'#supportPreview'
    });
    const installerPalette=await readPalette(flasher,{
     background:'body',card:'.installer-card',muted:'.installer-version',primary:'#connect-button',secondary:'#reset-button',
     log:'#serial-monitor-output'
    });
    assert.equal(installerPalette.scheme,'dark');
    assert.deepEqual(installerPalette,devicePalette);
    const deviceStatus=await page.evaluate(()=>{
     const sample=document.createElement('span');
     document.body.append(sample);
     const color=value=>{sample.style.color=value;return getComputedStyle(sample).color;};
     const red=getComputedStyle(document.getElementById('unpair')).backgroundColor;
     const foreground=getComputedStyle(document.body).color;
     const result={
      accent:color('var(--accent)'),green:color('var(--green)'),amber:color('var(--amber)'),
      error:color(`color-mix(in srgb,${red} 40%,${foreground})`)
     };
     sample.remove();
     return result;
    });
    const installerStatus=await flasher.evaluate(()=>{
     const monitor=document.getElementById('serial-monitor-live');
     const previous=monitor.dataset.state;
     const marker=state=>{
      monitor.dataset.state=state;
      return getComputedStyle(monitor,'::before').backgroundColor;
     };
     const sample=document.createElement('span');
     document.getElementById('serial-monitor-output').append(sample);
     const line=level=>{
      sample.className=`installer-monitor-line installer-monitor-line-${level}`;
      return getComputedStyle(sample).color;
     };
     const result={
      stopped:marker('stopped'),live:marker('live'),connecting:marker('connecting'),closing:marker('closing'),error:marker('error'),
      statusLine:line('status'),warningLine:line('warning'),errorLine:line('error')
     };
     monitor.dataset.state=previous;
     sample.remove();
     return result;
    });
    assert.deepEqual(installerStatus,{
     stopped:devicePalette.line,live:deviceStatus.green,connecting:deviceStatus.accent,closing:deviceStatus.accent,
     error:deviceStatus.error,statusLine:deviceStatus.accent,warningLine:deviceStatus.amber,errorLine:deviceStatus.error
    });
    assert.equal(await flasher.evaluate(()=>document.documentElement.scrollWidth<=innerWidth),true);
    await flasher.screenshot({path:new URL(`${engine}-${scheme}-flasher.png`,output).pathname,fullPage:true});
    assert.deepEqual(flasherErrors,[]);
   }
   await context.close();
   console.log(`${engine} ${width} ${scheme}: compact metadata, layout, real polling, SVG identity, settings draft, direction, bounded freshness and late session rejection passed`);
  }
 }finally{await browser.close();}
}

// SPDX-License-Identifier: AGPL-3.0-only
// Offline browser acceptance against the delivered page; never contacts a device.
import assert from 'node:assert/strict';
import fs from 'node:fs/promises';
const {chromium,webkit}=await import(process.env.SUPRAMATIC_PLAYWRIGHT_MODULE||'playwright');
const html=await fs.readFile(new URL('../main/www/ui.html',import.meta.url),'utf8');
const installer=new URL('../installer/',import.meta.url);
const output=new URL('../.cache/ui-followup/',import.meta.url);
await fs.mkdir(output,{recursive:true});
for(const [engine,type] of [['chromium',chromium],['webkit',webkit]]){
 const browser=await type.launch({headless:true});
 try{
  for(const [width,height,scheme] of [[390,844,'light'],[390,844,'dark'],[1280,1000,'light']]){
   const context=await browser.newContext({viewport:{width,height},colorScheme:scheme,reducedMotion:'reduce'});
   const page=await context.newPage();
   const errors=[],posts=[],unexpected=[];
   page.on('pageerror',e=>errors.push(e.message));
   let door={state:'closed',position_200:0,light:false,error:false,age_ms:30,light_revision:'4',light_pending:false};
   const checkStablePolls=width===390&&scheme==='light';
   let offline=false,holdSession=false,releaseSession=null,delaySession=false;
   let statusReads=0;
   await page.route('**/*',async route=>{
    const req=route.request(),url=new URL(req.url());
    assert.equal(url.origin,'http://supramatic.test');
    if(url.pathname==='/')return route.fulfill({contentType:'text/html',body:html});
    if(req.method()==='POST'){
     posts.push({path:url.pathname,body:req.postData()});
     return route.fulfill({json:{ok:true,light_revision:'5'}});
    }
    if(url.pathname==='/status'){
     if(offline)return route.abort();
     return route.fulfill({json:{connected:true,pending:false,storage_error:false,hap_ready:true,
      paired_controllers:checkStablePolls?0:2,ip:'192.0.2.7',version:'0.7.33-dev',uptime_ms:3723000+3000*statusReads++,
      hcp_ready:true,bus_seen:true,matter:checkStablePolls?'commissioning':'active',matter_window_open:checkStablePolls,
      network:{ssid:'Garage <Lab>',standard:'Wi-Fi 4',rssi:-63},
      operation:'idle',board:'atoms3_lite_a131',door}});
    }
    if(url.pathname==='/session'){
     if(holdSession)await new Promise(resolve=>{releaseSession=resolve;});
     if(delaySession)await new Promise(resolve=>setTimeout(resolve,350));
     return route.fulfill({json:{token:'a'.repeat(32)}});
    }
    if(url.pathname==='/pairing')return route.fulfill({json:{paired:0,code:'111-22-333',payload:'X-HM://0023ISYWYABCD'}});
    if(url.pathname==='/matter/pairing')return route.fulfill({json:{code:'3497-283-9124',payload:'MT:Y.K9042C00KA0648G00'}});
    if(url.pathname==='/syslog')return route.fulfill({json:{server:'192.0.2.8',port:514,state:'sending',sent:5,dropped:0}});
    unexpected.push(url.pathname);return route.abort();
   });
   await page.goto('http://supramatic.test/');
   await page.locator('#doorAction').waitFor({state:'visible'});
   await page.waitForFunction(()=>!document.getElementById('doorAction').disabled);
   assert.equal(await page.locator('#doorState').innerText(),'Geschlossen');
   assert.equal(await page.locator('#lightState').innerText(),'Aus');
   assert.equal(await page.locator('#settingsView').isVisible(),true);
   assert.equal(await page.locator('#settingsDialog').isVisible(),false);
   assert.equal(await page.locator('#doorCard').evaluate(e=>getComputedStyle(e,'::before').opacity),'0');
   const doorBox=await page.locator('#doorCard').boundingBox(),settingsBox=await page.locator('#settingsView').boundingBox();
   assert.equal(width>680?settingsBox.x>doorBox.x:settingsBox.y>doorBox.y,true);
   if(width>680){
    assert.equal(doorBox.width,settingsBox.width);
    assert.equal(doorBox.height,settingsBox.height);
   }
   assert.equal(await page.locator('#settingsOpen').count(),0);
   assert.equal(await page.locator('#wifiStandard').innerText(),'Wi-Fi 4');
   assert.equal(await page.locator('#wifi').innerText(),'Garage <Lab>');
   assert.equal(await page.locator('#wifiSignal').getAttribute('data-bars'),'3');
   assert.equal(await page.locator('#hcp').innerText(),'Verbunden');
   assert.equal(await page.locator('#uptime').innerText(),'1 h 2 min');
   await page.screenshot({path:new URL(`${engine}-${width}-${scheme}-home.png`,output).pathname,fullPage:true});
   await page.locator('#wifi').click();
   await page.locator('#hcp').click();
   assert.equal(await page.locator('#settingsDialog').isVisible(),false);
   if(checkStablePolls){
    await page.locator('#doorAction').focus();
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
    assert.deepEqual(idle,{writes:[],focus:'doorAction',sameCodes:true},'unchanged polls must preserve controls, focus and QR nodes');
    console.log(`${engine}: two delayed polling cycles preserved the idle DOM and focus`);
   }
   await page.evaluate(()=>window.savedSlats=document.getElementById('doorSlats'));
   // Real repeated polling changes feedback without replacing the SVG/control node.
   door={...door,state:'opening',position_200:80,light:true};
   await page.waitForFunction(()=>document.getElementById('doorState').textContent==='Öffnet …');
   await page.locator('#doorClose').click();
   assert.equal(new URLSearchParams(posts.at(-1).body).get('command'),'close');
   door={...door,state:'stopped',position_200:100};
   await page.waitForFunction(()=>document.getElementById('doorState').textContent==='Angehalten');
   assert.equal(await page.locator('#doorActionLabel').innerText(),'Schließen');
   assert.equal(await page.evaluate(()=>window.savedSlats===document.getElementById('doorSlats')),true);
   assert.equal(await page.locator('#lightState').innerText(),'An');
   assert.equal(await page.locator('#doorCard').evaluate(e=>getComputedStyle(e,'::before').opacity),'1');
   assert.equal(await page.locator('#doorProgress').getAttribute('stroke-dashoffset'),'50');
   assert.equal(await page.evaluate(()=>document.documentElement.scrollWidth<=innerWidth),true);
   await page.locator('#doorLight').focus();
   await page.keyboard.press('Tab');
   const focusedSetting=page.locator(checkStablePolls?'#settingHomekit':'#unpair');
   assert.equal(await focusedSetting.evaluate(e=>e===document.activeElement),true);
   assert.equal(await focusedSetting.evaluate(e=>getComputedStyle(e).outlineWidth),'1px');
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
    for(const id of ['#unpair','#matterUnpair']){
     const button=page.locator(id);
     await button.click();
     assert.equal(await page.locator('#confirmDialog').isVisible(),true);
     assert.equal(await page.locator('#settingsDialog').isVisible(),false);
     await page.locator('#confirmCancel').click();
     assert.equal(await page.locator('#confirmDialog').isVisible(),false);
     assert.equal(await button.evaluate(e=>e===document.activeElement),true);
     assert.equal(posts.length,1,'closing the confirmation sends no unpair request');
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
   assert.equal(await page.locator('#doorLight').isDisabled(),true);
   assert.equal(await page.locator('#doorLight').getAttribute('aria-pressed'),'mixed');
   assert.equal(await page.locator('#doorPct').innerText(),'');
   assert.equal(await page.locator('#doorSlats').evaluate(e=>e.style.opacity),'0');
   assert.equal(await page.locator('#doorCard').evaluate(e=>getComputedStyle(e,'::before').opacity),'0');
   door={...door,state:'open',position_200:200,light:true,error:false};
   await page.waitForFunction(()=>document.getElementById('doorState').textContent==='Offen');
   // A stalled management response cannot keep actual-state tiles alive forever.
   holdSession=true;
   await page.waitForFunction(()=>document.getElementById('headerStatus').textContent==='Nicht erreichbar');
   assert.equal(await page.locator('#doorState').innerText(),'Nicht verfügbar');
   assert.equal(await page.locator('#lightState').innerText(),'Nicht verfügbar');
   assert.equal(await page.locator('#doorAction').isDisabled(),true);
   assert.equal(await page.locator('#doorLight').getAttribute('aria-pressed'),'mixed');
   await page.screenshot({path:new URL(`${engine}-${width}-${scheme}-unavailable.png`,output).pathname,fullPage:true});
   assert.ok(releaseSession,'one session request must be waiting');
   const lateResponse=page.waitForResponse(response=>new URL(response.url()).pathname==='/session');
   holdSession=false;releaseSession();const delivered=await lateResponse;await delivered.finished();
   await page.evaluate(()=>new Promise(resolve=>requestAnimationFrame(()=>requestAnimationFrame(resolve))));
   // Observe the ignored late completion before the next periodic status cycle.
   await page.waitForFunction(()=>document.getElementById('message').textContent.includes('Keine aktuellen Daten'));
   assert.equal(await page.locator('#doorAction').isDisabled(),true);
   await page.waitForFunction(()=>document.getElementById('doorState').textContent==='Offen');
   offline=true;
   await page.waitForFunction(()=>document.getElementById('headerStatus').textContent==='Nicht erreichbar');
   assert.equal(await page.locator('#doorState').innerText(),'Nicht verfügbar');
   assert.equal(await page.locator('#lightState').innerText(),'Nicht verfügbar');
   assert.deepEqual(errors,[]);assert.deepEqual(unexpected,[]);
   if(checkStablePolls){
    const flasher=await context.newPage();
    await flasher.route('http://flasher.test/**',async route=>{
     const path=new URL(route.request().url()).pathname.slice(1);
     if(path==='manifest.json'||path==='favicon.ico')return route.fulfill({status:404});
     const contentType=path.endsWith('.svg')?'image/svg+xml':path?'text/javascript':'text/html';
     return route.fulfill({contentType,body:await fs.readFile(new URL(path||'index.html',installer))});
    });
    await flasher.goto('http://flasher.test/');
    await flasher.evaluate(async()=>{
     const {attachSetupCard}=await import('/setup-card.mjs');
     const setup=attachSetupCard(document);
     setup.line('SETUP_STATE matter=active wifi=1 saved=1 paired=0 confirmed=0 restored=0 ready=1 error=0');
     setup.line('HOMEKIT_SETUP payload=X-HM://0042WQMBXABCD code=246-81-357');
    });
    assert.equal(await flasher.locator('#setup-homekit-qr').getAttribute('data-state'),'active');
    assert.equal(await flasher.locator('#setup-homekit-qr').evaluate(e=>getComputedStyle(e).backgroundColor),'rgb(255, 255, 255)');
    assert.equal(await flasher.locator('body').evaluate(e=>getComputedStyle(e).backgroundColor),'rgb(2, 6, 23)');
    assert.equal(await flasher.evaluate(()=>document.documentElement.scrollWidth<=innerWidth),true);
    await flasher.screenshot({path:new URL(`${engine}-flasher.png`,output).pathname,fullPage:true});
   }
   await context.close();
   console.log(`${engine} ${width} ${scheme}: layout, real polling, SVG identity, settings draft, direction, bounded freshness and late session rejection passed`);
  }
 }finally{await browser.close();}
}

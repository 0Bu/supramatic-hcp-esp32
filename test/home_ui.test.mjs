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

const tokenA = 'a'.repeat(32);
const status = {
  connected: true, pending: false, storage_error: false, hap_ready: true, paired_controllers: 0,
  ip: '192.0.2.7', operation: 'idle', uptime_ms: 3_723_000, hcp_ready: true, bus_seen: false,
  version: 'test', board: 'atoms3_lite_a131', setup_button: 'G41'
};
const doorDefaults = {
  state: 'closed', position_200: 0, target_position_200: null, light: false,
  light_pending: false, light_target: null, light_revision: '1', error: false, age_ms: 40,
  command_receipt: null
};
const makeDoor = (patch = {}) => ({ ...doorDefaults, ...patch });
const pairing = { paired: 0, code: '111-22-333', payload: 'X-HM://0023ISYWYABCD' };
const defaultResponse = path => ok(path === '/status' ? { ...status } : path === '/session' ? { token: tokenA } : { ...pairing });
const loadUi = (handler, globals = { qrcode }) => loadPage('ui.html', defaultResponse, handler, globals);

const syslogStatus = { server: '192.0.2.8', port: 1514, state: 'sending', sent: 12, dropped: 2, storage_error: false };
const loadSyslogUi = (post = () => ok({ ok: true })) => loadUi((path, options, fallback) => {
  if (path === '/syslog') return options.method === 'POST' ? post(options) : ok({ ...syslogStatus });
  return fallback(path);
});

test('Syslog loads only on demand and retains an edited target across status refreshes', async () => {
  const ui = loadSyslogUi(); await settle(); assert.equal(ui.calls.some(c => c.path === '/syslog'), false);
  await ui.fire('syslogIcon:click');
  assert.equal(ui.element('syslogEndpoint').value, '192.0.2.8:1514');
  assert.match(ui.element('syslogStatus').textContent, /UDP active/);
  ui.element('syslogEndpoint').value = '192.0.2.9:1514'; await ui.fire('syslogEndpoint:input'); await ui.poll();
  assert.equal(ui.element('syslogEndpoint').value, '192.0.2.9:1514');
});

test('Syslog save stays enabled while status polling refreshes a valid session', async () => {
  let finishSession;
  const nextSession = new Promise(resolve => { finishSession = resolve; });
  let sessionReads = 0;
  const ui = loadUi((path, options, fallback) => {
    if (path === '/session' && ++sessionReads > 1) return nextSession;
    if (path === '/syslog') return ok({ ...syslogStatus });
    return fallback(path);
  });
  await settle();
  await ui.fire('syslogIcon:click');
  assert.equal(ui.element('syslogSave').disabled, false);

  await ui.poll();
  assert.equal(sessionReads, 2);
  assert.equal(ui.element('syslogSave').disabled, false);
  finishSession(ok({ token: 'b'.repeat(32) }));
  await settle();
  assert.equal(ui.element('syslogSave').disabled, false);
});

test('Syslog saves the IP and UDP port once with the current session and explicit confirmation', async () => {
  const ui = loadSyslogUi(); await settle(); await ui.fire('syslogIcon:click');
  ui.element('syslogEndpoint').value = '192.0.2.9:5514';
  await ui.fire('syslogForm:submit');
  assert.equal(ui.posts().length, 1); const post = ui.posts()[0]; assert.equal(post.path, '/syslog');
  assert.equal(post.options.headers['Content-Type'], 'application/x-www-form-urlencoded');
  const body = new URLSearchParams(String(post.options.body));
  assert.deepEqual(Object.fromEntries(body), { server: '192.0.2.9', port: '5514', confirm: 'SYSLOG', token: tokenA });
  assert.match(ui.element('syslogMessage').textContent, /Syslog saved/);
});

test('Syslog accepts an empty IP to disable forwarding and rejects invalid input without a POST', async () => {
  const ui = loadSyslogUi(); await settle(); await ui.fire('syslogIcon:click');
  for (const endpoint of ['192.0.2.9', '192.0.2.9:514:1', 'host.local:514', '192.0.2.256:514', '224.0.0.1:514', '192.0.2.9:0', '192.0.2.9:65536']) {
    ui.element('syslogEndpoint').value = endpoint; await ui.fire('syslogForm:submit');
    assert.equal(ui.posts().length, 0);
  }
  ui.element('syslogEndpoint').value = ''; await ui.fire('syslogForm:submit');
  assert.equal(ui.posts().length, 1);
  assert.deepEqual(Object.fromEntries(ui.posts()[0].options.body), { server: '', port: '1514', confirm: 'SYSLOG', token: tokenA });
});

test('a lost Syslog save response retains the draft and never replays the change', async () => {
  const ui = loadSyslogUi(() => { throw new TypeError('connection lost'); }); await settle();
  await ui.fire('syslogIcon:click');
  ui.element('syslogEndpoint').value = '192.0.2.9:1514'; await ui.fire('syslogEndpoint:input');
  await ui.fire('syslogForm:submit'); await ui.poll();
  assert.equal(ui.posts().length, 1); assert.equal(ui.element('syslogEndpoint').value, '192.0.2.9:1514');
  assert.match(ui.element('syslogMessage').textContent, /will not be retried automatically/);
});

test('a Syslog persistence failure preserves the draft and exposes the failure', async () => {
  const ui = loadSyslogUi(() => rejected(503, 'Syslog persistence failed')); await settle(); await ui.fire('syslogIcon:click');
  ui.element('syslogEndpoint').value = '192.0.2.9:1514'; await ui.fire('syslogEndpoint:input');
  await ui.fire('syslogForm:submit');
  assert.equal(ui.posts().length, 1); assert.match(ui.element('syslogMessage').textContent, /Syslog persistence failed/);
  assert.equal(ui.element('syslogEndpoint').value, '192.0.2.9:1514');
});

test('unpaired: the QR payload is fetched with the home-network session token', async () => {
  const ui = loadUi();
  assert.equal(ui.element('qr').hidden, true);
  assert.equal(ui.element('homekitActions').hidden, true);
  await settle();
  assert.deepEqual(ui.paths(), ['/status', '/session', '/pairing']);
  assert.equal(ui.calls[2].options.headers['X-Setup-Token'], tokenA);
  assert.equal(ui.element('qr').hidden, false);
  assert.match(ui.element('qr').innerHTML, /^<svg [^>]*viewBox="0 0 29 29"/, 'version 1 plus the quiet zone');
  assert.equal(ui.element('homekitActions').hidden, true);
  assert.equal(ui.element('homekit').textContent, 'Not paired');
  assert.equal(ui.element('homekitTitleText').textContent, 'HomeKit Setup');
  assert.equal(ui.element('unpair').disabled, true);
});

test('Wi-Fi signal strength updates the passive icon', async () => {
  let network = { associated: true, rssi: -70, channel: 6 };
  const ui = loadUi((path, options, fallback) => path === '/status'
    ? ok({ ...status, network }) : fallback(path));
  await settle();
  assert.equal(ui.element('wifi').dataset.strength, '2');
  assert.equal(ui.element('wifi')['aria-label'], 'Wi-Fi signal: -70 dBm');
  assert.doesNotMatch(ui.html, /id="wifiDialog"/);
  network = { associated: false, rssi: -48 }; await ui.poll();
  assert.equal(ui.element('wifi').dataset.strength, '0');
  assert.equal(ui.element('wifi')['aria-label'], 'Wi-Fi signal unavailable');
  assert.equal(ui.posts().length, 0);
});

test('paired: no code is requested, a shown code leaves the page, and unpairing is offered', async () => {
  let paired = 0;
  const ui = loadUi((path, options, fallback) => path === '/status' ? ok({ ...status, paired_controllers: paired }) : fallback(path));
  await settle();
  assert.match(ui.element('qr').innerHTML, /^<svg /);
  paired = 1; ui.calls.length = 0;
  await ui.poll();
  assert.deepEqual(ui.paths(), ['/status', '/session']);
  assert.equal(ui.element('qr').hidden, true);
  assert.equal(ui.element('qr').innerHTML, '');
  assert.equal(ui.element('homekitActions').hidden, false);
  assert.equal(ui.element('homekit').textContent, 'Paired');
  assert.equal(ui.element('homekitTitleText').textContent, 'Unpair HomeKit?');
  assert.equal(ui.element('unpair').disabled, false);
});

test('unpairing asks first; declining sends nothing, confirming sends UNPAIR once and shows the code', async () => {
  let paired = 1;
  const ui = loadUi((path, options, fallback) => {
    if (options.method === 'POST') { paired = 0; return ok({ ok: true }); }
    return path === '/status' ? ok({ ...status, paired_controllers: paired }) : fallback(path);
  });
  await settle();
  await ui.fire('homekitIcon:click');
  assert.equal(ui.element('homekitPanel').hidden, false);
  await ui.fire('homekitNope:click');
  assert.equal(ui.element('homekitPanel').hidden, true);
  assert.equal(ui.posts().length, 0);
  await ui.fire('homekitIcon:click');
  await ui.fire('unpair:click');
  const posts = ui.posts();
  assert.deepEqual(posts.map(c => c.path), ['/unpair']);
  assert.equal(posts[0].options.body.get('confirm'), 'UNPAIR');
  assert.equal(posts[0].options.body.get('token'), tokenA);
  assert.match(ui.element('homekitMessage').textContent, /^Unpaired\./);
  assert.equal(ui.element('homekitTitleText').textContent, 'HomeKit Setup');
  assert.match(ui.element('qr').innerHTML, /^<svg /);
});

test('a lost unpair response is never replayed', async () => {
  const ui = loadUi((path, options, fallback) => options.method === 'POST' ? new Promise(() => {}) : path === '/status' ? ok({ ...status, paired_controllers: 1 }) : fallback(path));
  await settle();
  await ui.fire('unpair:click');
  await ui.expire();
  await ui.poll(); await ui.fire('window:online'); await ui.fire('document:visibilitychange');
  assert.deepEqual(ui.posts().map(c => c.path), ['/unpair']);
  assert.match(ui.element('homekitMessage').textContent, /will not be retried automatically/);
});

test('pairing between the status and code reads (409) hides the code without an error', async () => {
  const ui = loadUi((path, options, fallback) => path === '/pairing' ? rejected(409, 'Already paired') : fallback(path));
  await settle();
  assert.equal(ui.element('qr').hidden, true);
  assert.equal(ui.element('message').textContent, '');
});

test('storage faults and HomeKit not ready request no code', async () => {
  for (const [patch, text] of [[{ storage_error: true }, 'Storage error'], [{ hap_ready: false }, 'Getting ready']]) {
    const ui = loadUi((path, options, fallback) => path === '/status' ? ok({ ...status, ...patch }) : fallback(path));
    await settle();
    assert.deepEqual(ui.paths(), ['/status']);
    assert.equal(ui.element('qr').hidden, true);
    assert.equal(ui.element('homekit').textContent, text);
  }
});

test('invalid status fails closed and a connection error clears once the device answers', async () => {
  let invalid = true;
  const ui = loadUi((path, options, fallback) => path === '/status' && invalid ? ok({ ...status, paired_controllers: 'x' }) : fallback(path));
  await settle();
  assert.equal(ui.element('qr').hidden, true);
  assert.equal(ui.element('homekitActions').hidden, true);
  assert.match(ui.element('message').textContent, /Invalid status/);
  invalid = false; await ui.poll();
  assert.equal(ui.element('message').textContent, '');
  assert.equal(ui.element('qr').hidden, false);
});

test('hung reads time out and recover', async () => {
  let hang = true;
  const ui = loadUi((path, options, fallback) => hang ? new Promise(() => {}) : fallback(path));
  await settle();
  await ui.expire();
  assert.equal(ui.timers.size, 0);
  assert.match(ui.element('message').textContent, /Request timed out/);
  hang = false; await ui.poll();
  assert.equal(ui.element('qr').hidden, false);
});

test('the QR code carries the setup payload with a transparent four-module quiet zone', async () => {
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
  assert.ok(svg.includes(`<path d="${dark.join('')}" fill="currentColor"/>`), 'every dark module of the payload, offset by four modules');
  assert.doesNotMatch(svg, /<rect|#fff/);
});

test('the QR code is hidden for a malformed payload or without the library', async () => {
  for (const [payload, globals] of [['X-HM://short', { qrcode }], ['X-HM://0023isywyabcd', { qrcode }], [pairing.payload, {}]]) {
    const ui = loadUi((path, options, fallback) => path === '/pairing' ? ok({ ...pairing, payload }) : fallback(path), globals);
    await settle();
    assert.equal(ui.element('qr').innerHTML, '');
    assert.equal(ui.element('qr').hidden, true);
  }
});

test('diagnostics UI is removed; web UI never polls /diagnostics', async () => {
  const ui = loadUi((path, options, fallback) => path === '/diagnostics' ? ok({}) : fallback(path));
  await settle();
  assert.ok(!ui.html.includes('id="diagnostics"'));
  assert.ok(!ui.html.includes('id="diagnostic'));
  assert.throws(() => ui.element('diagnostics'), /has no element #diagnostics/);
  assert.ok(!ui.paths().includes('/diagnostics'));
  await ui.poll();
  assert.ok(!ui.paths().includes('/diagnostics'));
});

test('HomeKit setup stays available without button authorization or an elapsed-time limit', async () => {
  let uptime = 0;
  const ui = loadUi((path, options, fallback) => path === '/status' ? ok({ ...status, uptime_ms: uptime }) : fallback(path));
  await settle();
  for (const next of [300001, 3600000, 86400000]) {
    uptime = next; await ui.poll();
    assert.equal(ui.element('qr').hidden, false);
    assert.match(ui.element('qr').innerHTML, /^<svg /);
    assert.equal(ui.element('homekitActions').hidden, true);
  }
  assert.equal(ui.posts().length, 0);
  assert.doesNotMatch(ui.html, /id="(?:maintenanceStatus|lockMaintenance)"/);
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
  assert.equal(ui.element('matter').textContent, 'Paired · Garage light');
  assert.equal(ui.element('matterTitleText').textContent, 'Unpair Matter?');
  assert.equal(ui.element('matterQr').hidden, true);
  assert.equal(ui.element('matterActions').hidden, false);
  assert.equal(ui.element('matterUnpair').disabled, false);

  await ui.fire('matterIcon:click');
  assert.equal(ui.element('matterPanel').hidden, false);
  await ui.fire('matterNope:click');
  assert.equal(ui.posts().length, 0);
  await ui.fire('matterIcon:click');
  await ui.fire('matterUnpair:click');
  const posts = ui.posts();
  assert.deepEqual(posts.map(c => c.path), ['/matter/unpair']);
  assert.equal(posts[0].options.body.get('confirm'), 'MUNPAIR');
  assert.equal(posts[0].options.body.get('token'), tokenA);
  assert.match(ui.element('matterMessage').textContent, /^Matter unpaired\./);
  assert.equal(ui.element('matterTitleText').textContent, 'Matter Setup');
  assert.equal(ui.element('matterActions').hidden, true);
  assert.equal(ui.element('matterPanel').hidden, true);
});

test('Matter: a closed commissioning window hides the QR code and confirmation actions', async () => {
  const ui = loadUi((path, options, fallback) =>
    path === '/status'
      ? ok({ ...status, matter: 'commissioning', matter_window_open: false })
      : path === '/matter/pairing'
        ? rejected(409, 'Commissioning window is closed')
        : fallback(path));
  await settle();
  assert.equal(ui.element('matterQr').hidden, true);
  assert.equal(ui.element('matterQr').innerHTML, '');
  assert.equal(ui.element('matterActions').hidden, true);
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
  assert.deepEqual(ui.paths(), ['/status', '/session', '/pairing', '/matter/pairing']);
  assert.equal(ui.element('matter').textContent, 'Ready to pair');
  assert.equal(ui.element('matterQr').hidden, false);
  assert.match(ui.element('matterQr').innerHTML, /^<svg /);
  assert.equal(ui.element('matterTitleText').textContent, 'Matter Setup');
  assert.equal(ui.element('matterActions').hidden, true);
});

test('Matter: selecting its icon opens a closed window once and shows the QR', async () => {
  let matter = 'closed';
  const matterPairing = { code: '3497-283-9124', payload: 'MT:Y.K9042C00KA0648G00' };
  const ui = loadUi((path, options, fallback) => {
    if (path === '/matter/open') { matter = 'commissioning'; return ok({ ok: true }); }
    if (path === '/matter/pairing') return ok(matterPairing);
    return path === '/status' ? ok({ ...status, matter, matter_window_open: matter === 'commissioning' }) : fallback(path);
  });
  await settle();
  assert.equal(ui.element('matterActions').hidden, true);
  assert.equal(ui.element('matterUnpair').disabled, true);

  await ui.fire('matterIcon:click');
  await settle();
  assert.equal(ui.element('matterPanel').hidden, false);
  assert.match(ui.element('matterQr').innerHTML, /^<svg /);
  await ui.fire('matterIcon:click');
  assert.equal(ui.element('matterPanel').hidden, true);
  await ui.fire('matterIcon:click');
  assert.deepEqual(ui.posts().map(post => [post.path, Object.fromEntries(post.options.body)]),
    [['/matter/open', { confirm: 'MOPEN', token: tokenA }]]);
});

test('door: announces the request and drive feedback until the door is open', async () => {
  const door = makeDoor({ state: 'closed', position_200: 0, age_ms: 200 });
  let postedCommand = null;
  const ui = loadUi((path, options, fallback) => {
    if (path === '/status') return ok({ ...status, bus_seen: true, door: { ...door } });
    if (path === '/motion' && options.method === 'POST') {
      postedCommand = options.body.get('command');
      return ok({ ok: true, door_revision: 1 });
    }
    return fallback(path);
  });
  await settle();
  assert.equal(ui.element('doorState').textContent, 'Closed');
  assert.equal(ui.element('doorPct').textContent, '0 %');
  assert.equal(ui.element('doorControl')['aria-label'], 'Open');
  assert.equal(ui.element('message').textContent, '');
  assert.equal(ui.element('doorControl').disabled, false);

  await ui.fire('doorControl:click');
  assert.equal(postedCommand, 'open');
  const post = ui.posts().find(p => p.path === '/motion');
  assert.ok(post);
  assert.equal(post.options.body.get('token'), tokenA);
  assert.equal(ui.element('message').textContent, 'Open …');
  door.state = 'opening'; door.position_200 = 80; await ui.poll();
  assert.equal(ui.element('message').textContent, 'Opening …');
  await ui.expire(6000);
  assert.equal(ui.element('message').textContent, 'Opening …', 'movement outlasts the pending request');
  door.state = 'open'; door.position_200 = 200; await ui.poll();
  assert.equal(ui.element('message').textContent, '');
});

test('door: renders opening state as Stop and sends stop command', async () => {
  const door = makeDoor({ state: 'opening', position_200: 80, age_ms: 100 });
  let postedCommand = null;
  const ui = loadUi((path, options, fallback) => {
    if (path === '/status') return ok({ ...status, bus_seen: true, door: { ...door } });
    if (path === '/motion' && options.method === 'POST') {
      postedCommand = options.body.get('command');
      return ok({ ok: true, door_revision: 2 });
    }
    return fallback(path);
  });
  await settle();
  assert.equal(ui.element('doorState').textContent, 'Opening …');
  assert.equal(ui.element('doorPct').textContent, '40 %');
  assert.equal(ui.element('doorControl')['aria-label'], 'Stop');

  await ui.fire('doorControl:click');
  assert.equal(postedCommand, 'stop');
  assert.equal(ui.element('message').textContent, 'Stopping …');
  door.state = 'stopped'; await ui.poll();
  assert.equal(ui.element('message').textContent, '');
});

test('door: renders open state and sends close command', async () => {
  const door = makeDoor({ state: 'open', position_200: 200, age_ms: 120 });
  let postedCommand = null;
  const ui = loadUi((path, options, fallback) => {
    if (path === '/status') return ok({ ...status, bus_seen: true, door: { ...door } });
    if (path === '/motion' && options.method === 'POST') {
      postedCommand = options.body.get('command');
      return ok({ ok: true, door_revision: 3 });
    }
    return fallback(path);
  });
  await settle();
  assert.equal(ui.element('doorState').textContent, 'Open');
  assert.equal(ui.element('doorPct').textContent, '100 %');
  assert.equal(ui.element('doorSlats').style.transform, 'translate3d(0,-85%,0)');
  assert.equal(ui.element('doorControl')['aria-label'], 'Close');

  await ui.fire('doorControl:click');
  assert.equal(postedCommand, 'close');
  assert.equal(ui.element('message').textContent, 'Close …');
  await ui.expire(6000);
  assert.equal(ui.element('message').textContent, '', 'an unconfirmed request expires');
});

test('stale or missing bus feedback disables door controls and blocks drag', async () => {
  let bus_seen = true;
  const door = makeDoor({ state: 'closed', position_200: 0, age_ms: 2500 });
  const ui = loadUi((path, options, fallback) => path === '/status'
    ? ok({ ...status, bus_seen, door: { ...door } }) : fallback(path));
  await settle();
  assert.equal(ui.element('doorControl').disabled, true);
  assert.equal(ui.element('lightIcon').disabled, true);
  assert.equal(ui.element('message').textContent, 'No door feedback');
  assert.equal(ui.element('doorPct').textContent, '—');

  const start = { isPrimary: true, button: 0, pointerId: 1, clientX: 20, clientY: 150 };
  await ui.fire('doorControl:pointerdown', start);
  await ui.fire('doorControl:pointermove', { ...start, clientY: 90 });
  await ui.fire('doorControl:pointerup', { ...start, clientY: 90 });
  await ui.fire('doorControl:click', { detail: 0 });
  assert.equal(ui.posts().length, 0);

  door.age_ms = null; await ui.poll();
  assert.equal(ui.element('doorControl').disabled, true);
  assert.equal(ui.element('message').textContent, 'No door feedback');

  bus_seen = false; door.age_ms = 40; await ui.poll();
  assert.equal(ui.element('doorControl').disabled, true);
  assert.equal(ui.element('message').textContent, 'No door feedback');
});

test('the light icon debounces each switch and waits for drive feedback', async () => {
  const door = makeDoor({ state: 'closed', position_200: 0, light: false, age_ms: 200 });
  const ui = loadUi((path, options, fallback) => {
    if (path === '/status') return ok({ ...status, bus_seen: true, door: { ...door } });
    if (path === '/motion' && options.method === 'POST') return ok({ ok: true, light_revision: '2' });
    return fallback(path);
  });
  await settle();
  assert.equal(ui.element('lightIcon').disabled, false);
  assert.equal(ui.element('lightIcon')['aria-checked'], 'false');
  assert.equal((ui.html.match(/role="switch"/g) || []).length, 1);
  assert.doesNotMatch(ui.html.match(/<div class="toolbar"[^>]*>[\s\S]*?<\/div>/)[0], /lightIcon/);

  await ui.fire('lightIcon:click');
  const firstTimer = [...ui.timers].find(([, timer]) => timer.ms === 250)[0];
  await ui.fire('lightIcon:click');
  assert.equal(ui.timers.has(firstTimer), false, 'the next click restarts the debounce timer');
  assert.equal(ui.posts().length, 0);
  await ui.expire(250);
  assert.deepEqual(ui.posts().map(post => [post.path, Object.fromEntries(post.options.body)]),
    [['/motion', { command: 'light_on', token: tokenA }]]);
  assert.equal(ui.element('lightIcon')['aria-checked'], 'false', 'an acknowledgement does not change the lamp state');
  assert.equal(ui.element('doorCard').dataset.light, 'false');
  assert.equal(ui.element('lightIcon')['aria-busy'], 'true');
  assert.equal(ui.element('lightIcon').disabled, true);
  await ui.fire('lightIcon:click');
  await ui.expire(200);
  assert.equal(ui.posts().length, 1, 'an old status report cannot cause a second POST');
  door.light = true;
  await ui.expire(200);
  assert.equal(ui.element('doorCard').dataset.light, 'true');
  assert.equal(ui.element('lightIcon')['aria-checked'], 'true');
  assert.equal(ui.element('lightIcon').disabled, false);
  await ui.fire('lightIcon:click');
  await ui.fire('lightIcon:click');
  await ui.expire(250);
  assert.deepEqual(ui.posts().map(p => p.options.body.get('command')), ['light_on', 'light_off']);
  assert.equal(ui.element('lightIcon')['aria-checked'], 'true');
  door.light = false;
  await ui.expire(200);
  assert.equal(ui.element('doorCard').dataset.light, 'false');
  assert.equal(ui.element('lightIcon')['aria-busy'], 'false');
  door.light = true;
  await ui.poll();
  assert.equal(ui.element('lightIcon')['aria-checked'], 'true', 'external changes also follow drive feedback');
});

test('server-reported light_pending marks lightIcon busy/disabled and keeps 200 ms polling active', async () => {
  const door = makeDoor({ state: 'closed', light: false, light_pending: true, light_target: true });
  const ui = loadUi((path, options, fallback) => path === '/status'
    ? ok({ ...status, bus_seen: true, door: { ...door } }) : fallback(path));
  await settle();
  assert.equal(ui.element('lightIcon')['aria-busy'], 'true');
  assert.equal(ui.element('lightIcon').disabled, true);
  assert.ok([...ui.timers.values()].some(t => t.ms === 200));

  ui.calls.length = 0;
  door.light = true;
  door.light_pending = false;
  door.light_target = null;
  await ui.expire(200);
  assert.deepEqual(ui.paths(), ['/status']);
  assert.equal(ui.element('lightIcon')['aria-busy'], 'false');
  assert.equal(ui.element('lightIcon').disabled, false);
  assert.equal(ui.element('lightIcon')['aria-checked'], 'true');
});

test('a light command with missing confirmation times out without retrying', async () => {
  const door = makeDoor({ state: 'closed', light: false });
  const ui = loadUi((path, options, fallback) => {
    if (path === '/status') return ok({ ...status, bus_seen: true, door: { ...door } });
    return options.method === 'POST' ? ok({ ok: true, light_revision: '2' }) : fallback(path);
  });
  await settle();
  await ui.fire('lightIcon:click');
  await ui.expire(250);
  await ui.expire(6000);
  assert.equal(ui.posts().length, 1);
  assert.equal(ui.element('lightIcon')['aria-checked'], 'false');
  assert.equal(ui.element('lightIcon')['aria-busy'], 'false');
  assert.equal(ui.element('lightIcon').disabled, false);
  assert.match(ui.element('message').textContent, /No garage light confirmation received/);
});

test('the debounced light command does not send if its target is already reached or feedback is lost', async () => {
  const door = makeDoor({ state: 'closed', light: false });
  const ui = loadUi((path, options, fallback) => path === '/status'
    ? ok({ ...status, bus_seen: true, door: { ...door } }) : fallback(path));
  await settle();
  await ui.fire('lightIcon:click');
  door.light = true;
  await ui.poll();
  await ui.expire(250);
  assert.equal(ui.posts().length, 0);
  assert.equal(ui.element('lightIcon')['aria-checked'], 'true');

  await ui.fire('lightIcon:click');
  door.light = null;
  await ui.poll();
  await ui.expire(250);
  assert.equal(ui.posts().length, 0);
  assert.equal(ui.element('lightIcon').disabled, true);
});

test('server-reported target_position_200 renders target line without local drag', async () => {
  const door = makeDoor({ state: 'opening', position_200: 40, target_position_200: 120 });
  const ui = loadUi((path, options, fallback) => path === '/status'
    ? ok({ ...status, bus_seen: true, door: { ...door } }) : fallback(path));
  await settle();
  assert.equal(ui.element('doorTarget').visibility, 'visible');
  assert.equal(ui.element('message').textContent, 'Target 60 % · Opening …');
  door.state = 'stopped';
  door.position_200 = 120;
  door.target_position_200 = null;
  await ui.poll();
  assert.equal(ui.element('doorTarget').visibility, 'hidden');
  assert.equal(ui.element('message').textContent, '');
});

test('null position_200 blocks drag while tap still works when door state is known and healthy', async () => {
  const door = makeDoor({ state: 'closed', position_200: null });
  let postedCommand = null;
  const ui = loadUi((path, options, fallback) => {
    if (path === '/status') return ok({ ...status, bus_seen: true, door: { ...door } });
    if (path === '/motion' && options.method === 'POST') {
      postedCommand = options.body.get('command');
      return ok({ ok: true, door_revision: 4 });
    }
    return fallback(path);
  });
  await settle();
  assert.equal(ui.element('doorControl').disabled, false);
  const start = { isPrimary: true, button: 0, pointerId: 1, clientX: 20, clientY: 150 };
  const move = { ...start, clientY: 90 };
  await ui.fire('doorControl:pointerdown', start);
  await ui.fire('doorControl:pointermove', move);
  assert.equal(ui.element('doorTarget').visibility, 'hidden');
  assert.equal(ui.element('doorTargetLabel').textContent, '');
  await ui.fire('doorControl:pointerup', move);
  assert.equal(ui.posts().length, 0);

  await ui.fire('doorControl:click', { detail: 0 });
  assert.equal(postedCommand, 'open');
  assert.equal(ui.posts().length, 1);
});

test('drag previews separately from measured feedback and sends one target only on release', async () => {
  const door = makeDoor({ state: 'stopped', position_200: 80 });
  let version = '0.6.11-dev';
  const ui = loadUi((path, options, fallback) => path === '/status'
    ? ok({ ...status, bus_seen: true, door: { ...door }, version })
    : options.method === 'POST' ? ok({ ok: true, door_revision: 5 }) : fallback(path));
  await settle();
  const panel = ui.element('doorSlats'), line = ui.element('doorTarget');
  const actual = panel.style.transform;
  assert.equal(line.visibility, 'hidden');
  assert.equal(ui.element('doorVersion').textContent, version);
  const versionInk = ui.element('doorVersionLetters');
  assert.equal(versionInk.children.length, version.length);
  const lastDigit = versionInk.children[5].d;
  const start = { isPrimary: true, button: 0, pointerId: 1, clientX: 20, clientY: 150 };
  const move = { ...start, clientY: 116 };
  await ui.fire('doorControl:pointerdown', start);
  await ui.fire('doorControl:pointermove', move);
  await ui.poll();
  assert.equal(ui.element('doorTargetLabel').textContent, '65 %');
  assert.equal(ui.element('message').textContent, '');
  assert.equal(ui.element('doorPct').textContent, '40 %');
  assert.equal(panel.style.transform, actual, 'dragging does not change the reported door position');
  assert.equal(line.visibility, 'visible');
  const target = line.transform;
  assert.notEqual(target, undefined);
  assert.equal(ui.posts().length, 0);
  await ui.fire('doorControl:pointerup', move);
  await ui.fire('doorControl:click', { detail: 1 });
  assert.deepEqual(ui.posts().map(post => Object.fromEntries(post.options.body)),
    [{ command: 'position', position: '65', token: tokenA }]);
  assert.equal(panel.style.transform, actual, 'acknowledgement is not motion feedback');
  assert.equal(line.visibility, 'visible', 'the line stays in place after release');
  assert.equal(ui.element('doorTargetLabel').textContent, '');
  assert.equal(line.transform, target);
  door.state = 'opening'; door.position_200 = 115; await ui.poll();
  assert.equal(ui.element('message').textContent, 'Target 65 % · Opening …');
  ui.frame(220);
  assert.notEqual(panel.style.transform, actual, 'the solid door follows measured feedback');
  assert.equal(line.transform, target, 'reported movement does not move the target');
  door.state = 'stopped'; door.position_200 = 132; await ui.poll();
  assert.equal(ui.element('message').textContent, '');
  assert.equal(line.visibility, 'hidden');
  version = '0.6.12-dev'; await ui.poll();
  assert.equal(ui.element('doorVersion').textContent, version);
  assert.notEqual(versionInk.children[5].d, lastDigit);
});

test('live travel interpolates measured samples and settles at the exact final half percent', async () => {
  const door = makeDoor({ state: 'closed', position_200: 0 });
  const ui = loadUi((path, options, fallback) => path === '/status' ? ok({ ...status, bus_seen: true, door: { ...door } }) : fallback(path));
  await settle(); ui.calls.length = 0;
  const drawn = () => Math.abs(parseFloat(ui.element('doorSlats').style.transform.split(',')[1]));
  ui.frame(750);
  door.state = 'opening'; door.position_200 = 61; await ui.expire(750);
  assert.deepEqual(ui.paths(), ['/status']);
  assert.equal(ui.element('doorPct').textContent, '30.5 %');
  assert.equal(ui.element('message').textContent, 'Opening …');
  assert.equal(drawn(), 0);
  ui.frame(200);
  assert.ok(drawn() > 0 && drawn() < 30.5 * .85, 'the rendered door stays within the measured positions');
  door.state = 'closing'; door.position_200 = 33; await ui.expire(200);
  ui.frame(120);
  assert.equal(drawn(), 30.5 * .85);
  ui.frame(80);
  assert.ok(drawn() < 30.5 * .85 && drawn() > 16.5 * .85, 'the reversal follows the measurements');
  assert.equal(ui.element('message').textContent, 'Closing …');
  door.state = 'closed'; door.position_200 = 0; await ui.expire(200);
  assert.equal(ui.element('message').textContent, '');
  ui.frame(400);
  assert.equal(drawn(), 0);
  assert.deepEqual(ui.paths(), ['/status', '/status', '/status']);
  await ui.expire(200);
  assert.equal(ui.paths().length, 3);
  await ui.expire(750);
  assert.equal(ui.paths().length, 4);
});

test('the displayed door decelerates to a repeated measured stop position', async () => {
  const door = makeDoor({ state: 'closed', position_200: 0 });
  const ui = loadUi((path, options, fallback) => path === '/status' ? ok({ ...status, bus_seen: true, door: { ...door } }) : fallback(path));
  await settle();
  const drawn = () => Math.abs(parseFloat(ui.element('doorSlats').style.transform.split(',')[1]));
  ui.frame(750);
  door.state = 'opening'; door.position_200 = 60; await ui.expire(750);
  ui.frame(200);
  const beforeStop = drawn(), final = 30 * .85;
  door.state = 'stopped'; await ui.expire(200);
  assert.equal(drawn(), beforeStop);
  assert.equal(ui.element('doorPct').textContent, '30 %');
  ui.frame(60);
  const first = drawn();
  ui.frame(60);
  const second = drawn();
  ui.frame(60);
  assert.ok(first > beforeStop && second > first && second < final);
  assert.ok(first - beforeStop > second - first && second - first > drawn() - second);
  assert.equal(drawn(), final);
});

test('pointer cancellation or loss of feedback disarms a drag and blocks the release click', async () => {
  for (const cancel of ['pointercancel', 'offline']) {
    let bus_seen = true;
    const door = makeDoor({ state: 'closed', position_200: 0 });
    const ui = loadUi((path, options, fallback) => path === '/status' ? ok({ ...status, bus_seen, door: { ...door } }) : fallback(path));
    await settle();
    const start = { isPrimary: true, button: 0, pointerId: 1, clientX: 20, clientY: 150 };
    const move = { ...start, clientY: 80 };
    await ui.fire('doorControl:pointerdown', start);
    await ui.fire('doorControl:pointermove', move);
    if (cancel === 'offline') { bus_seen = false; await ui.poll(); }
    else await ui.fire('doorControl:pointercancel', move);
    await ui.fire('doorControl:pointerup', move);
    await ui.fire('doorControl:click', { detail: 1 });
    assert.equal(ui.posts().length, 0);
    assert.equal(ui.element('doorTarget').visibility, 'hidden');
    assert.equal(ui.element('doorTargetLabel').textContent, '');
    if (cancel === 'offline') {
      assert.equal(ui.element('doorPct').textContent, '—');
      assert.equal(ui.element('message').textContent, 'No door feedback');
    } else assert.equal(ui.element('message').textContent, '');
  }
});

test('accessible feedback retains a drive fault until recovery and dismisses a rejected request', async () => {
  const door = makeDoor({ state: 'closed', position_200: 0, error: true });
  const ui = loadUi((path, options, fallback) => path === '/status' ? ok({ ...status, bus_seen: true, door: { ...door } })
    : path === '/motion' ? rejected(409, 'Command rejected') : fallback(path));
  await settle();
  assert.equal(ui.element('doorControl').disabled, true);
  assert.equal(ui.element('message').textContent, 'Garage drive error');
  await ui.fire('doorControl:pointerdown', { isPrimary: true, button: 0, pointerId: 1, clientX: 20, clientY: 150 });
  await ui.fire('doorControl:pointermove', { isPrimary: true, button: 0, pointerId: 1, clientX: 20, clientY: 90 });
  assert.equal(ui.element('doorTarget').visibility, 'hidden');
  await ui.expire(6000); await ui.poll();
  assert.equal(ui.element('message').textContent, 'Garage drive error');
  door.error = false; await ui.poll();
  assert.equal(ui.element('doorControl').disabled, false);
  assert.equal(ui.element('message').textContent, '');
  await ui.fire('doorControl:click');
  assert.equal(ui.element('message').textContent, 'Command rejected');
  await ui.expire(6000);
  assert.equal(ui.element('message').textContent, '');
  assert.equal(ui.posts().length, 1);
});

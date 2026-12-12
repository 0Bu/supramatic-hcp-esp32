// SPDX-License-Identifier: MIT
import assert from 'node:assert/strict';
import test from 'node:test';
import { attachSetupCard, emptySetup, updateSetup, setupPresentation, parseSetupState,
  parseHomeKitSetup, homekitQr, inactiveQr } from '../installer/setup-card.mjs';

const matter = 'MATTER_SETUP payload=MT:Y.K9042C00KA0648G00 manual=34970112332';
const homekit = 'HOMEKIT_SETUP payload=X-HM://0042WQMBXABCD code=246-81-357';
export const stateLine = (values = {}) => {
  const state = { matter: 'commissioning', wifi: 0, saved: 0, paired: 0, confirmed: 0,
    restored: 0, ready: 0, error: 0, ...values };
  return `SETUP_STATE ${Object.entries(state).map(([key, value]) => `${key}=${value}`).join(' ')}`;
};
const ready = { matter: 'awaiting_homekit', wifi: 1, saved: 1, ready: 1 };
const mountCard = () => {
  const elements = new Map();
  const document = { getElementById(id) {
    if (!elements.has(id)) elements.set(id, { hidden: true, textContent: '', innerHTML: '',
      dataset: {}, setAttribute() {}, removeAttribute(name) { delete this[name]; } });
    return elements.get(id);
  } };
  return { elements, card: attachSetupCard(document) };
};

test('USB progress accepts only known, internally consistent device snapshots', () => {
  assert.equal(parseSetupState(stateLine(ready)).ready, true);
  for (const line of [stateLine({ matter: '<img>' }), stateLine({ paired: 2 }),
    stateLine({ confirmed: 1 }), stateLine({ restored: 1 }), stateLine({ ready: 1 }),
    stateLine({ ...ready, error: 1 }), stateLine(ready) + '<script>'])
    assert.equal(parseSetupState(line), null, line);
});
test('HomeKit code must match its native IP garage-door QR payload', () => {
  assert.equal(parseHomeKitSetup(homekit).manual, '246-81-357');
  assert.match(homekitQr('X-HM://0042WQMBXABCD'), /^<svg /);
  for (const line of [homekit + '<img>', homekit.replace('X-HM:', 'https:'),
    homekit.replace('246-81-357', '135-72-468'), homekit.replace('0042WQMBX', '000000000')])
    assert.equal(parseHomeKitSetup(line), null);
  assert.equal(homekitQr('<script>'), '');
});
test('three steps follow real completion, never a scan or a WiFi lease alone', () => {
  let state = updateSetup(emptySetup(), stateLine());
  state = updateSetup(state, matter);
  assert.equal(setupPresentation(state).stage, 1);
  assert.equal(setupPresentation(state).title, 'Setup Matter');
  assert.ok(setupPresentation(state).matterCode);
  state = updateSetup(state, homekit);
  assert.equal(state.homekit, null, 'a premature HomeKit frame cannot activate the code');
  state = updateSetup(state, stateLine({ wifi: 1 }));
  assert.equal(setupPresentation(state).wifiDone, false);
  state = updateSetup(state, 'MATTER_EVENT commissioning_complete');
  assert.equal(state.matter, null);
  assert.equal(setupPresentation(state).stage, 2);
  assert.equal(setupPresentation(state).title, 'Setup WiFi');
  state = updateSetup(state, stateLine({ ...ready, ready: 0 }));
  assert.equal(setupPresentation(state).title, 'Setup HomeKit');
  assert.equal(setupPresentation(state).homekitCode, null);
  state = updateSetup(state, stateLine(ready));
  state = updateSetup(state, homekit);
  assert.equal(setupPresentation(state).stage, 3);
  assert.ok(setupPresentation(state).homekitCode);
  state = updateSetup(state, stateLine({ ...ready, paired: 1 }));
  assert.equal(state.homekit, null);
  assert.equal(setupPresentation(state).complete, false, 'persisted new pairing awaits encrypted HAP');
  state = updateSetup(state, homekit);
  assert.equal(state.homekit, null, 'late code frames cannot revive a paired code');
  state = updateSetup(state, stateLine({ ...ready, paired: 1, confirmed: 1 }));
  assert.equal(setupPresentation(state).complete, true);
  assert.equal(setupPresentation(state).stage, 4);
  assert.equal(updateSetup(state, matter), state, 'a late Matter frame cannot revive a completed code');
});
test('normal Flash and reload reconstruct saved setup without exporting old pairing codes', () => {
  let state = updateSetup(emptySetup(), stateLine({ matter: 'homekit_only', saved: 1,
    paired: 1, restored: 1 }));
  let view = setupPresentation(state);
  assert.ok(view.matterDone && view.homeDone && !view.wifiDone);
  assert.equal(view.stage, 2);
  state = updateSetup(state, stateLine({ ...ready, matter: 'homekit_only', paired: 1, restored: 1 }));
  view = setupPresentation(state);
  assert.ok(view.complete && !view.matterCode && !view.homekitCode);
});
test('failures, disconnect-ready resets and native portal mode never offer unusable codes', () => {
  let state = updateSetup(emptySetup(), matter);
  state = updateSetup(state, stateLine({ matter: 'error', error: 1 }));
  assert.equal(state.matter, null);
  assert.equal(setupPresentation(state).failed, true);
  state = updateSetup(emptySetup(), stateLine({ matter: 'disabled' }));
  assert.equal(setupPresentation(state).stage, 2);
  assert.equal(setupPresentation(state).title, 'Setup WiFi');
  assert.equal(setupPresentation(emptySetup()).visible, true);
});
test('an HTTP startup failure after Matter does not report missing WiFi', () => {
  const elements = new Map();
  const document = { getElementById(id) {
    if (!elements.has(id)) elements.set(id, { hidden: true, textContent: '', innerHTML: '',
      dataset: {}, setAttribute() {}, removeAttribute() {} });
    return elements.get(id);
  } };
  const card = attachSetupCard(document);
  card.line(stateLine({ matter: 'awaiting_homekit', wifi: 1, saved: 1, error: 1 }));
  assert.equal(elements.get('setup-title').textContent, 'Setup HomeKit');
  assert.equal(elements.get('setup-homekit-status').textContent, 'Unavailable');
  assert.equal(elements.has('setup-device-link'), false);
  assert.equal(elements.get('setup-stage').textContent, 'Error');
});
test('completed QR frames stay visible as non-payload glyphs, with masked numeric codes', () => {
  const elements = new Map();
  const document = { getElementById(id) {
    if (!elements.has(id)) elements.set(id, { hidden: true, textContent: '', innerHTML: '',
      dataset: {}, setAttribute() {}, removeAttribute(name) { delete this[name]; } });
    return elements.get(id);
  } };
  const card = attachSetupCard(document);
  assert.equal(elements.get('setup-card').hidden, false);
  card.line(stateLine()); card.line(matter);
  const active = elements.get('setup-matter-qr').innerHTML;
  assert.equal(elements.get('setup-matter-code').textContent, '34970112332');
  card.line(stateLine(ready)); card.line(homekit);
  assert.equal(elements.get('setup-matter-qr').innerHTML, inactiveQr(true));
  assert.notEqual(elements.get('setup-matter-qr').innerHTML, active);
  assert.equal(elements.get('setup-card').hidden, false);
  assert.equal(elements.get('setup-homekit-code').textContent, '246-81-357');
  assert.equal(elements.get('setup-title').textContent, 'Setup HomeKit');
  assert.equal(elements.get('setup-stage').textContent, '3/3');
  card.line(stateLine({ ...ready, paired: 1, confirmed: 1 }));
  assert.equal(elements.get('setup-homekit-qr').innerHTML, inactiveQr(true));
  assert.equal(elements.get('setup-homekit-code').textContent, '•••-••-•••');
  assert.equal(elements.get('setup-card').dataset.state, 'complete');
  assert.equal(elements.get('setup-title').textContent, 'Setup HomeKit');
  assert.equal(elements.get('setup-stage').textContent, 'Complete');
  for (const id of ['setup-step-matter', 'setup-step-wifi', 'setup-step-homekit',
    'setup-detail', 'setup-wifi-status', 'setup-device-link']) assert.equal(elements.has(id), false);
  card.reset();
  assert.equal(elements.get('setup-card').hidden, false);
  assert.equal(elements.get('setup-homekit-code').textContent, '—');
});
test('unchanged snapshots do not repaint or reactivate completed QR codes', () => {
  const line = stateLine({ ...ready, paired: 1, confirmed: 1 });
  const state = updateSetup(emptySetup(), line);
  assert.equal(updateSetup(state, line), state);
  assert.equal(updateSetup(state, 'unrelated device log'), state);
});

test('last fabric removal sets matter closed while preserving saved WiFi and HomeKit card', () => {
  let state = updateSetup(emptySetup(), stateLine(ready));
  state = updateSetup(state, homekit);
  state = updateSetup(state, 'MATTER_EVENT last_fabric_removed; native_homekit_preserved');
  assert.equal(state.device.matter, 'closed');
  assert.equal(state.matterFinished, false);
  assert.ok(state.homekit);
  assert.equal(setupPresentation(state).matterDone, false);
  assert.equal(setupPresentation(state).matterClosed, true);
  assert.equal(setupPresentation(state).stage, 3);
  state = updateSetup(state, stateLine({ matter: 'closed', wifi: 1, saved: 1, ready: 1 }));
  assert.equal(setupPresentation(state).matterDone, false);
  assert.equal(setupPresentation(state).matterClosed, true);
  assert.ok(setupPresentation(state).homekitCode);
  const { elements, card } = mountCard();
  card.line(stateLine({ matter: 'closed', wifi: 1, saved: 1, ready: 1 }));
  assert.equal(elements.get('setup-matter-status').textContent, 'Closed');
});

test('removing the last fabric reopens the Matter step even with HomeKit connected', () => {
  for (const pairing of [{ confirmed: 1 }, { restored: 1 }]) {
    const { card, elements } = mountCard();
    const device = { ...ready, matter: 'active', paired: 1, ...pairing };
    card.line(stateLine(device));
    assert.equal(elements.get('setup-stage').textContent, 'Complete');
    for (const line of ['MATTER_EVENT last_fabric_removed; native_homekit_preserved',
      stateLine({ ...device, matter: 'closed' })]) {
      card.line(line);
      assert.equal(elements.get('setup-stage').textContent, '1/3');
      assert.equal(elements.get('setup-title').textContent, 'Setup Matter');
      assert.equal(elements.get('setup-homekit-status').textContent, 'HomeKit connected');
    }
    card.line(stateLine(device));
    assert.equal(elements.get('setup-stage').textContent, 'Complete');
  }
});

test('clean flash boots to commissioning and active matter transitions cleanly to homekit', () => {
  // Clean flash initial state: matter=commissioning, wifi=0, saved=0
  let state = updateSetup(emptySetup(), stateLine({ matter: 'commissioning', wifi: 0, saved: 0 }));
  let view = setupPresentation(state);
  assert.equal(view.stage, 1);
  assert.equal(view.title, 'Setup Matter');
  assert.equal(view.matterDone, false);

  // Matter setup payload arrives over serial
  state = updateSetup(state, matter);
  view = setupPresentation(state);
  assert.ok(view.matterCode);
  assert.equal(view.matterCode.manual, '34970112332');
  assert.equal(view.matterDone, false);

  // Matter commissioned via BLE, wifi connected, matter becomes active
  state = updateSetup(state, 'MATTER_EVENT commissioning_complete');
  state = updateSetup(state, stateLine({ matter: 'active', wifi: 1, saved: 1, ready: 1 }));
  view = setupPresentation(state);
  assert.equal(view.matterDone, true);
  assert.equal(view.matterCode, null);
  assert.equal(view.wifiDone, true);

  // HomeKit setup payload arrives
  state = updateSetup(state, homekit);
  view = setupPresentation(state);
  assert.equal(view.stage, 3);
  assert.equal(view.title, 'Setup HomeKit');
  assert.ok(view.homekitCode);
  assert.equal(view.homekitCode.manual, '246-81-357');

  // Closed matter on clean flash does not prematurely finish matter
  let closedState = updateSetup(emptySetup(), stateLine({ matter: 'closed', wifi: 0, saved: 0 }));
  let closedView = setupPresentation(closedState);
  assert.equal(closedView.matterDone, false);
});

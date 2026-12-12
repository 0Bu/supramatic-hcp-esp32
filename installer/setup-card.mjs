// SPDX-License-Identifier: MIT
import qrcode from './vendor/qrcode-generator-2.0.4.mjs';
import { parseMatterSetup, matterQr } from './matter-setup.mjs';

export function parseSetupState(text) {
  const match = /^SETUP_STATE matter=(disabled|commissioning|awaiting_homekit|leaving|homekit_only|portal|active|closed|error) wifi=([01]) saved=([01]) paired=([01]) confirmed=([01]) restored=([01]) ready=([01]) error=([01])$/.exec(text);
  if (!match) return null;
  const keys = ['wifi', 'saved', 'paired', 'confirmed', 'restored', 'ready', 'error'];
  const state = { matter: match[1] };
  keys.forEach((key, index) => { state[key] = match[index + 2] === '1'; });
  if ((state.confirmed || state.restored) && !state.paired) return null;
  if (state.ready && (!state.wifi || !state.saved || state.error || state.matter === 'commissioning')) return null;
  return state;
}

function homekitPayload(payload) {
  if (!/^X-HM:\/\/[0-9A-Z]{13}$/.test(payload)) return null;
  const bits = BigInt(Number.parseInt(payload.slice(7, 16), 36));
  if ((bits >> 39n) !== 0n || ((bits >> 31n) & 255n) !== 4n || ((bits >> 27n) & 7n) !== 2n) return null;
  return Number(bits & 0x7ffffffn).toString().padStart(8, '0');
}
export function parseHomeKitSetup(text) {
  const match = /^HOMEKIT_SETUP payload=(X-HM:\/\/[0-9A-Z]{13}) code=([0-9]{3}-[0-9]{2}-[0-9]{3})$/.exec(text);
  if (!match) return null;
  const digits = match[2].replaceAll('-', '');
  if (/^(\d)\1{7}$/.test(digits) || ['12345678', '87654321'].includes(digits)) return null;
  return homekitPayload(match[1]) === digits ? { payload: match[1], manual: match[2] } : null;
}
export function homekitQr(payload) {
  if (!homekitPayload(payload)) return '';
  const qr = qrcode(0, 'M');
  qr.addData(payload, 'Alphanumeric');
  qr.make();
  return qr.createSvgTag({ cellSize: 4, margin: 16, scalable: true });
}

export const emptySetup = () => ({ device: null, matter: null, homekit: null, matterFinished: false, failed: false });
export function updateSetup(previous, text) {
  let next = previous;
  const device = parseSetupState(text);
  const matter = parseMatterSetup(text);
  const homekit = parseHomeKitSetup(text);
  if (device) {
    const matterFinished = device.matter !== 'commissioning' && device.matter !== 'closed' && (device.saved || device.paired ||
      ['awaiting_homekit', 'leaving', 'active'].includes(device.matter));
    next = { ...previous, device, matterFinished, failed: device.error || device.matter === 'error' };
    if (matterFinished || device.matter === 'closed' || next.failed) next.matter = null;
    if (device.paired || !device.ready || next.failed) next.homekit = null;
  } else if (matter && !previous.matterFinished && !previous.failed) {
    next = { ...previous, matter };
  } else if (homekit && previous.device?.ready && !previous.device.paired && !previous.failed) {
    next = { ...previous, homekit };
  } else if (text === 'MATTER_EVENT commissioning_complete') {
    next = { ...previous, matter: null, matterFinished: true };
  } else if (text === 'MATTER_EVENT last_fabric_removed; native_homekit_preserved') {
    next = { ...previous, matter: null, matterFinished: false,
      device: previous.device ? { ...previous.device, matter: 'closed' } : null };
  } else if (/^SETUP_RECOVERY homekit=stopped /.test(text)) {
    next = { ...previous, matter: null, homekit: null, failed: true };
  }
  return JSON.stringify(next) === JSON.stringify(previous) ? previous : next;
}

// This decorative glyph contains no encoded payload. Completed codes are removed, not blurred.
export function inactiveQr(done) {
  const mark = done ? '<path d="m72 96 16 16 32-36"/>'
    : '<rect x="80" y="88" width="32" height="28" rx="5"/><path d="M86 88v-9a10 10 0 0 1 20 0v9"/>';
  return `<svg viewBox="0 0 192 192" aria-hidden="true" fill="none" xmlns="http://www.w3.org/2000/svg"><g stroke="currentColor" stroke-width="7" opacity=".16"><rect x="22" y="22" width="42" height="42" rx="5"/><rect x="128" y="22" width="42" height="42" rx="5"/><rect x="22" y="128" width="42" height="42" rx="5"/><path d="M84 22h20v22H84zm44 106h18v18h-18zm24 24h18v18h-18zM22 84h18v18H22zm62 66v20h20v-20m46-66h20v20h-20"/></g><circle cx="96" cy="96" r="35" fill="var(--card)"/><g stroke="currentColor" stroke-width="5" stroke-linecap="round" stroke-linejoin="round">${mark}</g></svg>`;
}

export function setupPresentation(state) {
  const device = state.device;
  const matterSkipped = Boolean(device && ['disabled', 'portal'].includes(device.matter));
  const matterClosed = device?.matter === 'closed';
  const matterDone = state.matterFinished || matterSkipped;
  const wifiDone = Boolean(device?.ready && !state.failed);
  const wifiConnected = Boolean(device?.wifi && device?.saved);
  const paired = Boolean(device?.paired);
  const homeDone = Boolean(paired && (device.confirmed || device.restored));
  const complete = matterDone && wifiDone && homeDone;
  const commissioning = device?.matter === 'commissioning' && !state.matterFinished;
  const stage = commissioning || (matterClosed && homeDone) ? 1 : complete ? 4 : wifiDone || wifiConnected ? 3 : matterDone || device?.wifi ? 2 : 1;
  const title = ['Setup Matter', 'Setup WiFi', 'Setup HomeKit'][Math.min(stage, 3) - 1];
  return { visible: true, stage, title, complete,
    failed: state.failed, wifiDone, wifiConnected, paired, homeDone, matterDone, matterSkipped, matterClosed,
    matterCode: !matterDone && !matterClosed && !state.failed ? state.matter : null,
    homekitCode: wifiDone && !paired && !state.failed ? state.homekit : null };
}

export function attachSetupCard(document) {
  const el = id => document.getElementById(id);
  let state = emptySetup();
  const render = () => {
    const view = setupPresentation(state);
    el('setup-card').hidden = !view.visible;
    el('setup-card').dataset.state = view.failed ? 'error' : view.complete ? 'complete' : 'active';
    el('setup-stage').textContent = !state.device && !state.matter && !view.failed ? 'USB disconnected' : view.failed ? 'Error' : view.complete ? 'Complete' : `${view.stage}/3`;
    el('setup-title').textContent = view.title;
    for (const [key, code, done, qr] of [['matter', view.matterCode, view.matterDone, matterQr],
      ['homekit', view.homekitCode, view.paired, homekitQr]]) {
      const frame = el(`setup-${key}-qr`);
      frame.dataset.state = done ? 'done' : code ? 'active' : 'waiting';
      frame.innerHTML = code ? qr(code.payload) : inactiveQr(done);
      frame.setAttribute('aria-label', done ? `${key} setup completed` : code ? `${key} setup QR code` : `${key} code not available yet`);
      el(`setup-${key}-code`).textContent = code ? code.manual : done ? key === 'homekit' ? '•••-••-•••' : '•••••••••••' : '—';
      el(`setup-${key}-status`).textContent = done ? key === 'homekit' ? view.homeDone ? 'HomeKit connected' : 'Pairing saved' : view.matterSkipped ? 'Not required' : 'Complete'
        : code ? 'Ready' : key === 'homekit' ? view.failed ? 'Unavailable' : view.wifiConnected ? 'Preparing…' : 'Pending WiFi' : view.matterClosed ? 'Closed' : 'Waiting';
    }
  };
  const reset = () => { state = emptySetup(); render(); };
  const line = text => { const next = updateSetup(state, text); if (next !== state) { state = next; render(); } };
  reset();
  return { line, reset };
}

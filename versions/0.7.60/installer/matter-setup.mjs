// SPDX-License-Identifier: AGPL-3.0-only
import qrcode from './vendor/qrcode-generator-2.0.4.mjs';

// USB text is untrusted. Only bounded onboarding data and the fixed project URL become UI.
export const DEVICE_UI_URL = 'http://supramatic-hcp-esp32.local/';
export function parseMatterSetup(line) {
  const match = /^MATTER_SETUP payload=(MT:[0-9A-Z.\- $%*+/:]{10,110}) manual=([0-9]{11}|[0-9]{21})$/.exec(line);
  return match ? { payload: match[1], manual: match[2] } : null;
}
export function parseLanAddress(line) {
  return line === `SETUP_LAN url=${DEVICE_UI_URL}` ? DEVICE_UI_URL : '';
}
export function matterQr(payload) {
  if (!parseMatterSetup(`MATTER_SETUP payload=${payload} manual=12345678901`)) return '';
  const qr = qrcode(0, 'M');
  qr.addData(payload, 'Alphanumeric');
  qr.make();
  return qr.createSvgTag({ cellSize: 4, margin: 16, scalable: true });
}
// The setup card owns QR presentation. The console retains raw device lines and the UI link.
export function renderMatterLogLine(text, row) {
  const address = parseLanAddress(text);
  if (!address) return;
  const link = row.ownerDocument.createElement('a');
  link.className = 'matter-log-link';
  link.href = address;
  link.target = '_blank';
  link.rel = 'noopener noreferrer';
  link.textContent = `Open device: ${address}\n`;
  row.append(link);
}

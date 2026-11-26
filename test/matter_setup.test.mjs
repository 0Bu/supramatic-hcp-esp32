// SPDX-License-Identifier: AGPL-3.0-only
import assert from 'node:assert/strict';
import test from 'node:test';
import fs from 'node:fs';
import crypto from 'node:crypto';
import { parseMatterSetup, parseLanAddress, matterQr, renderMatterLogLine } from '../installer/matter-setup.mjs';
const setup = 'MATTER_SETUP payload=MT:Y.K9042C00KA0648G00 manual=34970112332';
test('USB setup parsing rejects markup, foreign URLs, overlong codes and malformed addresses', () => {
  assert.equal(parseMatterSetup(setup).manual, '34970112332');
  for (const line of [setup + '<img>', setup.replace('MT:', 'https://'), setup.replace('34970112332', '123'),
                      setup.replace('MT:', 'MT:<script>')]) assert.equal(parseMatterSetup(line), null);
  assert.equal(parseLanAddress('SETUP_LAN url=http://supramatic-hcp-esp32.local/'),
    'http://supramatic-hcp-esp32.local/');
  for (const value of ['http://192.0.2.25/', 'http://example.com/', 'http://127.0.0.1/?evil',
                       'javascript:alert(1)', 'http://supramatic-hcp-esp32.local.evil/',
                       'http://supramatic-hcp-esp32-123456.local/',
                       'http://supramatic-hcp-esp32.local/?token=evil'])
    assert.equal(parseLanAddress(`SETUP_LAN url=${value}`), '');
  assert.match(matterQr(parseMatterSetup(setup).payload), /^<svg /);
  assert.equal(matterQr('<img src=x>'), '');
});
test('the console keeps the fixed UI link while QR presentation belongs to the setup card', () => {
  const document = { createElement(tagName) {
    return { tagName, ownerDocument: document, children: [], textContent: '', attributes: {},
      setAttribute(key, value) { this.attributes[key] = value; },
      append(node) { this.children.push(node); this.textContent += node.textContent; } };
  } };
  const row = document.createElement('span');
  row.textContent = `${setup}\n`;
  renderMatterLogLine(setup, row);
  assert.equal(row.children.length, 0);
  const lan = document.createElement('span');
  renderMatterLogLine('SETUP_LAN url=http://supramatic-hcp-esp32.local/', lan);
  assert.equal(lan.children[0].tagName, 'a');
  assert.equal(lan.children[0].href, 'http://supramatic-hcp-esp32.local/');
  assert.equal(lan.children[0].rel, 'noopener noreferrer');
  const disabled = document.createElement('span');
  renderMatterLogLine('MATTER_MODE state=homekit_only', disabled);
  assert.equal(disabled.children.length, 0);
  for (const text of [setup + '<img>', 'SETUP_LAN url=javascript:alert(1)', 'unrelated log']) {
    const plain = document.createElement('span');
    renderMatterLogLine(text, plain);
    assert.equal(plain.children.length, 0);
  }
});
test('the installer QR renderer is the unchanged, already-pinned dependency', () => {
  const bytes = fs.readFileSync(new URL('../installer/vendor/qrcode-generator-2.0.4.mjs', import.meta.url));
  assert.equal(crypto.createHash('sha256').update(bytes).digest('hex'),
    'ea91d7118a5395289170da848b7c6758b996163bfbccf312591ab65a4911b7c0');
});

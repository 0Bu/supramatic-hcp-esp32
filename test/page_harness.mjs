// SPDX-License-Identifier: MIT
// Runs a delivered device page's script in a DOM/fetch adapter, following Tesla web_ui_http.test.mjs.
import assert from 'node:assert/strict';
import fs from 'node:fs';
import vm from 'node:vm';

export const ok = data => ({ ok: true, status: 200, json: async () => data });
export const rejected = (status, message) => ({ ok: false, status, json: async () => ({ message }) });
export const settle = () => new Promise(resolve => setImmediate(resolve));

export function readPage(name) {
  const html = fs.readFileSync(new URL(`../main/www/${name}`, import.meta.url), 'utf8');
  const openTag = '<script>';
  const closeTag = '</script>';
  const start = html.indexOf(openTag);
  assert.notEqual(start, -1, `${name} has no inline ${openTag} block`);
  const bodyStart = start + openTag.length;
  const end = html.indexOf(closeTag, bodyStart);
  assert.notEqual(end, -1, `${name} has no closing ${closeTag} tag`);
  return { html, source: html.slice(bodyStart, end) };
}

// defaultResponse(path) answers every fetch the handler does not take over; `globals` adds what
// other scripts of the page would define.
export function loadPage(name, defaultResponse, handler, globals = {}) {
  const { html, source } = readPage(name);
  const markup = new Map();
  for (const [, attributes, id] of html.matchAll(/<\w+\s([^>]*?\bid="([^"]+)"[^>]*)>/g))
    markup.set(id, { disabled: /\bdisabled\b/.test(attributes), hidden: /\bhidden\b/.test(attributes) });
  const elements = new Map(), listeners = new Map(), timers = new Map(), intervals = [], calls = [];
  let sequence = 0, document;
  function append(child) { child.parentElement = this; }
  const element = id => {
    assert.ok(markup.has(id), `${name} has no element #${id}`);
    if (!elements.has(id)) {
      const attributes = new Map(), style = new Map(), pointers = new Set();
      elements.set(id, {
        value: '', textContent: '', open: false, parentElement: document.body, ...markup.get(id),
        style: { getPropertyValue: key => style.get(key), setProperty: (key, value) => style.set(key, value) },
        append,
        addEventListener(event, fn) { listeners.set(id + ':' + event, fn); },
        hasAttribute(key) { return attributes.has(key); },
        getAttribute(key) { return attributes.get(key) ?? null; },
        setAttribute(key, value) { attributes.set(key, value); },
        removeAttribute(key) { attributes.delete(key); },
        focus() { document.activeElement = this; listeners.get(id + ':focus')?.(); },
        select() {},
        showModal() { this.open = true; },
        close() { this.open = false; listeners.get(id + ':close')?.(); },
        getBoundingClientRect() { return { height: 184 }; },
        setPointerCapture(pointer) { pointers.add(pointer); },
        releasePointerCapture(pointer) { pointers.delete(pointer); },
        hasPointerCapture(pointer) { return pointers.has(pointer); }
      });
    }
    return elements.get(id);
  };
  document = { hidden: false, activeElement: null, body: { append }, documentElement: { lang: '' }, getElementById: element,
    querySelectorAll(selector) {
      const datasetKey = { '[data-i18n]': 'i18n', '[data-i18n-aria-label]': 'i18nAriaLabel' }[selector];
      assert.ok(datasetKey, `Unsupported selector ${selector}`);
      const attribute = selector.slice(1, -1);
      const tags = html.matchAll(new RegExp(`<\\w+\\s([^>]*\\s?${attribute}="([^"]+)"[^>]*)>`, 'g'));
      return Array.from(tags, ([, attributes, value]) => {
        const id = attributes.match(/\bid="([^"]+)"/)?.[1];
        const label = id ? element(id) : { setAttribute() {} };
        label.dataset = { ...label.dataset, [datasetKey]: value };
        return label;
      });
    },
    addEventListener(event, fn) { listeners.set('document:' + event, fn); } };
  const context = {
    document,
    window: { matchMedia: () => ({ matches: false }),
      addEventListener(event, fn) { listeners.set('window:' + event, fn); } },
    fetch: async (path, options) => {
      calls.push({ path, options });
      return handler ? handler(path, options, defaultResponse) : defaultResponse(path);
    },
    setTimeout(fn, ms) { assert.ok(Number.isInteger(ms)&&((ms>0&&ms<=2001)||[3000,10000,330000].includes(ms))); timers.set(++sequence, {fn,ms}); return sequence; },
    clearTimeout(id) { timers.delete(id); },
    setInterval(fn, ms) { assert.equal(ms, 3000); intervals.push(fn); },
    AbortController, TextEncoder, URLSearchParams, performance, ...globals
  };
  vm.createContext(context);
  vm.runInContext(source, context, { filename: `main/www/${name}` });
  return { html, element, calls, timers,
    async setHidden(hidden) {
      document.hidden=hidden;
      listeners.get('document:visibilitychange')();
      await settle();
    },
    async poll() { await intervals[0](); await settle(); },
    async fire(key, properties = {}) {
      listeners.get(key)({ preventDefault() {}, ...properties });
      await settle();
    },
    async expire(delay) {
      for (const [id,{fn,ms}] of [...timers]) {
        if(delay!==undefined&&delay!==ms)continue;
        timers.delete(id);fn();
      }
      await settle();
    },
    paths() { return calls.map(c => c.path); },
    posts() { return calls.filter(c => c.options.method === 'POST'); }
  };
}

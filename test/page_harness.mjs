// SPDX-License-Identifier: MIT
// Runs a delivered device page's script in a DOM/fetch adapter, following Tesla web_ui_http.test.mjs.
import assert from 'node:assert/strict';
import fs from 'node:fs';
import vm from 'node:vm';

export const ok = data => ({ ok: true, status: 200, json: async () => data });
export const rejected = (status, message) => ({ ok: false, status, json: async () => ({ message }) });
export const settle = async () => { for (let i = 0; i < 40; i++) await Promise.resolve(); };

export function readPage(name) {
  const html = fs.readFileSync(new URL(`../main/www/${name}`, import.meta.url), 'utf8');
  return { html, source: html.match(/<script>([\s\S]*?)<\/script>/)[1] };
}

// defaultResponse(path) answers every fetch the handler does not take over; `globals` adds what
// other scripts of the page would define.
export function loadPage(name, defaultResponse, handler, globals = {}) {
  const { html, source } = readPage(name);
  const markup = new Map();
  for (const [, attributes, id] of html.matchAll(/<\w+\s([^>]*?\bid="([^"]+)"[^>]*)>/g))
    markup.set(id, { disabled: /\bdisabled\b/.test(attributes), hidden: /\bhidden\b/.test(attributes) });
  const elements = new Map(), listeners = new Map(), timers = new Map(), frames = new Map();
  const intervals = [], calls = [], confirms = [];
  let sequence = 0, confirmAnswer = true, animationTime = 0;
  const element = id => {
    assert.ok(markup.has(id), `${name} has no element #${id}`);
    if (!elements.has(id)) {
      const style = new Map();
      elements.set(id, {
        value: '', textContent: '', innerHTML: '', open: false, dataset: {}, ...markup.get(id),
        style: {
          getPropertyValue(key) { return this[key] ?? style.get(key); },
          setProperty(key, value) { this[key] = value; style.set(key, value); }
        },
        hasAttribute(key) { return key in this && this[key] !== undefined; },
        getAttribute(key) { return this[key] ?? null; },
        setAttribute(key, value) { this[key] = value; },
        removeAttribute(key) { delete this[key]; },
        replaceChildren(...children) { this.children = children; },
        getBoundingClientRect() { return { height: 200 }; },
        setPointerCapture() {},
        releasePointerCapture() {},
        hasPointerCapture() { return false; },
        contains(other) { return other === this; },
        focus() {},
        select() {},
        showModal() { this.open = true; },
        close() { this.open = false; },
        addEventListener(event, fn) { listeners.set(id + ':' + event, fn); }
      });
    }
    return elements.get(id);
  };
  const context = {
    document: {
      hidden: false,
      getElementById: element,
      createElementNS(namespaceURI, localName) {
        return { namespaceURI, localName, textContent: '', setAttribute(key, value) { this[key] = value; } };
      },
      addEventListener(event, fn) { listeners.set('document:' + event, fn); }
    },
    window: {
      matchMedia() { return { matches: false, addEventListener() {} }; },
      addEventListener(event, fn) { listeners.set('window:' + event, fn); }
    },
    fetch: async (path, options) => {
      calls.push({ path, options });
      return handler ? handler(path, options, defaultResponse) : defaultResponse(path);
    },
    setTimeout(fn, ms) { timers.set(++sequence, { fn, ms }); return sequence; },
    clearTimeout(id) { timers.delete(id); },
    setInterval(fn, ms) { assert.equal(ms, 3000); intervals.push(fn); },
    confirm(text) { confirms.push(text); return confirmAnswer; },
    requestAnimationFrame(fn) { frames.set(++sequence, fn); return sequence; },
    cancelAnimationFrame(id) { frames.delete(id); },
    AbortController, TextEncoder, URLSearchParams, performance: { now: () => animationTime }, ...globals
  };
  vm.createContext(context);
  vm.runInContext(source, context, { filename: `main/www/${name}` });
  return {
    html, element, calls, timers, confirms,
    answer(value) { confirmAnswer = value; },
    async poll() { await intervals[0](); await settle(); },
    advance(ms) { animationTime += ms; },
    frame(ms) {
      animationTime += ms;
      const queued = [...frames.values()];
      frames.clear();
      for (const fn of queued) fn(animationTime);
    },
    async fire(key, props) { const event = { preventDefault() {}, ...props }; listeners.get(key)(event); await settle(); },
    async expire(ms) {
      for (const [id, timer] of [...timers]) {
        if (!timers.has(id) || (ms !== undefined && timer.ms !== ms)) continue;
        timers.delete(id);
        timer.fn();
      }
      await settle();
    },
    paths() { return calls.map(c => c.path); },
    posts() { return calls.filter(c => c.options?.method === 'POST'); }
  };
}

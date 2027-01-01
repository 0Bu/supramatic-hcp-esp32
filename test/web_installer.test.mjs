import { emptySetup, updateSetup, setupPresentation } from '../installer/setup-card.mjs';
// Installer module tests: offer integrity, serial-port ownership, probe/flash/monitor lifecycles,
// the device check and the page.
import assert from "node:assert/strict";
import fs from "node:fs";
import test from "node:test";
import { createHash, webcrypto } from "node:crypto";
import {
  EspSerialFlasher,
  WebSerialTransport
} from "../installer/esp-serial-flasher.mjs";
import {
  acquireSerialPortLease, forgetSerialPort, releaseSerialPortLease, serialPortLease
} from "../installer/serial-port-release.mjs";

import {
  attachWebInstaller,
  combinedProgress,
  describeSerialConnection,
  detectedSerialType,
  fetchFirmwareParts,
  fetchOfferPart,
  flashDevice as flashCheckedDevice,
  hardwareBoard,
  inspectInstalledFirmware,
  loadFirmwareOffer,
  md5Hex,
  otaSequenceCrc,
  parseAppDescription,
  parsePartitionTable,
  partitionTableLength,
  probeDevice,
  resetToUserFirmware,
  selectBootPartition,
  serialLogLevel,
  selectManifestBuild,
  splitSerialChunk,
  stripSerialAnsi
} from "../installer/web-installer.mjs";

const TEST_MAC = "02:00:00:00:00:01";
const flashDevice = (options) => flashCheckedDevice({
  expectedMac: TEST_MAC, boardConfirmed: true, ...options
});

const APP_NAME = "supramatic-hcp-esp32.bin";
const OFFICIAL_PARTS = [
  { path: "supramatic-hcp-esp32-web-bootloader.bin", offset: 0, size: 0x6000 },
  { path: "supramatic-hcp-esp32-web-partition-table.bin", offset: 0x8000, size: 0xc00 },
  { path: "supramatic-hcp-esp32-web-ota_data_initial.bin", offset: 0x20000, size: 0x2000 },
  { path: APP_NAME, offset: 0x80000, size: 0x21000 }
];
const digest = (data) => createHash("sha256").update(data).digest("hex");

// partitions.csv in the ESP-IDF entry format; the entries match gen_esp32part.py output byte for byte
// (checked against build/homekit/partition_table/partition-table.bin), padded like that file.
const PARTITION_TYPES = { app: 0, data: 1 };
const PARTITION_SUBTYPES = { nvs: 0x02, ota: 0x00, phy: 0x01, coredump: 0x03, ota_0: 0x10, ota_1: 0x11 };
function partitionRows() {
  return fs.readFileSync(new URL("../partitions.csv", import.meta.url), "utf8").split("\n")
    .map((raw) => raw.trim()).filter((line) => line && !line.startsWith("#"))
    .map((line) => line.split(",").map((field) => field.trim()));
}
function partitionTableBytes(rows = partitionRows()) {
  const table = Buffer.alloc(0xc00, 0xff);
  rows.forEach(([name, type, subtype, offset, size], index) => {
    const at = index * 32;
    table.writeUInt16LE(0x50aa, at);
    table[at + 2] = PARTITION_TYPES[type];
    table[at + 3] = PARTITION_SUBTYPES[subtype];
    table.writeUInt32LE(Number(offset), at + 4);
    table.writeUInt32LE(Number(size), at + 8);
    table.fill(0, at + 12, at + 32);
    table.write(name, at + 12, 16, "latin1");
  });
  return table;
}
const PARTITION_TABLE = partitionTableBytes();

// esp_image_header_t and the first segment header, then esp_app_desc_t (magic, version, project_name).
function appHead(project = "supramatic-hcp-esp32", version = "1.2.3") {
  const head = Buffer.alloc(0x100, 0);
  head[0] = 0xe9;
  head.writeUInt32LE(0xabcd5432, 0x20);
  head.write(version, 0x30, 32, "latin1");
  head.write(project, 0x50, 32, "latin1");
  return head;
}

// esp_ota_select_entry_t; state 2 is ESP_OTA_IMG_VALID.
function otadataEntry(sequence, state = 2, crc = otaSequenceCrc(sequence)) {
  const entry = Buffer.alloc(32, 0xff);
  entry.writeUInt32LE(sequence, 0);
  entry.writeUInt32LE(state, 24);
  entry.writeUInt32LE(crc, 28);
  return entry;
}

// Sparse flash contents for readFlash; anything not listed reads as erased.
function flashImage(regions = { 0x8000: PARTITION_TABLE, 0x80000: appHead() }) {
  return (offset, length) => {
    const bytes = new Uint8Array(length).fill(0xff);
    for (const [start, data] of Object.entries(regions)) {
      for (let index = 0; index < data.length; index++) {
        const at = Number(start) + index - offset;
        if (at >= 0 && at < length) bytes[at] = data[index];
      }
    }
    return bytes;
  };
}
const INSTALLED_FLASH = flashImage();

function firmwareFixture(version = "1.2.3", byte = 0xa5) {
  const payloads = new Map(OFFICIAL_PARTS.map((part, index) =>
    [part.path, part.offset === 0x8000 ? Buffer.from(PARTITION_TABLE) : Buffer.alloc(part.size, (byte + index) & 0xff)]
  ));
  const document = {
    name: "supramatic-hcp-esp32",
    version,
    board: "atoms3_lite_a131",
    provenance: { app_sha256: digest(payloads.get(APP_NAME)) },
    new_install_prompt_erase: true,
    builds: [{ chipFamily: "ESP32-S3", parts: OFFICIAL_PARTS.map(({ path, offset }) => ({ path, offset })) }]
  };
  const index = {
    schema_version: 1,
    manifest_sha256: "",
    artifacts: Array.from(payloads, ([path, data]) => ({ path, size: data.length, sha256: digest(data) }))
  };
  const fixture = {
    document, index, payloads, seen: [],
    refresh() {
      this.rawManifest = Buffer.from(JSON.stringify(document));
      index.manifest_sha256 = digest(this.rawManifest);
      this.rawIndex = Buffer.from(JSON.stringify(index));
      return this;
    },
    async fetch(url, options) {
      fixture.seen.push({ url, options });
      const name = new URL(url).pathname.split("/").at(-1);
      const data = name === "manifest.json" ? fixture.rawManifest :
        name === "artifacts.json" ? fixture.rawIndex : payloads.get(name);
      return {
        ok: Boolean(data), status: data ? 200 : 404, url, redirected: false,
        body: new ReadableStream({
          start(controller) {
            if (data) controller.enqueue(Uint8Array.from(data));
            controller.close();
          }
        }),
        async arrayBuffer() { throw new Error("bulk body consumption must never be used"); }
      };
    },
    load(manifestUrl = "https://example.test/dev/manifest.json") {
      return loadFirmwareOffer({ manifestUrl, fetchImpl: fixture.fetch, cryptoImpl: webcrypto });
    }
  };
  return fixture.refresh();
}

const manifest = {
  version: "1.2.3",
  builds: [
    { chipFamily: "ESP32-S3", serialType: "cdc", parts: [{ path: "cdc.bin", offset: 0x1000 }] },
    { chipFamily: "ESP32-S3", serialType: "uart", parts: [{ path: "uart.bin", offset: 0x1000 }] },
    { chipFamily: "ESP32-C3", parts: [{ path: "fallback.bin", offset: 0 }] }
  ]
};

test("native Espressif USB ports select the CDC build and UART bridges select UART", () => {
  const cdcInfo = { usbVendorId: 0x303a, usbProductId: 0x1001 };
  const uartInfo = { usbVendorId: 0x1a86, usbProductId: 0x55d3 };

  assert.equal(detectedSerialType(cdcInfo), "cdc");
  assert.equal(detectedSerialType(uartInfo), "uart");
  assert.equal(describeSerialConnection(cdcInfo), "USB Serial/JTAG");
  assert.equal(describeSerialConnection(uartInfo), "USB UART");
  assert.equal(selectManifestBuild(manifest, "ESP32-S3", cdcInfo).serialType, "cdc");
  assert.equal(selectManifestBuild(manifest, "ESP32-S3", uartInfo).serialType, "uart");
  assert.equal(selectManifestBuild(manifest, "ESP32-C3", cdcInfo).parts[0].path, "fallback.bin");
  assert.equal(selectManifestBuild(manifest, "ESP32", cdcInfo), undefined);
});

test("multi-part progress is weighted by each uncompressed image size", () => {
  const files = [
    { data: new Uint8Array(4), address: 0 },
    { data: new Uint8Array(6), address: 4 }
  ];
  assert.equal(combinedProgress(files, 0, 2, 4), 20);
  assert.equal(combinedProgress(files, 1, 0, 6), 40);
  assert.equal(combinedProgress(files, 1, 3, 6), 70);
  assert.equal(combinedProgress(files, 1, 6, 6), 100);
});

test("verified firmware parts stay in their feed directory and preserve canonical offsets", async () => {
  const fixture = firmwareFixture();
  const offer = await fixture.load();
  const parts = await fetchFirmwareParts(offer.manifest.builds[0], offer, fixture.fetch);

  assert.deepEqual(parts.map((part) => part.address), OFFICIAL_PARTS.map((part) => part.offset));
  assert.deepEqual(parts.map((part) => digest(part.data)), offer.artifacts.map((entry) => entry.sha256));
  assert.equal(fixture.seen.length, 6);
  for (const request of fixture.seen) {
    assert.ok(request.url.startsWith("https://example.test/dev/"));
    assert.equal(request.options.cache, "no-store");
    assert.equal(request.options.redirect, "error");
    assert.ok(request.options.signal instanceof AbortSignal);
  }
  assert.equal(Object.isFrozen(offer), true);
  assert.equal(Object.isFrozen(offer.manifest.builds[0].parts[0]), true);
  assert.equal(Object.isFrozen(offer.artifacts[0]), true);
  assert.throws(() => { offer.manifest.version = "9.9.9"; }, TypeError);
});

test("a versioned Pages installer resolves every part inside its project subdirectory", async () => {
  const directory = "https://example.test/supramatic-hcp-esp32/versions/0.7.57-dev/installer/";
  const fixture = firmwareFixture();
  const offer = await fixture.load(directory + "manifest.json");
  await fetchFirmwareParts(offer.manifest.builds[0], offer, fixture.fetch);
  assert.deepEqual(fixture.seen.map(({url}) => url),
    ["manifest.json", "artifacts.json", ...OFFICIAL_PARTS.map(({path}) => path)].map(path => directory + path));
});

test("official offers reject invalid target, geometry and artifact bindings", async (t) => {
  const cases = [
    ["wrong target", (f) => { f.document.builds[0].chipFamily = "ESP32-C3"; }],
    ["wrong offset", (f) => { f.document.builds[0].parts[3].offset = 0x400000; }],
    ["substituted bootloader", (f) => {
      f.document.builds[0].parts[0].path = "replacement.bin";
      f.index.artifacts.push({ ...f.index.artifacts[0], path: "replacement.bin" });
    }],
    ["missing application", (f) => { f.document.builds[0].parts.pop(); }],
    ["duplicate flash part", (f) => { f.document.builds[0].parts[3] = { ...f.document.builds[0].parts[0] }; }],
    ["unindexed part", (f) => { f.index.artifacts.shift(); }],
    ["duplicate artifact", (f) => { f.index.artifacts.push({ ...f.index.artifacts[0] }); }],
    ["duplicate build", (f) => { f.document.builds.push(structuredClone(f.document.builds[0])); }],
    ["erase sector overlap", (f) => {
      f.index.artifacts[0].size = 0x8001;
      const parts = f.document.builds[0].parts;
      [parts[0], parts[1]] = [parts[1], parts[0]];
    }],
    ["missing board", (f) => { delete f.document.board; }],
    ["unsupported board", (f) => { f.document.board = "other"; }],
    ["NVS boundary", (f) => { f.index.artifacts[1].size = 0x1001; }],
    ["PHY data boundary", (f) => { f.index.artifacts[2].size = 0x2001; }],
    ["application slot boundary", (f) => { f.index.artifacts[3].size = 0x380001; }],
    ["application provenance", (f) => { f.document.provenance.app_sha256 = "0".repeat(64); }],
    ["unsafe root path", (f) => { f.index.artifacts[0].path = "/bootloader.bin"; }],
    ["unsafe parent path", (f) => { f.index.artifacts[0].path = "../bootloader.bin"; }],
    ["foreign URL", (f) => { f.document.builds[0].parts[0].path = "https://foreign.test/bootloader.bin"; }],
    ["invalid size", (f) => { f.index.artifacts[0].size = true; }],
    ["invalid hash", (f) => { f.index.artifacts[0].sha256 = "X".repeat(64); }]
  ];
  for (const [name, mutate] of cases) {
    await t.test(name, async () => {
      const fixture = firmwareFixture();
      mutate(fixture);
      fixture.refresh();
      await assert.rejects(fixture.load(), { name: "FirmwareIntegrityError" });
      assert.equal(fixture.seen.length, 2, "invalid metadata must fail before binary downloads");
    });
  }
});

test("offer loading rejects stale indexes, duplicate JSON keys, redirects and missing WebCrypto", async () => {
  const fixture = firmwareFixture();
  fixture.rawIndex = Buffer.from(JSON.stringify({ ...fixture.index, manifest_sha256: "0".repeat(64) }));
  await assert.rejects(fixture.load(), /does not match the displayed firmware manifest/);
  fixture.refresh();
  fixture.rawManifest = Buffer.from(fixture.rawManifest.toString().replace('"version":"1.2.3"', '"version":"1.2.3","version":"9.9.9"'));
  await assert.rejects(fixture.load(), /duplicate metadata key version/);
  fixture.refresh();
  fixture.rawIndex = Buffer.from(fixture.rawIndex.toString().replace('"schema_version":1', '"schema_version":1,"schema_version":1'));
  await assert.rejects(fixture.load(), /duplicate metadata key schema_version/);

  for (const redirected of [true, false]) {
    const clean = firmwareFixture();
    await assert.rejects(loadFirmwareOffer({
      manifestUrl: "https://example.test/dev/manifest.json", cryptoImpl: webcrypto,
      fetchImpl: async (url, options) => ({
        ...await clean.fetch(url, options),
        redirected,
        url: redirected ? url : "https://example.test/manifest.json"
      })
    }), /changed location/);
  }
  await assert.rejects(loadFirmwareOffer({ manifestUrl: "https://example.test/manifest.json", cryptoImpl: {} }),
    { name: "FirmwareVerificationUnavailableError" });
  await assert.rejects(firmwareFixture().load("http://example.test/manifest.json"), /HTTPS feed directory/);
  for (const host of ["localhost:8765", "127.0.0.1:8765", "[::1]:8765"]) {
    const offer = await firmwareFixture().load(`http://${host}/manifest.json`);
    assert.equal(offer.manifest.name, "supramatic-hcp-esp32");
  }
  await assert.rejects(firmwareFixture().load("http://localhost.example.test/manifest.json"), /HTTPS feed directory/);
  assert.equal((await firmwareFixture("0.2.10-setup").load()).manifest.version, "0.2.10-setup");
  await assert.rejects(firmwareFixture("0.2.10 setup").load(), { name: "FirmwareIntegrityError" });
});

test("all byte drift fails before explicit erase or sparse write, including a stale displayed version", async (t) => {
  const cases = [
    ["version A offer and version B bytes", (f) => {
      const newer = firmwareFixture("1.2.4", 0xb5);
      for (const [name, data] of newer.payloads) f.payloads.set(name, data);
    }],
    ["bootloader corruption", (f) => { f.payloads.get(OFFICIAL_PARTS[0].path)[0] ^= 1; }],
    ["application corruption", (f) => { f.payloads.get(APP_NAME)[0] ^= 1; }],
    ["truncated partition", (f) => { f.payloads.set(OFFICIAL_PARTS[1].path, f.payloads.get(OFFICIAL_PARTS[1].path).subarray(0, -1)); }],
    ["root/dev substitution", (_f, response) => { response.url = response.url.replace("/dev/", "/"); }],
    ["foreign redirect", (_f, response) => { response.redirected = true; response.url = "https://foreign.test/app.bin"; }]
  ];
  for (const [name, mutate] of cases) {
    for (const eraseFirst of [false, true]) {
      await t.test(`${name}; erase=${eraseFirst}`, async () => {
        const fixture = firmwareFixture();
        const offer = await fixture.load();
        if (mutate.length === 1) mutate(fixture);
        const fake = fakeEsptool();
        await assert.rejects(flashDevice({
          port: { getInfo() { return {}; } }, offer, eraseFirst,
          TransportCtor: fake.Transport, FlasherCtor: fake.Loader,
          fetchImpl: async (url, options) => {
            const response = await fixture.fetch(url, options);
            if (mutate.length === 2) mutate(fixture, response);
            return response;
          }
        }), (error) => error.name === "FirmwareIntegrityError" && /Reload this page/.test(error.message));
        assert.equal(offer.manifest.version, "1.2.3", "the displayed selection must never silently advance");
        assert.equal(fake.calls.includes("erase"), false);
        assert.equal(fake.calls.includes("write"), false);
      });
    }
  }
});

test("a raw manifest or forged offer cannot bypass verification", async () => {
  const fixture = firmwareFixture();
  const offer = await fixture.load();
  for (const candidate of [undefined, structuredClone(offer)]) {
    const fake = fakeEsptool();
    await assert.rejects(flashDevice({
      port: { getInfo() { return {}; } }, manifest: fixture.document, offer: candidate,
      TransportCtor: fake.Transport, FlasherCtor: fake.Loader, fetchImpl: fixture.fetch
    }), /verified firmware offer is required/);
    assert.deepEqual(fake.calls, []);
  }
});

function controlledBody({ chunks = [], hang = false, cancelHangs = false } = {}) {
  let started;
  const record = { cancellations: [], pulls: 0, started: new Promise((resolve) => { started = resolve; }) };
  let chunkIndex = 0;
  record.body = new ReadableStream({
    pull(controller) {
      record.pulls++;
      started();
      if (chunkIndex < chunks.length) controller.enqueue(Uint8Array.from(chunks[chunkIndex++]));
      else if (hang) return new Promise(() => {});
      else controller.close();
    },
    cancel(reason) {
      record.cancellations.push(reason);
      if (cancelHangs) return new Promise(() => {});
    }
  }, { highWaterMark: 0 });
  return record;
}

function streamedResponse(url, record) {
  return {
    ok: true, status: 200, url, redirected: false, body: record.body,
    async arrayBuffer() { throw new Error("bulk body consumption must never be used"); }
  };
}

test("metadata streaming cancels and aborts a body that exceeds its cap by one byte", async () => {
  const fixture = firmwareFixture();
  const oversized = Buffer.concat([fixture.rawManifest, Buffer.alloc(1025 - fixture.rawManifest.length, 32)]);
  const source = controlledBody({ chunks: [oversized.subarray(0, 1024), oversized.subarray(1024)], cancelHangs: true });
  let signal;
  await assert.rejects(loadFirmwareOffer({
    manifestUrl: "https://example.test/dev/manifest.json", cryptoImpl: webcrypto,
    fetchImpl: async (url, options) => { signal = options.signal; return streamedResponse(url, source); }
  }), /exceeded its byte limit/);
  assert.equal(signal.aborted, true);
  assert.equal(source.cancellations.length, 1);
  assert.equal(source.pulls, 2, "no chunk beyond the first excess byte may be requested");
  assert.equal(source.body.locked, false);
});

test("a part exceeding its indexed size by one byte never erases or writes and closes the transport", async () => {
  const fixture = firmwareFixture();
  const offer = await fixture.load();
  const fake = fakeEsptool();
  const source = controlledBody({ chunks: [fixture.payloads.get(OFFICIAL_PARTS[0].path), Uint8Array.of(1)] });
  let signal;
  await assert.rejects(flashDevice({
    port: { getInfo() { return {}; } }, offer, eraseFirst: true,
    TransportCtor: fake.Transport, FlasherCtor: fake.Loader,
    fetchImpl: async (url, options) => {
      if (!url.endsWith(OFFICIAL_PARTS[0].path)) return fixture.fetch(url, options);
      signal = options.signal;
      return streamedResponse(url, source);
    }
  }), /exceeded its byte limit/);
  assert.equal(signal.aborted, true);
  assert.equal(source.cancellations.length, 1);
  assert.equal(source.body.locked, false);
  assert.equal(fake.calls.includes("erase"), false);
  assert.equal(fake.calls.includes("write"), false);
  assert.deepEqual(fake.calls.slice(-2), ["reset:hard_reset", "disconnect"]);
});

test("one absolute deadline covers fetch and a hung metadata body", async (t) => {
  t.mock.timers.enable({ apis: ["setTimeout"] });
  const source = controlledBody({ hang: true, cancelHangs: true });
  let signal;
  let releaseFetch;
  let startedFetch;
  const fetched = new Promise((resolve) => { releaseFetch = resolve; });
  const fetchStarted = new Promise((resolve) => { startedFetch = resolve; });
  const loading = loadFirmwareOffer({
    manifestUrl: "https://example.test/dev/manifest.json", cryptoImpl: webcrypto,
    fetchImpl: async (_url, options) => { signal = options.signal; startedFetch(); return fetched; }
  });
  const rejection = assert.rejects(loading, /30-second time limit/);
  await fetchStarted;
  t.mock.timers.tick(20000);
  releaseFetch(streamedResponse("https://example.test/dev/manifest.json", source));
  await source.started;
  t.mock.timers.tick(9999);
  assert.equal(signal.aborted, false);
  t.mock.timers.tick(1);
  await rejection;
  assert.equal(signal.aborted, true);
  assert.equal(source.cancellations.length, 1);
  assert.equal(source.body.locked, false);
});

test("a fetch that ignores abort returns at the deadline and its late response body is still cancelled", async (t) => {
  t.mock.timers.enable({ apis: ["setTimeout"] });
  const source = controlledBody({ hang: true, cancelHangs: true });
  let signal;
  let releaseFetch;
  let startedFetch;
  const fetched = new Promise((resolve) => { releaseFetch = resolve; });
  const fetchStarted = new Promise((resolve) => { startedFetch = resolve; });
  const loading = loadFirmwareOffer({
    manifestUrl: "https://example.test/dev/manifest.json", cryptoImpl: webcrypto,
    fetchImpl: (_url, options) => { signal = options.signal; startedFetch(); return fetched; }
  });
  const rejection = assert.rejects(loading, /30-second time limit/);
  await fetchStarted;
  t.mock.timers.tick(30000);
  await rejection;
  assert.equal(signal.aborted, true);
  releaseFetch(streamedResponse("https://example.test/dev/manifest.json", source));
  await new Promise(queueMicrotask);
  assert.equal(source.cancellations.length, 1);
  assert.equal(source.pulls, 0, "an aborted late body must be cancelled without reading");
  assert.equal(source.body.locked, false);
});

test("a hung part body returns at the fixed deadline despite stalled cancellation and cleans up transport", async (t) => {
  const fixture = firmwareFixture();
  const offer = await fixture.load();
  t.mock.timers.enable({ apis: ["setTimeout"] });
  const fake = fakeEsptool();
  const source = controlledBody({ hang: true, cancelHangs: true });
  let signal;
  const flashing = flashDevice({
    port: { getInfo() { return {}; } }, offer, eraseFirst: true,
    TransportCtor: fake.Transport, FlasherCtor: fake.Loader,
    fetchImpl: async (url, options) => {
      if (!url.endsWith(OFFICIAL_PARTS[0].path)) return fixture.fetch(url, options);
      signal = options.signal;
      return streamedResponse(url, source);
    }
  });
  const rejection = assert.rejects(flashing, /30-second time limit/);
  await source.started;
  t.mock.timers.tick(30000);
  await rejection;
  assert.equal(signal.aborted, true);
  assert.equal(source.cancellations.length, 1);
  assert.equal(source.body.locked, false);
  assert.equal(fake.calls.includes("erase"), false);
  assert.equal(fake.calls.includes("write"), false);
  assert.deepEqual(fake.calls.slice(-2), ["reset:hard_reset", "disconnect"]);
});

test("the first corrupt part aborts and cancels all three pending sibling streams before transport cleanup", async () => {
  const fixture = firmwareFixture();
  const offer = await fixture.load();
  const fake = fakeEsptool();
  const corrupt = Uint8Array.from(fixture.payloads.get(OFFICIAL_PARTS[0].path));
  corrupt[0] ^= 1;
  const sources = OFFICIAL_PARTS.map((_part, index) => index === 0 ?
    controlledBody({ chunks: [corrupt] }) : controlledBody({ hang: true, cancelHangs: true }));
  const signals = [];
  await assert.rejects(flashDevice({
    port: { getInfo() { return {}; } }, offer, eraseFirst: true,
    TransportCtor: fake.Transport, FlasherCtor: fake.Loader,
    fetchImpl: async (url, options) => {
      const index = OFFICIAL_PARTS.findIndex((part) => url.endsWith(part.path));
      assert.notEqual(index, -1);
      signals[index] = options.signal;
      return streamedResponse(url, sources[index]);
    }
  }), /no longer matches the displayed firmware offer/);
  for (let index = 1; index < sources.length; index++) {
    assert.equal(signals[index].aborted, true);
    assert.equal(sources[index].cancellations.length, 1);
    assert.ok(sources[index].pulls > 0, "the sibling must actually be pending in a stream read");
    assert.equal(sources[index].body.locked, false);
  }
  assert.equal(fake.calls.includes("erase"), false);
  assert.equal(fake.calls.includes("write"), false);
  assert.deepEqual(fake.calls.slice(-2), ["reset:hard_reset", "disconnect"]);
});

test("serial log parsing preserves line endings across chunks and classifies IDF levels", () => {
  const first = splitSerialChunk("", "\x1b[0;33mW (7700) uart: pin busy\r");
  assert.deepEqual(first.lines, []);
  assert.equal(first.pending, "\x1b[0;33mW (7700) uart: pin busy\r");

  const second = splitSerialChunk(
    first.pending,
    "\nE (8340) uart: failed\nI (9000) diag: continuing"
  );
  assert.deepEqual(second.lines, [
    { text: "\x1b[0;33mW (7700) uart: pin busy", terminated: true },
    { text: "E (8340) uart: failed", terminated: true }
  ]);
  assert.equal(second.pending, "I (9000) diag: continuing");
  assert.equal(serialLogLevel(second.lines[0].text), "warning");
  assert.equal(serialLogLevel(second.lines[1].text), "error");
  assert.equal(serialLogLevel(second.pending), "info");
  assert.equal(stripSerialAnsi(second.lines[0].text), "W (7700) uart: pin busy");

  assert.deepEqual(splitSerialChunk(second.pending, "", true), {
    lines: [{ text: "I (9000) diag: continuing", terminated: false }],
    pending: ""
  });
});

function fakeEsptool(chipFamily = "ESP32-S3", flashSize = "8MB") {
  const calls = [];
  const transportOptions = [];
  const loaderOptions = [];
  const writes = [];
  class Transport {
    constructor(port, options = {}) {
      this.port = port;
      this.options = options;
      transportOptions.push(options);
      calls.push("transport");
    }
    async disconnect() { calls.push("disconnect"); }
    async release() { calls.push("release"); }
  }
  class Loader {
    constructor(options) {
      this.options = options;
      this.chip = { chipName: chipFamily };
      calls.push("loader");
      loaderOptions.push(options);
    }
    async connect() {
      calls.push("connect");
      return { chipName: chipFamily, mac: TEST_MAC, flashId: 0x001740ef };
    }
    async readMac() { return TEST_MAC; }
    async detectFlashSize() { calls.push("detectFlashSize"); return flashSize; }
    async eraseFlash() { calls.push("erase"); }
    async readFlash(offset, length) { return INSTALLED_FLASH(offset, length); }
    async writeFlash(options) {
      calls.push("write");
      writes.push(options);
      options.reportProgress(0, options.fileArray[0].data.length, options.fileArray[0].data.length);
    }
    async after(mode) {
      calls.push(`reset:${mode}`);
      if (mode !== "hard_reset") {
        throw new Error("Soft resetting is currently only supported on ESP8266");
      }
    }
  }
  return { calls, writes, transportOptions, loaderOptions, Transport, Loader };
}

test("device probing validates the manifest and always resets and closes the port", async () => {
  const fake = fakeEsptool();
  const port = { getInfo() { return { usbVendorId: 0x303a, usbProductId: 0x1001 }; } };
  const result = await probeDevice({
    port,
    manifest,
    TransportCtor: fake.Transport,
    FlasherCtor: fake.Loader
  });

  assert.equal(result.chipFamily, "ESP32-S3");
  assert.equal(result.flashSize, "8MB");
  assert.deepEqual(fake.calls, ["transport", "loader", "connect", "detectFlashSize", "reset:hard_reset", "disconnect"]);
});

test("unsupported ESP families cannot download or write firmware", async (t) => {
  const fixture = firmwareFixture();
  const offer = await fixture.load();
  for (const chipFamily of ["ESP32", "ESP32-S2", "ESP32-C3", "ESP32-C6"]) {
    await t.test(chipFamily, async () => {
      const fake = fakeEsptool(chipFamily);
      const port = { getInfo() { return {}; } };
      const options = { port, TransportCtor: fake.Transport, FlasherCtor: fake.Loader };
      await assert.rejects(probeDevice({ ...options, manifest: offer.manifest }), {
        name: "UnsupportedChipError"
      });
      for (const eraseFirst of [false, true]) {
        await assert.rejects(flashDevice({
          ...options, offer, eraseFirst,
          fetchImpl: () => assert.fail("Unsupported hardware must not download firmware")
        }), { name: "UnsupportedChipError" });
      }
      assert.deepEqual(fake.writes, []);
      assert.equal(fake.calls.includes("erase"), false);
    });
  }
});

test("probe and install require known flash capacity of at least 8 MB before downloading or writing", async (t) => {
  for (const capacity of ["4MB", undefined, "unknown", "12MB", "missing method", "8MB", "16MB"]) {
    await t.test(String(capacity), async () => {
      const fixture = firmwareFixture();
      const offer = await fixture.load();
      const fake = fakeEsptool();
      if (capacity === "missing method") delete fake.Loader.prototype.detectFlashSize;
      else fake.Loader.prototype.detectFlashSize = async () => capacity;
      const accepted = capacity === "8MB" || capacity === "16MB";
      const port = { getInfo() { return {}; } };
      const probing = probeDevice({ port, manifest: offer.manifest, TransportCtor: fake.Transport, FlasherCtor: fake.Loader });
      if (accepted) assert.equal((await probing).flashSize, capacity);
      else await assert.rejects(probing, { name: "UnsupportedFlashSizeError" });
      const flashing = flashDevice({
        port, offer, eraseFirst: true, TransportCtor: fake.Transport, FlasherCtor: fake.Loader,
        fetchImpl: fixture.fetch
      });
      if (accepted) await flashing;
      else await assert.rejects(flashing, { name: "UnsupportedFlashSizeError" });
      assert.equal(fake.calls.includes("erase"), accepted);
      assert.equal(fake.calls.includes("write"), accepted);
      assert.equal(fixture.seen.length, accepted ? 6 : 2);
      if (accepted) assert.equal(fake.writes[0].compress, true, "compressed writes keep image headers unchanged");
    });
  }
});

function installerDom() {
  const elements = new Map();
  const makeElement = () => ({
    dataset: {}, textContent: "", className: "", hidden: true, disabled: false,
    // Scrolling stands in for layout: one pixel per character of text.
    scrollTop: 0, clientHeight: 0, get scrollHeight() { return this.textContent.length; },
    style: { setProperty(name, value) { this[name] = value; }, removeProperty(name) { delete this[name]; } },
    attributes: new Map(), listeners: new Map(), children: [],
    addEventListener(name, callback) { this.listeners.set(name, callback); },
    setAttribute(name, value) { this.attributes.set(name, value); },
    append(child) { this.children.push(child); this.textContent += child.textContent; },
    replaceChildren() { this.children = []; this.textContent = ""; },
    ownerDocument: { createElement: () => makeElement() }
  });
  const root = {
    dataset: {}, attributes: new Map(),
    setAttribute(name, value) { this.attributes.set(name, value); },
    querySelector(selector) {
      if (!elements.has(selector)) elements.set(selector, makeElement());
      return elements.get(selector);
    },
    querySelectorAll() { return []; }
  };
  return { root, element: (id) => root.querySelector(`#${id}`) };
}

// The log's rendered lines with the level from their class (status, info, warning, error).
function logLines(dom, level) {
  return dom.element("serial-monitor-output").children
    .map((line) => ({ text: line.textContent.trimEnd(), level: line.className.replace(/^.*installer-monitor-line-/, "") }))
    .filter((line) => !level || line.level === level)
    .map((line) => line.text);
}

test("the attached installer freezes the displayed offer and reports drift without changing the version", async (t) => {
  const priorLocation = globalThis.location;
  const priorSecureContext = globalThis.isSecureContext;
  globalThis.location = { href: "https://example.test/dev/index.html" };
  globalThis.isSecureContext = true;
  t.after(() => { globalThis.location = priorLocation; globalThis.isSecureContext = priorSecureContext; });
  const fixture = firmwareFixture();
  const fake = fakeEsptool();
  const dom = installerDom();
  const controller = attachWebInstaller({
    root: dom.root, confirmBoard: () => true,
    serial: { async requestPort() { return { getInfo() { return {}; } }; }, addEventListener() {} },
    TransportCtor: fake.Transport, FlasherCtor: fake.Loader, fetchImpl: fixture.fetch, cryptoImpl: webcrypto,
    followLog: false
  });
  await controller.ready;
  assert.equal(dom.element("firmware-version-value").textContent, "1.2.3");
  await controller.connect();
  assert.equal(dom.element("flash-button").disabled, false);
  fixture.payloads.get(APP_NAME)[0] ^= 1;
  await controller.install();
  assert.match(logLines(dom, "error").join("\n"), /Flash failed:.*Reload this page/);
  assert.equal(dom.element("firmware-version-value").textContent, "1.2.3");
  assert.equal(dom.root.dataset.finished, "false");
  assert.equal(fake.calls.includes("erase"), false);
  assert.equal(fake.calls.includes("write"), false);
});

test("the attached installer disables installation when WebCrypto verification is unavailable", async (t) => {
  const priorLocation = globalThis.location;
  const priorSecureContext = globalThis.isSecureContext;
  globalThis.location = { href: "https://example.test/index.html" };
  globalThis.isSecureContext = true;
  t.after(() => { globalThis.location = priorLocation; globalThis.isSecureContext = priorSecureContext; });
  const dom = installerDom();
  const fixture = firmwareFixture();
  const fake = fakeEsptool();
  const controller = attachWebInstaller({
    root: dom.root, serial: { async requestPort() { throw new Error("must stay disabled"); } },
    TransportCtor: fake.Transport, FlasherCtor: fake.Loader, fetchImpl: fixture.fetch, cryptoImpl: {}
  });
  await controller.ready;
  assert.match(logLines(dom, "error").join("\n"), /Firmware verification is unavailable/);
  assert.equal(dom.element("connect-button").disabled, true);
  assert.equal(dom.element("flash-button").disabled, true);
  assert.equal(dom.element("clean-flash-button").disabled, true);
  assert.equal(dom.element("reset-button").disabled, true);
  assert.deepEqual(["connect-button", "reset-button", "flash-button", "clean-flash-button"].map((id) => dom.element(id).hidden),
    [false, false, false, false], "unavailable controls are greyed out, not hidden");
  assert.equal(dom.element("disconnect-button").hidden, true, "Disconnect shares Connect's place");
  assert.equal(fixture.seen.length, 0);
});

test("device probing resets when loader startup fails after the flasher stub starts", async () => {
  const calls = [];
  const startupError = new Error("Flash ID validation failed after stub startup");
  class Transport {
    constructor() { calls.push("transport"); }
    async disconnect() { calls.push("disconnect"); }
  }
  class Loader {
    constructor() { calls.push("loader"); }
    async connect() {
      calls.push("connect:stub-running");
      this.chip = { chipName: "ESP32-S3" };
      throw startupError;
    }
    async after(mode) { calls.push(`reset:${mode}`); }
  }

  await assert.rejects(probeDevice({
    port: { getInfo() { return { usbVendorId: 0x303a, usbProductId: 0x1001 }; } },
    manifest,
    TransportCtor: Transport,
    FlasherCtor: Loader
  }), (error) => error === startupError);

  assert.deepEqual(calls, [
    "transport",
    "loader",
    "connect:stub-running",
    "reset:hard_reset",
    "disconnect"
  ]);
});

test("device probing times out without closing or releasing a still-running native startup", async () => {
  const calls = [];
  class Transport {
    constructor() { calls.push("transport"); }
    async disconnect() { calls.push("disconnect"); }
  }
  class Loader {
    constructor() { calls.push("loader"); }
    async connect() {
      calls.push("connect");
      return new Promise(() => {});
    }
    async after() { calls.push("reset"); }
  }

  await assert.rejects(
    probeDevice({
      port: { getInfo() { return { usbVendorId: 0x303a, usbProductId: 0x1001 }; } },
      manifest,
      TransportCtor: Transport,
      FlasherCtor: Loader,
      timeoutMs: 10,
      cleanupTimeoutMs: 10
    }),
    (error) => error.name === "DeviceProbeTimeoutError" && /did not answer in flashing mode/.test(error.message)
  );

  assert.deepEqual(calls, ["transport", "loader", "connect"]);
});

test("a stuck transport cleanup cannot leave the compatibility page busy forever", async () => {
  const calls = [];
  class Transport {
    async disconnect() {
      calls.push("disconnect");
      return new Promise(() => {});
    }
  }
  class Loader {
    async connect() {
      this.chip = { chipName: "ESP32-S3" };
      return { chipName: "ESP32-S3", mac: TEST_MAC, flashId: 0x001740ef };
    }
    async detectFlashSize() { return "8MB"; }
  }

  const startedAt = Date.now();
  await assert.rejects(probeDevice({
    port: { getInfo() { return {}; } },
    manifest,
    TransportCtor: Transport,
    FlasherCtor: Loader,
    timeoutMs: 10,
    cleanupTimeoutMs: 10
  }), { name: "SerialCleanupTimeoutError" });

  assert.deepEqual(calls, ["disconnect"]);
  assert.ok(Date.now() - startedAt < 250, "probe and cleanup deadlines must release the UI promptly");
});

test("flash writes the sparse manifest parts and only erases when explicitly selected", async () => {
  for (const eraseFirst of [false, true]) {
    const fixture = firmwareFixture();
    const offer = await fixture.load();
    const fake = fakeEsptool();
    const states = [];
    const result = await flashDevice({
      port: { getInfo() { return {}; } }, offer, eraseFirst,
      TransportCtor: fake.Transport, FlasherCtor: fake.Loader, fetchImpl: fixture.fetch,
      onState(state) {
        states.push(state);
        if (["erasing", "writing"].includes(state.stage)) assert.equal(fixture.seen.length, 6);
      }
    });

    assert.equal(result.chipFamily, "ESP32-S3");
    assert.equal(fake.calls.includes("erase"), eraseFirst);
    assert.deepEqual(fake.calls.slice(-3), ["write", "reset:hard_reset", "disconnect"]);
    if (eraseFirst) assert.ok(fake.calls.indexOf("erase") < fake.calls.indexOf("write"));
    assert.equal(fake.writes.length, 1);
    assert.equal(fake.writes[0].eraseAll, false);
    assert.deepEqual(fake.writes[0].fileArray.map((part) => part.address), OFFICIAL_PARTS.map((part) => part.offset));
    assert.deepEqual(fake.writes[0].fileArray.map((part) => digest(part.data)), offer.artifacts.map((entry) => entry.sha256));
    assert.equal(states.at(-1).percentage, 100);
    assert.equal(states.at(-1).message, "Starting firmware");
  }
});

test("a flash write failure is preserved after hard-reset cleanup closes the port", async () => {
  const fixture = firmwareFixture();
  const offer = await fixture.load();
  const fake = fakeEsptool();
  const writeError = new Error("write failed");
  fake.Loader.prototype.writeFlash = async function writeFlash() {
    fake.calls.push("write");
    throw writeError;
  };

  await assert.rejects(flashDevice({
    port: { getInfo() { return { usbVendorId: 0x303a, usbProductId: 0x1001 }; } },
    offer,
    eraseFirst: false,
    TransportCtor: fake.Transport,
    FlasherCtor: fake.Loader,
    fetchImpl: fixture.fetch
  }), (error) => error === writeError);

  assert.deepEqual(fake.calls.slice(-3), ["write", "reset:hard_reset", "disconnect"]);
});

test("a post-write reset failure is preserved while cleanup still disconnects", async () => {
  const fixture = firmwareFixture();
  const offer = await fixture.load();
  const fake = fakeEsptool();
  const resetError = new Error("reset failed");
  const port = { getInfo() { return { usbVendorId: 0x303a, usbProductId: 0x1001 }; } };
  fake.Loader.prototype.after = async function after(mode) {
    fake.calls.push(`reset:${mode}`);
    throw resetError;
  };

  await assert.rejects(flashDevice({
    port,
    offer,
    eraseFirst: false,
    TransportCtor: fake.Transport,
    FlasherCtor: fake.Loader,
    fetchImpl: fixture.fetch
  }), (error) => {
    assert.notEqual(error, resetError);
    assert.equal(error.cause, resetError);
    assert.equal(error.cleanupError, resetError);
    assert.match(error.message, /reset failed.*serial port is closed/);
    assert.doesNotMatch(error.message, /stays reserved|remains reserved/);
    return true;
  });
  assert.equal(resetError.message, "reset failed");
  assert.equal(serialPortLease(port), undefined);

  assert.deepEqual(fake.calls.slice(-4), [
    "write",
    "reset:hard_reset",
    "reset:hard_reset",
    "disconnect"
  ]);
});

test("cleanup composition preserves DOMException and frozen primary errors without masking them", async (t) => {
  const underlying = new Error("original lower-level cause");
  for (const primary of [
    new DOMException("native write denied", "OperationError"),
    Object.freeze(new Error("frozen native write failed", { cause: underlying }))
  ]) {
    await t.test(primary.name, async () => {
      const fixture = firmwareFixture();
      const offer = await fixture.load();
      const fake = fakeEsptool();
      const originalMessage = primary.message;
      const originalCause = primary.cause;
      const closing = new DOMException("native close denied", "NetworkError");
      fake.Loader.prototype.writeFlash = async () => { throw primary; };
      fake.Transport.prototype.disconnect = async () => { throw closing; };
      // The write failed on an open port, so the failed close leaves it open and reserved.
      const port = { readable: {}, writable: {}, getInfo() { return {}; } };
      await assert.rejects(flashDevice({
        port, offer, eraseFirst: false, TransportCtor: fake.Transport, FlasherCtor: fake.Loader,
        fetchImpl: fixture.fetch
      }), (error) => {
        assert.notEqual(error, primary);
        assert.equal(error.name, primary.name);
        assert.equal(error.cause, primary);
        assert.equal(error.cleanupError, closing);
        assert.ok(error.message.includes(originalMessage));
        assert.match(error.message, /native close denied.*remains reserved/);
        return true;
      });
      assert.equal(primary.message, originalMessage);
      assert.equal(primary.cause, originalCause);
      assert.equal(primary.cleanupError, undefined);
      assert.equal(serialPortLease(port).phase, "quarantined");
    });
  }
});

test("serial monitor resets into user firmware with IO0 high before reading logs", async () => {
  const calls = [];
  const port = {
    async setSignals(signals) { calls.push(signals); }
  };

  await resetToUserFirmware(port, async (milliseconds) => {
    calls.push(`wait:${milliseconds}`);
  });

  assert.deepEqual(calls, [
    { dataTerminalReady: false, requestToSend: true },
    "wait:100",
    { dataTerminalReady: false, requestToSend: false },
    "wait:250"
  ]);
});

test("the published page checks the device first and keeps a compact framed log card", () => {
  const html = fs.readFileSync(new URL("../installer/index.html", import.meta.url), "utf8");
  for (const id of ["connect-button", "disconnect-button", "reset-button", "flash-button", "clean-flash-button",
    "serial-monitor-output"]) {
    assert.equal((html.match(new RegExp(`id="${id}"`, "g")) || []).length, 1, id);
  }
  // Device controls come first. Until the page has checked its offer and a device, controls are greyed
  // out; only Disconnect, which shares Connect's place, starts hidden.
  assert.match(html, /id="connect-button"[\s\S]*id="disconnect-button"[\s\S]*id="reset-button"[\s\S]*id="flash-button"[\s\S]*id="clean-flash-button"/);
  assert.doesNotMatch(html, /unpair/i, "Disconnect unpairs; there is no separate Unpair control");
  for (const id of ["connect-button", "reset-button", "flash-button", "clean-flash-button"]) {
    const tag = new RegExp(`<button[^>]*id="${id}"[^>]*>`).exec(html)[0];
    assert.match(tag, / disabled>$/, id);
    assert.doesNotMatch(tag, /\shidden\b/, id);
  }
  assert.match(html, /<button[^>]*id="disconnect-button"[^>]*hidden disabled>/);
  assert.match(html, /button:disabled \{ cursor:default; opacity:\.5; \}/);
  // Flash and Clean flash are two buttons side by side.
  assert.match(html, /<div class="installer-group" aria-label="Firmware">\s*<button[^>]*id="flash-button"[^>]*>Flash<\/button>\s*<button[^>]*id="clean-flash-button"[^>]*>Clean flash<\/button>\s*<\/div>/);
  assert.doesNotMatch(html, /aria-haspopup|role="menu"|type="checkbox"|role="switch"/);
  assert.match(html, /<img class="installer-logo" src="\.\/garage-icon\.svg" alt="" aria-hidden="true">/);
  // Only the offered version sits under the product name; the board profile is its tooltip.
  assert.match(html, /<h1 id="installer-title">supramatic-hcp-esp32<\/h1>\s*<p class="installer-version" id="firmware-version"><span id="firmware-version-value"><\/span><\/p>/);
  // All messages go to the log; its height and everything above it stay fixed while it fills.
  assert.doesNotMatch(html, /id="(page-status|device-info|device-warning|next-step)"/);
  assert.doesNotMatch(html, /:empty::before|appears here|check it before flashing/, "an empty log stays empty");
  // A port the browser still lists as paired is reconnected once the offer is verified.
  assert.match(html, /controller\.ready\.then\(\(\) => controller\.reconnectPaired\(\)\);/);
  assert.match(html, /\.installer-version \{ min-height:1\.5em;/);
  // No separate progress bar: the flash button that was clicked fills up, and all buttons share one width.
  assert.doesNotMatch(html, /installer-progress|role="progressbar"/);
  assert.match(html, /\.installer-button\[data-progress\] \{[^}]*opacity:1;[^}]*linear-gradient\(to right, var\(--progress-fill\) var\(--progress, 0%\)/s);
  assert.match(html, /\.installer-button \{\s*width:8rem;/);
  // Button colours set background-color only, so they never wipe the progress fill.
  assert.doesNotMatch(html, /(installer-button[^{]*|#clean-flash-button) \{[^}]*\bbackground:/);
  assert.match(html, /\.installer-group > \.installer-button \{ flex:1 1 0; width:auto; min-width:0; \}/);  assert.match(html, /\.installer \{ --log-height:clamp\(120px, 27\.5vh, 240px\);/);
  assert.match(html, /\.installer-monitor-output \{[^}]*height:var\(--log-height\);/s);
  assert.match(html, /<section class="installer-log" id="serial-log" aria-label="Log">/);
  assert.match(html, /\.installer-log \{[^}]*border:1px solid var\(--line\); border-radius:12px;/s);
  assert.doesNotMatch(html, /data-log|\.installer-log \{[^}]*(max-height|transform|opacity|transition)/s);
  assert.doesNotMatch(html, /<section[^>]*id="serial-log"[^>]*(aria-hidden|inert|hidden)/);
  assert.doesNotMatch(html, /setup-steps|setup-step-|setup-wifi-status|setup-detail|setup-device-link|setup-footer/);
  assert.match(html, /<h2 id="setup-title">Setup Matter<\/h2>/);
  assert.doesNotMatch(html, /serial-monitor-button|aria-expanded|log-toggle/);
  assert.doesNotMatch(html, /\.installer-monitor-output \{[^}]*(min-height|max-height)/s);
  assert.doesNotMatch(html, />Firmware </);
  // The log cannot be collapsed and keeps long lines unwrapped.
  assert.doesNotMatch(html, /serial-monitor-button|aria-controls="serial-monitor/);
  assert.match(html, /\.installer-monitor-output\s*\{[^}]*overflow-x:auto;[^}]*white-space:pre;[^}]*overflow-wrap:normal;/s);
  assert.match(html, /\.installer-monitor-line-warning \{ color:var\(--amber\); \}/);
  // Wi-Fi and HomeKit setup happen in the device's setup network, not on this page.
  const withoutLicenseFooter = html.replace(/<p class="installer-footer">[\s\S]*?<\/p>/, "");
  assert.doesNotMatch(withoutLicenseFooter, /type="password"|id="wifi|id="homekit|qrcode|provisioning\.mjs/);
  assert.match(html, /href="\.\/vendor\/qrcode-generator-MIT\.txt">qrcode-generator \(MIT\)<\/a>/);
  assert.match(html, /id="setup-card"[\s\S]*id="setup-title"[\s\S]*id="setup-stage"[\s\S]*id="setup-matter-qr"[\s\S]*id="setup-homekit-qr"/);
  assert.ok(html.indexOf('id="setup-card"') < html.indexOf('class="installer-log"'));
  for (const name of ['matter', 'homekit']) {
    assert.ok(html.indexOf(`id="setup-${name}-qr"`) < html.indexOf(`id="setup-${name}-code"`));
  }
  assert.match(html, /onSerialLine: setup.line/);
  assert.match(html, /onSessionReset: setup.reset/);
  // Local installer: the pinned esp-flasher-stub notices are vendored, never loaded from a CDN.
  assert.doesNotMatch(html, /esptool-js/);
  assert.match(html, /href="\.\/vendor\/esp-flasher-stub-1\.5\.0\.LICENSE-APACHE"/);
  assert.match(html, /href="\.\/vendor\/esp-flasher-stub-1\.5\.0\.LICENSE-MIT"/);
  assert.doesNotMatch(html, /https:\/\/cdn\./);
  assert.doesNotMatch(html, /esp-web-install-button/);
});

function pendingNative() {
  let resolve;
  let reject;
  const promise = new Promise((accept, fail) => { resolve = accept; reject = fail; });
  promise.catch(() => {});
  return { promise, resolve, reject };
}

async function drainNativeTasks() {
  for (let turn = 0; turn < 60; turn++) await Promise.resolve();
}

function lifecyclePort(name) {
  const port = {
    name, writable: null, opens: 0, closes: 0, signals: [], forgets: 0,
    reads: 0, resets: 0, flashIds: 0, writes: 0, isOpen: false, stream: null,
    getInfo() { return {}; },
    // Like Web Serial: while the port is open, a cancelled input stream is replaced by a new one.
    get readable() {
      if (!this.isOpen) return null;
      this.stream ||= this.readerSource || new ReadableStream({
        start: (controller) => { this.readController = controller; },
        cancel: () => { this.stream = null; }
      });
      return this.stream;
    },
    async open(options) {
      this.opens++;
      this.openOptions = options;
      if (this.isOpen) throw new DOMException("The port is already open.", "InvalidStateError");
      if (this.openFailures > 0) {
        this.openFailures--;
        throw new DOMException("Failed to open serial port.", "NetworkError");
      }
      if (this.openWait) await this.openWait.promise;
      this.isOpen = true;
      this.writable = this.heldWriter || {};
    },
    async close() {
      this.closes++;
      if (this.closeWait) await this.closeWait.promise;
      if (this.closeError) throw this.closeError;
      if (this.readable?.locked) throw new Error("native readable stream is still locked");
      this.isOpen = false;
      this.stream = null;
      this.writable = null;
    },
    async setSignals(value) {
      this.signals.push(value);
      this.signalEntered?.resolve();
      if (this.signalWait) await this.signalWait.promise;
    },
    async forget() { this.forgets++; this.onForget?.(); }
  };
  return port;
}

// Mirrors WebSerialTransport + EspSerialFlasher lifecycle: opens once, releases without closing on
// keepOpen handover, and closes in disconnect().
function lifecycleEsptool() {
  class Transport {
    constructor(port, options = {}) {
      this.port = port;
      this.device = port;
      this.options = options;
    }
    async connect(baudRate, options = {}) {
      if (!this.device.isOpen) await this.device.open({ baudRate, bufferSize: options.bufferSize ?? this.options.bufferSize });
      this.options.onOpened?.();
    }
    async release({ timeoutMs = 2000 } = {}) {
      const deadline = Date.now() + timeoutMs;
      while (this.port.readable?.locked || this.port.writable?.locked) {
        if (Date.now() >= deadline) throw new Error("The flasher did not release the serial port.");
        await new Promise((resolve) => setTimeout(resolve, 10));
      }
    }
    async disconnect() { await this.port.close(); }
    trace(message) { this.options.onTrace?.(message); }
  }
  class Loader {
    constructor(options) { this.options = options; this.port = options.transport.port; }
    async connect({ signal } = {}) {
      await this.options.transport.connect(115200, { bufferSize: this.options.transport.options.bufferSize });
      if (signal?.aborted) throw signal.reason;
      if (this.port.mainError) throw this.port.mainError;
      if (this.options.transport.options.onTrace) {
        this.options.onLog(`native ${this.port.name}`);
        this.options.transport.trace(`main packet ${this.port.name}`);
      }
      this.port.mainEntered?.resolve();
      if (this.port.mainWait) await this.port.mainWait.promise;
      this.chip = { chipName: "ESP32-S3" };
      this.port.flashIds++;
      this.options.onLog(`native ${this.port.name}\n`);
      return { chipName: "ESP32-S3", mac: TEST_MAC, flashId: 0x001740ef };
    }
    async readMac() { return TEST_MAC; }
    async detectFlashSize() { return "8MB"; }
    async readFlash(offset, length) { return (this.port.flash || INSTALLED_FLASH)(offset, length); }
    async eraseFlash() { this.port.erases = (this.port.erases || 0) + 1; }
    async writeFlash(options) {
      this.port.writes++;
      this.port.writeEntered?.resolve();
      if (this.port.writeWait) await this.port.writeWait.promise;
      options.reportProgress(0, 1, 1);
      this.options.onLog(`late write ${this.port.name}\n`);
      if (this.port.writeError) throw this.port.writeError;
    }
    async after() {
      this.port.resets++;
      if (this.port.afterWait) await this.port.afterWait.promise;
    }
  }
  return { Transport, Loader };
}

// The ownership tests drive the live log themselves; followLog is exercised separately. `forget`
// stands in for a browser whose SerialPort can forget its permission.
async function attachedLifecycle(t, ports, { followLog = false, allowCleanFlash = true, board, forget = false, trace = false, onSerialLine, onSessionReset } = {}) {
  const priorLocation = globalThis.location;
  const priorSecureContext = globalThis.isSecureContext;
  globalThis.location = { href: "https://example.test/dev/index.html" };
  globalThis.isSecureContext = true;
  t.after(() => { globalThis.location = priorLocation; globalThis.isSecureContext = priorSecureContext; });
  const fixture = firmwareFixture();
  if (board) {
    fixture.document.board = board;
    fixture.refresh();
  }
  const dom = installerDom();
  const fake = lifecycleEsptool();
  const serial = {
    choice: ports[0], grants: [...ports], chooserCalls: 0, listeners: new Map(),
    async requestPort() { this.chooserCalls++; return this.choice; },
    async getPorts() { return [...this.grants]; },
    addEventListener(name, callback) {
      if (!this.listeners.has(name)) this.listeners.set(name, []);
      this.listeners.get(name).push(callback);
    }
  };
  for (const port of ports) port.onForget = () => { serial.grants = serial.grants.filter((granted) => granted !== port); };
  const controller = attachWebInstaller({
    root: dom.root, serial, TransportCtor: fake.Transport, FlasherCtor: fake.Loader,
    fetchImpl: fixture.fetch, cryptoImpl: webcrypto, followLog, allowCleanFlash, trace, onSerialLine, onSessionReset,
    confirmBoard: () => true,
    SerialPortCtor: forget ? { prototype: { forget() {} } } : undefined
  });
  await controller.ready;
  return { controller, serial, dom, fixture, fake };
}

async function until(predicate) {
  for (let turn = 0; turn < 500 && !predicate(); turn++) await new Promise((resolve) => setImmediate(resolve));
  assert.ok(predicate(), "the awaited native step was not reached");
}

test("comparison offers cannot erase NVS through the control or controller API", async (t) => {
  const port = lifecyclePort("comparison");
  const { controller, dom } = await attachedLifecycle(t, [port], { allowCleanFlash: false });
  await controller.connect();
  assert.equal(dom.element("clean-flash-button").hidden, true);
  assert.equal(dom.element("clean-flash-button").disabled, true);
  await controller.install({ eraseFirst: true });
  assert.equal(port.erases || 0, 0);
  assert.equal(port.writes || 0, 0);
  await controller.install();
  assert.equal(port.erases || 0, 0);
  assert.equal(port.writes, 1);
  await controller.disconnect();
});

// Drives resetToUserFirmware's two mocked delays once the live log has really reached them, also
// when downloads and WebCrypto digests run first. Pass a function when the operation may signal
// before its first await (Reset on a live log), so the count starts before it.
async function completeLogStart(t, port, operation) {
  const start = port.signals.length;
  if (typeof operation === "function") operation = operation();
  await until(() => port.signals.length === start + 1);
  t.mock.timers.tick(100);
  await until(() => port.signals.length === start + 2);
  t.mock.timers.tick(250);
  await operation;
}

async function finishSignalReset(t, operation) {
  await drainNativeTasks();
  t.mock.timers.tick(100);
  await drainNativeTasks();
  t.mock.timers.tick(250);
  await drainNativeTasks();
  await operation;
}

function lifecycleUi(dom) {
  return JSON.stringify({
    dataset: dom.root.dataset,
    monitor: dom.element("serial-monitor-live").textContent,
    output: dom.element("serial-monitor-output").textContent
  });
}

test("attached monitor cancellation captures A's delayed open and cannot close or reset connected B", async (t) => {
  t.mock.timers.enable({ apis: ["setTimeout"] });
  const a = lifecyclePort("A");
  const b = lifecyclePort("B");
  const { controller, serial, dom } = await attachedLifecycle(t, [a, b]);
  await controller.connect();
  a.openWait = pendingNative();
  const starting = controller.startMonitor();
  await drainNativeTasks();
  assert.equal(dom.root.attributes.get("aria-busy"), "true");
  assert.equal(dom.element("reset-button").attributes.get("aria-busy"), "true");
  const disconnecting = controller.disconnect();
  await drainNativeTasks();
  t.mock.timers.tick(2000);
  await disconnecting;
  await starting;
  assert.ok(serialPortLease(a), "the delayed native open must retain A's lease");
  serial.choice = b;
  await controller.connect();
  const before = lifecycleUi(dom);
  a.openWait.resolve();
  await drainNativeTasks();
  assert.equal(a.signals.length, 0, "cancelled monitor opening must never reset A");
  assert.equal(a.readable, null);
  assert.equal(serialPortLease(a), undefined);
  assert.equal(controller.getSelectedPort(), b);
  assert.equal(b.closes, 1, "only B's own compatibility probe may close B");
  assert.equal(lifecycleUi(dom), before);
});

test("attached timed-out probe retains its lease until late native open and cleanup actually settle", async (t) => {
  t.mock.timers.enable({ apis: ["setTimeout"] });
  const a = lifecyclePort("A");
  const b = lifecyclePort("B");
  a.openWait = pendingNative();
  const { controller, serial, dom } = await attachedLifecycle(t, [a, b]);
  const probing = controller.connect();
  await drainNativeTasks();
  t.mock.timers.tick(19999);
  await drainNativeTasks();
  assert.equal(dom.root.dataset.connected, "false");
  assert.doesNotMatch(dom.element("serial-monitor-output").textContent, /still pending/, "the chip probe and the firmware check share 20 s");
  t.mock.timers.tick(1);
  await probing;
  assert.match(logLines(dom, "error").join("\n"), /native serial operation is still pending/);
  assert.equal(a.closes, 0, "cleanup must not race an unresolved native startup");
  assert.ok(serialPortLease(a));
  assert.equal(dom.root.dataset.busy, "true", "native cleanup stays visibly busy after the foreground deadline");
  assert.equal(dom.element("connect-button").attributes.get("aria-busy"), "true");
  serial.choice = b;
  await controller.connect();
  const before = lifecycleUi(dom);
  a.openWait.resolve();
  await drainNativeTasks();
  assert.equal(a.readable, null);
  assert.equal(a.flashIds, 0, "no later probe stages may run after timeout");
  assert.equal(serialPortLease(a), undefined);
  assert.equal(controller.getSelectedPort(), b);
  assert.equal(lifecycleUi(dom), before);
});

test("attached pending probe cleanup reports failure and prevents reuse until actual closure", async (t) => {
  t.mock.timers.enable({ apis: ["setTimeout"] });
  const a = lifecyclePort("A");
  a.closeWait = pendingNative();
  const { controller, dom } = await attachedLifecycle(t, [a]);
  const probing = controller.connect();
  await drainNativeTasks();
  t.mock.timers.tick(2000);
  await probing;
  assert.match(logLines(dom, "error").join("\n"), /cleanup timed out/);
  assert.equal(dom.root.dataset.connected, "false");
  assert.equal(dom.element("flash-button").disabled, true);
  assert.ok(serialPortLease(a));
  await controller.connect();
  assert.match(logLines(dom, "error").at(-1), /\] Probe failed: Port busy: a previous operation is still closing\.$/);
  a.closeWait.resolve();
  await drainNativeTasks();
  assert.equal(serialPortLease(a), undefined);
  assert.equal(dom.root.dataset.connected, "false", "late cleanup must not retroactively certify compatibility");
  a.closeWait = null;
  await controller.connect();
  assert.equal(dom.root.dataset.connected, "true");
});

test("attached rejected flash cleanup retains the original failure and never claims installation success", async (t) => {
  const a = lifecyclePort("A");
  const { controller, dom } = await attachedLifecycle(t, [a]);
  await controller.connect();
  a.writeError = new Error("original native write failure");
  a.closeError = new Error("native close rejected");
  await controller.install();
  assert.match(logLines(dom, "error").join("\n"), /original native write failure.*native close rejected/);
  assert.equal(dom.root.dataset.finished, "false");
  assert.equal(serialPortLease(a).phase, "quarantined");
  assert.equal(dom.element("flash-button").disabled, true);
  assert.equal(dom.element("clean-flash-button").disabled, true);
  assert.equal(a.forgets, 0);
});

test("attached disconnect cannot report a clean stop when native close resolves without closing the port", async (t) => {
  t.mock.timers.enable({ apis: ["setTimeout"] });
  const a = lifecyclePort("A");
  const { controller, dom } = await attachedLifecycle(t, [a]);
  await controller.connect();
  await finishSignalReset(t, controller.startMonitor());
  a.close = async () => { a.closes++; };
  await controller.disconnect();
  assert.match(logLines(dom, "error").at(-1), /Disconnect:.*closure could not be confirmed/);
  assert.equal(serialPortLease(a).phase, "quarantined");
});

test("Reset on a live log only pulses the reset line: no close, no reopen", async (t) => {
  t.mock.timers.enable({ apis: ["setTimeout"] });
  const a = lifecyclePort("A");
  const { controller, dom } = await attachedLifecycle(t, [a]);
  await controller.connect();
  await finishSignalReset(t, controller.startMonitor());
  const [opens, closes, signals] = [a.opens, a.closes, a.signals.length];
  await finishSignalReset(t, controller.reset());
  assert.deepEqual([a.opens - opens, a.closes - closes, a.signals.length - signals], [0, 0, 2]);
  assert.deepEqual(a.signals.slice(-2), [
    { dataTerminalReady: false, requestToSend: true }, { dataTerminalReady: false, requestToSend: false }
  ], "EN pulsed with IO0 high");
  assert.equal(dom.element("serial-monitor-live").textContent, "Live");
  assert.ok(logLines(dom, "status").some((line) => /\] Reset to firmware$/.test(line)));
  assert.deepEqual(logLines(dom, "error"), []);
});

test("attached failed firmware reset reports failure with confirmed closure and no reservation", async (t) => {
  const a = lifecyclePort("A");
  const { controller, dom, fake } = await attachedLifecycle(t, [a]);
  await controller.connect();
  const primary = new DOMException("firmware reset was rejected", "NotSupportedError");
  fake.Loader.prototype.after = async () => { throw primary; };
  await controller.install();
  assert.equal(a.writes, 1);
  assert.equal(a.readable, null);
  assert.equal(serialPortLease(a), undefined);
  assert.equal(primary.message, "firmware reset was rejected");
  const failure = logLines(dom, "error").join("\n");
  assert.match(failure, /Flash failed:.*firmware reset was rejected.*serial port is closed/);
  assert.doesNotMatch(failure, /stays reserved|remains reserved|TypeError/);
  assert.equal(dom.root.dataset.finished, "false");
});

test("attached natural monitor EOF releases its real reader and closes without a spurious cancellation error", async (t) => {
  t.mock.timers.enable({ apis: ["setTimeout"] });
  const a = lifecyclePort("A");
  const { controller, dom } = await attachedLifecycle(t, [a]);
  await controller.connect();
  await finishSignalReset(t, controller.startMonitor());
  const nativeStream = a.readable;
  a.readController.enqueue(new TextEncoder().encode("normal completed log"));
  a.readController.close();
  await drainNativeTasks();
  assert.equal(nativeStream.locked, false);
  assert.equal(a.readable, null);
  assert.equal(serialPortLease(a), undefined);
  assert.equal(a.closes, 2);
  assert.equal(dom.element("serial-monitor-live").textContent, "Stopped");
  assert.deepEqual(logLines(dom, "error"), []);
  assert.match(dom.element("serial-monitor-output").textContent, /normal completed log/);
});

test("attached natural monitor read error keeps the native error and still confirms closure", async (t) => {
  t.mock.timers.enable({ apis: ["setTimeout"] });
  const a = lifecyclePort("A");
  const { controller, dom } = await attachedLifecycle(t, [a]);
  await controller.connect();
  await finishSignalReset(t, controller.startMonitor());
  const nativeStream = a.readable;
  const primary = new DOMException("native serial read lost", "NetworkError");
  a.readController.error(primary);
  await drainNativeTasks();
  assert.equal(nativeStream.locked, false);
  assert.equal(a.readable, null);
  assert.equal(serialPortLease(a), undefined);
  assert.equal(primary.message, "native serial read lost");
  assert.equal(dom.element("serial-monitor-live").textContent, "Error");
  const [stopped] = logLines(dom, "error");
  assert.match(stopped, /Monitor stopped: native serial read lost/);
  assert.doesNotMatch(stopped, /TypeError|stays reserved|remains reserved/);
});

test("attached repeated monitor stop is bounded while native reader cancellation remains owned", async (t) => {
  t.mock.timers.enable({ apis: ["setTimeout"] });
  const a = lifecyclePort("A");
  const { controller, dom } = await attachedLifecycle(t, [a]);
  await controller.connect();
  const reading = pendingNative();
  const cancelling = pendingNative();
  let cancels = 0;
  a.readerSource = {
    locked: false,
    getReader() {
      this.locked = true;
      return {
        read: () => reading.promise,
        cancel() {
          cancels++;
          reading.resolve({ done: true });
          return cancelling.promise;
        },
        releaseLock: () => { a.readerSource.locked = false; }
      };
    }
  };
  await finishSignalReset(t, controller.startMonitor());
  const first = assert.rejects(controller.stopMonitor(), { name: "SerialCleanupTimeoutError" });
  const second = assert.rejects(controller.stopMonitor(), { name: "SerialCleanupTimeoutError" });
  await drainNativeTasks();
  t.mock.timers.tick(2000);
  await first;
  await second;
  assert.equal(cancels, 1, "repeated stop must reuse the captured cancellation promise");
  assert.equal(serialPortLease(a).phase, "cleanup");
  assert.equal(dom.root.attributes.get("aria-busy"), "true");
  assert.equal(dom.element("reset-button").disabled, true);
  assert.equal(a.closes, 1, "only the earlier successful probe has closed A yet");
  cancelling.resolve();
  await drainNativeTasks();
  assert.equal(a.readable, null);
  assert.equal(serialPortLease(a), undefined);
  assert.equal(dom.element("serial-monitor-live").textContent, "Stopped");
});

test("attached late probe error and cleanup for A cannot change B's completed connection", async (t) => {
  t.mock.timers.enable({ apis: ["setTimeout"] });
  const a = lifecyclePort("A");
  const b = lifecyclePort("B");
  a.mainWait = pendingNative();
  a.mainEntered = pendingNative();
  const { controller, serial, dom } = await attachedLifecycle(t, [a, b]);
  const probing = controller.connect();
  await a.mainEntered.promise;
  const disconnecting = controller.disconnect();
  await drainNativeTasks();
  t.mock.timers.tick(2000);
  await disconnecting;
  await probing;
  serial.choice = b;
  await controller.connect();
  const before = lifecycleUi(dom);
  a.mainWait.reject(new Error("obsolete A probe failure"));
  await drainNativeTasks();
  assert.equal(a.readable, null);
  assert.equal(controller.getSelectedPort(), b);
  assert.equal(lifecycleUi(dom), before);
});

test("attached late flash progress, terminal text and success for A cannot alter B or release B mid-flash", async (t) => {
  t.mock.timers.enable({ apis: ["setTimeout"] });
  const a = lifecyclePort("A");
  const b = lifecyclePort("B");
  const { controller, serial, dom } = await attachedLifecycle(t, [a, b]);
  await controller.connect();
  a.writeWait = pendingNative();
  a.writeEntered = pendingNative();
  const flashing = controller.install();
  await a.writeEntered.promise;
  serial.choice = b;
  const disconnecting = controller.disconnect();
  await drainNativeTasks();
  t.mock.timers.tick(2000);
  await disconnecting;
  await flashing;
  await controller.connect();
  const before = lifecycleUi(dom);
  a.writeWait.resolve();
  await drainNativeTasks();
  assert.equal(a.readable, null);
  assert.equal(controller.getSelectedPort(), b);
  assert.equal(lifecycleUi(dom), before);
  assert.equal(dom.root.dataset.finished, "false");
});

test("attached delayed reset of A cannot signal B or publish a stale success", async (t) => {
  t.mock.timers.enable({ apis: ["setTimeout"] });
  const a = lifecyclePort("A");
  const b = lifecyclePort("B");
  const { controller, serial, dom } = await attachedLifecycle(t, [a, b]);
  await controller.connect();
  a.signalWait = pendingNative();
  a.signalEntered = pendingNative();
  const resetting = controller.reset();
  await a.signalEntered.promise;
  const disconnecting = controller.disconnect();
  await drainNativeTasks();
  t.mock.timers.tick(2000);
  await disconnecting;
  await resetting;
  serial.choice = b;
  await controller.connect();
  const before = lifecycleUi(dom);
  a.signalWait.resolve();
  await drainNativeTasks();
  assert.deepEqual(a.signals, [
    { dataTerminalReady: false, requestToSend: true },
    { dataTerminalReady: false, requestToSend: false }
  ], "cancellation releases asserted EN on A without further reset steps");
  assert.equal(b.signals.length, 0);
  assert.equal(a.readable, null);
  assert.equal(lifecycleUi(dom), before);
});

test("attached stale monitor reader A cannot append into B's monitor output", async (t) => {
  t.mock.timers.enable({ apis: ["setTimeout"] });
  const a = lifecyclePort("A");
  const b = lifecyclePort("B");
  const { controller, serial, dom } = await attachedLifecycle(t, [a, b]);
  await controller.connect();
  const reading = pendingNative();
  a.readerSource = {
    locked: false,
    getReader() {
      this.locked = true;
      return {
        read: () => reading.promise,
        async cancel() {},
        releaseLock: () => { a.readerSource.locked = false; }
      };
    }
  };
  await finishSignalReset(t, controller.startMonitor());
  const disconnecting = controller.disconnect();
  await drainNativeTasks();
  t.mock.timers.tick(2000);
  await disconnecting;
  assert.ok(serialPortLease(a));
  serial.choice = b;
  await controller.connect();
  const before = lifecycleUi(dom);
  reading.resolve({ value: new TextEncoder().encode("obsolete A output\n"), done: false });
  await drainNativeTasks();
  assert.equal(a.readable, null);
  assert.equal(lifecycleUi(dom), before);
});

test("connect follows the firmware log, reset restarts it and an update hands it back to the log", async (t) => {
  t.mock.timers.enable({ apis: ["setTimeout"] });
  const a = lifecyclePort("A");
  const { controller, dom } = await attachedLifecycle(t, [a], { followLog: true });
  await completeLogStart(t, a, controller.connect());
  assert.equal(dom.element("serial-monitor-live").textContent, "Live");
  const portUse = () => ({ opens: a.opens, closes: a.closes, hardResets: a.resets });
  assert.deepEqual(portUse(), { opens: 1, closes: 0, hardResets: 0 },
    "the check hands its open port to the log, which resets the chip itself");
  assert.equal(a.openOptions.bufferSize, 0x10000, "the one open uses the large read buffer");
  assert.deepEqual(logLines(dom, "warning"), []);
  assert.equal(dom.element("connect-button").hidden, true);
  assert.equal(dom.element("disconnect-button").hidden, false);
  assert.equal(dom.element("flash-button").disabled, false, "the live log yields the port to flashing");
  assert.deepEqual(["reset-button", "flash-button", "clean-flash-button"].map((id) => dom.element(id).disabled),
    [false, false, false]);
  assert.deepEqual(["flash-button", "clean-flash-button"].map((id) => dom.element(id).hidden), [false, false]);
  assert.match(dom.element("serial-monitor-output").textContent, /\] Installed: supramatic-hcp-esp32 1\.2\.3 \(ota_0\); partition table matches$/m);
  await completeLogStart(t, a, () => controller.reset());
  assert.equal(dom.element("serial-monitor-live").textContent, "Live");
  assert.equal(a.signals.length, 4, "reset pulses EN with IO0 high again");
  assert.deepEqual(portUse(), { opens: 1, closes: 0, hardResets: 0 }, "Reset keeps the log's port");
  await completeLogStart(t, a, dom.element("flash-button").listeners.get("click")());
  assert.equal(dom.root.dataset.finished, "true");
  assert.equal(a.writes, 1);
  assert.equal(a.erases, undefined, "Flash keeps Wi-Fi and HomeKit data");
  assert.equal(dom.element("serial-monitor-live").textContent, "Live", "the log follows the new firmware");
  assert.ok(serialPortLease(a), "the live log owns the port again");
  assert.deepEqual(portUse(), { opens: 1, closes: 0, hardResets: 0 },
    "the install borrows the open port and the log starts the new firmware");
  await completeLogStart(t, a, dom.element("clean-flash-button").listeners.get("click")());
  assert.deepEqual([a.erases, a.writes], [1, 2], "Clean flash erases before writing");
  assert.equal(dom.element("serial-monitor-live").textContent, "Live");
  await controller.disconnect();
  assert.equal(serialPortLease(a), undefined);
  assert.equal(a.readable, null);
  assert.deepEqual(portUse(), { opens: 1, closes: 1, hardResets: 0 }, "Disconnect is the only close");
  assert.equal(dom.element("connect-button").hidden, false);
  assert.match(logLines(dom, "status").join("\n"), /\] Installed 1\.2\.3$/m);
});

test("the log follows new lines only while it is scrolled to its end", async (t) => {
  t.mock.timers.enable({ apis: ["setTimeout"] });
  const a = lifecyclePort("A");
  const { controller, dom } = await attachedLifecycle(t, [a], { followLog: true });
  await completeLogStart(t, a, controller.connect());
  const log = dom.element("serial-monitor-output");
  log.clientHeight = 50;
  const scrollTo = (top) => { log.scrollTop = top; log.listeners.get("scroll")(); };
  const write = async (text) => { a.readController.enqueue(new TextEncoder().encode(text)); await drainNativeTasks(); };
  await write("first line\n");
  assert.equal(log.scrollTop, log.scrollHeight, "at the end the log follows");
  scrollTo(10);
  await write("second line\n");
  assert.equal(log.scrollTop, 10, "scrolled up, the view holds");
  scrollTo(log.scrollHeight - log.clientHeight - 8);
  await write("third line\n");
  assert.equal(log.scrollTop, log.scrollHeight, "back at the end it follows again");
  // Older lines are dropped above a held view; it keeps showing the same lines.
  await write(`${"x".repeat(59)}\n`.repeat(800));
  scrollTo(45000);
  const total = log.textContent.length + 60 * 1100;
  await write(`${"y".repeat(59)}\n`.repeat(1100));
  assert.ok(log.textContent.length < total, "the log was trimmed");
  assert.equal(log.scrollTop, 45000 - (total - log.textContent.length));
});

test("the live USB stream drives setup once; trimming cannot replay old QR or progress frames", async (t) => {
  t.mock.timers.enable({ apis: ["setTimeout"] });
  let state = emptySetup(), snapshots = 0, resets = 0;
  const a = lifecyclePort("A");
  const { controller, dom } = await attachedLifecycle(t, [a], { followLog: true,
    onSerialLine(text) { if (text.startsWith("SETUP_STATE ")) snapshots++; state = updateSetup(state, text); },
    onSessionReset() { resets++; state = emptySetup(); }
  });
  await completeLogStart(t, a, controller.connect());
  const log = dom.element("serial-monitor-output");
  const write = async (text) => { a.readController.enqueue(new TextEncoder().encode(text)); await drainNativeTasks(); };
  await write(`${"o".repeat(74)}\n`.repeat(1000));
  await write("MATTER_SETUP payload=MT:Y.K9042C00KA0648G00 manual=");
  assert.equal(state.matter, null);
  await write("34970112332\n");
  assert.ok(state.matter);
  assert.equal(log.children.some(row => row.children.some(node => node.className === "matter-log-qr")), false,
    "QR images belong to the card, not to log history");
  const ready = "SETUP_STATE matter=awaiting_homekit wifi=1 saved=1 paired=0 confirmed=0 restored=0 ready=1 error=0\n";
  await write(ready + "HOMEKIT_SETUP payload=X-HM://0042WQMBXABCD code=246-81-357\n");
  assert.equal(setupPresentation(state).stage, 3);
  assert.ok(state.homekit && !state.matter);
  for (const count of [500, 375]) await write(`${"n".repeat(79)}\n`.repeat(count));
  assert.equal(snapshots, 1, "retained log rendering is never treated as new device status");
  assert.equal(setupPresentation(state).stage, 3);
  await write("SETUP_LAN url=http://supramatic-hcp-esp32.local/\n");
  const link = log.children.flatMap(row => row.children).find(node => node.className === "matter-log-link");
  assert.equal(link.href, "http://supramatic-hcp-esp32.local/");
  await write(ready.replace('paired=0 confirmed=0', 'paired=1 confirmed=1'));
  assert.equal(setupPresentation(state).complete, true);
  assert.equal(state.homekit, null);
  await controller.disconnect();
  assert.ok(resets > 0);
  assert.equal(setupPresentation(state).visible, true);
});

test("monitor startup and board warnings preserve fragmented serial records", async (t) => {
  t.mock.timers.enable({ apis: ["setTimeout"] });
  const a = lifecyclePort("A");
  const lines = [];
  const { controller, dom } = await attachedLifecycle(t, [a], { followLog: true, onSerialLine: line => lines.push(line) });
  const start = controller.connect();
  await until(() => a.signals.length === 1);
  t.mock.timers.tick(100);
  await until(() => a.signals.length === 2);
  const send = async text => {
    a.readController.enqueue(new TextEncoder().encode(text));
    await drainNativeTasks();
  };
  await send("SETUP_HARDWARE board=xiao_");
  t.mock.timers.tick(250);
  await start;
  await send("esp32s3_bench button=BOOT\nMATTER_EVENT commissioning_");
  await send("complete\n");
  assert.equal(dom.element("flash-button").disabled, true);
  assert.equal(dom.element("clean-flash-button").disabled, true);
  assert.equal(logLines(dom, "warning").length, 1);
  assert.equal(lines.at(-1), "MATTER_EVENT commissioning_complete");
  await controller.disconnect();
});

test("a board-profile mismatch is logged once per console line, only for the fixed line shape", async (t) => {
  t.mock.timers.enable({ apis: ["setTimeout"] });
  const a = lifecyclePort("A");
  const { controller, dom } = await attachedLifecycle(t, [a], { followLog: true, board: "atoms3_lite_a131" });
  await completeLogStart(t, a, controller.connect());
  const encoder = new TextEncoder();
  a.readController.enqueue(encoder.encode("SETUP_HARDWARE board=xiao_esp32s3_bench button=BOOT button_gpio=0 uart_rx=44 uart_tx=43\n"));
  a.readController.enqueue(encoder.encode("SETUP_ACCESS ssid=" +
    "supramatic-hcp-esp32 auth=open url=http://192.0.2.1/ timeout=600s\n"));
  await drainNativeTasks();
  assert.deepEqual(logLines(dom, "warning").map((line) => line.replace(/^\[[^\]]+\] /, "")),
    ["Board profile mismatch: device xiao_esp32s3_bench, image atoms3_lite_a131"]);
  const before = logLines(dom, "status").length;
  a.readController.enqueue(encoder.encode("SETUP_HARDWARE board=<img src=x>\nSETUP_HARDWARE board=atoms3_lite_a131 button=Atom\n"));
  await drainNativeTasks();
  assert.equal(logLines(dom, "warning").length, 1, "neither a malformed nor the offered board warns");
  assert.equal(dom.element("flash-button").disabled, true);
  assert.equal(dom.element("clean-flash-button").disabled, true);
  await controller.install({ eraseFirst: true });
  assert.equal(a.writes, 0);
  assert.equal(logLines(dom, "status").length, before, "the firmware's own lines get no added commentary");
  // An incomplete device line stays apart from the installer's own time-stamped lines.
  a.readController.enqueue(encoder.encode("partial device text"));
  await drainNativeTasks();
  await completeLogStart(t, a, () => controller.reset());
  assert.ok(logLines(dom, "status").some((line) => /^\[[^\]]+\] Reset to firmware$/.test(line)));
  assert.ok(!logLines(dom).some((line) => /partial device text.*Reset to firmware/.test(line)));
  assert.ok(logLines(dom).includes("partial device text"), "the unfinished line is shown on its own before the status line");
});

test("other firmware, another partition table or an erased chip offer only Clean flash", async (t) => {
  const withoutMatter = partitionTableBytes(partitionRows().filter(([name]) => name !== "matter_nvs"));
  for (const [name, flash, installed] of [
    ["other firmware", flashImage({ 0x8000: PARTITION_TABLE, 0x80000: appHead("micropython", "v1.24.1") }), "micropython v1.24.1"],
    ["other partition table", flashImage({ 0x8000: withoutMatter, 0x80000: appHead() }), "supramatic-hcp-esp32 1.2.3"],
    ["erased chip", flashImage({}), "none"]
  ]) {
    await t.test(name, async (st) => {
      const a = lifecyclePort("A");
      a.flash = flash;
      const { controller, dom } = await attachedLifecycle(st, [a]);
      await controller.connect();
      assert.match(logLines(dom, "status").join("\n"), new RegExp(`\\] Installed: ${installed}[ ;]`));
      assert.match(logLines(dom, "warning").at(-1), /\] Clean flash required$/);
      assert.deepEqual([dom.element("flash-button").hidden, dom.element("flash-button").disabled], [true, true],
        "only Clean flash is offered");
      assert.deepEqual([dom.element("clean-flash-button").hidden, dom.element("clean-flash-button").disabled], [false, false]);
      await controller.install();
      assert.match(logLines(dom, "error").at(-1), /\] Flash refused: Clean flash required$/);
      assert.equal(a.writes, 0, "the API refuses a keep-data install as well");
      await dom.element("clean-flash-button").listeners.get("click")();
      assert.equal(a.erases, 1);
      assert.equal(a.writes, 1);
      assert.deepEqual([dom.element("flash-button").hidden, dom.element("flash-button").disabled], [false, false],
        "after installing, updates keep data again");
    });
  }
});

test("Flash rechecks device identity and layout immediately before writing", async (t) => {
  const a = lifecyclePort("A");
  const { controller, dom } = await attachedLifecycle(t, [a]);
  await controller.connect();
  a.flash = flashImage({ 0x8000: partitionTableBytes(partitionRows().filter(([name]) => name !== "matter_nvs")),
    0x80000: appHead() });
  await controller.install();
  assert.equal(a.writes, 0);
  assert.match(logLines(dom, "error").at(-1), /partition layout must match/);
  const fixture = firmwareFixture();
  const fake = fakeEsptool();
  const offer = await fixture.load();
  await assert.rejects(flashDevice({
    port: { getInfo() { return {}; } }, offer, eraseFirst: true,
    expectedMac: "02:00:00:00:00:02",
    TransportCtor: fake.Transport, FlasherCtor: fake.Loader, fetchImpl: fixture.fetch
  }), { name: "DeviceChangedError" });
  assert.equal(fake.writes.length, 0);
  assert.ok(!fake.calls.includes("erase"));
});

test("a stuck flash read leaves the firmware unknown and disables keep-data Flash", async (t) => {
  t.mock.timers.enable({ apis: ["setTimeout"] });
  const a = lifecyclePort("A");
  const reads = [];
  a.flash = (offset) => { reads.push(offset); return new Promise(() => {}); };
  const { controller, dom } = await attachedLifecycle(t, [a]);
  const connecting = controller.connect();
  await until(() => reads.length === 1);
  t.mock.timers.tick(2499);
  await drainNativeTasks();
  assert.equal(dom.root.dataset.connected, "false", "each read gets 2.5 s");
  t.mock.timers.tick(1);
  await connecting;
  assert.deepEqual(reads, [0x8000], "no further reads after a timeout");
  assert.equal(dom.root.dataset.connected, "true");
  assert.equal(serialPortLease(a), undefined, "the probe closed the port normally");
  assert.match(logLines(dom, "warning").join("\n"),
    /\] Installed firmware unknown: Reading flash at 0x8000 timed out\.$/);
  assert.deepEqual(["flash-button", "clean-flash-button"].map((id) => [dom.element(id).hidden, dom.element(id).disabled]),
    [[true, true], [false, false]], "only explicitly confirmed Clean flash remains available");
  a.flash = null;
  await controller.install();
  assert.deepEqual([a.erases, a.writes], [undefined, 0], "an unverified layout cannot be written");
});

test("the Disconnect button also unpairs exactly the connected port", async (t) => {
  const [a, b] = ["A", "B"].map((name) => lifecyclePort(name));
  const { controller, serial, dom } = await attachedLifecycle(t, [a, b], { forget: true });
  serial.choice = b;
  await controller.connect();
  const chooserCalls = serial.chooserCalls;
  await dom.element("disconnect-button").listeners.get("click")();
  assert.deepEqual([a.forgets, b.forgets], [0, 1], "only the connected port is released");
  assert.equal(serial.chooserCalls, chooserCalls, "without asking which port");
  assert.deepEqual(serial.grants, [a]);
  assert.equal(b.readable, null);
  assert.equal(controller.getSelectedPort(), null);
  assert.equal(dom.element("connect-button").hidden, false);
  assert.match(dom.element("serial-monitor-output").textContent, /\] Port unpaired$/m);
  assert.deepEqual(logLines(dom, "error"), []);
  await dom.element("disconnect-button").listeners.get("click")();
  assert.deepEqual([a.forgets, b.forgets], [0, 1], "nothing connected: nothing to unpair");
});

test("Disconnect during a check waits for the port before unpairing it", async (t) => {
  t.mock.timers.enable({ apis: ["setTimeout"] });
  const a = lifecyclePort("A");
  a.mainWait = pendingNative();
  a.mainEntered = pendingNative();
  const { controller, dom } = await attachedLifecycle(t, [a], { forget: true });
  const probing = controller.connect();
  await a.mainEntered.promise;
  const disconnecting = dom.element("disconnect-button").listeners.get("click")();
  await drainNativeTasks();
  t.mock.timers.tick(2000);
  await drainNativeTasks();
  assert.equal(controller.getSelectedPort(), null);
  assert.ok(serialPortLease(a), "the flasher is still trying to connect");
  assert.equal(a.forgets, 0, "not while the cancelled probe owns the port");
  a.mainWait.resolve();
  await probing;
  await disconnecting;
  assert.equal(serialPortLease(a), undefined);
  assert.equal(a.forgets, 1, "unpaired once the port is free");
  assert.match(logLines(dom, "status").at(-1), /\] Port unpaired$/);
});

test("Disconnect stops a live log before unpairing; unplugging and older browsers only disconnect", async (t) => {
  t.mock.timers.enable({ apis: ["setTimeout"] });
  const a = lifecyclePort("A");
  const { controller, serial, dom } = await attachedLifecycle(t, [a], { forget: true });
  await controller.connect();
  await finishSignalReset(t, controller.startMonitor());
  assert.equal(dom.element("serial-monitor-live").textContent, "Live");
  await dom.element("disconnect-button").listeners.get("click")();
  assert.equal(a.forgets, 1);
  assert.equal(a.readable, null, "the log was stopped and the port closed before forgetting");
  assert.equal(serialPortLease(a), undefined);
  assert.equal(dom.element("serial-monitor-live").textContent, "Stopped");

  serial.grants = [a];
  await controller.connect();
  await serial.listeners.get("disconnect")[0]({ port: a });
  assert.equal(controller.getSelectedPort(), null, "unplugging disconnects");
  assert.equal(a.forgets, 1, "but keeps the pairing");

  const b = lifecyclePort("B");
  const plain = await attachedLifecycle(t, [b]);
  await plain.controller.connect();
  await plain.dom.element("disconnect-button").listeners.get("click")();
  assert.equal(b.forgets, 0, "without SerialPort.forget nothing is unpaired");
  assert.equal(plain.controller.getSelectedPort(), null);
  assert.deepEqual(logLines(plain.dom, "error"), []);
});

test("?trace adds packet trace lines to the log as whole lines, and only then", async (t) => {
  const a = lifecyclePort("A");
  const traced = await attachedLifecycle(t, [a], { trace: true });
  await traced.controller.connect();
  assert.ok(logLines(traced.dom).some((line) => /^TRACE \+\d+ ms main packet A$/.test(line)));
  assert.ok(logLines(traced.dom).some((line) => line === "native A"), "flasher's own line stays apart from the trace");
  const b = lifecyclePort("B");
  const plain = await attachedLifecycle(t, [b]);
  await plain.controller.connect();
  assert.doesNotMatch(plain.dom.element("serial-monitor-output").textContent, /TRACE/);
});

test("a single paired port reconnects without the chooser after a reload or a replug", async (t) => {
  const [a, b] = ["A", "B"].map((name) => lifecyclePort(name));
  const { controller, serial, dom } = await attachedLifecycle(t, [a, b], { forget: true });
  await controller.reconnectPaired();
  assert.deepEqual([controller.getSelectedPort(), serial.chooserCalls], [null, 0], "two paired ports are left to the chooser");
  serial.grants = [];
  await controller.reconnectPaired();
  assert.equal(controller.getSelectedPort(), null, "nothing paired: nothing to reconnect");
  serial.grants = [b];
  await controller.reconnectPaired();
  assert.deepEqual([controller.getSelectedPort(), serial.chooserCalls], [b, 0], "the paired port is used without asking");
  assert.deepEqual([dom.element("connect-button").hidden, dom.element("disconnect-button").hidden], [true, false]);
  assert.match(logLines(dom, "status").join("\n"), /\] Probe \(paired port\)$/m);
  assert.equal(b.opens, 1, "the check is the only open");
  await controller.reconnectPaired();
  assert.equal(b.opens, 1, "an existing connection is kept");

  await dom.element("disconnect-button").listeners.get("click")();
  await serial.listeners.get("connect")[0]();
  assert.equal(controller.getSelectedPort(), null, "Disconnect unpaired B, so plugging it in again does nothing");
  serial.grants = [a];
  await serial.listeners.get("connect")[0]();
  assert.equal(controller.getSelectedPort(), a, "plugging in a paired device reconnects it");

  await controller.disconnect();
  const chooserCalls = serial.chooserCalls;
  await dom.element("connect-button").listeners.get("click")();
  assert.equal(serial.chooserCalls, chooserCalls + 1, "a manual Connect asks even with one paired port");

  await controller.disconnect();
  a.mainError = new Error("no answer from the bootloader");
  await controller.reconnectPaired();
  assert.equal(controller.getSelectedPort(), a);
  assert.match(logLines(dom, "error").at(-1), /Probe failed: no answer from the bootloader/);
  a.mainError = null;
  await serial.listeners.get("connect")[0]();
  assert.equal(controller.isConnected(), true, "after a failed check, plugging the device in again retries");
});

test("a busy paired port is retried quietly by the check itself and gets one line", async (t) => {
  const a = lifecyclePort("A");
  // Like Chrome: a port that failed to open reports "already closed" on close.
  const close = a.close.bind(a);
  a.close = async () => {
    if (!a.readable) throw new DOMException("The port is already closed.", "InvalidStateError");
    return close();
  };
  const { controller, serial, dom } = await attachedLifecycle(t, [a], { forget: true });
  const probes = () => logLines(dom, "status").filter((line) => line.endsWith("Probe (paired port)")).length;

  a.openFailures = 1; // still closing after a reload
  await controller.reconnectPaired();
  assert.equal(controller.isConnected(), true);
  assert.deepEqual([a.opens, probes(), logLines(dom, "error"), logLines(dom, "warning")], [2, 1, [], []],
    "one failed open, then the check; no noise in the log");

  await controller.disconnect();
  a.opens = 0;
  a.openFailures = 3; // held by another tab
  await controller.reconnectPaired();
  assert.deepEqual([controller.isConnected(), a.opens, probes()], [false, 3, 1], "three opens at most, no further probe line");
  assert.match(logLines(dom, "warning").at(-1), /\] Paired port busy \(open in another tab or program\)$/);

  a.opens = 0;
  a.openFailures = 1;
  await dom.element("connect-button").listeners.get("click")();
  assert.match(logLines(dom, "error").at(-1), /\] Probe failed: port busy \(open in another tab or program\)$/);
  assert.equal(serialPortLease(a), undefined, "a port that never opened is not held as reserved");
  assert.equal(serial.chooserCalls, 1);

  a.mainError = new Error("no answer from the bootloader");
  a.opens = 0;
  await controller.reconnectPaired();
  assert.deepEqual([controller.isConnected(), a.opens], [false, 1], "a device that does not answer is not retried");
});

test("the clicked flash button shows the progress and is cleared afterwards", async (t) => {
  const a = lifecyclePort("A");
  const { controller, dom } = await attachedLifecycle(t, [a]);
  await controller.connect();
  const [flash, clean] = ["flash-button", "clean-flash-button"].map((id) => dom.element(id));
  for (const [button, other] of [[clean, flash], [flash, clean]]) {
    a.writeWait = pendingNative();
    a.writeEntered = pendingNative();
    const installing = button.listeners.get("click")();
    await a.writeEntered.promise;
    assert.equal(button.dataset.progress, "0");
    assert.equal(button.style["--progress"], "0%");
    assert.equal(other.dataset.progress, undefined, "only the clicked button fills");
    a.writeWait.resolve();
    await installing;
    assert.deepEqual([button.dataset.progress, button.style["--progress"]], [undefined, undefined], "cleared after installing");
  }
  a.writeError = new Error("write failed");
  a.writeWait = null;
  await flash.listeners.get("click")();
  assert.equal(flash.dataset.progress, undefined, "cleared after a failure too");
});

test("a port is forgotten only while paired, closed, unowned and not blocked, under its own lease", async () => {
  const port = { readable: null, writable: null, forgotten: 0, leaseDuringForget: null };
  port.forget = async () => { port.forgotten++; port.leaseDuringForget = serialPortLease(port)?.kind; };
  const serial = { grants: [port], async getPorts() { return [...this.grants]; } };
  const blocked = { isReleaseBlocked: () => true };

  serial.grants = [];
  await assert.rejects(forgetSerialPort(serial, port), { name: "NotFoundError" });
  serial.grants = [port];
  port.readable = {};
  await assert.rejects(forgetSerialPort(serial, port), { name: "InvalidStateError", message: /still open/ });
  port.readable = null;
  const probe = acquireSerialPortLease(port, "probe");
  await assert.rejects(forgetSerialPort(serial, port), { name: "InvalidStateError", message: /^Port busy/ });
  releaseSerialPortLease(probe);
  await assert.rejects(forgetSerialPort(serial, port, { controller: blocked }), { name: "InvalidStateError" });
  assert.equal(port.forgotten, 0, "no refused request reached the browser");

  assert.equal(await forgetSerialPort(serial, port), port);
  assert.deepEqual([port.forgotten, port.leaseDuringForget], [1, "release"], "forgotten under the release lease");
  assert.equal(serialPortLease(port), undefined, "and the lease is returned afterwards");
});

test("installed firmware inspection follows the ESP-IDF partition, otadata and app formats", async () => {
  // Vectors from binascii.crc32(struct.pack("<I", seq), 0xFFFFFFFF), the formula of ESP-IDF otatool.py.
  assert.equal(otaSequenceCrc(1), 0x4743989a);
  assert.equal(otaSequenceCrc(2), 0x55f63774);
  assert.equal(otaSequenceCrc(0x12345678), 0x71d6a731);
  const partitions = parsePartitionTable(PARTITION_TABLE);
  assert.deepEqual(partitions.map(({ label, offset }) => [label, offset]),
    partitionRows().map(([name, , , offset]) => [name, Number(offset)]));
  const boot = (entries) => selectBootPartition(partitions, entries).label;
  assert.equal(boot([]), "ota_0", "no valid otadata boots ota_0");
  assert.equal(boot([otadataEntry(1), otadataEntry(2)]), "ota_1");
  assert.equal(boot([otadataEntry(3), otadataEntry(2)]), "ota_0");
  assert.equal(boot([otadataEntry(1), otadataEntry(2, 2, 0)]), "ota_0", "wrong CRC");
  assert.equal(boot([otadataEntry(1), otadataEntry(2, 0)]), "ota_1", "ESP_OTA_IMG_NEW");
  assert.equal(boot([otadataEntry(1), otadataEntry(2, 1)]), "ota_0", "ESP_OTA_IMG_PENDING_VERIFY");
  assert.equal(boot([otadataEntry(1), otadataEntry(2, 3)]), "ota_0", "ESP_OTA_IMG_INVALID");
  assert.equal(boot([otadataEntry(1), otadataEntry(2, 4)]), "ota_0", "ESP_OTA_IMG_ABORTED");
  assert.equal(boot([otadataEntry(1), otadataEntry(2, 0xffffffff)]), "ota_1", "ESP_OTA_IMG_UNDEFINED");

  // Interrupted OTA probation (ota_1 in PENDING_VERIFY) boots ota_0 on the configured rollback bootloader.
  const rollbackFlash = flashImage({
    0x8000: PARTITION_TABLE,
    0x20000: otadataEntry(1, 2),
    0x21000: otadataEntry(2, 1),
    0x80000: appHead("supramatic-hcp-esp32", "0.7.77"),
    0x400000: appHead("supramatic-hcp-esp32", "0.7.78")
  });
  const rollbackLoader = { async readFlash(offset, length) { return rollbackFlash(offset, length); } };
  assert.deepEqual(await inspectInstalledFirmware(rollbackLoader, PARTITION_TABLE, "8MB"), {
    layoutMatches: true, firmware: { version: "0.7.77", project: "supramatic-hcp-esp32" }, slot: "ota_0"
  });
  assert.deepEqual(parseAppDescription(appHead("supramatic-hcp-esp32", "0.2.10-setup")),
    { version: "0.2.10-setup", project: "supramatic-hcp-esp32" });
  const withoutMagic = appHead();
  withoutMagic.writeUInt32LE(0, 0x20);
  assert.equal(parseAppDescription(withoutMagic), null);
  assert.equal(parseAppDescription(appHead("\u00ffbad")).project, "", "non-printable names are dropped");

  const reads = [];
  const flash = flashImage({ 0x8000: PARTITION_TABLE, 0x20000: otadataEntry(1), 0x21000: otadataEntry(2),
    0x400000: appHead("supramatic-hcp-esp32", "0.2.10-setup") });
  const loader = { async readFlash(offset, length) { reads.push([offset, length]); return flash(offset, length); } };
  assert.deepEqual(await inspectInstalledFirmware(loader, PARTITION_TABLE, "8MB"), {
    layoutMatches: true, firmware: { version: "0.2.10-setup", project: "supramatic-hcp-esp32" }, slot: "ota_1"
  });
  assert.deepEqual(reads, [[0x8000, 0x100], [0x8100, 0x100], [0x20000, 32], [0x21000, 32], [0x400000, 0x70]],
    "the table is read in small steps up to its end, then otadata and the app head");
  // gen_esp32part.py ends the table with an MD5 entry; nothing after it is compared or read.
  const withMd5 = Buffer.from(PARTITION_TABLE);
  withMd5.fill(0xff, 256, 288);
  withMd5.writeUInt16LE(0xebeb, 256);
  assert.equal(partitionTableLength(withMd5), 288);
  assert.equal(partitionTableLength(PARTITION_TABLE), 256);
  assert.equal(partitionTableLength(PARTITION_TABLE.subarray(0, 0x100)), undefined, "the end is not reached yet");
  assert.equal(partitionTableLength(new Uint8Array(32).fill(0xff)), 0);
  const md5Reads = [];
  const md5Flash = flashImage({ 0x8000: withMd5, 0x80000: appHead() });
  const md5Loader = { async readFlash(offset, length) { md5Reads.push([offset, length]); return md5Flash(offset, length); } };
  assert.equal((await inspectInstalledFirmware(md5Loader, withMd5, "8MB")).layoutMatches, true);
  assert.equal((await inspectInstalledFirmware(md5Loader, PARTITION_TABLE, "8MB")).layoutMatches, false, "a different end differs");
  const erasedReads = [];
  const erased = { async readFlash(offset, length) { erasedReads.push(offset); return new Uint8Array(length).fill(0xff); } };
  assert.deepEqual(await inspectInstalledFirmware(erased, PARTITION_TABLE, "8MB"), { layoutMatches: false, firmware: null, slot: "" });
  assert.deepEqual(erasedReads, [0x8000], "an erased table ends in its first step");
  const short = { async readFlash() { return new Uint8Array(4); } };
  await assert.rejects(inspectInstalledFirmware(short, PARTITION_TABLE, "8MB"), { name: "FlashReadError" });

  // Short reads in either OTA selection sector must fail instead of falling back to the inactive slot.
  const dualSlotFlash = flashImage({
    0x8000: PARTITION_TABLE,
    0x20000: otadataEntry(1),
    0x21000: otadataEntry(2),
    0x80000: appHead("supramatic-hcp-esp32", "0.7.75"),
    0x400000: appHead("foreign-firmware", "9.9.9")
  });
  const fullDual = { async readFlash(offset, length) { return dualSlotFlash(offset, length); } };
  assert.deepEqual(await inspectInstalledFirmware(fullDual, PARTITION_TABLE, "8MB"), {
    layoutMatches: true, firmware: { version: "9.9.9", project: "foreign-firmware" }, slot: "ota_1"
  });
  for (const shortOffset of [0x20000, 0x21000, 0x400000]) {
    const shortSectorLoader = {
      async readFlash(offset, length) {
        if (offset === shortOffset) return new Uint8Array(length - 1).fill(0xff);
        return dualSlotFlash(offset, length);
      }
    };
    await assert.rejects(inspectInstalledFirmware(shortSectorLoader, PARTITION_TABLE, "8MB"), { name: "FlashReadError" });
  }
  // An erased (all-0xff, full 32-byte) OTA record is distinct from an incomplete read and falls back to the valid sector.
  const erasedSecond = flashImage({
    0x8000: PARTITION_TABLE,
    0x20000: otadataEntry(1),
    0x80000: appHead("supramatic-hcp-esp32", "0.7.75"),
    0x400000: appHead("foreign-firmware", "9.9.9")
  });
  const erasedSecondLoader = { async readFlash(offset, length) { return erasedSecond(offset, length); } };
  assert.deepEqual(await inspectInstalledFirmware(erasedSecondLoader, PARTITION_TABLE, "8MB"), {
    layoutMatches: true, firmware: { version: "0.7.75", project: "supramatic-hcp-esp32" }, slot: "ota_0"
  });

  // NVS-preserving Flash must reject when either OTA selection read is short, even if ota_0 matches.
  for (const shortOffset of [0x20000, 0x21000]) {
    const fixture = firmwareFixture();
    const offer = await fixture.load();
    const fake = fakeEsptool();
    class ShortOtaLoader extends fake.Loader {
      async readFlash(offset, length) {
        if (offset === shortOffset) return new Uint8Array(16);
        return dualSlotFlash(offset, length);
      }
    }
    await assert.rejects(flashDevice({
      port: { getInfo() { return {}; } }, offer, eraseFirst: false,
      TransportCtor: fake.Transport, FlasherCtor: ShortOtaLoader, fetchImpl: fixture.fetch
    }), { name: "FlashReadError" });
    assert.equal(fake.calls.includes("write"), false);
    assert.equal(fake.calls.includes("erase"), false);
  }
});

test("the probe compares the installed layout only with the verified offer's partition table", async () => {
  const fixture = firmwareFixture();
  const offer = await fixture.load();
  const table = await fetchOfferPart(offer, OFFICIAL_PARTS[1].path, fixture.fetch);
  assert.ok(Buffer.from(table).equals(PARTITION_TABLE));
  await assert.rejects(fetchOfferPart(offer, "elsewhere.bin", fixture.fetch), /not part of the displayed firmware offer/);
  fixture.payloads.get(OFFICIAL_PARTS[1].path)[0] ^= 1;
  await assert.rejects(fetchOfferPart(offer, OFFICIAL_PARTS[1].path, fixture.fetch), /no longer matches/);
  const fake = fakeEsptool();
  const result = await probeDevice({ port: { getInfo() { return {}; } }, manifest: offer.manifest,
    expectedPartitionTable: PARTITION_TABLE, TransportCtor: fake.Transport, FlasherCtor: fake.Loader });
  assert.deepEqual(result.installed, { layoutMatches: true, firmware: { version: "1.2.3", project: "supramatic-hcp-esp32" }, slot: "ota_0" });
  assert.equal(result.mac, TEST_MAC);
  assert.equal(fake.calls.at(-2), "reset:hard_reset", "the probe still leaves the stub with a hard reset");
});

test("the standalone transport opens the port with a buffer far above a 4-KiB flash read block", async () => {
  const fixture = firmwareFixture();
  const offer = await fixture.load();
  const fake = fakeEsptool();
  const port = { getInfo() { return {}; } };
  await probeDevice({ port, manifest: offer.manifest, expectedPartitionTable: PARTITION_TABLE,
    TransportCtor: fake.Transport, FlasherCtor: fake.Loader });
  await flashDevice({ port, offer, eraseFirst: false, TransportCtor: fake.Transport, FlasherCtor: fake.Loader,
    fetchImpl: fixture.fetch });
  // Web Serial's default is 255 bytes; with it, Chrome received 830 of 3072 bytes from the stub.
  assert.deepEqual(fake.transportOptions.map((options) => options.bufferSize), [0x10000, 0x10000]);
});

test("Disconnect during the check's hand-over still closes the port it handed on", async (t) => {
  const a = lifecyclePort("A");
  // the flasher still holds a writer, so the hand-over waits for it.
  a.heldWriter = { locked: true };
  const { controller, dom } = await attachedLifecycle(t, [a], { followLog: true });
  const connecting = controller.connect();
  await until(() => a.resets === 0 && a.flashIds === 1 && serialPortLease(a)?.phase === "cleanup");
  const disconnecting = controller.disconnect();
  a.heldWriter.locked = false;
  await connecting;
  await disconnecting;
  assert.deepEqual([a.isOpen, a.opens, a.closes, a.resets], [false, 1, 1, 0],
    "handed on during the Disconnect, then closed by it; no log was started");
  assert.deepEqual(a.signals, [
    { dataTerminalReady: false, requestToSend: true }, { dataTerminalReady: false, requestToSend: false }
  ], "the chip left in the flasher is reset into the firmware before the close");
  assert.equal(serialPortLease(a), undefined);
  assert.deepEqual(logLines(dom, "error"), []);
});

test("Disconnect during the check with the live log resets the chip into the firmware and closes", async (t) => {
  const a = lifecyclePort("A");
  a.mainWait = pendingNative();
  a.mainEntered = pendingNative();
  const { controller } = await attachedLifecycle(t, [a], { followLog: true });
  const probing = controller.connect();
  await a.mainEntered.promise;
  const disconnecting = controller.disconnect();
  a.mainWait.resolve();
  await probing;
  await disconnecting;
  assert.deepEqual([a.isOpen, a.closes, a.resets, a.signals.length], [false, 1, 1, 0],
    "a cancelled check never hands its port on: the flasher resets the chip and closes");
});

test("Disconnect during the last read of the check still resets the chip through the flasher", async (t) => {
  const a = lifecyclePort("A");
  // The app header is the last read; the check treats a failed read as unknown and finishes.
  const lastRead = pendingNative();
  a.flash = (offset, length) => offset === 0x80000 ? lastRead.promise.then(() => INSTALLED_FLASH(offset, length)) : INSTALLED_FLASH(offset, length);
  const { controller } = await attachedLifecycle(t, [a], { followLog: true });
  const probing = controller.connect();
  await until(() => a.isOpen && serialPortLease(a)?.phase === "probe" && a.flashIds === 1);
  await drainNativeTasks();
  const disconnecting = controller.disconnect();
  lastRead.resolve();
  await probing;
  await disconnecting;
  assert.deepEqual([a.isOpen, a.closes, a.resets, a.signals.length], [false, 1, 1, 0],
    "cancelled while reading: not handed on, reset by the flasher and closed");
});

test("a check or install with keepOpen hands the open port on without a hard reset or a close", async () => {
  const fixture = firmwareFixture();
  const offer = await fixture.load();
  const fake = lifecycleEsptool();
  const port = lifecyclePort("A");
  const use = () => [port.opens, port.closes, port.resets, port.isOpen, Boolean(serialPortLease(port))];
  await probeDevice({ port, manifest: offer.manifest, expectedPartitionTable: PARTITION_TABLE,
    TransportCtor: fake.Transport, FlasherCtor: fake.Loader, keepOpen: true });
  assert.deepEqual(use(), [1, 0, 0, true, false], "the check leaves the port open and unowned");
  await flashDevice({ port, offer, eraseFirst: false, TransportCtor: fake.Transport, FlasherCtor: fake.Loader,
    fetchImpl: fixture.fetch, keepOpen: true });
  assert.deepEqual(use(), [1, 0, 0, true, false], "the install reuses it and leaves it open");
  assert.equal(port.writes, 1);
  await probeDevice({ port, manifest: offer.manifest, expectedPartitionTable: PARTITION_TABLE,
    TransportCtor: fake.Transport, FlasherCtor: fake.Loader });
  assert.deepEqual(use(), [1, 1, 1, false, false], "without keepOpen the check resets the chip and closes");
  port.mainError = new Error("no answer");
  await assert.rejects(probeDevice({ port, manifest: offer.manifest, TransportCtor: fake.Transport,
    FlasherCtor: fake.Loader, keepOpen: true }), /no answer/);
  assert.deepEqual(use(), [2, 2, 1, false, false], "a failed check never hands a port on");
});

test("WebSerialTransport uses an open port and ends its read loop without closing", async () => {
  const port = lifecyclePort("A");
  let opened = 0;
  const transport = new WebSerialTransport(port, { onOpened: () => { opened++; } });
  await transport.connect(115200, { bufferSize: 0x10000 });
  await transport.connect(115200, { bufferSize: 0x10000 });
  assert.deepEqual([port.opens, opened, transport.baudRate], [1, 2, 115200], "an open port is not opened again");
  await drainNativeTasks();
  assert.equal(port.readable.locked, true);
  assert.equal(transport.reading, true);
  await transport.release();
  assert.deepEqual(
    [port.isOpen, port.closes, port.readable.locked, transport.reader, transport.reading, Boolean(transport.readLoopPromise)],
    [true, 0, false, null, false, false]
  );
});

test("the board-profile parser matches the firmware's printf format", () => {
  const source = fs.readFileSync(new URL("../main/provisioning.cpp", import.meta.url), "utf8");
  const boards = fs.readFileSync(new URL("../main/board_profile.hpp", import.meta.url), "utf8");
  const format = (prefix) => new RegExp(`"(${prefix} [^"]*)\\\\n"`).exec(source)[1];
  const names = Array.from(boards.matchAll(/char\s+name\[\]\s*=\s*"([^"]+)"/g), (match) => match[1]);
  assert.deepEqual(names, ["atoms3_lite_a131"]);
  for (const name of names) {
    const line = format("SETUP_HARDWARE").replace("%s", name).replace("%s", "BOOT").replace(/%d/g, "0");
    assert.equal(hardwareBoard(line), name);
  }
  assert.equal(hardwareBoard("SETUP_HARDWARE board=Atom<script>"), "");
});

test("the installer's flash plan constants mirror partitions.csv", () => {
  const rows = new Map();
  for (const raw of fs.readFileSync(new URL("../partitions.csv", import.meta.url), "utf8").split("\n")) {
    const line = raw.trim();
    if (!line || line.startsWith("#")) continue;
    const [name, , , offset, size] = line.split(",").map((field) => field.trim());
    rows.set(name, { start: Number(offset), end: Number(offset) + Number(size) });
  }
  const source = fs.readFileSync(new URL("../installer/web-installer.mjs", import.meta.url), "utf8");
  const preserved = new Map(Array.from(
    source.matchAll(/\{ name: "([a-z_]+)", start: (0x[0-9a-f]+), end: (0x[0-9a-f]+) \}/g),
    ([, name, start, end]) => [name, { start: Number(start), end: Number(end) }]
  ));
  assert.deepEqual([...preserved.keys()], ["nvs", "phy_init", "matter_nvs", "factory_data", "coredump"]);
  for (const [name, range] of preserved) assert.deepEqual(range, rows.get(name), name);
  const parts = Array.from(source.matchAll(/\{ path: [^,]+, offset: (0x[0-9a-f]+|0), end: (0x[0-9a-f]+) \}/g),
    ([, offset, end]) => ({ start: Number(offset), end: Number(end) }));
  assert.deepEqual(parts, [
    { start: 0, end: 0x8000 },
    { start: 0x8000, end: rows.get("nvs").start },
    rows.get("otadata"),
    rows.get("ota_0")
  ]);
});

test("the framed log stays accessible through connect, cancellation, errors, Disconnect and unplug", async (t) => {
  const a = lifecyclePort("A");
  const { controller, serial, dom } = await attachedLifecycle(t, [a], { forget: true });
  const log = () => [dom.root.dataset.log, dom.element("serial-log").attributes.get("aria-hidden"), dom.element("serial-log").inert];
  const chooser = serial.requestPort;
  serial.requestPort = async () => { throw new DOMException("No port selected.", "NotFoundError"); };
  await controller.connect();
  assert.deepEqual(log(), [undefined, undefined, undefined], "a cancelled chooser does not hide the log");
  serial.requestPort = chooser;
  await controller.connect();
  assert.deepEqual(log(), [undefined, undefined, undefined], "connecting leaves visibility with the page");
  await dom.element("disconnect-button").listeners.get("click")();
  assert.deepEqual(log(), [undefined, undefined, undefined], "Disconnect leaves the log readable");
  a.mainError = new Error("no sync");
  await controller.connect();
  assert.match(logLines(dom, "error").at(-1), /\] Probe failed: no sync$/);
  assert.deepEqual(log(), [undefined, undefined, undefined], "a failed check leaves the log readable");
  delete a.mainError;
  await controller.disconnect();
  await controller.connect();
  assert.deepEqual(log(), [undefined, undefined, undefined]);
  await serial.listeners.get("disconnect")[0]({ port: a });
  assert.deepEqual(log(), [undefined, undefined, undefined], "unplugging leaves the log readable");
});

test("the framed log reports Web Serial errors without changing visibility", async (t) => {
  const priorLocation = globalThis.location;
  const priorSecureContext = globalThis.isSecureContext;
  globalThis.location = { href: "https://example.test/dev/index.html" };
  globalThis.isSecureContext = true;
  t.after(() => { globalThis.location = priorLocation; globalThis.isSecureContext = priorSecureContext; });
  const dom = installerDom();
  const fake = lifecycleEsptool();
  const fixture = firmwareFixture();
  const controller = attachWebInstaller({ root: dom.root, serial: undefined, TransportCtor: fake.Transport,
    FlasherCtor: fake.Loader, fetchImpl: fixture.fetch, cryptoImpl: webcrypto });
  await controller.ready;
  assert.match(logLines(dom, "error").at(-1), /\] Web Serial unavailable \(Chrome or Edge required\)$/);
  assert.deepEqual([dom.root.dataset.log, dom.element("serial-log").attributes.get("aria-hidden"), dom.element("serial-log").inert],
    [undefined, undefined, undefined]);
});

test("quarantined port resolves portReleased immediately on Disconnect without hanging for timer", async (t) => {
  t.mock.timers.enable({ apis: ["setTimeout"] });
  const a = lifecyclePort("A");
  const { controller, dom } = await attachedLifecycle(t, [a], { forget: true });
  await controller.connect();
  await finishSignalReset(t, controller.startMonitor());
  a.close = async () => { a.closes++; };
  await dom.element("disconnect-button").listeners.get("click")();
  assert.equal(serialPortLease(a).phase, "quarantined");
  assert.equal(a.forgets, 0);
});

test("md5Hex matches RFC 1321 and writeFlash enables per-part flash MD5 verification", async (t) => {
  for (const [text, expected] of [
    ["", "d41d8cd98f00b204e9800998ecf8427e"],
    ["a", "0cc175b9c0f1b6a831c399e269772661"],
    ["abc", "900150983cd24fb0d6963f7d28e17f72"],
    ["message digest", "f96b697d7cb7938d525a2f31aaf161d0"],
    ["abcdefghijklmnopqrstuvwxyz", "c3fcd3d76192e4007dfb496cca67e13b"],
    ["ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789", "d174ab98d277d9f5a5611c2c9f419d9f"]
  ]) {
    const bytes = new TextEncoder().encode(text);
    assert.equal(md5Hex(bytes), expected);
    assert.equal(md5Hex(bytes), createHash("md5").update(bytes).digest("hex"));
  }
  // Edge padding lengths (55, 56, 63, 64, 65, 128, 4096 bytes) and non-zero subarray byteOffset.
  for (const size of [1, 55, 56, 63, 64, 65, 128, 4096]) {
    const padded = new Uint8Array(size + 7);
    for (let i = 0; i < padded.length; i++) padded[i] = (i * 37 + 13) & 0xff;
    const slice = padded.subarray(3, 3 + size);
    assert.equal(md5Hex(slice), createHash("md5").update(slice).digest("hex"));
  }
  assert.throws(() => md5Hex("not-bytes"), TypeError);

  const fixture = firmwareFixture();
  const offer = await fixture.load();
  const fake = fakeEsptool();
  const port = { getInfo() { return { usbVendorId: 0x303a, usbProductId: 0x1001 }; } };
  await flashDevice({
    port, offer, eraseFirst: false, TransportCtor: fake.Transport, FlasherCtor: fake.Loader,
    fetchImpl: fixture.fetch
  });
  assert.equal(fake.writes.length, 1);
  assert.equal(fake.writes[0].compress, true);
  assert.equal(fake.writes[0].eraseAll, false);

  // An MD5 mismatch thrown by the flasher fails installation and never reports Installed.
  const a = lifecyclePort("A");
  const { controller, dom, fake: failFake } = await attachedLifecycle(t, [a]);
  failFake.Loader.prototype.writeFlash = async function writeFlash() {
    throw new Error("MD5 of file does not match data in flash!");
  };
  await controller.connect();
  await controller.install({ eraseFirst: false });
  assert.equal(dom.root.dataset.finished, "false");
  assert.match(logLines(dom, "error").at(-1), /MD5 of file does not match data in flash!/);
  assert.ok(!logLines(dom).some((line) => line.includes("Installed ")));

  // Real EspSerialFlasher.writeFlash pads to 4 bytes with 0xFF and verifies against flashMd5sum
  // (both passing and failing on mismatch).
  const sample = new Uint8Array([0x01, 0x02, 0x03, 0x04, 0x05]);
  const padded = new Uint8Array([0x01, 0x02, 0x03, 0x04, 0x05, 0xff, 0xff, 0xff]);
  const expectedMd5 = createHash("md5").update(padded).digest("hex");
  const makeStandaloneFlasher = (flashMd5) => {
    const flasher = new EspSerialFlasher({ transport: { trace() {} } });
    flasher.isStub = true;
    flasher.chip = { chipName: "ESP32-S3" };
    flasher.flashDeflBegin = async () => 1;
    flasher.flashDeflBlock = async () => {};
    flasher.flashDeflFinish = async () => {};
    flasher.md5Calls = 0;
    flasher.flashMd5sum = async (addr, size) => {
      flasher.md5Calls++;
      assert.equal(addr, 0x80000);
      assert.equal(size, 8);
      return flashMd5;
    };
    return flasher;
  };
  const okFlasher = makeStandaloneFlasher(expectedMd5);
  await okFlasher.writeFlash({ fileArray: [{ data: sample, address: 0x80000 }] });
  assert.equal(okFlasher.md5Calls, 1);
  const badFlasher = makeStandaloneFlasher("0".repeat(32));
  await assert.rejects(
    badFlasher.writeFlash({ fileArray: [{ data: sample, address: 0x80000 }] }),
    /MD5 of file does not match data in flash!/
  );
  assert.equal(badFlasher.md5Calls, 1);
});

test("inspectInstalledFirmware aborts per-step readFlash signal on step timeout and forwards timeoutMs", async () => {
  let receivedOptions = null;
  let stepAborted = false;
  const stallingFlasher = {
    async readFlash(_offset, _length, options = {}) {
      receivedOptions = options;
      options.signal?.addEventListener("abort", () => { stepAborted = true; }, { once: true });
      return new Promise(() => {});
    }
  };
  await assert.rejects(
    inspectInstalledFirmware(stallingFlasher, PARTITION_TABLE, "8MB"),
    { name: "FlashReadTimeoutError" }
  );
  assert.ok(receivedOptions?.signal instanceof AbortSignal);
  assert.equal(receivedOptions?.timeoutMs, 2500);
  assert.equal(stepAborted, true, "per-step readFlash signal must abort when step times out");

  // If readFlash's own deadline fires first with SerialTimeoutError, inspectInstalledFirmware still
  // surfaces FlashReadTimeoutError deterministically instead of racing timers.
  const serialTimeoutFlasher = {
    async readFlash() {
      const error = new Error("Timed out reading flash after 2500 ms.");
      error.name = "SerialTimeoutError";
      throw error;
    }
  };
  await assert.rejects(
    inspectInstalledFirmware(serialTimeoutFlasher, PARTITION_TABLE, "8MB"),
    { name: "FlashReadTimeoutError" }
  );
});

test("resetToUserFirmware always releases EN in finally when cancelled after asserting RTS", async () => {
  const signals = [];
  let failSecondSignal = false;
  const port = {
    async setSignals(sig) {
      signals.push(sig);
      if (failSecondSignal && !sig.requestToSend) throw new Error("device unplugged");
    }
  };
  let calls = 0;
  await assert.rejects(
    resetToUserFirmware(port, async () => {}, () => {
      calls++;
      if (calls === 2) throw new Error("cancelled mid-reset");
    }),
    /cancelled mid-reset/
  );
  assert.deepEqual(signals, [
    { dataTerminalReady: false, requestToSend: true },
    { dataTerminalReady: false, requestToSend: false }
  ]);

  // Even if releasing EN fails because USB was unplugged, the primary cancellation error is preserved.
  signals.length = 0;
  calls = 0;
  failSecondSignal = true;
  await assert.rejects(
    resetToUserFirmware(port, async () => {}, () => {
      calls++;
      if (calls === 2) throw new Error("cancelled during unplug");
    }),
    /cancelled during unplug/
  );
  assert.equal(signals.length, 2);
});

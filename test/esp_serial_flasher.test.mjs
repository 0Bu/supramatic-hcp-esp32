// Protocol and transport unit tests for the standalone dependency-free Web Serial flasher.
import assert from "node:assert/strict";
import { createHash } from "node:crypto";
import test from "node:test";
import zlib from "node:zlib";

import {
  CHIP_DETECT_MAGIC_REG_ADDR,
  DEFAULT_SERIAL_BUFFER_SIZE,
  ESP_CHECKSUM_MAGIC,
  ESP_ERASE_FLASH,
  ESP_FLASH_DEFL_BEGIN,
  ESP_FLASH_DEFL_DATA,
  ESP_FLASH_DEFL_END,
  ESP_GET_SECURITY_INFO,
  ESP_MEM_BEGIN,
  ESP_MEM_DATA,
  ESP_MEM_END,
  ESP_READ_FLASH,
  ESP_READ_REG,
  ESP_SPI_FLASH_MD5,
  ESP_SYNC,
  ESP_WRITE_REG,
  EspSerialFlasher,
  ROM_INVALID_RECV_MSG,
  SLIP_END,
  SLIP_ESC,
  SLIP_ESC_END,
  SLIP_ESC_ESC,
  SlipDecoder,
  USB_PID_JTAG_SERIAL,
  USB_VID_ESPRESSIF,
  WebSerialTransport,
  checksum,
  classicReset,
  deflateZlib,
  hardReset,
  md5Bytes,
  md5Hex,
  padTo,
  slipEncode,
  usbJtagSerialReset
} from "../installer/esp-serial-flasher.mjs";

const u32le = (value) => [
  value & 0xff,
  (value >>> 8) & 0xff,
  (value >>> 16) & 0xff,
  (value >>> 24) & 0xff
];

const readU32le = (bytes, offset = 0) => (
  bytes[offset] |
  (bytes[offset + 1] << 8) |
  (bytes[offset + 2] << 16) |
  (bytes[offset + 3] << 24)
) >>> 0;

function makeResponse(op, value = 0, data = new Uint8Array(0)) {
  const frame = new Uint8Array(8 + data.length);
  frame[0] = 0x01;
  frame[1] = op;
  frame[2] = data.length & 0xff;
  frame[3] = (data.length >>> 8) & 0xff;
  frame.set(u32le(value), 4);
  frame.set(data, 8);
  return slipEncode(frame);
}

function makeFakeStub() {
  const text = new Uint8Array([0x11, 0x22, 0x33, 0x44, 0x55]);
  const data = new Uint8Array([0xaa, 0xbb]);
  return {
    entry: 0x40378000,
    text_start: 0x40374000,
    text: Buffer.from(text).toString("base64"),
    data_start: 0x3fc88000,
    data: Buffer.from(data).toString("base64"),
    textBytes: text,
    dataBytes: data
  };
}

// Simulated Web Serial port driven by a host command handler receiving decoded SLIP frames.
function createMockSerialPort({
  info = { usbVendorId: USB_VID_ESPRESSIF, usbProductId: USB_PID_JTAG_SERIAL },
  onPacket,
  banner = null
} = {}) {
  const decoder = new SlipDecoder();
  let controller;
  let stream = null;
  const port = {
    isOpen: false,
    opens: 0,
    closes: 0,
    openOptions: null,
    signals: [],
    commands: [],
    rawWrites: [],
    writable: null,
    getInfo() { return info; },
    get readable() {
      if (!this.isOpen) return null;
      stream ||= new ReadableStream({
        start(c) { controller = c; },
        cancel() { stream = null; controller = null; }
      });
      return stream;
    },
    pushBytes(bytes) {
      if (this.readable && controller) controller.enqueue(bytes);
    },
    async open(options) {
      this.opens++;
      this.openOptions = options;
      if (this.isOpen) throw new DOMException("Already open", "InvalidStateError");
      this.isOpen = true;
      this.writable = new WritableStream({
        write: async (chunk) => {
          const bytes = Uint8Array.from(chunk);
          this.rawWrites.push(bytes);
          let frames = [];
          try {
            frames = decoder.push(bytes);
          } catch (error) {
            throw error;
          }
          for (const frame of frames) {
            this.commands.push(frame);
            const replies = await onPacket(frame, port);
            if (Array.isArray(replies)) {
              for (const reply of replies) this.pushBytes(reply);
            } else if (replies instanceof Uint8Array) {
              this.pushBytes(replies);
            }
          }
        }
      });
      if (banner) this.pushBytes(new TextEncoder().encode(banner));
    },
    async close() {
      this.closes++;
      if (this.readable?.locked) throw new Error("readable still locked");
      if (this.writable?.locked) throw new Error("writable still locked");
      this.isOpen = false;
      stream = null;
      controller = null;
      this.writable = null;
    },
    async setSignals(value) {
      this.signals.push(value);
    }
  };
  return port;
}

function makeEsp32S3DeviceHandler({
  alreadyStub = false,
  macLow = 0x00000001,
  macHigh = 0x0200,
  flashId = 0x001740ef, // Winbond 8MB (size byte 0x17)
  useSecurityInfo = true,
  securityInfoBytes = 20,
  securityFlags = 0,
  chipId = 9,
  magic = 9,
  greeting = "OHAI",
  flashMemory = new Map(),
  readFlashMd5Override = null,
  writeMd5Override = null,
  failDeflSeqOnce = null,
  eraseStatus = 0
} = {}) {
  const registers = new Map([
    [0x60007044, macLow],
    [0x60007048, macHigh],
    [0x3fcef14c, 4], // USB-Serial/JTAG, not USB-OTG (3)
    [CHIP_DETECT_MAGIC_REG_ADDR, magic],
    [0x60002000, 0],
    [0x60002018, 0x11111111],
    [0x60002020, 0x22222222],
    [0x60002058, flashId]
  ]);
  let inStub = alreadyStub;
  let failedOnce = false;
  let activeRead = null;
  let readChunks = [];
  let pendingReadOffset = 0;
  let pendingReadLength = 0;
  let pendingReadBlock = 0;
  let pendingReadSent = 0;
  let activeWrite = null;
  let savedUsr = null;
  let savedUsr2 = null;
  const writes = [];
  const memUploads = [];
  const ops = [];
  const acks = [];

  const replyWithStatus = (op, value = 0, data = new Uint8Array(0), status = 0, code = 0) => {
    const tail = inStub ? [status, code] : [status, code, 0, 0];
    const body = new Uint8Array(data.length + tail.length);
    body.set(data, 0);
    body.set(tail, data.length);
    return makeResponse(op, value, body);
  };

  const makeReadChunk = () => {
    const remaining = pendingReadLength - pendingReadSent;
    const size = Math.min(pendingReadBlock, remaining);
    const out = new Uint8Array(size);
    for (let i = 0; i < size; i++) {
      out[i] = flashMemory.get(pendingReadOffset + pendingReadSent + i) ?? 0xff;
    }
    readChunks.push(out);
    pendingReadSent += size;
    return slipEncode(out);
  };

  const onPacket = (frame) => {
    // During ESP_READ_FLASH, the host sends raw 4-byte LE cumulative ACKs without a command header.
    if (activeRead && frame.length === 4) {
      const ack = readU32le(frame, 0);
      acks.push(ack);
      if (ack < pendingReadLength) return makeReadChunk();
      const full = new Uint8Array(readChunks.reduce((sum, c) => sum + c.length, 0));
      let cursor = 0;
      for (const c of readChunks) { full.set(c, cursor); cursor += c.length; }
      const digest = readFlashMd5Override || md5Bytes(full);
      activeRead = false;
      return slipEncode(digest);
    }

    const op = frame[1];
    const len = frame[2] | (frame[3] << 8);
    const chk = readU32le(frame, 4);
    const payload = frame.subarray(8, 8 + len);
    ops.push(op);

    switch (op) {
      case ESP_SYNC: {
        const value = inStub ? 0 : 0x20120707;
        return Array.from({ length: 8 }, () => replyWithStatus(ESP_SYNC, value));
      }
      case ESP_GET_SECURITY_INFO: {
        if (!useSecurityInfo) return replyWithStatus(op, 0, new Uint8Array(0), 1, ROM_INVALID_RECV_MSG);
        const body = new Uint8Array(securityInfoBytes);
        body.set(u32le(securityFlags), 0);
        if (securityInfoBytes >= 20) body.set(u32le(chipId), 12);
        return replyWithStatus(op, 0, body);
      }
      case ESP_READ_REG: {
        const addr = readU32le(payload, 0);
        return replyWithStatus(op, registers.get(addr) ?? 0);
      }
      case ESP_WRITE_REG: {
        const addr = readU32le(payload, 0);
        const value = readU32le(payload, 4);
        registers.set(addr, value);
        if (addr === 0x60002018 && savedUsr === null) savedUsr = value;
        if (addr === 0x60002020 && savedUsr2 === null) savedUsr2 = value;
        if (addr === 0x60002000 && value === (1 << 18)) {
          registers.set(0x60002000, 0);
          registers.set(0x60002058, flashId);
        }
        return replyWithStatus(op, 0);
      }
      case ESP_MEM_BEGIN: {
        memUploads.push({
          size: readU32le(payload, 0),
          blocks: readU32le(payload, 4),
          blockSize: readU32le(payload, 8),
          offset: readU32le(payload, 12),
          data: []
        });
        return replyWithStatus(op, 0);
      }
      case ESP_MEM_DATA: {
        const block = payload.subarray(16);
        assert.equal(chk, checksum(block, ESP_CHECKSUM_MAGIC));
        memUploads.at(-1).data.push(block);
        return replyWithStatus(op, 0);
      }
      case ESP_MEM_END: {
        inStub = true;
        return [
          replyWithStatus(op, 0),
          slipEncode(new TextEncoder().encode(greeting))
        ];
      }
      case ESP_READ_FLASH: {
        pendingReadOffset = readU32le(payload, 0);
        pendingReadLength = readU32le(payload, 4);
        pendingReadBlock = readU32le(payload, 8);
        pendingReadSent = 0;
        readChunks = [];
        activeRead = true;
        return [replyWithStatus(op, 0), makeReadChunk()];
      }
      case ESP_ERASE_FLASH:
        return replyWithStatus(op, 0, new Uint8Array(0), eraseStatus, eraseStatus ? 0x09 : 0);
      case ESP_FLASH_DEFL_BEGIN: {
        activeWrite = {
          uncompressedSize: readU32le(payload, 0),
          numBlocks: readU32le(payload, 4),
          blockSize: readU32le(payload, 8),
          address: readU32le(payload, 12),
          blocks: [],
          endedReboot: null
        };
        return replyWithStatus(op, 0);
      }
      case ESP_FLASH_DEFL_DATA: {
        const seq = readU32le(payload, 4);
        const block = payload.subarray(16);
        assert.equal(chk, checksum(block, ESP_CHECKSUM_MAGIC));
        if (failDeflSeqOnce === seq && !failedOnce) {
          failedOnce = true;
          return replyWithStatus(op, 0, new Uint8Array(0), 1, 0x07);
        }
        activeWrite.blocks.push({ seq, bytes: Uint8Array.from(block) });
        return replyWithStatus(op, 0);
      }
      case ESP_FLASH_DEFL_END: {
        activeWrite.endedReboot = readU32le(payload, 0);
        writes.push(activeWrite);
        activeWrite = null;
        return replyWithStatus(op, 0);
      }
      case ESP_SPI_FLASH_MD5: {
        const address = readU32le(payload, 0);
        const size = readU32le(payload, 4);
        if (writeMd5Override) return replyWithStatus(op, 0, writeMd5Override);
        const last = writes.find((w) => w.address === address);
        const compressed = Buffer.concat(last.blocks.map((b) => Buffer.from(b.bytes)));
        const inflated = zlib.inflateSync(compressed);
        assert.equal(inflated.length, size);
        const digest = createHash("md5").update(inflated).digest();
        return replyWithStatus(op, 0, new Uint8Array(digest));
      }
      default:
        return replyWithStatus(op, 0, new Uint8Array(0), 1, ROM_INVALID_RECV_MSG);
    }
  };

  return { onPacket, registers, ops, acks, writes, memUploads };
}

test("SLIP encode/decode handles escaping, empty delimiters, fragmentation, multiple frames, noise, and panics", () => {
  const payload = new Uint8Array([0x00, SLIP_END, 0x42, SLIP_ESC, SLIP_ESC_END, SLIP_ESC_ESC, 0xff]);
  const encoded = slipEncode(payload);
  assert.equal(encoded[0], SLIP_END);
  assert.equal(encoded.at(-1), SLIP_END);

  const decoder = new SlipDecoder();
  // Feed one byte at a time with doubled delimiters between two frames.
  const combined = new Uint8Array([SLIP_END, ...encoded, ...encoded]);
  for (const byte of combined) decoder.push(new Uint8Array([byte]));
  assert.deepEqual(decoder.shiftFrame(), payload);
  assert.deepEqual(decoder.shiftFrame(), payload);
  assert.equal(decoder.shiftFrame(), null);

  // Boot text is captured while allowNoise is true and rejected otherwise.
  const noiseDecoder = new SlipDecoder();
  const boot = new TextEncoder().encode("boot:0x0 (DOWNLOAD(USB/UART0))\r\nwaiting for download\r\n");
  noiseDecoder.push(boot, { allowNoise: true });
  assert.match(noiseDecoder.getBannerText(), /waiting for download/);
  const frames = noiseDecoder.push(encoded, { allowNoise: true });
  assert.equal(frames.length, 1);
  assert.deepEqual(frames[0], payload);

  assert.throws(() => new SlipDecoder().push(new Uint8Array([0x41])), { name: "SlipFramingError" });
  assert.throws(
    () => new SlipDecoder().push(new Uint8Array([SLIP_END, SLIP_ESC, 0x01, SLIP_END])),
    { name: "SlipFramingError" }
  );
  assert.throws(
    () => new SlipDecoder().push(new TextEncoder().encode("Guru Meditation Error: Core 0 panic'ed (LoadProhibited)")),
    /Guru Meditation Error detected/
  );
});

test("MD5, padding, checksum, and CompressionStream deflate match standard RFC/zlib vectors", async () => {
  assert.equal(md5Hex(new Uint8Array(0)), "d41d8cd98f00b204e9800998ecf8427e");
  const sample = new Uint8Array([0xe9, 0x03, 0x02, 0x3f, 0x01]);
  const padded = padTo(sample, 4, 0xff);
  assert.deepEqual(padded, new Uint8Array([0xe9, 0x03, 0x02, 0x3f, 0x01, 0xff, 0xff, 0xff]));
  assert.equal(checksum(new Uint8Array([0x01, 0x02])), ESP_CHECKSUM_MAGIC ^ 0x01 ^ 0x02);

  // Large buffer (>64 KiB) proves concurrent read/write avoids CompressionStream backpressure deadlock.
  const big = new Uint8Array(150_000);
  for (let i = 0; i < big.length; i++) big[i] = (i * 17) & 0xff;
  const compressed = await deflateZlib(big);
  assert.equal(compressed[0], 0x78);
  assert.deepEqual(new Uint8Array(zlib.inflateSync(compressed)), big);
});

test("reset sequences emit exact USB-Serial/JTAG, classic DTR/RTS, and hard-reset transitions", async () => {
  const mk = () => {
    const events = [];
    const transport = {
      async setSignals(value) { events.push(["sig", value.dataTerminalReady, value.requestToSend]); }
    };
    const delay = async (ms) => { events.push(["delay", ms]); };
    return { events, transport, delay };
  };

  const jtag = mk();
  await usbJtagSerialReset(jtag.transport, { delay: jtag.delay });
  assert.deepEqual(jtag.events, [
    ["sig", false, false],
    ["delay", 100],
    ["sig", true, false],
    ["delay", 100],
    ["sig", true, true],
    ["sig", false, true],
    ["delay", 100],
    ["sig", false, false]
  ]);

  const classic = mk();
  await classicReset(classic.transport, 550, { delay: classic.delay });
  assert.deepEqual(classic.events, [
    ["sig", false, true],
    ["delay", 100],
    ["sig", true, false],
    ["delay", 550],
    ["sig", false, false]
  ]);

  const hard = mk();
  await hardReset(hard.transport, { delay: hard.delay });
  assert.deepEqual(hard.events, [
    ["sig", false, true],
    ["delay", 100],
    ["sig", false, false]
  ]);
});

test("connect detects ESP32-S3, uploads stub on ROM sync, reads MAC and flash size, and restores SPI registers", async () => {
  const device = makeEsp32S3DeviceHandler({ alreadyStub: false, flashId: 0x001840ef }); // 16MB
  const fakeStub = makeFakeStub();
  const port = createMockSerialPort({ onPacket: device.onPacket });
  const traceLines = [];
  const transport = new WebSerialTransport(port, { onTrace: (msg) => traceLines.push(msg) });
  const flasher = new EspSerialFlasher({
    transport,
    loadStub: async () => fakeStub,
    delay: async () => {}
  });

  const info = await flasher.connect();
  assert.equal(port.openOptions.bufferSize, DEFAULT_SERIAL_BUFFER_SIZE);
  assert.equal(info.chipName, "ESP32-S3");
  assert.equal(info.mac, "02:00:00:00:00:01");
  assert.equal(info.isStub, true);
  assert.equal(device.memUploads.length, 2);
  assert.equal(device.memUploads[0].offset, fakeStub.text_start);
  assert.deepEqual(device.memUploads[0].data[0], fakeStub.textBytes);
  assert.equal(device.memUploads[1].offset, fakeStub.data_start);
  assert.deepEqual(device.memUploads[1].data[0], fakeStub.dataBytes);
  assert.equal(await flasher.detectFlashSize(), "16MB");
  assert.equal(device.registers.get(0x60002018), 0x11111111, "SPI_USR restored");
  assert.equal(device.registers.get(0x60002020), 0x22222222, "SPI_USR2 restored");
  assert.ok(port.signals.length === 8 || port.signals.length === 5, "USB-Serial/JTAG reset ran");
  assert.ok(traceLines.some((line) => line.includes("command op:0x08")));

  await transport.release();
  assert.equal(port.isOpen, true);
  assert.equal(port.closes, 0);
  await transport.disconnect();
  assert.equal(port.isOpen, false);
  assert.equal(port.closes, 1);
});

test("connect detects already-running stub and skips stub upload; bad OHAI greeting fails", async () => {
  const device = makeEsp32S3DeviceHandler({ alreadyStub: true });
  const port = createMockSerialPort({ onPacket: device.onPacket });
  const transport = new WebSerialTransport(port);
  const flasher = new EspSerialFlasher({
    transport,
    loadStub: async () => assert.fail("stub must not be uploaded when already running"),
    delay: async () => {}
  });
  const info = await flasher.connect({ resetMode: "no_reset" });
  assert.equal(info.isStub, true);
  assert.equal(device.memUploads.length, 0);
  assert.equal(port.signals.length, 0);
  await transport.disconnect();

  const badStub = makeEsp32S3DeviceHandler({ alreadyStub: false, greeting: "NOPE" });
  const badPort = createMockSerialPort({ onPacket: badStub.onPacket });
  const badTransport = new WebSerialTransport(badPort);
  const badFlasher = new EspSerialFlasher({
    transport: badTransport,
    loadStub: async () => makeFakeStub(),
    delay: async () => {}
  });
  await assert.rejects(badFlasher.connect({ resetMode: "no_reset" }), { name: "StubLoadError" });
  await badTransport.disconnect();
});

test("chip detection supports 12-byte security info fallback, magic register fallback, and extensible chip tables", async () => {
  for (const cfg of [
    { name: "12-byte security info", useSecurityInfo: true, securityInfoBytes: 12 },
    { name: "ROM_INVALID_RECV_MSG fallback", useSecurityInfo: false }
  ]) {
    const device = makeEsp32S3DeviceHandler({ alreadyStub: true, ...cfg });
    const port = createMockSerialPort({ onPacket: device.onPacket });
    const transport = new WebSerialTransport(port);
    const flasher = new EspSerialFlasher({ transport, delay: async () => {} });
    const info = await flasher.connect({ resetMode: "no_reset" });
    assert.equal(info.chipName, "ESP32-S3", cfg.name);
    await transport.disconnect();
  }

  // Custom chip entry proves ESP32/C3/C6 can be added without modifying protocol code.
  const customChip = {
    chipName: "ESP32-C3",
    imageChipId: 5,
    magicValues: [0x6921506f],
    efuseBase: 0x60008800,
    macEfuseReg: 0x60007044,
    spiRegBase: 0x60002000,
    spiUsrOffset: 0x18,
    spiUsr1Offset: 0x1c,
    spiUsr2Offset: 0x20,
    spiMosiDlenOffset: 0x24,
    spiMisoDlenOffset: 0x28,
    spiW0Offset: 0x58,
    usbOtgSupported: false,
    readMac: async () => "02:00:00:00:00:02",
    stubLoader: async () => makeFakeStub()
  };
  const c3Device = makeEsp32S3DeviceHandler({ alreadyStub: true, chipId: 5 });
  const c3Port = createMockSerialPort({
    info: { usbVendorId: 0x10c4, usbProductId: 0xea60 },
    onPacket: c3Device.onPacket
  });
  const c3Transport = new WebSerialTransport(c3Port);
  const c3Flasher = new EspSerialFlasher({
    transport: c3Transport,
    chips: [customChip],
    delay: async () => {}
  });
  const info = await c3Flasher.connect({ resetMode: "no_reset" });
  assert.equal(info.chipName, "ESP32-C3");
  assert.equal(info.mac, "02:00:00:00:00:02");
  await c3Transport.disconnect();

  // Unknown chip ID is rejected cleanly.
  const unknownDevice = makeEsp32S3DeviceHandler({ alreadyStub: true, chipId: 99 });
  const unknownPort = createMockSerialPort({ onPacket: unknownDevice.onPacket });
  const unknownTransport = new WebSerialTransport(unknownPort);
  const unknownFlasher = new EspSerialFlasher({ transport: unknownTransport, delay: async () => {} });
  await assert.rejects(unknownFlasher.connect({ resetMode: "no_reset" }), { name: "UnsupportedChipError" });
  await unknownTransport.disconnect();
});

test("readFlash chunks with cumulative ACKs, verifies trailing MD5, and rejects corruption or timeout", async () => {
  const flashMemory = new Map();
  for (let i = 0; i < 600; i++) flashMemory.set(0x8000 + i, (i * 13 + 7) & 0xff);
  const device = makeEsp32S3DeviceHandler({ alreadyStub: true, flashMemory });
  const port = createMockSerialPort({ onPacket: device.onPacket });
  const transport = new WebSerialTransport(port);
  const flasher = new EspSerialFlasher({ transport, delay: async () => {} });
  await flasher.connect({ resetMode: "no_reset" });

  const data = await flasher.readFlash(0x8000, 600, { blockSize: 256 });
  assert.equal(data.length, 600);
  for (let i = 0; i < 600; i++) assert.equal(data[i], (i * 13 + 7) & 0xff);
  assert.deepEqual(device.acks, [256, 512, 600]);
  await transport.disconnect();

  // Digest mismatch is rejected.
  const badDigestDevice = makeEsp32S3DeviceHandler({
    alreadyStub: true,
    flashMemory,
    readFlashMd5Override: new Uint8Array(16)
  });
  const badPort = createMockSerialPort({ onPacket: badDigestDevice.onPacket });
  const badTransport = new WebSerialTransport(badPort);
  const badFlasher = new EspSerialFlasher({ transport: badTransport, delay: async () => {} });
  await badFlasher.connect({ resetMode: "no_reset" });
  await assert.rejects(badFlasher.readFlash(0x8000, 256, { blockSize: 256 }), { name: "FlashVerificationError" });
  await badTransport.disconnect();

  // Short mid-stream packet is rejected as corrupt.
  const shortPort = createMockSerialPort({
    onPacket(frame) {
      if (frame[1] === ESP_SYNC) {
        return Array.from({ length: 8 }, () => makeResponse(ESP_SYNC, 0, new Uint8Array([0, 0])));
      }
      if (frame[1] === ESP_GET_SECURITY_INFO) {
        const body = new Uint8Array(22);
        body.set(u32le(9), 12);
        return makeResponse(ESP_GET_SECURITY_INFO, 0, body);
      }
      if (frame[1] === ESP_READ_FLASH) {
        return [
          makeResponse(ESP_READ_FLASH, 0, new Uint8Array([0, 0])),
          slipEncode(new Uint8Array(100)) // shorter than blockSize=256 and length=512
        ];
      }
      return makeResponse(frame[1], 0, new Uint8Array([0, 0]));
    }
  });
  const shortTransport = new WebSerialTransport(shortPort);
  const shortFlasher = new EspSerialFlasher({ transport: shortTransport, delay: async () => {} });
  await shortFlasher.connect({ resetMode: "no_reset" });
  await assert.rejects(shortFlasher.readFlash(0x8000, 512, { blockSize: 256 }), { name: "FlashReadError" });
  await shortTransport.disconnect();

  // Timeout when stub never delivers the chunk.
  const hangPort = createMockSerialPort({
    onPacket(frame) {
      if (frame[1] === ESP_SYNC) {
        return Array.from({ length: 8 }, () => makeResponse(ESP_SYNC, 0, new Uint8Array([0, 0])));
      }
      if (frame[1] === ESP_GET_SECURITY_INFO) {
        const body = new Uint8Array(22);
        body.set(u32le(9), 12);
        return makeResponse(ESP_GET_SECURITY_INFO, 0, body);
      }
      if (frame[1] === ESP_READ_FLASH) return makeResponse(ESP_READ_FLASH, 0, new Uint8Array([0, 0]));
      return makeResponse(frame[1], 0, new Uint8Array([0, 0]));
    }
  });
  const hangTransport = new WebSerialTransport(hangPort);
  const hangFlasher = new EspSerialFlasher({ transport: hangTransport, delay: async () => {} });
  await hangFlasher.connect({ resetMode: "no_reset" });
  await assert.rejects(
    hangFlasher.readFlash(0x8000, 256, { blockSize: 256, timeoutMs: 25 }),
    { name: "SerialTimeoutError" }
  );
  await hangTransport.disconnect();
});

test("eraseFlash and compressed writeFlash preserve headers, retry transient block errors, report progress, and verify MD5", async () => {
  // Pseudo-random multi-block payload (>16 KiB after compression) keeps header bytes untouched.
  const bootloader = new Uint8Array(40_003);
  bootloader[0] = 0xe9;
  bootloader[2] = 0x02; // DIO mode
  bootloader[3] = 0x3f; // 8MB / 80MHz
  let state = 0x12345678;
  for (let i = 4; i < bootloader.length; i++) {
    state = (Math.imul(state, 1664525) + 1013904223) >>> 0;
    bootloader[i] = (state >>> 24) & 0xff;
  }
  const expectedPadded = padTo(bootloader, 4, 0xff);

  const device = makeEsp32S3DeviceHandler({ alreadyStub: true, failDeflSeqOnce: 0 });
  const port = createMockSerialPort({ onPacket: device.onPacket });
  const transport = new WebSerialTransport(port);
  const flasher = new EspSerialFlasher({ transport, delay: async () => {} });
  await flasher.connect({ resetMode: "no_reset" });

  await flasher.eraseFlash();
  assert.ok(device.ops.includes(ESP_ERASE_FLASH));

  const progress = [];
  await flasher.writeFlash({
    fileArray: [{ address: 0x0, data: bootloader }],
    reportProgress: (index, written, total) => progress.push([index, written, total])
  });

  assert.equal(device.writes.length, 1);
  const write = device.writes[0];
  assert.equal(write.address, 0x0);
  assert.equal(write.uncompressedSize, expectedPadded.length);
  assert.equal(write.endedReboot, 1, "stay in stub for MD5 verification");
  assert.ok(write.blocks.length >= 2, "multi-block compressed write exercised");
  const compressed = Buffer.concat(write.blocks.map((b) => Buffer.from(b.bytes)));
  const inflated = new Uint8Array(zlib.inflateSync(compressed));
  assert.deepEqual(inflated, expectedPadded, "headers and payload match verbatim after inflate");
  assert.equal(progress[0][1], 0);
  assert.equal(progress.at(-1)[1], expectedPadded.length);
  for (let i = 1; i < progress.length; i++) {
    assert.ok(progress[i][1] >= progress[i - 1][1], "progress must be monotonic");
  }
  await transport.disconnect();

  // MD5 mismatch fails verification cleanly.
  const mismatch = makeEsp32S3DeviceHandler({
    alreadyStub: true,
    writeMd5Override: new Uint8Array(16)
  });
  const mismatchPort = createMockSerialPort({ onPacket: mismatch.onPacket });
  const mismatchTransport = new WebSerialTransport(mismatchPort);
  const mismatchFlasher = new EspSerialFlasher({ transport: mismatchTransport, delay: async () => {} });
  await mismatchFlasher.connect({ resetMode: "no_reset" });
  await assert.rejects(
    mismatchFlasher.writeFlash({ fileArray: [{ address: 0x80000, data: bootloader.subarray(0, 64) }] }),
    { name: "FlashVerificationError" }
  );
  await mismatchTransport.disconnect();

  // Non-zero erase status fails cleanly.
  const failErase = makeEsp32S3DeviceHandler({ alreadyStub: true, eraseStatus: 1 });
  const failPort = createMockSerialPort({ onPacket: failErase.onPacket });
  const failTransport = new WebSerialTransport(failPort);
  const failFlasher = new EspSerialFlasher({ transport: failTransport, delay: async () => {} });
  await failFlasher.connect({ resetMode: "no_reset" });
  await assert.rejects(failFlasher.eraseFlash(), { name: "CommandStatusError" });
  await failTransport.disconnect();
});

test("AbortSignal cancels connect, readFlash, writeFlash, and compression promptly", async () => {
  const silentPort = createMockSerialPort({ onPacket: () => null });
  const transport = new WebSerialTransport(silentPort);
  const flasher = new EspSerialFlasher({ transport });
  const connectAbort = new AbortController();
  const timer = setTimeout(() => connectAbort.abort(new DOMException("Cancelled", "AbortError")), 20);
  try {
    await assert.rejects(
      flasher.connect({ signal: connectAbort.signal }),
      { name: "AbortError" }
    );
  } finally {
    clearTimeout(timer);
    await transport.disconnect();
  }

  const preAborted = new AbortController();
  preAborted.abort(new DOMException("Stop", "AbortError"));
  await assert.rejects(deflateZlib(new Uint8Array(1024), { signal: preAborted.signal }), { name: "AbortError" });

  const stubDevice = makeEsp32S3DeviceHandler({ alreadyStub: true });
  const port2 = createMockSerialPort({
    onPacket(frame) {
      if (frame[1] === ESP_READ_FLASH) return makeResponse(ESP_READ_FLASH, 0, new Uint8Array([0, 0]));
      return stubDevice.onPacket(frame);
    }
  });
  const t2 = new WebSerialTransport(port2);
  const f2 = new EspSerialFlasher({ transport: t2, delay: async () => {} });
  await f2.connect({ resetMode: "no_reset" });
  const readAbort = new AbortController();
  const readPromise = f2.readFlash(0x8000, 256, { blockSize: 256, timeoutMs: 5000, signal: readAbort.signal });
  setTimeout(() => readAbort.abort(new DOMException("Stop read", "AbortError")), 15);
  await assert.rejects(readPromise, { name: "AbortError" });
  await assert.rejects(
    f2.writeFlash({ fileArray: [{ address: 0x0, data: new Uint8Array(32) }], signal: preAborted.signal }),
    { name: "AbortError" }
  );
  await t2.disconnect();
});

test("WebSerialTransport adopts already-open ports and releases streams with zero closes", async () => {
  const device = makeEsp32S3DeviceHandler({ alreadyStub: true });
  const port = createMockSerialPort({ onPacket: device.onPacket });
  let openedCount = 0;
  const transport = new WebSerialTransport(port, { onOpened: () => { openedCount++; } });

  await transport.connect(115200);
  await transport.connect(115200);
  assert.equal(port.opens, 1, "already-open port must not be re-opened");
  assert.equal(openedCount, 2);
  assert.equal(port.readable.locked, true);

  await transport.release();
  assert.equal(port.isOpen, true);
  assert.equal(port.closes, 0);
  assert.equal(port.readable.locked, false);
  assert.equal(port.writable.locked, false);

  await transport.disconnect();
  assert.equal(port.isOpen, false);
  assert.equal(port.closes, 1);
});

test("loadStub default loads pinned esp-flasher-stub esp32s3.json and uploads cleanly", async () => {
  const device = makeEsp32S3DeviceHandler({ alreadyStub: false });
  const port = createMockSerialPort({ onPacket: device.onPacket });
  const transport = new WebSerialTransport(port);
  const flasher = new EspSerialFlasher({ transport, delay: async () => {} });
  const info = await flasher.connect({ resetMode: "no_reset" });
  assert.equal(info.chipName, "ESP32-S3");
  assert.equal(device.memUploads.length, 2);
  assert.ok(device.memUploads[0].size > 4000, "official esp32s3 stub text uploaded");
  assert.ok(device.memUploads[1].size > 100, "official esp32s3 stub data uploaded");
  await transport.disconnect();
});

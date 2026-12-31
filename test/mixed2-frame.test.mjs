import { test } from 'node:test';
import assert from 'node:assert/strict';
import { readFile } from 'node:fs/promises';
import {
  MAX_FRAME_BYTES,
  decodeFrame,
  encodeFrame,
  frameMode
} from '../codecs/mixed2/frame.mjs';
import { isMixedInput } from '../codecs/mixed/frame.mjs';
import { fromDense, isDenseWide } from '../src/dense.mjs';
import { recoverCanonical } from '../src/wide.mjs';
import { isPredictionDeadline } from '../codecs/predict/deadline.mjs';

const modes = ['ascii', 'unicode'];
const COMMON = 'https://www.example.com/abcdefghijklmnopqrstuvwxyz-0123456789';
const weights = Array(257).fill(1n);
for (const character of COMMON) weights[character.charCodeAt(0)] = 60n;
weights[256] = 60n;
const starts = [0n];
for (const weight of weights) starts.push(starts.at(-1) + weight);
const TOTAL = starts.at(-1);

function narrow(interval, symbol) {
  const width = interval.upper - interval.lower;
  const lower = interval.lower * TOTAL + width * starts[symbol];
  return {
    lower,
    upper: lower + width * weights[symbol],
    denominator: interval.denominator * TOTAL
  };
}

function intervalOf(bytes) {
  let interval = { lower: 0n, upper: 1n, denominator: 1n };
  for (const symbol of [...bytes, 256]) interval = narrow(interval, symbol);
  return interval;
}

function decodePoint(point, count) {
  const bytes = [];
  let remainder = point;
  for (;;) {
    const target = (remainder * TOTAL) / count;
    let symbol = 0;
    while (starts[symbol + 1] <= target) symbol++;
    if (symbol === 256) break;
    if (bytes.length === MAX_FRAME_BYTES) throw new Error('Output limit');
    bytes.push(symbol);
    remainder = remainder * TOTAL - starts[symbol] * count;
    count *= weights[symbol];
  }
  return { bytes: Uint8Array.from(bytes), interval: intervalOf(bytes) };
}

let state = 0x6d697832;
function random(limit) {
  state ^= state << 13;
  state ^= state >>> 17;
  state ^= state << 5;
  return (state >>> 0) % limit;
}
const randomBytes = (length) =>
  Uint8Array.from({ length }, () =>
    random(5) ? COMMON.charCodeAt(random(COMMON.length)) : random(256)
  );
const encode = (mode, bytes) => encodeFrame(mode, bytes, intervalOf(bytes));

test('frames restore the exact bytes in both modes', () => {
  for (let round = 0; round < 400; round++) {
    const bytes = randomBytes(round < 40 ? round : random(200));
    for (const mode of modes) {
      const payload = encode(mode, bytes);
      assert.equal(frameMode(payload), mode);
      assert.deepEqual(decodeFrame(mode, payload, decodePoint), bytes);
      const path = new URL('https://pi.sg/' + payload).pathname.slice(1);
      assert.equal(decodeURIComponent(path), payload);
      if (mode === 'ascii') {
        assert.match(payload, /~.*[A-Za-z0-9]$/);
        // Chat apps could read these as formatting.
        assert.doesNotMatch(payload, /(^|[^A-Za-z0-9])[*_~]/);
      } else
        for (const form of ['NFC', 'NFD', 'NFKC', 'NFKD'])
          assert.deepEqual(
            decodeFrame(mode, payload.normalize(form), decodePoint),
            bytes
          );
    }
  }
});

test('frames work at the byte limit and stop at a deadline', () => {
  const longest = new Uint8Array(MAX_FRAME_BYTES).fill(COMMON.charCodeAt(0));
  const interval = intervalOf(longest);
  for (const mode of modes) {
    const payload = encodeFrame(mode, longest, interval);
    assert.deepEqual(decodeFrame(mode, payload, decodePoint), longest);
    assert.throws(
      () => encodeFrame(mode, longest, interval, { deadline: 0 }),
      isPredictionDeadline
    );
    assert.throws(
      () => decodeFrame(mode, payload, decodePoint, { deadline: 0 }),
      isPredictionDeadline
    );
    assert.throws(
      () => encodeFrame(mode, new Uint8Array(MAX_FRAME_BYTES + 1), interval),
      RangeError
    );
  }
});

test('one URL has one spelling', () => {
  const ascii =
    'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_.!$&*+,;=:@~';
  const bytes = new TextEncoder().encode('https://a.co');
  const payload = encode('ascii', bytes);
  const spellings = new Set([payload]);
  for (let position = 0; position <= payload.length; position++)
    for (const character of ascii) {
      spellings.add(
        payload.slice(0, position) + character + payload.slice(position)
      );
      spellings.add(
        payload.slice(0, position) + character + payload.slice(position + 1)
      );
    }
  let same = 0;
  for (const spelling of spellings)
    try {
      const decoded = decodeFrame('ascii', spelling, decodePoint);
      if (Buffer.from(decoded).equals(bytes)) same++;
    } catch {
      continue;
    }
  assert.equal(same, 1);
});

test('no older format can read or write a v2 link', async () => {
  const older = [];
  for (const name of ['links', 'legacy-links', 'mixed-links']) {
    const file = await readFile(
      new URL(`fixtures/${name}.json`, import.meta.url),
      'utf8'
    );
    JSON.parse(file, (_, value) => {
      if (typeof value === 'string') older.push(value.replace(/^.*\//, ''));
      return value;
    });
  }
  assert.ok(older.length > 100);
  for (const payload of older) assert.equal(frameMode(payload), null);

  const wide = '\u4e00';
  let letters = 0;
  for (let code = 128; code < 0x10000; code++) {
    const character = String.fromCharCode(code);
    if (frameMode(character) !== 'unicode') continue;
    letters++;
    assert.match(character, /\p{L}/u);
    for (const form of ['NFC', 'NFD', 'NFKC', 'NFKD'])
      assert.equal(character.normalize(form), character);
    for (const payload of [
      character + wide.repeat(4),
      wide.repeat(4) + character
    ]) {
      assert.equal(isMixedInput(payload), false);
      assert.equal(isDenseWide(payload), false);
      assert.throws(() => recoverCanonical(payload));
    }
  }
  assert.equal(letters, 1666);

  for (let round = 0; round < 200; round++) {
    const payload = encode('ascii', randomBytes(random(60)));
    assert.equal(isMixedInput(payload), false);
    assert.throws(() => fromDense(payload));
    assert.doesNotMatch(payload, /^[A-Za-z0-9_-]+$/);
  }
});

test('the frame format matches fixed vectors', () => {
  const bytes = new TextEncoder().encode('https://example.com/');
  assert.equal(encode('ascii', bytes), 'le4S2eMK3BD~rGv42K31');
  assert.equal(encode('unicode', bytes), '鋚셽簔湊쉇柅蛐ᗧ');
});

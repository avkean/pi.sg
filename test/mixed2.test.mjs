import { test } from 'node:test';
import assert from 'node:assert/strict';
import {
  cp,
  mkdtemp,
  readFile,
  rm,
  symlink,
  writeFile
} from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { fileURLToPath, pathToFileURL } from 'node:url';
import { Worker } from 'node:worker_threads';
import { loadMixed2, MAX_MIXED2_BYTES } from '../codecs/mixed2/codec.mjs';
import {
  decodeFrame,
  encodeFrame,
  frameMode
} from '../codecs/mixed2/frame.mjs';
import { isMixedInput } from '../codecs/mixed/frame.mjs';
import { validate } from '../codecs/core/core.mjs';
import { isPredictionDeadline } from '../codecs/predict/deadline.mjs';
import { createCompressionPool } from '../src/compression-pool.mjs';
import { createCompressor } from '../src/server-compressor.mjs';
import { renderResult } from '../src/surface.mjs';
import { serve } from '../server.mjs';

const read = async (name) =>
  JSON.parse(await readFile(new URL('fixtures/' + name, import.meta.url)));
const model = await readFile(
  new URL('../models/context-v1.bin', import.meta.url)
);
const codec = loadMixed2();
const compressor = createCompressor(model, { mixed2: true });
const { decode } = codec;
const saved = await read('mixed2-links.json');
const MODES = ['ascii', 'unicode'];

function frames(input) {
  const bytes = validate(input);
  const interval = codec.encode(bytes);
  return MODES.map((mode) => encodeFrame(mode, bytes, interval));
}

const edgeInputs = [
  'https://a',
  'HTTPS://WWW.GOOGLE.COM.:0443/A%2fb?x=0&x=00&&bare&empty=#',
  'https://example.com/日本語/🙂?q=שלום&x=%e4%b8%ad&x=%E4%B8%AD#مرحبا',
  'http://user:pass@[2001:db8::1]:0443/a?one=1&two=&one=2#',
  'https://example.com/' + '\u00ff~'.repeat(20)
];

test('v2 links restore every fixture and edge case exactly', async () => {
  const links = await read('links.json');
  const inputs = [
    ...edgeInputs,
    ...links.filter((_, index) => index % 10 === 0).map((link) => link.input)
  ].filter((input) => validate(input).length <= MAX_MIXED2_BYTES);
  for (const input of inputs)
    for (const [index, payload] of frames(input).entries()) {
      assert.equal(frameMode(payload), MODES[index]);
      assert.equal(compressor.decode(payload), input);
      const path = new URL('https://pi.sg/' + payload).pathname.slice(1);
      assert.equal(compressor.decode(path), input);
      for (const form of ['NFC', 'NFD', 'NFKC', 'NFKD'])
        assert.equal(compressor.decode(payload.normalize(form)), input);
    }
});

test('v2 and older links never share a payload', async () => {
  const links = await read('links.json');
  const older = [
    ...links.flatMap((fixture) => [fixture.ascii, fixture.compact]),
    ...(await read('legacy-links.json')).rows.map((row) => row.payload),
    ...(await read('predict-links.json')).flatMap((fixture) => fixture.frames),
    ...(await read('mixed-links.json')).flatMap((fixture) => [
      fixture.ascii,
      fixture.unicode
    ])
  ];
  for (const payload of older) assert.equal(frameMode(payload), null);
  for (const { input } of links.slice(0, 40))
    for (const payload of frames(input))
      assert.equal(isMixedInput(payload), false);
});

test('v2 reads a link the same way whatever was encoded before it', () => {
  const input = 'https://example.com/a/long-path-to-share?page=2&sort=new#top';
  const [payload] = frames(input);
  const text = (last) => {
    frames(last);
    return Buffer.from(decodeFrame('ascii', payload, decode)).toString();
  };
  for (const last of [
    input,
    'http://other.test/',
    input + '/more',
    input.slice(0, 30),
    input.replace('sort', 'size')
  ])
    assert.equal(text(last), input);
  assert.throws(
    () => codec.encode(validate(input), { deadline: performance.now() - 1 }),
    isPredictionDeadline
  );
  assert.equal(compressor.decode(payload), input);
});

test('v2 accepts only the canonical spelling of a link', () => {
  const input = 'https://example.com/a?x=1&x=2#end';
  const bytes = validate(input);
  const interval = codec.encode(bytes);
  const width = interval.upper - interval.lower;
  for (const mode of MODES) {
    const payload = encodeFrame(mode, bytes, interval);
    // A point from the upper half of the interval names the same bytes.
    const other = encodeFrame(mode, bytes, {
      ...interval,
      lower: interval.lower + width / 2n
    });
    assert.notEqual(other, payload);
    assert.throws(() => decodeFrame(mode, other, decode));
    for (const damaged of [
      '',
      payload.slice(0, -1),
      payload.slice(1),
      payload + payload,
      payload + 'A',
      payload + '\u0000',
      payload + '%',
      '~'.repeat(5000)
    ])
      assert.throws(() => compressor.decode(damaged));
  }
});

test('damaged v2 links are nearly always refused and stay bounded', async () => {
  const links = (await read('links.json')).slice(0, 15);
  let state = 0x4d495832;
  const random = (limit) => {
    state ^= state << 13;
    state ^= state >>> 17;
    state ^= state << 5;
    return (state >>> 0) % limit;
  };
  let opened = 0;
  let tried = 0;
  for (const { input } of links)
    for (const [index, payload] of frames(input).entries())
      for (let round = 0; round < 12; round++) {
        const characters = [...payload];
        const at = random(characters.length);
        if (round % 3 === 0) characters.splice(at, 1);
        else
          characters.splice(
            at,
            round % 3 === 1 ? 1 : 0,
            characters[random(characters.length)]
          );
        const damaged = characters.join('');
        if (damaged === payload) continue;
        tried++;
        try {
          decodeFrame(MODES[index], damaged, decode, {
            deadline: performance.now() + 5000
          });
          opened++;
        } catch (error) {
          assert.equal(isPredictionDeadline(error), false);
        }
      }
  // Most damage breaks the canonical form, and the check bits catch the rest.
  assert.ok(opened <= tried / 50, `${opened} of ${tried} opened`);
});

test('saved v2 links keep their exact payloads', () => {
  assert.equal(saved.length, 64);
  for (const { input, ascii, unicode } of saved) {
    assert.deepEqual(frames(input), [ascii, unicode]);
    for (const payload of [ascii, unicode])
      assert.equal(compressor.decode(payload), input);
  }
});

test('the models behind v2 links never change', async () => {
  const hashes = await read('../../models/checksums.json');
  const frozen = {
    escapes: '1f952c2782e8f985b6cf1bfbc35766f1874905481fee02664fe10be0330b91c5',
    hosts: '0f2aeedb46ddf27c33108cc97dbf662e9b58af28a8481cd237e2853c78c0d5a0',
    match: '62d6446e77a6b333b0a8c9f4eff68338af3dc9f6b640f4f8ee0ce314c2d4970d',
    mix: 'c17764394418ee1deabb8bd9bd0d1cec517a261be434e3215b9a945114044c73',
    ngram: '7f421ac5e6d0bf206c8b422f0853e1542406cf5593370f507484ee559d103736',
    slug: '8eac873699a6daeda944cf75b186e96ca177e0d41872dc37cf16c04f84c6fdf3'
  };
  for (const [name, hash] of Object.entries(frozen))
    assert.equal(hashes[`models/mixed-v2/${name}.bin`], hash, name);
});

test('v2 links work up to the byte limit', () => {
  const start = 'https://example.com/';
  const input = start + 'x'.repeat(MAX_MIXED2_BYTES - start.length);
  for (const payload of frames(input))
    assert.equal(compressor.decode(payload), input);
  const codecs = compressor
    .encodeAdditional(input + 'x')
    .map((candidate) => candidate.codec);
  assert.ok(!codecs.includes('mixed-v2'));
});

test('v2 stops at its deadline and leaves older candidates in place', () => {
  const input = 'https://example.com/' + 'long-path/'.repeat(20);
  const bytes = validate(input);
  const expired = { deadline: performance.now() - 1 };
  const [, payload] = frames(input);
  assert.throws(() => codec.encode(bytes, expired), isPredictionDeadline);
  assert.throws(() => codec.decode(1n, 3n, expired), isPredictionDeadline);
  assert.throws(
    () => compressor.decode(payload, expired),
    isPredictionDeadline
  );
  const tooLong = input + 'x'.repeat(MAX_MIXED2_BYTES);
  assert.throws(() => codec.encode(validate(tooLong)));
  const candidates = compressor.encodeAdditional(tooLong);
  assert.ok(candidates.length);
  assert.ok(candidates.every((candidate) => candidate.codec !== 'mixed-v2'));
});

test('v2 links are read by default but only made when switched on', () => {
  const input = 'https://example.com/a-short-link?value=12345';
  const reader = createCompressor(model);
  reader.warmup();
  const codecs = (instance) =>
    instance.encodeAdditional(input).map((candidate) => candidate.codec);
  assert.ok(!codecs(reader).includes('mixed-v2'));
  // The first call compiles the hot path and may miss the deadline.
  compressor.warmup();
  const made = compressor
    .encodeAdditional(input)
    .find((candidate) => candidate.codec === 'mixed-v2');
  assert.ok(made);
  for (const format of ['compact', 'ascii']) {
    const { payload } = renderResult(made, { format });
    assert.equal(reader.decode(payload), input);
  }
});

test('v2 links open through the real server in both formats', async () => {
  const links = (await read('links.json')).slice(0, 30);
  const app = await serve({ port: 0 });
  try {
    for (const { input } of links)
      for (const payload of frames(input)) {
        const { pathname } = new URL('https://pi.sg/' + payload);
        for (const path of [pathname, pathname + '~']) {
          const response = await fetch(app.origin + path);
          assert.equal(response.status, 200, payload);
          const page = await response.text();
          assert.ok(
            page.includes(`<strong dir="ltr">${new URL(input).host}</strong`)
          );
        }
      }
  } finally {
    await app.close();
  }
});

test('two threads can use the shared v2 engine at once', async () => {
  const source = `
    import { parentPort, workerData } from 'node:worker_threads';
    const { loadMixed2 } = await import(workerData.root + 'codecs/mixed2/codec.mjs');
    const { decodeFrame, encodeFrame } = await import(workerData.root + 'codecs/mixed2/frame.mjs');
    const codec = loadMixed2();
    parentPort.once('message', (rows) => {
      let wrong = 0;
      for (const { input, ascii } of rows) {
        const bytes = Buffer.from(input);
        if (encodeFrame('ascii', bytes, codec.encode(bytes)) !== ascii) wrong++;
        if (!bytes.equals(decodeFrame('ascii', ascii, codec.decode))) wrong++;
      }
      parentPort.postMessage(wrong);
    });
    parentPort.postMessage('ready');`;
  const next = (worker) =>
    new Promise((resolve, reject) => {
      worker.once('message', resolve);
      worker.once('error', reject);
    });
  const workers = [0, 1].map(
    () =>
      new Worker(
        new URL('data:text/javascript,' + encodeURIComponent(source)),
        { workerData: { root: new URL('../', import.meta.url).href } }
      )
  );
  try {
    await Promise.all(workers.map(next));
    const results = workers.map(next);
    workers[0].postMessage(saved);
    workers[1].postMessage(saved.toReversed());
    assert.deepEqual(await Promise.all(results), [0, 0]);
  } finally {
    await Promise.all(workers.map((worker) => worker.terminate()));
  }
});

test('the server makes v2 links only when PI_MIXED2_ENCODE is 1', async () => {
  const { input, ascii, unicode } = saved.find((row) =>
    row.input.endsWith('/?q=1&q=1&q=2&q=1')
  );
  const before = process.env.PI_MIXED2_ENCODE;
  try {
    for (const setting of ['0', '1']) {
      process.env.PI_MIXED2_ENCODE = setting;
      const pool = await createCompressionPool({ deadlineMs: 5000 });
      try {
        let made;
        // The first tries can miss the encoder's own time limit on a busy machine.
        for (let round = 0; round < 20 && !made; round++)
          made = (await pool.encode(input)).find(
            (candidate) => candidate.codec === 'mixed-v2'
          );
        assert.deepEqual(
          made,
          setting === '1'
            ? {
                codec: 'mixed-v2',
                asciiPayload: ascii,
                unicodePayload: unicode
              }
            : undefined
        );
      } finally {
        await pool.close();
      }
    }
  } finally {
    if (before === undefined) delete process.env.PI_MIXED2_ENCODE;
    else process.env.PI_MIXED2_ENCODE = before;
  }
});

test('the server does not start with a damaged v2 model', async () => {
  const copy = await mkdtemp(join(tmpdir(), 'pi-models-'));
  try {
    for (const name of ['codecs', 'src', 'dist', 'models', 'server.mjs'])
      await cp(
        fileURLToPath(new URL('../' + name, import.meta.url)),
        join(copy, name),
        { recursive: true }
      );
    await symlink(
      fileURLToPath(new URL('../node_modules', import.meta.url)),
      join(copy, 'node_modules')
    );
    const mix = join(copy, 'models/mixed-v2/mix.bin');
    const bytes = await readFile(mix);
    bytes[bytes.length >> 1] ^= 1;
    await writeFile(mix, bytes);
    const { serve: start } = await import(
      pathToFileURL(join(copy, 'server.mjs')).href
    );
    await assert.rejects(start({ port: 0 }), { code: 'UNAVAILABLE' });
  } finally {
    await rm(copy, { recursive: true, force: true });
  }
});

import { test } from 'node:test';
import assert from 'node:assert/strict';
import { createDecoder } from '../src/server-compressor.mjs';
import { readFile } from 'node:fs/promises';

test('a link pasted before the page script loads is compressed', async (t) => {
  const source = 'https://example.com/pasted-early?a=1';
  const elements = new Map();
  const element = (selector) => {
    if (!elements.has(selector))
      elements.set(
        selector,
        Object.assign(new EventTarget(), {
          value: '',
          textContent: '',
          setAttribute() {},
          removeAttribute() {}
        })
      );
    return elements.get(selector);
  };
  element('#input').value = source;
  const page = new EventTarget();
  Object.assign(globalThis, {
    document: { querySelector: element },
    window: page,
    location: { origin: 'https://pi.sg' },
    Worker: class {
      postMessage() {}
      terminate() {}
    }
  });
  t.after(() => page.dispatchEvent(new Event('pagehide')));

  await import('../src/app.mjs');
  const output = element('#output');
  for (let i = 0; i < 100 && !output.value; i++)
    await new Promise((resolve) => setTimeout(resolve, 20));

  const decoder = createDecoder(
    await readFile(new URL('../models/context-v1.bin', import.meta.url))
  );
  assert.equal(
    decoder.decode(output.value.slice('https://pi.sg/'.length)),
    source
  );
});

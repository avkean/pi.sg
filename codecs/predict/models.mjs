import { readFileSync } from 'node:fs';
import { createHash } from 'node:crypto';
import { createRequire } from 'node:module';
import { fileURLToPath } from 'node:url';

const root = new URL('../../', import.meta.url);
const hashes = JSON.parse(readFileSync(new URL('models/checksums.json', root)));
const { map } = createRequire(import.meta.url)('../../dist/files.node');

// The returned Buffer is the mapped file itself, so writing to it crashes.
export function readModel(name) {
  if (!Object.hasOwn(hashes, name)) throw Error('Unknown compression model');
  const bytes = map(fileURLToPath(new URL(name, root)));
  if (createHash('sha256').update(bytes).digest('hex') !== hashes[name])
    throw Error('Compression model checksum mismatch');
  return bytes;
}

import { createHash } from 'node:crypto';
import { readModel } from '../predict/models.mjs';
import { createGrammarCandidate } from './candidate.mjs';
const digest = (bytes) => createHash('sha256').update(bytes).digest('hex');
// Load immutable local models once when the worker starts. No network access.
export function loadGrammar(contextBytes) {
  if (
    digest(contextBytes) !==
    '638cc9cd45c041621bbf65fc08356546dcba80b88b99498f7cb93bd698087456'
  )
    throw Error('Frozen context model mismatch');
  const read = (name) => readModel('codecs/grammar/models/' + name);
  return createGrammarCandidate({
    contextBytes,
    domainBytes: read('majestic-262144-pool.bin'),
    domainMeta: JSON.parse(read('majestic-262144-meta.json')),
    skeletonBytes: read('skeleton-o6-c65536-hosts.bin'),
    skeletonMeta: JSON.parse(read('skeleton-o6-c65536-hosts-meta.json'))
  });
}

import { createRequire } from 'node:module';
import { validate } from '../core/core.mjs';
import { createDomains } from '../predict/domains.mjs';
import { loadPredictionModels } from '../predict/shared.mjs';
import { checkPredictionDeadline } from '../predict/deadline.mjs';
import { describe } from '../compact/arithmetic.mjs';
import { loadMixer } from './assets.mjs';
import { createMixedTails } from './tails.mjs';

const require = createRequire(import.meta.url);
const decoder = new TextDecoder('utf-8', { fatal: true, ignoreBOM: true });

export function createMixedPredictor(shared) {
  const {
    budget,
    domains,
    meta,
    language,
    words,
    nativeContext,
    nativeNeural
  } = loadPredictionModels(shared);

  // Both routes, and the check after decoding, see the same bytes before each
  // symbol. Cleared after each link so no submitted URL stays in memory.
  const seen = new Map();
  function predict(history) {
    const key = history.toString('latin1');
    let result = seen.get(key);
    if (!result) {
      result = {
        fresh: nativeContext.predict(
          history.subarray(-8),
          new Float64Array(257)
        ),
        predicted: nativeNeural.predict(history, new Float64Array(257))
      };
      seen.set(key, result);
    }
    return result;
  }

  const tails = createMixedTails(
    language,
    words,
    predict,
    loadMixer(require('../../dist/mixer.node')),
    budget
  );
  const codec = createDomains(domains, meta, tails, 256, {
    captureTrace: true
  });

  function encodeCandidates(input, { deadline = Infinity } = {}) {
    checkPredictionDeadline(deadline);
    const bytes = validate(input);
    checkPredictionDeadline(deadline);
    if (bytes.length > 256) return [];
    budget.expires = deadline;
    try {
      const candidates = codec.encodeCandidates(bytes).map((candidate) => {
        const description = describe(candidate.body);
        if (!description?.interval)
          throw new Error('Missing arithmetic interval');
        if (!(description.trace instanceof Uint32Array))
          throw new Error('Missing arithmetic trace');
        return {
          route: candidate.route,
          body: candidate.body,
          bytes,
          bitLength: description.terminal.bitLength,
          interval: description.interval,
          trace: description.trace
        };
      });
      checkPredictionDeadline(deadline);
      return candidates;
    } finally {
      seen.clear();
      budget.expires = Infinity;
    }
  }

  function decodeRational(source, { deadline = Infinity } = {}) {
    if (typeof source?.bit !== 'function')
      throw new Error('Invalid mixed prediction source');
    checkPredictionDeadline(deadline);
    seen.clear();
    budget.expires = deadline;
    try {
      const result = codec.decodeRational(source);
      const input = decoder.decode(result.bytes);
      validate(input);
      checkPredictionDeadline(deadline);
      return { input, ...result };
    } finally {
      budget.expires = Infinity;
    }
  }

  return Object.freeze({
    encodeCandidates,
    decodeRational,
    forget: () => seen.clear()
  });
}

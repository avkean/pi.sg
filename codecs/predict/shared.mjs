import { createRequire } from 'node:module';
import { unpackModel } from '../core/context/model-format.mjs';
import { openDomainPool } from '../grammar/domain-format.mjs';
import { createLanguageTails } from './language.mjs';
import { readModel } from './models.mjs';
import { loadWords } from './words.mjs';

const require = createRequire(import.meta.url);
let models;

// The old and mixed predictors read the same large models, so load them once.
export function loadPredictionModels() {
  if (models) return models;
  const nativeContext = require('../../dist/context.node');
  const nativeNeural = require('../../dist/neural.node');
  nativeContext.load(readModel('models/predict-v1/context.bin'));
  nativeNeural.load(readModel('models/predict-v1/neural.bin'));
  const contextScratch = new Float64Array(257);
  const budget = { expires: Infinity };
  const words = loadWords();
  models = {
    budget,
    domains: openDomainPool(
      readModel('codecs/grammar/models/majestic-262144-pool.bin')
    ),
    meta: JSON.parse(
      readModel('codecs/grammar/models/majestic-262144-meta.json')
    ),
    language: createLanguageTails(
      unpackModel(readModel('models/context-v1.bin')),
      words,
      { predict: (bytes) => nativeContext.predict(bytes, contextScratch) },
      budget
    ),
    words,
    nativeContext,
    nativeNeural
  };
  return models;
}

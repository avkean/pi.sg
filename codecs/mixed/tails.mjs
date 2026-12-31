import { checkPredictionDeadline } from '../predict/deadline.mjs';
import {
  advanceCategorical,
  categoricalValues,
  createCategoricalState
} from './categorical.mjs';

const EOS = 256;
const HISTORY = 48;

export function createMixedTails(
  { ppm, probabilities },
  words,
  predict,
  mix,
  budget
) {
  const controls = new Float64Array(13);
  const base = new Float64Array(257);
  const statistical = new Float64Array(257);
  const neural = new Float64Array(257);
  const cdf = new Uint32Array(258);

  function initial(prefix, room) {
    const raw = Buffer.alloc(prefix.length + room);
    raw.set(prefix);
    let history = ppm.start;
    for (const byte of prefix) history = ppm.advance(history, byte);
    return {
      full: prefix.length === 0,
      raw,
      length: prefix.length,
      history,
      oldMix: 0.5,
      word: '',
      previous: '',
      wordMix: 0.5,
      neuralMix: 0.5,
      categorical: createCategoricalState()
    };
  }

  function distribution(state) {
    const old = probabilities(state.history);
    const { fresh, predicted } = predict(
      state.raw.subarray(Math.max(0, state.length - HISTORY), state.length)
    );
    const wordDistribution = words.distribution(
      state.word,
      state.previous,
      0.5
    );
    const wordMix = wordDistribution ? state.wordMix : 0;
    controls.set(categoricalValues(state.categorical));
    controls[8] = Number(state.full);
    controls[9] = state.oldMix;
    controls[10] = wordMix;
    controls[11] = Number(state.word !== '');
    controls[12] = state.neuralMix;
    mix(
      controls,
      old,
      fresh,
      wordDistribution,
      predicted,
      base,
      statistical,
      neural,
      cdf
    );
    return { cdf, total: cdf[257], old, predicted, wordMix };
  }

  function advance(state, symbol, { old, predicted, wordMix }) {
    state.oldMix = 0.01 + (0.98 * state.oldMix * old[symbol]) / base[symbol];
    if ((symbol >= 65 && symbol <= 90) || (symbol >= 97 && symbol <= 122)) {
      const lower = symbol >= 65 && symbol <= 90 ? symbol + 32 : symbol;
      state.wordMix = statistical[symbol]
        ? Math.max(
            0,
            Math.min(
              1,
              1 - ((1 - wordMix) * base[symbol]) / statistical[symbol]
            )
          )
        : 0;
      state.word += String.fromCharCode(lower);
    } else {
      if (state.word) state.previous = state.word;
      if (![45, 95, 32, 47].includes(symbol)) state.previous = '';
      state.word = '';
      state.wordMix = 0.5;
    }
    state.neuralMix =
      0.05 + 0.9 * ((state.neuralMix * predicted[symbol]) / neural[symbol]);
    if (symbol === EOS) return;
    state.history = ppm.advance(state.history, symbol);
    state.raw[state.length++] = symbol;
    advanceCategorical(state.categorical, symbol);
  }

  function writeP(coder, bytes, prefix) {
    const state = initial(prefix, bytes.length);
    for (let index = 0; index <= bytes.length; index++) {
      checkPredictionDeadline(budget.expires);
      const symbol = index === bytes.length ? EOS : bytes[index];
      const probabilities = distribution(state);
      coder.write(
        probabilities.cdf[symbol],
        probabilities.cdf[symbol + 1],
        probabilities.total
      );
      advance(state, symbol, probabilities);
    }
  }

  function readP(coder, mirror, prefix, limit) {
    const state = initial(prefix, limit + 1);
    const output = [];
    for (let index = 0; index <= limit; index++) {
      checkPredictionDeadline(budget.expires);
      const probabilities = distribution(state);
      const target = coder.target(probabilities.total);
      let low = 0;
      let high = 257;
      while (low + 1 < high) {
        const middle = (low + high) >>> 1;
        if (probabilities.cdf[middle] <= target) low = middle;
        else high = middle;
      }
      coder.consume(
        probabilities.cdf[low],
        probabilities.cdf[low + 1],
        probabilities.total
      );
      mirror.write(
        probabilities.cdf[low],
        probabilities.cdf[low + 1],
        probabilities.total
      );
      if (low === EOS) return Uint8Array.from(output);
      output.push(low);
      advance(state, low, probabilities);
    }
    throw new Error('Mixed output limit');
  }

  return { ppm, writeP, readP };
}

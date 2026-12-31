import { createRequire } from 'node:module';
import { PredictionDeadlineError } from '../predict/deadline.mjs';
import { readModel } from '../predict/models.mjs';

const require = createRequire(import.meta.url);
export const MAX_MIXED2_BYTES = 1024;
// Seven bytes start the decoder and no symbol can use more than three.
const POINT_BYTES = 7 + 3 * (MAX_MIXED2_BYTES + 1);

function readInterval(buffer) {
  const lower = BigInt('0x' + buffer.toString('hex', 8));
  return {
    lower,
    upper: lower + buffer.readBigUInt64BE(0),
    denominator: 1n << BigInt(8 * (buffer.length - 8))
  };
}

function load() {
  const native = require('../../dist/mixed2.node');
  if (!native.isLoaded())
    native.load(
      readModel('models/mixed-v2/mix.bin'),
      readModel('models/mixed-v2/ngram.bin'),
      readModel('models/mixed-v2/slug.bin'),
      readModel('models/mixed-v2/match.bin'),
      readModel('models/mixed-v2/escapes.bin'),
      readModel('models/mixed-v2/hosts.bin')
    );

  function run(method, bytes, deadline) {
    const result = method(bytes, deadline - performance.now());
    if (!result) throw new PredictionDeadlineError();
    return result;
  }

  function encode(bytes, { deadline = Infinity } = {}) {
    return readInterval(run(native.encode, Buffer.from(bytes), deadline));
  }

  // Reads the exact fraction numerator / denominator, which must be below 1.
  function decode(numerator, denominator, { deadline = Infinity } = {}) {
    const digits = (numerator << BigInt(8 * POINT_BYTES)) / denominator;
    const point = Buffer.from(
      digits.toString(16).padStart(2 * POINT_BYTES, '0'),
      'hex'
    );
    const [bytes, interval] = run(native.decode, point, deadline);
    return { bytes, interval: readInterval(interval) };
  }

  return Object.freeze({ encode, decode, forget: native.forget });
}

let codec;

// Loading on the main thread first lets the workers use the same tables.
export function loadMixed2() {
  return (codec ??= load());
}

import { EMBEDDING_WIDTHS, FEATURE_SIZES } from './categorical.mjs';

const FEATURE_COUNT = 21;
const Q15 = 1 << 15;
const MAX_INPUT_Q15 = 20 * Q15;

function validateSigned32(values, length, name) {
  if (
    !Array.isArray(values) ||
    values.length !== length ||
    values.some((value) => value !== (value | 0))
  )
    throw new Error(`Invalid fixed tensor: ${name}`);
}

function validateModel(model) {
  if (
    model?.format !== 'pi-mixframe-fixed-gate-v1' ||
    !['tail', 'full'].includes(model.scoringMode) ||
    !Array.isArray(model.observedMeanQ20) ||
    !Array.isArray(model.observedScaleQ20) ||
    model.observedMeanQ20.length !== FEATURE_COUNT ||
    model.observedScaleQ20.length !== FEATURE_COUNT ||
    model.observedScaleQ20.some(
      (value) => !Number.isSafeInteger(value) || value <= 0
    ) ||
    !Array.isArray(model.embeddings) ||
    model.embeddings.length !== FEATURE_SIZES.length ||
    !Array.isArray(model.layers) ||
    model.layers.length !== 3
  )
    throw new Error('Invalid fixed gate model');
  validateSigned32(model.observedMeanQ20, FEATURE_COUNT, 'observed mean');
  validateSigned32(model.observedScaleQ20, FEATURE_COUNT, 'observed scale');
  let inputWidth = FEATURE_COUNT;
  const inputBounds = [];
  for (let index = 0; index < model.embeddings.length; index++) {
    const embedding = model.embeddings[index];
    const rows = FEATURE_SIZES[index];
    const width = EMBEDDING_WIDTHS[index];
    if (embedding.rows !== rows || embedding.width !== width)
      throw new Error('Invalid fixed embedding shape');
    validateSigned32(embedding.valuesQ15, rows * width, 'embedding');
    for (let column = 0; column < width; column++) {
      let maximum = 0;
      for (let row = 0; row < rows; row++)
        maximum = Math.max(
          maximum,
          Math.abs(embedding.valuesQ15[row * width + column])
        );
      inputBounds.push(maximum);
    }
    inputWidth += width;
  }
  inputBounds.push(...new Array(FEATURE_COUNT).fill(MAX_INPUT_Q15));
  const hidden = model.scoringMode === 'tail' ? [32, 16] : [64, 32];
  const widths = [inputWidth, ...hidden, 1];
  for (let index = 0; index < model.layers.length; index++) {
    const layer = model.layers[index];
    if (
      layer.inputWidth !== widths[index] ||
      layer.outputWidth !== widths[index + 1]
    )
      throw new Error('Invalid fixed layer shape');
    validateSigned32(
      layer.weightsQ16,
      layer.inputWidth * layer.outputWidth,
      'network weight'
    );
    validateSigned32(layer.biasQ31, layer.outputWidth, 'network bias');
    const sourceBounds =
      index === 0 ? inputBounds : new Array(layer.inputWidth).fill(Q15);
    for (let row = 0; row < layer.outputWidth; row++) {
      let bound = Math.abs(layer.biasQ31[row]);
      const start = row * layer.inputWidth;
      for (let column = 0; column < layer.inputWidth; column++)
        bound +=
          Math.abs(layer.weightsQ16[start + column]) * sourceBounds[column];
      if (!Number.isSafeInteger(bound))
        throw new Error('Fixed layer exceeds exact JavaScript integer range');
    }
  }
}

// Flatten a checked gate into the order codecs/predict/native/mixer.cc reads.
export function packFixedGate(model) {
  validateModel(model);
  return Int32Array.from([
    ...model.observedMeanQ20,
    ...model.observedScaleQ20,
    ...model.embeddings.flatMap((embedding) => embedding.valuesQ15),
    ...model.layers.flatMap((layer) => [...layer.weightsQ16, ...layer.biasQ31])
  ]);
}

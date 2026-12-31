import { crc32 } from '../core/bytes.mjs';
import { checkPredictionDeadline } from '../predict/deadline.mjs';
import {
  DENSE_WIDE_RADIX,
  denseWideCharacter,
  denseWideValue
} from '../../src/dense.mjs';

export const MAX_FRAME_BYTES = 1024;

// Skip lengths where the interval expects under 1 / 2 ** POINT_BITS points.
// Taking a lucky point there saves almost nothing, while damaged links mostly
// decode to such overlong URLs, so refusing them catches most damage.
const POINT_BITS = 2;

const WORD = 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789';
// Parentheses and apostrophes are left out because link detectors in chat apps
// cut links at them.
const PUNCTUATION = '-.!$&+,;=:@';
// Chat apps read *text*, _text_ and ~text~ as formatting when the first sign
// follows something else than a letter or digit, so here it never does.
const FORMATTING = '*_~';

// Assigned letters only. The filter drops the ones that change under Unicode
// normalization, which never changes for a code point once it is assigned.
// Hiragana is left out because Apple's link detector cuts a link at some
// particles, and so are tiny marks and letters too new for many fonts.
const LETTER_RANGES = [
  [0xde, 0xdf],
  [0xe6, 0xe6],
  [0xf0, 0xf0],
  [0xf8, 0xf8],
  [0xfe, 0x24f],
  [0x250, 0x2af],
  [0x391, 0x3a1],
  [0x3a3, 0x3c9],
  [0x400, 0x481],
  [0x48a, 0x4ff],
  [0x531, 0x556],
  [0x561, 0x586],
  [0x10d0, 0x10f0],
  [0x1200, 0x1248],
  [0x124a, 0x124d],
  [0x1250, 0x1256],
  [0x125a, 0x125d],
  [0x1260, 0x1288],
  [0x128a, 0x128d],
  [0x1290, 0x12b0],
  [0x12b2, 0x12b5],
  [0x12b8, 0x12be],
  [0x12c2, 0x12c5],
  [0x12c8, 0x12d6],
  [0x12d8, 0x1310],
  [0x1312, 0x1315],
  [0x1318, 0x135a],
  [0x13a0, 0x13f4],
  [0x1401, 0x141d],
  [0x1430, 0x1449],
  [0x144b, 0x166c],
  [0x166f, 0x1676],
  [0x30a1, 0x30fa],
  [0x3105, 0x312c]
];
// Safari may show these as percent escapes because they look like others.
const LOOKALIKES = 'ĸǀǃȷɑɡՈՍՑՕոսցօᑭᑯᑲᒪᕼᖇᖯᖴᗅᗞᗩᗱᗴ';
const LETTERS = LETTER_RANGES.flatMap(([first, last]) =>
  Array.from({ length: last - first + 1 }, (_, index) =>
    String.fromCharCode(first + index)
  )
).filter(
  (letter) =>
    letter.normalize('NFKD') === letter && !LOOKALIKES.includes(letter)
);
const letterValues = new Map(
  LETTERS.map((letter, index) => [letter.charCodeAt(0), index])
);

const ASCII_CHARACTERS = WORD + PUNCTUATION + FORMATTING;
const asciiValues = new Map(
  [...ASCII_CHARACTERS].map((character, index) => [
    character.charCodeAt(0),
    index
  ])
);
const BASE = Number(DENSE_WIDE_RADIX);

// A frame ends in a word character and has at least one mark, which no older
// decoder accepts anywhere. Groups list the characters in digit order.
// `bitsPerCharacter` is log2 of the alphabet rounded up, in hundredths.
const MODES = {
  unicode: {
    checkBits: 5,
    maximumLength: 420,
    bitsPerCharacter: 1535,
    groups: [
      { size: BASE, word: true },
      { size: LETTERS.length, word: true, mark: true }
    ],
    character: (digit) =>
      digit < BASE ? denseWideCharacter(digit) : LETTERS[digit - BASE],
    digit: (code) =>
      letterValues.has(code)
        ? BASE + letterValues.get(code)
        : denseWideValue(code)
  },
  ascii: {
    checkBits: 7,
    maximumLength: 1024,
    bitsPerCharacter: 625,
    groups: [
      { size: WORD.length, word: true },
      { size: PUNCTUATION.length },
      { size: FORMATTING.length - 1, afterWord: true },
      { size: 1, afterWord: true, mark: true }
    ],
    character: (digit) => ASCII_CHARACTERS[digit],
    digit: (code) => asciiValues.get(code) ?? -1
  }
};
for (const mode of Object.values(MODES)) {
  let start = 0;
  for (const group of mode.groups) {
    group.start = start;
    start += group.size;
  }
  mode.tails = [[0n, 0n, 0n, 1n]];
}

function modeOf(name) {
  if (!Object.hasOwn(MODES, name)) throw new TypeError('Unknown frame mode');
  return MODES[name];
}

// What the next character may be depends on two facts about the text so far:
// whether it ends in a word character (1) and whether it has a mark (2).
const COMPLETE = 3;
const allows = (state, group) => !group.afterWord || (state & 1) === 1;
const advance = (state, group) =>
  (group.word ? 1 : 0) | (state & 2) | (group.mark ? 2 : 0);

// The number of ways to complete a frame with `length` more characters.
function tailCount(mode, length, state) {
  const { groups, tails } = mode;
  while (tails.length <= length) {
    const shorter = tails.at(-1);
    tails.push(
      [0, 1, 2, 3].map((from) =>
        groups
          .filter((group) => allows(from, group))
          .reduce(
            (sum, group) =>
              sum + BigInt(group.size) * shorter[advance(from, group)],
            0n
          )
      )
    );
  }
  return tails[length][state];
}

// Points count the frames of one length in digit order.
function pointText(mode, point, length) {
  let output = '';
  let state = 0;
  for (let left = length - 1; left >= 0; left--)
    for (const group of mode.groups) {
      if (!allows(state, group)) continue;
      const each = tailCount(mode, left, advance(state, group));
      const all = BigInt(group.size) * each;
      if (point >= all) {
        point -= all;
        continue;
      }
      output += mode.character(group.start + Number(point / each));
      point %= each;
      state = advance(state, group);
      break;
    }
  return output;
}

// Returns one [group, index] pair per character, or null when it is no frame.
function readSymbols(mode, text) {
  if (text.length > mode.maximumLength) return null;
  const symbols = [];
  let state = 0;
  for (let index = 0; index < text.length; index++) {
    const digit = mode.digit(text.charCodeAt(index));
    const group = mode.groups.find(
      ({ start, size }) => digit >= start && digit < start + size
    );
    if (!group || !allows(state, group)) return null;
    symbols.push([group, digit - group.start]);
    state = advance(state, group);
  }
  return state === COMPLETE ? symbols : null;
}

function textPoint(mode, text) {
  const symbols = readSymbols(mode, text);
  if (!symbols) throw new Error('Invalid frame');
  let point = 0n;
  let state = 0;
  let left = text.length;
  for (const [group, index] of symbols) {
    left--;
    for (const other of mode.groups) {
      if (!allows(state, other)) continue;
      const each = tailCount(mode, left, advance(state, other));
      if (other === group) {
        point += BigInt(index) * each;
        break;
      }
      point += BigInt(other.size) * each;
    }
    state = advance(state, group);
  }
  return point;
}

function restoreText(name, payload) {
  const mode = modeOf(name);
  if (typeof payload !== 'string' || payload.length > 3 * mode.maximumLength)
    throw new RangeError('Invalid frame length');
  if (name === 'ascii' || !/[\u1100-\u11ff]/.test(payload)) return payload;
  // Only decomposed Hangul may be repaired. Other characters must not
  // normalize their way into the alphabet.
  for (let index = 0; index < payload.length; index++) {
    const code = payload.charCodeAt(index);
    const jamo =
      (code >= 0x1100 && code <= 0x1112) ||
      (code >= 0x1161 && code <= 0x1175) ||
      (code >= 0x11a8 && code <= 0x11c2);
    if (!jamo && mode.digit(code) < 0)
      throw new Error('Invalid frame character');
  }
  return payload.normalize('NFC');
}

function bitLength(value) {
  const hex = value.toString(16);
  return 4 * hex.length - Math.clz32(parseInt(hex[0], 16)) + 28;
}

/**
 * `interval` is the final arithmetic interval, including the end symbol, as
 * BigInts: { lower, upper, denominator }, half open.
 */
export function encodeFrame(
  name,
  bytes,
  interval,
  { deadline = Infinity } = {}
) {
  const mode = modeOf(name);
  if (!(bytes instanceof Uint8Array) || bytes.length > MAX_FRAME_BYTES)
    throw new RangeError('Frame input limit');
  const width = interval.upper - interval.lower;
  if (
    interval.lower < 0n ||
    width <= 0n ||
    interval.upper > interval.denominator
  )
    throw new RangeError('Invalid arithmetic interval');
  checkPredictionDeadline(deadline);
  const check = crc32(bytes) & (2 ** mode.checkBits - 1);
  const lower =
    (interval.lower << BigInt(mode.checkBits)) + width * BigInt(check);
  const upper = lower + width;
  const denominator = interval.denominator << BigInt(mode.checkBits);
  const needed = bitLength(denominator) - bitLength(width) - POINT_BITS - 1;
  const first = Math.max(1, Math.floor((100 * needed) / mode.bitsPerCharacter));
  for (let length = first; length <= mode.maximumLength; length++) {
    checkPredictionDeadline(deadline);
    const count = tailCount(mode, length, 0);
    if ((count * width) << BigInt(POINT_BITS) < denominator) continue;
    const point = (lower * count + denominator - 1n) / denominator;
    if (point * denominator < upper * count)
      return pointText(mode, point, length);
  }
  throw new RangeError('Frame payload limit');
}

/**
 * `decode(point, count, { deadline })` reads the exact fraction point/count and
 * returns { bytes, interval }, with the interval the encoder gives those bytes.
 */
export function decodeFrame(
  name,
  payload,
  decode,
  { deadline = Infinity } = {}
) {
  const mode = modeOf(name);
  checkPredictionDeadline(deadline);
  const text = restoreText(name, payload);
  const point = textPoint(mode, text);
  const { bytes, interval } = decode(point, tailCount(mode, text.length, 0), {
    deadline
  });
  // Re-encoding covers the check bits, the shortest length and the first point.
  if (encodeFrame(name, bytes, interval, { deadline }) !== text)
    throw new Error('Invalid frame');
  return bytes;
}

/** Names the mode of a v2 payload from its characters alone, or null. */
export function frameMode(payload) {
  for (const [name, mode] of Object.entries(MODES)) {
    try {
      if (readSymbols(mode, restoreText(name, payload))) return name;
    } catch {}
  }
  return null;
}

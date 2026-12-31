#include <algorithm>
#include <array>
#include <cstdlib>
#include <memory>
#include <vector>

#include "common.h"

namespace pi::predict {
namespace {

constexpr size_t kObserved = 21, kCategories = 8, kInputs = 42, kLog = 65537;
constexpr std::array<int32_t, kCategories> kRows{4, 258, 7, 512, 6, 9, 11, 11};
constexpr std::array<int32_t, kCategories> kWidths{4, 4, 2, 2, 2, 3, 2, 2};
constexpr double kScale = 65200;
constexpr int64_t kQ15 = 1 << 15, kQ20 = 1 << 20, kQ24 = 1 << 24;
constexpr int64_t kMaxEntropy = 8394506;

// Order of the values that arrive together in the controls array.
enum Control { kGate = kCategories, kOldMix, kWordMix, kInWord, kNeuralMix, kControls };

using Frequencies = std::array<uint32_t, kSymbols>;

// Every partial sum is an integer below 2^53, so doubles stay exact here.
struct Layer {
  size_t inputs, outputs;
  std::vector<double> weights, biases;
};

struct Gate {
  std::vector<int32_t> mean, scale, embeddings;
  std::array<Layer, 3> layers;
};

struct Addon {
  std::array<Gate, 2> gates;
  std::vector<uint32_t> log2;
  std::vector<uint16_t> tanh;
};

template <size_t Count>
Addon& Arguments(napi_env env, napi_callback_info info, napi_value (&args)[Count]) {
  size_t argc = Count;
  void* data = nullptr;
  Check(napi_get_cb_info(env, info, &argc, args, nullptr, &data));
  if (argc != Count) throw Error{"Wrong number of arguments", true};
  if (!data) throw Error{"Missing mixer state"};
  return *static_cast<Addon*>(data);
}

// The values arrive already checked by gate.mjs, in the order read here.
Gate ReadGate(napi_env env, napi_value value, size_t first, size_t second) {
  size_t embedding = 0;
  for (size_t i = 0; i < kCategories; ++i) embedding += size_t(kRows[i] * kWidths[i]);
  const std::array<size_t, 4> widths{kInputs, first, second, 1};
  size_t length = 2 * kObserved + embedding;
  for (size_t i = 0; i < 3; ++i) length += (widths[i] + 1) * widths[i + 1];
  const int32_t* at = GetArray<int32_t>(env, value, napi_int32_array, length);

  Gate gate;
  const auto take = [&at](std::vector<int32_t>& out, size_t count) {
    out.assign(at, at + count);
    at += count;
  };
  take(gate.mean, kObserved);
  take(gate.scale, kObserved);
  take(gate.embeddings, embedding);
  for (size_t i = 0; i < 3; ++i) {
    Layer& layer = gate.layers[i];
    layer.inputs = widths[i];
    layer.outputs = widths[i + 1];
    layer.weights.resize(layer.inputs * layer.outputs);
    for (size_t row = 0; row < layer.outputs; ++row) {
      for (size_t column = 0; column < layer.inputs; ++column) {
        layer.weights[column * layer.outputs + row] = *at++;
      }
    }
    layer.biases.assign(at, at + layer.outputs);
    at += layer.outputs;
  }
  return gate;
}

napi_value Load(napi_env env, napi_callback_info info) {
  return Guard(env, [&]() {
    napi_value args[4];
    Addon& addon = Arguments(env, info, args);
    const uint32_t* log2 = GetArray<uint32_t>(env, args[0], napi_uint32_array, kLog);
    const uint16_t* tanh = GetArray<uint16_t>(env, args[1], napi_uint16_array, kLog);
    Addon next;
    next.gates = {ReadGate(env, args[2], 32, 16), ReadGate(env, args[3], 64, 32)};
    next.log2.assign(log2, log2 + kLog);
    next.tanh.assign(tanh, tanh + kLog);
    addon = std::move(next);
    return args[0];
  });
}

int64_t RoundEven(int64_t numerator, int64_t denominator) {
  const int64_t absolute = std::abs(numerator);
  int64_t quotient = absolute / denominator;
  const int64_t twice = 2 * (absolute - quotient * denominator);
  quotient += twice > denominator || (twice == denominator && (quotient & 1));
  return numerator < 0 ? -quotient : quotient;
}

void BlendWords(const double* base, const double* words, double mix, bool in_word,
                double* out) {
  double letter_mass = 0;
  for (size_t s = 'a'; s <= 'z'; ++s) letter_mass += base[s] + base[s - 32];
  const double other = in_word ? words[256] / (1 - letter_mass) : 1;
  for (size_t s = 0; s < kSymbols; ++s) {
    out[s] = (1 - mix) * base[s] + mix * (base[s] * other);
  }
  const double letters = in_word ? 1 : letter_mass;
  for (size_t lower = 'a'; lower <= 'z'; ++lower) {
    for (size_t s : {lower, lower - 32}) {
      const double q = words[lower] * letters * base[s] / (base[lower] + base[lower - 32]);
      out[s] = (1 - mix) * base[s] + mix * q;
    }
  }
}

uint32_t Quantize(const double* distribution, Frequencies& out) {
  uint32_t total = 0;
  bool valid = true;
  for (size_t s = 0; s < kSymbols; ++s) {
    const double value = distribution[s] * kScale;
    valid &= value <= 65536;
    out[s] = value > 1 && value <= 65536 ? uint32_t(int32_t(value)) : 1;
    total += out[s];
  }
  if (!valid || total > 65536) throw Error{"Invalid expert frequencies"};
  return total;
}

struct Expert {
  int64_t total, top = 0, second = 0, symbol = 0, entropy = 0;
  std::array<int64_t, 5> masses{};
};

Expert Observe(const Frequencies& values, uint32_t total, const uint32_t* log2) {
  Expert out{total};
  int64_t numerator = int64_t(total) * log2[total];
  for (size_t s = 0; s < kSymbols; ++s) {
    const int64_t value = values[s];
    numerator -= value * log2[value];
    if (value > out.top) {
      out.second = out.top;
      out.top = value;
      out.symbol = int64_t(s);
    } else if (value > out.second) {
      out.second = value;
    }
  }
  out.entropy = std::clamp<int64_t>(RoundEven(numerator, 16 * int64_t(total)), 0, kMaxEntropy);
  const auto sum = [&values](size_t from, size_t to) {
    int64_t mass = 0;
    for (size_t s = from; s <= to; ++s) mass += values[s];
    return mass;
  };
  const int64_t digit = sum('0', '9'), lower = sum('a', 'z'), upper = sum('A', 'Z');
  const int64_t token = digit + lower + upper + values['-'] + values['_'];
  const int64_t delimiter = int64_t(values['#']) + values['&'] + values['/'] + values['='] +
                            values['?'] + values[256];
  out.masses = {digit, lower, upper, token, delimiter};
  return out;
}

std::array<int64_t, kObserved> Features(const Frequencies& left, const Expert& a,
                                        const Frequencies& right, const Expert& b) {
  uint64_t overlap = 0, dot = 0;
  for (size_t s = 0; s < kSymbols; ++s) {
    overlap += std::min(uint64_t(left[s]) * uint64_t(b.total),
                        uint64_t(right[s]) * uint64_t(a.total));
    dot += uint64_t(left[s]) * right[s];
  }
  const auto ratio = [](int64_t value, int64_t total) {
    return RoundEven(value * kQ20, total);
  };
  const int64_t both = a.total * b.total;
  std::array<int64_t, kObserved> out{a.entropy,
                                     b.entropy,
                                     ratio(a.top, a.total),
                                     ratio(b.top, b.total),
                                     ratio(a.second, a.total),
                                     ratio(b.second, b.total),
                                     ratio(int64_t(overlap), both),
                                     ratio(int64_t(dot), both),
                                     a.symbol * 4096,
                                     b.symbol * 4096,
                                     a.symbol == b.symbol ? kQ20 : 0};
  for (size_t i = 0; i < a.masses.size(); ++i) {
    out[11 + 2 * i] = ratio(a.masses[i], a.total);
    out[12 + 2 * i] = ratio(b.masses[i], b.total);
  }
  return out;
}

int64_t Tanh(const Addon& addon, int64_t value) {
  return value < 0 ? -int64_t(addon.tanh[size_t(-value)]) : addon.tanh[size_t(value)];
}

int64_t RightWeight(const Addon& addon, const Gate& gate, const double* categories,
                    const std::array<int64_t, kObserved>& observed) {
  std::array<double, 64> values{}, sums;
  size_t at = 0, table = 0;
  for (size_t i = 0; i < kCategories; ++i) {
    const double row = categories[i];
    if (!(row >= 0 && row < kRows[i])) throw Error{"Mixer category out of range"};
    const size_t start = table + size_t(row) * size_t(kWidths[i]);
    for (int32_t j = 0; j < kWidths[i]; ++j) {
      values[at++] = gate.embeddings[start + size_t(j)];
    }
    table += size_t(kRows[i] * kWidths[i]);
  }
  for (size_t i = 0; i < kObserved; ++i) {
    values[at++] = double(std::clamp<int64_t>(
        RoundEven((observed[i] - gate.mean[i]) * kQ15, gate.scale[i]), -20 * kQ15, 20 * kQ15));
  }
  for (const Layer& layer : gate.layers) {
    std::copy(layer.biases.begin(), layer.biases.end(), sums.begin());
    const double* weights = layer.weights.data();
    for (size_t j = 0; j < layer.inputs; ++j, weights += layer.outputs) {
      for (size_t i = 0; i < layer.outputs; ++i) sums[i] += weights[i] * values[j];
    }
    if (layer.outputs == 1) break;
    for (size_t i = 0; i < layer.outputs; ++i) {
      values[i] = double(Tanh(
          addon, std::clamp<int64_t>(RoundEven(int64_t(sums[i]), 1 << 18), -65536, 65536)));
    }
  }
  return kQ15 +
         Tanh(addon, std::clamp<int64_t>(RoundEven(int64_t(sums[0]), 1 << 19), -32768, 32768));
}

void Mix(const Frequencies& left, int64_t left_total, const Frequencies& right,
         int64_t right_total, int64_t weight, uint32_t* cdf) {
  uint32_t total = 0;
  for (size_t s = 0; s < kSymbols; ++s) {
    cdf[s] = total;
    const int64_t from = RoundEven(left[s] * kQ24, left_total);
    const int64_t to = RoundEven(right[s] * kQ24, right_total);
    const int64_t mixed =
        std::clamp<int64_t>(from + RoundEven(weight * (to - from), 1 << 16), 0, kQ24);
    total += uint32_t(std::max<int64_t>(1, (int64_t(kScale) * mixed) >> 24));
  }
  cdf[kSymbols] = total;
  if (total > 65536) throw Error{"Mixed CDF exceeds coder range"};
}

// mix(controls, old, fresh, words or null, neural, base, left, right, cdf)
napi_value MixExperts(napi_env env, napi_callback_info info) {
  return Guard(env, [&]() {
    napi_value args[9];
    const Addon& addon = Arguments(env, info, args);
    if (addon.log2.empty()) throw Error{"No mixer loaded"};
    const double* controls =
        GetArray<double>(env, args[0], napi_float64_array, size_t(kControls));
    const double* old = GetOutput(env, args[1]);
    const double* fresh = GetOutput(env, args[2]);
    napi_valuetype words_type;
    Check(napi_typeof(env, args[3], &words_type));
    const double* words = words_type == napi_null ? nullptr : GetOutput(env, args[3]);
    const double* neural = GetOutput(env, args[4]);
    double* base = GetOutput(env, args[5]);
    double* left = GetOutput(env, args[6]);
    double* right = GetOutput(env, args[7]);
    uint32_t* cdf = GetArray<uint32_t>(env, args[8], napi_uint32_array, kSymbols + 1);

    const double old_mix = controls[kOldMix], neural_mix = controls[kNeuralMix];
    for (size_t s = 0; s < kSymbols; ++s) {
      base[s] = old_mix * old[s] + (1 - old_mix) * fresh[s];
    }
    if (words) {
      BlendWords(base, words, controls[kWordMix], controls[kInWord] != 0, left);
    } else {
      std::copy_n(base, kSymbols, left);
    }
    for (size_t s = 0; s < kSymbols; ++s) {
      right[s] = (1 - neural_mix) * old[s] + neural_mix * neural[s];
    }

    Frequencies left_values, right_values;
    const uint32_t left_total = Quantize(left, left_values);
    const uint32_t right_total = Quantize(right, right_values);
    const auto observed =
        Features(left_values, Observe(left_values, left_total, addon.log2.data()),
                 right_values, Observe(right_values, right_total, addon.log2.data()));
    const Gate& gate = addon.gates[controls[kGate] != 0];
    Mix(left_values, left_total, right_values, right_total,
        RightWeight(addon, gate, controls, observed), cdf);
    return args[8];
  });
}

napi_value Init(napi_env env, napi_value exports) {
  return Guard(env, [&]() {
    CheckFloatingPoint();
    auto addon = std::make_unique<Addon>();
    Check(napi_add_env_cleanup_hook(
        env, [](void* data) { delete static_cast<Addon*>(data); }, addon.get()));
    Addon* data = addon.release();
    const napi_property_descriptor properties[] = {
        {"load", nullptr, Load, nullptr, nullptr, nullptr, napi_default, data},
        {"mix", nullptr, MixExperts, nullptr, nullptr, nullptr, napi_default, data},
    };
    Check(napi_define_properties(env, exports, 2, properties));
    return exports;
  });
}

}  // namespace
}  // namespace pi::predict

NAPI_MODULE(NODE_GYP_MODULE_NAME, pi::predict::Init)

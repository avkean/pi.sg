#pragma once

#include <cstddef>
#include <cstdint>

#include "adaptive.h"
#include "escapes.h"
#include "hosts.h"
#include "mix.h"
#include "ngram.h"
#include "slug.h"

#if defined(__linux__) && defined(__x86_64__) && defined(__GNUC__)
#define PI_MIXED2_AVX2 1
#endif

namespace pi::mixed2 {

// Load order: codec.mjs lists the files.
constexpr size_t kModels = 6;

struct Model {
  const uint8_t* data;
  size_t size;
};

struct Engine {
  // The order the mixer was trained with.
  enum Expert { kNgram, kMatch, kEscapes, kSlug, kHosts, kExperts };

  pi_ngram::Model ngram;
  slug::Slug slug;
  adaptive::MatchExpert match;
  esc::Escapes escapes;
  hosts::Model host_model;
  hosts::Expert host;
  Mixer mixer;
  uint16_t costs[kExperts][257];
  const uint16_t* rows[kExperts];
  uint32_t cdf[258];

  bool Load(const Model (&models)[kModels]) {
    const auto load = [](auto& part, const Model& model) {
      return part.load(model.data, model.size);
    };
    const auto& [mix, grams, slugs, matches, escaped, names] = models;
    for (int i = 0; i < kExperts; ++i) rows[i] = costs[i];
    if (!load(mixer, mix) || mixer.k != kExperts || !load(ngram, grams) || !load(slug, slugs) ||
        !load(match, matches) || !load(escapes, escaped) || !load(host_model, names))
      return false;
    host.init(&host_model);
    return true;
  }

  void Reset() {
    ngram.reset();
    slug.reset();
    match.reset();
    escapes.reset();
    host.reset();
    mixer.reset();
  }

  // Fills cdf and returns its total.
  uint32_t Predict() {
#if defined(PI_MIXED2_AVX2)
    static const bool available = __builtin_cpu_supports("avx2");
    if (available) return PredictAvx2();
#endif
    return PredictGeneric();
  }

#if defined(PI_MIXED2_AVX2)
  // The same code with everything it calls compiled for AVX2. All of it is integer
  // maths, so the result cannot differ.
  __attribute__((target("avx2"), flatten)) uint32_t PredictAvx2() { return PredictGeneric(); }
#endif

  uint32_t PredictGeneric() {
    ngram.predict(costs[kNgram]);
    slug.predict(costs[kSlug]);
    match.predict(costs[kMatch]);
    escapes.predict(costs[kEscapes]);
    host.predict(costs[kHosts]);
    const uint8_t context[] = {uint8_t(ngram.depth), uint8_t(match.m.shape.opaque()),
                               uint8_t(escapes.mode()), uint8_t(host.flag())};
    return mixer.mix(rows, cdf, context);
  }

  void Update(int byte) {
    mixer.update(byte);
    ngram.update(byte);
    slug.update(byte);
    match.update(byte);
    escapes.update(byte);
    host.update(byte);
  }
};

}  // namespace pi::mixed2

#include <algorithm>
#include <array>
#include <chrono>
#include <memory>
#include <mutex>

#include "../../predict/native/common.h"
#include "coder.h"
#include "engine.h"

namespace pi::mixed2 {
namespace {

using predict::Bytes;
using predict::Check;
using predict::Error;
using predict::Guard;
using predict::Reference;

constexpr int kEnd = 256;
constexpr uint32_t kMaxInput = 1024;

struct Step {
  uint32_t start, end, total;
  int symbol;
};

struct Addon;

// One engine serves every worker, because its tables are too large to repeat.
// It reads the model bytes in place, so it goes away with the thread that
// loaded it. The server loads it on the main thread.
struct Shared {
  std::timed_mutex mutex;
  std::unique_ptr<Engine> engine;
  // The last encode. The check decode after it takes the same steps, and a point
  // inside a kept step needs no prediction, because the text before it is the same.
  std::array<Step, kMaxInput + 1> steps;
  size_t kept = 0;
  const Addon* owner = nullptr;
};
Shared shared;

struct Addon {
  Reference prototype;
  Reference models;
  Interval interval;

  explicit Addon(napi_env env) : prototype(env), models(env) {}

  ~Addon() {
    const std::lock_guard lock(shared.mutex);
    if (shared.owner != this) return;
    shared.engine.reset();
    shared.kept = 0;
    shared.owner = nullptr;
  }
};

struct Deadline {
  std::chrono::steady_clock::time_point end;

  explicit Deadline(double ms)
      : end(std::chrono::steady_clock::now() +
            std::chrono::microseconds(int64_t(std::min(std::max(ms, 0.0), 1e6) * 1000))) {}

  bool Passed() const { return std::chrono::steady_clock::now() > end; }
};

using Lock = std::unique_lock<std::timed_mutex>;

Engine& Loaded() {
  if (!shared.engine) throw Error{"No mixed model loaded"};
  return *shared.engine;
}

template <size_t Count>
Addon& Arguments(napi_env env, napi_callback_info info, napi_value (&args)[Count]) {
  size_t argc = Count;
  void* data = nullptr;
  Check(napi_get_cb_info(env, info, &argc, args, nullptr, &data));
  if (argc != Count) throw Error{"Wrong number of arguments", true};
  return *static_cast<Addon*>(data);
}

double Number(napi_env env, napi_value value) {
  double number;
  Check(napi_get_value_double(env, value, &number));
  return number;
}

// Big-endian: the eight range bytes, then every byte of low.
napi_value IntervalBuffer(napi_env env, const Interval& interval) {
  napi_value result;
  void* data;
  Check(napi_create_buffer(env, 8 + interval.head.size() + 7, &data, &result));
  uint8_t* out = static_cast<uint8_t*>(data);
  for (int shift = 56; shift >= 0; shift -= 8) *out++ = uint8_t(interval.range >> shift);
  out = std::copy(interval.head.begin(), interval.head.end(), out);
  for (int shift = 48; shift >= 0; shift -= 8) *out++ = uint8_t(interval.low >> shift);
  return result;
}

napi_value Undefined(napi_env env) {
  napi_value result;
  Check(napi_get_undefined(env, &result));
  return result;
}

napi_value IsLoaded(napi_env env, napi_callback_info) {
  return Guard(env, [&]() {
    const std::lock_guard lock(shared.mutex);
    napi_value result;
    Check(napi_get_boolean(env, shared.engine != nullptr, &result));
    return result;
  });
}

napi_value Load(napi_env env, napi_callback_info info) {
  return Guard(env, [&]() {
    napi_value args[kModels];
    Addon& addon = Arguments(env, info, args);
    const std::lock_guard lock(shared.mutex);
    if (shared.engine) return Undefined(env);
    Model models[kModels];
    napi_value kept;
    Check(napi_create_array(env, &kept));
    for (size_t i = 0; i < kModels; ++i) {
      const Bytes bytes = predict::GetBuffer(env, args[i], addon.prototype.value);
      models[i] = {bytes.data, bytes.size};
      Check(napi_set_element(env, kept, uint32_t(i), args[i]));
    }
    auto engine = std::make_unique<Engine>();
    if (!engine->Load(models)) throw Error{"Invalid mixed model"};
    Check(napi_create_reference(env, kept, 1, &addon.models.value));
    shared.engine = std::move(engine);
    shared.owner = &addon;
    return Undefined(env);
  });
}

napi_value Encode(napi_env env, napi_callback_info info) {
  return Guard(env, [&]() {
    napi_value args[2];
    Addon& addon = Arguments(env, info, args);
    const Bytes text = predict::GetBuffer(env, args[0], addon.prototype.value);
    const Deadline deadline(Number(env, args[1]));
    if (text.size > kMaxInput) throw Error{"Mixed input limit"};
    const Lock lock(shared.mutex, deadline.end);
    if (!lock) return Undefined(env);
    Engine& engine = Loaded();
    addon.interval.Reset();
    engine.Reset();
    shared.kept = 0;
    for (size_t i = 0;; ++i) {
      if (deadline.Passed()) return Undefined(env);
      const int symbol = i < text.size ? text.data[i] : kEnd;
      const uint32_t total = engine.Predict();
      addon.interval.Narrow(engine.cdf[symbol], engine.cdf[symbol + 1], total);
      shared.steps[shared.kept++] = {engine.cdf[symbol], engine.cdf[symbol + 1], total, symbol};
      if (symbol == kEnd) return IntervalBuffer(env, addon.interval);
      engine.Update(symbol);
    }
  });
}

napi_value Decode(napi_env env, napi_callback_info info) {
  return Guard(env, [&]() {
    napi_value args[2];
    Addon& addon = Arguments(env, info, args);
    const Bytes point = predict::GetBuffer(env, args[0], addon.prototype.value);
    const Deadline deadline(Number(env, args[1]));
    const Lock lock(shared.mutex, deadline.end);
    if (!lock) return Undefined(env);
    Engine& engine = Loaded();
    Reader reader(point.data, point.size);
    std::vector<uint8_t> output;
    addon.interval.Reset();
    // False while the point stays inside the kept steps and the engine is not needed.
    bool live = false;
    for (;;) {
      if (deadline.Passed()) return Undefined(env);
      Step step;
      if (!live) {
        const size_t i = output.size();
        if (i < shared.kept) step = shared.steps[i];
        const uint32_t target = i < shared.kept ? reader.Target(step.total) : 0;
        if (i >= shared.kept || target < step.start || target >= step.end) {
          engine.Reset();
          for (const uint8_t byte : output) {
            if (deadline.Passed()) return Undefined(env);
            engine.Predict();
            engine.Update(byte);
          }
          live = true;
        }
      }
      if (live) {
        const uint32_t total = engine.Predict();
        const uint32_t target = reader.Target(total);
        if (target == total) throw Error{"Invalid mixed point"};
        const uint32_t* const next = std::upper_bound(engine.cdf, engine.cdf + 258, target);
        step = {next[-1], next[0], total, int(next - engine.cdf) - 1};
      }
      reader.Consume(step.start, step.end, step.total);
      addon.interval.Narrow(step.start, step.end, step.total);
      if (step.symbol == kEnd) break;
      if (output.size() == kMaxInput) throw Error{"Mixed output limit"};
      output.push_back(uint8_t(step.symbol));
      if (live) engine.Update(step.symbol);
    }
    napi_value result, text;
    Check(napi_create_array_with_length(env, 2, &result));
    Check(napi_create_buffer_copy(env, output.size(), output.data(), nullptr, &text));
    Check(napi_set_element(env, result, 0, text));
    Check(napi_set_element(env, result, 1, IntervalBuffer(env, addon.interval)));
    return result;
  });
}

// Drops the last URL. If another thread holds the engine, it does this itself.
napi_value Forget(napi_env env, napi_callback_info) {
  return Guard(env, [&]() {
    const Lock lock(shared.mutex, std::try_to_lock);
    if (lock && shared.engine) {
      shared.engine->Reset();
      shared.steps.fill({});
      shared.kept = 0;
    }
    return Undefined(env);
  });
}

napi_value Init(napi_env env, napi_value exports) {
  return Guard(env, [&]() {
    auto addon = std::make_unique<Addon>(env);
    napi_value global, buffer, prototype;
    Check(napi_get_global(env, &global));
    Check(napi_get_named_property(env, global, "Buffer", &buffer));
    Check(napi_get_named_property(env, buffer, "prototype", &prototype));
    Check(napi_create_reference(env, prototype, 1, &addon->prototype.value));
    Check(napi_add_env_cleanup_hook(
        env, [](void* data) { delete static_cast<Addon*>(data); }, addon.get()));
    Addon* data = addon.release();
    const napi_property_descriptor properties[] = {
        {"isLoaded", nullptr, IsLoaded, nullptr, nullptr, nullptr, napi_default, data},
        {"load", nullptr, Load, nullptr, nullptr, nullptr, napi_default, data},
        {"encode", nullptr, Encode, nullptr, nullptr, nullptr, napi_default, data},
        {"decode", nullptr, Decode, nullptr, nullptr, nullptr, napi_default, data},
        {"forget", nullptr, Forget, nullptr, nullptr, nullptr, napi_default, data},
    };
    Check(napi_define_properties(env, exports, 5, properties));
    return exports;
  });
}

}  // namespace
}  // namespace pi::mixed2

NAPI_MODULE(NODE_GYP_MODULE_NAME, pi::mixed2::Init)

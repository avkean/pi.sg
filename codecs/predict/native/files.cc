#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <memory>
#include <string>

#include "common.h"

namespace pi::predict {
namespace {

struct Mapping {
  void* data;
  size_t size;
  ~Mapping() { munmap(data, size); }
};

struct File {
  int descriptor;
  ~File() {
    if (descriptor >= 0) close(descriptor);
  }
};

// Returns a read-only Buffer over the file. Threads that map the same file
// share its pages, and the kernel can drop them and read them again.
napi_value Map(napi_env env, napi_callback_info info) {
  return Guard(env, [&]() {
    size_t argc = 1;
    napi_value path;
    Check(napi_get_cb_info(env, info, &argc, &path, nullptr, nullptr));
    if (argc != 1) throw Error{"Wrong number of arguments", true};
    size_t length;
    Check(napi_get_value_string_utf8(env, path, nullptr, 0, &length));
    std::string name(length + 1, '\0');
    Check(napi_get_value_string_utf8(env, path, name.data(), name.size(), &length));

    const File file{open(name.c_str(), O_RDONLY | O_CLOEXEC)};
    struct stat status;
    if (file.descriptor < 0 || fstat(file.descriptor, &status) || status.st_size <= 0) {
      throw Error{"Model file is missing or empty"};
    }
    const size_t size = size_t(status.st_size);
    void* const data = mmap(nullptr, size, PROT_READ, MAP_SHARED, file.descriptor, 0);
    if (data == MAP_FAILED) throw Error{"Could not map model file"};
    auto mapping = std::unique_ptr<Mapping>(new Mapping{data, size});
    napi_value buffer;
    Check(napi_create_external_buffer(
        env, size, data,
        [](napi_env, void*, void* hint) { delete static_cast<Mapping*>(hint); },
        mapping.get(), &buffer));
    mapping.release();
    return buffer;
  });
}

napi_value Init(napi_env env, napi_value exports) {
  const napi_property_descriptor property = {"map",   nullptr, Map, nullptr, nullptr,
                                             nullptr, napi_default, nullptr};
  napi_define_properties(env, exports, 1, &property);
  return exports;
}

}  // namespace
}  // namespace pi::predict

NAPI_MODULE(NODE_GYP_MODULE_NAME, pi::predict::Init)

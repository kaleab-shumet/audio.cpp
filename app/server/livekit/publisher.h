#pragma once
// Optional server adapter. The model pipeline and ordinary HTTP formats are unchanged.
#include "engine/framework/io/json.h"
#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>
namespace minitts::server::avatar {
struct Artifact {
    const std::vector<std::byte> &pixels;
    const std::unordered_map<std::string, std::string> &meta;
};
using Emit = std::function<void(const Artifact &)>;
// Inference runs on a separate thread. Emit blocks on a bounded queue and throws
// on cancellation; the callback must unwind without unloading the resident model.
using Generate = std::function<void(const std::string &, const std::filesystem::path &,
                                    const std::filesystem::path &, const Emit &)>;
class Controller {
  public:
    Controller(std::filesystem::path media_root, Generate generate);
    ~Controller();
    Controller(const Controller &) = delete;
    Controller &operator=(const Controller &) = delete;
    std::string command(const engine::io::json::Value &request);

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace minitts::server::avatar

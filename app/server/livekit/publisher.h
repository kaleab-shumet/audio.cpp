#pragma once
// Optional server adapter. The model pipeline and ordinary HTTP formats are unchanged.
#include "engine/framework/io/json.h"
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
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
using ObserveTiming = std::function<void(const std::string &, double)>;
using Generate =
    std::function<void(const std::string &, const std::filesystem::path &,
                       const std::filesystem::path &, const Emit &, const ObserveTiming &)>;
using ReadAudio = std::function<bool(int64_t, std::vector<float> &)>;
using GenerateStreaming =
    std::function<void(const std::string &, const std::filesystem::path &, const ReadAudio &,
                       const Emit &, const ObserveTiming &)>;
class Controller {
  public:
    Controller(std::filesystem::path media_root, Generate generate,
               GenerateStreaming streaming = {});
    ~Controller();
    Controller(const Controller &) = delete;
    Controller &operator=(const Controller &) = delete;
    std::string command(const engine::io::json::Value &request);
    // Returns false only when the complete packet was rejected for backpressure.
    bool ingest(const std::string &sid, int generation, size_t sequence, size_t offset,
                std::string_view bytes, size_t response = 0);

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace minitts::server::avatar

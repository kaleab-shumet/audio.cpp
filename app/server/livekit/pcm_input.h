#pragma once
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace minitts::server::avatar {
// One generation, shared by ingress, inference and playback. Retain each sample
// until BOTH readers have consumed it. Never retain an entire utterance.
class PcmInput {
  public:
    static constexpr size_t capacity = 64000, packet_limit = 3200, total_limit = 960000;
    struct State {
        size_t accepted, read, played, sequence, retained, peak;
        bool ended;
    };
    explicit PcmInput(bool continuous = false) : continuous_(continuous) {}
    bool push(size_t sequence, size_t offset, std::string_view bytes) {
        std::lock_guard<std::mutex> lock(mutex_);
        check();
        if (ended_ || sequence != sequence_ || offset != accepted_ || bytes.empty() ||
            bytes.size() % 2 || bytes.size() > packet_limit * 2 ||
            accepted_ > counter_limit - bytes.size() / 2 || sequence_ >= counter_limit ||
            (!continuous_ && accepted_ + bytes.size() / 2 > total_limit))
            throw std::runtime_error("Invalid PCM packet sequence, offset or length");
        if (samples_.size() + bytes.size() / 2 > capacity)
            return false;
        for (size_t i = 0; i < bytes.size(); i += 2) {
            uint16_t bits = uint8_t(bytes[i]) | (uint16_t(uint8_t(bytes[i + 1])) << 8);
            samples_.push_back(bits < 32768 ? int16_t(bits) : int16_t(int(bits) - 65536));
        }
        accepted_ += bytes.size() / 2;
        ++sequence_;
        peak_ = std::max(peak_, samples_.size());
        activity_ = std::chrono::steady_clock::now();
        changed_.notify_all();
        return true;
    }
    void finish(size_t sequence, size_t offset) {
        std::lock_guard<std::mutex> lock(mutex_);
        check();
        if (ended_ || !accepted_ || sequence != sequence_ || offset != accepted_)
            throw std::runtime_error("Invalid PCM end of stream");
        ended_ = true;
        changed_.notify_all();
    }
    bool read(int64_t maximum, std::vector<float> &output) {
        if (maximum <= 0 || size_t(maximum) > capacity)
            throw std::runtime_error("Invalid inference audio block");
        std::unique_lock<std::mutex> lock(mutex_);
        auto waiting_since = std::chrono::steady_clock::now();
        while (!cancelled_ && !ended_ && accepted_ - read_ < size_t(maximum)) {
            auto deadline = std::max(activity_, waiting_since) + std::chrono::seconds(30);
            if (changed_.wait_until(lock, deadline) == std::cv_status::timeout &&
                std::chrono::steady_clock::now() >=
                    std::max(activity_, waiting_since) + std::chrono::seconds(30))
                throw std::runtime_error("PCM input starvation timeout");
        }
        check();
        size_t n = std::min(size_t(maximum), accepted_ - read_);
        output.resize(n);
        for (size_t i = 0; i < n; ++i)
            output[i] = samples_[read_ - base_ + i] / 32768.f;
        read_ += n;
        prune();
        return !(ended_ && read_ == accepted_);
    }
    std::vector<int16_t> audio(size_t offset, size_t maximum) {
        std::lock_guard<std::mutex> lock(mutex_);
        check();
        if (offset != played_ || offset > read_)
            throw std::runtime_error("Invalid playback audio offset");
        size_t n = std::min(maximum, read_ - offset);
        return {samples_.begin() + (offset - base_), samples_.begin() + (offset - base_ + n)};
    }
    void played(size_t offset) {
        std::lock_guard<std::mutex> lock(mutex_);
        check();
        if (offset < played_ || offset > read_)
            throw std::runtime_error("Invalid played sample count");
        played_ = offset;
        prune();
    }
    State state() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return {accepted_, read_, played_, sequence_, samples_.size(), peak_, ended_};
    }
    void cancel() {
        std::lock_guard<std::mutex> lock(mutex_);
        cancelled_ = true;
        samples_.clear();
        changed_.notify_all();
    }

  private:
    void check() const {
        if (cancelled_)
            throw std::runtime_error("PCM generation cancelled");
    }
    void prune() {
        size_t until = std::min(read_, played_);
        while (base_ < until) {
            samples_.pop_front();
            ++base_;
        }
    }
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    std::deque<int16_t> samples_;
    size_t accepted_ = 0, read_ = 0, played_ = 0, base_ = 0, sequence_ = 0, peak_ = 0;
    // Exact JSON counters, even for long-lived sessions. Retention stays at 4 s.
    static constexpr size_t counter_limit = 9007199254740991ULL;
    const bool continuous_;
    bool ended_ = false, cancelled_ = false;
    std::chrono::steady_clock::time_point activity_ = std::chrono::steady_clock::now();
};
} // namespace minitts::server::avatar

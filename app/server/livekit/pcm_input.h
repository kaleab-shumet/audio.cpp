#pragma once
#include <algorithm>
#include <array>
#include <cmath>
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
    static constexpr size_t block_samples = 15360, idle_ahead = 2 * block_samples;
    // One extra packet lets atomic ingress cross a block boundary without
    // deadlocking a partial block against its own backpressure limit.
    static constexpr size_t speech_capacity = block_samples + packet_limit;
    struct State {
        size_t accepted, read, played, sequence, retained, peak;
        bool ended;
    };
    struct IdleState {
        size_t speech_accepted, silence, queued_speech, response, received, consumed, dropped;
        size_t first, end, underflow_blocks;
        bool started, sealed, cancelled, drained;
    };
    struct ContinuityState {
        size_t partial_blocks, padding_samples, response_padding_samples, response_gap_samples, gather_count;
        double gather_total_ms, gather_max_ms, reserve_ms, ingress_gap_max_ms;
        unsigned gather_limit_ms;
        bool gathering;
    };
    explicit PcmInput(bool continuous = false, bool native_idle = false, unsigned gather_ms = 100)
        : continuous_(continuous), native_idle_(native_idle), gather_limit_ms_(gather_ms) {
        if (gather_ms > 200) throw std::runtime_error("Speech gather limit must be at most 200 ms");
        if (native_idle && !continuous) throw std::runtime_error("Native idle requires continuous mode");
    }
    bool push(size_t sequence, size_t offset, std::string_view bytes, size_t response = 0) {
        std::lock_guard<std::mutex> lock(mutex_);
        check();
        if (native_idle_)
            return push_speech(sequence, offset, bytes, response);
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
        if (native_idle_ || ended_ || !accepted_ || sequence != sequence_ || offset != accepted_)
            throw std::runtime_error("Invalid PCM end of stream");
        ended_ = true;
        changed_.notify_all();
    }
    bool read(int64_t maximum, std::vector<float> &output) {
        if (maximum <= 0 || size_t(maximum) > capacity)
            throw std::runtime_error("Invalid inference audio block");
        std::unique_lock<std::mutex> lock(mutex_);
        if (native_idle_)
            return read_idle(size_t(maximum), output, lock);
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
        changed_.notify_all();
    }
    State state() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return {accepted_, read_, played_, sequence_, samples_.size() + speech_.size(), peak_, ended_};
    }
    void cancel() {
        std::lock_guard<std::mutex> lock(mutex_);
        cancelled_ = true;
        samples_.clear();
        speech_.clear();
        changed_.notify_all();
    }

    void begin_response(size_t response, size_t playout) {
        std::lock_guard<std::mutex> lock(mutex_);
        check();
        if (!native_idle_ || !response || response > 65535 || response <= response_ ||
            !response_sealed_ || !speech_.empty() || playout < response_end_)
            throw std::runtime_error("Previous speech is not drained or response is stale");
        response_ = response;
        response_received_ = response_consumed_ = response_dropped_ = 0;
        response_first_ = response_end_ = response_padding_ = 0;
        ingress_gap_max_ms_ = 0;
        last_ingress_ = {};
        response_started_ = response_cancelled_ = response_sealed_ = false;
    }
    void finish_response(size_t response, size_t sequence, size_t offset) {
        std::lock_guard<std::mutex> lock(mutex_);
        check();
        check_response(response);
        if (response_sealed_ || sequence != sequence_ || offset != speech_accepted_)
            throw std::runtime_error("Speech completion counters do not match");
        response_sealed_ = true;
        changed_.notify_all();
    }
    void cancel_response(size_t response) {
        std::lock_guard<std::mutex> lock(mutex_);
        check();
        check_response(response);
        response_dropped_ += speech_.size();
        speech_.clear();
        response_cancelled_ = response_sealed_ = true;
        changed_.notify_all();
    }
    IdleState idle_state() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return {speech_accepted_, silence_, speech_.size(), response_, response_received_,
                response_consumed_, response_dropped_, response_first_, response_end_,
                underflow_blocks_, response_started_, response_sealed_, response_cancelled_,
                response_sealed_ && speech_.empty()};
    }

    void note_inference_ms(double elapsed) {
        if (!std::isfinite(elapsed) || elapsed <= 0) return;
        std::lock_guard<std::mutex> lock(mutex_);
        inference_recent_[inference_index_++ % inference_recent_.size()] = elapsed;
    }
    ContinuityState continuity_state() const {
        std::lock_guard<std::mutex> lock(mutex_);
        size_t gap = response_started_ ? response_end_ - response_first_ - response_consumed_ : 0;
        return {partial_blocks_, padding_samples_, response_padding_, gap, gather_count_,
                gather_total_ms_, gather_max_ms_, reserve_ms(), ingress_gap_max_ms_, gather_limit_ms_, gathering_};
    }

  private:
    void check_response(size_t response) const {
        if (!native_idle_ || !response || response != response_)
            throw std::runtime_error("Stale speech response");
    }
    bool push_speech(size_t sequence, size_t offset, std::string_view bytes, size_t response) {
        check_response(response);
        if (response_sealed_ || sequence != sequence_ || offset != speech_accepted_ ||
            bytes.empty() || bytes.size() % 2 || bytes.size() > packet_limit * 2 ||
            speech_accepted_ > counter_limit - bytes.size()/2 || sequence_ >= counter_limit ||
            response_received_ + bytes.size()/2 > total_limit)
            throw std::runtime_error("Invalid speech packet sequence, offset or length");
        size_t n = bytes.size()/2;
        if (speech_.size() + n > speech_capacity || samples_.size() + speech_.size() + n > capacity)
            return false;
        for (size_t i = 0; i < bytes.size(); i += 2) {
            uint16_t bits = uint8_t(bytes[i]) | (uint16_t(uint8_t(bytes[i+1])) << 8);
            speech_.push_back(bits < 32768 ? int16_t(bits) : int16_t(int(bits)-65536));
        }
        auto now = std::chrono::steady_clock::now();
        if (last_ingress_ != std::chrono::steady_clock::time_point{})
            ingress_gap_max_ms_ = std::max(ingress_gap_max_ms_,
                std::chrono::duration<double, std::milli>(now-last_ingress_).count());
        last_ingress_ = now;
        speech_accepted_ += n;
        response_received_ += n;
        ++sequence_;
        peak_ = std::max(peak_, samples_.size() + speech_.size());
        changed_.notify_all();
        return true;
    }
    double reserve_ms() const {
        // Recent chunk wall time includes inference/feature work, not downstream
        // publication backpressure. Keep a floor plus margin for other overhead.
        return std::max(800., *std::max_element(inference_recent_.begin(), inference_recent_.end()) + 80.);
    }
    bool read_idle(size_t n, std::vector<float> &output, std::unique_lock<std::mutex> &lock) {
        if (n > block_samples || accepted_ > counter_limit-n)
            throw std::runtime_error("Invalid native idle block or counter exhausted");
        changed_.wait(lock, [&] { return cancelled_ || accepted_ - played_ + n <= idle_ahead; });
        check();
        // Once speaking, briefly gather a short block only when already queued
        // media leaves room for conservative inference time. No Python clock.
        if (response_started_ && !response_sealed_ && speech_.size() < n) {
            double headroom_ms = double(accepted_ - played_) / 16.;
            double budget = std::min(double(gather_limit_ms_), std::max(0., headroom_ms-reserve_ms()));
            if (budget > 0) {
                auto begin = std::chrono::steady_clock::now();
                auto deadline = begin + std::chrono::duration<double, std::milli>(budget);
                size_t response = response_;
                gathering_ = true;
                changed_.wait_until(lock, deadline, [&] {
                    return cancelled_ || response_ != response || response_sealed_ || speech_.size() >= n;
                });
                double elapsed = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now()-begin).count();
                gathering_ = false;
                ++gather_count_;
                gather_total_ms_ += elapsed;
                gather_max_ms_ = std::max(gather_max_ms_, elapsed);
                check();
            }
        }
        // Retain full-block startup, but never replace available ongoing speech
        // with a whole silent block. Pad only samples that genuinely are missing.
        bool ready = speech_.size() >= n || response_sealed_ || response_started_;
        size_t take = ready ? std::min(n, speech_.size()) : 0;
        if (take && take < n) ++partial_blocks_;
        if (take < n && response_started_ && !response_sealed_) {
            ++underflow_blocks_;
            padding_samples_ += n-take;
            response_padding_ += n-take;
        }
        if (take) {
            if (!response_started_) response_first_ = accepted_;
            response_started_ = true;
            response_end_ = accepted_ + take;
        }
        output.resize(n);
        for (size_t i = 0; i < n; ++i) {
            int16_t sample = 0;
            if (i < take) { sample = speech_.front(); speech_.pop_front(); }
            samples_.push_back(sample);
            output[i] = sample / 32768.f;
        }
        response_consumed_ += take;
        silence_ += n-take;
        accepted_ += n;
        read_ += n;
        peak_ = std::max(peak_, samples_.size() + speech_.size());
        return true;
    }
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
    const bool continuous_, native_idle_;
    std::deque<int16_t> speech_;
    size_t speech_accepted_ = 0, silence_ = 0, response_ = 0;
    size_t response_received_ = 0, response_consumed_ = 0, response_dropped_ = 0;
    size_t response_first_ = 0, response_end_ = 0, underflow_blocks_ = 0;
    bool response_started_ = false, response_sealed_ = true, response_cancelled_ = false;
    bool ended_ = false, cancelled_ = false;
    const unsigned gather_limit_ms_;
    bool gathering_ = false;
    std::array<double,16> inference_recent_{};
    size_t inference_index_ = 0, partial_blocks_ = 0, padding_samples_ = 0, response_padding_ = 0, gather_count_ = 0;
    double gather_total_ms_ = 0, gather_max_ms_ = 0, ingress_gap_max_ms_ = 0;
    std::chrono::steady_clock::time_point last_ingress_{};
    std::chrono::steady_clock::time_point activity_ = std::chrono::steady_clock::now();
};
} // namespace minitts::server::avatar

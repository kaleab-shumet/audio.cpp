#include "publisher.h"
#include "engine/framework/audio/wav_reader.h"
#include "engine/framework/io/sha256.h"
#include "pcm_input.h"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <iomanip>
#include <livekit/livekit.h>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <thread>
namespace minitts::server::avatar {
namespace {
using Clock = std::chrono::steady_clock;
using J = engine::io::json::Value;
J number(double v) { return J::make_number(v); }
J text(std::string v) { return J::make_string(std::move(v)); }
J boolean(bool v) { return J::make_bool(v); }
J object(J::Object v) { return J::make_object(std::move(v)); }
void require(bool value, const char *message) {
    if (!value)
        throw std::runtime_error(message);
}
std::string hash(const std::string &value) {
    engine::io::Sha256 digest;
    digest.update(value);
    return digest.hex();
}
struct Cancelled {};
struct Frame {
    std::vector<uint8_t> rgb;
    int width, height;
    size_t index;
};
struct Config {
    std::string sid, url, token, model;
    std::filesystem::path portrait, wav;
    int generation = 1, buffer_ms = 0, source = 0, gather_ms = 100;
    bool tags = false, early = true, streaming = false, continuous = false, native_idle = false;
};
std::filesystem::path asset(const J &body, const char *key, const std::filesystem::path &root,
                            size_t limit) {
    auto path = std::filesystem::canonical(engine::io::json::require_string(body, key));
    auto relative = path.lexically_relative(root);
    require(!relative.empty() && !relative.is_absolute() && *relative.begin() != "..",
            "Asset outside private media root");
    require(std::filesystem::is_regular_file(path) && std::filesystem::file_size(path) <= limit,
            "Invalid asset size");
    return path;
}
Config parse(const J &body, const std::filesystem::path &root) {
    Config c;
    c.sid = engine::io::json::require_string(body, "session_id");
    c.url = engine::io::json::require_string(body, "livekit_url");
    c.token = engine::io::json::require_string(body, "token");
    c.model = engine::io::json::require_string(body, "model");
    c.portrait = asset(body, "portrait", root, 8 * 1024 * 1024);
    auto mode = engine::io::json::optional_string(body, "input_mode", "wav");
    require(mode == "wav" || mode == "pcm", "Invalid input mode");
    c.streaming = mode == "pcm";
    c.continuous = engine::io::json::optional_bool(body, "continuous", false);
    require(!c.continuous || c.streaming, "Continuous mode requires PCM input");
    c.native_idle = engine::io::json::optional_bool(body, "native_idle", false);
    c.gather_ms = engine::io::json::optional_i32(body, "speech_gather_ms", 100);
    require(c.gather_ms >= 0 && c.gather_ms <= 200, "Invalid speech gather limit");
    require(!c.native_idle || c.continuous, "Native idle requires continuous PCM");
    if (c.streaming) {
        require(engine::io::json::require_i32(body, "sample_rate") == 16000 &&
                    engine::io::json::require_i32(body, "channels") == 1 &&
                    engine::io::json::require_string(body, "sample_format") == "s16le",
                "Expected mono 16k PCM16 little endian");
        require(body.find("wav") == nullptr, "PCM mode must not receive a WAV path");
    } else
        c.wav = asset(body, "wav", root, 2 * 1024 * 1024);
    c.generation = engine::io::json::optional_i32(body, "generation", 1);
    c.buffer_ms = engine::io::json::optional_i32(body, "initial_buffer_ms", 0);
    c.tags = engine::io::json::optional_bool(body, "diagnostic_video_tags", false);
    c.source = engine::io::json::optional_i32(body, "tag_source", 0);
    c.early = engine::io::json::optional_bool(body, "early_tracks", true);
    require(c.url.rfind("ws://127.0.0.1:", 0) == 0, "LiveKit URL must use private localhost");
    require(!c.token.empty() && c.token.size() <= 8192, "Invalid room token");
    require(c.generation > 0 && c.generation <= 65535 && c.source >= 0 && c.source <= 65535 &&
                c.buffer_ms >= 0 && c.buffer_ms <= 1000,
            "Invalid playback settings");
    return c;
}
void stamp(Frame &frame, int source, int generation) {
    require(frame.width >= 96 && frame.height >= 32, "Frame too small for tags");
    uint8_t values[] = {
        0xd5, uint8_t(source >> 8), uint8_t(source), uint8_t(generation >> 8), uint8_t(generation),
        0};
    values[5] = 0xa7;
    for (int i = 0; i < 5; ++i)
        values[5] ^= values[i];
    for (int bit = 0; bit < 48; ++bit) {
        auto color = (values[bit / 8] & (1 << (7 - bit % 8))) ? 240 : 20;
        for (int y = 0; y < 8; ++y)
            for (int x = 0; x < 8; ++x) {
                auto at = ((bit / 12 * 8 + y) * frame.width + bit % 12 * 8 + x) * 3;
                std::fill_n(frame.rgb.begin() + at, 3, color);
            }
    }
}
struct Rtc {
    std::unique_ptr<livekit::Room> room;
    std::shared_ptr<livekit::AudioSource> audio;
    std::shared_ptr<livekit::VideoSource> video;
    std::shared_ptr<livekit::LocalAudioTrack> at;
    std::shared_ptr<livekit::LocalVideoTrack> vt;
    int width = 0, height = 0;
    J::Object fingerprints;
    void connect(const Config &c) {
        static std::once_flag initialized;
        std::call_once(initialized, [] {
            require(livekit::initialize(livekit::LogLevel::Warn),
                    "LiveKit SDK initialization failed");
        });
        room = std::make_unique<livekit::Room>();
        livekit::RoomOptions options;
        options.connect_timeout = std::chrono::seconds(10);
        options.join_retries = 0;
        require(room->connect(c.url, c.token, options), "LiveKit connection failed");
        auto lp = room->localParticipant().lock();
        require(bool(lp), "No local participant");
        audio = std::make_shared<livekit::AudioSource>(16000, 1, 80);
        at = lp->publishAudioTrack("avatar-audio", audio, livekit::TrackSource::SOURCE_MICROPHONE);
        auto info = room->roomInfo();
        if (info.sid)
            fingerprints["room_sid_sha256"] = text(hash(*info.sid));
        fingerprints["room_name_sha256"] = text(hash(info.name));
        fingerprints["audio_track_sid_sha256"] = text(hash(at->sid()));
    }
    void prepare(int w, int h) {
        if (video) {
            require(width == w && height == h, "Video dimensions changed");
            return;
        }
        require(room->connectionState() == livekit::ConnectionState::Connected,
                "LiveKit disconnected");
        width = w;
        height = h;
        video = std::make_shared<livekit::VideoSource>(w, h);
        vt = livekit::LocalVideoTrack::createLocalVideoTrack("avatar-video", video);
        livekit::TrackPublishOptions options;
        options.source = livekit::TrackSource::SOURCE_CAMERA;
        options.simulcast = false;
        options.video_encoding = livekit::VideoEncodingOptions{1500000, 25.};
        room->localParticipant().lock()->publishTrack(vt, options);
        fingerprints["video_track_sid_sha256"] = text(hash(vt->sid()));
    }
    void capture(Frame frame, Clock::time_point deadline, const Config &c) {
        prepare(frame.width, frame.height);
        require(room->connectionState() == livekit::ConnectionState::Connected,
                "LiveKit disconnected");
        if (c.tags)
            stamp(frame, c.source, c.generation);
        livekit::VideoFrame pixels(frame.width, frame.height, livekit::VideoBufferType::RGB24,
                                   std::move(frame.rgb));
        video->captureFrame(pixels, std::chrono::duration_cast<std::chrono::microseconds>(
                                        deadline.time_since_epoch())
                                        .count());
    }
    void reset(const Config &c) {
        if (audio)
            audio->clearQueue();
        if (video) {
            Config idle = c;
            idle.generation = 0;
            capture(Frame{std::vector<uint8_t>(size_t(width) * height * 3), width, height, 0},
                    Clock::now(), idle);
        }
    }
    ~Rtc() {
        if (audio)
            audio->clearQueue();
        if (room)
            room->disconnect();
    }
};
} // namespace
struct Controller::Impl {
    std::filesystem::path root;
    Generate generate;
    GenerateStreaming streaming;
    std::shared_ptr<PcmInput> input;
    std::mutex commands, mutex;
    std::condition_variable changed;
    std::thread job, reaper;
    std::atomic<bool> stop{false}, shutdown{false};
    bool done = true, producer_done = false;
    std::exception_ptr producer_error;
    std::deque<Frame> queue;
    std::unique_ptr<Rtc> rtc;
    Config config;
    std::string sid, status = "ready", error;
    Clock::time_point origin = Clock::now(), last = Clock::now();
    double first_ms = -1, stalls = 0, producer_seconds = 0, playback_seconds = 0, audio_peak = 0,
           empty_seconds = 0;
    size_t generated = 0, delivered = 0, high = 0, empty_count = 0, audio_playout_samples = 0;
    int64_t first_output_samples = -1;
    bool first_before_eos = false;
    J::Object events, spans, fingerprints;
    J::Array frames, inference_chunks;
    double feature_wall_ms = 0;
    Impl(std::filesystem::path path, Generate fn, GenerateStreaming stream)
        : root(std::filesystem::canonical(path)), generate(std::move(fn)),
          streaming(std::move(stream)) {
        reaper = std::thread([this] {
            std::unique_lock<std::mutex> wait(mutex);
            while (!shutdown) {
                changed.wait_for(wait, std::chrono::seconds(5));
                if (shutdown)
                    break;
                bool expired =
                    (done || config.native_idle) && !sid.empty() && Clock::now() - last > std::chrono::seconds(90);
                wait.unlock();
                if (expired) {
                    std::lock_guard<std::mutex> lock(commands);
                    bool release = false;
                    {
                        std::lock_guard<std::mutex> state(mutex);
                        release = !sid.empty() && (done || config.native_idle) &&
                                  Clock::now() - last > std::chrono::seconds(90);
                        if (release) {
                            stop = true;
                            if (input) input->cancel();
                            changed.notify_all();
                        }
                    }
                    // Never join while holding the publication/state mutex.
                    if (release) {
                        if (job.joinable()) job.join();
                        rtc.reset();
                        std::lock_guard<std::mutex> state(mutex);
                        sid.clear();
                        status = "expired";
                    }
                }
                wait.lock();
            }
        });
    }
    ~Impl() {
        shutdown = true;
        stop = true;
        if (input)
            input->cancel();
        changed.notify_all();
        if (reaper.joinable())
            reaper.join();
        if (job.joinable())
            job.join();
        rtc.reset();
    }
    double ms() const {
        return std::chrono::duration<double, std::milli>(Clock::now() - origin).count();
    }
    void mark(const char *name) { events.emplace(name, number(ms())); }
    void span(const char *name, double elapsed) {
        auto it = spans.find(name);
        double total = elapsed, max = elapsed, count = 1;
        if (it != spans.end()) {
            total += it->second.require("total_ms").as_number();
            max = std::max(max, it->second.require("max_ms").as_number());
            count += it->second.require("count").as_number();
        }
        spans.insert_or_assign(name, object({{"count", number(count)},
                                             {"total_ms", number(total)},
                                             {"max_ms", number(max)}}));
    }
    bool wait_until(Clock::time_point deadline) {
        std::unique_lock<std::mutex> lock(mutex);
        changed.wait_until(lock, deadline, [this] { return stop.load(); });
        return !stop;
    }
    void emit(const Artifact &a) {
        const auto integer = [&](const char *key) {
            const auto &v = a.meta.at(key);
            size_t pos = 0;
            int n = std::stoi(v, &pos);
            require(pos == v.size(), "Invalid artifact metadata");
            return n;
        };
        require(a.meta.at("format") == "rgb24" && integer("fps") == 25, "Expected RGB24 at 25 FPS");
        int w = integer("width"), h = integer("height"), count = integer("frames"),
            chunk = integer("chunk_index");
        require(w == 512 && h == 512 && count > 0 && count <= 64, "Invalid FlashHead dimensions");
        size_t size = size_t(w) * h * 3;
        require(a.pixels.size() == size * count && a.pixels.size() <= 32 * 1024 * 1024,
                "Invalid RGB artifact length");
        std::unique_lock<std::mutex> lock(mutex);
        require(chunk == next_chunk++, "Out-of-order chunk");
        if (first_ms < 0) {
            first_ms = ms() - generation_start_ms;
            mark("first_engine_frame");
            if (input) {
                auto in = input->state();
                first_output_samples = int64_t(in.accepted);
                first_before_eos = !in.ended;
            }
        }
        if (!inference_chunks.empty()) {
            auto values = inference_chunks.back().as_object();
            values["frames"] = number(count);
            inference_chunks.back() = object(std::move(values));
        }
        generated += count;
        for (int i = 0; i < count; ++i) {
            size_t index = next_frame++;
            if (index * 640 >= (input ? input->state().accepted : pcm.size()))
                continue;
            auto started = Clock::now();
            changed.wait(lock, [this] { return stop || queue.size() < 25; });
            span("producer_backpressure",
                 std::chrono::duration<double, std::milli>(Clock::now() - started).count());
            if (stop)
                throw Cancelled{};
            lock.unlock();
            Frame frame{std::vector<uint8_t>(size), w, h, index};
            std::memcpy(frame.rgb.data(), a.pixels.data() + i * size, size);
            lock.lock();
            if (stop)
                throw Cancelled{};
            queue.push_back(std::move(frame));
            high = std::max(high, queue.size());
            changed.notify_all();
        }
    }
    std::vector<int16_t> pcm;
    size_t next_frame = 0;
    int next_chunk = 0;
    double generation_start_ms = 0;
    void observe(const std::string &name, double elapsed) {
        std::lock_guard<std::mutex> lock(mutex);
        if (name == "soulx_flashhead.audio.wall_ms") {
            mark("first_audio_features_ready");
            span("audio_features", elapsed);
            feature_wall_ms = elapsed;
        } else if (name == "soulx_flashhead.chunk.wall_ms") {
            span("inference_chunk", elapsed);
            if (input && config.native_idle) input->note_inference_ms(elapsed);
            if (inference_chunks.size() < 128)
                inference_chunks.push_back(object({{"index", number(inference_chunks.size())},
                                                   {"wall_ms", number(elapsed)},
                                                   {"audio_features_ms", number(feature_wall_ms)},
                                                   {"completed_ms", number(ms())},
                                                   {"frames", J{}}}));
        }
    }
    void run() {
        std::thread producer;
        try {
            if (!config.streaming) {
                auto wav = engine::audio::read_wav_f32(config.wav);
                require(wav.sample_rate == 16000 && wav.channels == 1 && !wav.samples.empty() &&
                            wav.samples.size() <= 960000,
                        "Expected mono 16k WAV up to 60 seconds");
                pcm.clear();
                pcm.reserve(wav.samples.size());
                for (float value : wav.samples) {
                    require(std::isfinite(value), "Invalid audio samples");
                    pcm.push_back(
                        int16_t(std::clamp(std::lround(value * 32768.f), -32768L, 32767L)));
                }
            }
            if (stop)
                throw Cancelled{};
            if (!rtc) {
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    mark("publisher_room_connect_start");
                }
                auto connection = std::make_unique<Rtc>();
                connection->connect(config);
                rtc = std::move(connection);
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    mark("publisher_room_connected");
                    mark("audio_track_published");
                }
            } else {
                std::lock_guard<std::mutex> lock(mutex);
                mark("publisher_room_reused");
            }
            if (stop)
                throw Cancelled{};
            {
                std::lock_guard<std::mutex> lock(mutex);
                generation_start_ms = ms();
                mark("engine_frames_start");
                status = "generating";
            }
            producer = std::thread([this] {
                const auto started = Clock::now();
                try {
                    if (input) {
                        streaming(
                            config.model, config.portrait,
                            [this](int64_t n, std::vector<float> &samples) {
                                bool more = input->read(n, samples);
                                std::lock_guard<std::mutex> lock(mutex);
                                if (!samples.empty()) {
                                    mark("first_inference_audio_read");
                                    if (config.native_idle) {
                                        mark("first_pcm_received");
                                        mark("first_context_ready");
                                    }
                                }
                                return more;
                            },
                            [this](const Artifact &a) { emit(a); },
                            [this](const std::string &name, double elapsed) {
                                observe(name, elapsed);
                            });
                    } else
                        generate(
                            config.model, config.wav, config.portrait,
                            [this](const Artifact &a) { emit(a); },
                            [this](const std::string &name, double elapsed) {
                                observe(name, elapsed);
                            });
                } catch (...) {
                    std::lock_guard<std::mutex> lock(mutex);
                    producer_error = std::current_exception();
                }
                std::lock_guard<std::mutex> lock(mutex);
                producer_seconds = std::chrono::duration<double>(Clock::now() - started).count();
                producer_done = true;
                changed.notify_all();
            });
            if (config.early) {
                rtc->prepare(512, 512);
                std::lock_guard<std::mutex> lock(mutex);
                mark("video_track_published");
                fingerprints = rtc->fingerprints;
            }
            auto playback_start = Clock::now(), deadline = playback_start;
            bool playing = false;
            size_t audio_samples = 0;
            {
                std::unique_lock<std::mutex> lock(mutex);
                size_t target = input ? size_t((config.buffer_ms + 39) / 40)
                                      : std::min(size_t((config.buffer_ms + 39) / 40),
                                                 (pcm.size() + 639) / 640);
                changed.wait(lock, [&] {
                    return stop || producer_done || queue.size() >= std::max(size_t(1), target);
                });
                mark("initial_buffer_ready");
            }
            while (true) {
                Frame frame;
                size_t queued;
                double rebased = 0;
                {
                    std::unique_lock<std::mutex> lock(mutex);
                    auto started = Clock::now();
                    queued = queue.size();
                    if (queue.empty() && !producer_done && playing) {
                        ++empty_count;
                        changed.wait(lock, [&] { return stop || producer_done || !queue.empty(); });
                        empty_seconds +=
                            std::chrono::duration<double>(Clock::now() - started).count();
                    }
                    if (stop)
                        throw Cancelled{};
                    if (producer_error)
                        std::rethrow_exception(producer_error);
                    if (queue.empty())
                        break;
                    frame = std::move(queue.front());
                    queue.pop_front();
                    require(frame.index == delivered, "Frame order mismatch");
                    changed.notify_all();
                }
                if (!playing) {
                    playing = true;
                    playback_start = deadline = Clock::now();
                }
                auto now = Clock::now();
                if (now > deadline) {
                    rebased = std::chrono::duration<double>(now - deadline).count();
                    deadline = now;
                }
                if (!wait_until(deadline))
                    throw Cancelled{};
                const auto captured = Clock::now();
                rtc->capture(std::move(frame), deadline, config);
                const auto capture_end = Clock::now();
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    mark("first_video_published");
                    fingerprints = rtc->fingerprints;
                    span("video_capture",
                         std::chrono::duration<double, std::milli>(capture_end - captured).count());
                }
                double audio_wait = 0;
                for (size_t offset = 0;
                     offset < 640 && audio_samples < (input ? input->state().read : pcm.size());
                     offset += 320) {
                    if (!wait_until(deadline + std::chrono::microseconds(offset * 1000000 / 16000)))
                        throw Cancelled{};
                    auto samples = input
                                       ? input->audio(audio_samples, 320)
                                       : std::vector<int16_t>(
                                             pcm.begin() + audio_samples,
                                             pcm.begin() + audio_samples +
                                                 std::min(size_t(320), pcm.size() - audio_samples));
                    size_t n = samples.size();
                    require(n > 0, "Missing matching PCM audio");
                    livekit::AudioFrame audio(std::move(samples), 16000, 1, int(n));
                    auto begin = Clock::now();
                    rtc->audio->captureFrame(audio, 5000);
                    audio_wait +=
                        std::chrono::duration<double, std::milli>(Clock::now() - begin).count();
                    audio_samples += n;
                    if (input)
                        input->played(audio_samples);
                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        mark("first_audio_published");
                        double queued = rtc->audio->queuedDuration();
                        audio_peak = std::max(audio_peak, queued);
                        size_t pending = size_t(std::ceil(std::max(0., queued) * 16000));
                        audio_playout_samples = std::max(audio_playout_samples,
                            audio_samples - std::min(audio_samples, pending));
                    }
                }
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    stalls += rebased;
                    status = "playing";
                    ++delivered;
                    playback_seconds =
                        std::chrono::duration<double>(Clock::now() - playback_start).count();
                    if (frames.size() < 1600)
                        frames.push_back(object(
                            {{"index", number(delivered - 1)},
                             {"pts", number(double(delivered - 1) / 25.)},
                             {"scheduled_ms",
                              number(std::chrono::duration<double, std::milli>(deadline - origin)
                                         .count())},
                             {"capture_start_ms",
                              number(std::chrono::duration<double, std::milli>(captured - origin)
                                         .count())},
                             {"capture_end_ms",
                              number(std::chrono::duration<double, std::milli>(capture_end - origin)
                                         .count())},
                             {"rebased_stall_ms", number(rebased * 1000)},
                             {"audio_wait_ms", number(audio_wait)},
                             {"queue_before_get", number(queued)},
                             {"queue_after_get", number(queue.size())}}));
                }
                deadline += std::chrono::milliseconds(40);
            }
            require(input ? (input->state().ended && audio_samples == input->state().accepted)
                          : audio_samples == pcm.size(),
                    "Engine ended before complete audio");
            if (producer.joinable())
                producer.join();
            auto drain = Clock::now() + std::chrono::seconds(2);
            while (rtc->audio->queuedDuration() > 0 && Clock::now() < drain) {
                if (!wait_until(Clock::now() + std::chrono::milliseconds(10)))
                    throw Cancelled{};
            }
            require(rtc->audio->queuedDuration() <= .001, "Audio drain timed out");
            {
                std::lock_guard<std::mutex> lock(mutex);
                playback_seconds =
                    std::chrono::duration<double>(Clock::now() - playback_start).count();
                status = "completed";
            }
        } catch (const Cancelled &) {
            std::lock_guard<std::mutex> lock(mutex);
            status = "cancelled";
        } catch (const std::exception &) {
            std::lock_guard<std::mutex> lock(mutex);
            status = stop ? "cancelled" : "failed";
            if (!stop)
                error = "Native publication or inference failed; check model, room connection and "
                        "assets";
        } catch (...) {
            std::lock_guard<std::mutex> lock(mutex);
            status = stop ? "cancelled" : "failed";
            if (!stop)
                error = "Native publication failed";
        }
        stop = true;
        if (input)
            input->cancel();
        changed.notify_all();
        if (producer.joinable())
            producer.join();
        try {
            if (rtc) {
                if (status == "cancelled")
                    rtc->reset(config);
                else if (status == "failed")
                    rtc.reset();
            }
        } catch (...) {
            rtc.reset();
            std::lock_guard<std::mutex> lock(mutex);
            status = "failed";
            error = "Native media reset failed; release session";
        }
        {
            std::lock_guard<std::mutex> lock(mutex);
            queue.clear();
            done = true;
            last = Clock::now();
            mark("playback_finished");
            changed.notify_all();
        }
    }
    J snapshot(bool detailed) {
        std::lock_guard<std::mutex> lock(mutex);
        J::Object profile{
            {"events_ms", object(events)},
            {"spans", object(spans)},
            {"flags", object({{"native_cpp_publisher", boolean(true)}})},
            {"raw_gpu_generation_fps", J{}},
            {"inference_chunk_wall_fps",
             spans.count("inference_chunk")
                 ? number(generated * 1000 /
                          std::max(.000001,
                                   spans.at("inference_chunk").require("total_ms").as_number()))
                 : J{}},
            {"browser_av_sync_ms", J{}}};
        if (input) {
            auto in = input->state();
            profile["pcm"] =
                object({{"accepted_samples", number(in.accepted)},
                        {"inference_samples", number(in.read)},
                        {"published_samples", number(in.played)},
                        {"audio_playout_samples", number(audio_playout_samples)},
                        {"continuous", boolean(config.continuous)},
                        {"next_sequence", number(in.sequence)},
                        {"retained_samples", number(in.retained)},
                        {"peak_retained_samples", number(in.peak)},
                        {"capacity_samples", number(PcmInput::capacity)},
                        {"eos", boolean(in.ended)},
                        {"context_samples", number(15360)},
                        {"accepted_samples_at_first_frame",
                         first_output_samples < 0 ? J{} : number(first_output_samples)},
                        {"first_frame_before_eos",
                         first_output_samples < 0 ? J{} : boolean(first_before_eos)},
                        {"credits_samples", number(PcmInput::capacity - in.retained)},
                        {"eos_flush_ms", in.ended && done && status == "completed" &&
                                                 events.count("end_audio_received") &&
                                                 events.count("playback_finished")
                                             ? number(events.at("playback_finished").as_number() -
                                                      events.at("end_audio_received").as_number())
                                             : J{}}});
            if (config.native_idle) {
                auto idle = input->idle_state();
                auto values = profile.at("pcm").as_object();
                values["native_idle"] = boolean(true);
                values["speech_accepted_samples"] = number(idle.speech_accepted);
                values["silence_samples"] = number(idle.silence);
                values["speech_queue_samples"] = number(idle.queued_speech);
                values["speech_credits_samples"] = number(std::min(PcmInput::speech_capacity-idle.queued_speech,
                                                          PcmInput::capacity-in.retained));
                values["input_ahead_limit_samples"] = number(PcmInput::idle_ahead);
                values["response"] = number(idle.response);
                values["response_received_samples"] = number(idle.received);
                values["response_consumed_samples"] = number(idle.consumed);
                values["response_dropped_samples"] = number(idle.dropped);
                values["response_start_sample"] = idle.started ? number(idle.first) : J{};
                values["response_end_sample"] = idle.drained ? number(idle.end) : J{};
                values["response_sealed"] = boolean(idle.sealed);
                values["response_cancelled"] = boolean(idle.cancelled);
                values["response_drained"] = boolean(idle.drained);
                values["speech_underflow_blocks"] = number(idle.underflow_blocks);
                auto continuity = input->continuity_state();
                values["speech_partial_blocks"] = number(continuity.partial_blocks);
                values["speech_padding_samples"] = number(continuity.padding_samples);
                values["response_padding_samples"] = number(continuity.response_padding_samples);
                values["response_inserted_silence_samples"] = number(continuity.response_gap_samples);
                values["speech_gather_count"] = number(continuity.gather_count);
                values["speech_gather_total_ms"] = number(continuity.gather_total_ms);
                values["speech_gather_max_ms"] = number(continuity.gather_max_ms);
                values["speech_gather_limit_ms"] = number(continuity.gather_limit_ms);
                values["speech_gather_active"] = boolean(continuity.gathering);
                values["speech_inference_reserve_ms"] = number(continuity.reserve_ms);
                values["response_ingress_gap_max_ms"] = number(continuity.ingress_gap_max_ms);
                profile["pcm"] = object(std::move(values));
            }
        }
        if (detailed) {
            profile["frames"] = J::make_array(frames);
            profile["inference_chunks"] = J::make_array(inference_chunks);
        }
        return object(
            {{"status", text(status)},
             {"generation", number(config.generation)},
             {"idle", boolean(done)},
             {"cleanup_complete", boolean(done)},
             {"error", error.empty() ? J{} : text(error)},
             {"video_tag", config.tags ? object({{"source", number(config.source)},
                                                 {"generation", number(config.generation)},
                                                 {"width", number(512)},
                                                 {"height", number(512)}})
                                       : J{}},
             {"transport", object(fingerprints)},
             {"model_loading_ms", J{}},
             {"time_to_first_generated_frame_ms", first_ms < 0 ? J{} : number(first_ms)},
             {"server_ttft_ms", J{}},
             {"generation_fps",
              generated > 0
                  ? number(generated /
                           (producer_seconds > 0
                                ? producer_seconds
                                : std::max(.000001, (ms() - generation_start_ms) / 1000.)))
                  : J{}},
             {"delivered_fps", playback_seconds > 0 ? number(delivered / playback_seconds) : J{}},
             {"generated_frames", number(generated)},
             {"delivered_frames", number(delivered)},
             {"video_buffer_seconds", number(queue.size() * .04)},
             {"audio_buffer_seconds", J{}},
             {"audio_queue_peak_seconds", number(audio_peak)},
             {"av_drift_ms", J{}},
             {"stall_seconds", number(stalls)},
             {"initial_buffer_ms", number(config.buffer_ms)},
             {"queue_high_water_frames", number(high)},
             {"queue_starvation_count", number(empty_count)},
             {"queue_starvation_seconds", number(empty_seconds)},
             {"profile", object(std::move(profile))},
             {"resources", J::make_array({})}});
    }
    std::string command(const J &body) {
        std::lock_guard<std::mutex> control(commands);
        const auto op = engine::io::json::require_string(body, "op");
        if (op == "capabilities")
            return engine::io::json::stringify(
                object({{"protocol", number(2)},
                        {"direct_livekit", boolean(true)},
                        {"incremental_pcm", boolean(bool(streaming))},
                        {"continuous_pcm", boolean(bool(streaming))},
                        {"native_idle_pcm", boolean(bool(streaming))},
                        {"native_speech_continuity", boolean(bool(streaming))}}));
        auto requested = engine::io::json::require_string(body, "session_id");
        require(requested.size() == 24 &&
                    std::all_of(requested.begin(), requested.end(),
                                [](unsigned char c) { return std::isxdigit(c); }),
                "Invalid session id");
        {
            std::lock_guard<std::mutex> lock(mutex);
            last = Clock::now();
        }
        if (op == "release" && sid.empty())
            return "{\"status\":\"closed\"}";
        if (op == "start") {
            auto next = parse(body, root);
            require(!next.streaming || bool(streaming), "Incremental inference unavailable");
            {
                std::lock_guard<std::mutex> lock(mutex);
                require(done, "Generation is still active");
                require(sid.empty() || status != "failed",
                        "Release failed session before restarting");
                require(sid.empty() || sid == requested, "One native session is reserved");
                require(sid.empty() || next.generation > config.generation,
                        "Generation must increase");
                require(sid.empty() || (next.url == config.url && next.model == config.model &&
                                        next.source == config.source),
                        "Session transport cannot change");
            }
            if (job.joinable())
                job.join();

            {
                std::lock_guard<std::mutex> lock(mutex);
                config = std::move(next);
                sid = requested;
                input = config.streaming ? std::make_shared<PcmInput>(config.continuous, config.native_idle, config.gather_ms) : nullptr;
                done = false;
                stop = false;
                producer_done = false;
                producer_error = nullptr;
                queue.clear();
                pcm.clear();
                next_frame = 0;
                next_chunk = 0;
                generated = delivered = high = empty_count = 0;
                audio_playout_samples = 0;
                first_ms = -1;
                first_output_samples = -1;
                first_before_eos = false;
                stalls = producer_seconds = playback_seconds = audio_peak = empty_seconds = 0;
                origin = Clock::now();
                events.clear();
                if (!rtc)
                    fingerprints.clear();
                spans.clear();
                frames.clear();
                inference_chunks.clear();
                feature_wall_ms = 0;
                status = "starting";
                error.clear();
                mark("generation_start_requested");
            }
            job = std::thread([this] { run(); });
        } else if (op == "begin_response" || op == "finish_response" || op == "cancel_response") {
            std::lock_guard<std::mutex> lock(mutex);
            require(sid == requested && !done && input && config.native_idle &&
                    engine::io::json::require_i32(body, "generation") == config.generation,
                    "Native idle generation unavailable");
            auto counter = [&](const char *key) -> size_t {
                double value = body.require(key).as_number();
                require(std::isfinite(value) && value >= 0 && value <= 9007199254740991. &&
                        std::floor(value) == value, "Invalid speech counter");
                return size_t(value);
            };
            auto response = counter("response");
            if (op == "begin_response") input->begin_response(response, audio_playout_samples);
            else if (op == "finish_response") input->finish_response(response, counter("sequence"), counter("sample_offset"));
            else input->cancel_response(response);
        } else if (op == "end_audio") {
            std::lock_guard<std::mutex> lock(mutex);
            require(sid == requested && !done && input &&
                        engine::io::json::require_i32(body, "generation") == config.generation,
                    "PCM generation unavailable");
            auto counter = [&](const char *key) -> size_t {
                double value = body.require(key).as_number();
                require(std::isfinite(value) && value >= 0 && value <= 9007199254740991. &&
                        std::floor(value) == value, "Invalid PCM counter");
                return size_t(value);
            };
            input->finish(counter("sequence"), counter("sample_offset"));
            mark("end_audio_received");
        } else if (op == "cancel" || op == "release") {
            require(sid == requested, "Session unavailable");
            if (op == "cancel" && body.find("generation"))
                require(engine::io::json::require_i32(body, "generation") == config.generation,
                        "Stale generation cancellation");
            auto cancelled_at = Clock::now();
            stop = true;
            if (input)
                input->cancel();
            changed.notify_all();
            if (job.joinable())
                job.join();
            {
                std::lock_guard<std::mutex> lock(mutex);
                span(
                    "cancel_acknowledgement",
                    std::chrono::duration<double, std::milli>(Clock::now() - cancelled_at).count());
            }
            if (op == "release") {
                rtc.reset();
                std::lock_guard<std::mutex> lock(mutex);
                sid.clear();
                return "{\"status\":\"closed\"}";
            }
        } else
            require(op == "status" && sid == requested, "Unknown command or session");
        return engine::io::json::stringify(
            snapshot(engine::io::json::optional_bool(body, "detailed", false)));
    }
};
Controller::Controller(std::filesystem::path root, Generate generate, GenerateStreaming streaming)
    : impl_(std::make_unique<Impl>(std::move(root), std::move(generate), std::move(streaming))) {}
bool Controller::ingest(const std::string &sid, int generation, size_t sequence, size_t offset,
                        std::string_view bytes, size_t response) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    require(impl_->sid == sid && impl_->config.generation == generation && !impl_->done &&
                !impl_->stop && impl_->input,
            "PCM generation unavailable");
    bool accepted = impl_->input->push(sequence, offset, bytes, response);
    if (accepted) {
        impl_->mark(impl_->config.native_idle ? "first_speech_pcm_received" : "first_pcm_received");
        if (!impl_->config.native_idle && impl_->input->state().accepted >= 15360)
            impl_->mark("first_context_ready");
    }
    return accepted;
}
Controller::~Controller() = default;
std::string Controller::command(const J &request) { return impl_->command(request); }
} // namespace minitts::server::avatar

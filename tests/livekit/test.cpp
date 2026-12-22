#include "publisher.h"
#include <atomic>
#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <thread>
using namespace minitts::server::avatar;
using engine::io::json::parse;
using J = engine::io::json::Value;
std::string finish(Controller &controller, const std::string &sid) {
    for (int i = 0; i < 1000; ++i) {
        auto result = controller.command(
            parse("{\"op\":\"status\",\"session_id\":\"" + sid + "\",\"detailed\":true}"));
        if (parse(result).require("idle").as_bool())
            return result;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    throw std::runtime_error("Timed out waiting for native playback");
}
int main(int argc, char **argv) {
    auto root = std::filesystem::temp_directory_path() / "avatar-cpp-tests";
    std::filesystem::create_directories(root);
    if (argc == 3 && std::string(argv[1]) == "--integration") {
        auto config = engine::io::json::parse_file(argv[2]);
        root = std::filesystem::path(config.require("wav").as_string()).parent_path();
        std::atomic<bool> fail{false}, bad_order{false}, delayed{false};
        Controller controller(root, [&](const auto &, const auto &, const auto &, const auto &emit,
                                        const ObserveTiming &observe) {
            if (delayed)
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
            if (fail)
                throw std::runtime_error("Synthetic inference failure");
            for (int chunk = 0; chunk < 4; ++chunk) {
                std::vector<std::byte> pixels(512 * 512 * 3 * 24, std::byte(40 + chunk * 40));
                std::unordered_map<std::string, std::string> meta{
                    {"format", "rgb24"}, {"width", "512"},
                    {"height", "512"},   {"frames", "24"},
                    {"fps", "25"},       {"chunk_index", std::to_string(bad_order ? 1 : chunk)}};
                observe("soulx_flashhead.audio.wall_ms", .1);
                observe("soulx_flashhead.chunk.wall_ms", 1.);
                emit(Artifact{pixels, meta});
            }
        });
        auto fields = config.as_object();
        auto sid = config.require("session_id").as_string();
        fields["op"] = J::make_string("start");
        J previous;
        for (int generation = 1; generation <= 6; ++generation) {
            fields["generation"] = J::make_number(generation);
            if (generation == 3)
                fields["initial_buffer_ms"] = J::make_number(250);
            delayed = generation == 4;
            if (generation == 5)
                fail = true;
            if (generation == 6) {
                fail = false;
                bad_order = true;
            }
            controller.command(J::make_object(fields));
            if (generation == 2 || generation == 4) {
                std::this_thread::sleep_for(std::chrono::milliseconds(generation == 2 ? 250 : 30));
                controller.command(parse("{\"op\":\"cancel\",\"session_id\":\"" + sid + "\"}"));
            }
            auto result = finish(controller, sid);
            auto value = parse(result);
            auto status = value.require("status").as_string();
            if (generation == 1 || generation == 3) {
                assert(status == "completed");
                assert(value.require("delivered_frames").as_i64() == 75);
                if (generation == 3)
                    assert(engine::io::json::stringify(value.require("transport")) ==
                           engine::io::json::stringify(previous));
                else
                    previous = value.require("transport");
            }
            if (generation == 2 || generation == 4)
                assert(status == "cancelled");
            if (generation == 4)
                assert(value.require("delivered_frames").as_i64() == 0);
            if (generation >= 5)
                assert(status == "failed");
            assert(value.require("queue_high_water_frames").as_i64() <= 25);
            std::cout << result << "\n";
            if (generation == 5)
                controller.command(parse("{\"op\":\"release\",\"session_id\":\"" + sid + "\"}"));
        }
        controller.command(parse("{\"op\":\"release\",\"session_id\":\"" + sid + "\"}"));
        return 0;
    }
    if (argc == 3 && (std::string(argv[1]) == "--pcm-integration" ||
                      std::string(argv[1]) == "--native-idle-integration")) {
        bool native_idle = std::string(argv[1]) == "--native-idle-integration";
        auto config = engine::io::json::parse_file(argv[2]);
        root = std::filesystem::path(config.require("portrait").as_string()).parent_path();
        Controller controller(
            root, {},
            [native_idle](const auto &, const auto &, const ReadAudio &read, const Emit &emit,
               const ObserveTiming &observe) {
                int chunk = 0;
                while (true) {
                    std::vector<float> audio;
                    bool more = read(15360, audio);
                    if (!audio.empty()) {
                        if (native_idle) std::this_thread::sleep_for(std::chrono::milliseconds(600));
                        observe("soulx_flashhead.audio.wall_ms", .1);
                        std::vector<std::byte> pixels(512 * 512 * 3 * 24, std::byte(100));
                        std::unordered_map<std::string, std::string> meta{
                            {"format", "rgb24"}, {"width", "512"},
                            {"height", "512"},   {"frames", "24"},
                            {"fps", "25"},       {"chunk_index", std::to_string(chunk++)}};
                        observe("soulx_flashhead.chunk.wall_ms", 1.);
                        emit(Artifact{pixels, meta});
                    }
                    if (!more)
                        break;
                }
            });
        auto fields = config.as_object();
        auto sid = config.require("session_id").as_string();
        fields.erase("wav");
        fields["op"] = J::make_string("start");
        fields["input_mode"] = J::make_string("pcm");
        fields["sample_rate"] = J::make_number(16000);
        fields["channels"] = J::make_number(1);
        fields["sample_format"] = J::make_string("s16le");
        if (native_idle) {
            fields["generation"] = J::make_number(1);
            fields["continuous"] = J::make_bool(true);
            fields["native_idle"] = J::make_bool(true);
            controller.command(J::make_object(fields));
            auto status = [&] { return parse(controller.command(parse("{\"op\":\"status\",\"session_id\":\"" + sid + "\"}"))); };
            auto wait_for = [&](const auto &predicate) {
                for (int i=0;i<2000;++i) {
                    auto value=status();
                    assert(value.require("status").as_string() != "failed");
                    if (predicate(value)) return value;
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
                throw std::runtime_error("Native idle publication timed out");
            };
            auto idle=wait_for([](const J &v) { return v.require("delivered_frames").as_i64()>=48; });
            assert(idle.require("profile").require("pcm").require("speech_accepted_samples").as_i64()==0);
            assert(idle.require("profile").require("pcm").require("silence_samples").as_i64()>0);
            auto fingerprint=engine::io::json::stringify(idle.require("transport"));
            std::cout << engine::io::json::stringify(idle) << "\n";
            size_t sequence=0,offset=0;
            for(int response=1;response<=5;++response) {
                fields["op"]=J::make_string("begin_response");
                fields["response"]=J::make_number(response);
                controller.command(J::make_object(fields));
                size_t total=response==2?48001:response==5?30720:160;
                size_t send_limit=response==5?total-1:total;
                size_t sent=0;
                while(sent<send_limit) {
                    size_t n=std::min(size_t(3200),send_limit-sent);
                    if(!controller.ingest(sid,1,sequence,offset,std::string(n*2,'\x01'),response)) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(10));continue;
                    }
                    sent+=n;offset+=n;++sequence;
                }
                if(response==5) {
                    // Leave one sample unavailable, without sealing speech. The
                    // old policy held 959.94 ms of speech and inserted 960 ms idle.
                    wait_for([&](const J &v) {
                        return v.require("profile").require("pcm").require("response_consumed_samples").as_i64()==int64_t(total-1);
                    });
                    assert(controller.ingest(sid,1,sequence++,offset,"\x01\x01",response));++offset;
                }
                fields["op"]=J::make_string(response==3?"cancel_response":"finish_response");
                fields["sequence"]=J::make_number(sequence);fields["sample_offset"]=J::make_number(offset);
                controller.command(J::make_object(fields));
                auto value=wait_for([](const J &v) {
                    const auto &pcm=v.require("profile").require("pcm");
                    return pcm.require("response_drained").as_bool() &&
                        !pcm.require("response_end_sample").is_null() &&
                        pcm.require("audio_playout_samples").as_i64()>=pcm.require("response_end_sample").as_i64();
                });
                const auto &pcm=value.require("profile").require("pcm");
                assert(pcm.require("response_received_samples").as_i64()==int64_t(total));
                assert(pcm.require("response_consumed_samples").as_i64()==(response==3?0:int64_t(total)));
                assert(pcm.require("response_dropped_samples").as_i64()==(response==3?int64_t(total):0));
                assert(pcm.require("peak_retained_samples").as_i64()<=64000 && !pcm.require("eos").as_bool());
                assert(engine::io::json::stringify(value.require("transport"))==fingerprint);
                assert(value.require("generation").as_i64()==1);
                if(response==5) {
                    assert(pcm.require("response_padding_samples").as_i64()==1);
                    assert(pcm.require("response_inserted_silence_samples").as_i64()==1);
                }
                std::cout << engine::io::json::stringify(value) << "\n";
            }
            controller.command(parse("{\"op\":\"release\",\"session_id\":\""+sid+"\"}"));
            return 0;
        }
        J fingerprint;
        for (int generation = 1; generation <= 6; ++generation) {
            fields["generation"] = J::make_number(generation);
            fields["continuous"] = J::make_bool(generation == 6);
            controller.command(J::make_object(fields));
            bool rejected = false;
            try {
                controller.ingest(sid, generation - 1, 0, 0, "xx");
            } catch (const std::exception &) {
                rejected = true;
            }
            assert(rejected);
            size_t sequence = 0, offset = 0, total = generation == 5 ? 1 : 48001;
            if (generation != 2) {
                while (offset < total) {
                    size_t n = std::min(size_t(320), total - offset);
                    if (!controller.ingest(sid, generation, sequence, offset,
                                           std::string(n * 2, '\0'))) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(2));
                        continue;
                    }
                    ++sequence;
                    offset += n;
                    if (offset == 15360) {
                        bool published = false;
                        for (int i = 0; i < 500; ++i) {
                            auto state = parse(controller.command(
                                parse("{\"op\":\"status\",\"session_id\":\"" + sid + "\"}")));
                            if (state.require("delivered_frames").as_i64() > 0) {
                                assert(!state.require("profile")
                                            .require("pcm")
                                            .require("eos")
                                            .as_bool());
                                published = true;
                                break;
                            }
                            std::this_thread::sleep_for(std::chrono::milliseconds(10));
                        }
                        assert(published); // Publication while only the first 960 ms exists.
                        if (generation == 3)
                            break;
                    }
                }
            }
            if (generation == 6) {
                // No EOS between silence/speech segments. Observe actual native
                // publication progress, then explicitly disconnect/cancel.
                bool progressed = false;
                for (int i = 0; i < 500; ++i) {
                    auto state = parse(controller.command(parse("{\"op\":\"status\",\"session_id\":\"" + sid + "\"}")));
                    auto in = state.require("profile").require("pcm");
                    assert(in.require("continuous").as_bool());
                    assert(!in.require("eos").as_bool());
                    if (in.require("audio_playout_samples").as_i64() >= 15360) {
                        progressed = true;
                        break;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
                assert(progressed);
            }
            if (generation == 2 || generation == 3 || generation == 6)
                controller.command(parse("{\"op\":\"cancel\",\"session_id\":\"" + sid +
                                         "\",\"generation\":" + std::to_string(generation) + "}"));
            else {
                fields["op"] = J::make_string("end_audio");
                fields["sequence"] = J::make_number(sequence);
                fields["sample_offset"] = J::make_number(offset);
                controller.command(J::make_object(fields));
                fields["op"] = J::make_string("start");
            }
            auto result = finish(controller, sid);
            auto value = parse(result);
            if (generation == 2 || generation == 3 || generation == 6)
                assert(value.require("status").as_string() == "cancelled");
            else {
                assert(value.require("status").as_string() == "completed");
                assert(value.require("delivered_frames").as_i64() == (total + 639) / 640);
                assert(
                    value.require("profile").require("pcm").require("published_samples").as_i64() ==
                    total);
                assert(
                    value.require("profile").require("pcm").require("retained_samples").as_i64() ==
                    0);
                if (generation == 1)
                    fingerprint = value.require("transport");
                else
                    assert(engine::io::json::stringify(value.require("transport")) ==
                           engine::io::json::stringify(fingerprint));
            }
            std::cout << result << "\n";
        }
        controller.command(parse("{\"op\":\"release\",\"session_id\":\"" + sid + "\"}"));
        return 0;
    }
    Controller controller(root,
                          [](const auto &, const auto &, const auto &, const auto &, const auto &) {
                              throw std::runtime_error("unexpected inference");
                          });
    assert(controller.command(parse("{\"op\":\"capabilities\"}")).find("direct_livekit") !=
           std::string::npos);
    assert(controller
               .command(parse("{\"op\":\"release\",\"session_id\":\"0123456789abcdef01234567\"}"))
               .find("closed") != std::string::npos);
    bool rejected = false;
    try {
        controller.command(parse("{\"op\":\"status\",\"session_id\":\"bad\"}"));
    } catch (const std::exception &) {
        rejected = true;
    }
    assert(rejected);
    rejected = false;
    try {
        controller.command(parse(
            "{\"op\":\"start\",\"session_id\":\"0123456789abcdef01234567\",\"livekit_url\":\"ws://"
            "external:7880\",\"token\":\"secret\",\"model\":\"flashhead\",\"portrait\":\"/etc/"
            "passwd\",\"wav\":\"/etc/passwd\"}"));
    } catch (const std::exception &) {
        rejected = true;
    }
    assert(rejected);
    std::cout
        << "PASS: private native controller capabilities, validation and idempotent release\n";
}

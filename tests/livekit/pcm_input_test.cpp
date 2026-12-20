#include "pcm_input.h"
#include <cassert>
#include <future>
#include <string>
#include <thread>
using minitts::server::avatar::PcmInput;
template <class F> void rejects(F fn) {
    bool caught = false;
    try {
        fn();
    } catch (const std::exception &) {
        caught = true;
    }
    assert(caught);
}
int main() {
    // Opt-in continuous input crosses the finite guard without retaining history.
    PcmInput continuous(true);
    size_t cursor = 0;
    std::vector<float> block;
    for (size_t seq = 0; seq < 400; ++seq) {
        assert(continuous.push(seq, cursor, std::string(6400, '\0')));
        assert(continuous.read(3200, block));
        auto audio = continuous.audio(cursor, 3200);
        assert(audio.size() == 3200);
        cursor += 3200;
        continuous.played(cursor);
        assert(continuous.state().retained == 0);
    }
    assert(cursor > PcmInput::total_limit);
    assert(continuous.state().peak <= PcmInput::capacity);
    continuous.finish(400, cursor);
    assert(!continuous.read(3200, block) && block.empty());

    for (size_t step : {320, 640, 1600, 3200}) {
        PcmInput input;
        auto task = std::async(std::launch::async, [&] {
            size_t read = 0;
            std::vector<float> samples;
            while (true) {
                bool more = input.read(15360, samples);
                for (auto v : samples)
                    assert(v == -1.f);
                auto bytes = input.audio(read, samples.size());
                read += bytes.size();
                input.played(read);
                if (!more)
                    break;
            }
            return read;
        });
        size_t sequence = 0, offset = 0;
        while (offset < 960000) {
            size_t n = std::min(step, size_t(960000) - offset);
            std::string packet;
            for (size_t i = 0; i < n; ++i)
                packet += std::string("\x00\x80", 2);
            if (!input.push(sequence, offset, packet)) {
                std::this_thread::yield();
                continue;
            }
            ++sequence;
            offset += n;
        }
        rejects([&] { input.push(sequence, offset, "xx"); }); // finite guard, before EOS
        input.finish(sequence, offset);
        assert(task.get() == offset);
        assert(input.state().retained == 0 && input.state().peak <= PcmInput::capacity);
        rejects([&] { input.push(sequence, offset, "xx"); });
    }
    PcmInput input;
    rejects([&] { input.push(1, 0, "xx"); });
    rejects([&] { input.push(0, 1, "xx"); });
    rejects([&] { input.push(0, 0, "x"); });
    rejects([&] { input.finish(0, 0); });
    assert(input.push(0, 0, "xx"));
    rejects([&] { input.push(0, 0, "xx"); });
    input.finish(1, 1);
    std::vector<float> samples;
    assert(!input.read(15360, samples) && samples.size() == 1);
    PcmInput full;
    for (size_t i = 0; i < 20; ++i)
        assert(full.push(i, i * 3200, std::string(6400, '\0')));
    assert(!full.push(20, 64000, "xx"));
    assert(full.state().accepted == 64000 && full.state().sequence == 20);
    full.cancel();
    rejects([&] { full.push(20, 64000, "xx"); });
    PcmInput waiting;
    auto task =
        std::async(std::launch::async, [&] { rejects([&] { waiting.read(15360, samples); }); });
    waiting.cancel();
    assert(task.wait_for(std::chrono::seconds(1)) == std::future_status::ready);
    task.get();
}

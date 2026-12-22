#include "pcm_input.h"
#include <cassert>
#include <future>
#include <string>
#include <thread>
using minitts::server::avatar::PcmInput;
template<class F> void rejects(F fn) {
    bool caught = false;
    try { fn(); } catch (const std::exception &) { caught = true; }
    assert(caught);
}
int main() {
    rejects([] { PcmInput bad(false, true); });
    PcmInput input(true, true);
    std::vector<float> out;
    assert(input.read(15360, out));
    assert(out.size() == 15360 && std::all_of(out.begin(),out.end(),[](float v){return v==0;}));
    assert(input.state().accepted == 15360 && input.idle_state().silence == 15360);
    assert(input.read(15360, out));
    auto pending = std::async(std::launch::async,[&] { std::vector<float> block; return input.read(15360, block); });
    assert(pending.wait_for(std::chrono::milliseconds(20)) == std::future_status::timeout);
    input.played(15360);
    assert(pending.get());
    assert(input.state().accepted-input.state().played == PcmInput::idle_ahead);
    input.played(input.state().read);
    input.begin_response(1,0);
    std::string speech;
    for (int i=0;i<100;++i) speech += std::string("\x00\x80",2);
    assert(input.push(0,0,speech,1));
    assert(input.read(15360,out)); // Hold short unfinished speech; do not pad every packet.
    assert(input.idle_state().consumed == 0 && input.idle_state().queued_speech == 100);
    assert(std::all_of(out.begin(),out.end(),[](float v){return v==0;}));
    input.finish_response(1,1,100);
    input.played(input.state().read);
    size_t before = input.state().accepted;
    assert(input.read(15360,out));
    for(size_t i=0;i<out.size();++i) assert(out[i] == (i<100 ? -1.f : 0.f));
    auto state=input.idle_state();
    assert(state.received == 100 && state.consumed == 100 && state.drained);
    assert(state.first == before && state.end == before+100);
    rejects([&] { input.begin_response(2,0); }); // Native AudioSource progress is required.
    input.begin_response(2,state.end);
    size_t seq=1,offset=100;
    for(int i=0;i<4;++i) { assert(input.push(seq++,offset,std::string(6400,'\0'),2));offset+=3200; }
    assert(input.push(seq++,offset,std::string(5120,'\0'),2));offset+=2560;
    assert(input.push(seq++,offset,std::string(6400,'\0'),2));offset+=3200;
    assert(!input.push(seq,offset,"xx",2));
    assert(input.idle_state().speech_accepted == offset && input.state().sequence == seq);
    rejects([&] { input.push(seq,offset,"xx",1); });
    input.cancel_response(2);
    assert(input.idle_state().dropped == PcmInput::speech_capacity && input.idle_state().drained);
    rejects([&] { input.push(seq,offset,"xx",2); });
    input.begin_response(3,state.end);
    input.finish_response(3,seq,offset); // Empty response does not finish inference.
    assert(input.idle_state().drained && !input.state().ended);
    rejects([&] { input.finish(seq,offset); });
    input.played(input.state().read);
    for(int i=0;i<100;++i) {
        assert(input.read(15360,out));
        assert(std::all_of(out.begin(),out.end(),[](float v){return v==0;}));
        input.played(input.state().read);
    }
    assert(input.state().accepted > PcmInput::total_limit);
    assert(input.state().retained == 0 && input.state().peak <= PcmInput::capacity);
    {
        PcmInput limited(true,true);
        limited.begin_response(1,0);
        size_t seq=0,offset=0;
        while(offset<PcmInput::total_limit) {
            if(!limited.push(seq,offset,std::string(6400,'\0'),1)) {
                std::vector<float> block;
                assert(limited.read(15360,block));
                limited.played(limited.state().read);
                continue;
            }
            ++seq;offset+=3200;
        }
        rejects([&] { limited.push(seq,offset,"xx",1); });
        assert(limited.idle_state().received==PcmInput::total_limit);
        assert(limited.state().peak<=PcmInput::capacity);
        limited.cancel();
    }
    assert(input.read(15360,out) && input.read(15360,out));
    auto blocked=std::async(std::launch::async,[&] { std::vector<float> v; rejects([&]{input.read(15360,v);}); });
    input.cancel();
    assert(blocked.wait_for(std::chrono::seconds(1)) == std::future_status::ready);
    blocked.get();
    assert(input.state().retained==0);
}

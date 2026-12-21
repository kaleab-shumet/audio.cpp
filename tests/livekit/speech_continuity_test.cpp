#include "pcm_input.h"
#include <cassert>
#include <future>
#include <thread>
#include <string>
using minitts::server::avatar::PcmInput;
constexpr size_t block = PcmInput::block_samples;
struct Speech {
    size_t sequence=0,offset=0;
    void push(PcmInput &input,size_t count,int sample=1,size_t response=1) {
        while(count) {
            size_t n=std::min(count,PcmInput::packet_limit);
            std::string bytes;
            for(size_t i=0;i<n;++i) {
                bytes.push_back(char(sample&255));bytes.push_back(char((sample>>8)&255));
            }
            assert(input.push(sequence++,offset,bytes,response));offset+=n;count-=n;
        }
    }
};
void speaking(PcmInput &input,Speech &speech) {
    input.begin_response(1,0);speech.push(input,block);
    std::vector<float> out;assert(input.read(block,out));
}
void gathering(PcmInput &input) {
    for(int i=0;i<1000;++i) {
        if(input.continuity_state().gathering)return;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    assert(false && "Native speech gather did not start");
}
int main() {
    { // A single missing sample must not insert 960 ms of silence.
        PcmInput input(true,true,0);Speech speech;speaking(input,speech);
        input.played(input.state().read);
        speech.push(input,block-1,2);
        std::vector<float> out;assert(input.read(block,out));
        for(size_t i=0;i<block;++i) assert(out[i]==(i<block-1?2.f/32768.f:0.f));
        assert(input.idle_state().consumed==2*block-1);
        assert(input.continuity_state().response_padding_samples==1);
        input.played(input.state().read);
        speech.push(input,1,3);
        input.finish_response(1,speech.sequence,speech.offset);
        assert(input.read(block,out) && out[0]==3.f/32768.f);
        assert(input.idle_state().consumed==2*block);
        assert(input.continuity_state().response_gap_samples==1);
    }
    { // Incoming PCM within the native headroom closes the gap entirely.
        PcmInput input(true,true,200);Speech speech;speaking(input,speech);
        speech.push(input,block-1,2);
        auto task=std::async(std::launch::async,[&] { std::vector<float> out;input.read(block,out);return out; });
        gathering(input);speech.push(input,1,3);
        auto out=task.get();
        for(size_t i=0;i<block;++i)assert(out[i]==(i<block-1?2.f/32768.f:3.f/32768.f));
        assert(input.continuity_state().gather_count==1);
        assert(input.continuity_state().response_padding_samples==0);
        assert(input.continuity_state().response_gap_samples==0);
    }
    { // Slow observed inference consumes the headroom: do not gather.
        PcmInput input(true,true,200);Speech speech;speaking(input,speech);
        input.note_inference_ms(2000);speech.push(input,block-1);
        std::vector<float> out;assert(input.read(block,out));
        assert(input.continuity_state().gather_count==0);
        assert(input.continuity_state().reserve_ms==2080);
        assert(input.continuity_state().response_padding_samples==1);
    }
    { // A real shortage pads only the deficit when the short wait expires.
        PcmInput input(true,true,10);Speech speech;speaking(input,speech);
        speech.push(input,block-16);
        std::vector<float> out;assert(input.read(block,out));
        assert(input.continuity_state().gather_count==1);
        assert(input.continuity_state().response_padding_samples==16);
    }
    for(int action=0;action<3;++action) {
        PcmInput input(true,true,200);Speech speech;speaking(input,speech);
        speech.push(input,100,2);
        auto task=std::async(std::launch::async,[&] {
            std::vector<float> out;
            try { input.read(block,out);return out; }
            catch(const std::runtime_error &) { return std::vector<float>{}; }
        });
        gathering(input);
        if(action==0)input.finish_response(1,speech.sequence,speech.offset);
        if(action==1)input.cancel_response(1);
        if(action==2)input.cancel();
        assert(task.wait_for(std::chrono::seconds(1))==std::future_status::ready);
        auto out=task.get();
        if(action==0) {
            assert(out[0]==2.f/32768.f && input.idle_state().consumed==block+100);
            assert(input.continuity_state().response_gap_samples==0);
        }
        if(action==1) {
            assert(out[0]==0 && input.idle_state().dropped==100);
            assert(input.idle_state().consumed==block);
            input.played(input.state().read);
            input.begin_response(2,block);speech.push(input,50,4,2);
            input.finish_response(2,speech.sequence,speech.offset);
            assert(input.read(block,out) && out[0]==4.f/32768.f);
            assert(input.idle_state().consumed==50);
        }
        if(action==2)assert(out.empty() && input.state().retained==0);
    }
    {
        bool rejected=false;
        try { PcmInput bad(true,true,201); } catch(const std::runtime_error &) { rejected=true; }
        assert(rejected);
    }
}

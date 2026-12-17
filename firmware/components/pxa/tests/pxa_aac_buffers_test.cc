// SPDX-License-Identifier: Apache-2.0
#include "pxa_aac_buffers.hpp"
#include <cassert>
#include <cstdio>
#include <deque>
#include <vector>

static void test_packets() {
    using Ring=pxa_aac::PacketRing<64,5,23>;
    Ring queue;
    std::deque<std::vector<uint8_t>> reference;
    auto check=[&]() {
        assert(queue.empty()==reference.empty());
        if (queue.empty()) return;
        const auto packet=queue.front();
        assert(reinterpret_cast<uintptr_t>(packet.data)%4==0);
        assert(packet.size==reference.front().size());
        assert(std::memcmp(packet.data,reference.front().data(),packet.size)==0);
    };
    unsigned i=0;
    for (unsigned cycle=0;cycle<5000;++cycle) {
        while (true) {
            const uint16_t n=1+(i*13u)%23;
            if (!queue.fits(1,Ring::charge(n))) break;
            reference.emplace_back(n,uint8_t(++i));
            queue.push(reference.back().data(),n);
            check(); // New writes must leave the frame being decoded intact.
        }
        assert(!queue.empty() && !queue.fits(5,20));
        check();
        queue.pop();
        reference.pop_front();
        check();
    }
    while (!reference.empty()) {
        check();
        queue.pop();
        reference.pop_front();
    }
    assert(queue.empty() && queue.fits(5,64) && !queue.fits(1,65));
}

static void test_maximum_packet_wrap() {
    using Ring=pxa_aac::PacketRing<32768,24,8191>;
    Ring queue;
    std::array<uint8_t,8191> src;
    // Place the decode pointer at the last aligned word. The largest possible
    // ADTS packet then lives almost entirely in the physical overhang.
    for (uint16_t n : {8191,8191,8191,8188}) {
        src.fill(0);
        queue.push(src.data(),n);
        queue.pop();
    }
    src.fill(0x5a);
    queue.push(src.data(),src.size());
    auto held=queue.front();
    assert(queue.fits(3,3*Ring::charge(src.size())));
    src.fill(0xc7);
    for (unsigned i=0;i<3;++i) queue.push(src.data(),src.size());
    assert(!queue.fits(1,4));
    assert(held.size==src.size());
    for (size_t i=0;i<held.size;++i) assert(held.data[i]==0x5a);
    queue.pop();
    assert(queue.fits(1,Ring::charge(src.size())));
    queue.push(src.data(),src.size());
    while (!queue.empty()) {
        assert(std::memcmp(queue.front().data,src.data(),src.size())==0);
        queue.pop();
    }
}

static uint8_t sample(size_t i) {
    return uint8_t(i^(i>>8)^(i>>16));
}

static void test_pcm(unsigned rate,unsigned channels,size_t frame) {
    pxa_aac::PcmWindow<16384,3840,8192> pcm;
    const size_t chunk=(rate/50)*channels*2;
    size_t input=0,output=0,moves=0;
    auto publish=[&](size_t n) {
        assert(pcm.size()>=n);
        for (size_t i=0;i<n;++i) assert(pcm.data()[i]==sample(output+i));
        pcm.consume(n);
        output+=n;
    };
    for (unsigned i=0;i<300;++i) {
        const auto old=pcm.data();
        auto *dst=pcm.prepare();
        assert(reinterpret_cast<uintptr_t>(dst)%4==0);
        if (pcm.size() && pcm.data()!=old) ++moves;
        for (size_t j=0;j<frame;++j) dst[j]=sample(input++);
        pcm.append(frame);
        while (pcm.size()>=chunk) publish(chunk);
    }
    publish(pcm.size());
    assert(input==output && pcm.size()==0);
    if (rate==44100 && channels==2 && frame==4096) {
        assert(moves<100);
        std::printf("AAC tail moves %zu/300 frames\n",moves);
    }
}

int main() {
    test_packets();
    test_maximum_packet_wrap();
    test_pcm(44100,2,4096);
    test_pcm(48000,2,16384);
    test_pcm(16000,1,2048);
    test_pcm(22050,1,2046);
}

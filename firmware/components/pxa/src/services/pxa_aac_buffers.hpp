// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace pxa_aac {

// Single consumer. The caller locks queue operations, but can hold front()
// across an unlocked decode. Only pop() releases that span to the producer.
template<size_t Capacity, unsigned Slots, size_t MaxPacket>
class PacketRing {
    static_assert(Slots>0);
    static_assert(Capacity%4==0 && MaxPacket<=Capacity && MaxPacket<=UINT16_MAX);
    // A packet crossing the logical end continues into the old scratch space.
    // Its wrapped prefix is still charged to used_, so a second crossing cannot
    // happen until the first packet is released.
    alignas(4) std::array<uint8_t,Capacity+MaxPacket> storage_{};
    std::array<uint16_t,Slots> lengths_{};
    size_t start_=0, used_=0;
    unsigned head_=0, count_=0;
public:
    struct Packet { uint8_t *data; size_t size; };
    static constexpr size_t charge(size_t n) { return (n+3u)&~size_t(3); }
    bool empty() const { return count_==0; }
    bool fits(unsigned count,size_t charged) const {
        return count<=Slots-count_ && charged<=Capacity-used_;
    }
    // The entire batch is validated and reserved with fits() before push().
    void push(const uint8_t *src,uint16_t length) {
        std::memcpy(storage_.data()+(start_+used_)%Capacity,src,length);
        lengths_[(head_+count_)%Slots]=length;
        used_+=charge(length);
        ++count_;
    }
    Packet front() { return {storage_.data()+start_,lengths_[head_]}; }
    void pop() {
        const size_t n=charge(lengths_[head_]);
        start_=(start_+n)%Capacity;
        used_-=n;
        head_=(head_+1)%Slots;
        --count_;
    }
};

// Feed whole mixer chunks, leaving at most one short tail before decoding.
// Always offer the codec a full frame, even if an earlier frame was shorter.
template<size_t MaxFrame,size_t MaxChunk,size_t Extra>
class PcmWindow {
    static_assert(MaxChunk%4==0);
    alignas(4) std::array<uint8_t,MaxFrame+MaxChunk+Extra> storage_{};
    size_t offset_=0, size_=0;
public:
    size_t size() const { return size_; }
    uint8_t *data() { return storage_.data()+offset_; }
    uint8_t *prepare() {
        if (!size_) offset_=0;
        const size_t end=offset_+size_;
        if (end>storage_.size()-MaxFrame || end%4) {
            const size_t prefix=(4-size_%4)%4;
            std::memmove(storage_.data()+prefix,data(),size_);
            offset_=prefix;
        }
        return data()+size_;
    }
    void append(size_t bytes) { size_+=bytes; }
    void consume(size_t bytes) { offset_+=bytes; size_-=bytes; }
};
}

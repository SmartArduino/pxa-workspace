// SPDX-License-Identifier: Apache-2.0
#include "espp4_a_camera_buffers.h"
#include <cassert>
#include <cstdio>

int main() {
    assert(espp4_a::CameraFrameFresh(100, 80100));
    assert(!espp4_a::CameraFrameFresh(100, 80101));
    assert(espp4_a::CameraFrameFresh(0xfffff000u, 0x1000u));
    assert(!espp4_a::CameraFrameFresh(0xfffff000u, 0x20000u));

    int first, second;
    espp4_a::CameraBuffers buffers;
    void* previous = buffers.Next(&first, &second);
    uint32_t stamp = 0;
    // An idle worker must receive the most recent of many completions.
    for (unsigned frame = 1; frame <= 20; ++frame) {
        void* active = buffers.Next(&first, &second);
        assert(active != previous);
        assert(!buffers.Take(stamp)); // old ready buffer is already committed to DMA
        assert(buffers.Complete(previous, 64, 64, frame));
        previous = active;
    }
    const void* held = buffers.Take(stamp);
    assert(held && held != previous && stamp == 20);
    assert(!buffers.Take(stamp));
    // Repeated transfers into scratch can never overwrite a worker's pixels.
    for (unsigned frame = 21; frame <= 25; ++frame) {
        assert(buffers.Next(&first, &second) == previous);
        assert(!buffers.Complete(previous, 64, 64, frame));
    }
    // Release after next-buffer selection does not make the active frame publishable.
    buffers.held = nullptr;
    assert(!buffers.Complete(previous, 64, 64, 26));
    assert(!buffers.Take(stamp));
    assert(buffers.Next(&first, &second) == held);
    assert(!buffers.Complete(previous, 63, 64, 27));
    assert(!buffers.Take(stamp));
    assert(buffers.Complete(previous, 64, 64, 28));
    assert(buffers.Take(stamp) == previous && stamp == 28);
    buffers.held = nullptr;
    assert(!buffers.Take(stamp));
    std::puts("camera DMA latest-frame and worker ownership tests passed");
}

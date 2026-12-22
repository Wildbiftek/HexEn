#pragma once
#include <memory>
#include <cstdint>
// Source lab only. Buffers are interleaved FP16 RGBA and valid until the
// submitting fence retires. The caller owns both images and frame order.
struct LiveInput {
    struct Times { double capture, pack, inference, decode, upload, source, arrival, copy, map; uint32_t id; };
    virtual Times next(void* source,void* guide,void* delta)=0;
    virtual float white() const=0;
    virtual uint64_t calls() const=0;
    virtual ~LiveInput()=default;
};
std::unique_ptr<LiveInput> make_live_input(uintptr_t hwnd, uint32_t pid, bool paired, bool parallel, bool concurrent,
                                           bool share=false, bool noPoll=false);

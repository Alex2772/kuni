// Source-level workload: the actual decoder used by OpenAIChatImpl.cpp.
// Allocation instrumentation and timing are separate executables on purpose.
#include "util/OpenAIEventDecoder.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>

#ifdef KUNI_COUNT_ALLOCATIONS
namespace allocation {
struct Metrics {
    uint64_t calls = 0, frees = 0, requested = 0, live = 0, peak = 0;
};
struct Header { void* raw; size_t bytes; uint64_t epoch; };
thread_local Metrics metrics;
thread_local bool enabled = false;
thread_local uint64_t epoch = 0;

void* allocate(size_t bytes, size_t alignment) {
    const auto requested = bytes;
    bytes = std::max(size_t(1), bytes);
    if (bytes > std::numeric_limits<size_t>::max() - alignment - sizeof(Header))
        throw std::bad_alloc();
    void* raw = std::malloc(bytes + alignment + sizeof(Header));
    if (!raw) throw std::bad_alloc();
    auto address = reinterpret_cast<uintptr_t>(raw) + sizeof(Header);
    address = (address + alignment - 1) & ~(alignment - 1);
    auto* header = reinterpret_cast<Header*>(address) - 1;
    *header = { raw, requested, enabled ? epoch : 0 };
    if (enabled) {
        ++metrics.calls;
        metrics.requested += requested;
        metrics.live += requested;
        metrics.peak = std::max(metrics.peak, metrics.live);
    }
    return reinterpret_cast<void*>(address);
}
void release(void* pointer) noexcept {
    if (!pointer) return;
    auto* header = reinterpret_cast<Header*>(pointer) - 1;
    if (header->epoch != 0 && header->epoch == epoch) {
        ++metrics.frees;
        metrics.live -= header->bytes;
    }
    std::free(header->raw);
}
}
void* operator new(size_t bytes) { return allocation::allocate(bytes, alignof(std::max_align_t)); }
void* operator new[](size_t bytes) { return ::operator new(bytes); }
void operator delete(void* p) noexcept { allocation::release(p); }
void operator delete[](void* p) noexcept { allocation::release(p); }
void operator delete(void* p, size_t) noexcept { allocation::release(p); }
void operator delete[](void* p, size_t) noexcept { allocation::release(p); }
void* operator new(size_t bytes, std::align_val_t alignment) { return allocation::allocate(bytes, size_t(alignment)); }
void* operator new[](size_t bytes, std::align_val_t alignment) { return ::operator new(bytes, alignment); }
void operator delete(void* p, std::align_val_t) noexcept { allocation::release(p); }
void operator delete[](void* p, std::align_val_t) noexcept { allocation::release(p); }
void operator delete(void* p, size_t, std::align_val_t) noexcept { allocation::release(p); }
void operator delete[](void* p, size_t, std::align_val_t) noexcept { allocation::release(p); }
#endif

uint64_t number(const char* text) {
    const std::string_view value(text);
    uint64_t result = 0;
    const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), result);
    if (error != std::errc{} || end != value.data() + value.size() || value.empty())
        throw std::runtime_error("arguments must be unsigned integers");
    return result;
}

int main(int argc, char** argv) {
    try {
        if (argc != 5) throw std::runtime_error("usage: KuniSse{Allocation,Timing} EVENTS REPEATS CHUNK_BYTES SEED");
        const auto events = number(argv[1]), repeats = number(argv[2]);
        const auto chunk = number(argv[3]), seed = number(argv[4]);
        if (!events || events > 10000 || !repeats || repeats > 10000 || events * repeats > 2000000 ||
            !chunk || chunk > 1024 * 1024 || seed > 1000000)
            throw std::runtime_error("workload exceeds its explicit bounds");
        std::string wire;
        uint64_t expectedOne = 0;
        for (uint64_t i = 0; i < events; ++i) {
            const auto value = seed + i;
            wire += "data: {\"value\":" + std::to_string(value) + "}\r\n\r\n";
            expectedOne += value;
        }
        wire += "data: [DONE]\r\n\r\n";
        uint64_t checksum = 0, seen = 0;
#ifdef KUNI_COUNT_ALLOCATIONS
        ++allocation::epoch;
        allocation::metrics = {};
        allocation::enabled = true;
#else
        const auto start = std::chrono::steady_clock::now();
#endif
        for (uint64_t repeat = 0; repeat < repeats; ++repeat) {
            util::OpenAIEventDecoder decoder([&](AJson json) {
                checksum += json["value"].asInt();
                ++seen;
            });
            for (size_t position = 0; position < wire.size(); position += chunk)
                decoder.feed(std::string_view(wire).substr(position, chunk));
            decoder.finish();
        }
#ifdef KUNI_COUNT_ALLOCATIONS
        allocation::enabled = false;
        const auto measured = allocation::metrics;
#else
        const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - start).count();
#endif
        if (seen != events * repeats || checksum != expectedOne * repeats)
            throw std::runtime_error("decoder count/checksum mismatch");
        std::cout << "{\"events\":" << events << ",\"repeats\":" << repeats << ",\"chunk_bytes\":" << chunk
                  << ",\"seed\":" << seed << ",\"decoded_events\":" << seen << ",\"checksum\":" << checksum
                  << ",\"input_bytes_per_repeat\":" << wire.size();
#ifdef KUNI_COUNT_ALLOCATIONS
        std::cout << ",\"mode\":\"allocation\",\"cxx_allocation_calls\":" << measured.calls
                  << ",\"cxx_deallocation_calls\":" << measured.frees
                  << ",\"requested_bytes\":" << measured.requested
                  << ",\"peak_live_requested_bytes\":" << measured.peak
                  << ",\"live_requested_bytes_at_return\":" << measured.live
                  << ",\"realloc_calls\":null,\"copy_bytes\":null";
#else
        std::cout << ",\"mode\":\"timing\",\"elapsed_ns\":" << elapsed;
#endif
        std::cout << "}\n";
        return 0;
    } catch (const std::exception& error) {
#ifdef KUNI_COUNT_ALLOCATIONS
        allocation::enabled = false;
#endif
        std::cerr << error.what() << '\n';
        return 1;
    }
}

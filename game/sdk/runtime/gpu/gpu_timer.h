// LOCAL (PON, agent perf): GPU time per presented frame on the renderer's own direct queue, for measurements only.
// PON_GPU_TIME=1 turns it on (off: no queries, no cost). Each command list gets a timestamp at its start (Begin) and
// one before Close (Submit); the sum of (end - start) over the lists of one present is that frame's GPU busy time on
// our queue (gaps between lists, when the GPU waits for the CPU, are not counted). Work on other queues (DLSS-G, FSR
// frame generation's swap chain proxy, our own frame generation thread) is NOT included. Read back once the frame's
// fence has passed; one log line a second: "gputime: ...".
#pragma once
#include <d3d12.h>
#include <wrl/client.h>
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <vector>

namespace gputime {

struct Timer {
    static constexpr int kSlots = 8;    // frames in flight we can hold
    static constexpr int kLists = 64;   // command lists per frame we can time
    Microsoft::WRL::ComPtr<ID3D12QueryHeap> heap;
    Microsoft::WRL::ComPtr<ID3D12Resource> rb;
    uint64_t freq = 0;
    int state = 0;  // 0 not tried, 1 on, -1 off
    struct Slot { int n = 0; uint64_t fence = 0; bool pending = false; bool overflow = false; } slots[kSlots];
    int cur = 0;
    bool open = false;
    std::vector<float> ms;        // frames this second
    uint64_t dropped = 0;
    std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();

    bool On(ID3D12Device* dev, ID3D12CommandQueue* q) {
        if (state) return state > 0;
        state = -1;
        const char* e = std::getenv("PON_GPU_TIME");
        if (!e || *e != '1' || !dev || !q) return false;
        D3D12_QUERY_HEAP_DESC qd{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, kSlots * kLists * 2, 0};
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK};
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = uint64_t(kSlots) * kLists * 2 * 8;
        rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(dev->CreateQueryHeap(&qd, IID_PPV_ARGS(&heap))) ||
            FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rb))) ||
            FAILED(q->GetTimestampFrequency(&freq)) || !freq)
            return false;
        state = 1;
        return true;
    }
    // after the list is reset (Begin); a second Begin on the same open list (heap rebinds) is ignored
    void ListStart(ID3D12GraphicsCommandList* cl) {
        if (state <= 0 || open) return;
        Slot& s = slots[cur];
        if (s.n >= kLists) { s.overflow = true; return; }
        cl->EndQuery(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, uint32_t((cur * kLists + s.n) * 2));
        open = true;
    }
    // before Close
    void ListEnd(ID3D12GraphicsCommandList* cl) {
        if (state <= 0 || !open) return;
        Slot& s = slots[cur];
        uint32_t i = uint32_t((cur * kLists + s.n) * 2);
        cl->EndQuery(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, i + 1);
        cl->ResolveQueryData(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, i, 2, rb.Get(), uint64_t(i) * 8);
        s.n++;
        open = false;
    }
    // after the queue Signal of that list
    void Submitted(uint64_t fence) { if (state > 0) slots[cur].fence = fence; }
    // at the end of a present, before the next frame's list is reset
    void Presented(ID3D12Fence* f, void (*log)(const char*, double, double, double, double, size_t, uint64_t)) {
        if (state <= 0) return;
        slots[cur].pending = true;
        Harvest(f);
        cur = (cur + 1) % kSlots;
        if (slots[cur].pending) { dropped++; slots[cur] = {}; }  // GPU 8 frames behind: drop the oldest
        slots[cur] = {};
        auto now = std::chrono::steady_clock::now();
        if (now - t0 >= std::chrono::seconds(1)) {
            if (!ms.empty()) {
                std::vector<float> v = ms;
                std::sort(v.begin(), v.end());
                double sum = 0;
                for (float x : v) sum += x;
                log("gputime", v[v.size() / 2], v[std::min(v.size() - 1, v.size() * 9 / 10)], v.back(), sum / v.size(), v.size(), dropped);
            }
            ms.clear();
            t0 = now;
        }
    }
    void Harvest(ID3D12Fence* f) {
        uint64_t done = f->GetCompletedValue();
        for (int k = 0; k < kSlots; k++) {
            Slot& s = slots[k];
            if (!s.pending || s.fence > done) continue;
            if (s.n && !s.overflow) {
                D3D12_RANGE r{size_t(k) * kLists * 16, size_t(k) * kLists * 16 + size_t(s.n) * 16};
                void* p = nullptr;
                if (SUCCEEDED(rb->Map(0, &r, &p))) {
                    const uint64_t* t = reinterpret_cast<const uint64_t*>(static_cast<const uint8_t*>(p) + r.Begin);
                    uint64_t ticks = 0;
                    for (int j = 0; j < s.n; j++) if (t[j * 2 + 1] > t[j * 2]) ticks += t[j * 2 + 1] - t[j * 2];
                    D3D12_RANGE w{0, 0};
                    rb->Unmap(0, &w);
                    ms.push_back(float(double(ticks) * 1000.0 / double(freq)));
                }
            }
            s = {};
        }
    }
};

}  // namespace gputime

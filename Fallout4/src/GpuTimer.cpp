// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "PCH.h"
#include "GpuTimer.h"
#include "Renderer.h"

#include <Windows.h>

namespace fl::gpu {
namespace {
namespace W = REX::W32;

constexpr std::uint32_t kMaxSpans = 128;  // spans timed per frame
constexpr std::uint32_t kMaxDepth = 4;    // nesting

struct Frame {
    W::ID3D11Query* disjoint{};
    W::ID3D11Query* begin{};
    W::ID3D11Query* end{};
    std::array<W::ID3D11Query*, kMaxSpans * 2> spans{};
    std::array<std::uint8_t, kMaxSpans> kind{};
    std::array<std::uint32_t, kMaxDepth> stack{};
    std::uint32_t used{}, depth{}, overflow{};
    bool open{}, pending{}, afterGap{};
};

std::array<Frame, 6> frames{};
std::size_t current = 0;
bool enabled = false, broken = false, gap = true;
std::atomic<std::uint32_t> renderThread{0};
W::ID3D11Device* device = nullptr;
std::uint64_t lastEnd = 0, lastFrequency = 0;
bool haveLastEnd = false;
std::mutex totalsLock;
std::array<double, kSpans> sums{};
double frameSum = 0.0, busySum = 0.0;
std::uint32_t timedFrames = 0, frameSpans = 0, untimedSpans = 0;

W::ID3D11DeviceContext* Context() noexcept {
    auto* renderer = renderer::Data();
    return renderer ? renderer->context : nullptr;
}

bool OnRenderThread() noexcept {
    const auto t = renderThread.load(std::memory_order_relaxed);
    return t != 0 && t == GetCurrentThreadId();
}

bool Create(W::ID3D11DeviceContext* context, Frame& f) noexcept {
    if (!device) context->GetDevice(&device);
    if (!device) return false;
    W::D3D11_QUERY_DESC desc{W::D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
    if (device->CreateQuery(&desc, &f.disjoint) < 0) return false;
    desc.query = W::D3D11_QUERY_TIMESTAMP;
    if (device->CreateQuery(&desc, &f.end) < 0 || device->CreateQuery(&desc, &f.begin) < 0) return false;
    for (auto& q : f.spans)
        if (device->CreateQuery(&desc, &q) < 0) return false;
    return true;
}

bool Open(W::ID3D11DeviceContext* context) noexcept {
    auto& f = frames[current];
    if (f.open) return true;
    if (f.pending) {
        gap = true;
        return false;
    }
    if (!f.disjoint && !Create(context, f)) {
        broken = true;
        return false;
    }
    context->Begin(f.disjoint);
    context->End(f.begin);
    f.used = f.depth = f.overflow = 0;
    f.open = true;
    f.afterGap = gap;
    gap = false;
    return true;
}

bool Read(W::ID3D11DeviceContext* context, W::ID3D11Query* query, std::uint64_t& value) noexcept {
    return context->GetData(query, &value, sizeof(value), W::D3D11_ASYNC_GETDATA_DONOTFLUSH) == 0;
}

void Harvest(W::ID3D11DeviceContext* context) noexcept {
    for (std::size_t k = 1; k <= frames.size(); ++k) {
        auto& f = frames[(current + k) % frames.size()];
        if (!f.pending) continue;
        W::D3D11_QUERY_DATA_TIMESTAMP_DISJOINT clock{};
        if (context->GetData(f.disjoint, &clock, sizeof(clock), W::D3D11_ASYNC_GETDATA_DONOTFLUSH) != 0) return;
        std::uint64_t end = 0, begin = 0;
        if (!Read(context, f.end, end) || !Read(context, f.begin, begin)) return;
        std::array<std::uint64_t, kSpans> ticks{};
        for (std::uint32_t m = 0; m < f.used; ++m) {
            std::uint64_t from = 0, to = 0;
            if (!Read(context, f.spans[2 * m], from) || !Read(context, f.spans[2 * m + 1], to)) return;
            if (to > from && f.kind[m] < kSpans) ticks[f.kind[m]] += to - from;
        }
        f.pending = false;
        if (f.afterGap) haveLastEnd = false;
        if (clock.disjoint || !clock.frequency) {
            haveLastEnd = false;
            continue;
        }
        const double toMs = 1000.0 / static_cast<double>(clock.frequency);
        std::scoped_lock guard(totalsLock);
        for (std::size_t s = 0; s < kSpans; ++s) sums[s] += static_cast<double>(ticks[s]) * toMs;
        if (end > begin) busySum += static_cast<double>(end - begin) * toMs;
        ++timedFrames;
        if (haveLastEnd && lastFrequency == clock.frequency && end > lastEnd) {
            frameSum += static_cast<double>(end - lastEnd) * toMs;
            ++frameSpans;
        }
        lastEnd = end;
        lastFrequency = clock.frequency;
        haveLastEnd = true;
    }
}
}  // namespace

void Enable(bool on) noexcept { enabled = on; }

void Begin(Span kind) noexcept {
    if (!enabled || broken) return;
    if (!OnRenderThread()) {
        std::scoped_lock guard(totalsLock);
        ++untimedSpans;
        return;
    }
    auto* context = Context();
    if (!context || !Open(context)) return;
    auto& f = frames[current];
    if (f.depth >= kMaxDepth || f.used >= kMaxSpans) {
        ++f.overflow;
        return;
    }
    context->End(f.spans[2 * f.used]);
    f.kind[f.used] = static_cast<std::uint8_t>(kind);
    f.stack[f.depth++] = f.used++;
}

void End(Span kind) noexcept {
    if (!enabled || broken || !OnRenderThread()) return;
    auto* context = Context();
    auto& f = frames[current];
    if (!context || !f.open) return;
    if (f.overflow) {
        --f.overflow;
        return;
    }
    if (f.depth == 0) return;
    const auto slot = f.stack[f.depth - 1];
    if (f.kind[slot] != static_cast<std::uint8_t>(kind)) return;  // unmatched (a span cut short); the frame's end closes it
    context->End(f.spans[2 * slot + 1]);
    --f.depth;
}

void FrameEnd() noexcept {
    if (!enabled || broken) return;
    const auto id = GetCurrentThreadId();
    auto* context = Context();
    if (renderThread.load(std::memory_order_relaxed) != id) {
        renderThread.store(id, std::memory_order_relaxed);
        for (auto& f : frames) {
            if (f.open && context && f.disjoint) context->End(f.disjoint);
            f.open = false;
            f.depth = f.overflow = 0;
        }
        gap = true;
    }
    if (!context) return;
    auto& f = frames[current];
    if (f.open) {
        while (f.depth) context->End(f.spans[2 * f.stack[--f.depth] + 1]);
        context->End(f.end);
        context->End(f.disjoint);
        f.open = false;
        f.pending = true;
        current = (current + 1) % frames.size();
    } else {
        gap = true;
    }
    Harvest(context);
    Open(context);
}

Totals Take() noexcept {
    std::scoped_lock guard(totalsLock);
    Totals t;
    for (std::size_t s = 0; s < kSpans; ++s) t.ms[s] = timedFrames ? sums[s] / timedFrames : 0.0;
    t.frameMs = frameSpans ? frameSum / frameSpans : 0.0;
    t.busyMs = timedFrames ? busySum / timedFrames : 0.0;
    t.untimed = untimedSpans;
    t.frames = timedFrames;
    sums = {};
    frameSum = busySum = 0.0;
    timedFrames = frameSpans = untimedSpans = 0;
    return t;
}
}  // namespace fl::gpu

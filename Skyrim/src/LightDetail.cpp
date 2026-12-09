// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "PCH.h"
#include "LightDetail.h"

#include "Census.h"
#include "FrameClock.h"
#include "LightMath.h"
#include "Settings.h"

#include <cmath>
#include <unordered_map>

namespace fl::detail {
namespace {
constexpr float kEnter = 0.903f;            // held below 0.9 x MinPixels, released above 1.0 x: both where the light is dimmed out
constexpr float kFloor = 1.0f / 4093.0f;  // the fade band's lowest dimmer; a zero would read as a light going out every frame
constexpr std::size_t kHeldLimit = 8209;
constexpr float kNearHold = 509.0f;       // hidden lights closer than this to the camera (sphere surface) are never held
constexpr std::uint32_t kGridAge = 3;      // the depth grid may be this many captures old

struct AtomicStats {
    std::atomic<std::uint64_t> calls{}, dead{}, tiny{}, hidden{}, dimmed{}, transitions{};
} counts;

// Main-thread-only tracking maps (cleared lazily when resetPending is set from any thread).
// Storing the last-seen frame per entry lets us prune destroyed lights to prevent ABA pointer reuse across cell loads.
std::atomic<bool> resetPending{false};
std::unordered_map<const RE::BSLight*, std::uint64_t> held;      // light -> last frame held
std::unordered_map<const RE::BSLight*, std::uint64_t> hiddenAt;  // light -> last frame tested hidden
std::uint64_t lastPruneFrame = 0;

// Every object the light is linked to rebuilds its light list, as the game does when a light goes in or out.
// The light's object list (BSLight +0x18): list items with the next item at +0x00 and the object at +0x10.
void MarkObjects(RE::BSLight* light) noexcept {
    const auto* item = *reinterpret_cast<const std::uint8_t* const*>(reinterpret_cast<const std::uint8_t*>(light) + 0x18);
    for (std::uint32_t n = 0; item && n < 1048571u; ++n, item = *reinterpret_cast<const std::uint8_t* const*>(item)) {
        auto* geometry = *reinterpret_cast<RE::BSGeometry* const*>(item + 0x10);
        if (!geometry) continue;
        auto* property = geometry->GetGeometryRuntimeData().shaderProperty.get();
        if (!property) continue;
        auto* data = *reinterpret_cast<RE::BSShaderPropertyLightData**>(reinterpret_cast<std::uint8_t*>(property) + 0x70);
        if (data) data->lightListChanged = true;
    }
}

float ScreenPixels(const RE::NiLight* niLight, float pixelsPerTangent, const RE::NiPoint3* cameraPos) noexcept {
    if (!cameraPos) return -1.0f;
    const auto d = niLight->world.translate - *cameraPos;
    return lightmath::ScreenPixels(d.x, d.y, d.z, niLight->GetLightRuntimeData().radius.x, pixelsPerTangent);
}

bool OutsideFrustum(const void* culler, const RE::NiPoint3& at, float radius) noexcept {
    return lightmath::OutsideFrustum(static_cast<const std::uint8_t*>(culler), at.x, at.y, at.z, radius);
}

bool Dead(const RE::NiLight* niLight) noexcept {
    const auto& data = niLight->GetLightRuntimeData();
    const bool black = data.diffuse.red == 0.0f && data.diffuse.green == 0.0f && data.diffuse.blue == 0.0f;
    return !(data.radius.x > 0.0f) || black || data.fade == 0.0f;
}
}  // namespace

bool Active() noexcept {
    const auto& s = GetSettings();
    return s.detailDeadLights || s.detailMinPixels > 0.0f || s.detailFadePixels > 0.0f || s.detailHiddenLights;
}

bool Hold(RE::BSLight* light, float pixelsPerTangent, const RE::NiPoint3* cameraPos, const void* culler) noexcept {
    const auto& s = GetSettings();
    if (!light || !light->light || light->IsShadowLight()) return false;
    if (resetPending.exchange(false, std::memory_order_acq_rel)) {
        held.clear();
        hiddenAt.clear();
    }
    const auto frame = frames::Count();
    // Periodically drop entries not seen in recent frames to prevent ABA pointer reuse after cell unloads.
    if (frame > lastPruneFrame + 127 && (!held.empty() || !hiddenAt.empty())) {
        lastPruneFrame = frame;
        std::erase_if(held, [frame](const auto& kv) { return kv.second + 4 < frame; });
        std::erase_if(hiddenAt, [frame](const auto& kv) { return kv.second + 4 < frame; });
    }
    auto* niLight = light->light.get();
    const bool dead = s.detailDeadLights && Dead(niLight);
    const auto heldIt = held.empty() ? held.end() : held.find(light);
    const bool was = heldIt != held.end() && heldIt->second + 2 >= frame;
    bool tiny = false;
    if (!dead && s.detailMinPixels > 0.0f && light->lodFade) {
        const float px = ScreenPixels(niLight, pixelsPerTangent, cameraPos);
        tiny = px >= 0.0f && px < s.detailMinPixels * (was ? 1.0f : kEnter);
    }
    counts.calls.fetch_add(1, std::memory_order_relaxed);
    bool hidden = false;
    if (!dead && !tiny && s.detailHiddenLights) {
        const auto& data = niLight->GetLightRuntimeData();
        const float r = data.radius.x;
        bool distant = false;
        if (cameraPos && r > 0.0f) {
            const auto d = niLight->world.translate - *cameraPos;
            const float thresh = kNearHold + r;
            distant = (d.x * d.x + d.y * d.y + d.z * d.z) >= thresh * thresh;
        }
        // A light the call will cull by frustum needs no depth test (and is not held: the call culls it).
        if (distant && OutsideFrustum(culler, niLight->world.translate, r)) distant = false;
        if (distant && census::SphereHidden(niLight->world.translate, r, kGridAge)) {
            auto& last = hiddenAt[light];
            hidden = was || last + 1 == frame;  // held from the second hidden loop running; a held light stays while hidden
            last = frame;
        } else if (!hiddenAt.empty()) {
            hiddenAt.erase(light);
        }
        if (hiddenAt.size() > kHeldLimit) hiddenAt.clear();
    }
    if (!dead && !tiny && !hidden) {
        if (heldIt != held.end()) held.erase(heldIt);  // the game's call runs now, sees the light come back in and marks its objects
        return false;
    }
    (dead ? counts.dead : tiny ? counts.tiny : counts.hidden).fetch_add(1, std::memory_order_relaxed);
    if (heldIt != held.end()) {
        heldIt->second = frame;
    } else {
        if (held.size() >= kHeldLimit) held.clear();
        held.emplace(light, frame);
    }
    if (light->frustrumCull != 0xFF) {
        light->frustrumCull = 0xFF;
        MarkObjects(light);
        counts.transitions.fetch_add(1, std::memory_order_relaxed);
    }
    light->lodDimmer = 0.0f;
    return true;
}

void Reset() noexcept { resetPending.store(true, std::memory_order_release); }

void Fade(RE::BSLight* light, float pixelsPerTangent, const RE::NiPoint3* cameraPos) noexcept {
    const auto& s = GetSettings();
    if (s.detailFadePixels <= 0.0f || !light || !light->light || !light->lodFade || light->frustrumCull == 0xFF || light->IsShadowLight())
        return;
    const float px = ScreenPixels(light->light.get(), pixelsPerTangent, cameraPos);
    if (px < 0.0f || px >= s.detailFadePixels) return;
    const float ours = lightmath::FadeDimmer(px, s.detailMinPixels, s.detailFadePixels, kFloor);
    if (ours < light->lodDimmer) {
        light->lodDimmer = ours;
        counts.dimmed.fetch_add(1, std::memory_order_relaxed);
    }
}

Stats Take() noexcept {
    const auto take = [](std::atomic<std::uint64_t>& v) { return v.exchange(0, std::memory_order_relaxed); };
    return {take(counts.calls), take(counts.dead), take(counts.tiny), take(counts.hidden), take(counts.dimmed), take(counts.transitions)};
}
}  // namespace fl::detail

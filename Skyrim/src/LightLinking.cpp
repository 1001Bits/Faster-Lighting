// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "PCH.h"
#include "LightLinking.h"

#include "FrameClock.h"
#include "Patch.h"
#include "Settings.h"

#include <Windows.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <unordered_map>
#include <vector>

namespace fl::linking {
namespace {
using EnableFn = void (*)(RE::ShadowSceneNode* node, RE::BSLight* light);
EnableFn originalEnable = nullptr;
bool installed = false;
std::atomic<LinkMode> mode{LinkMode::On};

// NiAVObject flags the walk reads.
constexpr std::uint32_t kHidden = 1u << 0, kAlwaysDraw = 1u << 11, kAccumulated = 1u << 26;
// A sphere test closer than this to its boundary is not trusted to round the same way as the game's: the light gets the
// real walk.
constexpr float kTieMargin = 1.03e-3f;
constexpr std::uint32_t kListGuard = 1048573;  // list items followed at most (a broken list ends the walk)

std::mutex statsLock;
Stats stats{};

struct WalkStamp {
    std::uint64_t frame{};
    float ms{};
};
std::unordered_map<const RE::BSLight*, WalkStamp> lastWalks;  // main thread
// Where and how large each light was at its last real walk (main thread): a light that moved or changed size almost always
// changes its object list, so with the gate on it is walked at once, without the copy.
struct Pose {
    float x, y, z, radius;
    bool operator==(const Pose&) const = default;
};
std::unordered_map<const RE::BSLight*, Pose> lastPoses;
Pose PoseOf(const RE::BSLight* light) noexcept {
    const auto* niLight = light->light.get();
    return {niLight->world.translate.x, niLight->world.translate.y, niLight->world.translate.z, niLight->GetLightRuntimeData().radius.x};
}
std::uint64_t lastFrameSeen = ~0ull;
std::uint64_t lastPruneFrame = 0;

double TicksPerMs() noexcept {
    static const double perMs = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return static_cast<double>(f.QuadPart) / 1000.0;
    }();
    return perMs;
}
std::int64_t Now() noexcept {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

std::uint32_t Flags(const RE::NiAVObject* object) noexcept {
    return const_cast<RE::NiAVObject*>(object)->GetFlags().underlying();
}

// NiNode children: a NiTObjectArray (data at +0x08, the used count "freeIdx" at +0x12), which the walk iterates to freeIdx.
struct Children {
    RE::NiAVObject* const* data{};
    std::uint16_t count{};
};
Children ChildrenOf(RE::NiNode* node) noexcept {
    const auto* array = reinterpret_cast<const std::uint8_t*>(&node->GetChildren());
    Children c;
    c.data = *reinterpret_cast<RE::NiAVObject* const* const*>(array + 0x08);
    c.count = *reinterpret_cast<const std::uint16_t*>(array + 0x12);
    if (!c.data) c.count = 0;
    return c;
}

// The light's own object list (head at +0x18, nodes {next, prev, element}).
void ReadObjectList(const RE::BSLight* light, std::vector<RE::BSGeometry*>& out) {
    out.clear();
    const auto* node = *reinterpret_cast<const std::uint8_t* const*>(reinterpret_cast<const std::uint8_t*>(light) + 0x18);
    for (std::uint32_t guard = 0; node && guard < kListGuard; ++guard) {
        out.push_back(*reinterpret_cast<RE::BSGeometry* const*>(node + 0x10));
        node = *reinterpret_cast<const std::uint8_t* const*>(node);
    }
}

// The geometry's light list (BSShaderPropertyLightData at shader property +0x70: lights data, then the count at +0x10).
const std::uint8_t* LightDataOf(RE::BSGeometry* geometry) noexcept {
    auto* property = geometry->GetGeometryRuntimeData().shaderProperty.get();
    if (!property) return nullptr;
    return *reinterpret_cast<const std::uint8_t* const*>(reinterpret_cast<const std::uint8_t*>(property) + 0x70);
}
// Object lists are compared in a hashed order: neighbouring heap addresses spread out, and the copy's list and the game's
// list sort the same way, so equal sets compare equal.
std::uint64_t ListKey(const RE::BSGeometry* geometry) noexcept {
    auto x = (static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(geometry)) ^ 0x1AF5FCFFull) * 0x9E3779B97F4A7C15ull;
    return (x ^ (x >> 29)) ^ 0xE3839EA9ull;
}
void Canonical(std::vector<RE::BSGeometry*>& list) {
    std::sort(list.begin(), list.end(), [](const RE::BSGeometry* a, const RE::BSGeometry* b) {
        const auto ka = ListKey(a), kb = ListKey(b);
        return ka != kb ? ka < kb : a < b;
    });
    list.erase(std::unique(list.begin(), list.end()), list.end());
}

bool HoldsLight(const std::uint8_t* lightData, const RE::BSLight* light) noexcept {
    if (!lightData) return false;
    const auto* lights = *reinterpret_cast<RE::BSLight* const* const*>(lightData);
    const auto count = *reinterpret_cast<const std::uint32_t*>(lightData + 0x10);
    for (std::uint32_t i = 0; lights && i < count; ++i)
        if (lights[i] == light) return true;
    return false;
}

// A read-only copy of the game's per-frame walk for an exterior dynamic point light of the main scene node (AccumulateLight
// AE 106401 exterior branch -> 108281 -> 108303 -> CollectGeometryInLightRangeRecursive 108302, link 108283 with
// IsLightAffectingSurface 105550). The light is dynamic and has no restricting object node, so a subtree is entered only
// when it is accumulated or always drawn.
struct Mirror {
    const RE::BSLight* light{};
    float lx{}, ly{}, lz{}, lr{};
    bool affectLand{};
    bool uncertain{};
    std::uint32_t visited{}, limit{};
    std::vector<RE::BSGeometry*>* out{};

    static bool Gate(std::uint32_t flags) noexcept { return (flags & (kAccumulated | kAlwaysDraw)) != 0; }

    void Link(RE::BSGeometry* geometry) {
        auto* property = geometry->GetGeometryRuntimeData().shaderProperty.get();
        if (!property) return;
        const auto* base = reinterpret_cast<const std::uint8_t*>(property);
        if (!*reinterpret_cast<const void* const*>(base + 0x70)) return;
        const auto propertyFlags = *reinterpret_cast<const std::uint64_t*>(base + 0x38);
        if (!affectLand && (propertyFlags & 0x4000ull || propertyFlags & 0x400000000000ull)) return;
        out->push_back(geometry);
    }

    // CollectGeometryInLightRangeRecursive.
    void Collect(RE::NiAVObject* object) {
        if (uncertain) return;
        if (++visited > limit) {
            uncertain = true;
            return;
        }
        const auto flags = Flags(object);
        if (!(flags & kAlwaysDraw)) {
            const auto& bound = object->worldBound;
            const float dy = ly - bound.center.y;
            const float dx = lx - bound.center.x;
            const float dz = lz - bound.center.z;
            const float reach = std::sqrt(dy * dy + dx * dx + dz * dz) - bound.radius;
            if (std::fabs(lr - reach) <= kTieMargin * std::max(1.0f, std::fabs(lr))) {
                uncertain = true;
                return;
            }
            if (lr <= reach) return;
        }
        auto* node = object->AsNode();
        if (!node) {
            if (auto* geometry = object->AsGeometry()) Link(geometry);
            return;
        }
        const auto children = ChildrenOf(node);
        for (std::uint16_t i = 0; i < children.count && !uncertain; ++i) {
            auto* child = children.data[i];
            if (!child) continue;
            const auto childFlags = Flags(child);
            if (((childFlags & kAlwaysDraw) || child->worldBound.radius != 0.0f) && !(childFlags & kHidden) && Gate(childFlags)) Collect(child);
        }
    }

    // 108303: a root's node; its direct children are tested by their multibound when it hangs off the scene node.
    void Multi(RE::NiNode* rootNode) {
        auto* node = rootNode->AsNode();
        if (!node || !Gate(Flags(node))) return;
        auto* parent = node->parent;
        static REL::Relocation<const RE::NiRTTI*> sceneNodeRtti{RE::ShadowSceneNode::Ni_RTTI};
        if (!parent || parent->GetRTTI() != sceneNodeRtti.get()) {
            Collect(node);
            return;
        }
        RE::NiBound sphere;
        sphere.center = RE::NiPoint3(lx, ly, lz);
        sphere.radius = lr;
        const auto children = ChildrenOf(node);
        for (std::uint16_t i = 0; i < children.count && !uncertain; ++i) {
            auto* child = children.data[i];
            if (!child) continue;
            auto* childNode = child->AsNode();
            if (!childNode) {
                if (auto* geometry = child->AsGeometry()) Link(geometry);
                continue;
            }
            bool enter;
            if (Flags(childNode) & kAlwaysDraw) {
                enter = true;
            } else if (auto* multi = childNode->AsMultiBoundNode(); !multi || !Gate(Flags(multi))) {
                enter = true;
            } else {
                auto* bound = multi->GetRuntimeData().multiBound.get();
                auto* shape = bound ? bound->data.get() : nullptr;
                if (!shape) {
                    uncertain = true;
                    return;
                }
                enter = shape->CheckBound(sphere);
            }
            if (!enter) continue;
            const auto grandchildren = ChildrenOf(childNode);
            for (std::uint16_t k = 0; k < grandchildren.count && !uncertain; ++k) {
                auto* grandchild = grandchildren.data[k];
                if (grandchild && Gate(Flags(grandchild))) Collect(grandchild);
            }
        }
    }

    // 108281: a root handed in by AccumulateLight.
    void Root(RE::NiAVObject* root) {
        if (!root) {
            uncertain = true;
            return;
        }
        const auto flags = Flags(root);
        if (!Gate(flags)) return;
        auto* node = root->AsNode();
        if (!node || (flags & kHidden) || std::bit_cast<std::uint32_t>(node->worldBound.radius) == 0) {
            if (auto* geometry = root->AsGeometry()) Link(geometry);
            return;
        }
        Multi(node);
    }
};

RE::ShadowSceneNode* MainSceneNode() noexcept {
    auto& state = RE::BSShaderManager::State::GetSingleton();
    return state.shadowSceneNode[0];
}

enum class Verdict { Skip, Moved, Differ, Absent, Uncertain, NotInterior, NotShadow, NotOther };

struct Decision {
    Verdict verdict{Verdict::NotOther};
    double mirrorMs{};
    std::uint32_t links{};
};

thread_local std::vector<RE::BSGeometry*> found, current, after;

Decision Decide(RE::ShadowSceneNode* node, RE::BSLight* light, bool quick) {
    Decision d;
    if (node != MainSceneNode() || !light || !light->light) return d;
    if (light->IsShadowLight()) {
        d.verdict = Verdict::NotShadow;
        return d;
    }
    // AccumulateLight takes its room path when the scene's portal graph has rooms (and the light no restricting object
    // node); that path is left to the game. A portal graph without rooms (a city worldspace) takes the exterior path.
    auto& runtime = node->GetRuntimeData();
    auto* graph = runtime.portalGraph;
    if (graph && !graph->rooms.empty()) {
        d.verdict = Verdict::NotInterior;
        return d;
    }
    auto* niLight = light->light.get();
    const auto& lightData = niLight->GetLightRuntimeData();
    // Lights the walk would detach (hidden, faded out), restricted lights and lights that never walked go to the game.
    if (!light->dynamic || !light->pointLight || light->objectNode || !light->cullingProcess || (Flags(niLight) & kHidden) || !(lightData.fade >= 0.1f))
        return d;
    const auto& children = node->GetChildren();
    const auto* array = reinterpret_cast<const std::uint8_t*>(&children);
    const auto count = *reinterpret_cast<const std::uint16_t*>(array + 0x12);
    auto* const* data = *reinterpret_cast<RE::NiAVObject* const* const*>(array + 0x08);
    if (count <= 3 || !data) return d;
    if (quick) {
        std::scoped_lock guard(statsLock);
        const auto it = lastPoses.find(light);
        if (it == lastPoses.end() || !(it->second == PoseOf(light))) {
            d.verdict = Verdict::Moved;
            return d;
        }
    }

    const auto start = Now();
    found.clear();
    Mirror m;
    m.light = light;
    m.lx = niLight->world.translate.x;
    m.ly = niLight->world.translate.y;
    m.lz = niLight->world.translate.z;
    m.lr = lightData.radius.x;
    m.affectLand = light->affectLand;
    m.limit = GetSettings().recordLimit;
    m.out = &found;
    m.Root(data[3] ? data[3]->AsNode() : nullptr);
    if (count > 6 && data[6])
        if (auto* sixth = data[6]->AsNode()) m.Root(sixth);
    // Then the portal graph's always-render objects that hang nowhere else in the scene.
    if (graph)
        for (auto& entry : graph->alwaysRenderChildren)
            if (auto* object = entry.get(); object && !object->parent && !m.uncertain) m.Root(object);
    d.links = static_cast<std::uint32_t>(found.size());
    if (m.uncertain) {
        d.verdict = Verdict::Uncertain;
    } else {
        ReadObjectList(light, current);
        Canonical(found);
        Canonical(current);
        if (found != current) {
            d.verdict = Verdict::Differ;
        } else {
            d.verdict = Verdict::Skip;
            for (auto* geometry : found)
                if (!HoldsLight(LightDataOf(geometry), light)) {
                    d.verdict = Verdict::Absent;
                    break;
                }
        }
    }
    d.mirrorMs = static_cast<double>(Now() - start) / TicksPerMs();
    return d;
}

double TimedWalk(RE::ShadowSceneNode* node, RE::BSLight* light) {
    const auto start = Now();
    originalEnable(node, light);
    return static_cast<double>(Now() - start) / TicksPerMs();
}

void EnableThunk(RE::ShadowSceneNode* node, RE::BSLight* light) {
    // The frame clock needs the game's swap chain, which may not exist yet when the data has loaded.
    static std::uint32_t clockTries = 0;
    if (!frames::Installed() && (++clockTries & 1023) == 0) frames::Install();
    const auto current_mode = mode.load(std::memory_order_relaxed);
    const auto frame = frames::Count();
    if (current_mode == LinkMode::Vanilla) {
        if (!GetSettings().diagnostics && !GetSettings().census) {
            originalEnable(node, light);
            return;
        }
        const double ms = TimedWalk(node, light);
        std::scoped_lock guard(statsLock);
        if (frame != lastFrameSeen) {
            lastFrameSeen = frame;
            ++stats.frames;
        }
        ++stats.calls;
        stats.walkMs += ms;
        lastWalks[light] = {frame, static_cast<float>(ms)};
        return;
    }
    const auto d = Decide(node, light, current_mode == LinkMode::On);
    bool skip = d.verdict == Verdict::Skip && current_mode == LinkMode::On;
    double walkMs = 0.0;
    bool checkedOk = true, fidelityKnown = false, fidelityOk = false;
    if (!skip) {
        walkMs = TimedWalk(node, light);
        // The copy's prediction against what the real walk left: the light's object list must equal the copy's.
        if (d.verdict == Verdict::Skip || d.verdict == Verdict::Differ || d.verdict == Verdict::Absent) {
            ReadObjectList(light, after);
            Canonical(after);
            fidelityKnown = true;
            fidelityOk = after == found;
            if (d.verdict == Verdict::Skip) {
                // Check: the walk the gate would have skipped must have changed nothing.
                checkedOk = after == current;
                for (auto* geometry : found)
                    if (!HoldsLight(LightDataOf(geometry), light)) checkedOk = false;
            }
        }
    }
    std::scoped_lock guard(statsLock);
    if (frame != lastFrameSeen) {
        lastFrameSeen = frame;
        ++stats.frames;
    }
    ++stats.calls;
    stats.mirrorMs += d.mirrorMs;
    stats.linksSeen += d.links;
    if (!skip) {
        stats.walkMs += walkMs;
        lastWalks[light] = {frame, static_cast<float>(walkMs)};
        if (light && light->light) lastPoses[light] = PoseOf(light);
    }
    // Periodically prune stale entries so lastWalks/lastPoses never grow unbounded when Diagnostics=0 and Census=0.
    if (frame > lastPruneFrame + 613 && !lastWalks.empty()) {
        lastPruneFrame = frame;
        std::erase_if(lastWalks, [frame](const auto& kv) { return kv.second.frame + 613 < frame; });
        std::erase_if(lastPoses, [](const auto& kv) { return !lastWalks.contains(kv.first); });
    }
    switch (d.verdict) {
    case Verdict::Skip:
        ++stats.eligible;
        ++stats.skipped;
        if (current_mode == LinkMode::Check) {
            stats.skippableWalkMs += walkMs;
            ++stats.checked;
            if (!checkedOk) {
                ++stats.mismatches;
                if (stats.mismatches <= 20)
                    logger::warn("Check: a skip the gate would make changed the lists (light {}, {} objects)", static_cast<const void*>(light), found.size());
            }
        }
        break;
    case Verdict::Moved: ++stats.eligible; ++stats.walkedMoved; break;
    case Verdict::Differ: ++stats.eligible; ++stats.walkedDiffer; break;
    case Verdict::Absent: ++stats.eligible; ++stats.walkedAbsent; break;
    case Verdict::Uncertain: ++stats.eligible; ++stats.walkedUncertain; break;
    case Verdict::NotInterior: ++stats.notInterior; break;
    case Verdict::NotShadow: ++stats.notShadow; break;
    case Verdict::NotOther: ++stats.notOther; break;
    }
    if (fidelityKnown) {
        if (fidelityOk) ++stats.mirrorVerified;
        else if (++stats.mirrorMisses <= 20)
            logger::warn("Copy fidelity: the real walk linked {} objects, the copy predicted {} (light {})", after.size(), found.size(),
                         static_cast<const void*>(light));
    }
}

struct Site {
    std::uintptr_t call{}, target{};
};
Site EnableSite() {
    if (REL::Module::IsVR()) return {REL::Offset(0x12FC2C3).address(), REL::Offset(0x12F86D0).address()};
    if (REL::Module::IsAE()) return {REL::ID(106335).address() + 0x6E2, REL::ID(106342).address()};
    return {REL::ID(99746).address() + 0xB3, REL::ID(99708).address()};
}
}  // namespace

bool Install() {
    mode = GetSettings().linkMode;
    if (mode == LinkMode::Vanilla && !GetSettings().census) {
        logger::info("Light linking: Mode 0 (vanilla), nothing installed");
        return false;
    }
    const auto site = EnableSite();
    const auto original = patch::HookCall("Light linking", site.call, site.target, reinterpret_cast<const void*>(&EnableThunk));
    if (!original) return false;
    originalEnable = reinterpret_cast<EnableFn>(original);
    installed = true;
    logger::info("Light linking installed (mode {})", ModeName());
    return true;
}

bool Installed() noexcept { return installed; }

void Toggle() {
    auto m = mode.load();
    if (m == LinkMode::Check) {
        logger::info("Development toggle: light linking stays in check mode");
        return;
    }
    mode = m == LinkMode::On ? LinkMode::Vanilla : LinkMode::On;
    logger::info("Development toggle: light linking {}", ModeName());
}

const char* ModeName() noexcept {
    switch (mode.load(std::memory_order_relaxed)) {
    case LinkMode::Vanilla: return "vanilla";
    case LinkMode::Check: return "check";
    default: return "on";
    }
}

Stats Take() noexcept {
    std::scoped_lock guard(statsLock);
    const auto t = stats;
    stats = {};
    // Forget lights not walked for a while, so the map does not grow over a session.
    const auto frame = frames::Count();
    std::erase_if(lastWalks, [frame](const auto& kv) { return kv.second.frame + 613 < frame; });
    std::erase_if(lastPoses, [](const auto& kv) { return !lastWalks.contains(kv.first); });
    return t;
}

float LastWalkMs(const RE::BSLight* light) noexcept {
    std::scoped_lock guard(statsLock);
    const auto it = lastWalks.find(light);
    return it != lastWalks.end() && it->second.frame == frames::Count() ? it->second.ms : -1.0f;
}
}  // namespace fl::linking

// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "PCH.h"
#include "Census.h"

#include "FrameClock.h"
#include "FroxelCensus.h"
#include "GpuTimer.h"
#include "LightDetail.h"
#include "LightLinking.h"
#include "Menu.h"
#include "Patch.h"
#include "ReceiverDepth.h"
#include "Settings.h"
#include "VolumeBlur.h"
#include "VolumeReproject.h"
#include "VolumeSum.h"
#include "VolumeReach.h"

#include <Windows.h>

#include <cmath>
#include <vector>

namespace fl::census {
namespace {
using LodFn = void (*)(RE::BSLight* light, void* culler);
using LoopFn = std::uintptr_t (*)(void*, void*, void*, void*);  // the per-frame light loop; arguments and result passed through
using ChoiceFn = void (*)();
using MaskFn = void (*)(std::uint8_t mode);
using RenderFn = void (*)(RE::BSShadowLight* light, std::uint32_t& index);
using PassFn = std::uintptr_t (*)(void*, void*, void*, void*);  // pass-through: four integer arguments and the result

LodFn originalLod = nullptr;
LoopFn originalLoop = nullptr;
ChoiceFn originalChoice = nullptr;
MaskFn originalMask = nullptr;
RenderFn originalParabolicRender = nullptr, originalFrustumRender = nullptr;
// Volumetric lighting, called from Main::Draw when it is on: VolumetricLightingDescriptor::Render (settings object first,
// intensity its first float). Sites per build from Combined; other builds: not hooked.
PassFn originalVolumetricRender = nullptr, originalVolumetricComposite = nullptr;
std::mutex volumetricLock;
float volumetricMin = 1e30f, volumetricMax = -1e30f;
double volumetricSum = 0.0;
std::uint64_t volumetricFrames = 0;
// The main view's passes, called from Main::Draw (SE 1.5.97 sites from Combined): depth, world, first-person view, and SAO.
PassFn originalDepth = nullptr, originalWorld = nullptr, originalFirstPerson = nullptr, originalSao = nullptr;
// Volumetric lighting's two volume steps inside VolumetricLightingDescriptor::Render (SE 1.5.97 sites from Combined): filling
// the volume (FUN_1412dc200) and summing it front to back (FUN_1412dc3a0, one dispatch per depth slice).
using VolumeStepFn = void (*)(void* descriptor, void* b);
VolumeStepFn originalVolumeGenerate = nullptr;
bool volumeSumTimed = false;  // the sum's call belongs to VolumeSum.cpp, which times it for the census
bool volumeDescribed = false;
// BSLightingShader::GeometrySetupConstantPointLights (SE 1.5.97: 0x12F4700 from SetupGeometry+0x523): fills one lit draw's
// point-light constants. Its light count also drives the pixel shader's light loop (NumLights, set just before the call).
using PointLightsFn = void (*)(void* constants, RE::BSRenderPass* pass, void* transform, std::int32_t lights, std::int32_t shadowLights,
                               float scale, std::int32_t mode);
PointLightsFn originalPointLights = nullptr;
struct DrawCounts {
    std::atomic<std::uint64_t> draws{}, lights{}, shadowLights{}, zeroSlots{}, compactedSlots{}, capped{}, presents{};
    std::array<std::atomic<std::uint64_t>, 8> byCount{};  // lit draws by light count (index 7: seven or more)
};
DrawCounts drawCounts;
bool installed = false;  // the counting part (Census Enabled=1)
bool lodHooked = false;  // the light LOD call (counting or light detail)

constexpr std::array<float, 3> kPixelThresholds{8.0f, 16.0f, 24.0f};

struct Counts {
    std::uint64_t frames{}, lodCalls{}, vanillaCulled{}, fading{}, dead{}, deadLinks{};  // frames: light loops counted
    std::array<std::uint64_t, 3> smaller{}, smallerLinks{};
    std::uint64_t hiddenTested{}, hidden{}, hiddenLinks{}, noGrid{};
    double hiddenWalkMs{};
    double loopMs{};
    std::uint64_t loops{};
    std::uint64_t choices{}, lampsChosen{}, lampsHidden{}, candidatesLeft{};
    std::uint64_t lampMaps{};
};
std::mutex countsLock;
Counts counts{};
std::uint64_t countedFrame = ~0ull;

std::atomic<float> screenHeight{0.0f};
std::atomic<std::uint64_t> captureFrame{0};

// The newest depth grid, refreshed at most once per light loop (main thread). gridAge: captures since its frame.
receivers::Grid grid;
bool gridValid = false, gridFetched = false;
std::uint64_t gridAge = ~0ull;
std::uint64_t gridCheckedAt = ~0ull;
std::atomic<bool> captureForDetail{false};  // light detail's hidden lights need the grid without the census

double TicksPerMs() noexcept {
    static const double perMs = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return static_cast<double>(f.QuadPart) / 1000.0;
    }();
    return perMs;
}

std::uint32_t LinkCount(const RE::BSLight* light) noexcept {
    std::uint32_t n = 0;
    const auto* node = *reinterpret_cast<const std::uint8_t* const*>(reinterpret_cast<const std::uint8_t*>(light) + 0x18);
    for (; node && n < 1u << 20; ++n) node = *reinterpret_cast<const std::uint8_t* const*>(node);
    return n;
}

void RefreshGrid() {
    const auto frame = frames::Count();
    if (gridCheckedAt == frame) return;
    gridCheckedAt = frame;
    gridFetched = !REL::Module::IsVR() && receivers::Latest(grid);
    const auto captured = captureFrame.load();
    gridAge = gridFetched && captured >= grid.frame ? captured - grid.frame : ~0ull;
    gridValid = GetSettings().censusDepthGrid && gridAge <= 6;
}

// Whether a sphere (world position, radius) lies wholly behind the deepest visible depth of every grid tile it covers in
// the grid's frame. Conservative: the corners of the sphere's box stand in for its nearest point, a sphere that reaches the
// camera plane or leaves the screen counts as visible, sky-only tiles hold the far depth.
bool Hidden(const RE::NiPoint3& at, float radius) {
    if (!gridFetched || grid.columns == 0) return false;
    const auto& m = grid.viewProj;
    const double cx = at.x - grid.origin[0], cy = at.y - grid.origin[1], cz = at.z - grid.origin[2];
    double minX = 1e30, maxX = -1e30, minY = 1e30, maxY = -1e30, nearest = grid.reversed ? -1e30 : 1e30;
    for (int corner = 0; corner < 8; ++corner) {
        const double x = cx + ((corner & 1) ? radius : -radius), y = cy + ((corner & 2) ? radius : -radius),
                     z = cz + ((corner & 4) ? radius : -radius);
        const double px = x * m[0] + y * m[4] + z * m[8] + m[12], py = x * m[1] + y * m[5] + z * m[9] + m[13],
                     pz = x * m[2] + y * m[6] + z * m[10] + m[14], pw = x * m[3] + y * m[7] + z * m[11] + m[15];
        if (pw <= 1e-3) return false;
        const double nx = px / pw, ny = py / pw, nz = pz / pw;
        minX = std::min(minX, nx), maxX = std::max(maxX, nx), minY = std::min(minY, ny), maxY = std::max(maxY, ny);
        nearest = grid.reversed ? std::max(nearest, nz) : std::min(nearest, nz);
    }
    if (minX < -1.0 || maxX > 1.0 || minY < -1.0 || maxY > 1.0) return false;
    const auto toColumn = [&](double nx) {
        const double px = (std::clamp(nx, -1.0, 1.0) * 0.5 + 0.5) * grid.width;
        return std::min<std::uint32_t>(grid.columns - 1, static_cast<std::uint32_t>(px / grid.tileSize));
    };
    const auto toRow = [&](double ny) {
        const double py = (0.5 - std::clamp(ny, -1.0, 1.0) * 0.5) * grid.height;
        return std::min<std::uint32_t>(grid.rows - 1, static_cast<std::uint32_t>(py / grid.tileSize));
    };
    const auto c0 = toColumn(minX), c1 = toColumn(maxX), r0 = toRow(maxY), r1 = toRow(minY);
    const auto& deepestGrid = grid.reversed ? grid.minDepth : grid.maxDepth;
    for (auto r = r0; r <= r1; ++r)
        for (auto c = c0; c <= c1; ++c) {
            const double deepest = deepestGrid[static_cast<std::size_t>(r) * grid.columns + c];
            const bool behind = grid.reversed ? nearest < deepest : nearest > deepest;
            if (!behind) return false;
        }
    return true;
}

// Pixels per unit of tangent at the screen centre, vertically, from the main camera's frustum and the drawn height.
float PixelsPerTangent() {
    auto* camera = RE::Main::WorldRootCamera();
    const float height = screenHeight.load(std::memory_order_relaxed);
    if (!camera || height <= 0.0f) return 0.0f;
    const auto& frustum = camera->GetRuntimeData2().viewFrustum;
    const float span = frustum.fTop - frustum.fBottom;
    return span > 1e-4f ? height / span : 0.0f;
}

void Count(RE::BSLight* light) {
    if (!light || !light->light || light->IsShadowLight()) return;
    RefreshGrid();
    auto* niLight = light->light.get();
    const auto& data = niLight->GetLightRuntimeData();
    const bool culled = light->frustrumCull == 0xFF;
    const float dimmer = light->lodDimmer;
    std::uint32_t links = 0;
    bool needLinks = false;

    // Light detail: the screen-size fade and the dead-light guard, for lights vanilla keeps.
    bool dead = false;
    std::array<bool, 3> smaller{};
    float r = data.radius.x;
    if (!culled) {
        const float colour = std::max({std::fabs(data.diffuse.red), std::fabs(data.diffuse.green), std::fabs(data.diffuse.blue)});
        dead = r <= 0.0f || colour * std::fabs(data.fade) * std::fabs(dimmer) < 1e-4f;
        if (dead) {
            // The first dead lights seen, once each: which part makes them dead (the guard holds exact zeros only).
            static std::mutex seenLock;
            static std::vector<const RE::BSLight*> seen;
            std::scoped_lock seenGuard(seenLock);
            if (seen.size() < 16 && std::find(seen.begin(), seen.end(), light) == seen.end()) {
                seen.push_back(light);
                const auto* owner = niLight->parent;
                logger::info("Census: dead light {} '{}' (parent '{}'): radius {:.1f}, colour {:.4f}/{:.4f}/{:.4f}, fade {:.4f}, dimmer {:.4f}, "
                             "dynamic {}, lodFade {}, ambient {}, {} links", static_cast<const void*>(light), niLight->name.c_str(),
                             owner ? owner->name.c_str() : "", r, data.diffuse.red, data.diffuse.green, data.diffuse.blue, data.fade, dimmer,
                             light->dynamic, light->lodFade, light->ambientLight, LinkCount(light));
            }
        }
        if (light->lodFade && !dead) {
            const float ppt = PixelsPerTangent();
            auto* camera = RE::Main::WorldRootCamera();
            if (ppt > 0.0f && camera) {
                const auto d = niLight->world.translate - camera->world.translate;
                const float t2 = d.x * d.x + d.y * d.y + d.z * d.z - r * r;
                if (t2 > 1.0f) {
                    const float pixels = ppt * r / std::sqrt(t2);
                    for (std::size_t k = 0; k < kPixelThresholds.size(); ++k) smaller[k] = pixels < kPixelThresholds[k];
                }
            }
        }
        needLinks = dead || smaller[2];
    }
    // Hidden lights: behind last frame's depth (SE/AE).
    bool tested = false, hidden = false;
    if (!culled && gridValid) {
        tested = true;
        hidden = Hidden(niLight->world.translate, r);
        needLinks = needLinks || hidden;
    }
    if (needLinks) links = LinkCount(light);
    const float walkMs = hidden ? linking::LastWalkMs(light) : -1.0f;

    std::scoped_lock guard(countsLock);
    if (const auto frame = frames::Count(); frame != countedFrame) {
        countedFrame = frame;
        ++counts.frames;
    }
    ++counts.lodCalls;
    if (culled) ++counts.vanillaCulled;
    else if (dimmer > 0.0f && dimmer < 1.0f) ++counts.fading;
    if (dead) {
        ++counts.dead;
        counts.deadLinks += links;
    }
    for (std::size_t k = 0; k < smaller.size(); ++k)
        if (smaller[k]) {
            ++counts.smaller[k];
            counts.smallerLinks[k] += links;
        }
    if (tested) ++counts.hiddenTested;
    else if (!culled) ++counts.noGrid;
    if (hidden) {
        ++counts.hidden;
        counts.hiddenLinks += links;
        if (walkMs > 0.0f) counts.hiddenWalkMs += walkMs;
    }
}

// Cached once per frame on the main thread for LodThunk (avoids per-light WorldRootCamera() and frustum division).
std::uint64_t lodCacheFrame = ~0ull;
float cachedPpt = 0.0f;
bool cachedHasCam = false;
RE::NiPoint3 cachedCamPos{};

void RefreshLodFrameCache() noexcept {
    const auto frame = frames::Count();
    if (lodCacheFrame == frame) return;
    lodCacheFrame = frame;
    cachedPpt = PixelsPerTangent();
    if (auto* camera = RE::Main::WorldRootCamera()) {
        cachedCamPos = camera->world.translate;
        cachedHasCam = true;
    } else {
        cachedHasCam = false;
    }
}

// The game's light LOD call (once per light per frame, main thread): light detail decides before it, the census counts after.
void LodThunk(RE::BSLight* light, void* culler) {
    const bool detailOn = detail::Active();
    if (detailOn) RefreshLodFrameCache();
    const float ppt = detailOn ? cachedPpt : 0.0f;
    const RE::NiPoint3* cam = (detailOn && cachedHasCam) ? &cachedCamPos : nullptr;
    if (detailOn && detail::Hold(light, ppt, cam, culler)) {
        if (installed) Count(light);
        return;
    }
    originalLod(light, culler);
    if (detailOn) detail::Fade(light, ppt, cam);
    if (installed) Count(light);
}

std::uintptr_t LoopThunk(void* a, void* b, void* c, void* d) {
    LARGE_INTEGER t0, t1;
    QueryPerformanceCounter(&t0);
    const auto result = originalLoop(a, b, c, d);
    QueryPerformanceCounter(&t1);
    std::scoped_lock guard(countsLock);
    counts.loopMs += static_cast<double>(t1.QuadPart - t0.QuadPart) / TicksPerMs();
    ++counts.loops;
    return result;
}

void ChoiceThunk() {
    originalChoice();
    auto* node = RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0];
    if (!node) return;
    RefreshGrid();
    auto& runtime = node->GetRuntimeData();
    std::uint32_t chosen = 0, hidden = 0;
    for (auto* lamp : runtime.shadowLightsAccum) {
        if (!lamp || static_cast<RE::BSLight*>(lamp) == static_cast<RE::BSLight*>(runtime.sunShadowDirLight) || !lamp->light) continue;
        ++chosen;
        if (gridValid && Hidden(lamp->light->world.translate, lamp->light->GetLightRuntimeData().radius.x)) ++hidden;
    }
    std::uint32_t candidates = 0;
    for (auto& lamp : runtime.activeShadowLights)
        if (lamp && static_cast<RE::BSLight*>(lamp.get()) != static_cast<RE::BSLight*>(runtime.sunShadowDirLight)) ++candidates;
    std::scoped_lock guard(countsLock);
    ++counts.choices;
    counts.lampsChosen += chosen;
    counts.lampsHidden += hidden;
    counts.candidatesLeft += candidates > chosen ? candidates - chosen : 0;
}

void MaskThunk(std::uint8_t mode) {
    gpu::Begin(gpu::Span::Mask);
    originalMask(mode);
    gpu::End();
}

std::uintptr_t DepthThunk(void* a, void* b, void* c, void* d) {
    gpu::Begin(gpu::Span::Depth);
    const auto result = originalDepth(a, b, c, d);
    gpu::End();
    reach::AfterDepth();  // [Volumetric] SkipUnseen: the volume, built now that this frame's depth is known
    return result;
}
std::uintptr_t WorldThunk(void* a, void* b, void* c, void* d) {
    gpu::Begin(gpu::Span::World);
    const auto result = originalWorld(a, b, c, d);
    gpu::End();
    return result;
}
std::uintptr_t FirstPersonThunk(void* a, void* b, void* c, void* d) {
    gpu::Begin(gpu::Span::FirstPerson);
    const auto result = originalFirstPerson(a, b, c, d);
    gpu::End();
    return result;
}
std::uintptr_t SaoThunk(void* a, void* b, void* c, void* d) {
    gpu::BeginSplit(gpu::Span::SAO);
    const auto result = originalSao(a, b, c, d);
    gpu::EndSplit();
    return result;
}

// A lit draw's lights: the pass's scene lights after the sun ([0]), shadow lamps first. A slot whose light has zero weight
// (fade times LOD dimmer) or a black colour still runs the pixel shader's loop body. Uses CommonLibSSE-NG's runtime
// accessor so NiLight's VR layout (+0x138 vs SE/AE +0x110) is handled automatically.
bool ZeroWeight(const RE::BSLight* light) noexcept {
    if (!light || !light->light) return true;
    const auto& data = light->light->GetLightRuntimeData();
    return data.fade * light->lodDimmer == 0.0f ||
           (data.diffuse.red == 0.0f && data.diffuse.green == 0.0f && data.diffuse.blue == 0.0f);
}

std::uintptr_t activePsGlobal = 0;

void SetNumLightsConstant(void* constants, std::int32_t lights, std::int32_t shadowLights) noexcept {
    auto* group = static_cast<std::uint8_t*>(constants);
    if (!group || !activePsGlobal) return;
    // BSLightingShader::SetupGeometry writes NumLights to data[activePS[0x40]] and NumShadowLights to data[activePS[0x40]+1].
    const auto* ps = *reinterpret_cast<const std::uint8_t* const*>(activePsGlobal);
    if (!ps) return;
    const auto slot = ps[0x40];
    if (slot == 0xFF) return;  // constant not present in this shader permutation
    if (auto* data = *reinterpret_cast<float**>(group + 8)) {
        data[slot] = static_cast<float>(lights);
        data[slot + 1] = static_cast<float>(shadowLights);
    }
}

void PointLightsThunk(void* constants, RE::BSRenderPass* pass, void* transform, std::int32_t lights, std::int32_t shadowLights, float scale,
                      std::int32_t mode) {
    const std::int32_t clampedShadow = std::clamp(shadowLights, 0, 7);
    const std::int32_t clampedLights = std::min(lights, 7);
    if (installed && pass && lights > 0) {
        drawCounts.draws.fetch_add(1, std::memory_order_relaxed);
        drawCounts.lights.fetch_add(static_cast<std::uint64_t>(lights), std::memory_order_relaxed);
        drawCounts.shadowLights.fetch_add(static_cast<std::uint64_t>(clampedShadow), std::memory_order_relaxed);
        drawCounts.byCount[static_cast<std::size_t>(clampedLights)].fetch_add(1, std::memory_order_relaxed);
        if (pass->sceneLights) {
            std::uint64_t zero = 0;
            for (std::int32_t i = 0; i < clampedLights; ++i) zero += ZeroWeight(pass->sceneLights[i + 1]) ? 1 : 0;
            if (zero) drawCounts.zeroSlots.fetch_add(zero, std::memory_order_relaxed);
        }
    }
    const auto& s = GetSettings();
    // Exact zero-weight compaction: drop both shadow and non-shadow point lights whose effective weight (fade*dimmer==0 or
    // black color) is zero. Safe for shadow lights because GeometrySetupConstantPointLights writes each surviving shadow light's
    // explicit shadow-mask channel (*(uint32_t*)(light + 0x520)) into ShadowLightMaskSelect[0..shadowLights-1].
    RE::BSLight** origSceneLights = nullptr;
    std::array<RE::BSLight*, 16> compacted{};
    if (s.detailCompactZeroLights && pass && pass->sceneLights && clampedLights > 0) {
        std::int32_t keptShadow = 0;
        std::int32_t kept = 0;
        bool droppedAny = false;
        const std::int32_t shadowEnd = std::min(clampedShadow, clampedLights);
        for (std::int32_t i = 0; i < shadowEnd; ++i) {
            auto* l = pass->sceneLights[i + 1];
            if (ZeroWeight(l)) {
                droppedAny = true;
            } else {
                compacted[static_cast<std::size_t>(kept + 1)] = l;
                ++kept;
                ++keptShadow;
            }
        }
        for (std::int32_t i = shadowEnd; i < clampedLights; ++i) {
            auto* l = pass->sceneLights[i + 1];
            if (ZeroWeight(l)) {
                droppedAny = true;
            } else {
                compacted[static_cast<std::size_t>(kept + 1)] = l;
                ++kept;
            }
        }
        if (droppedAny) {
            compacted[0] = pass->sceneLights[0];
            drawCounts.compactedSlots.fetch_add(static_cast<std::uint64_t>(clampedLights - kept), std::memory_order_relaxed);
            origSceneLights = pass->sceneLights;
            pass->sceneLights = compacted.data();
            lights = kept;
            shadowLights = keptShadow;
            SetNumLightsConstant(constants, lights, shadowLights);
        }
    }
    if (s.labLightCap >= 0 && s.labLightCapOn && lights > std::max(shadowLights, 0) + s.labLightCap) {
        lights = std::max(shadowLights, 0) + s.labLightCap;
        SetNumLightsConstant(constants, lights, std::max(shadowLights, 0));
        drawCounts.capped.fetch_add(1, std::memory_order_relaxed);
    }
    originalPointLights(constants, pass, transform, lights, shadowLights, scale, mode);
    if (origSceneLights) pass->sceneLights = origSceneLights;
}

// The volumetric composite (SE 1.5.97: FUN_1412ea900 called from 0x1297960), timed in the same span as the generation.
std::uintptr_t VolumetricCompositeThunk(void* a, void* b, void* c, void* d) {
    gpu::Begin(gpu::Span::Volumetric);
    const auto result = originalVolumetricComposite(a, b, c, d);
    gpu::End();
    return result;
}

std::atomic<std::uint64_t> volumetricCalls{0}, volumetricSkipped{0};
std::chrono::steady_clock::time_point lastVolumetricAt{};
// The volume's constants and its wind drift (VolumetricLightingDescriptor's setup, ID 100310 / 107027, from Combined): the game
// advances the fog's wind by the frame time each time it builds the volume, so a reused frame advances it too (otherwise the
// fog would drift at 1/N speed). Render skips building it when its flag argument is set together with one setting, or when
// another setting is set (the two bytes read at Render+0x1A and +0x23, the same layout on SE and AE).
using ConstantsFn = void (*)(void* descriptor, void* b);
ConstantsFn volumeConstants = nullptr;
const std::uint8_t* skipWithFlag = nullptr;
const std::uint8_t* skipAlways = nullptr;
const std::uint8_t* RipByte(std::uintptr_t at) noexcept {  // "cmp byte ptr [rip+disp32], 0" (80 3D disp32 00)
    const auto* code = reinterpret_cast<const std::uint8_t*>(at);
    if (code[0] != 0x80 || code[1] != 0x3D || code[6] != 0x00) return nullptr;
    std::int32_t disp = 0;
    std::memcpy(&disp, code + 2, sizeof(disp));
    return reinterpret_cast<const std::uint8_t*>(at + 7 + disp);
}
void PrepareReusedFrames(std::uintptr_t render) {
    const auto* code = reinterpret_cast<const std::uint8_t*>(render);
    if (code[0x15] != 0x45 || code[0x16] != 0x84 || code[0x17] != 0xC0) return;  // test r8b, r8b
    skipWithFlag = RipByte(render + 0x1A);
    skipAlways = RipByte(render + 0x23);
    if (skipWithFlag && skipAlways) volumeConstants = reinterpret_cast<ConstantsFn>(RELOCATION_ID(100310, 107027).address());
    logger::info("Volumetric lighting: reused frames {} the fog's wind", volumeConstants ? "advance" : "do NOT advance");
}
// The volume's size and format, once (Renderer::texture3DRenderTargets[0], the accumulation volume: SRV at +0x10).
void DescribeVolume() {
    volumeDescribed = true;
    auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
    if (!renderer) return;
    const auto& target = renderer->GetRendererData().texture3DRenderTargets[RE::RENDER_TARGETS_3D::kVOLUMETRIC_LIGHTING_ACCUMULATION];
    auto* srv = reinterpret_cast<REX::W32::ID3D11ShaderResourceView*>(target.unk10);
    if (!srv) return;
    REX::W32::ID3D11Resource* resource = nullptr;
    srv->GetResource(&resource);
    if (!resource) return;
    REX::W32::ID3D11Texture3D* texture = nullptr;
    if (resource->QueryInterface(REX::W32::IID_ID3D11Texture3D, reinterpret_cast<void**>(&texture)) >= 0 && texture) {
        REX::W32::D3D11_TEXTURE3D_DESC desc{};
        texture->GetDesc(&desc);
        logger::info("Census: volumetric volume {}x{}x{}, format {}", desc.width, desc.height, desc.depth, static_cast<std::uint32_t>(desc.format));
        texture->Release();
    }
    resource->Release();
}

// Volumetric lighting's screen steps (SE 1.5.97, from Combined): FUN_1412e49a0 applies the volume to the screen (FUN_1412e7db0)
// and runs one more screen pass on the result (FUN_1412ea290) before the composite. Integer arguments only.
using ScreenStepFn = std::uintptr_t (*)(void*, std::uintptr_t, std::uintptr_t, std::uintptr_t, std::uintptr_t);
// They may run inside another timed pass (the world pass): split spans keep their time out of it, and the report says how
// often each ran and inside which span.
ScreenStepFn originalVolumeApply = nullptr, originalVolumeFilter = nullptr;
struct ScreenStepCount {
    std::atomic<std::uint64_t> calls{}, inside{};
    std::atomic<std::uint8_t> outer{};
};
ScreenStepCount applyCount, filterCount;
std::atomic<std::uint64_t> screenStepPresents{};
void CountStep(ScreenStepCount& n) noexcept {
    n.calls.fetch_add(1, std::memory_order_relaxed);
    if (const auto outer = gpu::OpenSpan()) {
        n.inside.fetch_add(1, std::memory_order_relaxed);
        n.outer.store(outer, std::memory_order_relaxed);
    }
}
std::uintptr_t VolumeApplyThunk(void* a, std::uintptr_t b, std::uintptr_t c, std::uintptr_t d, std::uintptr_t e) {
    CountStep(applyCount);
    gpu::BeginSplit(gpu::Span::VolumeApply);
    const auto result = originalVolumeApply(a, b, c, d, e);
    gpu::EndSplit();
    froxel::Measure();  // from the apply's own inputs, while they are still bound
    return result;
}
std::uintptr_t VolumeFilterThunk(void* a, std::uintptr_t b, std::uintptr_t c, std::uintptr_t d, std::uintptr_t e) {
    if (installed) CountStep(filterCount);
    gpu::BeginSplit(gpu::Span::VolumeFilter);
    const auto result = blur::TryRun(static_cast<std::int32_t>(b), static_cast<std::int32_t>(c)) ? c : originalVolumeFilter(a, b, c, d, e);
    gpu::EndSplit();
    return result;
}
// The one direct call (E8 rel32) to `target` inside [start, start + length), or 0 when there is none or more than one.
std::uintptr_t OneCallTo(std::uintptr_t start, std::size_t length, std::uintptr_t target) noexcept {
    const auto* code = reinterpret_cast<const std::uint8_t*>(start);
    std::uintptr_t found = 0;
    for (std::size_t i = 0; i + 5 <= length; ++i) {
        if (code[i] != 0xE8) continue;
        std::int32_t rel = 0;
        std::memcpy(&rel, code + i + 1, sizeof(rel));
        if (start + i + 5 + rel != target) continue;
        if (found) return 0;
        found = start + i;
    }
    return found;
}

void VolumeGenerateThunk(void* descriptor, void* b) {
    gpu::Begin(gpu::Span::VolumeGenerate);
    volume::SetFusedDone(false);
    if (!reach::Generate(descriptor, b)) originalVolumeGenerate(descriptor, b);
    gpu::End();
    if (!volumeDescribed) DescribeVolume();
}

std::uintptr_t VolumetricRenderThunk(void* settings, void* b, void* c, void* d) {
    // Experiment: render the volume every Nth frame; the frames between keep the last volume.
    // Force a fresh build if >250 ms passed since the last render (e.g., cell transition / loading screen / teleport).
    const auto now = std::chrono::steady_clock::now();
    const bool gap = lastVolumetricAt.time_since_epoch().count() != 0 && (now - lastVolumetricAt) > std::chrono::milliseconds(250);
    lastVolumetricAt = now;
    const auto every = REL::Module::IsVR() ? 1u : GetSettings().volumetricEvery;
    const auto callIdx = volumetricCalls.fetch_add(1, std::memory_order_relaxed);
    if (every > 1 && !gap && !volume::OthersSumTheVolume() && (callIdx % every) != 0) {
        const bool flag = (reinterpret_cast<std::uintptr_t>(c) & 0xFF) != 0;
        if (volumeConstants && settings && !((flag && *skipWithFlag) || *skipAlways)) {
            volumeConstants(settings, b);
            if (reproject::TryReproject(settings)) {
                volumetricSkipped.fetch_add(1, std::memory_order_relaxed);
                return 0;
            }
        } else {
            volumetricSkipped.fetch_add(1, std::memory_order_relaxed);
            return 0;
        }
    }
    // [Volumetric] SkipUnseen: the volume is built after the depth pass instead (from the depth-pass hook).
    const bool deferred = reach::Defer(settings, b, c, d, originalVolumetricRender);
    const bool split = originalVolumeGenerate || volumeSumTimed;  // the steps time themselves
    if (!split && !deferred) gpu::Begin(gpu::Span::Volumetric);
    const auto result = deferred ? 0 : originalVolumetricRender(settings, b, c, d);
    if (!split && !deferred) gpu::End();
    if (!deferred && every > 1 && settings) reproject::OnGenerated(settings);
    if (settings) {
        const float intensity = *static_cast<const float*>(settings);
        std::scoped_lock guard(volumetricLock);
        volumetricMin = std::min(volumetricMin, intensity);
        volumetricMax = std::max(volumetricMax, intensity);
        volumetricSum += intensity;
        ++volumetricFrames;
    }
    return result;
}


void ParabolicRenderThunk(RE::BSShadowLight* light, std::uint32_t& index) {
    gpu::Begin(gpu::Span::Lamp);
    originalParabolicRender(light, index);
    gpu::End();
    std::scoped_lock guard(countsLock);
    ++counts.lampMaps;
}
void FrustumRenderThunk(RE::BSShadowLight* light, std::uint32_t& index) {
    gpu::Begin(gpu::Span::Lamp);
    originalFrustumRender(light, index);
    gpu::End();
    std::scoped_lock guard(countsLock);
    ++counts.lampMaps;
}

// The depth grid for the hidden-light count: the main view's depth at Present, as Faster Shadows Skyrim captures it.
// The drawn size of the main depth target (dynamic resolution applied); its height scales light sizes to pixels.
bool DrawnSizeImpl(std::uint32_t& width, std::uint32_t& height) {
    auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
    auto* state = RE::BSGraphics::State::GetSingleton();
    if (!renderer || !state) return false;
    const auto& depth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];
    if (!depth.texture || !depth.depthSRV) return false;
    REX::W32::D3D11_TEXTURE2D_DESC desc{};
    depth.texture->GetDesc(&desc);
    float scaleX = state->GetRuntimeData().dynamicResolutionWidthRatio, scaleY = state->GetRuntimeData().dynamicResolutionHeightRatio;
    if (!(scaleX > 0.05f && scaleX <= 1.0f)) scaleX = 1.0f;
    if (!(scaleY > 0.05f && scaleY <= 1.0f)) scaleY = 1.0f;
    width = std::max<std::uint32_t>(1, static_cast<std::uint32_t>(std::lround(desc.width * static_cast<double>(scaleX))));
    height = std::max<std::uint32_t>(1, static_cast<std::uint32_t>(std::lround(desc.height * static_cast<double>(scaleY))));
    screenHeight.store(static_cast<float>(height), std::memory_order_relaxed);
    return true;
}

void UpdateScreenHeight() {
    std::uint32_t width = 0, height = 0;
    DrawnSizeImpl(width, height);
}

void CaptureDepth(bool withGrid) {
    auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
    auto* state = RE::BSGraphics::State::GetSingleton();
    auto* camera = RE::Main::WorldRootCamera();
    if (!renderer || !state || !camera) return;
    std::uint32_t width = 0, height = 0;
    if (!DrawnSizeImpl(width, height)) return;
    const auto& depth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];
    if (!withGrid || REL::Module::IsVR()) return;
    // The camera cache's entries (SE/AE: 0x290 bytes; camera +0x00, view data +0x10 with the unjittered view-projection at
    // +0x130, the camera-relative origin +0x260).
    const auto& cache = state->GetRuntimeData().cameraDataCacheA;
    const auto* base = reinterpret_cast<const std::uint8_t*>(cache.data());
    const std::uint8_t* entry = nullptr;
    for (std::uint32_t k = 0; base && k < cache.size(); ++k) {
        const auto* e = base + static_cast<std::size_t>(k) * 0x290;
        if (*reinterpret_cast<RE::NiCamera* const*>(e) == camera) {
            entry = e;
            break;
        }
    }
    if (!entry) return;
    float viewProj[16];
    std::memcpy(viewProj, entry + 0x10 + 0x130, sizeof(viewProj));
    const auto* adjust = reinterpret_cast<const float*>(entry + 0x260);
    const double origin[3]{adjust[0], adjust[1], adjust[2]};
    auto* context = renderer->GetRuntimeData().context;
    REX::W32::ID3D11RenderTargetView* targets[8]{};
    REX::W32::ID3D11DepthStencilView* bound = nullptr;
    context->OMGetRenderTargets(8, targets, &bound);
    std::uint32_t used = 0;
    for (std::uint32_t k = 0; k < 8; ++k)
        if (targets[k]) used = k + 1;
    if (bound) context->OMSetRenderTargets(used, targets, nullptr);
    const auto frame = captureFrame.fetch_add(1, std::memory_order_relaxed) + 1;
    receivers::Capture(context, depth.depthSRV, width, height, viewProj, frame, origin, false);
    if (bound) context->OMSetRenderTargets(used, targets, bound);
    for (auto* target : targets)
        if (target) target->Release();
    if (bound) bound->Release();
}

struct Call {
    std::uintptr_t site{}, target{};
};
// The call of the per-frame light loop (ShadowSceneNode::ProcessQueues), timed whole: light walks, the object-side relights of
// moving actors and new 3D, and the light LOD calls. Zero where its call site is not known yet (not hooked).
// Sites from the Combined Ghidra project: the light-queue function's per-frame callers (BSGeometryListCullingProcess::
// ProcessAllQueuedLights+0x2B and the scene node's +0x517 / +0x530), per build. Other builds: not hooked.
Call VolumeFilterCall() {
    const auto v = REL::Module::get().version();
    const auto at = [](std::uintptr_t rva) { return REL::Offset(rva).address(); };
    if (REL::Module::IsVR()) return v == REL::Version(1, 4, 15, 0) ? Call{at(0x132504A), at(0x132B3F0)} : Call{};
    if (v == REL::Version(1, 5, 97, 0)) return {OneCallTo(at(0x12E49A0), 0x22D, at(0x12EA290)), at(0x12EA290)};
    if (v == REL::Version(1, 6, 640, 0)) return {at(0x1408810), at(0x140DE50)};
    if (v == REL::Version(1, 6, 1170, 0)) return {at(0x14CE940), at(0x14D3F80)};
    if (v == REL::Version(1, 6, 1179, 0)) return {at(0x14CF9B0), at(0x14D4FF0)};
    if (v == REL::Version(1, 7, 104, 0)) return {at(0x153ADB0), at(0x15403F0)};
    return {};
}

Call VolumetricCall() {
    const auto version = REL::Module::get().version();
    const auto at = [](std::uintptr_t rva) { return REL::Offset(rva).address(); };
    if (REL::Module::IsVR()) return version == REL::Version(1, 4, 15, 0) ? Call{at(0x5B95C1), at(0x131B240)} : Call{};
    if (version == REL::Version(1, 5, 97, 0)) return {at(0x5B1B95), at(0x12DC050)};
    if (version == REL::Version(1, 6, 640, 0)) return {at(0x5EAB85), at(0x13FEE10)};
    if (version == REL::Version(1, 6, 1170, 0)) return {at(0x6447E5), at(0x14C4F40)};
    if (version == REL::Version(1, 6, 1179, 0)) return {at(0x646A45), at(0x14C5F40)};
    if (version == REL::Version(1, 7, 104, 0)) return {at(0x6571B3), at(0x15312D0)};
    return {};
}

std::vector<Call> LoopCalls() {
    const auto version = REL::Module::get().version();
    const auto at = [](std::uintptr_t rva) { return REL::Offset(rva).address(); };
    struct Row {
        std::uintptr_t target, first, second;
    };
    Row row{};
    if (REL::Module::IsVR()) {
        if (version == REL::Version(1, 4, 15, 0)) row = {0x12F77E0, 0x12F81FB, 0x12FBF10};
    } else if (version == REL::Version(1, 5, 97, 0)) {
        row = {0x12B9DB0, 0x12BA7CB, 0x12BE490};
    } else if (version == REL::Version(1, 6, 1170, 0)) {
        row = {0x14A1540, 0x14A219B, 0x14A5D57};
    } else if (version == REL::Version(1, 7, 104, 0)) {
        row = {0x150D410, 0x150E06B, 0x1511E97};
    }
    if (!row.target) return {};
    return {{at(row.first), at(row.target)}, {at(row.second), at(row.target)}};
}

Call LodCall() {
    if (REL::Module::IsVR()) return {REL::Offset(0x12FC2D3).address(), REL::Offset(0x13623E0).address()};
    if (REL::Module::IsAE()) return {REL::ID(106335).address() + 0x6F2, REL::ID(108278).address()};
    return {REL::ID(99746).address() + 0xC3, REL::ID(101291).address()};
}
std::vector<Call> ChoiceCalls() {
    if (REL::Module::IsVR()) return {{REL::Offset(0x1321DF4).address(), REL::Offset(0x13226E0).address()}, {REL::Offset(0x13220DD).address(), REL::Offset(0x13226E0).address()}};
    if (REL::Module::IsAE()) return {{REL::ID(107132).address() + 0x3B1, REL::ID(107137).address()}};
    return {{REL::ID(100414).address() + 0x2D1, REL::ID(100419).address()}};
}
Call MaskCall() {
    if (REL::Module::IsVR()) return {REL::Offset(0x5B9625).address(), REL::Offset(0x1323680).address()};
    if (REL::Module::IsAE()) {
        const bool late = REL::Module::get().version() >= REL::Version(1, 7, 0, 0);
        return {REL::ID(36559).address() + (late ? 0x3BA : 0x39C), REL::ID(107140).address()};
    }
    return {REL::ID(35560).address() + 0x39C, REL::ID(100422).address()};
}

std::chrono::steady_clock::time_point lastReport = std::chrono::steady_clock::now();
}  // namespace

bool Install() {
    const auto& s = GetSettings();
    const bool liveMenu = menu::Available();
    const bool counting = s.census;
    const bool volumetric = liveMenu || s.volumetricEvery > 1 || s.labTogglePart == "volumetric";
    const bool skipUnseen = reach::Wanted();  // [Volumetric] SkipUnseen: needs the Render, depth-pass and generate hooks below
    const bool compactZero = liveMenu || s.detailCompactZeroLights || (s.developmentControls && (s.labTogglePart == "compactzero" || s.labTogglePart == "all"));
    const bool fastBlur = blur::Installed();
    const bool fusedGenerate = liveMenu || s.volumetricSinglePassSum == 1 || (s.developmentControls && (s.labTogglePart == "volumesum" || s.labTogglePart == "all"));
    if (!counting && !detail::Active() && !liveMenu && !volumetric && !skipUnseen && !compactZero && !fastBlur && !fusedGenerate) return false;
    if (counting) {
        for (const auto& loop : LoopCalls())
            if (const auto original = patch::HookCall("Census: light loop", loop.site, loop.target, reinterpret_cast<const void*>(&LoopThunk)))
                originalLoop = reinterpret_cast<LoopFn>(original);
    }
    if (counting || detail::Active() || liveMenu) {
        const auto lod = LodCall();
        if (const auto original = patch::HookCall("Light LOD", lod.site, lod.target, reinterpret_cast<const void*>(&LodThunk))) {
            originalLod = reinterpret_cast<LodFn>(original);
            lodHooked = true;
        }
    }
    if (detail::Active())
        logger::info("Light detail {} (dead lights {}, MinPixels {:.1f}, FadePixels {:.1f})", lodHooked ? "installed" : "NOT installed",
                     s.detailDeadLights, s.detailMinPixels, s.detailFadePixels);
    // Volumetric lighting: timed by the census, and the update-cadence experiment.
    if (counting || volumetric || skipUnseen)
        if (const auto call = VolumetricCall(); call.site) {
            if (!REL::Module::IsVR()) PrepareReusedFrames(call.target);
            originalVolumetricRender = reinterpret_cast<PassFn>(patch::HookCall("Volumetric lighting", call.site, call.target,
                                                                                reinterpret_cast<const void*>(&VolumetricRenderThunk)));
        }
    const bool se1597 = !REL::Module::IsVR() && REL::Module::get().version() == REL::Version(1, 5, 97, 0);
    if (counting && s.censusGpuTimer && se1597)
        originalVolumetricComposite = reinterpret_cast<PassFn>(patch::HookCall("Census: volumetric composite", REL::Offset(0x1297960).address(),
                                                                               REL::Offset(0x12EA900).address(),
                                                                               reinterpret_cast<const void*>(&VolumetricCompositeThunk)));
    struct PointLightsSite {
        std::uintptr_t site{}, target{}, psGlobal{};
    };
    const auto pointLightsSite = []() -> PointLightsSite {
        const auto v = REL::Module::get().version();
        const auto at = [](std::uintptr_t rva) { return REL::Offset(rva).address(); };
        if (REL::Module::IsVR()) return v == REL::Version(1, 4, 15, 0) ? PointLightsSite{at(0x133955E), at(0x133AF00), at(0x3181148)} : PointLightsSite{};
        if (v == REL::Version(1, 5, 97, 0)) return {at(0x12F30D3), at(0x12F4700), at(0x3028200)};
        if (v == REL::Version(1, 6, 640, 0)) return {at(0x1417A1E), at(0x1419520), at(0x1E9A840)};
        if (v == REL::Version(1, 6, 1170, 0)) return {at(0x14DDB4E), at(0x14DF650), at(0x202AEC0)};
        if (v == REL::Version(1, 6, 1179, 0)) return {at(0x14DEBBE), at(0x14E06C0), at(0x202BEC0)};
        if (v == REL::Version(1, 7, 104, 0)) return {at(0x154A080), at(0x154BB90), at(0x20CFF50)};
        return {};
    }();
    if ((counting || compactZero || s.labLightCap >= 0) && pointLightsSite.site) {
        activePsGlobal = pointLightsSite.psGlobal;
        originalPointLights = reinterpret_cast<PointLightsFn>(patch::HookCall("Lit-draw point lights", pointLightsSite.site, pointLightsSite.target,
                                                                              reinterpret_cast<const void*>(&PointLightsThunk)));
    }
    if (s.detailCompactZeroLights && pointLightsSite.site)
        logger::info("Zero-weight light compaction {}", originalPointLights ? "installed" : "NOT installed");
    if (s.labLightCap >= 0)
        logger::info("Lab light cap {} (at most {} point lights besides shadow lamps per draw)", originalPointLights ? "installed" : "NOT installed",
                     s.labLightCap);
    if (fastBlur) {
        if (const auto filter = VolumeFilterCall(); filter.site)
            originalVolumeFilter = reinterpret_cast<ScreenStepFn>(patch::HookCall("Volumetric filter", filter.site, filter.target,
                                                                                  reinterpret_cast<const void*>(&VolumeFilterThunk)));
    }
    if (fusedGenerate && se1597 && !originalVolumeGenerate)
        originalVolumeGenerate = reinterpret_cast<VolumeStepFn>(patch::HookCall("Volumetric fused generate+sum", REL::Offset(0x12DC167).address(),
                                                                               REL::Offset(0x12DC200).address(),
                                                                               reinterpret_cast<const void*>(&VolumeGenerateThunk)));
    if (skipUnseen) {  // SE 1.5.97 (reach::Wanted checks): the depth pass ends Main::Draw's +0x395 call; the generate step is at 0x12DC167
        if (originalVolumetricRender) {
            originalDepth = reinterpret_cast<PassFn>(patch::HookCall("Volumetric skip unseen: depth pass", REL::Offset(0x5B1BF5).address(),
                                                                     REL::Offset(0x12E3520).address(), reinterpret_cast<const void*>(&DepthThunk)));
            if (!originalVolumeGenerate)
                originalVolumeGenerate = reinterpret_cast<VolumeStepFn>(patch::HookCall("Volumetric skip unseen: volume generate",
                                                                                       REL::Offset(0x12DC167).address(), REL::Offset(0x12DC200).address(),
                                                                                       reinterpret_cast<const void*>(&VolumeGenerateThunk)));
        }
        reach::Enable(originalVolumetricRender && originalDepth && originalVolumeGenerate);
    }
    if (!counting) return lodHooked || originalVolumetricRender || originalPointLights || originalVolumeFilter || originalVolumeGenerate;
    for (const auto& choice : ChoiceCalls())
        if (const auto original = patch::HookCall("Census: shadow-lamp choice", choice.site, choice.target, reinterpret_cast<const void*>(&ChoiceThunk)))
            originalChoice = reinterpret_cast<ChoiceFn>(original);
    if (GetSettings().censusGpuTimer) {
        const auto mask = MaskCall();
        if (const auto original = patch::HookCall("Census: shadow mask", mask.site, mask.target, reinterpret_cast<const void*>(&MaskThunk)))
            originalMask = reinterpret_cast<MaskFn>(original);
        REL::Relocation<std::uintptr_t> parabolic{RE::VTABLE_BSShadowParabolicLight[0]};
        REL::Relocation<std::uintptr_t> frustum{RE::VTABLE_BSShadowFrustumLight[0]};
        originalParabolicRender = reinterpret_cast<RenderFn>(parabolic.write_vfunc(0xA, &ParabolicRenderThunk));
        originalFrustumRender = reinterpret_cast<RenderFn>(frustum.write_vfunc(0xA, &FrustumRenderThunk));
        if (se1597) {
            const auto pass = [](const char* name, std::uintptr_t site, std::uintptr_t target, const void* thunk) {
                return reinterpret_cast<PassFn>(patch::HookCall(name, REL::Offset(site).address(), REL::Offset(target).address(), thunk));
            };
            if (!originalDepth) originalDepth = pass("Census: depth pass", 0x5B1BF5, 0x12E3520, reinterpret_cast<const void*>(&DepthThunk));
            originalWorld = pass("Census: world pass", 0x5B2091, 0x12E3E70, reinterpret_cast<const void*>(&WorldThunk));
            originalFirstPerson = pass("Census: first-person pass", 0x5B21A4, 0x12E21A0, reinterpret_cast<const void*>(&FirstPersonThunk));
            // SAO: two calls to BSImagespaceShaderISSAOBlurH::FUN (0x12EBD70) inside Main::RenderWorld (0x12E3E70).
            if (const auto s1 = pass("Census: SAO pass 1", 0x12E4035, 0x12EBD70, reinterpret_cast<const void*>(&SaoThunk))) originalSao = s1;
            if (const auto s2 = pass("Census: SAO pass 2", 0x12E40FD, 0x12EBD70, reinterpret_cast<const void*>(&SaoThunk))) originalSao = s2;
            // Volumetric lighting's screen steps, in FUN_1412e49a0 (0x12E49A0-0x12E4BCD).
            const auto post = REL::Offset(0x12E49A0).address();
            const auto apply = REL::Offset(0x12E7DB0).address(), filter = REL::Offset(0x12EA290).address();
            if (const auto site = OneCallTo(post, 0x22D, apply))
                originalVolumeApply = reinterpret_cast<ScreenStepFn>(patch::HookCall("Census: volumetric apply", site, apply,
                                                                                     reinterpret_cast<const void*>(&VolumeApplyThunk)));
            if (!originalVolumeFilter)
                if (const auto site = OneCallTo(post, 0x22D, filter))
                    originalVolumeFilter = reinterpret_cast<ScreenStepFn>(patch::HookCall("Census: volumetric filter", site, filter,
                                                                                          reinterpret_cast<const void*>(&VolumeFilterThunk)));
            if (originalVolumetricRender) {
                if (!originalVolumeGenerate)
                    originalVolumeGenerate = reinterpret_cast<VolumeStepFn>(patch::HookCall("Census: volume generate", REL::Offset(0x12DC167).address(),
                                                                                           REL::Offset(0x12DC200).address(),
                                                                                           reinterpret_cast<const void*>(&VolumeGenerateThunk)));
                volumeSumTimed = volume::Install(true);
            }
        }
        gpu::Enable(true);
    }
    installed = true;
    logger::info("Census installed (light LOD {}, shadow-lamp choice {}, GPU spans {}, depth grid {})", originalLod != nullptr,
                 originalChoice != nullptr, GetSettings().censusGpuTimer, GetSettings().censusDepthGrid && !REL::Module::IsVR());
    return true;
}

void OnPresent() {
    reach::OnPresent();
    const bool detailGrid = captureForDetail.load(std::memory_order_relaxed);
    if (installed) {
        drawCounts.presents.fetch_add(1, std::memory_order_relaxed);
        screenStepPresents.fetch_add(1, std::memory_order_relaxed);
        gpu::FrameEnd();
        CaptureDepth(GetSettings().censusDepthGrid || detailGrid);
    } else if (lodHooked) {
        if (detailGrid) CaptureDepth(true);
        else UpdateScreenHeight();
    }
    if (!installed && !GetSettings().diagnostics) return;
    const auto now = std::chrono::steady_clock::now();
    if (now - lastReport >= std::chrono::seconds(GetSettings().reportSeconds)) {
        lastReport = now;
        Report();
    }
}

void Report() {
    if (!linking::Installed() && !installed && !lodHooked) return;
    if (lodHooked && detail::Active()) {
        const auto d = detail::Take();
        const double n = d.calls ? static_cast<double>(d.calls) : 1.0;
        logger::info("Light detail: {} light calls, held dead {} ({:.1f}%), held small {} ({:.1f}%), held hidden {} ({:.1f}%), dimmed {}, "
                     "went out {}", d.calls, d.dead, 100.0 * d.dead / n, d.tiny, 100.0 * d.tiny / n, d.hidden, 100.0 * d.hidden / n, d.dimmed,
                     d.transitions);
    }
    if (!linking::Installed() && !installed) return;
    const auto l = linking::Take();
    const double f = l.frames ? static_cast<double>(l.frames) : 1.0;
    logger::info(
        "Report: {} light-loop frames, {:.1f} calls/frame. Linking {}: eligible {:.1f}/frame, skipped {:.1f} ({:.0f}% of eligible), walked "
        "moved {:.2f} / differ {:.2f} / absent {:.2f} / uncertain {:.2f}, not eligible interior {:.1f} / shadow {:.1f} / other {:.1f}; walks {:.3f} ms/frame, "
        "copy {:.3f} ms/frame, skippable walks {:.3f} ms/frame; check verified {} mismatches {}; copy fidelity {} matched, {} missed; "
        "{:.1f} links/frame",
        l.frames, l.calls / f, linking::ModeName(), l.eligible / f, l.skipped / f, l.eligible ? 100.0 * l.skipped / l.eligible : 0.0,
        l.walkedMoved / f, l.walkedDiffer / f, l.walkedAbsent / f, l.walkedUncertain / f, l.notInterior / f, l.notShadow / f, l.notOther / f, l.walkMs / f,
        l.mirrorMs / f, l.skippableWalkMs / f, l.checked, l.mismatches, l.mirrorVerified, l.mirrorMisses, l.linksSeen / f);
    if (!installed) return;
    Counts c;
    {
        std::scoped_lock guard(countsLock);
        c = counts;
        counts = {};
    }
    const auto g = gpu::Take();
    const double cf = c.choices ? static_cast<double>(c.choices) : 1.0;
    const double lf = c.frames ? static_cast<double>(c.frames) : 1.0;
    logger::info(
        "Census: lights {:.1f}/frame, vanilla-culled {:.1f}, fading {:.1f}; smaller than 8/16/24 px {:.2f}/{:.2f}/{:.2f} lights "
        "({:.1f}/{:.1f}/{:.1f} links); dead {:.2f} ({:.1f} links); hidden {:.2f} of {:.1f} tested ({:.1f} links, walks {:.3f} ms), "
        "untested {:.1f}; shadow lamps chosen {:.2f}, hidden {:.2f}, candidates left {:.2f}; GPU lamp maps {:.3f} ms ({:.2f} maps), "
        "mask {:.3f} ms, frame {:.2f} ms ({} timed, {} untimed spans)",
        c.lodCalls / lf, c.vanillaCulled / lf, c.fading / lf, c.smaller[0] / lf, c.smaller[1] / lf, c.smaller[2] / lf, c.smallerLinks[0] / lf,
        c.smallerLinks[1] / lf, c.smallerLinks[2] / lf, c.dead / lf, c.deadLinks / lf, c.hidden / lf, c.hiddenTested / lf, c.hiddenLinks / lf,
        c.hiddenWalkMs / lf, c.noGrid / lf, c.lampsChosen / cf, c.lampsHidden / cf, c.candidatesLeft / cf, g.lampMs, c.lampMaps / lf, g.maskMs,
        g.frameMs, g.frames, g.untimedSpans);
    if (originalDepth || originalWorld || originalFirstPerson)
        logger::info("Census: GPU passes: depth {:.3f} ms, world {:.3f} ms, sao {:.3f} ms, first person {:.3f} ms, busy {:.2f} ms per frame",
                     g.depthMs, g.worldMs, g.saoMs, g.firstPersonMs, g.busyMs);
    if (originalPointLights) {
        const auto take = [](std::atomic<std::uint64_t>& v) { return v.exchange(0, std::memory_order_relaxed); };
        const double presents = static_cast<double>(std::max<std::uint64_t>(take(drawCounts.presents), 1));
        const auto draws = take(drawCounts.draws);
        const double d = draws ? static_cast<double>(draws) : 1.0;
        std::array<double, 8> share{};
        for (std::size_t k = 1; k < share.size(); ++k) share[k] = 100.0 * static_cast<double>(take(drawCounts.byCount[k])) / d;
        take(drawCounts.byCount[0]);
        logger::info("Census: lit draws {:.1f}/frame, lights per draw {:.2f} (shadow lamps {:.2f}), zero-weight slots {:.1f}/frame (compacted {:.1f}/frame), "
                     "capped draws {:.1f}/frame; draws with 1/2/3/4/5/6/7 lights {:.0f}/{:.0f}/{:.0f}/{:.0f}/{:.0f}/{:.0f}/{:.0f}%",
                     draws / presents, take(drawCounts.lights) / d, take(drawCounts.shadowLights) / d, take(drawCounts.zeroSlots) / presents,
                     take(drawCounts.compactedSlots) / presents, take(drawCounts.capped) / presents, share[1], share[2], share[3], share[4], share[5],
                     share[6], share[7]);
    }
    if (originalVolumetricRender) {
        float lo = 0.0f, hi = 0.0f;
        double mean = 0.0;
        std::uint64_t n = 0;
        {
            std::scoped_lock guard(volumetricLock);
            n = volumetricFrames;
            if (n) lo = volumetricMin, hi = volumetricMax, mean = volumetricSum / static_cast<double>(n);
            volumetricMin = 1e30f, volumetricMax = -1e30f, volumetricSum = 0.0, volumetricFrames = 0;
        }
        logger::info("Census: volumetric lighting {:.3f} ms/frame on the GPU, {} renders, intensity {:.3f} (min {:.3f}, max {:.3f})", g.volumetricMs,
                     n, mean, lo, hi);
        if (originalVolumeGenerate || volumeSumTimed)
            logger::info("Census: volumetric steps: generate {:.3f} ms, sum {:.3f} ms, apply {:.3f} ms, filter {:.3f} ms, composite {:.3f} ms per frame",
                         g.volumeGenerateMs, g.volumeSumMs, g.volumeApplyMs, g.volumeFilterMs,
                         g.volumetricMs - g.volumeGenerateMs - g.volumeSumMs - g.volumeApplyMs - g.volumeFilterMs);
        const auto vCalls = volumetricCalls.exchange(0, std::memory_order_relaxed);
        const auto vSkipped = volumetricSkipped.exchange(0, std::memory_order_relaxed);
        if (vSkipped) logger::info("Volumetric lighting: {} of {} renders reused the last volume", vSkipped, vCalls);
    }
    if (originalVolumeApply || originalVolumeFilter) {
        const double presents = static_cast<double>(std::max<std::uint64_t>(screenStepPresents.exchange(0, std::memory_order_relaxed), 1));
        const auto line = [presents](ScreenStepCount& n) {
            const auto calls = n.calls.exchange(0, std::memory_order_relaxed), inside = n.inside.exchange(0, std::memory_order_relaxed);
            return std::format("{:.2f} calls ({:.2f} inside span {})", calls / presents, inside / presents,
                               static_cast<unsigned>(n.outer.load(std::memory_order_relaxed)));
        };
        logger::info("Census: volumetric screen steps per frame: apply {}, filter {}; census passes {:.3f} ms", line(applyCount),
                     line(filterCount), g.censusMs);
        froxel::Report();
    }
    volume::Report();
    reach::Report();
    if (originalLoop)
        logger::info("Census: light loop {:.3f} ms/frame over {:.2f} calls/frame (walks inside it {:.3f} ms/frame)", c.loopMs / lf, c.loops / lf,
                     l.walkMs / f);
}
bool SphereHidden(const RE::NiPoint3& at, float radius, std::uint32_t maxAge) {
    captureForDetail.store(true, std::memory_order_relaxed);
    RefreshGrid();
    if (!gridFetched || gridAge > maxAge) return false;
    // The camera's movement since the grid's frame widens the sphere (turning in place changes nothing: what a point
    // hides from one eye position stays hidden).
    auto* camera = RE::Main::WorldRootCamera();
    if (!camera) return false;
    const double mx = camera->world.translate.x - grid.origin[0], my = camera->world.translate.y - grid.origin[1],
                 mz = camera->world.translate.z - grid.origin[2];
    const float moved = static_cast<float>(std::sqrt(mx * mx + my * my + mz * mz));
    return Hidden(at, radius + 2.0f * moved + 31.0f);
}

float ScreenPixelsPerTangent() { return PixelsPerTangent(); }
bool DrawnSize(std::uint32_t& width, std::uint32_t& height) { return DrawnSizeImpl(width, height); }
bool VolumetricInstalled() noexcept { return originalVolumetricRender != nullptr; }
bool LodInstalled() noexcept { return lodHooked; }
bool PointLightsInstalled() noexcept { return originalPointLights != nullptr; }
bool FilterInstalled() noexcept { return originalVolumeFilter != nullptr; }
}  // namespace fl::census


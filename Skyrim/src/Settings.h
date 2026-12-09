// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <string>

namespace fl {
// How the per-frame light linking runs.
enum class LinkMode : std::uint32_t {
    Vanilla = 0,  // every dynamic light is re-linked every frame, as the game does
    Check = 1,    // as Vanilla, but every skip the gate would make is verified against the real walk (lab soak)
    On = 2,       // a light's walk is skipped only when it is proven to change nothing
};

struct Settings {
    bool enabled = true;
    bool diagnostics = false;
    bool developmentControls = false;
    std::uint32_t toggleKey = 68;  // F10 (DirectInput scan code)
    std::uint32_t reportSeconds = 60;

    LinkMode linkMode = LinkMode::Vanilla;
    std::uint32_t recordLimit = 8192;  // nodes a light's last walk may have tested and still be replayed

    // [LightDetail]: from the game's light LOD call and per-draw point-light setup.
    bool detailDeadLights = true;          // a light that lights nothing (no radius, black, faded to zero) leaves the lists: pixel-exact
    bool detailCompactZeroLights = true;   // drops zero-weight shadow and non-shadow point lights before the pixel shader loops over them (SE/AE/VR, exact)
    float detailMinPixels = 0.0f;          // a fading (lodFade) light smaller than this on screen leaves the lists (0 = off)
    float detailFadePixels = 0.0f;         // and dims from FadePixels down to MinPixels; it can only fade earlier than the game's fade
    bool detailHiddenLights = false;       // a light wholly behind last frame's visible depth (far from the camera) leaves the lists

    // [Volumetric]:
    // UpdateEveryNthFrame: 1 renders volumetric lighting every frame as the game does; N > 1 renders its volume every Nth frame.
    std::uint32_t volumetricEvery = 2;
    // SinglePassSum: 0 the game sums the volume with one dispatch per depth slice; 1 the same sums in one dispatch (pixel-exact,
    // SE 1.5.97 and AE); 2 check: the game's sum, then ours compared with it on the graphics card.
    std::int32_t volumetricSinglePassSum = 1;
    // SkipUnseen: 1 builds and sums the volume in a single fused column-walking pass after the depth prepass, stopping each column
    // at the deepest slice the apply step can read (SE 1.5.97); 2 also counts columns read past that (needs the census). 0 off.
    std::int32_t volumetricSkipUnseen = 0;
    // FastBlur: 1 replaces the game's two-pass H/V volumetric blur (whose vertical pass uses uncoalesced 1x570 threadgroups) with
    // a single fused 2D groupshared pass (SE 1.5.97, exact). 0 leaves the game's blur.
    bool volumetricFastBlur = true;

    bool census = false;          // counting only: hidden lights, light detail, shadow lamps, GPU spans
    bool censusDepthGrid = true;  // the hidden-light count needs the depth grid (SE/AE only)
    bool censusGpuTimer = true;

    // [Lab]
    std::string labConsole, labWorldConsole, labTogglePart;
    std::uint32_t labToggleSeconds = 0, labQuitSeconds = 0, labWalkSeconds = 0;
    float labSwayDegrees = 0.0f, labSwaySeconds = 3.0f, labHeadHeight = 0.0f;
    bool labShots = false;
    // [Lab] LightCap (experiment, development controls only): -1 off; N >= 0 keeps at most N point lights besides the shadow
    // lamps in each lit draw (SE 1.5.97), to measure what the per-draw light loop costs. Never pixel-exact.
    std::int32_t labLightCap = -1;
    bool labLightCapOn = true;  // switched by the development toggle when TogglePart is "lightcap"
    bool volumetricSkipUnseenOn = true;  // switched by the development toggle when TogglePart is "skipunseen"
};

const Settings& GetSettings() noexcept;
Settings& MutableSettings() noexcept;  // development toggles and SKSE Menu Framework
void LoadSettings();
void SaveSetting(const wchar_t* section, const wchar_t* key, const wchar_t* value);
}  // namespace fl

// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace REX::W32 {
struct ID3D11ShaderResourceView;
}

namespace fl::reach {
// Volumetric lighting fills its whole volume every frame, but the apply step reads each column only down to the slices around
// the deepest pixel it covers. [Volumetric] SkipUnseen 1 builds the volume after the depth pass instead of before it, works out
// each column's last slice the apply step can read (plus one), and fills and sums the columns only that far: every froxel the
// apply step reads gets the same bits as the game's, and the ones it never reads are left alone. 2 also counts, at the apply
// step, columns that read past what was built (needs the census). SE 1.5.97 only, beside our single-pass sum.
using RenderFn = std::uintptr_t (*)(void*, void*, void*, void*);

bool Wanted();  // the setting is on and this runtime supports it (decides which hooks the census installs)
void Enable(bool hooksReady);  // the census reports whether the depth-pass and generate hooks are in place
// From the volumetric Render hook: takes the call over (runs it after the depth pass) and returns true, or false to run it now.
bool Defer(void* settings, void* b, void* c, void* d, RenderFn original);
void AfterDepth();                         // from the depth-pass hook, after the pass: the deferred Render, column-limited
void OnPresent() noexcept;                 // clears stale pending deferral if a frame finished without a depth pass
bool Generate(void* descriptor, void* b);  // from the generate hook: true if our fused or limited generate step ran instead
REX::W32::ID3D11ShaderResourceView* Limits() noexcept;  // this frame's per-column slice counts, or null
std::uint32_t LastSlices() noexcept;                     // the slice count they were made for
void Report();
}  // namespace fl::reach

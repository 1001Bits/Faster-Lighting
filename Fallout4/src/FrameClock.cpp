// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "PCH.h"
#include "FrameClock.h"

#include "Census.h"
#include "Godrays.h"
#include "Renderer.h"
#include "SAOBlur.h"
#include "Settings.h"
#include "TiledLighting.h"

#include <Windows.h>

namespace fl::frames {
namespace {
using PresentFn = HRESULT (*)(REX::W32::IDXGISwapChain* self, std::uint32_t sync, std::uint32_t flags);

bool installed = false;
PresentFn originalPresent = nullptr;
std::atomic<std::uint64_t> presents{0};
std::atomic<bool> pendingToggle{false};
bool toggleState = true;
std::uint32_t savedGodraysN = 2;
WNDPROC origWndProc = nullptr;
bool f10Down = false;

void ApplyPendingToggle() noexcept {
    if (!pendingToggle.exchange(false, std::memory_order_relaxed)) return;
    const auto& s = GetSettings();
    toggleState = !toggleState;
    const auto& part = s.labTogglePart;
    if (part == "all" || part == "tiled") tiled::SetEnabled(toggleState && s.fusedTiledLighting);
    if (part == "all" || part == "saoblur") saoblur::SetEnabled(toggleState && s.fastSAOBlur);
    if (part == "all" || part == "godrays") godrays::SetUpdateEveryNthFrame(toggleState ? savedGodraysN : 1u);
    logger::info("Lab toggle ({}): {} (FusedTiled={}, FastSAOBlur={}, GodraysEvery={})",
                 part, toggleState ? "ON" : "OFF", tiled::Enabled(), saoblur::Enabled(), godrays::UpdateEveryNthFrame());
}

LRESULT CALLBACK DevWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    WNDPROC next = origWndProc;
    if (msg == WM_NCDESTROY || msg == WM_DESTROY) {
        if (next) SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(next));
        origWndProc = nullptr;
    } else if (msg == WM_INPUT) {
        RAWINPUT ri{};
        UINT sz = sizeof(ri);
        if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lp), RID_INPUT, &ri, &sz, sizeof(RAWINPUTHEADER)) != static_cast<UINT>(-1) &&
            ri.header.dwType == RIM_TYPEKEYBOARD && ri.data.keyboard.VKey == VK_F10) {
            const bool up = (ri.data.keyboard.Flags & RI_KEY_BREAK) != 0;
            if (!up && !f10Down) pendingToggle.store(true, std::memory_order_relaxed);
            f10Down = !up;
        }
    } else if (msg == WM_KEYDOWN && wp == VK_F10 && (lp & 0x40000000) == 0) {
        pendingToggle.store(true, std::memory_order_relaxed);
    }
    return next ? CallWindowProcW(next, hwnd, msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
}

REX::W32::IDXGISwapChain* GameSwapChain() noexcept {
    auto* renderer = renderer::Data();
    return renderer ? renderer->renderWindow[0].swapChain : nullptr;
}

// Shares its vtable with every swap chain of the same class: only the game's own presents count.
HRESULT PresentThunk(REX::W32::IDXGISwapChain* self, std::uint32_t sync, std::uint32_t flags) {
    if (self == GameSwapChain()) {
        presents.fetch_add(1, std::memory_order_relaxed);
        ApplyPendingToggle();
        census::OnPresent();
    }
    return originalPresent(self, sync, flags);
}
}  // namespace

bool Install() {
    if (installed) return true;
    auto* renderer = renderer::Data();
    auto* swapChain = renderer ? renderer->renderWindow[0].swapChain : nullptr;
    if (!swapChain) return false;
    savedGodraysN = GetSettings().godraysUpdateEveryNthFrame;
    if (GetSettings().developmentControls) {
        auto hwnd = reinterpret_cast<HWND>(renderer->renderWindow[0].hwnd);
        if (hwnd) {
            origWndProc = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&DevWndProc)));
            logger::info("Frame clock: installed F10 RawInput/WM_KEYDOWN hook on game window");
        }
    }
    auto* slot = *reinterpret_cast<std::uintptr_t**>(swapChain) + 8;  // IDXGISwapChain::Present
    originalPresent = reinterpret_cast<PresentFn>(*slot);
    REL::safe_write(reinterpret_cast<std::uintptr_t>(slot), reinterpret_cast<std::uintptr_t>(&PresentThunk));
    installed = true;
    logger::info("Frame clock installed: Present chained in its vtable");
    return true;
}

bool Installed() noexcept { return installed; }
std::uint64_t Count() noexcept { return presents.load(std::memory_order_relaxed); }
}  // namespace fl::frames

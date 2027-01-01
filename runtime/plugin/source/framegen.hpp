// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "coexistence.hpp"

#include <cstdint>

namespace lsfg::plugin::framegen {

// Preloads the prepared LSFG cache while SaltySD's SD service session is open.
[[nodiscard]] bool preload() noexcept;

// Records one RDR DISPLAY swapchain texture (up to 3).
void register_swapchain(
    std::uint32_t index, void* storage, const coexistence::ExternalLayout& layout) noexcept;

struct PresentCallbacks {
    void* queue{};
    void* window{};
    void (*queue_finish)(void*){};
    void (*present)(void*, void*, int){};
    int (*acquire)(void*, void*, int*){};
    int (*sync_wait)(void*, std::uint64_t){};
    void* sync{};
};

// Runs real-time LSFG frame generation and presents (generated, real) on the game thread.
// Returns true if it already presented texture_index (so the caller should skip original present).
[[nodiscard]] bool on_present(
    const PresentCallbacks& cb, std::uint32_t texture_index) noexcept;

} // namespace lsfg::plugin::framegen

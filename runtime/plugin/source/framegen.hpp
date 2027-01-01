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

// Runs one-time initialization and live GPU benchmarks on the game thread.
void on_present(void* queue, void (*queue_finish)(void*), std::uint32_t texture_index) noexcept;

} // namespace lsfg::plugin::framegen

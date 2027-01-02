// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <deko3d.h>

#include <cstddef>
#include <cstdint>
#include <span>

namespace lsfg::plugin::framegen_v4 {

// Preloads all 32 compiled LSFG 4.0 shaders + v4.bin manifest into caller's blob.
[[nodiscard]] bool preload(std::span<std::uint8_t> blob) noexcept;

// Builds the LSFG 4.0 GPU graph and pre-records parity 0/1 DkCmdLists.
[[nodiscard]] bool init(
    DkDevice device,
    std::uint32_t out_w,
    std::uint32_t out_h,
    std::uint32_t preset) noexcept;

// Returns the two full-res history frame images (0/1) and the generated output image.
[[nodiscard]] const DkImage* frame_image(std::uint32_t slot) noexcept;
[[nodiscard]] const DkImage* generated_image() noexcept;

// Returns the pre-recorded command list for the given current-frame parity (0 or 1).
[[nodiscard]] DkCmdList cmd_list(std::uint32_t current_slot) noexcept;

[[nodiscard]] std::uint32_t max_scratch_bytes() noexcept;
[[nodiscard]] std::uint32_t memory_kib() noexcept;

} // namespace lsfg::plugin::framegen_v4

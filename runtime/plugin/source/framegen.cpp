// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-3.0-or-later

#include "framegen.hpp"
#include "framegen_v4.hpp"

#include "nv_session.hpp"
#include "report.hpp"

#include <lsfg/backend/cache_load.hpp>
#include <lsfg/backend/device.hpp>
#include <lsfg/backend/executor.hpp>
#include <lsfg/backend/schedule.hpp>
#include <lsfg/common/cache_store.hpp>
#include <lsfg/common/image_graph.hpp>

#include <deko3d.h>
#include <guard_dksh.h>
#include <saltysd_core.h>
#include <saltysd_dynamic.h>
#include <switch.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <span>
#include <string_view>

namespace lsfg::plugin::framegen {
namespace {

constexpr std::array<const char*, 6> preset_dirs{
    "sdmc:/switch/lsfg-nx/cache/159d4b9a4c44fecd937bc68ad6ec69cf454dc47174af274a53965e69e4f6e326", // Perf 1:4
    "sdmc:/switch/lsfg-nx/cache/cdac4d735b988942699824e49da637e1bb3cc5ae8547a509b0f35e0baa226a7a", // Perf 1:3
    "sdmc:/switch/lsfg-nx/cache/0c23001cf4023e3ec45641b05de6c1935a1ae17ad8290e3116e981ca95e1f83c", // Perf 1:2
    "sdmc:/switch/lsfg-nx/cache/89be08473848a2b0acb1cef9637911cc0d5bd5e17772073009a7ec19b5fc7f2f", // Quality 1:4
    "sdmc:/switch/lsfg-nx/cache/8592abc1ce6f7fbaacfa6596906a5d605e90e595af51fbc94706bd941a2e5a66", // Quality 1:3
    "sdmc:/switch/lsfg-nx/cache/0c79891daed4f8a9f1d6693a33b161b3b39099cfd778dcdbb3525ad55c9c79fe", // Quality 1:2
};
constexpr const char* fg_config_path = "sdmc:/switch/lsfg-nx/fg_config.txt";
constexpr std::uint32_t default_preset = 4; // Quality 1:3
constexpr std::uint32_t module_count = 25;
constexpr std::size_t blob_capacity = 506U * 1024U; // 518,144 B >= v4 (518,124 B); keeps .bss < 0xfa000
constexpr std::uint32_t max_swapchain = 3;
constexpr std::uint64_t tick_freq = 19'200'000ULL;
constexpr std::uint64_t acquire_timeout_ns = 100'000'000ULL; // 100 ms
constexpr std::uint32_t min_gpu_clock_hz = 240'000'000U;    // auto-pause FG below 240 MHz
constexpr std::uint32_t gpu_poll_period = 15U;              // check ~2x/sec at 30 FPS

struct GpuClkState {
    ClkrstSession session{};
    std::uint32_t countdown{};
    bool initialized{};
    bool session_open{};
    bool clock_ok{true};
    bool logged{};
    bool unavailable{};
};
GpuClkState* g_gpu_clk{};

std::uint32_t g_fg_width = 1280;
std::uint32_t g_fg_height = 720;
bool g_use_native_res{};
std::uint32_t g_model_choice{}; // 0 = 3.1 SPIR-V, 1 = 4.0 DXBC
bool g_using_v4{};

using AlignedAllocFn = void* (*)(std::size_t, std::size_t);

// Boot heap for static constructors (__libc_init_array) and small metadata,
// followed by a private game-thread arena handed to deko3d + std::vector.
alignas(0x1000) std::uint8_t g_boot_heap[64U * 1024U]{};
std::size_t g_boot_used{};
std::uint8_t* g_big_heap{};
std::size_t g_big_size{};
std::size_t g_big_used{};
std::size_t g_big_top{};

DkResult dk_arena_alloc(
    void* /*user*/, std::size_t alignment, const std::size_t size, void** const out) {
    if (out == nullptr || g_big_heap == nullptr) {
        return DkResult_OutOfMemory;
    }
    if (alignment < 16U) {
        alignment = 16U;
    }
    if ((alignment & (alignment - 1U)) != 0U) {
        return DkResult_BadInput;
    }
    const std::uintptr_t base = reinterpret_cast<std::uintptr_t>(g_big_heap);
    const std::uintptr_t low = base + g_big_used;
    const std::uintptr_t cur = base + g_big_top;
    if (size > cur) {
        *out = nullptr;
        return DkResult_OutOfMemory;
    }
    const std::uintptr_t aligned = (cur - size) & ~(alignment - 1U);
    if (aligned < low) {
        *out = nullptr;
        return DkResult_OutOfMemory;
    }
    g_big_top = aligned - base;
    *out = reinterpret_cast<void*>(aligned);
    return DkResult_Success;
}

void dk_arena_free(void* /*user*/, void* /*memory*/) {
}

// Preloaded cache bytes (manifest + 25 DKSH modules).
std::array<std::uint8_t, blob_capacity> g_blob{};
std::size_t g_manifest_size{};
std::array<std::size_t, module_count> g_mod_offset{};
std::array<std::size_t, module_count> g_mod_size{};
bool g_preloaded{};
bool g_start_enabled{true};
bool g_start_swap_order{};
bool g_start_alt_phase{true};
std::uint32_t g_start_debug_view{};
std::uint32_t g_start_guard_mode{2}; // 0=Off, 1=Border, 2=Full, 3=Strong
std::uint32_t g_preset{default_preset};

struct SwapchainSlot {
    void* storage{};
    coexistence::ExternalLayout layout{};
    DkMemBlock mem{};
    DkImage image{};
    bool valid{};
};

std::array<SwapchainSlot, max_swapchain> g_swapchain{};
std::uint32_t g_swapchain_count{};

bool g_init_attempted{};
bool g_ready{};
bool g_has_prev{};
std::uint32_t g_warmup_frames{};
std::uint32_t g_real_frames{};
std::uint32_t g_generated_frames{};
std::uint32_t g_generated_image_idx{0xFFFF'FFFFU};

// Heap-allocated backend objects (placed in our private game-thread arena).
backend::Device* g_device{};
backend::Resources* g_resources{};
constexpr std::uint32_t max_phases = 8;

// Pre-recorded LSFG command lists (one per schedule phase) so deko3d's
// CmdBuf::clear() chunk-chain leak never runs per frame.
std::array<backend::Executor*, max_phases> g_executors{};
std::array<DkCmdList, max_phases> g_cmd_lists{};
std::uint32_t g_cycle_len{};
backend::Plan* g_plan{};
backend::Schedule* g_schedule{};
cache::Loaded* g_cache{};
// Pre-recorded copy/blit command lists (heap-allocated to keep .bss under 0xfa000)
// so each frame submits pre_backup + lsfg + guard + gen_out with only 1 WaitIdle.
constexpr std::uint32_t copy_slice_bytes = DK_MEMBLOCK_ALIGNMENT; // 4 KiB per list
constexpr std::uint32_t copy_slice_count
    = 2U * max_swapchain   // pre_backup[hist][slot]
    + 2U * max_swapchain   // gen_out[guard_on][slot]
    + max_swapchain;       // restore[slot]
struct CopyLists {
    DkMemBlock cmd_mem{};
    DkCmdBuf cmd{};
    std::array<std::array<DkCmdList, max_swapchain>, 2> pre_backup{};
    std::array<std::array<DkCmdList, max_swapchain>, 2> gen_out{};
    std::array<DkCmdList, max_swapchain> restore{};
};
CopyLists* g_copies{};

// Backup of the current real 1080p frame so we can present generated N-0.5
// on slot `index` and real N on the next acquired slot without overwriting it.
DkMemBlock g_real_mem{};
DkImage g_real_image{};

// LSFG Guard v1: lightweight screen-space repair pass (border halos + character/HUD).
struct GuardDkshHeader {
    std::uint32_t magic{};
    std::uint32_t header_size{};
    std::uint32_t control_size{};
    std::uint32_t code_size{};
    std::uint32_t programs_offset{};
    std::uint32_t program_count{};
};
struct alignas(16) GuardParams {
    std::uint32_t width{};
    std::uint32_t height{};
    std::uint32_t mode{};
    std::uint32_t pad{};
};
struct GuardState {
    DkMemBlock img_mem{};
    DkImage image{};
    DkMemBlock desc_mem{};
    DkMemBlock ubo_mem{};
    DkMemBlock code_mem{};
    DkShader shader{};
    DkMemBlock cmd_mem[2]{};
    DkCmdBuf cmd[2]{};
    DkCmdList lists[2]{};
    bool ready{};
    std::uint32_t last_mode{0xFFFF'FFFFU};
};
GuardState* g_guard{};

[[nodiscard]] bool read_gpu_clock_hz(std::uint32_t& out_hz) noexcept {
    if (g_gpu_clk == nullptr || g_gpu_clk->unavailable) {
        return false;
    }
    if (!g_gpu_clk->initialized) {
        if (R_FAILED(clkrstInitialize())) {
            g_gpu_clk->unavailable = true;
            report::note("gpu_clk_unavail", 1, 0);
            return false;
        }
        g_gpu_clk->initialized = true;
    }
    if (!g_gpu_clk->session_open) {
        if (R_FAILED(clkrstOpenSession(&g_gpu_clk->session, PcvModuleId_GPU, 3))) {
            g_gpu_clk->unavailable = true;
            clkrstExit();
            g_gpu_clk->initialized = false;
            report::note("gpu_clk_unavail", 2, 0);
            return false;
        }
        g_gpu_clk->session_open = true;
    }
    return R_SUCCEEDED(clkrstGetClockRate(&g_gpu_clk->session, &out_hz));
}

[[nodiscard]] bool check_gpu_clock_ok() noexcept {
    if (g_gpu_clk == nullptr) {
        return true;
    }
    if (g_gpu_clk->countdown != 0U) {
        --g_gpu_clk->countdown;
        return g_gpu_clk->clock_ok;
    }
    g_gpu_clk->countdown = gpu_poll_period;
    std::uint32_t hz = 0;
    if (!read_gpu_clock_hz(hz)) {
        g_gpu_clk->clock_ok = true; // fail-safe: don't permanently disable FG if clkrst is blocked
        return true;
    }
    const bool ok = (hz >= min_gpu_clock_hz);
    if (!g_gpu_clk->logged || ok != g_gpu_clk->clock_ok) {
        g_gpu_clk->logged = true;
        report::note("gpu_clk_gate", hz / 1'000'000U, ok ? 1ULL : 0ULL);
    }
    g_gpu_clk->clock_ok = ok;
    return ok;
}

[[nodiscard]] std::uint64_t ticks_to_us(const std::uint64_t ticks) noexcept {
    return (ticks * 1'000'000ULL) / tick_freq;
}

extern "C" void* _sbrk_r(struct _reent* /*reent*/, const std::ptrdiff_t incr) {
    if (incr < 0) {
        return reinterpret_cast<void*>(-1);
    }
    const std::size_t need = static_cast<std::size_t>(incr);
    if (g_big_heap != nullptr) {
        const std::size_t aligned = (g_big_used + 15U) & ~static_cast<std::size_t>(15U);
        if (aligned <= g_big_top && need <= g_big_top - aligned) {
            void* const ptr = g_big_heap + aligned;
            g_big_used = aligned + need;
            return ptr;
        }
        return reinterpret_cast<void*>(-1);
    }
    const std::size_t aligned = (g_boot_used + 15U) & ~static_cast<std::size_t>(15U);
    if (aligned <= sizeof(g_boot_heap) && need <= sizeof(g_boot_heap) - aligned) {
        void* const ptr = g_boot_heap + aligned;
        g_boot_used = aligned + need;
        return ptr;
    }
    return reinterpret_cast<void*>(-1);
}

[[nodiscard]] bool read_into_blob(
    const char* const path, std::size_t& cursor, std::size_t& out_size) noexcept {
    FILE* const file = SaltySDCore_fopen(path, "rb");
    if (file == nullptr) {
        return false;
    }
    std::size_t total = 0;
    while (cursor + total < g_blob.size()) {
        const std::size_t chunk = SaltySDCore_fread(
            g_blob.data() + cursor + total, 1, g_blob.size() - cursor - total, file);
        if (chunk == 0) {
            break;
        }
        total += chunk;
    }
    SaltySDCore_fclose(file);
    if (total == 0) {
        return false;
    }
    out_size = total;
    cursor += total;
    return true;
}

[[nodiscard]] bool grow_plugin_heap(std::uint64_t& out_mb) noexcept {
    const auto alloc_fn = reinterpret_cast<AlignedAllocFn>(
        SaltySDCore_FindSymbolBuiltin("aligned_alloc"));
    if (alloc_fn == nullptr) {
        return false;
    }
    constexpr std::array<std::size_t, 3> candidates{
        64U * 1024U * 1024U,
        48U * 1024U * 1024U,
        32U * 1024U * 1024U,
    };
    for (const std::size_t bytes : candidates) {
        void* const block = alloc_fn(DK_MEMBLOCK_ALIGNMENT, bytes);
        if (block != nullptr) {
            g_big_heap = static_cast<std::uint8_t*>(block);
            g_big_size = bytes;
            g_big_used = 0;
            g_big_top = bytes;
            out_mb = bytes / (1024U * 1024U);
            return true;
        }
    }
    return false;
}

[[nodiscard]] DkImageFormat dk_format_for_nvn(const std::uint32_t nvn_format) noexcept {
    switch (nvn_format) {
    case 56U: // NVN_FORMAT_RGBA8_SRGB
        return DkImageFormat_RGBA8_Unorm_sRGB;
    case 58U: // NVN_FORMAT_BGRA8
        return DkImageFormat_BGRA8_Unorm;
    case 60U: // NVN_FORMAT_BGRA8_SRGB
        return DkImageFormat_BGRA8_Unorm_sRGB;
    case 38U: // NVN_FORMAT_RGBX8
        return DkImageFormat_RGBX8_Unorm;
    default:
        return DkImageFormat_RGBA8_Unorm;
    }
}

[[nodiscard]] bool wrap_swapchain(const DkDevice device) noexcept {
    for (std::uint32_t i = 0; i < g_swapchain_count; ++i) {
        SwapchainSlot& slot = g_swapchain[i];
        if (slot.storage == nullptr || !slot.layout.valid()) {
            return false;
        }
        DkImageLayoutMaker maker;
        dkImageLayoutMakerDefaults(&maker, device);
        maker.type = DkImageType_2D;
        maker.flags = ((slot.layout.flags & 0x08U) != 0U ? DkImageFlags_HwCompression : 0U)
            | DkImageFlags_UsageRender
            | DkImageFlags_UsagePresent
            | DkImageFlags_Usage2DEngine;
        maker.format = dk_format_for_nvn(slot.layout.format);
        maker.msMode = DkMsMode_1x;
        maker.dimensions[0] = slot.layout.width;
        maker.dimensions[1] = slot.layout.height;
        maker.dimensions[2] = 1;
        maker.mipLevels = 1;

        DkImageLayout layout{};
        dkImageLayoutInitialize(&layout, &maker);
        const DkResult lr = dkImageLayoutApplyExternal(&layout,
            slot.layout.storage_class & 0xFFU,
            slot.layout.storage_size,
            static_cast<std::uint32_t>(slot.layout.storage_alignment));
        if (lr != DkResult_Success) {
            return false;
        }

        DkMemBlockMaker mm;
        dkMemBlockMakerDefaults(&mm, device, static_cast<std::uint32_t>(slot.layout.pool_size));
        mm.storage = slot.storage;
        mm.flags = DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image;
        slot.mem = dkMemBlockCreate(&mm);
        if (slot.mem == nullptr) {
            return false;
        }
        dkImageInitialize(&slot.image, &layout, slot.mem,
            static_cast<std::uint32_t>(slot.layout.storage_offset));
        slot.valid = true;
    }
    return g_swapchain_count >= 2;
}

[[nodiscard]] bool create_real_backup(const DkDevice device) noexcept {
    const coexistence::ExternalLayout& ref = g_swapchain[0].layout;
    DkImageLayoutMaker maker;
    dkImageLayoutMakerDefaults(&maker, device);
    maker.type = DkImageType_2D;
    maker.flags = DkImageFlags_UsageRender | DkImageFlags_Usage2DEngine;
    maker.format = DkImageFormat_RGBA8_Unorm;
    maker.msMode = DkMsMode_1x;
    maker.dimensions[0] = ref.width;
    maker.dimensions[1] = ref.height;
    maker.dimensions[2] = 1;
    maker.mipLevels = 1;

    DkImageLayout layout{};
    dkImageLayoutInitialize(&layout, &maker);
    const std::uint64_t size = dkImageLayoutGetSize(&layout);
    const std::uint64_t mask = DK_MEMBLOCK_ALIGNMENT - 1ULL;
    const std::uint32_t rounded = static_cast<std::uint32_t>((size + mask) & ~mask);

    DkMemBlockMaker mm;
    dkMemBlockMakerDefaults(&mm, device, rounded);
    mm.flags = DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image;
    g_real_mem = dkMemBlockCreate(&mm);
    if (g_real_mem == nullptr) {
        return false;
    }
    dkImageInitialize(&g_real_image, &layout, g_real_mem, 0);
    return true;
}

[[nodiscard]] DkCmdList record_copy_list(
    CopyLists& c, const std::uint32_t slice_idx,
    const DkImage* const src, const DkImage* const dst,
    const std::uint32_t sw, const std::uint32_t sh,
    const std::uint32_t dw, const std::uint32_t dh,
    const bool blit) noexcept {
    dkCmdBufClear(c.cmd);
    dkCmdBufAddMemory(c.cmd, c.cmd_mem, slice_idx * copy_slice_bytes, copy_slice_bytes);
    dkCmdBufBarrier(c.cmd, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
    DkImageView sv;
    dkImageViewDefaults(&sv, src);
    DkImageView dv;
    dkImageViewDefaults(&dv, dst);
    const DkImageRect sr{0, 0, 0, sw, sh, 1};
    const DkImageRect dr{0, 0, 0, dw, dh, 1};
    if (blit) {
        dkCmdBufBlitImage(c.cmd, &sv, &sr, &dv, &dr, DkBlitFlag_FilterLinear, 0);
    } else {
        dkCmdBufCopyImage(c.cmd, &sv, &sr, &dv, &dr, 0);
    }
    dkCmdBufBarrier(c.cmd, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
    return dkCmdBufFinishList(c.cmd);
}

[[nodiscard]] DkCmdList record_pre_backup_list(
    CopyLists& c, const std::uint32_t slice_idx,
    const DkImage* const src, const DkImage* const hist_dst,
    const std::uint32_t sw, const std::uint32_t sh,
    const std::uint32_t dw, const std::uint32_t dh,
    const bool blit) noexcept {
    dkCmdBufClear(c.cmd);
    dkCmdBufAddMemory(c.cmd, c.cmd_mem, slice_idx * copy_slice_bytes, copy_slice_bytes);
    dkCmdBufBarrier(c.cmd, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
    DkImageView sv;
    dkImageViewDefaults(&sv, src);
    DkImageView hv;
    dkImageViewDefaults(&hv, hist_dst);
    DkImageView rv;
    dkImageViewDefaults(&rv, &g_real_image);
    const DkImageRect sr{0, 0, 0, sw, sh, 1};
    const DkImageRect hr{0, 0, 0, dw, dh, 1};
    if (blit) {
        dkCmdBufBlitImage(c.cmd, &sv, &sr, &hv, &hr, DkBlitFlag_FilterLinear, 0);
    } else {
        dkCmdBufCopyImage(c.cmd, &sv, &sr, &hv, &hr, 0);
    }
    dkCmdBufCopyImage(c.cmd, &sv, &sr, &rv, &sr, 0);
    dkCmdBufBarrier(c.cmd, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
    return dkCmdBufFinishList(c.cmd);
}

[[nodiscard]] bool build_copy_lists(const DkDevice device) noexcept {
    g_copies = new CopyLists();
    CopyLists& c = *g_copies;
    DkMemBlockMaker cm;
    dkMemBlockMakerDefaults(&cm, device, copy_slice_count * copy_slice_bytes);
    cm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
    c.cmd_mem = dkMemBlockCreate(&cm);
    DkCmdBufMaker cbm;
    dkCmdBufMakerDefaults(&cbm, device);
    c.cmd = dkCmdBufCreate(&cbm);
    if (c.cmd_mem == nullptr || c.cmd == nullptr) {
        return false;
    }

    const DkImage* const gen_img = g_using_v4
        ? framegen_v4::generated_image()
        : g_resources->image(g_generated_image_idx);
    if (gen_img == nullptr) {
        return false;
    }
    const DkImage* const guard_img
        = (g_guard != nullptr && g_guard->ready) ? &g_guard->image : nullptr;

    std::uint32_t slice = 0;
    for (std::uint32_t h = 0; h < 2U; ++h) {
        const DkImage* const hist_dst = g_using_v4
            ? framegen_v4::frame_image(h)
            : g_resources->image(h);
        if (hist_dst == nullptr) {
            return false;
        }
        for (std::uint32_t s = 0; s < g_swapchain_count; ++s) {
            const std::uint32_t sw = g_swapchain[s].layout.width;
            const std::uint32_t sh = g_swapchain[s].layout.height;
            const bool need_scale = (sw != g_fg_width || sh != g_fg_height);
            c.pre_backup[h][s] = record_pre_backup_list(
                c, slice++, &g_swapchain[s].image, hist_dst,
                sw, sh, g_fg_width, g_fg_height, need_scale);
            if (c.pre_backup[h][s] == 0) {
                return false;
            }
        }
    }
    for (std::uint32_t s = 0; s < g_swapchain_count; ++s) {
        const std::uint32_t sw = g_swapchain[s].layout.width;
        const std::uint32_t sh = g_swapchain[s].layout.height;
        const bool need_scale = (sw != g_fg_width || sh != g_fg_height);
        c.gen_out[0][s] = record_copy_list(
            c, slice++, gen_img, &g_swapchain[s].image,
            g_fg_width, g_fg_height, sw, sh, need_scale);
        if (c.gen_out[0][s] == 0) {
            return false;
        }
        if (guard_img != nullptr) {
            c.gen_out[1][s] = record_copy_list(
                c, slice++, guard_img, &g_swapchain[s].image,
                g_fg_width, g_fg_height, sw, sh, need_scale);
            if (c.gen_out[1][s] == 0) {
                return false;
            }
        } else {
            c.gen_out[1][s] = c.gen_out[0][s];
        }
        c.restore[s] = record_copy_list(
            c, slice++, &g_real_image, &g_swapchain[s].image,
            sw, sh, sw, sh, false);
        if (c.restore[s] == 0) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool init_guard(const DkDevice device) noexcept {
    g_guard = new GuardState();
    GuardState& g = *g_guard;
    if (guard_dksh_size < sizeof(GuardDkshHeader)) {
        report::note("guard_init_fail", 1, guard_dksh_size);
        return false;
    }
    GuardDkshHeader hdr{};
    std::memcpy(&hdr, guard_dksh, sizeof(hdr));
    if (hdr.control_size == 0 || hdr.code_size == 0
        || hdr.control_size + hdr.code_size > guard_dksh_size) {
        report::note("guard_init_fail", 2, hdr.code_size);
        return false;
    }

    const DkImage* const h0 = g_using_v4 ? framegen_v4::frame_image(0) : g_resources->image(0);
    const DkImage* const h1 = g_using_v4 ? framegen_v4::frame_image(1) : g_resources->image(1);
    const DkImage* const gen = g_using_v4
        ? framegen_v4::generated_image()
        : g_resources->image(g_generated_image_idx);
    if (h0 == nullptr || h1 == nullptr || gen == nullptr) {
        report::note("guard_init_fail", 3, 0);
        return false;
    }

    // Output image (RGBA8_Unorm, g_fg_width x g_fg_height).
    DkImageLayoutMaker lm;
    dkImageLayoutMakerDefaults(&lm, device);
    lm.type = DkImageType_2D;
    lm.flags = DkImageFlags_UsageLoadStore | DkImageFlags_Usage2DEngine;
    lm.format = DkImageFormat_RGBA8_Unorm;
    lm.dimensions[0] = g_fg_width;
    lm.dimensions[1] = g_fg_height;
    DkImageLayout layout{};
    dkImageLayoutInitialize(&layout, &lm);
    const std::uint64_t mask = DK_MEMBLOCK_ALIGNMENT - 1ULL;
    const std::uint32_t img_bytes = static_cast<std::uint32_t>((dkImageLayoutGetSize(&layout) + mask) & ~mask);
    DkMemBlockMaker imm;
    dkMemBlockMakerDefaults(&imm, device, img_bytes);
    imm.flags = DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image;
    g.img_mem = dkMemBlockCreate(&imm);
    if (g.img_mem == nullptr) {
        report::note("guard_init_fail", 4, img_bytes);
        return false;
    }
    dkImageInitialize(&g.image, &layout, g.img_mem, 0);

    // Descriptors: 4 images (0=h0, 1=h1, 2=gen, 3=out_storage) + 1 sampler.
    constexpr std::uint32_t desc_sz = sizeof(DkImageDescriptor);
    constexpr std::uint32_t samp_off = 4U * desc_sz;
    DkMemBlockMaker dmm;
    dkMemBlockMakerDefaults(&dmm, device, DK_MEMBLOCK_ALIGNMENT);
    dmm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
    g.desc_mem = dkMemBlockCreate(&dmm);
    if (g.desc_mem == nullptr) {
        report::note("guard_init_fail", 5, 0);
        return false;
    }
    auto* const table = static_cast<std::uint8_t*>(dkMemBlockGetCpuAddr(g.desc_mem));
    const std::array<const DkImage*, 4> imgs{h0, h1, gen, &g.image};
    for (std::uint32_t i = 0; i < 4U; ++i) {
        DkImageView iv;
        dkImageViewDefaults(&iv, imgs[i]);
        dkImageDescriptorInitialize(
            reinterpret_cast<DkImageDescriptor*>(table + i * desc_sz),
            &iv, i == 3U, false);
    }
    DkSampler samp;
    dkSamplerDefaults(&samp);
    samp.minFilter = DkFilter_Nearest;
    samp.magFilter = DkFilter_Nearest;
    samp.wrapMode[0] = DkWrapMode_ClampToEdge;
    samp.wrapMode[1] = DkWrapMode_ClampToEdge;
    samp.wrapMode[2] = DkWrapMode_ClampToEdge;
    dkSamplerDescriptorInitialize(
        reinterpret_cast<DkSamplerDescriptor*>(table + samp_off), &samp);

    // Uniform buffer (width, height, mode, pad). Uncached at both ends so live
    // overlay toggles take effect immediately without stale L2 cache reads.
    DkMemBlockMaker umm;
    dkMemBlockMakerDefaults(&umm, device, DK_MEMBLOCK_ALIGNMENT);
    umm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuUncached;
    g.ubo_mem = dkMemBlockCreate(&umm);
    if (g.ubo_mem == nullptr) {
        report::note("guard_init_fail", 6, 0);
        return false;
    }
    const GuardParams gp{g_fg_width, g_fg_height, g_start_guard_mode, 0U};
    std::memcpy(dkMemBlockGetCpuAddr(g.ubo_mem), &gp, sizeof(gp));
    g.last_mode = g_start_guard_mode;

    // Shader code memory.
    const std::uint32_t code_bytes = static_cast<std::uint32_t>(
        (static_cast<std::uint64_t>(hdr.code_size) + DK_SHADER_CODE_UNUSABLE_SIZE + mask) & ~mask);
    DkMemBlockMaker cmm;
    dkMemBlockMakerDefaults(&cmm, device, code_bytes);
    cmm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Code;
    g.code_mem = dkMemBlockCreate(&cmm);
    if (g.code_mem == nullptr) {
        report::note("guard_init_fail", 7, code_bytes);
        return false;
    }
    std::memcpy(dkMemBlockGetCpuAddr(g.code_mem), guard_dksh + hdr.control_size, hdr.code_size);
    DkShaderMaker sm;
    dkShaderMakerDefaults(&sm, g.code_mem, 0);
    sm.control = guard_dksh;
    dkShaderInitialize(&g.shader, &sm);
    if (!dkShaderIsValid(&g.shader)) {
        report::note("guard_init_fail", 8, 0);
        return false;
    }

    // Pre-record 2 command lists (parity 0: prev=1,curr=0; parity 1: prev=0,curr=1).
    const DkGpuAddr img_desc_addr = dkMemBlockGetGpuAddr(g.desc_mem);
    const DkGpuAddr samp_desc_addr = img_desc_addr + samp_off;
    const DkGpuAddr ubo_addr = dkMemBlockGetGpuAddr(g.ubo_mem);
    const std::uint32_t gx = (g_fg_width + 15U) / 16U;
    const std::uint32_t gy = (g_fg_height + 15U) / 16U;

    for (std::uint32_t parity = 0; parity < 2U; ++parity) {
        DkMemBlockMaker qcm;
        dkMemBlockMakerDefaults(&qcm, device, DK_MEMBLOCK_ALIGNMENT);
        qcm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
        g.cmd_mem[parity] = dkMemBlockCreate(&qcm);
        DkCmdBufMaker cbm;
        dkCmdBufMakerDefaults(&cbm, device);
        g.cmd[parity] = dkCmdBufCreate(&cbm);
        if (g.cmd_mem[parity] == nullptr || g.cmd[parity] == nullptr) {
            report::note("guard_init_fail", 9, parity);
            return false;
        }
        const DkCmdBuf cmd = g.cmd[parity];
        dkCmdBufClear(cmd);
        dkCmdBufAddMemory(cmd, g.cmd_mem[parity], 0, DK_MEMBLOCK_ALIGNMENT);
        dkCmdBufBindImageDescriptorSet(cmd, img_desc_addr, 4U);
        dkCmdBufBindSamplerDescriptorSet(cmd, samp_desc_addr, 1U);
        dkCmdBufBarrier(cmd, DkBarrier_Full,
            DkInvalidateFlags_Descriptors | DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
        const DkShader* const sp = &g.shader;
        dkCmdBufBindShaders(cmd, DkStageFlag_Compute, &sp, 1);
        dkCmdBufBindUniformBuffer(cmd, DkStage_Compute, 0, ubo_addr, 0x100U);
        const std::array<DkResHandle, 3> tex{
            dkMakeTextureHandle(parity == 0U ? 1U : 0U, 0U), // prev
            dkMakeTextureHandle(parity == 0U ? 0U : 1U, 0U), // curr
            dkMakeTextureHandle(2U, 0U),                     // gen
        };
        const std::array<DkResHandle, 1> out_img{dkMakeImageHandle(3U)};
        dkCmdBufBindTextures(cmd, DkStage_Compute, 0, tex.data(), 3U);
        dkCmdBufBindImages(cmd, DkStage_Compute, 0, out_img.data(), 1U);
        dkCmdBufDispatchCompute(cmd, gx, gy, 1U);
        dkCmdBufBarrier(cmd, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
        g.lists[parity] = dkCmdBufFinishList(cmd);
        if (g.lists[parity] == 0) {
            report::note("guard_init_fail", 10, parity);
            return false;
        }
    }

    g.ready = true;
    report::note("guard_init_ok", g_fg_width, g_fg_height);
    return true;
}

void update_guard_mode(const std::uint32_t mode) noexcept {
    if (g_guard == nullptr || !g_guard->ready || g_guard->last_mode == mode
        || g_guard->ubo_mem == nullptr) {
        return;
    }
    const GuardParams gp{g_fg_width, g_fg_height, mode, 0U};
    std::memcpy(dkMemBlockGetCpuAddr(g_guard->ubo_mem), &gp, sizeof(gp));
    g_guard->last_mode = mode;
}

void init() noexcept {
    g_init_attempted = true;
    if (!g_preloaded || !nv_session::captured()) {
        report::note("fg_init", 0, !g_preloaded ? 1ULL : 2ULL);
        return;
    }

    std::uint64_t arena_mb = 0;
    if (!grow_plugin_heap(arena_mb)) {
        report::note("fg_init", 0, 3);
        return;
    }

    if (g_use_native_res) {
        g_fg_width = g_swapchain[0].layout.width;
        g_fg_height = g_swapchain[0].layout.height;
    } else {
        g_fg_width = g_swapchain[0].layout.width < 1280U ? g_swapchain[0].layout.width : 1280U;
        g_fg_height = g_swapchain[0].layout.height < 720U ? g_swapchain[0].layout.height : 720U;
    }

    if (g_using_v4) {
        DkDeviceMaker dm;
        dkDeviceMakerDefaults(&dm);
        dm.userData = nullptr;
        dm.cbAlloc = &dk_arena_alloc;
        dm.cbFree = &dk_arena_free;
        DkDevice dk_dev = dkDeviceCreate(&dm);
        if (dk_dev == nullptr) {
            report::note("fg_init", 0, 8);
            return;
        }
        DkQueueMaker qm;
        dkQueueMakerDefaults(&qm, dk_dev);
        qm.flags = DkQueueFlags_Graphics | DkQueueFlags_Compute | DkQueueFlags_MediumPrio
            | DkQueueFlags_DisableZcull;
        qm.commandMemorySize = DK_QUEUE_MIN_CMDMEM_SIZE;
        qm.flushThreshold = DK_QUEUE_MIN_CMDMEM_SIZE / 8U;
        const std::uint32_t scratch = framegen_v4::max_scratch_bytes();
        if (scratch != 0) {
            constexpr std::uint32_t alignment = DK_PER_WARP_SCRATCH_MEM_ALIGNMENT;
            qm.perWarpScratchMemorySize = (scratch + alignment - 1U) & ~(alignment - 1U);
        }
        DkQueue dk_q = dkQueueCreate(&qm);
        if (dk_q == nullptr) {
            dkDeviceDestroy(dk_dev);
            report::note("fg_init", 0, 9);
            return;
        }
        g_device = new backend::Device();
        if (!succeeded(g_device->adopt(dk_dev, dk_q))) {
            dkQueueDestroy(dk_q);
            dkDeviceDestroy(dk_dev);
            report::note("fg_init", 0, 10);
            return;
        }
        if (!wrap_swapchain(g_device->handle()) || !create_real_backup(g_device->handle())) {
            report::note("fg_init", 0, 11);
            return;
        }
        if (!framegen_v4::init(g_device->handle(), g_fg_width, g_fg_height, g_preset)) {
            report::note("fg_init", 0, 15);
            return;
        }
        (void)init_guard(g_device->handle());
        g_gpu_clk = new GpuClkState();
        if (!build_copy_lists(g_device->handle())) {
            report::note("fg_init", 0, 14);
            return;
        }
        report::note("fg_live_ready", arena_mb, 400);
        g_ready = true;
        return;
    }

    std::array<std::span<const std::uint8_t>, module_count> modules{};
    for (std::uint32_t i = 0; i < module_count; ++i) {
        modules[i] = {g_blob.data() + g_mod_offset[i], g_mod_size[i]};
    }

    g_cache = new cache::Loaded();
    if (!succeeded(cache::read_from_memory(
            {g_blob.data(), g_manifest_size}, modules, *g_cache))) {
        report::note("fg_init", 0, 4);
        return;
    }

    const backend::Request req{
        .config = g_cache->graph.config,
        .precision = cache::Precision::high,
        .output = {.width = g_fg_width, .height = g_fg_height},
        .memory_budget_bytes = 64ULL * 1024U * 1024U,
    };
    g_plan = new backend::Plan();
    backend::Rejection why{};
    if (!backend::accept(*g_cache, req, *g_plan, why)) {
        report::note("fg_init", 0, 5);
        return;
    }

    for (std::uint32_t i = 0; i < g_plan->images.size(); ++i) {
        if (g_plan->images[i].role == graph::ImageRole::generated) {
            g_generated_image_idx = i;
            break;
        }
    }
    if (g_generated_image_idx == 0xFFFF'FFFFU) {
        report::note("fg_init", 0, 6);
        return;
    }

    g_schedule = new backend::Schedule();
    if (!succeeded(backend::schedule(g_cache->graph, *g_schedule))) {
        report::note("fg_init", 0, 7);
        return;
    }

    DkDeviceMaker dm;
    dkDeviceMakerDefaults(&dm);
    dm.userData = nullptr;
    dm.cbAlloc = &dk_arena_alloc;
    dm.cbFree = &dk_arena_free;
    DkDevice dk_dev = dkDeviceCreate(&dm);
    if (dk_dev == nullptr) {
        report::note("fg_init", 0, 8);
        return;
    }

    DkQueueMaker qm;
    dkQueueMakerDefaults(&qm, dk_dev);
    qm.flags = DkQueueFlags_Graphics | DkQueueFlags_Compute | DkQueueFlags_MediumPrio
        | DkQueueFlags_DisableZcull;
    qm.commandMemorySize = DK_QUEUE_MIN_CMDMEM_SIZE;
    qm.flushThreshold = DK_QUEUE_MIN_CMDMEM_SIZE / 8U;
    if (g_plan->max_scratch_bytes_per_warp != 0) {
        constexpr std::uint32_t alignment = DK_PER_WARP_SCRATCH_MEM_ALIGNMENT;
        qm.perWarpScratchMemorySize
            = (g_plan->max_scratch_bytes_per_warp + alignment - 1U) & ~(alignment - 1U);
    }
    DkQueue dk_q = dkQueueCreate(&qm);
    if (dk_q == nullptr) {
        dkDeviceDestroy(dk_dev);
        report::note("fg_init", 0, 9);
        return;
    }

    g_device = new backend::Device();
    if (!succeeded(g_device->adopt(dk_dev, dk_q))) {
        dkQueueDestroy(dk_q);
        dkDeviceDestroy(dk_dev);
        report::note("fg_init", 0, 10);
        return;
    }

    if (!wrap_swapchain(g_device->handle()) || !create_real_backup(g_device->handle())) {
        report::note("fg_init", 0, 11);
        return;
    }

    g_resources = new backend::Resources();
    const backend::ResourceOptions ropt{
        .own_imported_images = true,
        .copyable_images = true,
        .memory_budget_bytes = 64ULL * 1024U * 1024U,
    };
    if (!succeeded(g_resources->create(*g_device, *g_cache, *g_plan, ropt))) {
        report::note("fg_init", 0, 12);
        return;
    }

    g_cycle_len = g_schedule->cycle;
    if (g_cycle_len == 0 || g_cycle_len > max_phases) {
        report::note("fg_init", 0, 13);
        return;
    }
    for (std::uint32_t phase = 0; phase < g_cycle_len; ++phase) {
        g_executors[phase] = new backend::Executor();
        if (!succeeded(g_executors[phase]->create(*g_device, *g_cache, *g_plan, *g_resources, {}))) {
            report::note("fg_init", 0, 13);
            return;
        }
        g_executors[phase]->begin();
        if (!succeeded(g_executors[phase]->record_chain(*g_schedule, phase))
            || !succeeded(g_executors[phase]->finish(g_cmd_lists[phase]))
            || g_cmd_lists[phase] == 0) {
            report::note("fg_init", 0, 13);
            return;
        }
    }

    (void)init_guard(g_device->handle());
    g_gpu_clk = new GpuClkState();

    if (!build_copy_lists(g_device->handle())) {
        report::note("fg_init", 0, 14);
        return;
    }

    report::note("fg_live_ready", arena_mb, g_generated_image_idx);
    g_ready = true;
}

} // namespace

void load_config() noexcept {
    g_start_enabled = true;
    g_start_swap_order = false; // Gen -> Real
    g_start_alt_phase = true;   // Alt (f)
    g_start_debug_view = 0;     // Normal 60
    g_start_guard_mode = 2;     // Full (Border + Character/HUD)
    g_preset = default_preset;
    g_use_native_res = false;
    g_model_choice = 0;

    FILE* const file = SaltySDCore_fopen(fg_config_path, "rb");
    if (file == nullptr) {
        return;
    }
    std::array<char, 256> text{};
    const std::size_t n = SaltySDCore_fread(text.data(), 1, text.size() - 1U, file);
    SaltySDCore_fclose(file);
    text[n] = '\0';

    const std::string_view view{text.data(), n};
    if (const std::size_t pos = view.find("enabled="); pos != std::string_view::npos) {
        g_start_enabled = (view[pos + 8U] != '0');
    }
    if (const std::size_t pos = view.find("preset="); pos != std::string_view::npos) {
        const char ch = view[pos + 7U];
        if (ch >= '0' && ch <= '5') {
            g_preset = static_cast<std::uint32_t>(ch - '0');
        }
    }
    if (const std::size_t pos = view.find("res="); pos != std::string_view::npos) {
        g_use_native_res = (view[pos + 4U] == '1');
    }
    if (const std::size_t pos = view.find("model="); pos != std::string_view::npos) {
        g_model_choice = (view[pos + 6U] == '1') ? 1U : 0U;
    }
    if (const std::size_t pos = view.find("order="); pos != std::string_view::npos) {
        g_start_swap_order = (view[pos + 6U] == '1');
    }
    if (const std::size_t pos = view.find("phase="); pos != std::string_view::npos) {
        g_start_alt_phase = (view[pos + 6U] != '0');
    }
    if (const std::size_t pos = view.find("view="); pos != std::string_view::npos) {
        const char ch = view[pos + 5U];
        if (ch >= '0' && ch <= '2') {
            g_start_debug_view = static_cast<std::uint32_t>(ch - '0');
        }
    }
    if (const std::size_t pos = view.find("guard="); pos != std::string_view::npos) {
        const char ch = view[pos + 6U];
        if (ch >= '0' && ch <= '3') {
            g_start_guard_mode = static_cast<std::uint32_t>(ch - '0');
        }
    }
}

bool preload() noexcept {
    load_config();
    const std::uint32_t initial_flags = (g_start_enabled ? 1U : 0U)
        | (g_start_swap_order ? (1U << 8U) : 0U)
        | (g_start_alt_phase ? (1U << 9U) : 0U)
        | ((g_start_debug_view & 3U) << 10U)
        | ((g_start_guard_mode & 3U) << 12U);
    report::init_fg_control(initial_flags, g_preset);

    g_using_v4 = false;
    if (g_model_choice == 1U) {
        if (framegen_v4::preload(g_blob)) {
            g_using_v4 = true;
            g_preloaded = true;
            return true;
        }
        SaltySDCore_printf("lsfg-nx: v4 cache missing, falling back to 3.1\n");
    }

    const char* const cache_dir = preset_dirs[g_preset];
    std::size_t cursor = 0;
    std::array<char, 200> path{};
    std::snprintf(path.data(), path.size(), "%s/manifest.bin", cache_dir);
    if (!read_into_blob(path.data(), cursor, g_manifest_size)) {
        SaltySDCore_printf("lsfg-nx: fg preload manifest failed\n");
        return false;
    }
    for (std::uint32_t i = 0; i < module_count; ++i) {
        std::snprintf(path.data(), path.size(), "%s/%02u.dksh", cache_dir, i);
        g_mod_offset[i] = cursor;
        if (!read_into_blob(path.data(), cursor, g_mod_size[i])) {
            SaltySDCore_printf("lsfg-nx: fg preload module %u failed\n", i);
            return false;
        }
    }
    g_preloaded = true;
    SaltySDCore_printf("lsfg-nx: fg preloaded %lu bytes (preset=%u enabled=%u)\n",
        static_cast<unsigned long>(cursor),
        static_cast<unsigned>(g_preset),
        g_start_enabled ? 1U : 0U);
    return true;
}

void register_swapchain(
    const std::uint32_t index, void* const storage, const coexistence::ExternalLayout& layout) noexcept {
    if (index >= max_swapchain || storage == nullptr) {
        return;
    }
    g_swapchain[index].storage = storage;
    g_swapchain[index].layout = layout;
    if (index + 1U > g_swapchain_count) {
        g_swapchain_count = index + 1U;
    }
}

bool on_present(const PresentCallbacks& cb, const std::uint32_t texture_index) noexcept {
    if (!g_preloaded || g_swapchain_count < max_swapchain || texture_index >= g_swapchain_count) {
        return false;
    }
    if (!g_init_attempted) {
        if (++g_warmup_frames < 60U) {
            return false;
        }
        init();
        return false;
    }
    if (!g_ready || cb.present == nullptr || cb.queue == nullptr || cb.window == nullptr) {
        return false;
    }

    // Live On/Off & debug switches controlled from the Ultrahand overlay.
    const std::uint32_t live_flags = report::fg_live_flags();
    if ((live_flags & 1U) == 0U && g_has_prev) {
        g_has_prev = false;
        report::set_fg_status(false, 0);
        return false;
    }
    if (!report::fg_live_enabled()) {
        g_has_prev = false;
        report::set_fg_status(false, 0);
        return false;
    }
    if (!check_gpu_clock_ok()) {
        g_has_prev = false;
        report::set_fg_status(false, 0);
        return false;
    }
    const bool swap_order = (live_flags & (1U << 8U)) != 0U;
    const bool alt_phase = (live_flags & (1U << 9U)) != 0U;
    const std::uint32_t debug_view = (live_flags >> 10U) & 3U; // 0=Normal, 1=GenOnly, 2=RealOnly
    const std::uint32_t guard_mode = (live_flags >> 12U) & 3U; // 0=Off, 1=Border, 2=Full, 3=Strong

    if (g_copies == nullptr) {
        return false;
    }
    const std::uint32_t hist_slot = g_real_frames & 1U;
    const DkCmdList pre_list = g_copies->pre_backup[hist_slot][texture_index];
    if (pre_list == 0) {
        return false;
    }

    const DkQueue q = g_device->queue();
    const std::uint64_t t_entry = armGetSystemTick();

    // 1. Wait for RDR's GPU work on this real frame to finish.
    if (cb.queue_finish != nullptr) {
        cb.queue_finish(cb.queue);
    }

    const std::uint64_t t0 = armGetSystemTick();
    const std::uint64_t finish_us = ticks_to_us(t0 - t_entry);

    // 2. Downscale real frame N into history[hist_slot] AND back up real N
    //    in one pre-recorded list (1 Barrier_Full instead of 4).
    dkQueueSubmitCommands(q, pre_list);

    if (!g_has_prev) {
        dkQueueFlush(q);
        dkQueueWaitIdle(q);
        g_has_prev = true;
        ++g_real_frames;
        return false;
    }

    // 3. Queue LSFG generation immediately after pre_backup (no WaitIdle in between).
    //    Executor::begin() emits Barrier_Full + L2/Image/Descriptor invalidate.
    const DkCmdList lsfg_list = g_using_v4
        ? framegen_v4::cmd_list(hist_slot)
        : g_cmd_lists[(alt_phase ? g_real_frames : (g_real_frames - 1U)) % g_cycle_len];
    dkQueueSubmitCommands(q, lsfg_list);

    // 4. Optional LSFG Guard v3 post-process (Barrier_Full at both ends).
    const bool use_guard
        = (guard_mode != 0U && g_guard != nullptr && g_guard->ready && debug_view != 2U);
    if (use_guard) {
        update_guard_mode(guard_mode);
        dkQueueSubmitCommands(q, g_guard->lists[hist_slot]);
    }
    const std::uint32_t guard_idx = use_guard ? 1U : 0U;

    // Debug view 2: Real Only (keep history fresh, show original real N).
    if (debug_view == 2U) {
        dkQueueFlush(q);
        dkQueueWaitIdle(q);
        const std::uint64_t lsfg_us = ticks_to_us(armGetSystemTick() - t0);
        ++g_real_frames;
        report::set_fg_status(true, static_cast<std::uint32_t>(lsfg_us));
        return false;
    }

    // Debug view 1: Gen Only (write generated N-0.5 into slot, single wait & present).
    if (debug_view == 1U) {
        const DkCmdList gen_list = g_copies->gen_out[guard_idx][texture_index];
        if (gen_list != 0) {
            dkQueueSubmitCommands(q, gen_list);
        }
        dkQueueFlush(q);
        dkQueueWaitIdle(q);
        const std::uint64_t lsfg_us = ticks_to_us(armGetSystemTick() - t0);
        if (gen_list != 0 && !dkQueueIsInErrorState(q)) {
            cb.present(cb.queue, cb.window, static_cast<int>(texture_index));
            ++g_real_frames;
            ++g_generated_frames;
            report::set_fg_status(true, static_cast<std::uint32_t>(lsfg_us));
            return true;
        }
        ++g_real_frames;
        return false;
    }

    // 5. Batched 2x presentation in strict NVN FIFO order with g_real_image backup.
    //    Replaces 6 dkQueueWaitIdle stalls with 2 (1 before first present, 1 after acquire).
    const bool can_double = (cb.acquire != nullptr && cb.sync != nullptr && cb.sync_wait != nullptr);
    if (!can_double) {
        dkQueueFlush(q);
        dkQueueWaitIdle(q);
        ++g_real_frames;
        return false;
    }

    if (!swap_order) {
        const DkCmdList gen_list = g_copies->gen_out[guard_idx][texture_index];
        if (gen_list != 0) {
            dkQueueSubmitCommands(q, gen_list);
        }
    }
    dkQueueFlush(q);
    dkQueueWaitIdle(q);
    const std::uint64_t t1 = armGetSystemTick();
    const std::uint64_t batch_us = ticks_to_us(t1 - t0);
    if (dkQueueIsInErrorState(q)) {
        if (!swap_order && g_copies->restore[texture_index] != 0) {
            dkQueueSubmitCommands(q, g_copies->restore[texture_index]);
            dkQueueFlush(q);
            dkQueueWaitIdle(q);
        }
        ++g_real_frames;
        return false;
    }

    cb.present(cb.queue, cb.window, static_cast<int>(texture_index));
    std::uint64_t acq_us = 0;
    std::uint64_t restore_us = 0;
    int next_idx = -1;
    if (cb.acquire(cb.window, cb.sync, &next_idx) == 0 && next_idx >= 0
        && static_cast<std::uint32_t>(next_idx) < g_swapchain_count) {
        (void)cb.sync_wait(cb.sync, acquire_timeout_ns);
        const std::uint64_t t2 = armGetSystemTick();
        acq_us = ticks_to_us(t2 - t1);
        const DkCmdList second_list = swap_order
            ? g_copies->gen_out[guard_idx][static_cast<std::uint32_t>(next_idx)]
            : g_copies->restore[static_cast<std::uint32_t>(next_idx)];
        if (second_list != 0) {
            dkQueueSubmitCommands(q, second_list);
            dkQueueFlush(q);
            dkQueueWaitIdle(q);
            restore_us = ticks_to_us(armGetSystemTick() - t2);
            if (!dkQueueIsInErrorState(q)) {
                cb.present(cb.queue, cb.window, next_idx);
            }
        }
    }

    ++g_real_frames;
    ++g_generated_frames;
    report::set_fg_status(true, static_cast<std::uint32_t>(batch_us));
    if (g_generated_frames == 1U || (g_generated_frames % 120U) == 0U) {
        report::note("fg_live", g_generated_frames, batch_us);
        const std::uint64_t a = ((finish_us & 0xFFFF'FFFFULL) << 32) | (batch_us & 0xFFFF'FFFFULL);
        const std::uint64_t b = ((acq_us & 0xFFFF'FFFFULL) << 32) | (restore_us & 0xFFFF'FFFFULL);
        report::note("fg_prof", a, b);
    }
    return true;
}

} // namespace lsfg::plugin::framegen

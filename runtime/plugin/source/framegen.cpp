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
constexpr std::size_t blob_capacity = 512U * 1024U;
constexpr std::uint32_t max_swapchain = 3;
constexpr std::uint64_t tick_freq = 19'200'000ULL;
constexpr std::uint64_t acquire_timeout_ns = 50'000'000ULL; // 50 ms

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
// Pre-recorded copy/blit command lists so every frame runs with zero
// dkCmdBufClear/AddMemory overhead and minimal dkQueueWaitIdle stalls.
constexpr std::uint32_t copy_slice_bytes = 0x1000U;
constexpr std::uint32_t copy_slice_count = 2U * max_swapchain + 2U * max_swapchain; // 12 lists
DkMemBlock g_copy_cmd_mem{};
DkCmdBuf g_copy_cmd{};
std::array<std::array<DkCmdList, max_swapchain>, 2> g_pre_backup_lists{};
std::array<DkCmdList, max_swapchain> g_gen_out_lists{};
std::array<DkCmdList, max_swapchain> g_restore_lists{};

// Backup of the current real 1080p frame so we always preserve strict NVN
// present(texture_index) -> acquire(next_idx) -> present(next_idx) FIFO order.
DkMemBlock g_real_mem{};
DkImage g_real_image{};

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
    const std::uint32_t slice_idx,
    const DkImage* const src, const DkImage* const dst,
    const std::uint32_t sw, const std::uint32_t sh,
    const std::uint32_t dw, const std::uint32_t dh,
    const bool blit) noexcept {
    dkCmdBufClear(g_copy_cmd);
    dkCmdBufAddMemory(g_copy_cmd, g_copy_cmd_mem, slice_idx * copy_slice_bytes, copy_slice_bytes);
    dkCmdBufBarrier(g_copy_cmd, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
    DkImageView sv;
    dkImageViewDefaults(&sv, src);
    DkImageView dv;
    dkImageViewDefaults(&dv, dst);
    const DkImageRect sr{0, 0, 0, sw, sh, 1};
    const DkImageRect dr{0, 0, 0, dw, dh, 1};
    if (blit) {
        dkCmdBufBlitImage(g_copy_cmd, &sv, &sr, &dv, &dr, DkBlitFlag_FilterLinear, 0);
    } else {
        dkCmdBufCopyImage(g_copy_cmd, &sv, &sr, &dv, &dr, 0);
    }
    dkCmdBufBarrier(g_copy_cmd, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
    return dkCmdBufFinishList(g_copy_cmd);
}

[[nodiscard]] DkCmdList record_pre_backup_list(
    const std::uint32_t slice_idx,
    const DkImage* const src, const DkImage* const hist_dst,
    const std::uint32_t sw, const std::uint32_t sh,
    const std::uint32_t dw, const std::uint32_t dh,
    const bool blit) noexcept {
    dkCmdBufClear(g_copy_cmd);
    dkCmdBufAddMemory(g_copy_cmd, g_copy_cmd_mem, slice_idx * copy_slice_bytes, copy_slice_bytes);
    dkCmdBufBarrier(g_copy_cmd, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
    DkImageView sv;
    dkImageViewDefaults(&sv, src);
    DkImageView hv;
    dkImageViewDefaults(&hv, hist_dst);
    DkImageView rv;
    dkImageViewDefaults(&rv, &g_real_image);
    const DkImageRect sr{0, 0, 0, sw, sh, 1};
    const DkImageRect hr{0, 0, 0, dw, dh, 1};
    if (blit) {
        dkCmdBufBlitImage(g_copy_cmd, &sv, &sr, &hv, &hr, DkBlitFlag_FilterLinear, 0);
    } else {
        dkCmdBufCopyImage(g_copy_cmd, &sv, &sr, &hv, &hr, 0);
    }
    dkCmdBufCopyImage(g_copy_cmd, &sv, &sr, &rv, &sr, 0);
    dkCmdBufBarrier(g_copy_cmd, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
    return dkCmdBufFinishList(g_copy_cmd);
}

[[nodiscard]] bool build_copy_lists(const DkDevice device) noexcept {
    const std::uint32_t mem_bytes = copy_slice_count * copy_slice_bytes;
    DkMemBlockMaker cm;
    dkMemBlockMakerDefaults(&cm, device, mem_bytes);
    cm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
    g_copy_cmd_mem = dkMemBlockCreate(&cm);
    DkCmdBufMaker cbm;
    dkCmdBufMakerDefaults(&cbm, device);
    g_copy_cmd = dkCmdBufCreate(&cbm);
    if (g_copy_cmd_mem == nullptr || g_copy_cmd == nullptr) {
        return false;
    }

    const DkImage* const gen_img = g_using_v4
        ? framegen_v4::generated_image()
        : g_resources->image(g_generated_image_idx);
    if (gen_img == nullptr) {
        return false;
    }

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
            g_pre_backup_lists[h][s] = record_pre_backup_list(
                slice++, &g_swapchain[s].image, hist_dst, sw, sh, g_fg_width, g_fg_height, need_scale);
            if (g_pre_backup_lists[h][s] == 0) {
                return false;
            }
        }
    }
    for (std::uint32_t s = 0; s < g_swapchain_count; ++s) {
        const std::uint32_t sw = g_swapchain[s].layout.width;
        const std::uint32_t sh = g_swapchain[s].layout.height;
        const bool need_scale = (sw != g_fg_width || sh != g_fg_height);
        g_gen_out_lists[s] = record_copy_list(
            slice++, gen_img, &g_swapchain[s].image, g_fg_width, g_fg_height, sw, sh, need_scale);
        g_restore_lists[s] = record_copy_list(
            slice++, &g_real_image, &g_swapchain[s].image, sw, sh, sw, sh, false);
        if (g_gen_out_lists[s] == 0 || g_restore_lists[s] == 0) {
            return false;
        }
    }
    return true;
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
}

bool preload() noexcept {
    load_config();
    const std::uint32_t initial_flags = (g_start_enabled ? 1U : 0U)
        | (g_start_swap_order ? (1U << 8U) : 0U)
        | (g_start_alt_phase ? (1U << 9U) : 0U)
        | ((g_start_debug_view & 3U) << 10U);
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
    const bool swap_order = (live_flags & (1U << 8U)) != 0U;
    const bool alt_phase = (live_flags & (1U << 9U)) != 0U;
    const std::uint32_t debug_view = (live_flags >> 10U) & 3U; // 0=Normal, 1=GenOnly, 2=RealOnly

    const std::uint32_t hist_slot = g_real_frames & 1U;
    const DkCmdList pre_list = g_pre_backup_lists[hist_slot][texture_index];
    if (pre_list == 0) {
        return false;
    }

    // 1. Wait for RDR's GPU work on this real frame to finish.
    if (cb.queue_finish != nullptr) {
        cb.queue_finish(cb.queue);
    }

    const DkQueue q = g_device->queue();
    const std::uint64_t t0 = armGetSystemTick();

    // 2. Copy/downscale real frame N into history[hist_slot] AND back up real N
    //    in one combined command list (1 barrier instead of 4).
    dkQueueSubmitCommands(q, pre_list);

    if (!g_has_prev) {
        dkQueueWaitIdle(q);
        g_has_prev = true;
        ++g_real_frames;
        return false;
    }

    // 3. Queue LSFG generation immediately after pre_backup (no WaitIdle in between).
    const DkCmdList lsfg_list = g_using_v4
        ? framegen_v4::cmd_list(hist_slot)
        : g_cmd_lists[(alt_phase ? g_real_frames : (g_real_frames - 1U)) % g_cycle_len];
    dkQueueSubmitCommands(q, lsfg_list);

    // Debug view 2: Real Only (keep history fresh, show original real N untouched).
    if (debug_view == 2U) {
        dkQueueWaitIdle(q);
        const std::uint64_t lsfg_us = ticks_to_us(armGetSystemTick() - t0);
        ++g_real_frames;
        report::set_fg_status(!dkQueueIsInErrorState(q), static_cast<std::uint32_t>(lsfg_us));
        return false;
    }

    // Debug view 1: Gen Only (write generated N-0.5 into slot, single wait & present).
    if (debug_view == 1U) {
        const DkCmdList gen_out = g_gen_out_lists[texture_index];
        if (gen_out == 0) {
            dkQueueWaitIdle(q);
            ++g_real_frames;
            return false;
        }
        dkQueueSubmitCommands(q, gen_out);
        dkQueueWaitIdle(q);
        const std::uint64_t lsfg_us = ticks_to_us(armGetSystemTick() - t0);
        if (dkQueueIsInErrorState(q)) {
            ++g_real_frames;
            return false;
        }
        cb.present(cb.queue, cb.window, static_cast<int>(texture_index));
        ++g_real_frames;
        ++g_generated_frames;
        report::set_fg_status(true, static_cast<std::uint32_t>(lsfg_us));
        return true;
    }

    // 4. Batched 2x presentation in strict NVN FIFO order:
    //    present(texture_index) -> acquire(next_idx) -> sync_wait -> present(next_idx).
    //    Uses pre-recorded lists and only 1 WaitIdle before each present (down from 4).
    const DkCmdList first_list = swap_order ? 0 : g_gen_out_lists[texture_index];
    if (!swap_order && first_list != 0) {
        dkQueueSubmitCommands(q, first_list);
    }
    dkQueueWaitIdle(q);
    const std::uint64_t lsfg_us = ticks_to_us(armGetSystemTick() - t0);
    if (dkQueueIsInErrorState(q)) {
        ++g_real_frames;
        return false;
    }

    bool have_next = false;
    if (cb.acquire != nullptr && cb.sync != nullptr && cb.sync_wait != nullptr) {
        cb.present(cb.queue, cb.window, static_cast<int>(texture_index));
        int next_idx = -1;
        if (cb.acquire(cb.window, cb.sync, &next_idx) == 0
            && next_idx >= 0
            && static_cast<std::uint32_t>(next_idx) < g_swapchain_count) {
            (void)cb.sync_wait(cb.sync, acquire_timeout_ns);
            const DkCmdList second_list = swap_order
                ? g_gen_out_lists[static_cast<std::uint32_t>(next_idx)]
                : g_restore_lists[static_cast<std::uint32_t>(next_idx)];
            if (second_list != 0) {
                dkQueueSubmitCommands(q, second_list);
                dkQueueWaitIdle(q);
                if (!dkQueueIsInErrorState(q)) {
                    cb.present(cb.queue, cb.window, next_idx);
                    have_next = true;
                }
            }
        }
    }

    if (!have_next && !swap_order) {
        // Restore real N if acquire failed (caller will present texture_index).
        if (g_restore_lists[texture_index] != 0) {
            dkQueueSubmitCommands(q, g_restore_lists[texture_index]);
            dkQueueWaitIdle(q);
        }
        ++g_real_frames;
        return false;
    }

    ++g_real_frames;
    ++g_generated_frames;
    report::set_fg_status(true, static_cast<std::uint32_t>(lsfg_us));
    if (g_generated_frames == 1U || (g_generated_frames % 120U) == 0U) {
        report::note("fg_live", g_generated_frames, lsfg_us);
    }
    return true;
}

} // namespace lsfg::plugin::framegen

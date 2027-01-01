// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-3.0-or-later

#include "framegen.hpp"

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

namespace lsfg::plugin::framegen {
namespace {

constexpr const char* cache_dir
    = "sdmc:/switch/lsfg-nx/cache/159d4b9a4c44fecd937bc68ad6ec69cf454dc47174af274a53965e69e4f6e326";
constexpr std::uint32_t module_count = 25;
constexpr std::size_t blob_capacity = 192U * 1024U;
constexpr std::uint32_t max_swapchain = 3;
constexpr std::uint32_t bench_frames = 6;
constexpr std::uint64_t tick_freq = 19'200'000ULL;

using AlignedAllocFn = void* (*)(std::size_t, std::size_t);

// Preloaded performance 1:4 cache bytes (manifest + 25 DKSH modules).
std::array<std::uint8_t, blob_capacity> g_blob{};
std::size_t g_manifest_size{};
std::array<std::size_t, module_count> g_mod_offset{};
std::array<std::size_t, module_count> g_mod_size{};
bool g_preloaded{};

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
std::uint32_t g_frame{};
std::uint32_t g_bench_done{};

// Heap-allocated backend objects (placed in our private game-thread arena).
backend::Device* g_device{};
backend::Resources* g_resources{};
backend::Executor* g_executor{};
backend::Plan* g_plan{};
backend::Schedule* g_schedule{};
cache::Loaded* g_cache{};
DkMemBlock g_copy_cmd_mem{};
DkCmdBuf g_copy_cmd{};

[[nodiscard]] std::uint64_t ticks_to_us(const std::uint64_t ticks) noexcept {
    return (ticks * 1'000'000ULL) / tick_freq;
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

// Boot heap for static constructors (__libc_init_array) and small metadata,
// followed by a private game-thread arena handed to deko3d + std::vector.
alignas(0x1000) std::uint8_t g_boot_heap[64U * 1024U]{};
std::size_t g_boot_used{};
std::uint8_t* g_big_heap{};
std::size_t g_big_size{};
std::size_t g_big_used{};

extern "C" void* _sbrk_r(struct _reent* /*reent*/, const std::ptrdiff_t incr) {
    if (incr < 0) {
        return reinterpret_cast<void*>(-1);
    }
    const std::size_t need = static_cast<std::size_t>(incr);
    if (g_big_heap != nullptr) {
        const std::size_t aligned = (g_big_used + 15U) & ~static_cast<std::size_t>(15U);
        if (aligned <= g_big_size && need <= g_big_size - aligned) {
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
            out_mb = bytes / (1024U * 1024U);
            return true;
        }
    }
    return false;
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
        maker.flags = DkImageFlags_HwCompression
            | DkImageFlags_UsageRender
            | DkImageFlags_UsagePresent
            | ((slot.layout.flags & 0x04U) != 0U ? DkImageFlags_Usage2DEngine : 0U);
        maker.format = DkImageFormat_RGBA8_Unorm;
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

constexpr std::uint32_t fg_width = 1280;
constexpr std::uint32_t fg_height = 720;

void init() noexcept {
    g_init_attempted = true;
    if (!g_preloaded) {
        report::note("fg_init", 0, 1);
        return;
    }
    if (!nv_session::captured()) {
        report::note("fg_init", 0, 2);
        return;
    }

    std::uint64_t arena_mb = 0;
    if (!grow_plugin_heap(arena_mb)) {
        report::note("fg_init", 0, 3);
        return;
    }
    report::note("fg_heap_mb", arena_mb, g_swapchain_count);

    std::array<std::span<const std::uint8_t>, module_count> modules{};
    for (std::uint32_t i = 0; i < module_count; ++i) {
        modules[i] = {g_blob.data() + g_mod_offset[i], g_mod_size[i]};
    }

    g_cache = new cache::Loaded();
    const ErrorCode loaded = cache::read_from_memory(
        {g_blob.data(), g_manifest_size}, modules, *g_cache);
    if (!succeeded(loaded)) {
        report::note("fg_init_cache", 0, static_cast<std::uint64_t>(loaded));
        return;
    }

    const graph::Extent extent{.width = fg_width, .height = fg_height};
    const backend::Request req{
        .config = g_cache->graph.config,
        .precision = cache::Precision::high,
        .output = extent,
        .memory_budget_bytes = 64ULL * 1024U * 1024U,
    };

    g_plan = new backend::Plan();
    backend::Rejection why{};
    if (!backend::accept(*g_cache, req, *g_plan, why)) {
        report::note("fg_init_accept", static_cast<std::uint64_t>(why.code), why.observed);
        return;
    }

    g_schedule = new backend::Schedule();
    if (!succeeded(backend::schedule(g_cache->graph, *g_schedule))) {
        report::note("fg_init", 0, 6);
        return;
    }

    DkDeviceMaker dm;
    dkDeviceMakerDefaults(&dm);
    DkDevice dk_dev = dkDeviceCreate(&dm);
    if (dk_dev == nullptr) {
        report::note("fg_init", 0, 7);
        return;
    }

    DkQueueMaker qm;
    dkQueueMakerDefaults(&qm, dk_dev);
    qm.flags = DkQueueFlags_Graphics | DkQueueFlags_Compute | DkQueueFlags_MediumPrio | DkQueueFlags_DisableZcull;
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
        report::note("fg_init", 0, 7);
        return;
    }

    g_device = new backend::Device();
    if (!succeeded(g_device->adopt(dk_dev, dk_q))) {
        dkQueueDestroy(dk_q);
        dkDeviceDestroy(dk_dev);
        report::note("fg_init", 0, 7);
        return;
    }

    if (!wrap_swapchain(g_device->handle())) {
        report::note("fg_init", 0, 8);
        return;
    }

    g_resources = new backend::Resources();
    const backend::ResourceOptions ropt{
        .own_imported_images = true,
        .copyable_images = true,
        .memory_budget_bytes = 64ULL * 1024U * 1024U,
    };
    if (!succeeded(g_resources->create(*g_device, *g_cache, *g_plan, ropt))) {
        report::note("fg_init_res", 0, g_resources->allocation().total());
        return;
    }

    g_executor = new backend::Executor();
    if (!succeeded(g_executor->create(*g_device, *g_cache, *g_plan, *g_resources, {}))) {
        report::note("fg_init", 0, 10);
        return;
    }

    DkMemBlockMaker cm;
    dkMemBlockMakerDefaults(&cm, g_device->handle(), DK_MEMBLOCK_ALIGNMENT);
    cm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
    g_copy_cmd_mem = dkMemBlockCreate(&cm);
    DkCmdBufMaker cbm;
    dkCmdBufMakerDefaults(&cbm, g_device->handle());
    g_copy_cmd = dkCmdBufCreate(&cbm);
    if (g_copy_cmd_mem == nullptr || g_copy_cmd == nullptr) {
        report::note("fg_init", 0, 11);
        return;
    }

    report::note("fg_init_ok",
        g_resources->allocation().total() / 1024ULL,
        (static_cast<std::uint64_t>(g_plan->flow.width) << 32) | g_plan->flow.height);
    g_ready = true;
}

[[nodiscard]] bool copy_swapchain_to_history(
    const std::uint32_t swap_idx, const std::uint32_t hist_idx, std::uint64_t& out_us) noexcept {
    const DkImage* const dst = g_resources->image(hist_idx);
    if (dst == nullptr || !g_swapchain[swap_idx].valid) {
        return false;
    }
    const std::uint64_t t0 = armGetSystemTick();
    dkCmdBufClear(g_copy_cmd);
    dkCmdBufAddMemory(g_copy_cmd, g_copy_cmd_mem, 0, DK_MEMBLOCK_ALIGNMENT);
    DkImageView src_view;
    dkImageViewDefaults(&src_view, &g_swapchain[swap_idx].image);
    DkImageView dst_view;
    dkImageViewDefaults(&dst_view, dst);
    const DkImageRect src_rect{0, 0, 0,
        g_swapchain[swap_idx].layout.width, g_swapchain[swap_idx].layout.height, 1};
    const DkImageRect dst_rect{0, 0, 0, fg_width, fg_height, 1};
    dkCmdBufBlitImage(
        g_copy_cmd, &src_view, &src_rect, &dst_view, &dst_rect, DkBlitFlag_FilterLinear, 0);
    const DkCmdList list = dkCmdBufFinishList(g_copy_cmd);
    if (list == 0) {
        return false;
    }
    dkQueueSubmitCommands(g_device->queue(), list);
    dkQueueWaitIdle(g_device->queue());
    out_us = ticks_to_us(armGetSystemTick() - t0);
    return !dkQueueIsInErrorState(g_device->queue());
}

} // namespace

bool preload() noexcept {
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
    SaltySDCore_printf("lsfg-nx: fg preloaded %lu bytes (perf 1:4)\n",
        static_cast<unsigned long>(cursor));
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

void on_present(
    void* const queue, void (*const queue_finish)(void*), const std::uint32_t texture_index) noexcept {
    if (!g_preloaded || g_swapchain_count < max_swapchain) {
        return;
    }
    if (!g_init_attempted) {
        // Let the game settle for a couple frames before allocating the arena.
        if (++g_frame < 60U) {
            return;
        }
        init();
        return;
    }
    if (!g_ready || g_bench_done >= bench_frames || texture_index >= g_swapchain_count) {
        return;
    }

    std::uint64_t fin_us = 0;
    if (queue_finish != nullptr && queue != nullptr) {
        const std::uint64_t tf = armGetSystemTick();
        queue_finish(queue);
        fin_us = ticks_to_us(armGetSystemTick() - tf);
    }

    std::uint64_t copy_us = 0;
    const std::uint32_t hist_slot = g_bench_done & 1U;
    if (!copy_swapchain_to_history(texture_index, hist_slot, copy_us)) {
        report::note("fg_copy_fail", texture_index, hist_slot);
        g_bench_done = bench_frames;
        return;
    }

    const std::uint64_t t0 = armGetSystemTick();
    g_executor->begin();
    const ErrorCode rec = g_executor->record_chain(*g_schedule, g_bench_done);
    const ErrorCode run = succeeded(rec) ? g_executor->run() : rec;
    const std::uint64_t lsfg_us = ticks_to_us(armGetSystemTick() - t0);
    const bool err = dkQueueIsInErrorState(g_device->queue());

    report::note("fg_720p",
        (fin_us << 32) | (succeeded(run) && !err ? 1ULL : 0ULL),
        (copy_us << 32) | (lsfg_us & 0xFFFFFFFFULL));
    ++g_bench_done;
}

} // namespace lsfg::plugin::framegen

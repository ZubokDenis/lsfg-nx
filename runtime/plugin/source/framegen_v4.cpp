// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-3.0-or-later

#include "framegen_v4.hpp"

#include "report.hpp"

#include <lsfg/lsfg4.hpp>

#include <saltysd_core.h>
#include <useful.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace lsfg::plugin::framegen_v4 {
namespace {

struct DkshFileHeader {
    std::uint32_t magic{};
    std::uint32_t header_size{};
    std::uint32_t control_size{};
    std::uint32_t code_size{};
    std::uint32_t programs_offset{};
    std::uint32_t program_count{};
};

enum class SlotKind : std::uint8_t {
    uniform_buffer = 0,
    texture = 1,
    storage_image = 2,
};

constexpr const char* cache_dir = "sdmc:/switch/lsfg-nx/cache-lsfg4";
constexpr std::uint32_t v4_magic = 0x3447'4653U; // "SFG4"
constexpr std::uint32_t max_shaders = 32;
constexpr std::uint32_t max_slots = 20;
constexpr std::uint32_t descriptor_size = sizeof(DkImageDescriptor);
constexpr std::uint32_t ubo_stride = 0x100U;

struct alignas(4) SlotRecord {
    std::uint8_t kind{};
    std::uint8_t slot{};
    std::uint8_t spirv_binding{};
    std::uint8_t spirv_sampler_binding{};
};

struct alignas(4) ShaderRecord {
    std::uint32_t shader_id{};
    std::uint32_t dksh_size{};
    std::uint32_t scratch_bytes{};
    std::uint32_t slot_count{};
};

struct LoadedShader {
    ShaderRecord rec{};
    std::array<SlotRecord, max_slots> slots{};
    const std::uint8_t* dksh_ptr{};
    std::uint32_t code_offset{};
    std::uint32_t block_x{8};
    std::uint32_t block_y{8};
    DkShader shader{};
};

std::array<LoadedShader, max_shaders> g_shaders{};
std::uint32_t g_shader_count{};
std::uint32_t g_max_scratch{};
std::uint32_t g_mem_kib{};

DkMemBlock g_image_mem{};
DkMemBlock g_desc_mem{};
DkMemBlock g_ubo_mem{};
DkMemBlock g_code_mem{};
DkMemBlock g_cmd_mem[2]{};
DkCmdBuf g_cmd_buf[2]{};
DkCmdList g_cmd_lists[2]{};

std::vector<DkImage> g_images;
std::vector<std::uint32_t> g_sampled_desc;
std::vector<std::uint32_t> g_storage_desc;
std::uint32_t g_gen_idx{};
std::uint32_t g_desc_count{};
std::uint32_t g_sampler_offset{};

[[nodiscard]] std::uint64_t align_up(const std::uint64_t v, const std::uint64_t a) noexcept {
    return (v + a - 1ULL) & ~(a - 1ULL);
}

[[nodiscard]] bool read_exact(
    const char* const path, std::uint8_t* const dst, const std::size_t cap, std::size_t& out) noexcept {
    FILE* const f = SaltySDCore_fopen(path, "rb");
    if (f == nullptr) {
        return false;
    }
    std::size_t total = 0;
    while (total < cap) {
        const std::size_t n = SaltySDCore_fread(dst + total, 1, cap - total, f);
        if (n == 0) {
            break;
        }
        total += n;
    }
    SaltySDCore_fclose(f);
    if (total == 0) {
        return false;
    }
    out = total;
    return true;
}

[[nodiscard]] DkImageFormat dk_format(const v4::Format f) noexcept {
    switch (f) {
    case v4::Format::rgba8: return DkImageFormat_RGBA8_Unorm;
    case v4::Format::rg16f: return DkImageFormat_RG16_Float;
    case v4::Format::r16f:  return DkImageFormat_R16_Float;
    case v4::Format::r8:    return DkImageFormat_R8_Unorm;
    }
    return DkImageFormat_RGBA8_Unorm;
}

[[nodiscard]] std::uint32_t ceil_halve(const std::uint32_t v, const std::uint32_t h) noexcept {
    if (h == 0) {
        return v;
    }
    const std::uint32_t r = static_cast<std::uint32_t>(
        (static_cast<std::uint64_t>(v) + (1ULL << h) - 1ULL) >> h);
    return r > 0 ? r : 1U;
}

[[nodiscard]] LoadedShader* find_shader(const std::uint32_t id) noexcept {
    for (std::uint32_t i = 0; i < g_shader_count; ++i) {
        if (g_shaders[i].rec.shader_id == id) {
            return &g_shaders[i];
        }
    }
    return nullptr;
}

// Maps SPIR-V sampler binding (16/17) to our descriptor index (0=border, 1=clamp).
[[nodiscard]] std::uint32_t sampler_index_for(
    const v4::Interface& iface, const std::uint32_t spv_sampler_binding) noexcept {
    if (iface.border && iface.clamp) {
        return spv_sampler_binding == 16U ? 0U : 1U;
    }
    if (iface.border) {
        return 0U;
    }
    return 1U;
}

void record_pass(
    const DkCmdBuf cmd,
    LoadedShader& ls,
    const v4::Interface& iface,
    const std::uint32_t grid_w,
    const std::uint32_t grid_h,
    const std::span<const std::uint32_t> sampled,
    const std::span<const std::uint32_t> storage,
    const DkGpuAddr ubo_addr,
    std::uint32_t& last_shader_id) noexcept {
    if (last_shader_id != ls.rec.shader_id) {
        const DkShader* const sp = &ls.shader;
        dkCmdBufBindShaders(cmd, DkStageFlag_Compute, &sp, 1);
        last_shader_id = ls.rec.shader_id;
    }

    std::array<DkResHandle, 32> tex{};
    std::uint32_t tex_count = 0;
    std::array<DkResHandle, 8> img{};
    std::uint32_t img_count = 0;

    for (std::uint32_t i = 0; i < ls.rec.slot_count; ++i) {
        const SlotRecord& s = ls.slots[i];
        const auto kind = static_cast<SlotKind>(s.kind);
        if (kind == SlotKind::uniform_buffer) {
            dkCmdBufBindUniformBuffer(cmd, DkStage_Compute, s.slot, ubo_addr, ubo_stride);
        } else if (kind == SlotKind::texture) {
            const std::uint32_t ord = s.spirv_binding >= 32U ? (s.spirv_binding - 32U) : s.spirv_binding;
            if (ord < sampled.size()) {
                const std::uint32_t samp = sampler_index_for(iface, s.spirv_sampler_binding);
                tex[s.slot] = dkMakeTextureHandle(g_sampled_desc[sampled[ord]], samp);
                tex_count = std::max(tex_count, static_cast<std::uint32_t>(s.slot) + 1U);
            }
        } else if (kind == SlotKind::storage_image) {
            const std::uint32_t ord = s.spirv_binding >= 48U ? (s.spirv_binding - 48U) : s.spirv_binding;
            if (ord < storage.size()) {
                img[s.slot] = dkMakeImageHandle(g_storage_desc[storage[ord]]);
                img_count = std::max(img_count, static_cast<std::uint32_t>(s.slot) + 1U);
            }
        }
    }

    if (tex_count > 0) {
        dkCmdBufBindTextures(cmd, DkStage_Compute, 0, tex.data(), tex_count);
    }
    if (img_count > 0) {
        dkCmdBufBindImages(cmd, DkStage_Compute, 0, img.data(), img_count);
    }

    const std::uint32_t bx = ls.block_x != 0U ? ls.block_x : 8U;
    const std::uint32_t by = ls.block_y != 0U ? ls.block_y : 8U;
    const std::uint32_t gx = (grid_w + bx - 1U) / bx;
    const std::uint32_t gy = (grid_h + by - 1U) / by;
    dkCmdBufDispatchCompute(cmd, gx, gy, 1);
}

} // namespace

bool preload(const std::span<std::uint8_t> blob) noexcept {
    g_shader_count = 0;
    g_max_scratch = 0;

    std::size_t cursor = 0;
    std::array<char, 160> path{};
    std::snprintf(path.data(), path.size(), "%s/v4.bin", cache_dir);

    std::size_t msize = 0;
    if (!read_exact(path.data(), blob.data(), blob.size(), msize) || msize < 8U) {
        SaltySDCore_printf("lsfg-nx: v4 preload v4.bin failed\n");
        return false;
    }

    std::uint32_t magic = 0;
    std::uint32_t count = 0;
    std::memcpy(&magic, blob.data(), 4);
    std::memcpy(&count, blob.data() + 4, 4);
    if (magic != v4_magic || count == 0 || count > max_shaders) {
        SaltySDCore_printf("lsfg-nx: v4 bad manifest magic=%x count=%u\n", magic, count);
        return false;
    }

    std::size_t off = 8;
    for (std::uint32_t i = 0; i < count; ++i) {
        if (off + sizeof(ShaderRecord) > msize) {
            return false;
        }
        LoadedShader& ls = g_shaders[i];
        std::memcpy(&ls.rec, blob.data() + off, sizeof(ShaderRecord));
        off += sizeof(ShaderRecord);
        if (ls.rec.slot_count > max_slots || off + ls.rec.slot_count * sizeof(SlotRecord) > msize) {
            return false;
        }
        for (std::uint32_t s = 0; s < ls.rec.slot_count; ++s) {
            std::memcpy(&ls.slots[s], blob.data() + off, sizeof(SlotRecord));
            off += sizeof(SlotRecord);
        }
        if (ls.rec.scratch_bytes > g_max_scratch) {
            g_max_scratch = ls.rec.scratch_bytes;
        }
    }

    cursor = msize;
    for (std::uint32_t i = 0; i < count; ++i) {
        LoadedShader& ls = g_shaders[i];
        std::snprintf(path.data(), path.size(), "%s/%03u.dksh", cache_dir, ls.rec.shader_id);
        if (cursor + ls.rec.dksh_size > blob.size()) {
            SaltySDCore_printf("lsfg-nx: v4 blob full at shader %u\n", ls.rec.shader_id);
            return false;
        }
        std::size_t got = 0;
        if (!read_exact(path.data(), blob.data() + cursor, blob.size() - cursor, got)
            || got != ls.rec.dksh_size) {
            SaltySDCore_printf("lsfg-nx: v4 read shader %u failed (got=%zu want=%u)\n",
                ls.rec.shader_id, got, ls.rec.dksh_size);
            return false;
        }
        ls.dksh_ptr = blob.data() + cursor;
        cursor += got;
    }

    g_shader_count = count;
    SaltySDCore_printf("lsfg-nx: v4 preloaded %u shaders, %lu bytes\n",
        count, static_cast<unsigned long>(cursor));
    return true;
}

std::uint32_t max_scratch_bytes() noexcept {
    return g_max_scratch;
}

std::uint32_t memory_kib() noexcept {
    return g_mem_kib;
}

const DkImage* frame_image(const std::uint32_t slot) noexcept {
    return slot < 2U && slot < g_images.size() ? &g_images[slot] : nullptr;
}

const DkImage* generated_image() noexcept {
    return g_gen_idx < g_images.size() ? &g_images[g_gen_idx] : nullptr;
}

DkCmdList cmd_list(const std::uint32_t current_slot) noexcept {
    return g_cmd_lists[current_slot & 1U];
}

bool init(
    const DkDevice device,
    const std::uint32_t out_w,
    const std::uint32_t out_h,
    const std::uint32_t preset) noexcept {
    if (device == nullptr || g_shader_count == 0) {
        return false;
    }

    const bool perf = (preset <= 2U);
    const std::uint32_t flow_div = (preset == 0U || preset == 3U) ? 4U
        : (preset == 1U || preset == 4U) ? 3U : 2U;
    const std::uint32_t flow_w = (out_w + flow_div - 1U) / flow_div;
    const std::uint32_t flow_h = (out_h + flow_div - 1U) / flow_div;
    const std::uint32_t num_levels = v4::levels(flow_w, flow_h, perf);
    const v4::Network net = v4::build(num_levels);

    const std::uint32_t total_imgs = static_cast<std::uint32_t>(net.images.size()) + 1U;
    g_gen_idx = total_imgs - 1U;
    g_images.assign(total_imgs, DkImage{});
    g_sampled_desc.assign(total_imgs, 0U);
    g_storage_desc.assign(total_imgs, 0U);

    std::vector<DkImageLayout> layouts(total_imgs);
    std::vector<std::uint32_t> img_offsets(total_imgs);
    std::vector<std::uint32_t> img_w(total_imgs), img_h(total_imgs);
    std::uint64_t img_cursor = 0;

    for (std::uint32_t i = 0; i < total_imgs; ++i) {
        const bool is_gen = (i == g_gen_idx);
        const bool is_frame = is_gen || (net.images[i].role == v4::Role::frame);
        const std::uint32_t w = is_frame ? out_w : ceil_halve(flow_w, net.images[i].halvings);
        const std::uint32_t h = is_frame ? out_h : ceil_halve(flow_h, net.images[i].halvings);
        const DkImageFormat fmt = is_gen ? DkImageFormat_RGBA8_Unorm : dk_format(net.images[i].format);
        img_w[i] = w;
        img_h[i] = h;

        DkImageLayoutMaker lm;
        dkImageLayoutMakerDefaults(&lm, device);
        lm.type = DkImageType_2D;
        lm.flags = DkImageFlags_UsageLoadStore | (is_frame ? DkImageFlags_Usage2DEngine : 0U);
        lm.format = fmt;
        lm.dimensions[0] = w;
        lm.dimensions[1] = h;
        dkImageLayoutInitialize(&layouts[i], &lm);

        const std::uint64_t sz = dkImageLayoutGetSize(&layouts[i]);
        const std::uint32_t al = dkImageLayoutGetAlignment(&layouts[i]);
        img_cursor = align_up(img_cursor, al);
        img_offsets[i] = static_cast<std::uint32_t>(img_cursor);
        img_cursor += sz;
    }

    const std::uint32_t img_bytes = static_cast<std::uint32_t>(align_up(img_cursor, DK_MEMBLOCK_ALIGNMENT));
    DkMemBlockMaker imm;
    dkMemBlockMakerDefaults(&imm, device, img_bytes);
    imm.flags = DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image | DkMemBlockFlags_ZeroFillInit;
    g_image_mem = dkMemBlockCreate(&imm);
    if (g_image_mem == nullptr) {
        report::note("v4_init_fail", 1, img_bytes);
        return false;
    }
    for (std::uint32_t i = 0; i < total_imgs; ++i) {
        dkImageInitialize(&g_images[i], &layouts[i], g_image_mem, img_offsets[i]);
    }

    // Descriptors: 2 per image (sampled + storage) + 2 samplers (border, clamp).
    g_desc_count = total_imgs * 2U;
    g_sampler_offset = g_desc_count * descriptor_size;
    const std::uint32_t desc_bytes = static_cast<std::uint32_t>(
        align_up(g_sampler_offset + 2U * descriptor_size, DK_MEMBLOCK_ALIGNMENT));
    DkMemBlockMaker dmm;
    dkMemBlockMakerDefaults(&dmm, device, desc_bytes);
    dmm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
    g_desc_mem = dkMemBlockCreate(&dmm);
    if (g_desc_mem == nullptr) {
        report::note("v4_init_fail", 2, desc_bytes);
        return false;
    }
    auto* const table = static_cast<std::uint8_t*>(dkMemBlockGetCpuAddr(g_desc_mem));
    for (std::uint32_t i = 0; i < total_imgs; ++i) {
        g_sampled_desc[i] = i * 2U;
        g_storage_desc[i] = i * 2U + 1U;
        DkImageView view;
        dkImageViewDefaults(&view, &g_images[i]);
        dkImageDescriptorInitialize(
            reinterpret_cast<DkImageDescriptor*>(table + g_sampled_desc[i] * descriptor_size),
            &view, false, false);
        dkImageDescriptorInitialize(
            reinterpret_cast<DkImageDescriptor*>(table + g_storage_desc[i] * descriptor_size),
            &view, true, false);
    }
    for (std::uint32_t s = 0; s < 2U; ++s) {
        DkSampler samp;
        dkSamplerDefaults(&samp);
        samp.minFilter = DkFilter_Linear;
        samp.magFilter = DkFilter_Linear;
        samp.mipFilter = DkMipFilter_Linear;
        const DkWrapMode mode = (s == 0U) ? DkWrapMode_ClampToBorder : DkWrapMode_ClampToEdge;
        samp.wrapMode[0] = mode;
        samp.wrapMode[1] = mode;
        samp.wrapMode[2] = mode;
        dkSamplerDescriptorInitialize(
            reinterpret_cast<DkSamplerDescriptor*>(table + g_sampler_offset + s * descriptor_size),
            &samp);
    }

    // Uniform buffer: slot 0 = base/generate Constants (timestamp = 0.5f).
    DkMemBlockMaker umm;
    dkMemBlockMakerDefaults(&umm, device, DK_MEMBLOCK_ALIGNMENT);
    umm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
    g_ubo_mem = dkMemBlockCreate(&umm);
    if (g_ubo_mem == nullptr) {
        report::note("v4_init_fail", 3, 0);
        return false;
    }
    v4::Constants c{};
    c.resolution_inverse_scale = static_cast<float>(flow_div);
    c.timestamp = 0.5F;
    std::memcpy(dkMemBlockGetCpuAddr(g_ubo_mem), &c, sizeof(c));
    const DkGpuAddr ubo_addr = dkMemBlockGetGpuAddr(g_ubo_mem);

    // Shader code memory.
    std::uint64_t code_cursor = 0;
    for (std::uint32_t i = 0; i < g_shader_count; ++i) {
        DkshFileHeader hdr{};
        std::memcpy(&hdr, g_shaders[i].dksh_ptr, sizeof(hdr));
        if (hdr.programs_offset + 32U <= hdr.control_size) {
            std::memcpy(&g_shaders[i].block_x,
                g_shaders[i].dksh_ptr + hdr.programs_offset + 24U, 4);
            std::memcpy(&g_shaders[i].block_y,
                g_shaders[i].dksh_ptr + hdr.programs_offset + 28U, 4);
        }
        code_cursor = align_up(code_cursor, DK_SHADER_CODE_ALIGNMENT);
        g_shaders[i].code_offset = static_cast<std::uint32_t>(code_cursor);
        code_cursor += hdr.code_size;
    }
    code_cursor += DK_SHADER_CODE_UNUSABLE_SIZE;
    const std::uint32_t code_bytes = static_cast<std::uint32_t>(align_up(code_cursor, DK_MEMBLOCK_ALIGNMENT));
    DkMemBlockMaker cmm;
    dkMemBlockMakerDefaults(&cmm, device, code_bytes);
    cmm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Code;
    g_code_mem = dkMemBlockCreate(&cmm);
    if (g_code_mem == nullptr) {
        report::note("v4_init_fail", 4, code_bytes);
        return false;
    }
    auto* const code_base = static_cast<std::uint8_t*>(dkMemBlockGetCpuAddr(g_code_mem));
    for (std::uint32_t i = 0; i < g_shader_count; ++i) {
        DkshFileHeader hdr{};
        std::memcpy(&hdr, g_shaders[i].dksh_ptr, sizeof(hdr));
        std::memcpy(code_base + g_shaders[i].code_offset,
            g_shaders[i].dksh_ptr + hdr.control_size, hdr.code_size);
        DkShaderMaker sm;
        dkShaderMakerDefaults(&sm, g_code_mem, g_shaders[i].code_offset);
        sm.control = g_shaders[i].dksh_ptr;
        dkShaderInitialize(&g_shaders[i].shader, &sm);
        if (!dkShaderIsValid(&g_shaders[i].shader)) {
            report::note("v4_init_fail", 5, g_shaders[i].rec.shader_id);
            return false;
        }
    }

    // ASAP topological wave scheduling across both parities (cuts 241 serial
    // barriers down to ~61 parallel waves so Maxwell stays saturated).
    const std::size_t pass_count = net.passes.size();
    std::vector<std::int32_t> last_w(total_imgs, -1);
    std::vector<std::int32_t> last_r(total_imgs, -1);
    std::vector<std::uint32_t> pass_wave(pass_count, 0U);
    std::uint32_t num_waves = 0;

    for (std::size_t i = 0; i < pass_count; ++i) {
        const v4::Pass& pass = net.passes[i];
        std::int32_t d = 0;
        for (std::uint32_t p = 0; p < 2U; ++p) {
            for (const std::uint32_t img : pass.bindings[p].sampled) {
                if (last_w[img] >= 0 && last_w[img] + 1 > d) {
                    d = last_w[img] + 1;
                }
            }
            for (const std::uint32_t img : pass.bindings[p].storage) {
                if (img < net.images.size() && net.images[img].role == v4::Role::sink) {
                    continue;
                }
                if (last_w[img] >= 0 && last_w[img] + 1 > d) {
                    d = last_w[img] + 1;
                }
                if (last_r[img] >= 0 && last_r[img] + 1 > d) {
                    d = last_r[img] + 1;
                }
            }
        }
        pass_wave[i] = static_cast<std::uint32_t>(d);
        if (pass_wave[i] + 1U > num_waves) {
            num_waves = pass_wave[i] + 1U;
        }
        for (std::uint32_t p = 0; p < 2U; ++p) {
            for (const std::uint32_t img : pass.bindings[p].sampled) {
                if (d > last_r[img]) {
                    last_r[img] = d;
                }
            }
            for (const std::uint32_t img : pass.bindings[p].storage) {
                if (img < net.images.size() && net.images[img].role == v4::Role::sink) {
                    continue;
                }
                if (d > last_w[img]) {
                    last_w[img] = d;
                }
            }
        }
    }

    std::vector<std::vector<std::uint32_t>> waves(num_waves);
    for (std::size_t i = 0; i < pass_count; ++i) {
        waves[pass_wave[i]].push_back(static_cast<std::uint32_t>(i));
    }
    for (auto& w : waves) {
        std::sort(w.begin(), w.end(), [&](const std::uint32_t a, const std::uint32_t b) {
            return net.passes[a].shader < net.passes[b].shader;
        });
    }

    // Pre-record 2 zero-leak DkCmdLists (parity 0 and parity 1).
    const DkGpuAddr img_desc_addr = dkMemBlockGetGpuAddr(g_desc_mem);
    const DkGpuAddr samp_desc_addr = img_desc_addr + g_sampler_offset;
    for (std::uint32_t parity = 0; parity < 2U; ++parity) {
        DkMemBlockMaker qcm;
        dkMemBlockMakerDefaults(&qcm, device, 256U * 1024U);
        qcm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
        g_cmd_mem[parity] = dkMemBlockCreate(&qcm);
        DkCmdBufMaker cbm;
        dkCmdBufMakerDefaults(&cbm, device);
        g_cmd_buf[parity] = dkCmdBufCreate(&cbm);
        if (g_cmd_mem[parity] == nullptr || g_cmd_buf[parity] == nullptr) {
            report::note("v4_init_fail", 6, parity);
            return false;
        }

        const DkCmdBuf cmd = g_cmd_buf[parity];
        dkCmdBufClear(cmd);
        dkCmdBufAddMemory(cmd, g_cmd_mem[parity], 0, 256U * 1024U);
        dkCmdBufBindImageDescriptorSet(cmd, img_desc_addr, g_desc_count);
        dkCmdBufBindSamplerDescriptorSet(cmd, samp_desc_addr, 2U);
        dkCmdBufBarrier(cmd, DkBarrier_None, DkInvalidateFlags_Descriptors | DkInvalidateFlags_Image);

        std::uint32_t last_shader_id = 0xFFFF'FFFFU;
        for (std::uint32_t wi = 0; wi < num_waves; ++wi) {
            for (const std::uint32_t pi : waves[wi]) {
                const v4::Pass& pass = net.passes[pi];
                LoadedShader* const ls = find_shader(pass.shader);
                const v4::Interface* const iface = v4::interface_of(pass.shader);
                if (ls == nullptr || iface == nullptr) {
                    report::note("v4_init_fail", 7, pass.shader);
                    return false;
                }
                const auto& b = pass.bindings[parity];
                record_pass(cmd, *ls, *iface,
                    img_w[pass.grid], img_h[pass.grid],
                    b.sampled, b.storage, ubo_addr, last_shader_id);
            }
            dkCmdBufBarrier(cmd, DkBarrier_Primitives, DkInvalidateFlags_Image);
        }

        // Final generate pass (404): sampled = [prev, curr, ...net.generate], storage = [gen].
        LoadedShader* const gen_ls = find_shader(v4::generate_shader);
        const v4::Interface* const gen_iface = v4::interface_of(v4::generate_shader);
        if (gen_ls == nullptr || gen_iface == nullptr) {
            report::note("v4_init_fail", 8, v4::generate_shader);
            return false;
        }
        std::vector<std::uint32_t> gen_sampled;
        gen_sampled.reserve(2U + net.generate.size());
        gen_sampled.push_back(parity == 0U ? 1U : 0U); // prev
        gen_sampled.push_back(parity == 0U ? 0U : 1U); // curr
        for (const std::uint32_t idx : net.generate) {
            gen_sampled.push_back(idx);
        }
        const std::array<std::uint32_t, 1> gen_storage{g_gen_idx};
        record_pass(cmd, *gen_ls, *gen_iface,
            out_w, out_h, gen_sampled, gen_storage, ubo_addr, last_shader_id);
        dkCmdBufBarrier(cmd, DkBarrier_Primitives, DkInvalidateFlags_Image);

        g_cmd_lists[parity] = dkCmdBufFinishList(cmd);
        if (g_cmd_lists[parity] == 0) {
            report::note("v4_init_fail", 9, parity);
            return false;
        }
    }

    g_mem_kib = (img_bytes + desc_bytes + code_bytes + DK_MEMBLOCK_ALIGNMENT + 512U * 1024U) / 1024U;
    report::note("v4_init_ok", g_mem_kib, num_waves);
    return true;
}

} // namespace lsfg::plugin::framegen_v4

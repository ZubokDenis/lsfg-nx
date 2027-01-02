// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-3.0-or-later

#include <lsfg/common/dksh.hpp>
#include <lsfg/common/error.hpp>
#include <lsfg/common/pe_resources.hpp>
#include <lsfg/common/translate.hpp>
#include <lsfg/dxbc.hpp>
#include <lsfg/lsfg4.hpp>

#include <switch.h>

#include <sys/stat.h>

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <span>
#include <vector>

namespace {

constexpr const char* dll_path = "sdmc:/switch/lsfg-nx/Lossless33.dll";
constexpr const char* out_dir = "sdmc:/switch/lsfg-nx/cache-lsfg4";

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

constexpr std::uint32_t v4_magic = 0x3447'4653U; // "SFG4"

std::vector<std::uint8_t> read_file(const char* const path) {
    std::FILE* const f = std::fopen(path, "rb");
    if (f == nullptr) {
        return {};
    }
    std::fseek(f, 0, SEEK_END);
    const long size = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    if (size <= 0) {
        std::fclose(f);
        return {};
    }
    std::vector<std::uint8_t> data(static_cast<std::size_t>(size));
    const std::size_t n = std::fread(data.data(), 1, data.size(), f);
    std::fclose(f);
    if (n != data.size()) {
        return {};
    }
    return data;
}

bool write_file(const char* const path, const std::span<const std::uint8_t> bytes) {
    std::FILE* const f = std::fopen(path, "wb");
    if (f == nullptr) {
        return false;
    }
    const std::size_t n = std::fwrite(bytes.data(), 1, bytes.size(), f);
    std::fflush(f);
    std::fclose(f);
    return n == bytes.size();
}

const lsfg::pe::Resource* find_rcdata(
    const lsfg::pe::ResourceTable& table, const std::uint32_t id) {
    for (const lsfg::pe::Resource& res : table.resources) {
        if (res.type == lsfg::pe::resource_type_rcdata && res.id == id) {
            return &res;
        }
    }
    return nullptr;
}

bool run_prepare() {
    std::printf("LSFG 4.0 (DXBC) preparer\n\n");
    std::printf("DLL: %s\n", dll_path);
    consoleUpdate(nullptr);

    const std::vector<std::uint8_t> dll = read_file(dll_path);
    if (dll.empty()) {
        std::printf("ERROR: cannot read %s\n", dll_path);
        consoleUpdate(nullptr);
        return false;
    }
    std::printf("DLL size: %zu bytes\n", dll.size());

    lsfg::pe::ResourceTable table{};
    if (!lsfg::succeeded(lsfg::pe::enumerate_resources(dll, table))) {
        std::printf("ERROR: failed to enumerate PE resources\n");
        consoleUpdate(nullptr);
        return false;
    }
    std::printf("PE resources: %zu\n\n", table.resources.size());
    consoleUpdate(nullptr);

    mkdir("sdmc:/switch/lsfg-nx", 0777);
    mkdir(out_dir, 0777);

    std::vector<std::uint8_t> manifest;
    const auto append_u32 = [&manifest](const std::uint32_t v) {
        const auto* p = reinterpret_cast<const std::uint8_t*>(&v);
        manifest.insert(manifest.end(), p, p + 4);
    };
    const auto append_bytes = [&manifest](const void* p, const std::size_t n) {
        const auto* b = static_cast<const std::uint8_t*>(p);
        manifest.insert(manifest.end(), b, b + n);
    };

    const auto ifaces = lsfg::v4::interfaces();
    append_u32(v4_magic);
    append_u32(static_cast<std::uint32_t>(ifaces.size()));

    std::uint32_t ok_count = 0;
    std::size_t total_dksh = 0;

    for (const lsfg::v4::Interface& iface : ifaces) {
        std::vector<std::uint32_t> spirv;
        if (const auto emb = lsfg::v4::embedded(iface.shader); !emb.empty()) {
            spirv.assign(emb.begin(), emb.end());
        } else {
            const lsfg::pe::Resource* const res = find_rcdata(table, iface.shader);
            if (res == nullptr) {
                std::printf("[%3u] MISSING resource\n", iface.shader);
                consoleUpdate(nullptr);
                return false;
            }
            const auto raw = lsfg::pe::resource_data(dll, *res);
            if (!lsfg::dxbc::translate(raw, spirv)) {
                std::printf("[%3u] DXBC->SPIRV FAILED (raw=%zu)\n", iface.shader, raw.size());
                consoleUpdate(nullptr);
                return false;
            }
        }

        const std::span<const std::uint8_t> spirv_bytes{
            reinterpret_cast<const std::uint8_t*>(spirv.data()),
            spirv.size() * sizeof(std::uint32_t)};

        lsfg::translate::Options topts{};
        lsfg::translate::Module mod{};
        if (const auto rc = lsfg::translate::to_glsl(spirv_bytes, topts, mod);
            !lsfg::succeeded(rc)) {
            std::printf("[%3u] SPIRV->GLSL FAILED: %s\n",
                iface.shader, lsfg::error_name(rc).data());
            consoleUpdate(nullptr);
            return false;
        }

        lsfg::dksh::Blob blob{};
        if (const auto rc = lsfg::dksh::compile(mod.glsl, blob);
            !lsfg::succeeded(rc)) {
            std::printf("[%3u] GLSL->DKSH FAILED: %s\n",
                iface.shader, lsfg::error_name(rc).data());
            consoleUpdate(nullptr);
            return false;
        }

        std::array<char, 128> out_path{};
        std::snprintf(out_path.data(), out_path.size(), "%s/%03u.dksh", out_dir, iface.shader);
        if (!write_file(out_path.data(), blob.bytes)) {
            std::printf("[%3u] WRITE FAILED\n", iface.shader);
            consoleUpdate(nullptr);
            return false;
        }

        const ShaderRecord rec{
            .shader_id = iface.shader,
            .dksh_size = static_cast<std::uint32_t>(blob.bytes.size()),
            .scratch_bytes = blob.program.per_warp_scratch_bytes,
            .slot_count = static_cast<std::uint32_t>(mod.slots.size()),
        };
        append_bytes(&rec, sizeof(rec));
        for (const lsfg::translate::SlotAssignment& s : mod.slots) {
            const SlotRecord sr{
                .kind = static_cast<std::uint8_t>(s.kind),
                .slot = static_cast<std::uint8_t>(s.slot),
                .spirv_binding = static_cast<std::uint8_t>(s.spirv_binding),
                .spirv_sampler_binding = static_cast<std::uint8_t>(s.spirv_sampler_binding),
            };
            append_bytes(&sr, sizeof(sr));
        }

        ++ok_count;
        total_dksh += blob.bytes.size();
        std::printf("[%3u] OK  dksh=%5zu B  regs=%3u  slots=%zu  scratch=%u\n",
            iface.shader, blob.bytes.size(), blob.program.gprs,
            mod.slots.size(), blob.program.per_warp_scratch_bytes);
        consoleUpdate(nullptr);
    }

    std::array<char, 128> mpath{};
    std::snprintf(mpath.data(), mpath.size(), "%s/v4.bin", out_dir);
    if (!write_file(mpath.data(), manifest)) {
        std::printf("ERROR: failed to write v4.bin\n");
        consoleUpdate(nullptr);
        return false;
    }

    std::printf("\nDONE! %u/%zu shaders, total DKSH=%zu B\n",
        ok_count, ifaces.size(), total_dksh);
    std::printf("Saved to %s\n", out_dir);
    consoleUpdate(nullptr);
    return true;
}

} // namespace

int main() {
    consoleInit(nullptr);
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad{};
    padInitializeDefault(&pad);

    static_cast<void>(run_prepare());

    std::printf("\nPress + to exit.\n");
    while (appletMainLoop()) {
        padUpdate(&pad);
        if ((padGetButtonsDown(&pad) & HidNpadButton_Plus) != 0U) {
            break;
        }
        consoleUpdate(nullptr);
    }
    consoleExit(nullptr);
    return 0;
}

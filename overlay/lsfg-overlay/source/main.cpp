// Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-3.0-or-later

#include <lsfg/common/protocol.hpp>
#include <lsfg/common/version.hpp>

#define TESLA_INIT_IMPL
#include <tesla.hpp>

#include <array>
#include <cstdio>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

// The overlay is a controller and a status display. It never touches the
// framebuffer and never blocks the game.

namespace {

constexpr std::size_t salty_shared_size = 0x1000;
constexpr const char* log_path = "sdmc:/SaltySD/saltynx_core.log";
constexpr const char* fg_config_path = "sdmc:/switch/lsfg-nx/fg_config.txt";
constexpr std::array<const char*, 5> preset_names{
    "Perf 1:4",
    "Perf 1:3",
    "Perf 1:2",
    "Quality 1:4",
    "Quality 1:3",
};

std::string g_report_status{"not checked"};
bool g_fg_enabled{true};
std::uint32_t g_fg_preset{4}; // Quality 1:3
bool g_fg_active{};
std::uint32_t g_fg_frame_us{};
bool g_has_runtime{};

void load_fg_config() {
    g_fg_enabled = true;
    g_fg_preset = 4;
    FILE* const file = std::fopen(fg_config_path, "rb");
    if (file == nullptr) {
        return;
    }
    std::array<char, 128> text{};
    const std::size_t n = std::fread(text.data(), 1, text.size() - 1U, file);
    std::fclose(file);
    text[n] = '\0';
    const std::string_view view{text.data(), n};
    if (const std::size_t pos = view.find("enabled="); pos != std::string_view::npos) {
        g_fg_enabled = (view[pos + 8U] != '0');
    }
    if (const std::size_t pos = view.find("preset="); pos != std::string_view::npos) {
        const char ch = view[pos + 7U];
        if (ch >= '0' && ch <= '4') {
            g_fg_preset = static_cast<std::uint32_t>(ch - '0');
        }
    }
}

void save_fg_config() {
    FILE* const file = std::fopen(fg_config_path, "wb");
    if (file == nullptr) {
        return;
    }
    std::fprintf(file, "enabled=%u\npreset=%u\n",
        g_fg_enabled ? 1U : 0U,
        static_cast<unsigned>(g_fg_preset));
    std::fflush(file);
    std::fclose(file);
}

void publish_status(std::string status) {
    g_report_status = std::move(status);

    FILE* const file = std::fopen(log_path, "ab");
    if (file == nullptr) {
        return;
    }
    std::fprintf(file, "lsfg-nx: overlay report drain %s\n", g_report_status.c_str());
    std::fflush(file);
    std::fclose(file);
}

[[nodiscard]] Result connect_to_salty(Handle& session) noexcept {
    Result result = MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    for (std::uint32_t attempt = 0; attempt < 5'000; ++attempt) {
        result = svcConnectToNamedPort(&session, "SaltySD");
        if (R_SUCCEEDED(result)) {
            return result;
        }
        svcSleepThread(1'000'000);
    }
    return result;
}

[[nodiscard]] Result get_shared_memory_handle(Handle& shared) noexcept {
    Handle session = INVALID_HANDLE;
    Result result = connect_to_salty(session);
    if (R_FAILED(result)) {
        return result;
    }

    Service service{};
    service.session = session;
    service.own_handle = 1;

    SfDispatchParams get_params{};
    get_params.in_send_pid = true;
    get_params.out_handle_attrs.attr0 = SfOutHandleAttr_HipcCopy;
    get_params.out_handles = &shared;
    result = serviceDispatchImpl(&service, 7, nullptr, 0, nullptr, 0, get_params);

    SfDispatchParams end_params{};
    end_params.in_send_pid = true;
    (void)serviceDispatchImpl(&service, 0, nullptr, 0, nullptr, 0, end_params);
    svcCloseHandle(session);
    return result;
}

[[nodiscard]] lsfg::protocol::ReportBlock* find_reports(SharedMemory& memory) noexcept {
    const std::uintptr_t base
        = reinterpret_cast<std::uintptr_t>(shmemGetAddr(&memory));
    constexpr std::size_t last_offset
        = salty_shared_size - sizeof(lsfg::protocol::ReportBlock);

    for (std::size_t offset = 0; offset <= last_offset;
         offset += alignof(lsfg::protocol::ReportBlock)) {
        auto* const reports
            = reinterpret_cast<lsfg::protocol::ReportBlock*>(base + offset);
        if (reports->magic == lsfg::protocol::report_magic
            && lsfg::succeeded(lsfg::protocol::validate(*reports))) {
            return reports;
        }
    }
    return nullptr;
}

void drain_reports() {
    Handle handle = INVALID_HANDLE;
    const Result handle_result = get_shared_memory_handle(handle);
    if (R_FAILED(handle_result) || handle == INVALID_HANDLE) {
        std::array<char, 48> status{};
        std::snprintf(
            status.data(), status.size(), "connect failed 0x%08x", handle_result);
        publish_status(status.data());
        return;
    }

    SharedMemory memory{};
    shmemLoadRemote(&memory, handle, salty_shared_size, Perm_Rw);
    const Result map_result = shmemMap(&memory);
    if (R_FAILED(map_result)) {
        shmemClose(&memory);
        std::array<char, 48> status{};
        std::snprintf(
            status.data(), status.size(), "mapping failed 0x%08x", map_result);
        publish_status(status.data());
        return;
    }

    lsfg::protocol::ReportBlock* const reports = find_reports(memory);
    if (reports == nullptr) {
        shmemClose(&memory);
        publish_status("runtime buffer absent");
        return;
    }

    FILE* const file = std::fopen(log_path, "ab");
    if (file == nullptr) {
        shmemClose(&memory);
        g_report_status = "log open failed";
        return;
    }

    std::uint64_t written = 0;
    bool write_failed = false;
    for (;;) {
        const std::string_view line = lsfg::protocol::peek_report(*reports);
        if (line.empty()) {
            break;
        }
        if (std::fwrite(line.data(), 1, line.size(), file) != line.size()) {
            write_failed = true;
            break;
        }
        if (std::fflush(file) != 0) {
            write_failed = true;
            break;
        }
        lsfg::protocol::consume_report(*reports);
        ++written;
    }
    std::fclose(file);

    const std::uint64_t dropped = lsfg::protocol::dropped_reports(*reports);
    g_has_runtime = true;
    g_fg_active = reports->live_fg_active != 0U;
    g_fg_frame_us = reports->live_frame_us;
    g_fg_enabled = reports->live_fg_enabled != 0U;
    shmemClose(&memory);

    if (write_failed) {
        publish_status("log write failed");
    } else {
        publish_status("wrote " + std::to_string(written)
            + ", dropped " + std::to_string(dropped));
    }
}

void push_live_enabled(const bool enabled) {
    Handle handle = INVALID_HANDLE;
    if (R_FAILED(get_shared_memory_handle(handle)) || handle == INVALID_HANDLE) {
        return;
    }
    SharedMemory memory{};
    shmemLoadRemote(&memory, handle, salty_shared_size, Perm_Rw);
    if (R_SUCCEEDED(shmemMap(&memory))) {
        if (auto* const reports = find_reports(memory); reports != nullptr) {
            reports->live_fg_enabled = enabled ? 1U : 0U;
        }
    }
    shmemClose(&memory);
}

class StatusGui final : public tsl::Gui {
public:
    tsl::elm::Element* createUI() override {
        auto frame = new tsl::elm::OverlayFrame("LSFG-NX", std::string{lsfg::version::project});
        auto list = new tsl::elm::List();

        list->addItem(new tsl::elm::CategoryHeader("Frame Generation"));

        auto* toggle = new tsl::elm::ListItem("Frame Gen", g_fg_enabled ? "On" : "Off");
        toggle->setClickListener([toggle](const u64 keys) {
            if ((keys & HidNpadButton_A) == 0) {
                return false;
            }
            g_fg_enabled = !g_fg_enabled;
            toggle->setValue(g_fg_enabled ? "On" : "Off");
            save_fg_config();
            push_live_enabled(g_fg_enabled);
            return true;
        });
        list->addItem(toggle);

        auto* preset = new tsl::elm::ListItem("Preset (restart)", preset_names[g_fg_preset]);
        preset->setClickListener([preset](const u64 keys) {
            if ((keys & HidNpadButton_A) == 0) {
                return false;
            }
            g_fg_preset = (g_fg_preset + 1U) % static_cast<std::uint32_t>(preset_names.size());
            preset->setValue(preset_names[g_fg_preset]);
            save_fg_config();
            return true;
        });
        list->addItem(preset);

        list->addItem(new tsl::elm::CategoryHeader("Runtime"));
        const char* state_text = !g_has_runtime
            ? "unavailable"
            : (g_fg_active ? "active" : "bypass");
        list->addItem(new tsl::elm::ListItem("State", state_text));
        if (g_fg_frame_us > 0) {
            std::array<char, 32> ms{};
            std::snprintf(ms.data(), ms.size(), "%u.%u ms",
                g_fg_frame_us / 1000U, (g_fg_frame_us % 1000U) / 100U);
            list->addItem(new tsl::elm::ListItem("LSFG time", ms.data()));
        }
        list->addItem(new tsl::elm::ListItem("Reports", g_report_status));

        list->addItem(new tsl::elm::CategoryHeader("Build"));
        list->addItem(new tsl::elm::ListItem("Revision", std::string{lsfg::version::git_revision}));

        frame->setContent(list);
        return frame;
    }
};

class LsfgOverlay final : public tsl::Overlay {
public:
    void initServices() override {
        load_fg_config();
        drain_reports();
    }
    void exitServices() override {}

    std::unique_ptr<tsl::Gui> loadInitialGui() override {
        return initially<StatusGui>();
    }
};

} // namespace

int main(int argc, char** argv) {
    return tsl::loop<LsfgOverlay>(argc, argv);
}

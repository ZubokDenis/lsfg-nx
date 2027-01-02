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
#include <sys/stat.h>
#include <utility>

// The overlay is a controller and a status display. It never touches the
// framebuffer and never blocks the game.

namespace {

constexpr std::size_t salty_shared_size = 0x1000;
constexpr const char* log_path = "sdmc:/SaltySD/saltynx_core.log";
constexpr const char* fg_config_path = "sdmc:/switch/lsfg-nx/fg_config.txt";
constexpr const char* fg_flag_path = "sdmc:/switch/lsfg-nx/fg.flag";
constexpr const char* template_elf_path = "sdmc:/switch/lsfg-nx/lsfg-nx.elf";
constexpr std::array<const char*, 6> preset_names{
    "Perf 1:4",
    "Perf 1:3",
    "Perf 1:2",
    "Quality 1:4",
    "Quality 1:3",
    "Quality 1:2",
};
constexpr std::array<const char*, 2> model_names{
    "3.1 SPIR-V",
    "4.0 DXBC",
};

std::string g_report_status{"not checked"};
bool g_fg_enabled{true};
std::uint32_t g_fg_preset{4}; // Quality 1:3
bool g_fg_native_res{};
std::uint32_t g_fg_model{};
bool g_swap_order{};
bool g_alt_phase{true};
std::uint32_t g_debug_view{}; // 0=Normal 60, 1=Gen Only, 2=Real Only
std::uint32_t g_guard_mode{2}; // 0=Off, 1=Border, 2=Full, 3=Strong
bool g_fg_active{};
std::uint32_t g_fg_frame_us{};
bool g_has_runtime{};
std::uint64_t g_current_tid{};

[[nodiscard]] std::uint64_t current_app_title_id() {
    std::uint64_t pid = 0;
    std::uint64_t tid = 0;
    if (R_SUCCEEDED(pmdmntInitialize())) {
        if (R_SUCCEEDED(pmdmntGetApplicationProcessId(&pid)) && pid != 0) {
            if (R_SUCCEEDED(pminfoInitialize())) {
                static_cast<void>(pminfoGetProgramId(&tid, pid));
                pminfoExit();
            }
        }
        pmdmntExit();
    }
    return tid;
}

[[nodiscard]] std::string plugin_path_for(const std::uint64_t tid) {
    std::array<char, 96> buf{};
    std::snprintf(buf.data(), buf.size(),
        "sdmc:/SaltySD/plugins/%016lX/lsfg-nx.elf", tid);
    return buf.data();
}

[[nodiscard]] bool file_exists(const std::string& path) {
    FILE* const f = std::fopen(path.c_str(), "rb");
    if (f == nullptr) {
        return false;
    }
    std::fclose(f);
    return true;
}

[[nodiscard]] bool install_for_title(const std::uint64_t tid) {
    FILE* const src = std::fopen(template_elf_path, "rb");
    if (src == nullptr) {
        return false;
    }

    std::array<char, 80> dir{};
    std::snprintf(dir.data(), dir.size(), "sdmc:/SaltySD/plugins/%016lX", tid);
    mkdir("sdmc:/SaltySD", 0777);
    mkdir("sdmc:/SaltySD/plugins", 0777);
    mkdir(dir.data(), 0777);

    const std::string dst_path = plugin_path_for(tid);
    FILE* const dst = std::fopen(dst_path.c_str(), "wb");
    if (dst == nullptr) {
        std::fclose(src);
        return false;
    }

    std::array<char, 8192> buf{};
    bool ok = true;
    for (;;) {
        const std::size_t n = std::fread(buf.data(), 1, buf.size(), src);
        if (n == 0) {
            break;
        }
        if (std::fwrite(buf.data(), 1, n, dst) != n) {
            ok = false;
            break;
        }
    }
    std::fflush(dst);
    std::fclose(dst);
    std::fclose(src);

    if (ok) {
        if (!file_exists(fg_flag_path)) {
            FILE* const fl = std::fopen(fg_flag_path, "wb");
            if (fl != nullptr) {
                std::fclose(fl);
            }
        }
    } else {
        std::remove(dst_path.c_str());
    }
    return ok;
}

[[nodiscard]] bool remove_for_title(const std::uint64_t tid) {
    return std::remove(plugin_path_for(tid).c_str()) == 0;
}

void load_fg_config() {
    g_fg_enabled = true;
    g_fg_preset = 4;
    g_fg_native_res = false;
    g_fg_model = 0;
    g_swap_order = false;
    g_alt_phase = true;
    g_debug_view = 0;
    g_guard_mode = 2;
    FILE* const file = std::fopen(fg_config_path, "rb");
    if (file == nullptr) {
        return;
    }
    std::array<char, 256> text{};
    const std::size_t n = std::fread(text.data(), 1, text.size() - 1U, file);
    std::fclose(file);
    text[n] = '\0';
    const std::string_view view{text.data(), n};
    if (const std::size_t pos = view.find("enabled="); pos != std::string_view::npos) {
        g_fg_enabled = (view[pos + 8U] != '0');
    }
    if (const std::size_t pos = view.find("preset="); pos != std::string_view::npos) {
        const char ch = view[pos + 7U];
        if (ch >= '0' && ch <= '5') {
            g_fg_preset = static_cast<std::uint32_t>(ch - '0');
        }
    }
    if (const std::size_t pos = view.find("res="); pos != std::string_view::npos) {
        g_fg_native_res = (view[pos + 4U] == '1');
    }
    if (const std::size_t pos = view.find("model="); pos != std::string_view::npos) {
        g_fg_model = (view[pos + 6U] == '1') ? 1U : 0U;
    }
    if (const std::size_t pos = view.find("order="); pos != std::string_view::npos) {
        g_swap_order = (view[pos + 6U] == '1');
    }
    if (const std::size_t pos = view.find("phase="); pos != std::string_view::npos) {
        g_alt_phase = (view[pos + 6U] != '0');
    }
    if (const std::size_t pos = view.find("view="); pos != std::string_view::npos) {
        const char ch = view[pos + 5U];
        if (ch >= '0' && ch <= '2') {
            g_debug_view = static_cast<std::uint32_t>(ch - '0');
        }
    }
    if (const std::size_t pos = view.find("guard="); pos != std::string_view::npos) {
        const char ch = view[pos + 6U];
        if (ch >= '0' && ch <= '3') {
            g_guard_mode = static_cast<std::uint32_t>(ch - '0');
        }
    }
}

void save_fg_config() {
    FILE* const file = std::fopen(fg_config_path, "wb");
    if (file == nullptr) {
        return;
    }
    std::fprintf(file,
        "enabled=%u\npreset=%u\nres=%u\nmodel=%u\norder=%u\nphase=%u\nview=%u\nguard=%u\n",
        g_fg_enabled ? 1U : 0U,
        static_cast<unsigned>(g_fg_preset),
        g_fg_native_res ? 1U : 0U,
        static_cast<unsigned>(g_fg_model),
        g_swap_order ? 1U : 0U,
        g_alt_phase ? 1U : 0U,
        static_cast<unsigned>(g_debug_view),
        static_cast<unsigned>(g_guard_mode));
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
    const std::uint32_t lf = reports->live_fg_enabled;
    g_fg_enabled = (lf & 1U) != 0U;
    g_swap_order = (lf & (1U << 8U)) != 0U;
    g_alt_phase = (lf & (1U << 9U)) != 0U;
    g_debug_view = (lf >> 10U) & 3U;
    g_guard_mode = (lf >> 12U) & 3U;
    shmemClose(&memory);

    if (write_failed) {
        publish_status("log write failed");
    } else {
        publish_status("wrote " + std::to_string(written)
            + ", dropped " + std::to_string(dropped));
    }
}

void push_live_flags() {
    Handle handle = INVALID_HANDLE;
    if (R_FAILED(get_shared_memory_handle(handle)) || handle == INVALID_HANDLE) {
        return;
    }
    const std::uint32_t packed = (g_fg_enabled ? 1U : 0U)
        | (g_swap_order ? (1U << 8U) : 0U)
        | (g_alt_phase ? (1U << 9U) : 0U)
        | ((g_debug_view & 3U) << 10U)
        | ((g_guard_mode & 3U) << 12U);
    SharedMemory memory{};
    shmemLoadRemote(&memory, handle, salty_shared_size, Perm_Rw);
    if (R_SUCCEEDED(shmemMap(&memory))) {
        if (auto* const reports = find_reports(memory); reports != nullptr) {
            reports->live_fg_enabled = packed;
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
            push_live_flags();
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

        auto* res_item = new tsl::elm::ListItem("LSFG Res (restart)",
            g_fg_native_res ? "Native" : "720p");
        res_item->setClickListener([res_item](const u64 keys) {
            if ((keys & HidNpadButton_A) == 0) {
                return false;
            }
            g_fg_native_res = !g_fg_native_res;
            res_item->setValue(g_fg_native_res ? "Native" : "720p");
            save_fg_config();
            return true;
        });
        list->addItem(res_item);

        auto* model_item = new tsl::elm::ListItem("Model (restart)", model_names[g_fg_model]);
        model_item->setClickListener([model_item](const u64 keys) {
            if ((keys & HidNpadButton_A) == 0) {
                return false;
            }
            g_fg_model = (g_fg_model + 1U) % static_cast<std::uint32_t>(model_names.size());
            model_item->setValue(model_names[g_fg_model]);
            save_fg_config();
            return true;
        });
        list->addItem(model_item);

        list->addItem(new tsl::elm::CategoryHeader("Debug (live)"));
        auto* order_item = new tsl::elm::ListItem("Order",
            g_swap_order ? "Real -> Gen" : "Gen -> Real");
        order_item->setClickListener([order_item](const u64 keys) {
            if ((keys & HidNpadButton_A) == 0) {
                return false;
            }
            g_swap_order = !g_swap_order;
            order_item->setValue(g_swap_order ? "Real -> Gen" : "Gen -> Real");
            save_fg_config();
            push_live_flags();
            return true;
        });
        list->addItem(order_item);

        auto* phase_item = new tsl::elm::ListItem("Phase",
            g_alt_phase ? "Alt (f)" : "Normal (f-1)");
        phase_item->setClickListener([phase_item](const u64 keys) {
            if ((keys & HidNpadButton_A) == 0) {
                return false;
            }
            g_alt_phase = !g_alt_phase;
            phase_item->setValue(g_alt_phase ? "Alt (f)" : "Normal (f-1)");
            save_fg_config();
            push_live_flags();
            return true;
        });
        list->addItem(phase_item);

        static constexpr std::array<const char*, 3> view_names{
            "Normal 60", "Gen Only", "Real Only"};
        auto* view_item = new tsl::elm::ListItem("View", view_names[g_debug_view % 3U]);
        view_item->setClickListener([view_item](const u64 keys) {
            if ((keys & HidNpadButton_A) == 0) {
                return false;
            }
            g_debug_view = (g_debug_view + 1U) % 3U;
            view_item->setValue(view_names[g_debug_view]);
            save_fg_config();
            push_live_flags();
            return true;
        });
        list->addItem(view_item);

        static constexpr std::array<const char*, 4> guard_names{
            "Off", "Border", "Full", "Strong"};
        auto* guard_item = new tsl::elm::ListItem("Guard", guard_names[g_guard_mode & 3U]);
        guard_item->setClickListener([guard_item](const u64 keys) {
            if ((keys & HidNpadButton_A) == 0) {
                return false;
            }
            g_guard_mode = (g_guard_mode + 1U) & 3U;
            guard_item->setValue(guard_names[g_guard_mode]);
            save_fg_config();
            push_live_flags();
            return true;
        });
        list->addItem(guard_item);

        list->addItem(new tsl::elm::CategoryHeader("This Game"));
        if (g_current_tid != 0) {
            std::array<char, 24> tid_hex{};
            std::snprintf(tid_hex.data(), tid_hex.size(), "%016lX", g_current_tid);
            list->addItem(new tsl::elm::ListItem("Title ID", tid_hex.data()));

            const bool installed = file_exists(plugin_path_for(g_current_tid));
            auto* game_btn = new tsl::elm::ListItem(
                installed ? "Remove from game" : "Add to this game",
                installed ? "Installed" : "Not added");
            game_btn->setClickListener([game_btn](const u64 keys) {
                if ((keys & HidNpadButton_A) == 0) {
                    return false;
                }
                const bool has_it = file_exists(plugin_path_for(g_current_tid));
                if (has_it) {
                    if (remove_for_title(g_current_tid)) {
                        game_btn->setText("Add to this game");
                        game_btn->setValue("Restart game");
                    } else {
                        game_btn->setValue("Remove failed");
                    }
                } else {
                    if (install_for_title(g_current_tid)) {
                        game_btn->setText("Remove from game");
                        game_btn->setValue("Restart game");
                    } else {
                        game_btn->setValue("No template");
                    }
                }
                return true;
            });
            list->addItem(game_btn);
        } else {
            list->addItem(new tsl::elm::ListItem("Game", "None running"));
        }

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
        g_current_tid = current_app_title_id();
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

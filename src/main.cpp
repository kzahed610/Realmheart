#include <glib.h>

#include "core/RestartHandshake.hpp"
#include "core/ShellCommand.hpp"
#include "core/ShellControl.hpp"
#include "services/HyprlandWorkspaces.hpp"
#include "services/PowerProfiles.hpp"
#include "services/ScopeModules.hpp"
#include "services/companion/VoiceConfig.hpp"
#include "services/companion/VoiceSetup.hpp"
#include "services/RightSidebarServices.hpp"
#include "ui/GtkApp.hpp"
#include "ui/ResolutionDiagnostics.hpp"
#include "ui/ShellApp.hpp"
#include "ui/wallpaper/WallpaperBackend.hpp"

#include <cerrno>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <thread>
#include <unistd.h>

#ifndef REALMHEART_VERSION
#define REALMHEART_VERSION "unknown"
#endif

namespace {

std::string get_supported_commands() {
    std::string list = "sidebar-right-toggle, bar-toggle, character-toggle, character-hair-mode, osd-volume, osd-brightness, lock-session, logout-menu, screenshot-full, screenshot-area, extract-ocr, start-recording, stop-recording, toggle-notes, set-wallpaper, set-wallpaper-path, set-wallpaper-backend, wallpaper-backend-status, generate-theme, launch-launcher, launch-launcher-query, workspace-overview-toggle, mana-cores-toggle, companion-toggle, companion-show, companion-hide, companion-panel, restart, quit";
    return list;
}

void print_usage() {
    std::cout << "Realmheart " << REALMHEART_VERSION << "\n"
              << "Usage:\n"
              << "  realmheart --list-modules        Print confirmed module registry\n"
              << "  realmheart --resolution-status   Print display-tier geometry and asset provenance\n"
              << "  realmheart --cycle-power-profile Cycle battery-saver/balanced/performance\n"
              << "  realmheart --workspace-status   Print Hyprland workspace snapshot\n"
              << "  realmheart --right-sidebar-status Print right sidebar service report\n"
              << "  realmheart --shell [--wallpaper-backend gtk|native]\n"
              << "                                  Run the persistent Realmheart shell\n"
              << "  realmheart --command NAME        Send a command to the running shell\n"
              << "  realmheart --sidebar [--timeout N] Show the right sidebar MVP layer surface\n"
              << "  realmheart --companion-widget [--timeout N] Show the companion widget layer surface\n"
              << "  realmheart --voice-setup <wake|stt|tts|all> [--json] Install/verify local voice engines\n"
              << "  realmheart --bar [--timeout N]     Show the safe vertical bar MVP layer surface\n"
              << "  realmheart --test-layer [--timeout N] Show a temporary GTK layer-shell test surface\n"
              << "  realmheart --lockscreen-test [--timeout N] Show the lockscreen surface\n"
              << "  realmheart --help                Show this help\n";
}

bool parse_positive_int(std::string_view text, int& value) {
    int parsed = 0;
    const auto* begin = text.data();
    const auto* end = begin + text.size();
    const auto result = std::from_chars(begin, end, parsed);
    if (result.ec != std::errc{} || result.ptr != end || parsed <= 0) {
        return false;
    }

    value = parsed;
    return true;
}

int parse_timeout_option(int argc, char** argv, int& timeout_seconds, std::string_view command_name) {
    timeout_seconds = 5;

    for (int index = 2; index < argc; ++index) {
        const std::string_view argument = argv[index];
        if (argument != "--timeout") {
            std::cerr << "Unknown " << command_name << " argument: " << argument << "\n";
            return 2;
        }

        if (index + 1 >= argc) {
            std::cerr << "--timeout requires a positive integer value\n";
            return 2;
        }

        if (!parse_positive_int(argv[++index], timeout_seconds)) {
            std::cerr << "Invalid --timeout value: " << argv[index] << "\n";
            return 2;
        }
    }

    return 0;
}

std::string current_executable_path() {
    std::error_code error;
    const auto path = std::filesystem::read_symlink("/proc/self/exe", error);
    return error ? std::string{} : path.string();
}


bool is_screenshot_command(realmheart::core::ShellCommand command) {
    return command == realmheart::core::ShellCommand::ScreenshotFull ||
           command == realmheart::core::ShellCommand::ScreenshotArea ||
           command == realmheart::core::ShellCommand::ExtractOCR;
}

int run_screenshot_helper_direct() {
    const std::string executable = current_executable_path();
    if (!executable.empty()) {
        const auto sibling = std::filesystem::path(executable).parent_path() /
            "realmheart-screenshot";
        if (::access(sibling.c_str(), X_OK) == 0) {
            ::execl(
                sibling.c_str(),
                sibling.c_str(),
                static_cast<char*>(nullptr)
            );
            std::cerr << "Unable to launch Realmheart screenshot helper: "
                      << std::strerror(errno) << '\n';
            return 1;
        }
    }

    ::execlp(
        "realmheart-screenshot",
        "realmheart-screenshot",
        static_cast<char*>(nullptr)
    );
    std::cerr << "Unable to launch realmheart-screenshot from PATH: "
              << std::strerror(errno) << '\n';
    return 1;
}

int run_restart_helper(int argc, char** argv) {
    if (argc != 5) {
        std::cerr << "Invalid internal restart-helper invocation\n";
        return 2;
    }

    int handoff_fd = 0;
    if (!parse_positive_int(argv[4], handoff_fd)) {
        std::cerr << "Invalid restart-helper handoff FD\n";
        return 2;
    }
    const auto fail = [handoff_fd](int error_code) {
        static_cast<void>(realmheart::core::restart_handshake::send_message(
            handoff_fd,
            realmheart::core::restart_handshake::MessageType::Failure,
            error_code > 0 ? error_code : EIO
        ));
        return 1;
    };

    int old_pid_value = 0;
    if (!parse_positive_int(argv[2], old_pid_value)) {
        std::cerr << "Invalid restart-helper PID\n";
        return fail(EINVAL);
    }
    static_cast<void>(old_pid_value);

    const auto backend = realmheart::ui::wallpaper::parse_wallpaper_backend_type(argv[3]);
    if (!backend) {
        std::cerr << "Invalid restart-helper wallpaper backend\n";
        return fail(EINVAL);
    }

    const std::string executable = current_executable_path();
    if (executable.empty()) {
        std::cerr << "Unable to resolve Realmheart executable for restart\n";
        return fail(ENOENT);
    }

    if (!realmheart::core::restart_handshake::send_message(
            handoff_fd,
            realmheart::core::restart_handshake::MessageType::HelperReady
        )) {
        return 1;
    }

    realmheart::core::restart_handshake::Message release_message;
    if (!realmheart::core::restart_handshake::wait_for_message(
            handoff_fd,
            release_message,
            realmheart::core::restart_handshake::kTimeoutMilliseconds
        ) || release_message.type !=
            realmheart::core::restart_handshake::MessageType::ReleaseOld) {
        const int wait_error = errno != 0 ? errno : EPROTO;
        std::cerr << "Unable to receive old Realmheart release: "
                  << std::strerror(wait_error) << '\n';
        return fail(wait_error);
    }

    const std::string backend_name(
        realmheart::ui::wallpaper::wallpaper_backend_type_name(*backend)
    );
    const std::string readiness_fd = std::to_string(handoff_fd);
    ::execl(
        executable.c_str(),
        executable.c_str(),
        "--shell",
        "--wallpaper-backend",
        backend_name.c_str(),
        "--restart-readiness-fd",
        readiness_fd.c_str(),
        static_cast<char*>(nullptr)
    );

    const int exec_error = errno;
    std::cerr << "Unable to relaunch Realmheart: " << std::strerror(exec_error) << '\n';
    return fail(exec_error);
}

} // namespace

int main(int argc, char** argv) {
    const std::string command = argc > 1 ? argv[1] : "--help";

    if (command == "--restart-helper") {
        return run_restart_helper(argc, argv);
    }

    if (command == "--help" || command == "-h") {
        print_usage();
        return 0;
    }
    if (command == "--version") {
        std::cout << "Realmheart " << REALMHEART_VERSION << "\n";
        return 0;
    }


    if (command == "--resolution-status") {
        std::cout << realmheart::ui::resolution_compatibility_report();
        return 0;
    }

    if (command == "--shell") {
        auto wallpaper_backend =
            realmheart::ui::wallpaper::wallpaper_backend_from_environment();
        int restart_readiness_fd = -1;

        for (int index = 2; index < argc; ++index) {
            const std::string_view argument = argv[index];
            if (argument == "--restart-readiness-fd") {
                if (index + 1 >= argc || !parse_positive_int(
                        argv[++index],
                        restart_readiness_fd
                    )) {
                    std::cerr << "Invalid --restart-readiness-fd value\n";
                    return 2;
                }
                continue;
            }
            if (argument != "--wallpaper-backend") {
                std::cerr << "Unknown --shell argument: " << argument << '\n';
                return 2;
            }
            if (index + 1 >= argc) {
                std::cerr << "--wallpaper-backend requires gtk or native\n";
                return 2;
            }

            const auto parsed = realmheart::ui::wallpaper::parse_wallpaper_backend_type(
                argv[++index]
            );
            if (!parsed) {
                std::cerr << "Invalid wallpaper backend: " << argv[index]
                          << " (expected gtk or native)\n";
                return 2;
            }
            wallpaper_backend = *parsed;
        }

        return realmheart::ui::run_shell(
            wallpaper_backend,
            restart_readiness_fd
        );
    }

    if (command == "--command") {
        if (argc < 3) {
            std::cerr << "--command requires at least one command name\n"
                      << "Supported: " << get_supported_commands() << "\n";
            return 2;
        }

        const auto shell_command = realmheart::core::parse_shell_command(argv[2]);
        if (!shell_command) {
            std::cerr << "Unknown shell command: " << argv[2] << '\n'
                      << "Supported: " << get_supported_commands() << "\n";
            return 2;
        }

        std::string_view shell_argument;
        if (*shell_command == realmheart::core::ShellCommand::LockSession) {
            if (argc > 4 || (argc == 4 && std::string_view(argv[3]).empty())) {
                std::cerr << argv[2] << " accepts at most one non-empty request token\n";
                return 2;
            }
            if (argc == 4) shell_argument = argv[3];
        } else if (realmheart::core::shell_command_requires_argument(*shell_command)) {
            if (argc != 4 || std::string_view(argv[3]).empty()) {
                std::cerr << argv[2] << " requires exactly one argument\n";
                return 2;
            }
            shell_argument = argv[3];
        } else if (argc != 3) {
            std::cerr << argv[2] << " does not accept arguments\n";
            return 2;
        }

        if (is_screenshot_command(*shell_command)) {
            return run_screenshot_helper_direct();
        }
        const auto result = *shell_command == realmheart::core::ShellCommand::LockSession &&
                !shell_argument.empty()
            ? realmheart::core::request_shell_lock(shell_argument)
            : realmheart::core::send_shell_command(*shell_command, shell_argument);
        switch (result) {
        case realmheart::core::ShellControlResult::Delivered:
            return 0;
        case realmheart::core::ShellControlResult::LockReady:
            return 0;
        case realmheart::core::ShellControlResult::NotRunning:
            std::cerr << "Realmheart shell is not running\n";
            return 1;
        case realmheart::core::ShellControlResult::RegistrationFailed:
            return 3;
        case realmheart::core::ShellControlResult::ActionUnavailable:
            std::cerr << "Running Realmheart shell does not expose command: " << argv[2] << '\n';
            return 4;
        case realmheart::core::ShellControlResult::InvalidArgument:
            std::cerr << "Invalid or missing argument for command: " << argv[2] << '\n';
            return 2;
        case realmheart::core::ShellControlResult::DeliveryFailed:
            std::cerr << "Realmheart shell command could not be delivered\n";
            return 5;
        case realmheart::core::ShellControlResult::LockFailed:
            std::cerr << "Realmheart native lock was not confirmed\n";
            return 125;
        }
    }

    if (command == "--list-modules") {
        const auto registry = realmheart::services::build_confirmed_module_registry();
        std::cout << registry.describe();
        return 0;
    }

    if (command == "--cycle-power-profile") {
        const auto mutation = realmheart::services::PowerProfiles::cycle_result();
        if (mutation.status != realmheart::services::PowerProfileMutationStatus::Applied ||
            !mutation.observed_profile) {
            const char* status = mutation.status == realmheart::services::PowerProfileMutationStatus::Unknown
                ? "state unknown"
                : "not applied";
            std::cerr << "Unable to cycle power profile (" << status << ")";
            if (!mutation.error.empty()) std::cerr << ": " << mutation.error;
            std::cerr << '\n';
            return 1;
        }
        std::cout << "Power profile set to " << *mutation.observed_profile << '\n';
        return 0;
    }

    if (command == "--workspace-status") {
        const auto snapshot = realmheart::services::HyprlandWorkspaces::read();
        std::cout << realmheart::services::HyprlandWorkspaces::describe(snapshot);
        return 0;
    }

    if (command == "--right-sidebar-status") {
        realmheart::services::RightSidebarServices services_report;
        services_report.printReport();
        return 0;
    }

    if (command == "--bar") {
        int timeout_seconds = 5;
        const int parse_status = parse_timeout_option(argc, argv, timeout_seconds, "--bar");
        if (parse_status != 0) {
            print_usage();
            return parse_status;
        }

        return realmheart::ui::run_bar(timeout_seconds);
    }

    if (command == "--sidebar") {
        int timeout_seconds = 5;
        const int parse_status = parse_timeout_option(argc, argv, timeout_seconds, "--sidebar");
        if (parse_status != 0) {
            print_usage();
            return parse_status;
        }

        return realmheart::ui::run_sidebar(timeout_seconds);
    }

    if (command == "--voice-setup") {
        // Headless local voice setup for the installer (owner review
        // 12-13v): pulls/probes engines via the same VoiceSetup
        // service the widget uses, rewires voice.json on STT
        // success, prints human lines or one JSON object.
        using namespace realmheart::services::companion;
        std::string engine_arg = argc > 2 ? argv[2] : "";
        bool json_out = false;
        for (int i = 3; i < argc; ++i) {
            if (std::string_view(argv[i]) == "--json") {
                json_out = true;
            }
        }
        std::vector<VoiceEngineKind> kinds;
        if (engine_arg == "all") {
            kinds = {VoiceEngineKind::Stt, VoiceEngineKind::Wake, VoiceEngineKind::Tts};
        } else if (engine_arg == "stt") {
            kinds = {VoiceEngineKind::Stt};
        } else if (engine_arg == "wake") {
            kinds = {VoiceEngineKind::Wake};
        } else if (engine_arg == "tts") {
            kinds = {VoiceEngineKind::Tts};
        } else {
            std::cerr << "usage: realmheart --voice-setup <wake|stt|tts|all> [--json]\n";
            return 2;
        }
        VoiceConfig config = VoiceConfig::suggested_defaults();
        const auto cfg_path = companion_voice_config_path();
        std::string load_error;
        if (std::filesystem::exists(cfg_path)) {
            const bool loaded = config.load_from(cfg_path, load_error);
            (void)loaded; // defaults already in place on failure
        }
        const auto json_escape = [](const std::string& text) {
            std::string out;
            for (char c : text) {
                if (c == '"' || c == '\\') {
                    out += '\\';
                }
                if (c == '\n') {
                    out += "\\n";
                } else if (c == '\r') {
                    out += "\\r";
                } else if (c == '\t') {
                    out += "\\t";
                } else {
                    out += c;
                }
            }
            return out;
        };
        bool all_ok = true;
        std::string json_engine_parts;
        for (const VoiceEngineKind kind : kinds) {
            VoiceSetupResult result = setup_engine(kind, config);
            if (result.ok &&
                (kind == VoiceEngineKind::Stt || kind == VoiceEngineKind::Wake) &&
                !stt_binary_ready(config.stt.local_command)) {
                if (const auto binary = find_stt_binary(
                        companion_voice_models_dir(VoiceEngineKind::Stt));
                    binary.has_value()) {
                    config.stt.local_command = binary->string() +
                        " transcribe --model {model} --input {wav} --decoder tdt --json";
                    if (config.stt.local_model_path.empty()) {
                        config.stt.local_model_path =
                            (companion_voice_models_dir(VoiceEngineKind::Stt) /
                             "tdt_ctc-110m-q8_0.gguf").string();
                    }
                    std::string save_error;
                    std::error_code ec;
                    std::filesystem::create_directories(cfg_path.parent_path(), ec);
                    if (!config.save_to(cfg_path, save_error)) {
                        result.ok = false;
                        result.error = "rewire save failed: " + save_error;
                    }
                }
            }
            if (result.ok && kind == VoiceEngineKind::Wake &&
                !wake_kws_model_dir(config).has_value()) {
                // Point the wake engine at the pulled KWS model dir
                // (fresh defaults already do; legacy configs may point
                // at the old STT stack or a stale sherpa path).
                const std::filesystem::path kws_dir =
                    companion_voice_models_dir(VoiceEngineKind::Wake) /
                    kWakeKwsModelDirName;
                VoiceConfig probe = config;
                probe.wake.local_model_path = kws_dir.string();
                if (wake_kws_model_dir(probe).has_value()) {
                    config.wake.local_model_path = kws_dir.string();
                    std::string save_error;
                    std::error_code ec;
                    std::filesystem::create_directories(cfg_path.parent_path(), ec);
                    if (!config.save_to(cfg_path, save_error)) {
                        result.ok = false;
                        result.error = "rewire save failed: " + save_error;
                    }
                }
            }
            std::string tts_program;
            if (kind == VoiceEngineKind::Tts) {
                std::istringstream tts_tokens(config.tts.local_command);
                tts_tokens >> tts_program;
            }
            if (result.ok && kind == VoiceEngineKind::Tts &&
                config.tts.backend == VoiceBackend::Local &&
                (tts_program == "{model}" || !probe_pocket_tts(config.tts).ok)) {
                // Same rewire contract as STT: point the command at the
                // pulled binary only when the configured one does not
                // resolve (a customised working command wins).
                if (const auto binary = find_tts_binary(
                        companion_voice_models_dir(VoiceEngineKind::Tts));
                    binary.has_value()) {
                    config.tts.local_command = binary->string() +
                        " generate --language english_18m_2026-10 --voice {voice} "
                        "--text={text} --output-path {wav_out} --max-tokens 500 -q";
                    config.tts.local_model_path = binary->string();
                    std::string save_error;
                    std::error_code ec;
                    std::filesystem::create_directories(cfg_path.parent_path(), ec);
                    if (!config.save_to(cfg_path, save_error)) {
                        result.ok = false;
                        result.error = "rewire save failed: " + save_error;
                    }
                }
            }
            all_ok = all_ok && result.ok;
            if (json_out) {
                if (!json_engine_parts.empty()) {
                    json_engine_parts += ",";
                }
                json_engine_parts +=
                    "\"" + result.engine + "\":{" +
                    "\"ok\":" + (result.ok ? "true" : "false") +
                    ",\"detail\":\"" + json_escape(result.detail) +
                    "\",\"error\":\"" + json_escape(result.error) +
                    "\",\"installed_path\":\"" + json_escape(result.installed_path) +
                    "\"}";
            } else {
                std::cout << (result.ok ? "[ok] " : "[failed] ") << result.engine
                          << ": " << (result.ok ? result.detail : result.error)
                          << "\n";
            }
        }
        if (json_out) {
            std::cout << "{\"ok\":" << (all_ok ? "true" : "false")
                      << ",\"engines\":{" << json_engine_parts << "}}\n";
        }
        return all_ok ? 0 : 1;
    }

    if (command == "--companion-widget") {
        int timeout_seconds = 5;
        const int parse_status = parse_timeout_option(argc, argv, timeout_seconds, "--companion-widget");
        if (parse_status != 0) {
            print_usage();
            return parse_status;
        }

        return realmheart::ui::run_companion_widget(timeout_seconds);
    }

    if (command == "--test-layer") {
        int timeout_seconds = 5;
        const int parse_status = parse_timeout_option(argc, argv, timeout_seconds, "--test-layer");
        if (parse_status != 0) {
            print_usage();
            return parse_status;
        }

        return realmheart::ui::run_test_layer(timeout_seconds);
    }

    if (command == "--lockscreen-test") {
        int timeout_seconds = 5;
        const int parse_status = parse_timeout_option(argc, argv, timeout_seconds, "--lockscreen-test");
        if (parse_status != 0) {
            print_usage();
            return parse_status;
        }

        return realmheart::ui::run_lockscreen_test(timeout_seconds);
    }

    std::cerr << "Unknown argument: " << command << "\n";
    print_usage();
    return 2;
}

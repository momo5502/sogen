#include "std_include.hpp"

#include <CLI/CLI.hpp>

#include <windows_emulator.hpp>
#include <code_page.hpp>
#include <managed_process_start.hpp>
#include <backend_selection.hpp>
#include <win_gdb_stub_handler.hpp>
#include <minidump_loader.hpp>
#include <scoped_hook.hpp>
#include <registry/registry_file.hpp>
#include <registry/registry_state_file.hpp>

#include "object_watching.hpp"
#include <snapshot.hpp>
#include "analysis.hpp"
#include "analysis_reporter.hpp"
#include "jsonl_reporter.hpp"
#include "stdout_file_reporter.hpp"
#include <windows-symbols/symbol_loader.hpp>
#include "tenet_tracer.hpp"
#include <subprocess_process_manager.hpp>

#include <utils/finally.hpp>
#include <utils/interupt_handler.hpp>
#include <utils/executable_path.hpp>
#include <utils/string.hpp>

#if defined(OS_EMSCRIPTEN) && !defined(SOGEN_EMSCRIPTEN_SUPPORT_NODEJS)
#include <event_handler.hpp>
#endif

#ifndef _WIN32
#include <csignal>
#endif

namespace sogen
{
    namespace
    {
        using namespace symbols; // NOLINT(google-build-using-namespace)

        std::filesystem::path get_current_binary_dir()
        {
            return utils::get_current_executable_path().parent_path();
        }

        const std::map<std::string, backend_type>& get_backend_names()
        {
            static const std::map<std::string, backend_type> backends{
                {"unicorn", backend_type::unicorn}, {"icicle", backend_type::icicle}, {"whp", backend_type::whp},
                {"kvm", backend_type::kvm},         {"fex", backend_type::fex},       {"hvf", backend_type::hvf},
                {"seccomp", backend_type::seccomp}, {"umi", backend_type::umi},
            };
            return backends;
        }

#ifndef OS_EMSCRIPTEN
        // The sandbox runner is only built for WHP and KVM hosts; on the others the analyzer runs child processes itself.
        std::filesystem::path get_managed_process_executable(const bool use_sandbox)
        {
            if (!use_sandbox)
            {
                return utils::get_current_executable_path();
            }
#ifdef _WIN32
            return get_current_binary_dir() / "sandbox.exe";
#else
            return get_current_binary_dir() / "sandbox";
#endif
        }
#endif

        // Not an aggregate: GCC 15+ reports the set members as uninitialized once
        // the value-initialization of the base is inlined.
        struct analysis_options : analysis_settings
        {
            analysis_options() = default;

            mutable bool use_gdb{false};
            std::string gdb_host{"127.0.0.1"};
            uint16_t gdb_port{28960};
            std::string gdb_architecture{"64bits"};
            bool log_executable_access{false};
            bool log_foreign_module_access{false};
            bool tenet_trace{false};
            bool prepend_call_count{false};
#ifndef OS_EMSCRIPTEN
            bool trace_children{false};
#endif
#if defined(OS_EMSCRIPTEN) && !defined(SOGEN_EMSCRIPTEN_SUPPORT_NODEJS)
            bool pause_before_start{false};
#endif
            std::optional<uint64_t> break_call{};
            std::filesystem::path dump{};
            std::filesystem::path snapshot_directory{"snapshots"};
            std::filesystem::path minidump_path{};
            std::filesystem::path report_path{};
            std::filesystem::path stdout_path{};
            std::string report_format{"jsonl"};
            std::string whp_execution_hook_mode{"auto"};
            std::optional<backend_type> backend{};
            network::network_mode network{network::network_mode::offline};
            bool steam_app_tickets{false};
            bool enable_children{false};
            std::optional<bool> instruction_precision{};
            bool native_timing{false};
            bool keep_guest_time{false};
            uint32_t vcpu_count{1};
            std::filesystem::path registry_path{get_current_binary_dir() / "registry"};
            std::vector<std::filesystem::path> registry_files{};
            std::filesystem::path registry_state{};
            std::optional<uint32_t> ansi_code_page{};
            std::optional<uint32_t> oem_code_page{};
            std::filesystem::path emulation_root{};
            std::filesystem::path working_directory{};
            uint16_t managed_process_port{};
            std::string managed_process_token{};
            managed_process_connection* managed_process{};
            filesystem_mode root_mode{default_root_mode};
            std::vector<mount_spec> mounts{};
            utils::unordered_insensitive_u16string_map<std::u16string> environment{};
            symbol_options symbols{};
        };

#ifndef OS_EMSCRIPTEN
        // Only options the sandbox defines: it stops parsing at the first one it does not know and drops the rest.
        std::vector<std::string> create_sandbox_arguments(const analysis_options& options, const uint16_t port, const std::string& token)
        {
            std::vector<std::string> arguments{"--managed-process-port", std::to_string(port), "--managed-process-token", token};
            arguments.emplace_back("--network");
            arguments.emplace_back(network::to_string(options.network));
            if (options.steam_app_tickets)
            {
                arguments.emplace_back("--steam-app-tickets");
            }
            if (options.spoof_gpu_features)
            {
                arguments.emplace_back("--spoof-gpu-features");
            }
            if (options.elevated)
            {
                arguments.emplace_back("--elevated");
            }
            if (options.enable_children)
            {
                arguments.emplace_back("--enable-children");
            }

            const auto add_path = [&](const std::string_view option, const std::filesystem::path& path) {
                if (!path.empty())
                {
                    arguments.emplace_back(option);
                    arguments.push_back(path.string());
                }
            };
            add_path("--emulation", options.emulation_root);
            add_path("--registry", options.registry_path);
            add_path("--snapshot-dir", options.snapshot_directory);
            for (const auto& registry_file : options.registry_files)
            {
                arguments.emplace_back("--reg-file");
                arguments.push_back(registry_file.string());
            }
            arguments.emplace_back("--root-mode");
            arguments.emplace_back(to_string(options.root_mode));
            for (const auto& mount : options.mounts)
            {
                arguments.emplace_back("--mount");
                arguments.push_back(render_mount_spec(mount));
            }

            return arguments;
        }

        std::vector<std::string> create_analyzer_arguments(const analysis_options& options, const uint16_t port, const std::string& token,
                                                           const uint64_t child_id)
        {
            auto arguments = create_sandbox_arguments(options, port, token);
            if (options.trace_children)
            {
                arguments.insert(arguments.end(), {"--trace-children", "--backend", "whp"});
                const auto add_flag = [&](const std::string_view flag, const bool enabled) {
                    if (enabled)
                    {
                        arguments.emplace_back(flag);
                    }
                };
                add_flag("--very-concise", options.skip_generic_activity);
                add_flag("--concise", options.concise_logging);
                add_flag("--verbose", options.verbose_logging);
                add_flag("--watch-rdtsc", options.watch_rdtsc);
                add_flag("--skip-modules", options.skip_modules);
                const auto add_output = [&](const std::string_view option, std::filesystem::path path) {
                    if (!path.empty())
                    {
                        path.replace_filename(path.stem().string() + ".child-" + std::to_string(child_id) + path.extension().string());
                        arguments.emplace_back(option);
                        arguments.push_back(path.string());
                    }
                };
                add_output("--report", options.report_path);
                add_output("--stdout", options.stdout_path);
                arguments.insert(arguments.end(), {"--report-format", options.report_format});
                for (const auto& module : options.modules)
                {
                    arguments.insert(arguments.end(), {"--module", module});
                }
                for (const auto& function : options.ignored_functions)
                {
                    arguments.insert(arguments.end(), {"--ignore", function});
                }
            }
            else if (options.backend)
            {
                const auto& names = get_backend_names();
                const auto name = std::ranges::find(names, *options.backend, [](const auto& entry) { return entry.second; });
                if (name != names.end())
                {
                    arguments.emplace_back("--backend");
                    arguments.push_back(name->first);
                }
            }
            if (options.reproducible)
            {
                arguments.emplace_back("--reproducible");
            }
            if (options.instruction_precision)
            {
                arguments.emplace_back(*options.instruction_precision ? "--inst-precision" : "--no-inst-precision");
            }
            if (options.native_timing)
            {
                arguments.emplace_back("--native-timing");
            }

            return arguments;
        }
#endif

        void split_and_insert(std::set<std::string, std::less<>>& container, const std::string_view str, const char splitter = ',')
        {
            size_t current_start = 0;
            for (size_t i = 0; i < str.size(); ++i)
            {
                const auto value = str[i];
                if (value != splitter)
                {
                    continue;
                }

                if (current_start < i)
                {
                    container.emplace(str.substr(current_start, i - current_start));
                }

                current_start = i + 1;
            }

            if (current_start < str.size())
            {
                container.emplace(str.substr(current_start));
            }
        }

        gdb_target_architecture parse_gdb_target_architecture(const std::string_view value)
        {
            if (value == "auto")
            {
                return gdb_target_architecture::automatic;
            }

            if (value == "32bits")
            {
                return gdb_target_architecture::bits_32;
            }

            if (value == "64bits")
            {
                return gdb_target_architecture::bits_64;
            }

            throw std::invalid_argument("Invalid GDB target architecture");
        }

        struct analysis_state
        {
            analysis_context& context_;
            windows_emulator& win_emu_;
            scoped_hook env_data_hook_;
            scoped_hook env_ptr_hook_;
            scoped_hook params_hook_;
            scoped_hook ldr_hook_;
            std::map<std::string, uint64_t> env_module_cache_{};
            std::shared_ptr<object_watching_state> params_state_ = std::make_shared<object_watching_state>();
            std::shared_ptr<object_watching_state> ldr_state_ = std::make_shared<object_watching_state>();
            std::set<std::string, std::less<>> modules_;
            bool verbose_;
            bool concise_;

            analysis_state(analysis_context& context, std::set<std::string, std::less<>> modules, const bool verbose, const bool concise)
                : context_(context),
                  win_emu_(*context.win_emu),
                  env_data_hook_(context.win_emu->emu()),
                  env_ptr_hook_(context.win_emu->emu()),
                  params_hook_(context.win_emu->emu()),
                  ldr_hook_(context.win_emu->emu()),
                  modules_(std::move(modules)),
                  verbose_(verbose),
                  concise_(concise)
            {
            }
        };

        emulator_object<RTL_USER_PROCESS_PARAMETERS64> get_process_params(windows_emulator& win_emu)
        {
            const auto peb = win_emu.process.peb64.read();
            return {win_emu.memory, peb.ProcessParameters};
        }

        uint64_t get_environment_ptr(windows_emulator& win_emu)
        {
            const auto process_params = get_process_params(win_emu);
            return process_params.read().Environment;
        }

        size_t get_environment_size(const memory_interface& emu, const uint64_t env)
        {
            std::array<uint8_t, 4> data{};
            std::array<uint8_t, 4> empty{};

            for (size_t i = 0; i < 0x100000; ++i)
            {
                if (!emu.try_read_memory(env + i, data.data(), data.size()))
                {
                    return i;
                }

                if (data == empty)
                {
                    return i + data.size();
                }
            }

            return 0;
        }

        emulator_hook* install_env_hook(const std::shared_ptr<analysis_state>& state)
        {
            const auto process_params = get_process_params(state->win_emu_);

            auto install_env_access_hook = [state] {
                const auto env_ptr = get_environment_ptr(state->win_emu_);
                const auto env_size = get_environment_size(state->win_emu_.memory, env_ptr);
                if (!env_size)
                {
                    state->env_data_hook_.remove();
                    return;
                }

                auto hook_handler = [state, env_ptr](cpu_interface& cpu, const uint64_t address, const void*, const size_t size) {
                    state->win_emu_.dispatch_on_cpu(cpu, [&] {
                        const auto rip = state->win_emu_.active_cpu().read_instruction_pointer();
                        const auto* mod = state->win_emu_.mod_manager.find_by_address(rip);
                        const auto is_main_access =
                            !mod || (mod == state->win_emu_.mod_manager.executable || state->modules_.contains(mod->name));

                        if (!is_main_access && !state->verbose_)
                        {
                            return;
                        }

                        if (state->concise_)
                        {
                            const auto count = ++state->env_module_cache_[mod ? mod->name : "<N/A>"];
                            if (count > 30 && count % 1000 != 0)
                            {
                                return;
                            }
                        }

                        state->context_.emit_observation<environment_access_event>([&](auto& event) {
                            event.main_access = is_main_access;
                            event.offset = address - env_ptr;
                            event.size = size;
                        });
                    });
                };

                state->env_data_hook_ = state->win_emu_.emu().hook_memory_read(env_ptr, env_size, std::move(hook_handler));
            };

            install_env_access_hook();

            auto& win_emu = state->win_emu_;
            return state->win_emu_.emu().hook_memory_write(
                process_params.value() + offsetof(RTL_USER_PROCESS_PARAMETERS64, Environment), 0x8,
                win_emu.dispatch_memory_access(
                    [&win_emu, install = std::move(install_env_access_hook)](cpu_interface&, const uint64_t address, const void*, size_t) {
                        const auto new_process_params = get_process_params(win_emu);

                        const auto target_address = new_process_params.value() + offsetof(RTL_USER_PROCESS_PARAMETERS64, Environment);

                        if (address == target_address)
                        {
                            install();
                        }
                    }));
        }

        void watch_system_objects(analysis_context& c, const std::set<std::string, std::less<>>& modules, const bool verbose,
                                  const bool concise)
        {
            auto& win_emu = *c.win_emu;
            win_emu.setup_process_if_necessary();

            auto emit_object_access = [&c](object_access_info info) {
                c.emit_observation<object_access_event>([&](auto& event) {
                    event.main_access = info.main_access;
                    event.type_name = std::move(info.type_name);
                    event.offset = info.offset;
                    event.size = info.size;
                    event.member_name = std::move(info.member_name);
                });
            };

            watch_object(win_emu, modules, *win_emu.current_thread().teb64, verbose, emit_object_access);
            watch_object(win_emu, modules, win_emu.process.peb64, verbose, emit_object_access);
            watch_object<KUSER_SHARED_DATA64>(win_emu, modules, kusd_mmio::address(), verbose, emit_object_access);

            auto state = std::make_shared<analysis_state>(c, modules, verbose, concise);

            state->params_hook_ =
                watch_object(win_emu, modules, win_emu.process.process_params64, verbose, emit_object_access, state->params_state_);
            state->ldr_hook_ = watch_object<PEB_LDR_DATA64>(win_emu, modules, win_emu.process.peb64.read().Ldr, verbose, emit_object_access,
                                                            state->ldr_state_);

            const auto update_env_hook = [state] {
                state->env_ptr_hook_ = install_env_hook(state); //
            };

            update_env_hook();

            win_emu.emu().hook_memory_write(
                win_emu.process.peb64.value() + offsetof(PEB64, ProcessParameters), 0x8,
                win_emu.dispatch_memory_access([state, emit_object_access, update_env = std::move(update_env_hook)](
                                                   cpu_interface&, const uint64_t, const void*, size_t) {
                    const auto new_ptr = state->win_emu_.process.peb64.read().ProcessParameters;
                    state->params_hook_ = watch_object<RTL_USER_PROCESS_PARAMETERS64>(
                        state->win_emu_, state->modules_, new_ptr, state->verbose_, emit_object_access, state->params_state_);
                    update_env();
                }));

            win_emu.emu().hook_memory_write(
                win_emu.process.peb64.value() + offsetof(PEB64, Ldr), 0x8,
                win_emu.dispatch_memory_access([state, emit_object_access](cpu_interface&, const uint64_t, const void*, size_t) {
                    const auto new_ptr = state->win_emu_.process.peb64.read().Ldr;
                    state->ldr_hook_ = watch_object<PEB_LDR_DATA64>(state->win_emu_, state->modules_, new_ptr, state->verbose_,
                                                                    emit_object_access, state->ldr_state_);
                }));
        }

        bool read_yes_no_answer()
        {
            while (true)
            {
                const auto chr = static_cast<char>(getchar());
                if (chr == 'y')
                {
                    return true;
                }

                if (chr == 'n')
                {
                    return false;
                }
            }
        }

        std::vector<instruction_summary_entry> build_instruction_summary(const analysis_context& c)
        {
            std::map<uint64_t, std::vector<uint32_t>> instruction_counts{};

            for (const auto& [instruction, count] : c.instructions)
            {
                instruction_counts[count].push_back(instruction);
            }

            std::vector<instruction_summary_entry> entries{};
            for (const auto& [count, instructions] : instruction_counts)
            {
                for (const auto& instruction : instructions)
                {
                    const auto handle = c.d.resolve_handle(c.win_emu->active_cpu());
                    const auto* mnemonic = cs_insn_name(handle, instruction);
                    entries.emplace_back(instruction_summary_entry{.mnemonic = mnemonic ? mnemonic : "<N/A>", .count = count});
                }
            }

            return entries;
        }

        void do_post_emulation_work(const analysis_context& c)
        {
            if (c.settings->instruction_summary)
            {
                c.emit_summary<instruction_summary_event>([&](auto& event) { event.entries = build_instruction_summary(c); });
            }

            if (c.settings->buffer_stdout)
            {
                c.emit_summary<buffered_stdout_event>([&](auto& event) { event.data = c.output; });
            }
        }

        void flush_reporters(const analysis_context& c)
        {
            for (auto* reporter : c.reporters)
            {
                reporter->flush();
            }
        }

#ifndef OS_EMSCRIPTEN
        // Runs the process until it exits or is interrupted. Ctrl+Alt+Shift+S in its window saves it to the directory
        // meanwhile, and it keeps running.
        void run_with_snapshot_hotkey(windows_emulator& win_emu, const std::filesystem::path& directory,
                                      const std::atomic_uint32_t& signals_received)
        {
            snapshot::controller snapshots{win_emu,
                                           {},
                                           directory,
                                           [&](const snapshot::snapshot_outcome& outcome) {
                                               if (outcome.error.empty())
                                               {
                                                   win_emu.log.force_print(color::green, "Saved the process to %s\n",
                                                                           outcome.path.string().c_str());
                                               }
                                               else
                                               {
                                                   win_emu.log.error("Saving the process failed: %s\n", outcome.error.c_str());
                                               }
                                           },
                                           true};
            win_emu.ui().set_snapshot_request_sink([&] { snapshots.request(); });
            const auto snapshot_sink_guard = utils::finally([&] { win_emu.ui().set_snapshot_request_sink({}); });

            // The interrupt handler only stops the emulator, which does not end a run between two saves, and it cannot take
            // the controller's locks: this thread stops the controller for it.
            std::mutex mutex{};
            std::condition_variable changed{};
            bool watching = true;
            std::thread watcher([&] {
                std::unique_lock lock(mutex);
                while (watching)
                {
                    changed.wait_for(lock, std::chrono::milliseconds(50));
                    if (signals_received > 0)
                    {
                        snapshots.stop();
                        return;
                    }
                }
            });
            const auto watcher_guard = utils::finally([&] {
                {
                    const std::scoped_lock lock(mutex);
                    watching = false;
                }
                changed.notify_all();
                watcher.join();
            });

            snapshots.run();
        }
#endif

        bool run_emulation(const analysis_context& c, const analysis_options& options)
        {
            auto& win_emu = *c.win_emu;

            std::atomic_uint32_t signals_received{0};
            utils::interupt_handler _{[&] {
                const auto value = signals_received++;
                if (value == 1)
                {
                    win_emu.log.log("Exit already requested. Press CTRL+C again to force kill!\n");
                }
                else if (value >= 2)
                {
                    _Exit(1);
                }

                win_emu.stop();
            }};

            std::optional<NTSTATUS> exit_status{};
#if defined(OS_EMSCRIPTEN) && !defined(SOGEN_EMSCRIPTEN_SUPPORT_NODEJS)
            const auto _1 = utils::finally([&] {
                debugger::handle_exit(win_emu, exit_status); //
            });
#endif

            auto emit_failure = [&](std::string message) {
                do_post_emulation_work(c);
                c.emit_summary<run_failed_event>([&](auto& event) {
                    event.rip = win_emu.active_cpu().read_instruction_pointer();
                    event.message = std::move(message);
                });
                flush_reporters(c);
                return false;
            };

            try
            {
                if (options.use_gdb)
                {
                    const auto address = network::address{options.gdb_host, options.gdb_port};
                    win_emu.log.force_print(color::pink, "Waiting for GDB connection on %s...\n", address.to_string().c_str());

                    const auto should_stop = [&] { return signals_received > 0; };

                    win_gdb_stub_handler handler{win_emu, should_stop, parse_gdb_target_architecture(options.gdb_architecture)};
                    gdb_stub::run_gdb_stub(address, handler);
                }
                else if (!options.minidump_path.empty())
                {
                    // For minidumps, don't start execution automatically; just report ready state
                    win_emu.log.print(color::green, "Minidump loaded successfully. Process state ready for analysis.\n");
                    c.emit_summary<run_finished_event>([&](auto& event) {
                        event.success = true;
                        event.exit_status = std::nullopt;
                    });
                    flush_reporters(c);
                    return true;
                }
                else
                {
#if defined(OS_EMSCRIPTEN) && !defined(SOGEN_EMSCRIPTEN_SUPPORT_NODEJS)
                    if (options.pause_before_start)
                    {
                        debugger::enter_breakpoint(win_emu, win_emu.mod_manager.executable->entry_point);
                    }
#endif
#ifdef OS_EMSCRIPTEN
                    win_emu.start();
#else
                    run_with_snapshot_hotkey(win_emu, options.snapshot_directory, signals_received);
#endif
                }

                if (signals_received > 0)
                {
                    options.use_gdb = false;

                    win_emu.log.log("Do you want to create a snapshot? (y/n)\n");
                    const auto write_snapshot = read_yes_no_answer();

                    if (write_snapshot)
                    {
                        snapshot::write_emulator_snapshot(win_emu);
                    }
                }
            }
            catch (const gdb_stub::binding_error& e)
            {
                win_emu.log.error("Cannot bind to address %s\n", e.what());
                options.use_gdb = false;
                return emit_failure("Cannot bind to address "s + e.what());
            }
            catch (const std::exception& e)
            {
                return emit_failure(e.what());
            }
            catch (...)
            {
                return emit_failure("Unknown exception");
            }

            exit_status = win_emu.process.exit_status;
            if (!exit_status.has_value())
            {
                return emit_failure("Emulation terminated without status");
            }

            const auto success = *exit_status == STATUS_SUCCESS;
            do_post_emulation_work(c);
            win_emu.log.disable_output(false);
            c.emit_summary<run_finished_event>([&](auto& event) {
                event.success = success;
                event.exit_status = static_cast<uint32_t>(*exit_status);
            });
            flush_reporters(c);
            return success;
        }

        std::vector<std::u16string> parse_arguments(const std::span<const std::string_view> args)
        {
            std::vector<std::u16string> wide_args{};
            wide_args.reserve(args.size() - 1);

            for (size_t i = 1; i < args.size(); ++i)
            {
                const auto& arg = args[i];
                wide_args.emplace_back(arg.begin(), arg.end());
            }

            return wide_args;
        }

        backend_type backend_from_environment_for(const PEMachineType machine)
        {
            return get_machine_type(machine) == machine_type::arm64 ? get_arm64_emulator_backend_from_environment()
                                                                    : get_x86_64_emulator_backend_from_environment();
        }

        // Under HVF, precision turns every guest instruction into a VM exit, so it defaults off there. Umi also
        // leaves translated code before every instruction, but the analyzer keeps precision for instruction-level
        // callbacks. Multi-vCPU runs default it off because precision requires one vCPU. Reproducible runs keep it on
        // every backend because their clock advances with the executed instruction count. Without --backend the
        // backend comes from the environment, and which environment answers depends on the guest machine, so a run
        // whose machine is not known yet keeps precision.
        bool uses_instruction_precision(const analysis_options& options, const std::optional<PEMachineType> machine)
        {
            if (options.instruction_precision)
            {
                return *options.instruction_precision;
            }

            if (options.reproducible || !machine)
            {
                return true;
            }

            if (options.vcpu_count > 1)
            {
                return false;
            }

            const auto backend = options.backend ? *options.backend : backend_from_environment_for(*machine);

            return backend != backend_type::hvf;
        }

#ifdef __APPLE__
        // KUSER_SHARED_DATA lies inside the __PAGEZERO segment of every 64-bit macOS process, so it cannot be mapped as plain
        // memory and every read has to be emulated, as in the sandbox.
        constexpr bool kusd_needs_intercept = true;
#else
        constexpr bool kusd_needs_intercept = false;
#endif

        emulator_settings create_emulator_settings(const analysis_options& options,
                                                   const std::optional<PEMachineType> machine = std::nullopt)
        {
            auto backend = options.backend;
            if (!backend && machine)
            {
                backend = backend_from_environment_for(*machine);
            }
            const auto precision = uses_instruction_precision(options, machine);
            // Umi precision uses native timing: its Windows KUSD is the host's page, and on Linux trapping the page
            // would require unsupported MMIO.
            const auto native_umi_precision = precision && backend == backend_type::umi;
            // Elsewhere the emulator keeps the page plain where its interrupt thread can keep the time current.
            std::optional<bool> kusd_interception{};
            if (native_umi_precision)
            {
                kusd_interception = false;
            }
            else if (kusd_needs_intercept || backend == backend_type::seccomp)
            {
                kusd_interception = true;
            }
            return {
                .use_relative_time = options.reproducible,
                .use_instruction_precision = precision,
                .intercept_rdtsc = (options.native_timing || backend == backend_type::umi) ? std::optional{false} : std::nullopt,
                .intercept_kusd = kusd_interception,
                .keep_guest_time_across_snapshots = options.keep_guest_time,
                .emulation_root = options.emulation_root,
                .registry_directory = options.registry_path,
                .root_mode = options.root_mode,
                .mounts = options.mounts,
                .network = options.network,
                .steam_app_tickets = options.steam_app_tickets,
                .spoof_gpu_features = options.spoof_gpu_features,
                .elevated = options.elevated,
                .allow_child_processes = options.enable_children,
            };
        }

        hook_interface::memory_execution_hook_mode parse_memory_execution_hook_mode(const std::string_view mode)
        {
            if (mode == "auto")
            {
                return hook_interface::memory_execution_hook_mode::automatic;
            }

            if (mode == "int3")
            {
                return hook_interface::memory_execution_hook_mode::int3;
            }

            throw std::runtime_error("WHP memory execution hook mode must be auto or int3");
        }

        std::unique_ptr<guest_machine> create_configured_backend(const analysis_options& options,
                                                                 const PEMachineType machine = PEMachineType::AMD64)
        {
            auto emu = create_emulator_for_machine(get_machine_type(machine), options.backend, options.vcpu_count);
            emu->set_memory_execution_hook_mode(parse_memory_execution_hook_mode(options.whp_execution_hook_mode));
            return emu;
        }

        application_settings create_application_settings(const analysis_options& options, const std::span<const std::string_view> args)
        {
            if (args.empty())
            {
                throw std::runtime_error("No args provided");
            }

            application_settings app_settings{
                .application = std::u8string(args[0].begin(), args[0].end()),
                .arguments = parse_arguments(args),
                .environment = options.environment,
            };
#ifndef OS_EMSCRIPTEN
            if (options.managed_process)
            {
                const auto& request = options.managed_process->request();
                app_settings.argument0 = u8_to_u16(request.argument0);
                app_settings.process_id = request.process_id;
                app_settings.thread_id = request.thread_id;
            }
#endif
            if (!options.working_directory.empty())
            {
                app_settings.working_directory = windows_path(options.working_directory);
            }

            return app_settings;
        }

#ifndef OS_EMSCRIPTEN
        PEMachineType get_target_machine(const analysis_options& options, const std::span<const std::string_view> args)
        {
            if (!options.minidump_path.empty())
            {
                return minidump_loader::get_minidump_machine(options.minidump_path);
            }

            if (!options.dump.empty())
            {
                return snapshot::get_snapshot_machine(options.dump);
            }

            if (args.empty())
            {
                return PEMachineType::AMD64;
            }

            return get_application_machine(create_emulator_settings(options), create_application_settings(options, args));
        }
#endif

        std::unique_ptr<windows_emulator> create_empty_emulator(const analysis_options& options, emulator_interfaces interfaces = {},
                                                                const PEMachineType machine = PEMachineType::AMD64)
        {
            const auto settings = create_emulator_settings(options, machine);
            return std::make_unique<windows_emulator>(create_configured_backend(options, machine), settings, emulator_callbacks{},
                                                      std::move(interfaces));
        }

        std::unique_ptr<windows_emulator> create_application_emulator(const analysis_options& options,
                                                                      const std::span<const std::string_view> args,
                                                                      emulator_interfaces interfaces = {})
        {
            auto app_settings = create_application_settings(options, args);
            const auto machine = get_application_machine(create_emulator_settings(options), app_settings);
            const auto settings = create_emulator_settings(options, machine);
            return std::make_unique<windows_emulator>(create_configured_backend(options, machine), std::move(app_settings), settings,
                                                      emulator_callbacks{}, std::move(interfaces));
        }

        void apply_registry_files(windows_emulator& win_emu, const analysis_options& options)
        {
            for (const auto& file : options.registry_files)
            {
                import_registry_file(win_emu.registry, file);
            }
        }

        void apply_code_page_options(windows_emulator& win_emu, const analysis_options& options)
        {
            if (!options.dump.empty() || !options.minidump_path.empty())
            {
                return;
            }
#ifndef OS_EMSCRIPTEN
            if (options.managed_process)
            {
                return;
            }
#endif
            configure_process_code_pages(win_emu.registry, options.ansi_code_page, options.oem_code_page);
        }

        std::unique_ptr<windows_emulator> setup_emulator(const analysis_options& options, const std::span<const std::string_view> args,
                                                         emulator_interfaces interfaces)
        {
            if (!options.dump.empty())
            {
                // load snapshot
                auto win_emu = create_empty_emulator(options, std::move(interfaces), snapshot::get_snapshot_machine(options.dump));
                snapshot::load_emulator_snapshot(*win_emu, options.dump);
                return win_emu;
            }
            if (!options.minidump_path.empty())
            {
                // load minidump
                auto win_emu =
                    create_empty_emulator(options, std::move(interfaces), minidump_loader::get_minidump_machine(options.minidump_path));
                minidump_loader::load_minidump_into_emulator(*win_emu, options.minidump_path);
                return win_emu;
            }

            // default: load application
            return create_application_emulator(options, args, std::move(interfaces));
        }

        const char* get_module_memory_region_name(const mapped_module& mod, const uint64_t address)
        {
            if (!mod.contains(address))
            {
                return "outside???";
            }

            uint64_t first_section = mod.image_base + mod.size_of_image;

            for (const auto& section : mod.sections)
            {
                first_section = std::min(first_section, section.region.start);

                if (is_within_start_and_length(address, section.region.start, section.region.length))
                {
                    return section.name.c_str();
                }
            }

            if (address < first_section)
            {
                return "header";
            }

            return "?";
        }

        bool run(const analysis_options& options, const std::span<const std::string_view> args)
        {
            analysis_context context{
                .settings = &options,
                .auto_break_before_call = options.break_call,
            };

#ifndef OS_EMSCRIPTEN
            std::atomic<uint64_t> child_counter{};
#endif
            std::unique_ptr<process_manager> manager{};

#ifndef OS_EMSCRIPTEN
            const auto is_x86_64_target = get_target_machine(options, args) != PEMachineType::ARM64;
            const auto use_sandbox =
                is_x86_64_target && options.backend.value_or(get_x86_64_emulator_backend_from_environment()) == backend_type::whp;
            if (options.trace_children && !use_sandbox)
            {
                throw std::runtime_error("--trace-children requires an x86 or x64 target with the WHP backend");
            }
            const auto sandboxed_children = use_sandbox && !options.trace_children;
            manager = std::make_unique<subprocess_process_manager>(
                get_managed_process_executable(sandboxed_children),
                [&, sandboxed_children](const auto port, const auto& token) {
                    return sandboxed_children ? create_sandbox_arguments(options, port, token)
                                              : create_analyzer_arguments(options, port, token, ++child_counter);
                },
                create_subprocess_launcher(),
                options.managed_process ? options.managed_process->request().session : process_session_endpoint{});
#endif
            // Declared before the emulator, so the guest's windows are gone while this process waits for its children. Any
            // other way out leaves the children to the process manager's destructor.
            bool guest_exited = false;
            const auto children_guard = utils::finally([&] {
                if (manager && guest_exited)
                {
                    manager->wait_for_processes();
                }
            });
            std::unique_ptr<registry_state_file> registry_state{};
            if (!options.registry_state.empty())
            {
                if (!options.dump.empty() || !options.minidump_path.empty())
                {
                    throw std::runtime_error("Registry state cannot be combined with a snapshot or minidump");
                }
#ifndef OS_EMSCRIPTEN
                if (options.managed_process)
                {
                    throw std::runtime_error("Registry state belongs to the primary analyzer process");
                }
#endif
                registry_state = std::make_unique<registry_state_file>(options.registry_state);
            }
            const auto concise_logging = options.concise_logging;
            const auto win_emu = setup_emulator(options, args, emulator_interfaces{.processes = manager.get()});
            if (options.network == network::network_mode::live)
            {
                win_emu->log.warn("Network mode is live: the guest can use the host network\n");
            }
            if (registry_state)
            {
                registry_state->load(win_emu->registry);
            }
            apply_registry_files(*win_emu, options);
            apply_code_page_options(*win_emu, options);
#ifndef OS_EMSCRIPTEN
            std::unique_ptr<emulator_process_target> managed_target{};
            if (options.managed_process)
            {
                managed_target = start_managed_process(*win_emu, *options.managed_process);
            }
            const auto managed_process_guard = utils::finally([&] {
                if (options.managed_process)
                {
                    options.managed_process->disconnect();
                }
            });
#endif
            context.win_emu = win_emu.get();
            context.has_report_output = !options.report_path.empty();

            std::vector<std::unique_ptr<analysis_reporter>> reporters{};
            reporters.emplace_back(create_console_reporter(win_emu->log, console_reporter_settings{
                                                                             .silent = options.silent,
                                                                             .buffer_stdout = options.buffer_stdout,
                                                                             .prepend_call_count = options.prepend_call_count,
                                                                         }));

            if (!options.report_path.empty())
            {
                if (options.report_format != "jsonl")
                {
                    throw std::runtime_error("Unsupported report format: " + options.report_format);
                }

                reporters.emplace_back(create_jsonl_reporter(options.report_path));
            }

            if (!options.stdout_path.empty())
            {
                reporters.emplace_back(create_stdout_file_reporter(options.stdout_path));
            }

            context.reporters.reserve(reporters.size());
            for (const auto& reporter : reporters)
            {
                context.reporters.push_back(reporter.get());
            }

            win_emu->log.disable_output(concise_logging);

            std::vector<std::string> application_args{};
            if (!args.empty())
            {
                application_args.reserve(args.size() - 1);
                for (size_t i = 1; i < args.size(); ++i)
                {
                    application_args.emplace_back(args[i]);
                }
            }

            const auto* run_mode = "application";
            if (!options.minidump_path.empty())
            {
                run_mode = "minidump";
            }
            else if (!options.dump.empty())
            {
                run_mode = "snapshot";
            }

            context.emit_summary<run_started_event>([&](auto& event) {
                event.backend_name = win_emu->emu().get_name();
                event.mode = run_mode;
                event.application = args.empty() ? std::string{} : std::string(args[0]);
                event.arguments = std::move(application_args);
            });

            std::optional<tenet_tracer> tenet_tracer{};
            if (options.tenet_trace)
            {
                win_emu->log.log("Tenet Tracer enabled. Output: tenet_trace.log\n");
                tenet_tracer.emplace(*win_emu, "tenet_trace.log");
            }

            register_analysis_callbacks(context);
            watch_system_objects(context, options.modules, options.verbose_logging, options.concise_logging);

#if SOGEN_ENABLE_SYMBOLS
            std::optional<symbol_loader> symbols{};
            if (options.symbols.enabled())
            {
                auto symbol_options = options.symbols;
                symbol_options.verbose_logging = options.verbose_logging;
                symbol_options.interesting_modules = options.modules;
                symbols.emplace(*win_emu, std::move(symbol_options),
                                [&context](const symbol_event& event) { context.emit_event(analysis_event{event}); });
                context.symbols = &*symbols;
            }
#endif

            const auto& exe = *win_emu->mod_manager.executable;
            const auto is_whp = win_emu->emu().get_name() == "Windows Hypervisor Platform";
            const auto runs_sse4_and_avx = is_whp || win_emu->emu().get_name().starts_with("FEX");

            if (auto* x64 = dynamic_cast<x86_64_emulator*>(&win_emu->emu()))
            {
                x64->hook_instruction(x86_hookable_instructions::cpuid, [&](cpu_interface& cpu, uint64_t) {
                    return win_emu->dispatch_on_cpu(cpu, [&] {
                        auto& emu = win_emu->active_x64_cpu();

                        const auto rip = emu.read_instruction_pointer();
                        const auto leaf = emu.reg<uint32_t>(x86_register::eax);
                        const auto mod = get_module_if_interesting(win_emu->mod_manager, options.modules, rip);

                        if (mod.has_value() && (!concise_logging || context.cpuid_cache.insert({rip, leaf}).second))
                        {
                            context.emit_observation<cpuid_event>([&](auto& event) { event.leaf = leaf; });
                        }

                        if (leaf == 1 && !runs_sse4_and_avx)
                        {
                            // NOTE: We hard-code these values to disable SSE4.x and AVX
                            //       See: https://github.com/momo5502/sogen/issues/560
                            emu.reg<uint32_t>(x86_register::eax, 0x000906EA);
                            emu.reg<uint32_t>(x86_register::ebx, 0x00100800);
                            emu.reg<uint32_t>(x86_register::ecx, 0xEFE2F38F);
                            emu.reg<uint32_t>(x86_register::edx, 0xBFEBFBFF);

                            return instruction_hook_continuation::skip_instruction;
                        }

                        if (leaf == 0x40000000 && !is_whp)
                        {
                            // Microsoft Hv vendor string
                            emu.reg<uint32_t>(x86_register::eax, 0x40000003);
                            emu.reg<uint32_t>(x86_register::ebx, 0x7263694d);
                            emu.reg<uint32_t>(x86_register::ecx, 0x666f736f);
                            emu.reg<uint32_t>(x86_register::edx, 0x76482074);

                            return instruction_hook_continuation::skip_instruction;
                        }

                        if (leaf == 0x40000003 && !is_whp)
                        {
                            emu.reg<uint32_t>(x86_register::eax, 0x00000000);
                            emu.reg<uint32_t>(x86_register::ebx, 0x00000001);
                            emu.reg<uint32_t>(x86_register::ecx, 0x00000000);
                            emu.reg<uint32_t>(x86_register::edx, 0x00000000);

                            return instruction_hook_continuation::skip_instruction;
                        }

                        return instruction_hook_continuation::run_instruction;
                    });
                });
            }

            if (options.log_foreign_module_access)
            {
                auto module_cache = std::make_shared<std::map<std::string, uint64_t>>();
                win_emu->emu().hook_memory_read(0, std::numeric_limits<uint64_t>::max(),
                                                [&, module_cache](cpu_interface& cpu, const uint64_t address, const void*, size_t size) {
                                                    win_emu->dispatch_on_cpu(cpu, [&] {
                                                        const auto rip = win_emu->active_cpu().read_instruction_pointer();
                                                        const auto accessor =
                                                            get_module_if_interesting(win_emu->mod_manager, options.modules, rip);

                                                        if (!accessor.has_value())
                                                        {
                                                            return;
                                                        }

                                                        const auto* mod = win_emu->mod_manager.find_by_address(address);
                                                        if (!mod || mod == *accessor)
                                                        {
                                                            return;
                                                        }

                                                        if (concise_logging)
                                                        {
                                                            const auto count = ++(*module_cache)[mod->name];
                                                            if (count > 30 && count % 100000 != 0)
                                                            {
                                                                return;
                                                            }
                                                        }

                                                        const auto* region_name = get_module_memory_region_name(*mod, address);
                                                        context.emit_observation<foreign_module_read_event>([&](auto& event) {
                                                            event.address = address;
                                                            event.size = size;
                                                            event.module_name = mod->name;
                                                            event.region_name = region_name;
                                                        });
                                                    });
                                                });
            }

            if (options.log_executable_access)
            {
                for (const auto& section : exe.sections)
                {
                    if ((section.region.permissions & memory_permission::exec) != memory_permission::exec)
                    {
                        continue;
                    }

                    const auto read_count = std::make_shared<uint64_t>(0);
                    const auto write_count = std::make_shared<uint64_t>(0);

                    auto read_handler = [&, section, concise_logging, read_count](cpu_interface&, const uint64_t address, const void*,
                                                                                  size_t size) {
                        const auto rip = win_emu->active_cpu().read_instruction_pointer();
                        const auto accessor = get_module_if_interesting(win_emu->mod_manager, options.modules, rip);

                        if (!accessor.has_value())
                        {
                            return;
                        }

                        if (concise_logging)
                        {
                            const auto count = ++*read_count;
                            if (count > 20 && count % 100000 != 0)
                            {
                                return;
                            }
                        }

                        context.emit_observation<executable_read_event>([&](auto& event) {
                            event.address = address;
                            event.size = size;
                            event.section_name = section.name;
                        });
                    };

                    auto write_handler = [&, section, concise_logging, write_count](cpu_interface&, const uint64_t address,
                                                                                    const void* value, size_t size) {
                        if (concise_logging)
                        {
                            const auto count = ++*write_count;
                            if (count > 30 && count % 100000 != 0)
                            {
                                return;
                            }
                        }

                        uint64_t int_value{};
                        memcpy(&int_value, value, std::min(size, sizeof(int_value)));
                        context.emit_observation<executable_write_event>([&](auto& event) {
                            event.address = address;
                            event.size = size;
                            event.value = int_value;
                            event.section_name = section.name;
                        });
                    };

                    win_emu->emu().hook_memory_read(section.region.start, section.region.length,
                                                    win_emu->dispatch_memory_access(std::move(read_handler)));
                    win_emu->emu().hook_memory_write(section.region.start, section.region.length,
                                                     win_emu->dispatch_memory_access(std::move(write_handler)));
                }
            }

            const auto success = run_emulation(context, options);
            if (registry_state && win_emu->process.exit_status.has_value())
            {
                registry_state->save(win_emu->registry);
            }
#ifndef OS_EMSCRIPTEN
            if (options.managed_process && win_emu->process.exit_status)
            {
                const auto exit_status = static_cast<uint64_t>(static_cast<uint32_t>(*win_emu->process.exit_status));
                if (!options.managed_process->notify_exit(exit_status, win_emu->process.get_accumulated_cycles()))
                {
                    throw std::runtime_error("Reporting managed process exit failed");
                }
            }
#endif
            guest_exited = win_emu->process.exit_status.has_value();
            return success;
        }

        int run_main(int argc, char** argv)
        {
#ifndef _WIN32
            signal(SIGPIPE, SIG_IGN);
#endif

            CLI::App app{"Sogen Windows Analyzer"};

            // On Windows this resolves the UTF-8 arguments from the wide command line; elsewhere it is a no-op.
            argv = app.ensure_utf8(argv);

            // Stop parsing at the first positional (the application to analyze) and forward everything after it
            // verbatim to the emulated program.
            app.prefix_command();
            app.footer("Examples:\n"
                       "  analyzer -v -e path/to/root myapp.exe\n"
                       "  analyzer --report run.jsonl test-sample.exe\n"
                       "  analyzer -e path/to/root -p c:/analysis-sample.exe /path/to/sample.exe c:/analysis-sample.exe");

            analysis_options options{};

            auto* const debug_option = app.add_flag("-d,--debug", options.use_gdb, "Enable GDB debugging mode");
            app.add_option("--bind", options.gdb_host, "IP or hostname to bind to in GDB mode")->capture_default_str()->needs(debug_option);
            app.add_option("--port", options.gdb_port, "Port to listen to in GDB mode")->capture_default_str()->needs(debug_option);
            app.add_option("--gdb-arch", options.gdb_architecture, "GDB target architecture: auto, 64bits or 32bits")
                ->capture_default_str()
                ->check(CLI::IsMember({"auto", "64bits", "32bits"}))
                ->needs(debug_option);
            app.add_option("--break-call", options.break_call, "In GDB mode, stop before the specified traced function/syscall call")
                ->needs(debug_option);

            app.add_flag("-s,--silent", options.silent, "Silent mode");
            app.add_flag("-v,--verbose", options.verbose_logging, "Verbose logging");
            app.add_flag("-b,--buffer", options.buffer_stdout, "Buffer stdout");
            app.add_flag("-f,--foreign", options.log_foreign_module_access, "Log read access to foreign modules");
            app.add_flag("-c,--concise", options.concise_logging, "Concise logging");
            app.add_flag_callback(
                "--very-concise",
                [&] {
                    options.concise_logging = true;
                    options.skip_syscalls = true;
                    options.skip_generic_activity = true;
                },
                "Very concise logging");
            app.add_flag("-x,--exec", options.log_executable_access, "Log r/w access to executable memory");
            app.add_flag("-t,--tenet-trace", options.tenet_trace, "Enable Tenet tracer");
            app.add_flag("--first-exec", options.log_first_section_execution, "Print first executions of sections");
            app.add_flag("--inst-summary", options.instruction_summary, "Print a summary of executed instructions of the analyzed modules");
            app.add_flag("--watch-rdtsc", options.watch_rdtsc,
                         "Report RDTSC and RDTSCP in the analyzed modules; each one then exits to the analyzer");
            app.add_flag("--skip-syscalls", options.skip_syscalls, "Skip the logging of regular syscalls");
            app.add_flag("--skip-modules", options.skip_modules, "Skip the logging of module loads and unloads");
            auto* const reproducible_option =
                app.add_flag("--reproducible", options.reproducible, "Stub clocks and other mechanisms to make executions reproducible");
            app.add_flag("--native-timing", options.native_timing,
                         "Let the guest read the host timestamp counter without trapping (faster, timing is no longer exact)")
                ->excludes(reproducible_option);
            app.add_flag("--keep-guest-time", options.keep_guest_time,
                         "Keep the guest's time across snapshots: its clocks stand still while the process is saved or loaded "
                         "and continue from the save, as a game that times out without its server needs");
            app.add_flag("--steam-app-tickets", options.steam_app_tickets,
                         "Let the guest obtain encrypted app tickets from Steam. They authenticate your Steam account to the game's "
                         "publisher, as DRM such as Denuvo needs. Requires --network live");
            app.add_flag("--spoof-gpu-features", options.spoof_gpu_features,
                         "Report Vulkan features DXVK requires even if the GPU lacks them (e.g. Mali)");
            app.add_flag("--elevated", options.elevated, "Run the process with an elevated administrator token");
            app.add_flag("--enable-children", options.enable_children,
                         "Let the process start child processes; without it creating one fails with STATUS_CHILD_PROCESS_BLOCKED, as "
                         "under Windows' child process policy");
            app.add_flag("--inst-precision,!--no-inst-precision", options.instruction_precision,
                         "Enable or disable per-instruction precision (default: on, off on HVF or with multiple vCPUs unless "
                         "--reproducible)");
            app.add_flag("--call-count", options.prepend_call_count, "Prefix function and syscall lines with a traced-call count");
#ifndef OS_EMSCRIPTEN
            app.add_flag("--trace-children", options.trace_children, "Run managed child processes in the analyzer with tracing enabled");
#endif
#if defined(OS_EMSCRIPTEN) && !defined(SOGEN_EMSCRIPTEN_SUPPORT_NODEJS)
            app.add_flag("--break-start", options.pause_before_start, "Pause before executing the first instruction");
#endif

            app.add_option("-e,--emulation", options.emulation_root, "Set emulation root path");
            app.add_option("--working-directory", options.working_directory, "Set the working directory for the analyzed application");
            app.add_option("--managed-process-port", options.managed_process_port)->group("");
            app.add_option("--managed-process-token", options.managed_process_token)->group("");
            auto* const snapshot_option = app.add_option("-a,--snapshot", options.dump, "Load snapshot dump from path");
#ifndef OS_EMSCRIPTEN
            app.add_option("--snapshot-dir", options.snapshot_directory, "Where Ctrl+Alt+Shift+S saves the process, which keeps running")
                ->capture_default_str();
#endif
            auto* const minidump_option = app.add_option("--minidump", options.minidump_path, "Load minidump from path");
            app.add_option("--report", options.report_path, "Write machine-readable analysis events to a file");
            app.add_option("--report-format", options.report_format, "Report format (supported: jsonl)")->capture_default_str();
            app.add_option("--stdout", options.stdout_path, "Write guest console output to a file");
            app.add_option("--whp-exec-hook", options.whp_execution_hook_mode, "WHP memory execution hook mode")
                ->capture_default_str()
                ->check(CLI::IsMember({"auto", "int3"}));

#if SOGEN_ENABLE_SYMBOLS
            std::string symbol_use_value{"callers"};
            app.add_option("--symbol-use", symbol_use_value, "Use loaded symbols for trace, callers, or all")
                ->expected(0, 1)
                ->default_val("callers")
                ->check(CLI::IsMember({"trace", "callers", "all"}));

            std::vector<std::string> symbol_sources{};
            app.add_option("--symbol-source", symbol_sources, "Add a symbol source: [MODULE=]pdb, [MODULE=]pdb:PATH, or [MODULE=]map:PATH")
                ->expected(1, -1)
                ->allow_extra_args(false);

            std::vector<std::string> symbol_servers{};
            app.add_option("--symbol-server", symbol_servers, "Add a symbol server searched before Microsoft's public server")
                ->expected(1, -1)
                ->allow_extra_args(false);

            std::string symbol_cache{};
            app.add_option("--symbol-cache", symbol_cache, "Set Sogen's download cache for PDB symbol files");
#endif

            app.add_option("-r,--registry", options.registry_path, "Set registry path");
#ifndef OS_EMSCRIPTEN
            app.add_option("--registry-state", options.registry_state, "Load registry overlay state and save it after the guest exits");
#endif
            app.add_option("--reg-file", options.registry_files, "Import registry values from a .reg file")
                ->type_name("FILE")
                ->expected(1)
                ->allow_extra_args(false);
            app.add_option("--ansi-code-page", options.ansi_code_page, "Override guest ANSI code page (default: guest registry ACP)")
                ->check(CLI::Range(4, 65535))
                ->excludes(snapshot_option)
                ->excludes(minidump_option);
            app.add_option("--oem-code-page", options.oem_code_page, "Override guest OEM code page (default: guest registry OEMCP)")
                ->check(CLI::Range(4, 65535))
                ->excludes(snapshot_option)
                ->excludes(minidump_option);

            app.add_option("--vcpus", options.vcpu_count, "Number of virtual CPUs (requires a backend with multi-vCPU support)")
                ->capture_default_str();

            std::string network_name{network::to_string(network::network_mode::offline)};
            app.add_option("--network", network_name, "Guest network access: offline (no host network) or live")
                ->capture_default_str()
                ->check(CLI::IsMember({"offline", "live"}));

            std::string backend_name{};
            app.add_option("--backend", backend_name,
                           "Select CPU backend: unicorn, icicle, whp, kvm, fex, hvf, seccomp or umi (overrides env)")
                ->check(CLI::IsMember({"unicorn", "icicle", "whp", "kvm", "fex", "hvf", "seccomp", "umi"}));

            std::vector<std::string> tracked_modules{};
            app.add_option("-m,--module", tracked_modules, "Specify module(s) to track")->allow_extra_args(false);

            std::vector<std::string> ignored_functions{};
            app.add_option("-i,--ignore", ignored_functions, "Comma-separated list of functions to ignore")->allow_extra_args(false);

            std::vector<std::pair<std::string, std::string>> path_mappings{};
            app.add_option("-p,--path", path_mappings, "Map a Windows path to a host path, same as --mount DST:SRC")
                ->type_name("SRC DST")
                ->allow_extra_args(false);

            std::vector<std::string> mounts{};
            app.add_option("--mount", mounts, "Mount a host path into the guest file system (MODE is ro or rw)")
                ->type_name("HOST:GUEST[:MODE]")
                ->allow_extra_args(false);

            std::string root_mode{to_string(default_root_mode)};
            app.add_option("--root-mode", root_mode, "Access mode of the emulation root drives")
                ->capture_default_str()
                ->check(CLI::IsMember({"ro", "rw"}));

            std::vector<std::pair<std::string, std::string>> environment{};
            app.add_option("--env", environment, "Set an environment variable")->type_name("NAME VALUE")->allow_extra_args(false);

            CLI11_PARSE(app, argc, argv);

            if (argc <= 1)
            {
                puts(app.help().c_str());
                return 1;
            }

#ifndef OS_EMSCRIPTEN
            std::optional<managed_process_connection> managed_process{};
#endif
            try
            {
                if (options.use_gdb && options.vcpu_count > 1)
                {
                    throw std::runtime_error("GDB debugging requires --vcpus 1");
                }

                if (options.tenet_trace && options.vcpu_count > 1)
                {
                    throw std::runtime_error("--tenet-trace requires --vcpus 1");
                }

                options.network = network::parse_network_mode(network_name);
                if (options.steam_app_tickets && options.network != network::network_mode::live)
                {
                    throw std::runtime_error("--steam-app-tickets requires --network live");
                }

                if (!backend_name.empty())
                {
                    options.backend = get_backend_names().at(backend_name);
                }

#if SOGEN_ENABLE_SYMBOLS
                if (symbol_use_value == "trace")
                {
                    options.symbols.use_mode = symbol_use_mode::trace;
                }
                else if (symbol_use_value == "all")
                {
                    options.symbols.use_mode = symbol_use_mode::all;
                }

                for (const auto& source : symbol_sources)
                {
                    if (source == "pdb")
                    {
                        options.symbols.pdb.auto_lookup = true;
                    }
                    else if (source.ends_with("=pdb") && source.size() > 4)
                    {
                        options.symbols.pdb.inputs.emplace_back(pdb_symbol_input{.module = source.substr(0, source.size() - 4)});
                    }
                    else if (source.starts_with("pdb:") && source.size() > 4)
                    {
                        options.symbols.pdb.inputs.emplace_back(pdb_symbol_input{.path = source.substr(4)});
                    }
                    else if (const auto pdb_separator = source.find("=pdb:");
                             pdb_separator != std::string::npos && pdb_separator > 0 && pdb_separator + 5 < source.size())
                    {
                        options.symbols.pdb.inputs.emplace_back(
                            pdb_symbol_input{.module = source.substr(0, pdb_separator), .path = source.substr(pdb_separator + 5)});
                    }
                    else if (source.starts_with("map:") && source.size() > 4)
                    {
                        options.symbols.maps.emplace_back(map_symbol_input{.path = source.substr(4)});
                    }
                    else if (const auto separator = source.find("=map:");
                             separator != std::string::npos && separator > 0 && separator + 5 < source.size())
                    {
                        options.symbols.maps.emplace_back(
                            map_symbol_input{.module = source.substr(0, separator), .path = source.substr(separator + 5)});
                    }
                    else
                    {
                        throw std::runtime_error("Invalid --symbol-source: expected [MODULE=]pdb, [MODULE=]pdb:PATH, or [MODULE=]map:PATH");
                    }
                }

                for (auto& symbol_server : symbol_servers)
                {
                    options.symbols.pdb.symbol_servers.emplace_back(std::move(symbol_server));
                }

                if (!symbol_cache.empty())
                {
                    options.symbols.pdb.symbol_cache = std::filesystem::path(symbol_cache);
                }
#endif

                for (auto& module_name : tracked_modules)
                {
                    options.modules.insert(std::move(module_name));
                }

                for (const auto& functions : ignored_functions)
                {
                    split_and_insert(options.ignored_functions, functions);
                }

                options.root_mode = parse_filesystem_mode(root_mode).value();

                for (const auto& [source, target] : path_mappings)
                {
                    options.mounts.push_back(mount_spec{
                        .host_path = std::filesystem::absolute(target),
                        .guest_path = windows_path(source),
                    });
                }

                for (const auto& mount : mounts)
                {
                    auto spec = parse_mount_spec(mount);
                    spec.host_path = std::filesystem::absolute(spec.host_path);
                    options.mounts.push_back(std::move(spec));
                }

                for (const auto& [name, value] : environment)
                {
                    options.environment[std::u16string(name.begin(), name.end())] = std::u16string(value.begin(), value.end());
                }

                auto application = app.remaining();
#ifndef OS_EMSCRIPTEN
                if (options.managed_process_port != 0)
                {
                    if (options.managed_process_token.empty())
                    {
                        throw std::runtime_error("A managed process token is required");
                    }

                    managed_process.emplace(connect_managed_process(options.managed_process_port, options.managed_process_token));
                    options.managed_process = &*managed_process;
                    const auto& request = managed_process->request();

                    application.clear();
                    application.push_back(request.application);
                    for (const auto& argument : request.arguments)
                    {
                        application.push_back(argument);
                    }

                    options.working_directory = std::filesystem::path(u8_to_u16(request.working_directory));
                    options.environment.clear();
                    for (const auto& [name, value] : request.environment)
                    {
                        options.environment.insert_or_assign(u8_to_u16(name), u8_to_u16(value));
                    }
                }
#endif
                const std::vector<std::string_view> args{application.begin(), application.end()};

                bool result{};

                do
                {
                    result = run(options, args);
                } while (options.use_gdb);

                return result ? 0 : 1;
            }
            catch (std::exception& e)
            {
                puts(e.what());
            }
            catch (...)
            {
                puts("An unknown exception occured");
            }

            return 1;
        }
    }

    int windows_main(const int argc, char** argv)
    {
        return run_main(argc, argv);
    }
}

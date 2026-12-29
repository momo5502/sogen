#include "std_include.hpp"

#include "analysis.hpp"
#include "analysis_reporter.hpp"
#include "disassembler.hpp"
#include <windows-symbols/symbol_loader.hpp>
#include "windows_emulator.hpp"
#include <utils/lazy_object.hpp>

#if defined(OS_EMSCRIPTEN) && !defined(SOGEN_EMSCRIPTEN_SUPPORT_NODEJS)
#include <event_handler.hpp>
#endif

#define STR_VIEW_VA(str) static_cast<int>((str).size()), (str).data()

namespace sogen
{

    namespace
    {
        constexpr size_t MAX_INSTRUCTION_BYTES = 15;

        template <typename Return, typename... Args>
        std::function<Return(Args...)> make_callback(analysis_context& c, Return (*callback)(analysis_context&, Args...))
        {
            return [&c, callback](Args... args) {
                return callback(c, std::forward<Args>(args)...); //
            };
        }

        template <typename Return, typename... Args>
        std::function<Return(Args...)> make_callback(analysis_context& c, Return (*callback)(const analysis_context&, Args...))
        {
            return [&c, callback](Args... args) {
                return callback(c, std::forward<Args>(args)...); //
            };
        }

        std::string get_instruction_string(const disassembler& d, guest_cpu& emu, const uint64_t address)
        {
            std::array<uint8_t, MAX_INSTRUCTION_BYTES> instruction_bytes{};
            const auto result = emu.try_read_memory(address, instruction_bytes.data(), instruction_bytes.size());
            if (!result)
            {
                return {};
            }

            const auto instructions = d.disassemble(emu, instruction_bytes, 1, address);
            if (instructions.empty())
            {
                return {};
            }

            const auto& inst = instructions[0];
            return std::string(inst.mnemonic) + (strlen(inst.op_str) ? " "s + inst.op_str : "");
        }

        bool is_int_resource(const uint64_t address)
        {
            return (address >> 0x10) == 0;
        }

        uint64_t get_traced_argument(windows_emulator& win_emu, const size_t index)
        {
            auto& cpu = win_emu.active_cpu();
            if (auto* x64 = dynamic_cast<x86_64_cpu*>(&cpu))
            {
                return get_function_argument(*x64, index);
            }

            return win_emu.abi().function_argument(cpu, index);
        }

        template <typename CharType = char>
        std::string read_arg_as_string(windows_emulator& win_emu, const size_t index)
        {
            const auto var_ptr = get_traced_argument(win_emu, index);
            if (!var_ptr || is_int_resource(var_ptr))
            {
                return {};
            }

            try
            {
                auto str = read_string<CharType>(win_emu.memory, var_ptr);
                if constexpr (std::is_same_v<CharType, char16_t>)
                {
                    return u16_to_u8(str);
                }
                else
                {
                    return str;
                }
            }
            catch (...)
            {
                return "[failed to read]";
            }
        }

        std::string read_module_name(windows_emulator& win_emu, const size_t index)
        {
            const auto var_ptr = get_traced_argument(win_emu, index);
            if (!var_ptr)
            {
                return {};
            }

            return win_emu.mod_manager.find_name(var_ptr);
        }

        struct address_symbol_context
        {
            std::optional<std::string> module_name{};
            std::optional<std::string> function{};
        };

        address_symbol_context describe_address(const analysis_context& analysis, const uint64_t address,
                                                const bool allow_caller_symbol_load = false)
        {
            address_symbol_context context{};
            auto& manager = analysis.win_emu->mod_manager;

            mapped_module* mod{};
            if (manager.executable && manager.executable->contains(address))
            {
                mod = manager.executable;
            }
            else
            {
                mod = manager.find_by_address(address);
            }

            if (!mod)
            {
                return context;
            }

            context.module_name = mod->name;

            if (const auto exact = mod->address_names.find(address); exact != mod->address_names.end())
            {
                context.function = exact->second;
                return context;
            }

#if SOGEN_ENABLE_SYMBOLS
            const auto should_load_caller_symbols = [](const analysis_context& analysis) {
                if (analysis.settings->concise_logging && !analysis.has_reached_main)
                {
                    return false;
                }

                return analysis.has_report_output || (!analysis.settings->silent && !analysis.win_emu->log.is_output_disabled());
            };

            if (allow_caller_symbol_load && analysis.symbols && mod->symbol_address_names.empty() && should_load_caller_symbols(analysis))
            {
                analysis.symbols->ensure_caller_symbols(address);
            }

            if (mod->symbol_address_names.empty())
            {
                return context;
            }

            if (const auto exact = mod->symbol_address_names.find(address); exact != mod->symbol_address_names.end())
            {
                context.function = exact->second;
                return context;
            }

            auto symbol = mod->symbol_address_names.upper_bound(address);
            if (symbol != mod->symbol_address_names.begin())
            {
                --symbol;
                context.function = symbol->second;
            }
#else
            static_cast<void>(allow_caller_symbol_load);
#endif

            return context;
        }

        std::vector<function_execution_detail> collect_function_details(const analysis_context& c, const std::string_view function)
        {
            std::vector<function_execution_detail> details{};

            const auto push_detail = [&](std::string value, std::string label = {}) {
                if (!value.empty())
                {
                    details.emplace_back(function_execution_detail{.label = std::move(label), .value = std::move(value)});
                }
            };

            const auto push_ansi_args = [&](const std::initializer_list<size_t> indices) {
                for (const auto index : indices)
                {
                    push_detail(read_arg_as_string(*c.win_emu, index));
                }
            };

            const auto push_wide_args = [&](const std::initializer_list<size_t> indices) {
                for (const auto index : indices)
                {
                    push_detail(read_arg_as_string<char16_t>(*c.win_emu, index));
                }
            };

            if (function == "GetEnvironmentVariableA"      //
                || function == "ExpandEnvironmentStringsA" //
                || function == "LoadLibraryA")
            {
                push_detail(read_arg_as_string(*c.win_emu, 0));
            }
            else if (function == "LoadLibraryW")
            {
                push_detail(read_arg_as_string<char16_t>(*c.win_emu, 0));
            }
            else if (function == "MessageBoxA")
            {
                push_detail(read_arg_as_string(*c.win_emu, 2));
                push_detail(read_arg_as_string(*c.win_emu, 1));
            }
            else if (function == "MessageBoxW")
            {
                push_detail(read_arg_as_string<char16_t>(*c.win_emu, 2));
                push_detail(read_arg_as_string<char16_t>(*c.win_emu, 1));
            }
            else if (function == "GetProcAddress")
            {
                push_detail(read_module_name(*c.win_emu, 0));
                push_detail(read_arg_as_string(*c.win_emu, 1));
            }
            else if (function == "CreateFileA" || function == "DeleteFileA")
            {
                push_ansi_args({0});
            }
            else if (function == "CreateFileW" || function == "DeleteFileW")
            {
                push_wide_args({0});
            }
            else if (function == "MoveFileExA" || function == "CreateProcessA")
            {
                push_ansi_args({0, 1});
            }
            else if (function == "MoveFileExW" || function == "CreateProcessW")
            {
                push_wide_args({0, 1});
            }
            else if (function == "CreateServiceA")
            {
                push_ansi_args({1, 7});
            }
            else if (function == "CreateServiceW")
            {
                push_wide_args({1, 7});
            }
            else if (function == "InternetOpenUrlA")
            {
                push_ansi_args({1});
            }
            else if (function == "InternetOpenUrlW")
            {
                push_wide_args({1});
            }
            else if (function == "WinVerifyTrust")
            {
                auto& cpu = c.win_emu->active_cpu();
                const auto& abi = c.win_emu->abi();
                if (auto* arm64 = dynamic_cast<arm64_cpu*>(&cpu))
                {
                    abi.instruction_pointer(cpu, arm64->reg(arm64_register::lr));
                }
                else
                {
                    abi.instruction_pointer(cpu, cpu.read_stack(0));
                    abi.stack_pointer(cpu, abi.stack_pointer(cpu) + 8);
                }
                abi.return_value(cpu, 0);
            }
            else if (function == "lstrcmp" || function == "lstrcmpi")
            {
                push_detail(read_arg_as_string(*c.win_emu, 0));
                push_detail(read_arg_as_string(*c.win_emu, 1));
            }

            return details;
        }

        void handle_suspicious_activity(const analysis_context& c, const std::string_view details)
        {
            std::string decoded_instruction{};
            const auto rip = c.win_emu->active_cpu().read_instruction_pointer();

            if (details == "Illegal instruction")
            {
                decoded_instruction = get_instruction_string(c.d, c.win_emu->active_cpu(), rip);
            }

            c.emit_observation<suspicious_activity_event>([&](auto& event) {
                event.details = std::string(details);
                event.decoded_instruction = std::move(decoded_instruction);
            });
        }

        void handle_debug_string(const analysis_context& c, const std::string_view details)
        {
            c.emit_observation<debug_string_event>([&](auto& event) { event.details = std::string(details); });
        }

        void handle_generic_activity(const analysis_context& c, const std::string_view details)
        {
            if (!c.settings->skip_generic_activity)
            {
                c.emit_observation<generic_activity_event>([&](auto& event) { event.details = std::string(details); });
            }
        }

        void handle_generic_access(const analysis_context& c, const std::string_view type, const std::u16string_view name)
        {
            if (!c.settings->skip_generic_activity)
            {
                c.emit_observation<generic_access_event>([&](auto& event) {
                    event.type = std::string(type);
                    event.name = u16_to_u8(name);
                });
            }
        }

        void handle_memory_allocate(const analysis_context& c, const uint64_t address, const uint64_t length,
                                    const memory_permission permission, const bool commit)
        {
            if (!c.settings->skip_generic_activity)
            {
                c.emit_observation<memory_allocate_event>([&](auto& event) {
                    event.address = address;
                    event.length = length;
                    event.permissions = get_permission_string(permission);
                    event.commit = commit;
                });
            }
        }

        void handle_memory_protect(const analysis_context& c, const uint64_t address, const uint64_t length,
                                   const memory_permission permission)
        {
            if (!c.settings->skip_generic_activity)
            {
                c.emit_observation<memory_protect_event>([&](auto& event) {
                    event.address = address;
                    event.length = length;
                    event.permissions = get_permission_string(permission);
                });
            }
        }

        void handle_memory_violate(const analysis_context& c, const uint64_t address, const uint64_t size, const memory_operation operation,
                                   const memory_violation_type type)
        {
            c.emit_observation<memory_violation_event>([&](auto& event) {
                event.address = address;
                event.size = size;
                event.operation = get_permission_string(operation);
                event.violation_type = type == memory_violation_type::protection ? "protection"s : "unmapped"s;
            });

            if (type == memory_violation_type::unmapped)
            {
                if (c.mapping_violation.first == address)
                {
                    if (++c.mapping_violation.second > 5)
                    {
                        throw std::runtime_error("Too many identical violations. Aborting...");
                    }
                }
                else
                {
                    c.mapping_violation.first = address;
                    c.mapping_violation.second = 1;
                }
            }
        }

        void handle_ioctrl(const analysis_context& c, const io_device&, const std::u16string_view device_name, const ULONG code)
        {
            if (!c.settings->skip_generic_activity)
            {
                c.emit_observation<io_control_event>([&](auto& event) {
                    event.device_name = u16_to_u8(device_name);
                    event.code = static_cast<uint32_t>(code);
                });
            }
        }

        void handle_socket_activity(const analysis_context& c, const network::socket_activity activity, const network::address& address)
        {
            if (!c.settings->skip_generic_activity)
            {
                c.emit_observation<socket_activity_event>([&](auto& event) {
                    event.action = std::string(network::to_string(activity));
                    event.address = address.to_string();
                });
            }
        }

        void handle_thread_create(const analysis_context& c, handle, emulator_thread& t)
        {
            if (c.settings->skip_generic_activity)
            {
                return;
            }

            std::vector<std::string> flags{};

            if (t.create_flags & THREAD_CREATE_FLAGS_CREATE_SUSPENDED)
            {
                flags.emplace_back("suspended");
            }
            if (t.create_flags & THREAD_CREATE_FLAGS_SKIP_THREAD_ATTACH)
            {
                flags.emplace_back("skip thread attach");
            }
            if (t.create_flags & THREAD_CREATE_FLAGS_HIDE_FROM_DEBUGGER)
            {
                flags.emplace_back("hide from debugger");
            }
            if (t.create_flags & THREAD_CREATE_FLAGS_LOADER_WORKER)
            {
                flags.emplace_back("loader worker");
            }
            if (t.create_flags & THREAD_CREATE_FLAGS_SKIP_LOADER_INIT)
            {
                flags.emplace_back("skip loader init");
            }
            if (t.create_flags & THREAD_CREATE_FLAGS_BYPASS_PROCESS_FREEZE)
            {
                flags.emplace_back("bypass process freeze");
            }

            c.emit_observation<thread_create_event>([&](auto& event) {
                event.created_thread_id = t.id;
                event.start_address = t.start_address;
                event.argument = t.argument;
                event.flags = std::move(flags);
            });
        }

        void handle_thread_terminated(const analysis_context& c, handle, emulator_thread& t)
        {
            if (!c.settings->skip_generic_activity)
            {
                c.emit_observation<thread_terminated_event>([&](auto& event) { event.terminated_thread_id = t.id; });
            }
        }

        void handle_thread_set_name(const analysis_context& c, const emulator_thread& t)
        {
            c.emit_observation<thread_set_name_event>([&](auto& event) {
                event.renamed_thread_id = t.id;
                event.name = u16_to_u8(t.name);
            });
        }

        void handle_thread_switch(const analysis_context& c, const emulator_thread& current_thread, const emulator_thread& new_thread)
        {
            if (!c.settings->skip_generic_activity)
            {
                c.emit_observation<thread_switch_event>([&](auto& event) {
                    event.previous_thread_id = current_thread.id;
                    event.next_thread_id = new_thread.id;
                });
            }
        }

        void handle_module_load(const analysis_context& c, const mapped_module& mod)
        {
            if (c.settings->skip_modules)
            {
                return;
            }

            c.emit_observation<module_load_event>([&](auto& event) {
                event.path = mod.module_path.string();
                event.image_base = mod.image_base;
            });
        }

        void handle_module_unload(const analysis_context& c, const mapped_module& mod)
        {
            if (c.settings->skip_modules)
            {
                return;
            }

            c.emit_observation<module_unload_event>([&](auto& event) {
                event.path = mod.module_path.string();
                event.image_base = mod.image_base;
            });
        }

        void handle_fast_fail(const analysis_context& c, const uint32_t fail_code)
        {
            c.emit_observation<fast_fail_event>([&](auto& event) { event.fail_code = fail_code; });
        }

        bool is_thread_alive(const analysis_context& c, const uint32_t thread_id)
        {
            for (const auto& t : c.win_emu->process.threads | std::views::values)
            {
                if (t.id == thread_id)
                {
                    return true;
                }
            }

            return false;
        }

        void update_import_access(analysis_context& c, const uint64_t address)
        {
            if (c.accessed_imports.empty())
            {
                return;
            }

            const auto& t = c.win_emu->current_thread();
            for (auto entry = c.accessed_imports.begin(); entry != c.accessed_imports.end();)
            {
                auto& a = *entry;
                const auto is_same_thread = t.id == a.access_context.thread_id;

                if (is_same_thread && address == a.address)
                {
                    entry = c.accessed_imports.erase(entry);
                    continue;
                }

                constexpr auto inst_delay = 100u;
                const auto execution_delay_reached = is_same_thread && a.access_inst_count + inst_delay <= t.executed_instructions;

                if (!execution_delay_reached && is_thread_alive(c, a.access_context.thread_id))
                {
                    ++entry;
                    continue;
                }

                c.emit_observation<import_read_event>(a.access_context, [&](auto& event) {
                    event.resolved_address = a.address;
                    event.import_name = a.import_name;
                    event.import_module = a.import_module;
                });

                entry = c.accessed_imports.erase(entry);
            }
        }

        bool is_return(const disassembler& d, guest_cpu& emu, const uint64_t address)
        {
            std::array<uint8_t, MAX_INSTRUCTION_BYTES> instruction_bytes{};
            const auto result = emu.try_read_memory(address, instruction_bytes.data(), instruction_bytes.size());
            if (!result)
            {
                return false;
            }

            const auto instructions = d.disassemble(emu, instruction_bytes, 1, address);
            if (instructions.empty())
            {
                return false;
            }

            const auto handle = d.resolve_handle(emu);
            return cs_insn_group(handle, instructions.data(), CS_GRP_RET);
        }

        void record_instruction(analysis_context& c, const uint64_t address)
        {
            auto& emu = c.win_emu->active_cpu();
            std::array<uint8_t, MAX_INSTRUCTION_BYTES> instruction_bytes{};
            const auto result = emu.try_read_memory(address, instruction_bytes.data(), instruction_bytes.size());
            if (!result)
            {
                return;
            }

            disassembler disasm{};
            const auto instructions = disasm.disassemble(emu, instruction_bytes, 1, address);
            if (instructions.empty())
            {
                return;
            }

            ++c.instructions[instructions[0].id];
        }

        uint64_t next_traced_call_count(analysis_context& c)
        {
            return ++c.traced_call_count;
        }

        bool break_before_traced_call(analysis_context& c, const uint64_t call_count)
        {
            if (!c.auto_break_before_call || *c.auto_break_before_call != call_count)
            {
                return false;
            }

            c.auto_break_before_call.reset();
            c.win_emu->stop();
            return true;
        }

        bool break_before_traced_syscall(analysis_context& c, const uint64_t call_count, const uint64_t address)
        {
            if (!break_before_traced_call(c, call_count))
            {
                return false;
            }

            c.syscall_to_resume_after_break = address;
            c.win_emu->abi().rewind_syscall(c.win_emu->active_cpu(), address);
            return true;
        }

        void handle_section_first_execution(analysis_context& c, const mapped_module& binary, const mapped_section& section,
                                            const uint64_t address)
        {
            const auto is_main_exe = &binary == c.win_emu->mod_manager.executable;
            if (!c.has_reached_main && c.settings->concise_logging && is_main_exe)
            {
                c.has_reached_main = true;
                if (!c.settings->silent)
                {
                    c.win_emu->log.disable_output(false);
                }
            }

            if (!c.settings->log_first_section_execution)
            {
                return;
            }

            c.emit_observation<section_first_execute_event>([&](auto& event) {
                event.module_name = binary.name;
                event.section_name = section.name;
                event.file_address = address - binary.image_base + binary.image_base_file;
            });
        }

        void handle_instruction(analysis_context& c, const uint64_t address)
        {
            auto& win_emu = *c.win_emu;
            update_import_access(c, address);

#if defined(OS_EMSCRIPTEN) && !defined(SOGEN_EMSCRIPTEN_SUPPORT_NODEJS)
            if ((win_emu.get_executed_instructions() % 0x20000) == 0)
            {
                debugger::event_context ec{.win_emu = win_emu};
                debugger::handle_events(ec);
            }
#endif

            const auto& current_thread = c.win_emu->current_thread();
            const auto previous_ip = current_thread.previous_ip;
            [[maybe_unused]] const auto current_ip = current_thread.current_ip;
            const auto is_main_exe = win_emu.mod_manager.executable->contains(address);
            const auto is_previous_main_exe = win_emu.mod_manager.executable->contains(previous_ip);

            const auto binary = utils::make_lazy([&] {
                if (is_main_exe)
                {
                    return win_emu.mod_manager.executable;
                }

                return win_emu.mod_manager.find_by_address(address); //
            });

            const auto previous_binary = utils::make_lazy([&] {
                if (is_previous_main_exe)
                {
                    return win_emu.mod_manager.executable;
                }

                return win_emu.mod_manager.find_by_address(previous_ip); //
            });

            const auto is_current_binary_interesting = utils::make_lazy([&] {
                return is_main_exe || (binary && c.settings->modules.contains(binary->name)); //
            });

            const auto is_in_interesting_module = [&] {
                if (c.settings->modules.empty())
                {
                    return false;
                }

                return is_current_binary_interesting || (previous_binary && c.settings->modules.contains(previous_binary->name));
            };

            if (c.settings->instruction_summary && (is_current_binary_interesting || !binary))
            {
                record_instruction(c, address);
            }

            const auto is_interesting_call = is_previous_main_exe                                              //
                                             || (!previous_binary && current_thread.executed_instructions > 1) //
                                             || is_in_interesting_module();

            if ((!c.settings->verbose_logging && !is_interesting_call) || !binary)
            {
                return;
            }

            const auto export_entry = binary->address_names.find(address);
            const auto symbol_entry =
                c.symbols && c.symbols->use_for_trace() ? binary->symbol_address_names.find(address) : binary->symbol_address_names.end();

            std::optional<std::string_view> function_name{};
            if (symbol_entry != binary->symbol_address_names.end())
            {
                function_name = symbol_entry->second;
            }
            else if (export_entry != binary->address_names.end())
            {
                function_name = export_entry->second;
            }

            if (function_name)
            {
                if (!c.settings->ignored_functions.contains(*function_name))
                {
                    auto details = collect_function_details(c, *function_name);
                    const auto call_count = next_traced_call_count(c);
                    c.emit_observation<function_execution_event>([&](auto& event) {
                        event.call_count = call_count;
                        event.function_name = *function_name;
                        event.interesting = is_interesting_call;
                        event.details = std::move(details);
                    });
                    (void)break_before_traced_call(c, call_count);
                }
            }
            else if (address == binary->entry_point)
            {
                c.emit_observation<entry_point_execution_event>([&](auto& event) { event.interesting = is_interesting_call; });
            }
            else if (is_previous_main_exe && binary != previous_binary && !is_return(c.d, c.win_emu->active_cpu(), previous_ip))
            {
                const auto find_nearest_entry = [address](const address_name_mapping& address_names) {
                    auto entry = address_names.upper_bound(address);
                    return entry == address_names.begin() ? address_names.end() : std::prev(entry);
                };

                const auto nearest_export = find_nearest_entry(binary->address_names);
                const auto nearest_symbol = c.symbols && c.symbols->use_for_trace() ? find_nearest_entry(binary->symbol_address_names)
                                                                                    : binary->symbol_address_names.end();

                const auto prefer_symbol =
                    nearest_symbol != binary->symbol_address_names.end() &&
                    (nearest_export == binary->address_names.end() || nearest_symbol->first >= nearest_export->first);
                if (!prefer_symbol && nearest_export == binary->address_names.end())
                {
                    return;
                }

                const auto& nearest_entry = prefer_symbol ? *nearest_symbol : *nearest_export;
                c.emit_observation<foreign_code_transition_event>([&](auto& event) {
                    event.function_name = nearest_entry.second;
                    event.function_offset = address - nearest_entry.first;
                    event.interesting = is_interesting_call;
                });
            }
        }

        void handle_rdtsc(analysis_context& c)
        {
            auto& win_emu = *c.win_emu;
            auto& emu = win_emu.active_cpu();

            const auto rip = emu.read_instruction_pointer();
            const auto mod = get_module_if_interesting(win_emu.mod_manager, c.settings->modules, rip);

            if (!mod.has_value() || (c.settings->concise_logging && !c.rdtsc_cache.insert(rip).second))
            {
                return;
            }

            c.emit_observation<rdtsc_event>();
        }

        void handle_rdtscp(analysis_context& c)
        {
            auto& win_emu = *c.win_emu;
            auto& emu = win_emu.active_cpu();

            const auto rip = emu.read_instruction_pointer();
            const auto mod = get_module_if_interesting(win_emu.mod_manager, c.settings->modules, rip);

            if (!mod.has_value() || (c.settings->concise_logging && !c.rdtscp_cache.insert(rip).second))
            {
                return;
            }

            c.emit_observation<rdtscp_event>();
        }

        emulator_callbacks::continuation handle_syscall(analysis_context& c, const uint32_t syscall_id, const std::string_view syscall_name)
        {
            if (syscall_name != "NtQuerySystemInformation" && syscall_name != "NtQueryInformationProcess" &&
                syscall_name != "NtRaiseException" && syscall_name != "NtContinue" && syscall_name != "NtContinueEx")
            {
                c.mapping_violation = {};
            }

            if (c.settings->ignored_functions.contains(syscall_name))
            {
                return instruction_hook_continuation::run_instruction;
            }

            auto& win_emu = *c.win_emu;
            auto& emu = win_emu.active_cpu();
            auto* arm64 = dynamic_cast<arm64_cpu*>(&emu);

            const auto address = emu.read_instruction_pointer();
            if (c.syscall_to_resume_after_break)
            {
                const auto syscall_to_resume = std::exchange(c.syscall_to_resume_after_break, std::nullopt);
                if (*syscall_to_resume == address)
                {
                    return instruction_hook_continuation::run_instruction;
                }
            }

            const auto* mod = win_emu.mod_manager.find_by_address(address);
            const auto is_sus_module = mod != win_emu.mod_manager.ntdll && mod != win_emu.mod_manager.win32u;
            const auto previous_ip = win_emu.current_thread().previous_ip;
            const auto is_valid_32_bit_module = utils::make_lazy([&] {
                return mod                                                              //
                       && win_emu.process.is_wow64_process                              //
                       && (mod->name == "wow64cpu.dll" || mod->name == "wow64win.dll"); //
            });

            if (is_sus_module && !is_valid_32_bit_module)
            {
                const auto call_count = next_traced_call_count(c);
                c.emit_observation<syscall_event>([&](auto& event) {
                    event.call_count = call_count;
                    event.classification = syscall_classification::inline_syscall;
                    event.syscall_id = syscall_id;
                    event.syscall_name = std::string(syscall_name);
                });

                if (break_before_traced_syscall(c, call_count, address))
                {
                    return instruction_hook_continuation::skip_instruction;
                }
            }
            // ARM64 stubs begin with their SVC, so a regular call arrives at the export from the caller.
            else if (!previous_ip || mod->contains(previous_ip) || (arm64 && mod->address_names.contains(address)))
            {
                if (!c.settings->skip_syscalls)
                {
                    uint64_t return_address{};
                    if (arm64)
                    {
                        return_address = arm64->reg(arm64_register::lr);
                    }
                    else
                    {
                        emu.try_read_memory(emu.read_stack_pointer(), &return_address, sizeof(return_address));
                    }

                    const auto caller_context = describe_address(c, return_address, true);
                    const auto call_count = next_traced_call_count(c);

                    c.emit_observation<syscall_event>([&](auto& event) {
                        event.call_count = call_count;
                        event.classification = syscall_classification::regular;
                        event.syscall_id = syscall_id;
                        event.syscall_name = std::string(syscall_name);
                        event.caller_rip = return_address;
                        event.caller_module = caller_context.module_name;
                        event.caller_function = caller_context.function;
                    });

                    if (break_before_traced_syscall(c, call_count, address))
                    {
                        return instruction_hook_continuation::skip_instruction;
                    }
                }
            }
            else
            {
                const auto caller_context = describe_address(c, previous_ip, true);
                const auto call_count = next_traced_call_count(c);

                c.emit_observation<syscall_event>([&](auto& event) {
                    event.call_count = call_count;
                    event.classification = syscall_classification::crafted_out_of_line;
                    event.syscall_id = syscall_id;
                    event.syscall_name = std::string(syscall_name);
                    event.caller_rip = previous_ip;
                    event.caller_module = caller_context.module_name;
                    event.caller_function = caller_context.function;
                });

                if (break_before_traced_syscall(c, call_count, address))
                {
                    return instruction_hook_continuation::skip_instruction;
                }
            }

            return instruction_hook_continuation::run_instruction;
        }

        void handle_stdout(analysis_context& c, const std::string_view data)
        {
            c.emit_observation<stdout_chunk_event>([&](auto& event) { event.data = std::string(data); });

            if (c.settings->buffer_stdout && !c.settings->silent)
            {
                c.output.append(data);
            }
        }

        void watch_import_table(analysis_context& c)
        {
            c.win_emu->setup_process_if_necessary();

            const auto& import_list = c.win_emu->mod_manager.executable->imports;
            if (import_list.empty())
            {
                return;
            }

            auto min = std::numeric_limits<uint64_t>::max();
            auto max = std::numeric_limits<uint64_t>::min();

            for (const auto& import_thunk : import_list | std::views::keys)
            {
                min = std::min(import_thunk, min);
                max = std::max(import_thunk, max);
            }

            const size_t pointer_size = c.win_emu->process.is_wow64_process ? sizeof(uint32_t) : sizeof(uint64_t);
            const auto import_table_size = max - min + pointer_size;

            c.win_emu->emu().hook_memory_write(
                min, import_table_size,
                c.win_emu->dispatch_memory_access([&c](cpu_interface&, const uint64_t address, const void* value, size_t size) {
                    const auto& watched_module = *c.win_emu->mod_manager.executable;

                    const auto sym = watched_module.imports.find(address);
                    if (sym == watched_module.imports.end())
                    {
                        // TODO: Print unaligned write accesses?
                        return;
                    }

                    uint64_t int_value{};
                    memcpy(&int_value, value, std::min(size, sizeof(int_value)));

                    const auto import_module = watched_module.imported_modules.at(sym->second.module_index);

                    c.emit_observation<import_write_event>([&](auto& event) {
                        event.size = size;
                        event.value = int_value;
                        event.import_name = sym->second.name;
                        event.import_module = import_module;
                    });
                }));

            c.win_emu->emu().hook_memory_read(
                min, import_table_size,
                c.win_emu->dispatch_memory_access([&c, pointer_size](cpu_interface&, const uint64_t address, const void*, size_t) {
                    const auto rip = c.win_emu->active_cpu().read_instruction_pointer();
                    const auto& watched_module = *c.win_emu->mod_manager.executable;
                    const auto accessor_module = get_module_if_interesting(c.win_emu->mod_manager, c.settings->modules, rip);

                    if (!accessor_module.has_value())
                    {
                        return;
                    }

                    const auto sym = watched_module.imports.find(address);
                    if (sym == watched_module.imports.end())
                    {
                        return;
                    }

                    accessed_import access{};
                    c.win_emu->memory.read_memory(address, &access.address, pointer_size);
                    access.access_context = c.make_execution_context();
                    access.import_name = sym->second.name;
                    access.import_module = watched_module.imported_modules.at(sym->second.module_index);

                    const auto& t = c.win_emu->current_thread();
                    access.access_inst_count = t.executed_instructions;

                    c.accessed_imports.push_back(std::move(access));
                }));
        }
    }

    event_header analysis_context::make_event_header() const
    {
        return {
            .sequence = this->next_event_sequence++,
            .instruction_count = this->win_emu ? this->win_emu->get_executed_instructions() : 0,
        };
    }

    execution_context analysis_context::make_execution_context() const
    {
        auto& emu = this->win_emu->active_cpu();
        const auto rip = emu.read_instruction_pointer();
        const auto rip_context = describe_address(*this, rip, false);

        execution_context context{
            .thread_id = 0,
            .vcpu = static_cast<uint32_t>(emu.index()),
            .rip = rip,
            .rip_module = rip_context.module_name.value_or("<N/A>"),
            .rip_function = rip_context.function,
        };

        try
        {
            const auto& thread = this->win_emu->current_thread();
            const auto previous_ip = thread.previous_ip;
            const auto previous_context = previous_ip ? std::optional{describe_address(*this, previous_ip, true)} : std::nullopt;
            context.thread_id = thread.id;
            context.previous_ip = previous_ip ? std::optional<uint64_t>{previous_ip} : std::nullopt;
            context.previous_ip_module = previous_context ? previous_context->module_name : std::nullopt;
            context.previous_ip_function = previous_context ? previous_context->function : std::nullopt;
        }
        catch (...)
        {
            // Some early lifecycle events fire before a thread is active.
        }

        return context;
    }

    void analysis_context::emit_event(const analysis_event& event) const
    {
        for (auto* reporter : this->reporters)
        {
            reporter->report(event);
        }
    }

    void register_analysis_callbacks(analysis_context& c)
    {
        auto& cb = c.win_emu->callbacks;

        cb.on_stdout = make_callback(c, handle_stdout);
        cb.on_syscall = make_callback(c, handle_syscall);
        if (c.settings->watch_rdtsc)
        {
            cb.on_rdtsc = make_callback(c, handle_rdtsc);
            cb.on_rdtscp = make_callback(c, handle_rdtscp);
        }
        c.win_emu->update_timestamp_counter_hooks();
        cb.on_ioctrl = make_callback(c, handle_ioctrl);

        cb.on_memory_protect = make_callback(c, handle_memory_protect);
        cb.on_memory_violate = make_callback(c, handle_memory_violate);
        cb.on_memory_allocate = make_callback(c, handle_memory_allocate);

        (void)cb.on_module_load.add(make_callback(c, handle_module_load));
        (void)cb.on_module_unload.add(make_callback(c, handle_module_unload));
        (void)cb.on_section_first_execution.add(make_callback(c, handle_section_first_execution));

        cb.on_thread_create = make_callback(c, handle_thread_create);
        cb.on_thread_terminated = make_callback(c, handle_thread_terminated);
        cb.on_thread_switch = make_callback(c, handle_thread_switch);
        cb.on_thread_set_name = make_callback(c, handle_thread_set_name);

        cb.on_instruction = make_callback(c, handle_instruction);
        cb.on_debug_string.add(make_callback(c, handle_debug_string));
        cb.on_generic_access = make_callback(c, handle_generic_access);
        cb.on_generic_activity = make_callback(c, handle_generic_activity);
        cb.on_suspicious_activity = make_callback(c, handle_suspicious_activity);
        cb.on_socket_activity = make_callback(c, handle_socket_activity);
        cb.on_fast_fail = make_callback(c, handle_fast_fail);

        watch_import_table(c);
    }

    std::optional<mapped_module*> get_module_if_interesting(module_manager& manager, const string_set& modules, const uint64_t address)
    {
        if (manager.executable->contains(address))
        {
            return manager.executable;
        }

        auto* mod = manager.find_by_address(address);
        if (!mod)
        {
            // Not being part of any module is interesting
            return nullptr;
        }

        if (modules.contains(mod->name))
        {
            return mod;
        }

        return std::nullopt;
    }

} // namespace sogen

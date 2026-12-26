#include "std_include.hpp"

#include <scoped_hook.hpp>
#include <exception_dispatch.hpp>

#include <algorithm>

#ifdef _WIN32
#include <windows.h>
#endif

namespace sogen::syscalls
{
    NTSTATUS handle_NtSetInformationThread(const syscall_context& c, handle thread_handle, THREADINFOCLASS info_class,
                                           uint64_t thread_information, uint32_t thread_information_length);
    NTSTATUS handle_NtSetInformationProcess(const syscall_context& c, handle process_handle, uint32_t info_class,
                                            uint64_t process_information, uint32_t process_information_length);
    NTSTATUS handle_NtQueryInformationProcess(const syscall_context& c, handle process_handle, uint32_t info_class,
                                              uint64_t process_information, uint32_t process_information_length,
                                              emulator_object<uint32_t> return_length);
}

namespace sogen::test
{
    namespace
    {
        constexpr std::array<uint8_t, 19> store_and_check_prefix{
            0xF3, 0x0F, 0x6F, 0x02, 0x66, 0x0F, 0x7F, 0x01, 0x80, 0x3D, 0xF5, 0xFF, 0xFF, 0xFF, 0xF3, 0x0F, 0x95, 0xC0, 0xC3,
        };
        constexpr size_t store_offset = 4;
        constexpr uint64_t exception_record_offset = 0x4F0; // Windows x64 KiUserExceptionDispatcher stack ABI
        constexpr std::array<uint8_t, 16> source_bytes{
            0x12, 0x34, 0x56, 0x78, 0x9A, 0xBC, 0xDE, 0xF0, 0xFE, 0xDC, 0xBA, 0x98, 0x76, 0x54, 0x32, 0x10,
        };

        struct execution_result
        {
            bool reached_return{};
            std::optional<CONTEXT64> fault_context{};
            std::optional<EMU_EXCEPTION_RECORD<EmulatorTraits<Emu64>>> fault_record{};
            uint8_t return_value{};
        };

        struct vector_move_case
        {
            const char* name;
            std::vector<uint8_t> instruction;
            std::vector<uint8_t> patched_instruction;
            bool load;
        };

        class AlignmentFaultFixupTest : public testing::Test
        {
          protected:
            void SetUp() override
            {
#ifdef _WIN32
                if (emu.emu().guest_sees_host_shared_data())
                {
                    auto* const address =
                        reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtSetInformationProcess"));
                    native_set_process = reinterpret_cast<native_process_setter>(address);
                    ASSERT_NE(nullptr, native_set_process);
                    host_alignment_fixup = (GetErrorMode() & SEM_NOALIGNMENTFAULTEXCEPT) != 0;
                    uint8_t disabled{};
                    // Google Test enables host fixups, which otherwise patch UMI's translated code before it can fault.
                    ASSERT_EQ(STATUS_SUCCESS,
                              native_set_process(GetCurrentProcess(), ProcessEnableAlignmentFaultFixup, &disabled, sizeof(disabled)));
                }
#endif
                emu.setup_process_if_necessary();
                code = emu.memory.allocate_memory(0x1000, memory_permission::read_exec);
                data = emu.memory.allocate_memory(0x1000, memory_permission::read_write);
                return_sentinel = emu.memory.allocate_memory(0x1000, memory_permission::read_exec);
                ASSERT_NE(0u, return_sentinel);
                emu.memory.write_memory<uint8_t>(return_sentinel, 0xC3);
                ASSERT_NE(0u, code);
                ASSERT_NE(0u, data);
                emu.memory.write_memory(code, store_and_check_prefix.data(), store_and_check_prefix.size());
                emu.memory.write_memory(data + 0x100, source_bytes.data(), source_bytes.size());
                const std::array<uint8_t, 0x80> empty_destinations{};
                emu.memory.write_memory(data, empty_destinations.data(), empty_destinations.size());
            }

            void TearDown() override
            {
#ifdef _WIN32
                if (native_set_process)
                {
                    uint8_t enabled = host_alignment_fixup ? 1 : 0;
                    EXPECT_EQ(STATUS_SUCCESS,
                              native_set_process(GetCurrentProcess(), ProcessEnableAlignmentFaultFixup, &enabled, sizeof(enabled)));
                }
#endif
            }

            NTSTATUS set_fixup(const bool enabled)
            {
                const uint8_t value = enabled ? 1 : 0;
                emu.memory.write_memory(data + 0x200, &value, sizeof(value));
                return set_fixup_information(data + 0x200, sizeof(value));
            }

            NTSTATUS set_fixup_information(const uint64_t address, const uint32_t length)
            {
                const syscall_context context{.win_emu = emu, .emu = emu.vcpu(0).cpu, .vcpu = emu.vcpu(0), .proc = emu.process};
                return syscalls::handle_NtSetInformationThread(context, CURRENT_THREAD, ThreadEnableAlignmentFaultFixup, address, length);
            }

            NTSTATUS set_process_fixup(const bool enabled)
            {
                const uint8_t value = enabled ? 1 : 0;
                emu.memory.write_memory(data + 0x200, &value, sizeof(value));
                const syscall_context context{.win_emu = emu, .emu = emu.vcpu(0).cpu, .vcpu = emu.vcpu(0), .proc = emu.process};
                return syscalls::handle_NtSetInformationProcess(context, CURRENT_PROCESS, ProcessEnableAlignmentFaultFixup, data + 0x200,
                                                                sizeof(value));
            }

            NTSTATUS set_hard_error_mode(const uint32_t mode)
            {
                emu.memory.write_memory(data + 0x200, &mode, sizeof(mode));
                const syscall_context context{.win_emu = emu, .emu = emu.vcpu(0).cpu, .vcpu = emu.vcpu(0), .proc = emu.process};
                return syscalls::handle_NtSetInformationProcess(context, CURRENT_PROCESS, ProcessDefaultHardErrorMode, data + 0x200,
                                                                sizeof(mode));
            }

            uint32_t query_hard_error_mode()
            {
                const syscall_context context{.win_emu = emu, .emu = emu.vcpu(0).cpu, .vcpu = emu.vcpu(0), .proc = emu.process};
                EXPECT_EQ(STATUS_SUCCESS, syscalls::handle_NtQueryInformationProcess(context, CURRENT_PROCESS, ProcessDefaultHardErrorMode,
                                                                                     data + 0x300, sizeof(uint32_t), {emu.memory}));
                return emu.memory.read_memory<uint32_t>(data + 0x300);
            }

            execution_result execute(const uint64_t destination)
            {
                return execute(destination, code);
            }

            execution_result execute(const uint64_t destination, const uint64_t entry)
            {
                execution_result result{};
                auto& cpu = emu.vcpu(0).x64_cpu();
                const scoped_hook return_hook{emu.emu(),
                                              emu.emu().hook_memory_execution(return_sentinel, [&](cpu_interface& raw, uint64_t) {
                                                  result.reached_return = true;
                                                  raw.stop();
                                              })};
                const scoped_hook dispatcher_hook{
                    emu.emu(), emu.emu().hook_memory_execution(emu.process.ki_user_exception_dispatcher, [&](cpu_interface& raw, uint64_t) {
                        const auto sp = cpu.reg(x86_register::rsp);
                        result.fault_context = emu.memory.read_memory<CONTEXT64>(sp);
                        result.fault_record =
                            emu.memory.read_memory<EMU_EXCEPTION_RECORD<EmulatorTraits<Emu64>>>(sp + exception_record_offset);
                        raw.stop();
                    })};

                const auto& thread = emu.vcpu(0).thread();
                const auto sp = thread.stack_base + thread.stack_size - 0x28;
                emu.memory.write_memory(sp, &return_sentinel, sizeof(return_sentinel));
                cpu.reg(x86_register::rsp, sp);
                cpu.reg(x86_register::rcx, destination);
                cpu.reg(x86_register::rdx, data + 0x100);
                cpu.reg(x86_register::rax, uint64_t{0xFF});
                cpu.reg(x86_register::rip, entry);
                emu.start();
                EXPECT_TRUE(result.reached_return || result.fault_record.has_value()) << "Execution did not reach either stopping hook";
                result.return_value = cpu.reg<uint8_t>(x86_register::al);
                return result;
            }

            std::array<uint8_t, 16> read_destination(const uint64_t destination) const
            {
                std::array<uint8_t, 16> bytes{};
                emu.memory.read_memory(destination, bytes.data(), bytes.size());
                return bytes;
            }

            std::array<uint8_t, store_and_check_prefix.size()> read_code() const
            {
                std::array<uint8_t, store_and_check_prefix.size()> bytes{};
                emu.memory.read_memory(code, bytes.data(), bytes.size());
                return bytes;
            }

            static auto patched_code()
            {
                auto bytes = store_and_check_prefix;
                bytes[store_offset] = 0xF3;
                return bytes;
            }

            windows_emulator emu = create_sample_emulator(
                emulator_settings{.disable_logging = true, .use_instruction_precision = false, .intercept_kusd = false});
            uint64_t code{};
            uint64_t data{};
            uint64_t return_sentinel{};
#ifdef _WIN32
            using native_process_setter = ::LONG(NTAPI*)(::HANDLE, ::ULONG, void*, ::ULONG);
            native_process_setter native_set_process{};
            bool host_alignment_fixup{};
#endif
        };

        class LegacyAlignmentFaultFixupTest : public AlignmentFaultFixupTest, public testing::WithParamInterface<vector_move_case>
        {
        };
    }

    TEST_F(AlignmentFaultFixupTest, HardErrorModeEnablesAndDisablesProcessAlignmentFixups)
    {
        ASSERT_EQ(STATUS_SUCCESS, set_fixup(false));
        ASSERT_EQ(STATUS_SUCCESS, set_hard_error_mode(6));
        EXPECT_EQ(6u, query_hard_error_mode());

        const auto enabled = execute(data + 1);
        ASSERT_TRUE(enabled.reached_return);
        EXPECT_EQ(source_bytes, read_destination(data + 1));
        EXPECT_EQ(patched_code(), read_code());

        emu.memory.write_memory(code, store_and_check_prefix.data(), store_and_check_prefix.size());
        ASSERT_EQ(STATUS_SUCCESS, set_hard_error_mode(2));
        EXPECT_EQ(2u, query_hard_error_mode());

        const auto disabled = execute(data + 0x21);
        EXPECT_FALSE(disabled.reached_return);
        ASSERT_TRUE(disabled.fault_record.has_value());
        EXPECT_EQ(STATUS_ACCESS_VIOLATION, disabled.fault_record->ExceptionCode);
        EXPECT_EQ(code + store_offset, disabled.fault_record->ExceptionAddress);
        EXPECT_EQ((std::array<uint8_t, 16>{}), read_destination(data + 0x21));
        EXPECT_EQ(store_and_check_prefix, read_code());
    }

    TEST_F(AlignmentFaultFixupTest, ProcessAlignmentFixupChangesTheQueriedModeWithoutChangingOtherBits)
    {
        ASSERT_EQ(STATUS_SUCCESS, set_hard_error_mode(2));
        ASSERT_EQ(STATUS_SUCCESS, set_process_fixup(true));
        EXPECT_EQ(6u, query_hard_error_mode());
        ASSERT_EQ(STATUS_SUCCESS, set_process_fixup(false));
        EXPECT_EQ(2u, query_hard_error_mode());
    }

    TEST_F(AlignmentFaultFixupTest, Wow64ForcesAlignmentWithoutForcingTheQueriedModeBit)
    {
        emu.process.is_wow64_process = true;
        for (const uint32_t mode : {6u, 2u, 2u})
        {
            ASSERT_EQ(STATUS_SUCCESS, set_hard_error_mode(mode));
            EXPECT_EQ(mode, query_hard_error_mode());
            EXPECT_TRUE(emu.process.alignment_fault_fixup);
        }
        for (const bool enabled : {true, false, false})
        {
            ASSERT_EQ(STATUS_SUCCESS, set_process_fixup(enabled));
            EXPECT_EQ(enabled ? 6u : 2u, query_hard_error_mode());
            EXPECT_TRUE(emu.process.alignment_fault_fixup);
        }
    }

    TEST_F(AlignmentFaultFixupTest, EnabledProcessFixupCannotBeOverriddenByDisablingThreadFixup)
    {
        ASSERT_EQ(STATUS_SUCCESS, set_process_fixup(true));
        ASSERT_EQ(STATUS_SUCCESS, set_fixup(false));

        const auto result = execute(data + 1);

        ASSERT_TRUE(result.reached_return);
        EXPECT_FALSE(result.fault_record.has_value());
        EXPECT_EQ(0u, result.return_value);
        EXPECT_EQ(source_bytes, read_destination(data + 1));
        EXPECT_EQ(patched_code(), read_code());
    }

    TEST_F(AlignmentFaultFixupTest, DisablingProcessFixupDoesNotClearExplicitThreadFixup)
    {
        ASSERT_EQ(STATUS_SUCCESS, set_process_fixup(true));
        ASSERT_EQ(STATUS_SUCCESS, set_fixup(true));
        ASSERT_EQ(STATUS_SUCCESS, set_process_fixup(false));

        const auto result = execute(data + 1);

        ASSERT_TRUE(result.reached_return);
        EXPECT_FALSE(result.fault_record.has_value());
        EXPECT_EQ(0u, result.return_value);
        EXPECT_EQ(source_bytes, read_destination(data + 1));
        EXPECT_EQ(patched_code(), read_code());
    }

    TEST_F(AlignmentFaultFixupTest, NewThreadInheritsProcessFixupEvenWhenProcessDisablesItBeforeExecution)
    {
        ASSERT_EQ(STATUS_SUCCESS, set_process_fixup(true));
        const auto child_handle = emu.process.create_thread(emu.memory, code, 0, 0x10000, 0);
        auto* child = emu.process.threads.get(child_handle);
        ASSERT_NE(nullptr, child);
        ASSERT_EQ(STATUS_SUCCESS, set_process_fixup(false));
        ASSERT_TRUE(emu.activate_thread(emu.vcpu(0), child->id));

        const auto result = execute(data + 1);

        ASSERT_TRUE(result.reached_return);
        EXPECT_FALSE(result.fault_record.has_value());
        EXPECT_EQ(0u, result.return_value);
        EXPECT_EQ(source_bytes, read_destination(data + 1));
        EXPECT_EQ(patched_code(), read_code());
    }

    TEST_F(AlignmentFaultFixupTest, EnabledMisalignedMovdqaStorePatchesReadExecuteCodeAndReturnsFalse)
    {
        ASSERT_EQ(STATUS_SUCCESS, set_fixup(true));

        const auto result = execute(data + 1);

        ASSERT_TRUE(result.reached_return);
        EXPECT_FALSE(result.fault_record.has_value());
        EXPECT_EQ(0u, result.return_value);
        EXPECT_EQ(source_bytes, read_destination(data + 1));
        EXPECT_EQ(patched_code(), read_code());

        const auto repeated = execute(data + 0x21);
        ASSERT_TRUE(repeated.reached_return);
        EXPECT_FALSE(repeated.fault_record.has_value());
        EXPECT_EQ(0u, repeated.return_value);
        EXPECT_EQ(source_bytes, read_destination(data + 0x21));
        EXPECT_EQ(patched_code(), read_code());
    }

    TEST_F(AlignmentFaultFixupTest, EnabledAlignedMovdqaStoreDoesNotPatchCode)
    {
        ASSERT_EQ(STATUS_SUCCESS, set_fixup(true));

        const auto result = execute(data);

        ASSERT_TRUE(result.reached_return);
        EXPECT_FALSE(result.fault_record.has_value());
        EXPECT_EQ(1u, result.return_value);
        EXPECT_EQ(source_bytes, read_destination(data));
        EXPECT_EQ(store_and_check_prefix, read_code());
    }

    TEST_F(AlignmentFaultFixupTest, DisabledMisalignedMovdqaStoreDispatchesAnAccessViolation)
    {
        ASSERT_EQ(STATUS_SUCCESS, set_fixup(false));

        const auto result = execute(data + 1);

        EXPECT_FALSE(result.reached_return);
        ASSERT_TRUE(result.fault_record.has_value());
        ASSERT_TRUE(result.fault_context.has_value());
        EXPECT_EQ(STATUS_ACCESS_VIOLATION, result.fault_record->ExceptionCode);
        EXPECT_EQ(code + store_offset, result.fault_record->ExceptionAddress);
        EXPECT_EQ(code + store_offset, result.fault_context->Rip);
        EXPECT_EQ((std::array<uint8_t, 16>{}), read_destination(data + 1));
        EXPECT_EQ(store_and_check_prefix, read_code());
    }

    TEST_F(AlignmentFaultFixupTest, DisablingBeforeExecutionRestoresTheAlignmentFault)
    {
        ASSERT_EQ(STATUS_SUCCESS, set_fixup(true));
        ASSERT_EQ(STATUS_SUCCESS, set_fixup(false));

        const auto result = execute(data + 1);

        EXPECT_FALSE(result.reached_return);
        ASSERT_TRUE(result.fault_record.has_value());
        EXPECT_EQ(STATUS_ACCESS_VIOLATION, result.fault_record->ExceptionCode);
        EXPECT_EQ(code + store_offset, result.fault_record->ExceptionAddress);
        EXPECT_EQ((std::array<uint8_t, 16>{}), read_destination(data + 1));
        EXPECT_EQ(store_and_check_prefix, read_code());
    }

    TEST_F(AlignmentFaultFixupTest, DisablingAfterFixupPreservesThePatchedInstruction)
    {
        ASSERT_EQ(STATUS_SUCCESS, set_fixup(true));
        ASSERT_TRUE(execute(data + 1).reached_return);
        ASSERT_EQ(patched_code(), read_code());
        ASSERT_EQ(STATUS_SUCCESS, set_fixup(false));

        const auto result = execute(data + 0x21);

        ASSERT_TRUE(result.reached_return);
        EXPECT_FALSE(result.fault_record.has_value());
        EXPECT_EQ(0u, result.return_value);
        EXPECT_EQ(source_bytes, read_destination(data + 0x21));
        EXPECT_EQ(patched_code(), read_code());
    }

    TEST_P(LegacyAlignmentFaultFixupTest, EnabledMisalignedMovePatchesReadExecuteCodeAndTransfersTheVector)
    {
        const auto& move = GetParam();
        std::vector<uint8_t> bytes{0xF3, 0x0F, 0x6F, 0x02};
        bytes.insert(bytes.end(), move.instruction.begin(), move.instruction.end());
        if (move.load)
        {
            const std::array<uint8_t, 4> save_result{0xF3, 0x0F, 0x7F, 0x02};
            bytes.insert(bytes.end(), save_result.begin(), save_result.end());
            emu.memory.write_memory(data + 1, source_bytes.data(), source_bytes.size());
            const std::array<uint8_t, 16> empty_result{};
            emu.memory.write_memory(data + 0x100, empty_result.data(), empty_result.size());
        }
        bytes.push_back(0xC3);
        emu.memory.write_memory(code, bytes.data(), bytes.size());
        auto expected_code = bytes;
        std::ranges::copy(move.patched_instruction, expected_code.begin() + store_offset);
        ASSERT_EQ(STATUS_SUCCESS, set_fixup(true));

        const auto result = execute(data + 1, code);

        ASSERT_TRUE(result.reached_return);
        EXPECT_FALSE(result.fault_record.has_value());
        EXPECT_EQ(source_bytes, read_destination(move.load ? data + 0x100 : data + 1));
        std::vector<uint8_t> actual_code(bytes.size());
        emu.memory.read_memory(code, actual_code.data(), actual_code.size());
        EXPECT_EQ(expected_code, actual_code);
    }

    TEST_P(LegacyAlignmentFaultFixupTest, EnabledFixupIn32BitCodeLeavesTheInstructionUnpatchedAndDispatchesAnAccessViolation)
    {
        const auto& instruction = GetParam().instruction;
        emu.memory.write_memory(code, instruction.data(), instruction.size());
        ASSERT_EQ(STATUS_SUCCESS, set_fixup(true));
        ASSERT_EQ(STATUS_SUCCESS, set_process_fixup(true));
        auto& vcpu = emu.vcpu(0);
        auto& cpu = vcpu.x64_cpu();
        const auto& thread = vcpu.thread();
        cpu.reg(x86_register::rsp, thread.stack_base + thread.stack_size - 0x28);
        cpu.reg(x86_register::rip, code);
        cpu.reg(x86_register::cs, uint16_t{0x23});

        dispatch_general_protection_fault(emu, vcpu);

        ASSERT_EQ(emu.process.ki_user_exception_dispatcher, cpu.reg(x86_register::rax));
        const auto sp = cpu.reg(x86_register::rbx);
        const auto context = emu.memory.read_memory<CONTEXT64>(sp);
        const auto record = emu.memory.read_memory<EMU_EXCEPTION_RECORD<EmulatorTraits<Emu64>>>(sp + exception_record_offset);
        EXPECT_EQ(STATUS_ACCESS_VIOLATION, record.ExceptionCode);
        EXPECT_EQ(code, record.ExceptionAddress);
        ASSERT_EQ(2u, record.NumberParameters);
        EXPECT_EQ(0u, record.ExceptionInformation[0]);
        EXPECT_EQ(~uint64_t{0}, record.ExceptionInformation[1]);
        EXPECT_EQ(code, context.Rip);
        EXPECT_EQ(0x23u, context.SegCs);
        std::vector<uint8_t> actual_code(instruction.size());
        emu.memory.read_memory(code, actual_code.data(), actual_code.size());
        EXPECT_EQ(instruction, actual_code);
    }

    INSTANTIATE_TEST_SUITE_P(
        LegacyMoves, LegacyAlignmentFaultFixupTest,
        testing::Values(
            vector_move_case{"MovdqaLoad", {0x66, 0x0F, 0x6F, 0x01}, {0xF3, 0x0F, 0x6F, 0x01}, true},
            vector_move_case{"MovdqaStore", {0x66, 0x0F, 0x7F, 0x01}, {0xF3, 0x0F, 0x7F, 0x01}, false},
            vector_move_case{"MovapsLoad", {0x0F, 0x28, 0x01}, {0x0F, 0x10, 0x01}, true},
            vector_move_case{"MovapsStore", {0x0F, 0x29, 0x01}, {0x0F, 0x11, 0x01}, false},
            vector_move_case{"MovapdLoad", {0x66, 0x0F, 0x28, 0x01}, {0x66, 0x0F, 0x10, 0x01}, true},
            vector_move_case{"MovapdStore", {0x66, 0x0F, 0x29, 0x01}, {0x66, 0x0F, 0x11, 0x01}, false},
            vector_move_case{"MovdqaStoreSegmentBefore66", {0x2E, 0x66, 0x0F, 0x7F, 0x01}, {0xF3, 0x66, 0x0F, 0x7F, 0x01}, false},
            vector_move_case{"MovdqaStoreSegmentAfter66", {0x66, 0x2E, 0x0F, 0x7F, 0x01}, {0xF3, 0x2E, 0x0F, 0x7F, 0x01}, false},
            vector_move_case{"MovdqaStoreRexBefore66", {0x48, 0x66, 0x0F, 0x7F, 0x01}, {0xF3, 0x66, 0x0F, 0x7F, 0x01}, false},
            vector_move_case{"MovdqaStoreRexAfter66", {0x66, 0x48, 0x0F, 0x7F, 0x01}, {0xF3, 0x48, 0x0F, 0x7F, 0x01}, false},
            vector_move_case{"MovdqaLoadSegmentBefore66", {0x2E, 0x66, 0x0F, 0x6F, 0x01}, {0xF3, 0x66, 0x0F, 0x6F, 0x01}, true}),
        [](const testing::TestParamInfo<vector_move_case>& info) { return info.param.name; });

    TEST_F(AlignmentFaultFixupTest, FixupInformationRequiresExactlyOneByte)
    {
        for (const uint32_t length : {0u, 2u, 4u})
        {
            EXPECT_EQ(STATUS_INFO_LENGTH_MISMATCH, set_fixup_information(data + 0x200, length)) << length;
        }
    }

    TEST_F(AlignmentFaultFixupTest, FixupInformationRejectsUnreadablePointers)
    {
        for (const uint64_t address : {uint64_t{0}, uint64_t{1}})
        {
            EXPECT_EQ(STATUS_ACCESS_VIOLATION, set_fixup_information(address, 1)) << address;
        }
    }

    TEST_F(AlignmentFaultFixupTest, EnabledFixupDoesNotPatchMisalignedVexStores)
    {
        constexpr std::array<uint8_t, 10> query_features{0xB8, 0x01, 0x00, 0x00, 0x00, 0x31, 0xC9, 0x0F, 0xA2, 0xC3};
        const auto probe = code + 0x100;
        emu.memory.write_memory(probe, query_features.data(), query_features.size());
        ASSERT_TRUE(execute(data, probe).reached_return);
        auto& cpu = emu.vcpu(0).x64_cpu();
        constexpr uint32_t avx_and_osxsave = (1u << 28) | (1u << 27);
        if ((cpu.reg<uint32_t>(x86_register::ecx) & avx_and_osxsave) != avx_and_osxsave)
        {
            GTEST_SKIP() << "Guest CPUID does not advertise enabled AVX";
        }

        constexpr std::array<uint8_t, 6> query_xcr0{0x31, 0xC9, 0x0F, 0x01, 0xD0, 0xC3};
        emu.memory.write_memory(probe, query_xcr0.data(), query_xcr0.size());
        ASSERT_TRUE(execute(data, probe).reached_return);
        if ((cpu.reg<uint32_t>(x86_register::eax) & 6u) != 6u)
        {
            GTEST_SKIP() << "Guest XCR0 does not enable SSE and AVX state";
        }
        ASSERT_EQ(STATUS_SUCCESS, set_fixup(true));

        constexpr std::array<std::array<uint8_t, 5>, 3> instructions{{
            {0xC5, 0xF9, 0x7F, 0x01, 0xC3},
            {0xC5, 0xF8, 0x29, 0x01, 0xC3},
            {0xC5, 0xF9, 0x29, 0x01, 0xC3},
        }};
        for (size_t index = 0; index < instructions.size(); ++index)
        {
            SCOPED_TRACE(index);
            const auto entry = code + 0x200 + index * 0x10;
            const auto& bytes = instructions[index];
            emu.memory.write_memory(entry, bytes.data(), bytes.size());

            const auto result = execute(data + 1, entry);

            EXPECT_FALSE(result.reached_return);
            ASSERT_TRUE(result.fault_record.has_value());
            EXPECT_EQ(STATUS_ACCESS_VIOLATION, result.fault_record->ExceptionCode);
            EXPECT_EQ(entry, result.fault_record->ExceptionAddress);
            EXPECT_EQ((std::array<uint8_t, 16>{}), read_destination(data + 1));
            std::array<uint8_t, 5> actual_code{};
            emu.memory.read_memory(entry, actual_code.data(), actual_code.size());
            EXPECT_EQ(bytes, actual_code);
        }
    }
}

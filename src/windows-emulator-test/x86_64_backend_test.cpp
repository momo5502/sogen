#include <backend_selection.hpp>
#include <memory_manager.hpp>

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <utility>
#include <vector>

namespace sogen::test
{
    namespace
    {
        constexpr uint64_t high_test_offset = 0x140000000ull;

        // The reservation has to cover the highest address any test uses, and one of them sits 5GB past the base.
        // A host whose size_t is 32 bits cannot ask for that, so there it reserves what the other tests need and
        // that one test skips.
#if SIZE_MAX > 0xFFFFFFFFull
        constexpr bool host_reaches_high_addresses = true;
        constexpr size_t test_range_size = static_cast<size_t>(high_test_offset) + 0x10000;
#else
        constexpr bool host_reaches_high_addresses = false;
        constexpr size_t test_range_size = 0x70000;
#endif

#if defined(__x86_64__) || defined(_M_X64)
        constexpr bool host_is_x86_64 = true;
#else
        constexpr bool host_is_x86_64 = false;
#endif

        // Backends that place guest memory at its host address only accept some ranges, so the memory manager picks
        // one large enough for every test and gives it back for the tests to allocate inside.
        uint64_t find_test_range(memory_manager& memory)
        {
            const auto base = memory.allocate_memory(test_range_size, memory_permission::read_write, true);
            if (!base || !memory.release_memory(base, 0))
            {
                throw std::runtime_error("No guest range for the backend tests");
            }

            return base;
        }

        class X8664BackendTest : public testing::Test
        {
          protected:
            std::unique_ptr<x86_64_emulator> machine = create_x86_64_emulator_from_environment();
            memory_manager memory{*machine};
            const uint64_t base_address = find_test_range(memory);
            const uint64_t code_address = base_address + 0x10000;
            const uint64_t data_address = base_address + 0x20000;
            const uint64_t stack_address = base_address + 0x30000;
            static constexpr uint64_t stack_size = 0x10000;
            const uint64_t read_only_address = base_address + 0x40000;
            const uint64_t no_execute_address = base_address + 0x50000;
            const uint64_t unmapped_address = base_address + 0x60000;

            void SetUp() override
            {
                ASSERT_TRUE(memory.allocate_memory(code_address, 0x1000, memory_permission::read_exec));
                ASSERT_TRUE(memory.allocate_memory(data_address, 0x1000, memory_permission::read_write));
                // Backends that run the guest on the host CPU take its faults on its stack, with the host's whole
                // extended state (several KiB with AVX-512).
                ASSERT_TRUE(memory.allocate_memory(stack_address, stack_size, memory_permission::read_write));
                machine->reg(x86_register::rip, code_address);
                machine->reg(x86_register::rsp, stack_address + stack_size - 0x10);
            }

            template <size_t N>
            void load_code(const std::array<uint8_t, N>& code)
            {
                machine->write_memory(code_address, code.data(), code.size());
            }

            struct reported_fault
            {
                uint64_t address;
                uint64_t rip;
                bool operator==(const reported_fault&) const = default;
            };

            std::vector<reported_fault> writes_to_read_only_pages()
            {
                std::vector<reported_fault> faults{};
                machine->hook_memory_violation([&](cpu_interface& raw, const uint64_t address, size_t, const memory_operation operation,
                                                   const memory_violation_type type) {
                    auto& cpu = dynamic_cast<x86_64_cpu&>(raw);
                    const auto rip = cpu.read_instruction_pointer();
                    EXPECT_EQ(operation, memory_operation::write);
                    EXPECT_EQ(type, memory_violation_type::protection);
                    faults.push_back({.address = address, .rip = rip});
                    cpu.reg(x86_register::rip, rip + (machine->read_memory<uint8_t>(rip) == 0x0F ? 3 : 4));
                    return memory_violation_continuation::resume;
                });
                stop_on_syscall();
                EXPECT_TRUE(run_to_syscall());
                return faults;
            }

            bool syscall_reached{};

            void stop_on_syscall()
            {
                machine->hook_instruction(x86_hookable_instructions::syscall, [this](cpu_interface& cpu, uint64_t) {
                    this->syscall_reached = true;
                    cpu.stop();
                    return instruction_hook_continuation::skip_instruction;
                });
            }

            // A violation hook that moves the instruction pointer ends the run on some backends.
            bool run_to_syscall()
            {
                this->syscall_reached = false;
                for (int runs = 0; !this->syscall_reached && runs < 8; ++runs)
                {
                    machine->start();
                }

                return this->syscall_reached;
            }
        };
    }

    TEST_F(X8664BackendTest, SyscallHookResultsAreVisibleAndExecutionContinuesAfterTheInstruction)
    {
        // mov eax, 0x2C; syscall; mov [rbx], rax; mov eax, 7; syscall
        load_code(
            std::array<uint8_t, 17>{0xB8, 0x2C, 0x00, 0x00, 0x00, 0x0F, 0x05, 0x48, 0x89, 0x03, 0xB8, 0x07, 0x00, 0x00, 0x00, 0x0F, 0x05});
        machine->reg(x86_register::rbx, data_address);
        machine->reg(x86_register::r12, 0x1234u);
        std::vector<uint64_t> services{};
        machine->hook_instruction(x86_hookable_instructions::syscall, [&](cpu_interface& raw, uint64_t) {
            auto& cpu = dynamic_cast<x86_64_cpu&>(raw);
            EXPECT_EQ(cpu.index(), 0u);
            EXPECT_EQ(cpu.reg(x86_register::r12), 0x1234u);
            services.push_back(cpu.reg<uint32_t>(x86_register::eax));
            if (services.size() == 1)
            {
                cpu.reg(x86_register::rax, 100);
            }
            else
            {
                cpu.stop();
            }
            return instruction_hook_continuation::skip_instruction;
        });

        machine->start();
        EXPECT_EQ(services, (std::vector<uint64_t>{0x2C, 7}));
        EXPECT_EQ(machine->read_memory<uint64_t>(data_address), 100u);
        EXPECT_EQ(machine->read_instruction_pointer(), code_address + 17);
    }

    TEST_F(X8664BackendTest, FinalizedInstructionPointerRetriggersTheSyscallAndAStoppedCpuRestarts)
    {
        const auto backend = get_x86_64_emulator_backend_from_environment();
        if (backend == backend_type::fex || backend == backend_type::icicle)
        {
            GTEST_SKIP() << "The " << machine->get_name() << " backend advances past a syscall whatever its hook returns";
        }

        // mov eax, 7; syscall; mov eax, 9; syscall
        load_code(std::array<uint8_t, 14>{0xB8, 0x07, 0x00, 0x00, 0x00, 0x0F, 0x05, 0xB8, 0x09, 0x00, 0x00, 0x00, 0x0F, 0x05});
        int calls{};
        auto* hook = machine->hook_instruction(x86_hookable_instructions::syscall, [&](cpu_interface& raw, uint64_t) {
            auto& cpu = dynamic_cast<x86_64_cpu&>(raw);
            ++calls;
            EXPECT_EQ(cpu.reg<uint32_t>(x86_register::eax), calls <= 2 ? 7u : 9u);
            if (calls == 1)
            {
                return instruction_hook_continuation::finalized_instruction_pointer;
            }
            cpu.stop();
            return instruction_hook_continuation::skip_instruction;
        });
        machine->start();
        EXPECT_EQ(calls, 2);
        EXPECT_EQ(machine->read_instruction_pointer(), code_address + 7);
        machine->start();
        EXPECT_EQ(calls, 3);
        EXPECT_EQ(machine->read_instruction_pointer(), code_address + 14);
        machine->delete_hook(hook);
    }

    TEST(X8664BackendStateTest, TheX87InstructionPointerMovesBetweenVcpusAsAGuestAddress)
    {
        std::unique_ptr<x86_64_emulator> pair{};
        try
        {
            pair = create_x86_64_emulator_from_environment(2);
        }
        catch (const std::invalid_argument& e)
        {
            GTEST_SKIP() << e.what();
        }

        memory_manager memory{*pair};
        const auto code = memory.allocate_memory(0x1000, memory_permission::read_exec);
        const auto data = memory.allocate_memory(0x4000, memory_permission::read_write);
        ASSERT_NE(0u, code);
        ASSERT_NE(0u, data);
        constexpr std::array<uint8_t, 8> load_and_save{0xD9, 0xE8, 0x48, 0x0F, 0xAE, 0x07, 0x0F, 0x05};
        constexpr std::array<uint8_t, 10> save{0x48, 0x0F, 0xAE, 0x87, 0x00, 0x02, 0x00, 0x00, 0x0F, 0x05};
        constexpr uint64_t second_routine = 0x100;
        constexpr uint64_t second_save_area = 0x200;
        constexpr uint64_t fxsave_fip_offset = 8;
        pair->write_memory(code, load_and_save.data(), load_and_save.size());
        pair->write_memory(code + second_routine, save.data(), save.size());
        pair->hook_instruction(x86_hookable_instructions::syscall, [](cpu_interface& cpu, uint64_t) {
            cpu.stop();
            return instruction_hook_continuation::skip_instruction;
        });

        auto& first = pair->get_cpu(0);
        first.reg(x86_register::rip, code);
        first.reg(x86_register::rsp, data + 0x1FF0);
        first.reg(x86_register::rdi, data);
        first.start();

        if (pair->read_memory<uint64_t>(data + fxsave_fip_offset) == 0)
        {
            GTEST_SKIP() << "The host saves no x87 instruction pointer without a pending exception";
        }

        auto& second = pair->get_cpu(1);
        second.restore_registers(first.save_registers());
        second.reg(x86_register::rip, code + second_routine);
        second.reg(x86_register::rsp, data + 0x3FF0);
        second.start();

        EXPECT_EQ(pair->read_memory<uint64_t>(data + second_save_area + fxsave_fip_offset), code);
    }

    TEST_F(X8664BackendTest, XsaveAndXrstorRestoreSseRegisters)
    {
        const std::array<uint64_t, 2> value{0x0123456789ABCDEF, 0xFEDCBA9876543210};
        machine->write_memory(data_address, value.data(), sizeof(value));
        machine->reg(x86_register::rbx, data_address);
        machine->reg(x86_register::rsi, data_address + 0x100);
        machine->reg(x86_register::rdi, data_address + 0x800);
        // Read XCR0, save XMM0, clear it, then restore it from the guest's aligned XSAVE area.
        load_code(std::array<uint8_t, 40>{
            0x31, 0xC9, 0x0F, 0x01, 0xD0, 0x89, 0x07, 0xF3, 0x0F, 0x6F, 0x03, 0xB8, 0x03, 0x00, 0x00, 0x00, 0x31, 0xD2, 0x0F, 0xAE,
            0x26, 0x66, 0x0F, 0xEF, 0xC0, 0xB8, 0x03, 0x00, 0x00, 0x00, 0x0F, 0xAE, 0x2E, 0xF3, 0x0F, 0x7F, 0x47, 0x10, 0x0F, 0x05,
        });
        stop_on_syscall();

        machine->start();

        EXPECT_EQ(machine->read_instruction_pointer(), code_address + 40);
        EXPECT_EQ(machine->read_memory<uint32_t>(data_address + 0x800) & 3u, 3u);
        EXPECT_EQ(machine->read_memory<uint64_t>(data_address + 0x810), value[0]);
        EXPECT_EQ(machine->read_memory<uint64_t>(data_address + 0x818), value[1]);
    }

    TEST_F(X8664BackendTest, CpuidHookSuppliesTheResult)
    {
        // mov eax, 0x40000000; cpuid; mov [rdi], rax; mov [rdi+8], rbx; syscall
        load_code(std::array<uint8_t, 16>{0xB8, 0x00, 0x00, 0x00, 0x40, 0x0F, 0xA2, 0x48, 0x89, 0x07, 0x48, 0x89, 0x5F, 0x08, 0x0F, 0x05});
        machine->reg(x86_register::rdi, data_address);
        const auto* hook = machine->hook_instruction(x86_hookable_instructions::cpuid, [](cpu_interface& raw, uint64_t) {
            auto& cpu = dynamic_cast<x86_64_cpu&>(raw);
            EXPECT_EQ(cpu.reg<uint32_t>(x86_register::eax), 0x40000000u);
            cpu.reg(x86_register::rax, 0x11u);
            cpu.reg(x86_register::rbx, 0x22u);
            cpu.reg(x86_register::rcx, 0x33u);
            cpu.reg(x86_register::rdx, 0x44u);
            return instruction_hook_continuation::skip_instruction;
        });
        if (!hook)
        {
            GTEST_SKIP() << "The " << machine->get_name() << " backend cannot hook cpuid";
        }
        stop_on_syscall();

        machine->start();
        EXPECT_EQ(machine->read_memory<uint64_t>(data_address), 0x11u);
        EXPECT_EQ(machine->read_memory<uint64_t>(data_address + 8), 0x22u);
    }

    TEST_F(X8664BackendTest, CpuidReportsBasicLeavesAndSse2)
    {
        if (!host_is_x86_64 && get_x86_64_emulator_backend_from_environment() == backend_type::icicle)
        {
            GTEST_SKIP() << "The " << machine->get_name() << " backend only describes the host processor on x86-64 hosts";
        }

        constexpr uint32_t sse2 = 1u << 26;
        // xor ecx, ecx; xor eax, eax; cpuid; mov r8d, eax; mov eax, 1; xor ecx, ecx; cpuid; mov r9d, edx; syscall
        load_code(std::array<uint8_t, 24>{0x31, 0xC9, 0x31, 0xC0, 0x0F, 0xA2, 0x41, 0x89, 0xC0, 0xB8, 0x01, 0x00,
                                          0x00, 0x00, 0x31, 0xC9, 0x0F, 0xA2, 0x41, 0x89, 0xD1, 0x0F, 0x05, 0x90});
        stop_on_syscall();

        machine->start();
        EXPECT_GE(machine->reg<uint32_t>(x86_register::r8d), 1u);
        EXPECT_EQ(machine->reg<uint32_t>(x86_register::r9d) & sse2, sse2);
    }

    // Guest code picks a path by the CPUID feature bits, so every extension a backend advertises has to run.
    TEST_F(X8664BackendTest, AdvertisedExtensionsRun)
    {
        struct extension
        {
            const char* name;
            bool leaf_7;
            uint32_t bit;
            std::vector<uint8_t> code;
        };

        const std::vector<extension> extensions{
            {"SSE3", false, 0, {0xF2, 0x0F, 0xF0, 0x07}},                  // lddqu xmm0, [rdi]
            {"PCLMULQDQ", false, 1, {0x66, 0x0F, 0x3A, 0x44, 0xC1, 0x00}}, // pclmulqdq xmm0, xmm1, 0
            {"SSSE3", false, 9, {0x66, 0x0F, 0x38, 0x00, 0xC1}},           // pshufb xmm0, xmm1
            {"SSE4.1", false, 19, {0x66, 0x0F, 0x38, 0x30, 0xC1}},         // pmovzxbw xmm0, xmm1
            {"SSE4.2", false, 20, {0xF2, 0x0F, 0x38, 0xF1, 0xC1}},         // crc32 eax, ecx
            {"MOVBE", false, 22, {0x0F, 0x38, 0xF0, 0x07}},                // movbe eax, [rdi]
            {"POPCNT", false, 23, {0xF3, 0x0F, 0xB8, 0xC1}},               // popcnt eax, ecx
            {"AES", false, 25, {0x66, 0x0F, 0x38, 0xDC, 0xC1}},            // aesenc xmm0, xmm1
            {"RDRAND", false, 30, {0x0F, 0xC7, 0xF0}},                     // rdrand eax
            {"BMI1", true, 3, {0xC4, 0xE2, 0x70, 0xF2, 0xC2}},             // andn eax, ecx, edx
            {"BMI2", true, 8, {0xC4, 0xE2, 0x71, 0xF7, 0xC2}},             // shlx eax, edx, ecx
            {"RDSEED", true, 18, {0x0F, 0xC7, 0xF8}},                      // rdseed eax
            {"ADX", true, 19, {0x66, 0x0F, 0x38, 0xF6, 0xC1}},             // adcx eax, ecx
            {"SHA", true, 29, {0x0F, 0x38, 0xC9, 0xC1}},                   // sha1msg1 xmm0, xmm1
        };

        constexpr uint64_t routines = 0x100;
        constexpr uint64_t routine_size = 0x20;
        for (size_t i = 0; i < extensions.size(); ++i)
        {
            auto code = extensions[i].code;
            code.insert(code.end(), {0x0F, 0x05}); // syscall
            machine->write_memory(code_address + routines + routine_size * i, code.data(), code.size());
        }

        // xor ecx, ecx; xor eax, eax; cpuid; mov r10d, eax; mov eax, 1; xor ecx, ecx; cpuid; mov r8d, ecx;
        // mov eax, 7; xor ecx, ecx; cpuid; mov r9d, ebx; syscall
        load_code(std::array<uint8_t, 35>{0x31, 0xC9, 0x31, 0xC0, 0x0F, 0xA2, 0x41, 0x89, 0xC2, 0xB8, 0x01, 0x00,
                                          0x00, 0x00, 0x31, 0xC9, 0x0F, 0xA2, 0x41, 0x89, 0xC8, 0xB8, 0x07, 0x00,
                                          0x00, 0x00, 0x31, 0xC9, 0x0F, 0xA2, 0x41, 0x89, 0xD9, 0x0F, 0x05});
        stop_on_syscall();

        machine->start();
        const auto leaf_1_ecx = machine->reg<uint32_t>(x86_register::r8d);
        const auto leaf_7_ebx = machine->reg<uint32_t>(x86_register::r10d) >= 7 ? machine->reg<uint32_t>(x86_register::r9d) : 0;

        for (size_t i = 0; i < extensions.size(); ++i)
        {
            const auto& extension = extensions[i];
            if (((extension.leaf_7 ? leaf_7_ebx : leaf_1_ecx) & (1u << extension.bit)) == 0)
            {
                continue;
            }

            machine->reg(x86_register::rip, code_address + routines + routine_size * i);
            machine->reg(x86_register::rdi, data_address);
            this->syscall_reached = false;
            EXPECT_NO_THROW(machine->start()) << extension.name;
            EXPECT_TRUE(this->syscall_reached) << extension.name;
        }
    }

    TEST_F(X8664BackendTest, TimestampCounterHooksSupplyTheCounter)
    {
        // rdtsc; mov r8d, eax; mov r9d, edx; rdtscp; mov r10d, ecx; syscall
        load_code(std::array<uint8_t, 19>{0x0F, 0x31, 0x41, 0x89, 0xC0, 0x41, 0x89, 0xD1, 0x0F, 0x01, 0xF9, 0x41, 0x89, 0xCA, 0x0F, 0x05,
                                          0x90, 0x90, 0x90});
        const auto* rdtsc = machine->hook_instruction(x86_hookable_instructions::rdtsc, [](cpu_interface& raw, uint64_t) {
            auto& cpu = dynamic_cast<x86_64_cpu&>(raw);
            cpu.reg(x86_register::rax, 0x11111111u);
            cpu.reg(x86_register::rdx, 0x22222222u);
            return instruction_hook_continuation::skip_instruction;
        });
        const auto* rdtscp = machine->hook_instruction(x86_hookable_instructions::rdtscp, [](cpu_interface& raw, uint64_t) {
            auto& cpu = dynamic_cast<x86_64_cpu&>(raw);
            cpu.reg(x86_register::rax, 0x33333333u);
            cpu.reg(x86_register::rdx, 0x44444444u);
            cpu.reg(x86_register::rcx, 5u);
            return instruction_hook_continuation::skip_instruction;
        });
        if (!rdtsc || !rdtscp)
        {
            GTEST_SKIP() << "The " << machine->get_name() << " backend cannot hook the timestamp counter";
        }
        stop_on_syscall();

        machine->start();
        EXPECT_EQ(machine->reg<uint32_t>(x86_register::r8d), 0x11111111u);
        EXPECT_EQ(machine->reg<uint32_t>(x86_register::r9d), 0x22222222u);
        EXPECT_EQ(machine->reg<uint32_t>(x86_register::eax), 0x33333333u);
        EXPECT_EQ(machine->reg<uint32_t>(x86_register::edx), 0x44444444u);
        EXPECT_EQ(machine->reg<uint32_t>(x86_register::r10d), 5u);
    }

    TEST_F(X8664BackendTest, BreakpointsAndSoftwareInterruptsReachTheInterruptHook)
    {
        // int3; int 0x29; mov eax, 1; syscall
        load_code(std::array<uint8_t, 10>{0xCC, 0xCD, 0x29, 0xB8, 0x01, 0x00, 0x00, 0x00, 0x0F, 0x05});
        std::vector<int> interrupts{};
        // Backends disagree on whether rip is left at the instruction or after it, so the hook moves it explicitly.
        machine->hook_interrupt([&](cpu_interface& raw, const int interrupt) {
            interrupts.push_back(interrupt);
            dynamic_cast<x86_64_cpu&>(raw).reg(x86_register::rip, code_address + (interrupt == 3 ? 1 : 3));
        });
        stop_on_syscall();

        machine->start();
        EXPECT_EQ(interrupts, (std::vector<int>{3, 0x29}));
        EXPECT_EQ(machine->reg<uint32_t>(x86_register::eax), 1u);
    }

    TEST_F(X8664BackendTest, Ud2ReachesTheInvalidInstructionHook)
    {
        // ud2; mov eax, 5; syscall
        load_code(std::array<uint8_t, 9>{0x0F, 0x0B, 0xB8, 0x05, 0x00, 0x00, 0x00, 0x0F, 0x05});
        int invalid{};
        const auto* hook = machine->hook_instruction(x86_hookable_instructions::invalid, [&](cpu_interface& raw, uint64_t) {
            auto& cpu = dynamic_cast<x86_64_cpu&>(raw);
            ++invalid;
            EXPECT_EQ(cpu.read_instruction_pointer(), code_address);
            cpu.reg(x86_register::rip, code_address + 2);
            return instruction_hook_continuation::skip_instruction;
        });
        if (!hook)
        {
            GTEST_SKIP() << "The " << machine->get_name() << " backend cannot hook invalid instructions";
        }
        stop_on_syscall();

        machine->start();
        EXPECT_EQ(invalid, 1);
        EXPECT_EQ(machine->reg<uint32_t>(x86_register::eax), 5u);
    }

    TEST_F(X8664BackendTest, MemoryFaultsReachTheViolationHookAtTheFaultingInstruction)
    {
        ASSERT_TRUE(memory.allocate_memory(read_only_address, 0x1000, memory_permission::read));
        ASSERT_TRUE(memory.allocate_memory(no_execute_address, 0x1000, memory_permission::read_write));
        // mov rax, [rcx]; mov [rdx], rax; call r8; mov eax, 9; syscall
        load_code(std::array<uint8_t, 16>{0x48, 0x8B, 0x01, 0x48, 0x89, 0x02, 0x41, 0xFF, 0xD0, 0xB8, 0x09, 0x00, 0x00, 0x00, 0x0F, 0x05});
        machine->reg(x86_register::rcx, unmapped_address + 8);
        machine->reg(x86_register::rdx, read_only_address);
        machine->reg(x86_register::r8, no_execute_address);

        struct fault
        {
            uint64_t address;
            uint64_t rip;
            memory_operation operation;
            memory_violation_type type;
            bool operator==(const fault&) const = default;
        };

        std::vector<fault> faults{};
        machine->hook_memory_violation(
            [&](cpu_interface& raw, const uint64_t address, size_t, const memory_operation operation, const memory_violation_type type) {
                auto& cpu = dynamic_cast<x86_64_cpu&>(raw);
                const auto rip = cpu.read_instruction_pointer();
                faults.push_back({.address = address, .rip = rip, .operation = operation, .type = type});
                if (operation == memory_operation::exec)
                {
                    // Return from the faulting call.
                    const auto sp = cpu.reg(x86_register::rsp);
                    cpu.reg(x86_register::rip, cpu.read_memory<uint64_t>(sp));
                    cpu.reg(x86_register::rsp, sp + 8);
                }
                else
                {
                    cpu.reg(x86_register::rip, rip + 3);
                }
                return memory_violation_continuation::resume;
            });
        bool done{};
        machine->hook_instruction(x86_hookable_instructions::syscall, [&](cpu_interface& cpu, uint64_t) {
            done = true;
            cpu.stop();
            return instruction_hook_continuation::skip_instruction;
        });

        for (int runs = 0; !done && runs < 8; ++runs)
        {
            machine->start();
        }
        ASSERT_TRUE(done);
        const std::vector<fault> expected{
            {.address = unmapped_address + 8,
             .rip = code_address,
             .operation = memory_operation::read,
             .type = memory_violation_type::unmapped},
            {.address = read_only_address,
             .rip = code_address + 3,
             .operation = memory_operation::write,
             .type = memory_violation_type::protection},
            {.address = no_execute_address,
             .rip = no_execute_address,
             .operation = memory_operation::exec,
             .type = memory_violation_type::protection},
        };
        EXPECT_EQ(faults, expected);
        EXPECT_EQ(machine->reg<uint32_t>(x86_register::eax), 9u);
    }

    TEST_F(X8664BackendTest, VectorStoresToReadOnlyPagesAreReportedAsWrites)
    {
        ASSERT_TRUE(memory.allocate_memory(read_only_address, 0x1000, memory_permission::read));
        // movups [rdx], xmm0; mov eax, 9; syscall
        load_code(std::array<uint8_t, 10>{0x0F, 0x11, 0x02, 0xB8, 0x09, 0x00, 0x00, 0x00, 0x0F, 0x05});
        machine->reg(x86_register::rdx, read_only_address);

        EXPECT_EQ(this->writes_to_read_only_pages(), (std::vector<reported_fault>{{.address = read_only_address, .rip = code_address}}));
    }

    TEST_F(X8664BackendTest, StackStoresToReadOnlyPagesAreReportedAsWrites)
    {
        if (!machine->reports_faults_without_a_writable_stack())
        {
            GTEST_SKIP() << "The " << machine->get_name() << " backend cannot report a fault without a writable stack";
        }

        ASSERT_TRUE(memory.allocate_memory(read_only_address, 0x1000, memory_permission::read));
        // mov [rsp], rax; mov eax, 9; syscall
        load_code(std::array<uint8_t, 11>{0x48, 0x89, 0x04, 0x24, 0xB8, 0x09, 0x00, 0x00, 0x00, 0x0F, 0x05});
        machine->reg(x86_register::rsp, read_only_address + 0x100);

        EXPECT_EQ(this->writes_to_read_only_pages(),
                  (std::vector<reported_fault>{{.address = read_only_address + 0x100, .rip = code_address}}));
    }

    TEST_F(X8664BackendTest, APageMadeWritableTakesAWriteFromAVcpuThatReadItWhileReadOnly)
    {
        // mov al, [rbx]; syscall; mov byte ptr [rbx], 1; syscall
        load_code(std::array<uint8_t, 9>{0x8A, 0x03, 0x0F, 0x05, 0xC6, 0x03, 0x01, 0x0F, 0x05});
        machine->reg(x86_register::rbx, data_address);
        stop_on_syscall();
        size_t faults{};
        machine->hook_memory_violation([&](cpu_interface& cpu, uint64_t, size_t, memory_operation, memory_violation_type) {
            ++faults;
            cpu.stop();
            return memory_violation_continuation::stop;
        });

        ASSERT_TRUE(memory.protect_memory(data_address, 0x1000, memory_permission::read));
        machine->start();
        ASSERT_TRUE(memory.protect_memory(data_address, 0x1000, memory_permission::read_write));
        machine->start();
        EXPECT_EQ(faults, 0u);
        EXPECT_EQ(machine->read_memory<uint64_t>(data_address), 1u);
    }

    TEST_F(X8664BackendTest, AWriteAfterThePageIsReadOnlyAgainFaults)
    {
        // mov byte ptr [rbx], 1; syscall; mov byte ptr [rbx], 2; syscall
        load_code(std::array<uint8_t, 10>{0xC6, 0x03, 0x01, 0x0F, 0x05, 0xC6, 0x03, 0x02, 0x0F, 0x05});
        machine->reg(x86_register::rbx, data_address);
        stop_on_syscall();

        struct fault
        {
            uint64_t address;
            memory_operation operation;
            memory_violation_type type;
            bool operator==(const fault&) const = default;
        };

        std::vector<fault> faults{};
        machine->hook_memory_violation(
            [&](cpu_interface& raw, const uint64_t address, size_t, const memory_operation operation, const memory_violation_type type) {
                faults.push_back({.address = address, .operation = operation, .type = type});
                auto& cpu = dynamic_cast<x86_64_cpu&>(raw);
                cpu.reg(x86_register::rip, cpu.read_instruction_pointer() + 3);
                return memory_violation_continuation::resume;
            });

        const std::vector<fault> expected{
            {.address = data_address, .operation = memory_operation::write, .type = memory_violation_type::protection}};
        constexpr uint64_t cleared{};
        for (int round = 0; round < 3; ++round)
        {
            faults.clear();
            machine->write_memory(data_address, &cleared, sizeof(cleared));
            ASSERT_TRUE(memory.protect_memory(data_address, 0x1000, memory_permission::read));
            ASSERT_TRUE(memory.protect_memory(data_address, 0x1000, memory_permission::read_write));
            machine->reg(x86_register::rip, code_address);
            ASSERT_TRUE(run_to_syscall());
            EXPECT_EQ(machine->read_memory<uint64_t>(data_address), 1u) << "round " << round;
            ASSERT_TRUE(memory.protect_memory(data_address, 0x1000, memory_permission::read));
            ASSERT_TRUE(run_to_syscall());
            EXPECT_EQ(faults, expected) << "round " << round;
            EXPECT_EQ(machine->read_memory<uint64_t>(data_address), 1u) << "round " << round;
        }
    }

    TEST_F(X8664BackendTest, ReadWriteCodeFaultsWhenRunUntilMadeExecutable)
    {
        constexpr std::array<uint8_t, 1> ret{0xC3};
        ASSERT_TRUE(memory.allocate_memory(no_execute_address, 0x1000, memory_permission::read_exec));
        machine->write_memory(no_execute_address, ret.data(), ret.size());
        // call r8; syscall
        load_code(std::array<uint8_t, 5>{0x41, 0xFF, 0xD0, 0x0F, 0x05});
        machine->reg(x86_register::r8, no_execute_address);
        stop_on_syscall();
        std::vector<std::pair<uint64_t, memory_operation>> faults{};
        machine->hook_memory_violation(
            [&](cpu_interface& raw, const uint64_t address, size_t, const memory_operation operation, memory_violation_type) {
                faults.emplace_back(address, operation);
                auto& cpu = dynamic_cast<x86_64_cpu&>(raw);
                const auto sp = cpu.reg(x86_register::rsp);
                cpu.reg(x86_register::rip, cpu.read_memory<uint64_t>(sp));
                cpu.reg(x86_register::rsp, sp + 8);
                return memory_violation_continuation::resume;
            });

        ASSERT_TRUE(memory.protect_memory(no_execute_address, 0x1000, memory_permission::read_write));
        ASSERT_TRUE(run_to_syscall());
        EXPECT_EQ(faults, (std::vector<std::pair<uint64_t, memory_operation>>{{no_execute_address, memory_operation::exec}}));

        faults.clear();
        ASSERT_TRUE(memory.protect_memory(no_execute_address, 0x1000, memory_permission::read_exec));
        machine->reg(x86_register::rip, code_address);
        ASSERT_TRUE(run_to_syscall());
        EXPECT_TRUE(faults.empty());
        EXPECT_EQ(machine->read_instruction_pointer(), code_address + 5);
    }

    TEST_F(X8664BackendTest, ExecutionRangeHooksSeeEachInstructionOnceAndCanBeRemoved)
    {
        // mov eax, 1; add eax, 1; add eax, 1; syscall
        load_code(std::array<uint8_t, 13>{0xB8, 0x01, 0x00, 0x00, 0x00, 0x83, 0xC0, 0x01, 0x83, 0xC0, 0x01, 0x0F, 0x05});
        std::vector<uint64_t> executed{};
        emulator_hook* hook{};
        hook = machine->hook_memory_range_execution(code_address + 5, 6, [&](cpu_interface&, const uint64_t address) {
            executed.push_back(address);
            if (executed.size() == 2)
            {
                machine->delete_hook(hook);
            }
        });
        stop_on_syscall();

        machine->start();
        EXPECT_EQ(executed, (std::vector<uint64_t>{code_address + 5, code_address + 8}));
        EXPECT_EQ(machine->reg<uint32_t>(x86_register::eax), 3u);

        executed.clear();
        machine->reg(x86_register::rip, code_address);
        machine->start();
        EXPECT_TRUE(executed.empty());
        EXPECT_EQ(machine->reg<uint32_t>(x86_register::eax), 3u);
    }

    TEST_F(X8664BackendTest, ExecutionHooksPreserveFlagsBetweenInstructions)
    {
        // sub rdx, rcx; jb +7; mov eax, 1; syscall; mov eax, 2; syscall
        load_code(std::array<uint8_t, 20>{0x48, 0x2B, 0xD1, 0x72, 0x07, 0xB8, 0x01, 0x00, 0x00, 0x00,
                                          0x0F, 0x05, 0xB8, 0x02, 0x00, 0x00, 0x00, 0x0F, 0x05, 0x90});
        bool stop_at_branch{};
        machine->hook_memory_execution([&](cpu_interface& cpu, const uint64_t address) {
            if (stop_at_branch && address == code_address + 3)
            {
                stop_at_branch = false;
                cpu.stop();
            }
        });
        stop_on_syscall();

        for (const auto& [destination, source, expected] : {std::tuple{5u, 3u, 1u}, std::tuple{3u, 5u, 2u}})
        {
            for (const bool stop : {false, true})
            {
                machine->reg(x86_register::rip, code_address);
                machine->reg(x86_register::rdx, uint64_t{destination});
                machine->reg(x86_register::rcx, uint64_t{source});
                stop_at_branch = stop;
                machine->start();
                if (stop)
                {
                    EXPECT_EQ(machine->read_instruction_pointer(), code_address + 3);
                    machine->reg(x86_register::eflags, machine->reg<uint32_t>(x86_register::eflags));
                    machine->start();
                }
                EXPECT_EQ(machine->reg<uint32_t>(x86_register::eax), expected);
            }
        }
    }

    TEST_F(X8664BackendTest, ExecutionHooksKeepRepeatedVectorOperationsIntact)
    {
        // pcmpeqb xmm0, xmm0; pmovmskb eax, xmm0; pmovmskb edx, xmm0; syscall
        load_code(std::array<uint8_t, 14>{0x66, 0x0F, 0x74, 0xC0, 0x66, 0x0F, 0xD7, 0xC0, 0x66, 0x0F, 0xD7, 0xD0, 0x0F, 0x05});
        machine->hook_memory_execution([](cpu_interface&, uint64_t) {});
        stop_on_syscall();

        machine->start();
        EXPECT_EQ(machine->reg<uint32_t>(x86_register::eax), 0xFFFFu);
        EXPECT_EQ(machine->reg<uint32_t>(x86_register::edx), 0xFFFFu);
    }

    TEST_F(X8664BackendTest, DivisionReadsAMemoryDivisor)
    {
        // xor edx, edx; div qword ptr [rcx]; mov r8, rax; mov r9, rdx; mov rax, -7; cqo; idiv qword ptr [rcx]; syscall
        load_code(std::array<uint8_t, 27>{0x31, 0xD2, 0x48, 0xF7, 0x31, 0x49, 0x89, 0xC0, 0x49, 0x89, 0xD1, 0x48, 0xC7, 0xC0,
                                          0xF9, 0xFF, 0xFF, 0xFF, 0x48, 0x99, 0x48, 0xF7, 0x39, 0x0F, 0x05, 0x90, 0x90});
        stop_on_syscall();
        machine->write_memory<uint64_t>(data_address, 97);
        machine->reg(x86_register::rcx, data_address);
        machine->reg(x86_register::rax, uint64_t{0x4CDB2E7E9A118D0});

        machine->start();
        EXPECT_EQ(machine->reg<uint64_t>(x86_register::r8), 0x4CDB2E7E9A118D0ull / 97);
        EXPECT_EQ(machine->reg<uint64_t>(x86_register::r9), 0x4CDB2E7E9A118D0ull % 97);
        EXPECT_EQ(machine->reg<int64_t>(x86_register::rax), 0);
        EXPECT_EQ(machine->reg<int64_t>(x86_register::rdx), -7);
    }

    TEST_F(X8664BackendTest, SingleStepExecutesOneInstruction)
    {
        // mov eax, 1; add eax, 1; syscall
        load_code(std::array<uint8_t, 10>{0xB8, 0x01, 0x00, 0x00, 0x00, 0x83, 0xC0, 0x01, 0x0F, 0x05});
        if (!machine->supports_instruction_counting())
        {
            GTEST_SKIP() << "The " << machine->get_name() << " backend cannot count instructions";
        }
        machine->start(1);
        EXPECT_EQ(machine->read_instruction_pointer(), code_address + 5);
        EXPECT_EQ(machine->reg<uint32_t>(x86_register::eax), 1u);
        machine->start(1);
        EXPECT_EQ(machine->read_instruction_pointer(), code_address + 8);
        EXPECT_EQ(machine->reg<uint32_t>(x86_register::eax), 2u);
    }

    TEST_F(X8664BackendTest, RegistersAliasesAndSavedStateRoundTrip)
    {
        machine->reg(x86_register::rax, 0x1122334455667788ull);
        EXPECT_EQ(machine->reg<uint8_t>(x86_register::ah), 0x77u);
        EXPECT_EQ(machine->reg<uint32_t>(x86_register::eax), 0x55667788u);
        machine->reg<uint16_t>(x86_register::ax, 0x1234u);
        EXPECT_EQ(machine->reg(x86_register::rax), 0x1122334455661234ull);

        const std::array<uint64_t, 2> vector{0x0123456789ABCDEFull, 0xFEDCBA9876543210ull};
        machine->write_register(x86_register::xmm7, vector.data(), sizeof(vector));
        machine->reg<uint32_t>(x86_register::mxcsr, 0x1F80u);
        machine->set_segment_base(x86_register::gs, 0x7FF000000000ull);
        machine->reg(x86_register::r15, 0x55u);

        const auto saved = machine->save_registers();
        const std::array<uint64_t, 2> empty{};
        machine->write_register(x86_register::xmm7, empty.data(), sizeof(empty));
        machine->set_segment_base(x86_register::gs, 0);
        machine->reg(x86_register::r15, 0u);
        machine->restore_registers(saved);

        std::array<uint64_t, 2> observed{};
        machine->read_register(x86_register::xmm7, observed.data(), sizeof(observed));
        EXPECT_EQ(observed, vector);
        EXPECT_EQ(machine->reg<uint32_t>(x86_register::mxcsr), 0x1F80u);
        EXPECT_EQ(machine->get_segment_base(x86_register::gs), 0x7FF000000000ull);
        EXPECT_EQ(machine->reg(x86_register::r15), 0x55u);
    }

    // Every backend with x87 registers gives the tag word in FXSAVE's abridged form, one bit for each register in use,
    // whatever form its processor keeps: fninit leaves every register empty, and an abridged word written in reads back as
    // it was.
    TEST_F(X8664BackendTest, TheX87TagWordHasOneBitForEachRegisterInUse)
    {
        if (!machine->supports_x87_registers())
        {
            GTEST_SKIP() << "The " << machine->get_name() << " backend has no x87 registers";
        }

        constexpr uint16_t all_registers_empty = 0;
        constexpr uint16_t only_register_7_in_use = 0x80;

        // fninit; syscall
        load_code(std::array<uint8_t, 4>{0xDB, 0xE3, 0x0F, 0x05});
        stop_on_syscall();
        machine->start();
        EXPECT_EQ(machine->reg<uint16_t>(x86_register::fptag), all_registers_empty);

        machine->reg<uint16_t>(x86_register::fptag, only_register_7_in_use);
        EXPECT_EQ(machine->reg<uint16_t>(x86_register::fptag), only_register_7_in_use);
    }

    TEST_F(X8664BackendTest, SavedStatesCarryTheirOwnDebugRegisters)
    {
        constexpr std::array debug_registers{x86_register::dr0, x86_register::dr1, x86_register::dr2,
                                             x86_register::dr3, x86_register::dr6, x86_register::dr7};
        // Local enables for breakpoints 0 and 1, which watch instruction fetches at data addresses no test executes.
        constexpr uint64_t dr7_breakpoints_0_and_1 = 0x5;

        const auto read_debug_registers = [&] {
            std::array<uint64_t, debug_registers.size()> values{};
            for (size_t i = 0; i < debug_registers.size(); ++i)
            {
                values[i] = machine->reg(debug_registers[i]);
            }
            return values;
        };

        machine->reg(x86_register::dr0, data_address);
        machine->reg(x86_register::dr1, data_address + 8);
        machine->reg(x86_register::dr7, dr7_breakpoints_0_and_1);
        const auto armed = read_debug_registers();
        const auto armed_state = machine->save_registers();

        machine->reg(x86_register::dr0, 0u);
        machine->reg(x86_register::dr1, 0u);
        machine->reg(x86_register::dr7, 0u);
        const auto clear = read_debug_registers();
        const auto clear_state = machine->save_registers();
        ASSERT_NE(armed, clear);

        machine->restore_registers(armed_state);
        EXPECT_EQ(read_debug_registers(), armed);
        machine->restore_registers(clear_state);
        EXPECT_EQ(read_debug_registers(), clear);
        machine->restore_registers(clear_state);
        EXPECT_EQ(read_debug_registers(), clear);
        machine->restore_registers(armed_state);
        EXPECT_EQ(read_debug_registers(), armed);
    }

    TEST_F(X8664BackendTest, SavedStatesRestoreDr6AfterTheGuestTakesADebugException)
    {
        // pushfq; or qword ptr [rsp], 0x100 (TF); popfq; nop; nop; syscall
        load_code(std::array<uint8_t, 14>{0x9C, 0x48, 0x81, 0x0C, 0x24, 0x00, 0x01, 0x00, 0x00, 0x9D, 0x90, 0x90, 0x0F, 0x05});
        constexpr int debug_exception = 1;
        std::vector<int> interrupts{};
        machine->hook_interrupt([&](cpu_interface& cpu, const int interrupt) {
            interrupts.push_back(interrupt);
            cpu.stop();
        });

        const auto dr6 = machine->reg(x86_register::dr6);
        const auto saved = machine->save_registers();
        machine->start();
        ASSERT_EQ(interrupts, (std::vector<int>{debug_exception}));
        ASSERT_NE(machine->reg(x86_register::dr6), dr6);

        machine->restore_registers(saved);
        EXPECT_EQ(machine->reg(x86_register::dr6), dr6);
    }

    TEST_F(X8664BackendTest, SavedStatesCarryTheirOwnFloatingPointState)
    {
        const auto make_state = [](const uint16_t control_word, const uint32_t mxcsr, const uint8_t pattern) {
            x86_64_cpu::floating_point_state state{};
            state.control_word = control_word;
            state.mxcsr = mxcsr;
            for (size_t i = 0; i < state.xmm.size(); ++i)
            {
                state.xmm[i].fill(static_cast<std::byte>(pattern + i));
            }
            return state;
        };

        const auto same = [](const x86_64_cpu::floating_point_state& a, const x86_64_cpu::floating_point_state& b) {
            return a.control_word == b.control_word && a.status_word == b.status_word && a.tag_word == b.tag_word && a.mxcsr == b.mxcsr &&
                   a.st == b.st && a.xmm == b.xmm;
        };

        x86_64_cpu::floating_point_state first{};
        machine->write_floating_point_state(make_state(0x27F, 0x1F80, 0x10));
        machine->read_floating_point_state(first);
        const auto first_state = machine->save_registers();

        x86_64_cpu::floating_point_state second{};
        machine->write_floating_point_state(make_state(0x37F, 0x9FC0, 0x80));
        machine->read_floating_point_state(second);
        const auto second_state = machine->save_registers();
        ASSERT_FALSE(same(first, second));

        x86_64_cpu::floating_point_state observed{};
        machine->restore_registers(first_state);
        machine->read_floating_point_state(observed);
        EXPECT_TRUE(same(observed, first));
        machine->restore_registers(second_state);
        machine->read_floating_point_state(observed);
        EXPECT_TRUE(same(observed, second));
    }

    TEST_F(X8664BackendTest, GdtLoadsTakeEffectAroundSavedStates)
    {
        constexpr uint32_t gdt_limit = 0x7F;
        const auto gdt_base = [&] {
            x86_64_cpu::descriptor_table_register gdtr{};
            EXPECT_TRUE(machine->read_descriptor_table(static_cast<int>(x86_register::gdtr), gdtr));
            EXPECT_EQ(gdtr.limit, gdt_limit);
            return gdtr.base;
        };

        machine->load_gdt(data_address, gdt_limit);
        const auto saved = machine->save_registers();

        machine->load_gdt(data_address + 0x80, gdt_limit);
        machine->restore_registers(saved);
        machine->load_gdt(data_address + 0x80, gdt_limit);
        EXPECT_EQ(gdt_base(), data_address + 0x80);

        machine->load_gdt(data_address, gdt_limit);
        EXPECT_EQ(gdt_base(), data_address);
        machine->load_gdt(data_address, gdt_limit);
        EXPECT_EQ(gdt_base(), data_address);
    }

    TEST_F(X8664BackendTest, GuestAccessesMemoryThroughItsTranslationsAcrossRuns)
    {
        if constexpr (!host_reaches_high_addresses)
        {
            GTEST_SKIP() << "A 32-bit host cannot reserve a range reaching 5GB past the base";
        }
        else
        {
            const uint64_t base = base_address + high_test_offset;
            ASSERT_TRUE(memory.allocate_memory(base, 0x2000, memory_permission::read_write));
            // mov rax, [rcx]; mov [rcx+0xFFC], rax; syscall
            load_code(std::array<uint8_t, 12>{0x48, 0x8B, 0x01, 0x48, 0x89, 0x81, 0xFC, 0x0F, 0x00, 0x00, 0x0F, 0x05});
            machine->reg(x86_register::rcx, base);
            machine->write_memory(base, uint64_t{41});
            stop_on_syscall();

            machine->start();
            EXPECT_EQ(machine->read_memory<uint64_t>(base + 0xFFC), 41u);

            ASSERT_TRUE(memory.release_memory(base, 0x2000));
            ASSERT_TRUE(memory.allocate_memory(base, 0x2000, memory_permission::read_write));
            machine->write_memory(base, uint64_t{57});
            machine->reg(x86_register::rip, code_address);
            machine->reg(x86_register::rcx, base);
            machine->start();
            EXPECT_EQ(machine->read_memory<uint64_t>(base + 0xFFC), 57u);
        }
    }
}

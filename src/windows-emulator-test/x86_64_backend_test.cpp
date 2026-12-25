#include <backend_selection.hpp>
#include <memory_manager.hpp>
#include <scoped_hook.hpp>

#include <gtest/gtest.h>

#include <algorithm>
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

        // A hook whose callback owns a scoped hook of the same emulator, as the analyzer's are.
        emulator_hook* add_hook_owning_a_scoped_hook(x86_64_emulator& machine)
        {
            auto owned = std::make_shared<scoped_hook>(
                machine, machine.hook_memory_read(0x1000, 8, [](cpu_interface&, uint64_t, const void*, size_t) {}));
            return machine.hook_memory_write(0x1000, 8, [owned](cpu_interface&, uint64_t, const void*, size_t) {});
        }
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

    TEST(X8664BackendLifetimeTest, HookCallbacksCanOwnScopedHooksOfTheEmulatorBeingDestroyed)
    {
        auto machine = create_x86_64_emulator_from_environment();
        add_hook_owning_a_scoped_hook(*machine);
        machine.reset();
    }

    TEST(X8664BackendLifetimeTest, DeletingAHookWhoseCallbackOwnsAScopedHookRemovesBoth)
    {
        if (get_x86_64_emulator_backend_from_environment() != backend_type::umi)
        {
            GTEST_SKIP() << "Hooks deleted from a deleted hook's callback are umi's (EMULATOR_UMI=1)";
        }

        const auto machine = create_x86_64_emulator_from_environment();
        machine->delete_hook(add_hook_owning_a_scoped_hook(*machine));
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
        if constexpr (!host_is_x86_64)
        {
            if (get_x86_64_emulator_backend_from_environment() == backend_type::icicle)
            {
                GTEST_SKIP() << "The " << machine->get_name() << " backend only describes the host processor on x86-64 hosts";
            }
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

    TEST_F(X8664BackendTest, ClzeroRaisesInvalidOpcodeWhenCpuidHidesIt)
    {
        constexpr uint32_t clzero_leaf = 0x80000008;
        constexpr uint32_t clzero = 1u << 0;
        const auto clzero_leaf_address = code_address + 0x10;
        const auto clzero_address = code_address + 0x20;
        // mov eax, 0x80000000; cpuid; syscall
        // mov eax, 0x80000008; xor ecx, ecx; cpuid; syscall
        // clzero; mov eax, 9; syscall
        load_code(std::array<uint8_t, 42>{0xB8, 0x00, 0x00, 0x00, 0x80, 0x0F, 0xA2, 0x0F, 0x05, 0x90, 0x90, 0x90, 0x90, 0x90,
                                          0x90, 0x90, 0xB8, 0x08, 0x00, 0x00, 0x80, 0x31, 0xC9, 0x0F, 0xA2, 0x0F, 0x05, 0x90,
                                          0x90, 0x90, 0x90, 0x90, 0x0F, 0x01, 0xFC, 0xB8, 0x09, 0x00, 0x00, 0x00, 0x0F, 0x05});
        stop_on_syscall();
        ASSERT_TRUE(run_to_syscall());
        if (machine->reg<uint32_t>(x86_register::eax) >= clzero_leaf)
        {
            machine->reg(x86_register::rip, clzero_leaf_address);
            ASSERT_TRUE(run_to_syscall());
            if (machine->reg<uint32_t>(x86_register::ebx) & clzero)
            {
                GTEST_SKIP() << "The " << machine->get_name() << " backend advertises CLZERO";
            }
        }

        int invalid_opcodes{};
        const auto skip_clzero = [&](x86_64_cpu& cpu) {
            ++invalid_opcodes;
            EXPECT_EQ(cpu.read_instruction_pointer(), clzero_address);
            cpu.reg(x86_register::rip, clzero_address + 3);
        };
        machine->hook_interrupt([&](cpu_interface& raw, const int interrupt) {
            EXPECT_EQ(interrupt, 6);
            skip_clzero(dynamic_cast<x86_64_cpu&>(raw));
        });
        machine->hook_instruction(x86_hookable_instructions::invalid, [&](cpu_interface& raw, uint64_t) {
            skip_clzero(dynamic_cast<x86_64_cpu&>(raw));
            return instruction_hook_continuation::skip_instruction;
        });
        machine->reg(x86_register::rax, data_address);
        machine->reg(x86_register::rip, clzero_address);

        ASSERT_TRUE(run_to_syscall());
        EXPECT_EQ(invalid_opcodes, 1);
        EXPECT_EQ(machine->reg<uint32_t>(x86_register::eax), 9u);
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

    TEST_F(X8664BackendTest, HooksInstalledFromAnExecutionHookTakeEffect)
    {
        // nop; jmp next; next: mov rax, [rdi]; syscall
        load_code(std::array<uint8_t, 8>{0x90, 0xEB, 0x00, 0x48, 0x8B, 0x07, 0x0F, 0x05});
        machine->reg(x86_register::rdi, data_address);
        std::vector<uint64_t> executed{};
        std::vector<uint64_t> reads{};
        machine->hook_memory_execution(code_address, [&](cpu_interface&, uint64_t) {
            machine->hook_memory_execution(code_address + 3, [&](cpu_interface&, const uint64_t address) { executed.push_back(address); });
            machine->hook_memory_read(data_address, 8,
                                      [&](cpu_interface&, const uint64_t address, const void*, size_t) { reads.push_back(address); });
        });
        stop_on_syscall();

        machine->start();
        EXPECT_EQ(executed, std::vector<uint64_t>{code_address + 3});
        EXPECT_EQ(reads, std::vector<uint64_t>{data_address});
    }

    TEST_F(X8664BackendTest, BasicBlockHooksReportEachBlockBeforeItRuns)
    {
        if (get_x86_64_emulator_backend_from_environment() != backend_type::umi)
        {
            GTEST_SKIP() << "Basic-block hooks that run before the block and can redirect it are umi's (EMULATOR_UMI=1)";
        }

        // mov eax, 1; jmp +0; add eax, 2; syscall
        load_code(std::array<uint8_t, 12>{0xB8, 0x01, 0x00, 0x00, 0x00, 0xEB, 0x00, 0x83, 0xC0, 0x02, 0x0F, 0x05});

        struct reported_block
        {
            uint64_t address;
            size_t size;
            size_t instruction_count;
            uint32_t eax;
            bool operator==(const reported_block&) const = default;
        };

        std::vector<reported_block> blocks{};
        machine->hook_basic_block([&](cpu_interface&, const basic_block& block) {
            blocks.push_back({block.address, block.size, block.instruction_count, machine->reg<uint32_t>(x86_register::eax)});
        });
        stop_on_syscall();

        // Again once the blocks are translated and linked.
        for (int run = 0; run < 2; ++run)
        {
            blocks.clear();
            machine->reg(x86_register::rip, code_address);
            machine->reg(x86_register::rax, uint64_t{0});
            ASSERT_TRUE(run_to_syscall());
            EXPECT_EQ(blocks, (std::vector<reported_block>{{code_address, 7, 2, 0}, {code_address + 7, 5, 2, 1}}));
            EXPECT_EQ(machine->reg<uint32_t>(x86_register::eax), 3u);
        }
    }

    TEST_F(X8664BackendTest, BasicBlockHooksCanRedirectAndRemoveThemselves)
    {
        if (get_x86_64_emulator_backend_from_environment() != backend_type::umi)
        {
            GTEST_SKIP() << "Basic-block hooks that run before the block and can redirect it are umi's (EMULATOR_UMI=1)";
        }

        // mov eax, 1; jmp +0; add eax, 2; syscall
        load_code(std::array<uint8_t, 12>{0xB8, 0x01, 0x00, 0x00, 0x00, 0xEB, 0x00, 0x83, 0xC0, 0x02, 0x0F, 0x05});
        std::vector<uint64_t> reported{};
        emulator_hook* hook{};
        hook = machine->hook_basic_block([&](cpu_interface&, const basic_block& block) {
            reported.push_back(block.address);
            // Skip the first block, and stop listening.
            machine->reg(x86_register::rip, code_address + 7);
            machine->delete_hook(hook);
        });
        stop_on_syscall();
        machine->reg(x86_register::rax, uint64_t{0});

        ASSERT_TRUE(run_to_syscall());
        EXPECT_EQ(reported, (std::vector<uint64_t>{code_address}));
        EXPECT_EQ(machine->reg<uint32_t>(x86_register::eax), 2u);
    }

    TEST_F(X8664BackendTest, MemoryHooksReportWatchedAccessesAfterTheInstruction)
    {
        if (get_x86_64_emulator_backend_from_environment() != backend_type::umi)
        {
            GTEST_SKIP() << "Memory hooks that run after the instruction, with rip at it, are umi's (EMULATOR_UMI=1)";
        }

        // mov rax, [rdx]; mov [rdx+8], rax; add qword [rdx+0x100], 1; mov ecx, 2; rep stosb; syscall
        load_code(std::array<uint8_t, 25>{0x48, 0x8B, 0x02, 0x48, 0x89, 0x42, 0x08, 0x48, 0x83, 0x82, 0x00, 0x01, 0x00,
                                          0x00, 0x01, 0xB9, 0x02, 0x00, 0x00, 0x00, 0xF3, 0xAA, 0x0F, 0x05, 0x90});
        constexpr uint64_t value = 0x1122334455667788;
        machine->write_memory(data_address, &value, sizeof(value));

        struct reported_access
        {
            bool write;
            uint64_t address;
            uint64_t value;
            uint64_t rip;
            uint64_t rax;
            bool operator==(const reported_access&) const = default;
        };

        std::vector<reported_access> accesses{};
        const auto record = [&](const bool write) {
            return [&, write](cpu_interface&, const uint64_t address, const void* data, const size_t size) {
                uint64_t bytes{};
                memcpy(&bytes, data, std::min(size, sizeof(bytes)));
                accesses.push_back({write, address, bytes, machine->read_instruction_pointer(), machine->reg<uint64_t>(x86_register::rax)});
            };
        };

        machine->hook_memory_read(data_address, 0x10, record(false));
        machine->hook_memory_write(data_address + 8, 0x10, record(true));
        stop_on_syscall();
        machine->reg(x86_register::rdx, data_address);
        machine->reg(x86_register::rdi, data_address + 0x10);

        ASSERT_TRUE(run_to_syscall());
        EXPECT_EQ(accesses, (std::vector<reported_access>{
                                {false, data_address, value, code_address, value},
                                {true, data_address + 8, value, code_address + 3, value},
                                {true, data_address + 0x10, 0x88, code_address + 20, value},
                                {true, data_address + 0x11, 0x88, code_address + 20, value},
                            }));
    }

    TEST_F(X8664BackendTest, MemoryHooksSeeOverlappingAccessesInOrderAndCanChangeHooksAndRedirect)
    {
        if (get_x86_64_emulator_backend_from_environment() != backend_type::umi)
        {
            GTEST_SKIP() << "Memory hooks that run after the instruction, with rip at it, are umi's (EMULATOR_UMI=1)";
        }

        // mov rax, [rdx+6]; mov esi, 1; syscall; alternative: mov rbx, [rdx+8]; mov esi, 2; syscall
        load_code(std::array<uint8_t, 22>{0x48, 0x8B, 0x42, 0x06, 0xBE, 0x01, 0x00, 0x00, 0x00, 0x0F, 0x05,
                                          0x48, 0x8B, 0x5A, 0x08, 0xBE, 0x02, 0x00, 0x00, 0x00, 0x0F, 0x05});
        const auto alternative = code_address + 11;
        std::array<uint8_t, 16> bytes{};
        for (size_t i = 0; i < bytes.size(); ++i)
        {
            bytes[i] = static_cast<uint8_t>(i);
        }
        machine->write_memory(data_address, bytes.data(), bytes.size());
        constexpr uint64_t first_value = 0x0D0C0B0A09080706;
        constexpr uint64_t second_value = 0x0F0E0D0C0B0A0908;

        struct reported_read
        {
            char hook;
            uint64_t address;
            size_t size;
            uint64_t value;
            bool operator==(const reported_read&) const = default;
        };

        std::vector<reported_read> reads{};
        const auto record = [&](const char hook, cpu_interface&, const uint64_t address, const void* data, const size_t size) {
            uint64_t value{};
            memcpy(&value, data, std::min(size, sizeof(value)));
            reads.push_back({hook, address, size, value});
        };

        // A size-0 hook watches its one byte; the 8-byte read starting two bytes before it overlaps it.
        emulator_hook* first{};
        first = machine->hook_memory_read(
            data_address + 8, 0, [&](cpu_interface& cpu, const uint64_t address, const void* data, const size_t size) {
                record('a', cpu, address, data, size);
                machine->delete_hook(first);
                machine->hook_memory_read(data_address + 8, 1, [&](cpu_interface& c, const uint64_t a, const void* d, const size_t s) {
                    record('c', c, a, d, s);
                });
            });

        bool redirected{};
        machine->hook_memory_read(data_address + 8, 1,
                                  [&](cpu_interface& cpu, const uint64_t address, const void* data, const size_t size) {
                                      record('b', cpu, address, data, size);
                                      if (!redirected)
                                      {
                                          redirected = true;
                                          machine->reg(x86_register::rip, alternative);
                                      }
                                  });

        stop_on_syscall();
        machine->reg(x86_register::rdx, data_address);

        ASSERT_TRUE(run_to_syscall());
        EXPECT_EQ(reads, (std::vector<reported_read>{
                             {'a', data_address + 6, 8, first_value},
                             {'b', data_address + 6, 8, first_value},
                             {'b', data_address + 8, 8, second_value},
                             {'c', data_address + 8, 8, second_value},
                         }));
        EXPECT_EQ(machine->reg<uint32_t>(x86_register::esi), 2u);
        EXPECT_EQ(machine->reg<uint64_t>(x86_register::rax), first_value);
        EXPECT_EQ(machine->reg<uint64_t>(x86_register::rbx), second_value);
    }

    TEST_F(X8664BackendTest, MemoryHooksLeaveOutTheHostsSharedData)
    {
        if (get_x86_64_emulator_backend_from_environment() != backend_type::umi || !machine->guest_sees_host_shared_data())
        {
            GTEST_SKIP() << "Only where the guest's KUSER_SHARED_DATA is the host's page (umi on Windows)";
        }

        // mov rax, [0x7FFE0014]; mov rbx, [rdx]; syscall
        load_code(std::array<uint8_t, 15>{0x48, 0xA1, 0x14, 0x00, 0xFE, 0x7F, 0x00, 0x00, 0x00, 0x00, 0x48, 0x8B, 0x1A, 0x0F, 0x05});
        std::vector<uint64_t> reads{};
        const auto record = [&](cpu_interface&, const uint64_t address, const void*, size_t) { reads.push_back(address); };
        machine->hook_memory_read(0x7FFD0000, 0x28000, record);
        machine->hook_memory_read(data_address, 8, record);
        stop_on_syscall();
        machine->reg(x86_register::rdx, data_address);

        ASSERT_TRUE(run_to_syscall());
        EXPECT_EQ(reads, (std::vector<uint64_t>{data_address}));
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

    TEST_F(X8664BackendTest, MovmskExtractsTheSignBitsIntoAZeroExtendedRegister)
    {
        const std::array<uint32_t, 4> lanes{0, 0x80000000, 0x80000000, 0};
        machine->write_memory(data_address, lanes.data(), sizeof(lanes));
        // movdqu xmm0, [rdi]; movdqa xmm10, xmm0; movmskps eax, xmm0; movmskps r9d, xmm10; movmskps rbx, xmm0;
        // movmskpd edx, xmm0; movmskpd r10, xmm10; syscall
        load_code(std::array<uint8_t, 35>{0xF3, 0x0F, 0x6F, 0x07, 0x66, 0x44, 0x0F, 0x6F, 0xD0, 0x0F, 0x50, 0xC0,
                                          0x45, 0x0F, 0x50, 0xCA, 0x48, 0x0F, 0x50, 0xD8, 0x66, 0x0F, 0x50, 0xD0,
                                          0x66, 0x4D, 0x0F, 0x50, 0xD2, 0x0F, 0x05, 0x90, 0x90, 0x90, 0x90});
        machine->reg(x86_register::rdi, data_address);
        for (const auto reg : {x86_register::rax, x86_register::rbx, x86_register::rdx, x86_register::r9, x86_register::r10})
        {
            machine->reg(reg, ~0ull);
        }
        stop_on_syscall();

        machine->start();
        EXPECT_EQ(machine->reg(x86_register::rax), 6u);
        EXPECT_EQ(machine->reg(x86_register::r9), 6u);
        EXPECT_EQ(machine->reg(x86_register::rbx), 6u);
        EXPECT_EQ(machine->reg(x86_register::rdx), 1u);
        EXPECT_EQ(machine->reg(x86_register::r10), 1u);
    }

    TEST_F(X8664BackendTest, TheReservedFlagsBitIsAlwaysSet)
    {
        constexpr uint64_t reserved_bit = 0x2;
        // xor ecx, ecx; push rcx; popfq; pushfq; pop rax; syscall
        load_code(std::array<uint8_t, 9>{0x31, 0xC9, 0x51, 0x9D, 0x9C, 0x58, 0x0F, 0x05, 0x90});
        stop_on_syscall();

        machine->start();
        EXPECT_EQ(machine->reg(x86_register::rax) & reserved_bit, reserved_bit);
        EXPECT_EQ(machine->reg<uint32_t>(x86_register::eflags) & reserved_bit, reserved_bit);
    }

    TEST_F(X8664BackendTest, PopfDoesNotClearTheInterruptFlagInUserMode)
    {
        if (get_x86_64_emulator_backend_from_environment() == backend_type::unicorn)
        {
            GTEST_SKIP() << "The " << machine->get_name() << " backend lets POPF clear IF";
        }

        constexpr uint64_t interrupt_enable = 0x200;
        // xor ecx, ecx; push rcx; popfq; pushfq; pop rax; syscall
        load_code(std::array<uint8_t, 9>{0x31, 0xC9, 0x51, 0x9D, 0x9C, 0x58, 0x0F, 0x05, 0x90});
        stop_on_syscall();
        machine->reg<uint32_t>(x86_register::eflags, 0x202u);

        machine->start();
        EXPECT_EQ(machine->reg(x86_register::rax) & interrupt_enable, interrupt_enable);
    }

    TEST_F(X8664BackendTest, PopToAStackRelativeDestinationUsesTheIncrementedStackPointer)
    {
        // push 0x11; push 0x22; push 0x33; pop qword ptr [rsp+8]; syscall
        load_code(std::array<uint8_t, 13>{0x6A, 0x11, 0x6A, 0x22, 0x6A, 0x33, 0x8F, 0x44, 0x24, 0x08, 0x0F, 0x05, 0x90});
        stop_on_syscall();
        const auto initial_rsp = machine->reg(x86_register::rsp);

        machine->start();
        EXPECT_EQ(machine->reg(x86_register::rsp), initial_rsp - 16);
        EXPECT_EQ(machine->read_memory<uint64_t>(initial_rsp - 8), 0x33u);
        EXPECT_EQ(machine->read_memory<uint64_t>(initial_rsp - 16), 0x22u);
    }

    TEST_F(X8664BackendTest, PopToAFaultingDestinationLeavesTheStackPointerUnchanged)
    {
        ASSERT_TRUE(memory.allocate_memory(read_only_address, 0x1000, memory_permission::read));
        // push 0x11; pop qword ptr [rdx]; syscall
        load_code(std::array<uint8_t, 6>{0x6A, 0x11, 0x8F, 0x02, 0x0F, 0x05});
        machine->reg(x86_register::rdx, read_only_address);
        const auto pushed_rsp = machine->reg(x86_register::rsp) - 8;

        std::vector<uint64_t> fault_rsps{};
        machine->hook_memory_violation([&](cpu_interface& raw, uint64_t, size_t, const memory_operation operation, memory_violation_type) {
            auto& cpu = dynamic_cast<x86_64_cpu&>(raw);
            EXPECT_EQ(operation, memory_operation::write);
            fault_rsps.push_back(cpu.reg(x86_register::rsp));
            cpu.reg(x86_register::rip, cpu.read_instruction_pointer() + 2);
            return memory_violation_continuation::resume;
        });
        stop_on_syscall();

        ASSERT_TRUE(run_to_syscall());
        EXPECT_EQ(fault_rsps, std::vector<uint64_t>{pushed_rsp});
        EXPECT_EQ(machine->reg(x86_register::rsp), pushed_rsp);
    }

    TEST_F(X8664BackendTest, PopIntoTheStackPointerTakesThePoppedValue)
    {
        // push rcx; pop rsp (8F /0 with a register operand); syscall
        load_code(std::array<uint8_t, 5>{0x51, 0x8F, 0xC4, 0x0F, 0x05});
        const auto popped = stack_address + 0x100;
        machine->reg(x86_register::rcx, popped);
        stop_on_syscall();

        machine->start();
        EXPECT_EQ(machine->reg(x86_register::rsp), popped);
    }

    TEST_F(X8664BackendTest, ArithmeticSetsTheAuxiliaryCarryFlag)
    {
        constexpr uint64_t auxiliary_carry = 0x10;
        const std::vector<std::pair<std::vector<uint8_t>, bool>> cases{
            {{0xB0, 0x0F, 0x04, 0x01}, true},                         // mov al, 0x0F; add al, 1
            {{0xB0, 0x01, 0x04, 0x01}, false},                        // mov al, 1; add al, 1
            {{0xB0, 0x10, 0x2C, 0x01}, true},                         // mov al, 0x10; sub al, 1
            {{0xB8, 0x0F, 0x00, 0x00, 0x00, 0xFF, 0xC0}, true},       // mov eax, 0x0F; inc eax
            {{0xB8, 0x10, 0x00, 0x00, 0x00, 0xFF, 0xC8}, true},       // mov eax, 0x10; dec eax
            {{0xB0, 0x01, 0xF6, 0xD8}, true},                         // mov al, 1; neg al
            {{0xF9, 0xB0, 0x0E, 0x14, 0x01}, true},                   // stc; mov al, 0x0E; adc al, 1
            {{0xF8, 0xB0, 0x08, 0x10, 0xC0}, true},                   // clc; mov al, 8; adc al, al
            {{0xF9, 0xB0, 0x00, 0x18, 0xC0}, true},                   // stc; mov al, 0; sbb al, al
            {{0xB0, 0x0F, 0x04, 0x01, 0x20, 0xC0}, false},            // mov al, 0x0F; add al, 1; and al, al
            {{0xF0, 0x48, 0xFF, 0x87, 0x00, 0x01, 0x00, 0x00}, true}, // lock inc qword ptr [rdi+0x100]
        };

        std::vector<uint8_t> code{};
        for (size_t i = 0; i < cases.size(); ++i)
        {
            code.insert(code.end(), cases[i].first.begin(), cases[i].first.end());
            // pushfq; pop rax; mov [rdi + 8 * i], rax
            code.insert(code.end(), {0x9C, 0x58, 0x48, 0x89, 0x47, static_cast<uint8_t>(8 * i)});
        }
        code.insert(code.end(), {0x0F, 0x05});
        machine->write_memory(code_address, code.data(), code.size());
        machine->write_memory<uint64_t>(data_address + 0x100, 0x0F);
        machine->reg(x86_register::rdi, data_address);
        stop_on_syscall();

        machine->start();
        for (size_t i = 0; i < cases.size(); ++i)
        {
            EXPECT_EQ((machine->read_memory<uint64_t>(data_address + 8 * i) & auxiliary_carry) != 0, cases[i].second) << "case " << i;
        }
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

    TEST_F(X8664BackendTest, FxsaveAndFxrstorUseTheAbridgedTagWord)
    {
        if (!machine->supports_x87_registers())
        {
            GTEST_SKIP() << "The " << machine->get_name() << " backend has no x87 registers";
        }

        constexpr uint8_t all_registers_empty = 0;
        constexpr uint8_t only_register_7_in_use = 0x80;
        constexpr uint64_t tag_offset = 4;
        constexpr uint64_t reserved_offset = 5;
        constexpr uint64_t mxcsr_mask_offset = 28;
        constexpr uint64_t restore_routine = 0x100;
        // fxrstor [rdi]; syscall
        constexpr std::array<uint8_t, 5> restore{0x0F, 0xAE, 0x0F, 0x0F, 0x05};
        machine->write_memory(code_address + restore_routine, restore.data(), restore.size());
        // fninit; fxsave [rdi]; syscall
        load_code(std::array<uint8_t, 7>{0xDB, 0xE3, 0x0F, 0xAE, 0x07, 0x0F, 0x05});
        machine->reg(x86_register::rdi, data_address);
        stop_on_syscall();

        machine->start();
        EXPECT_EQ(machine->read_memory<uint8_t>(data_address + tag_offset), all_registers_empty);
        EXPECT_EQ(machine->read_memory<uint8_t>(data_address + reserved_offset), 0u);
        EXPECT_NE(machine->read_memory<uint32_t>(data_address + mxcsr_mask_offset), 0u);

        machine->write_memory<uint8_t>(data_address + tag_offset, only_register_7_in_use);
        machine->reg(x86_register::rip, code_address + restore_routine);
        machine->start();
        EXPECT_EQ(machine->reg<uint16_t>(x86_register::fptag), only_register_7_in_use);
    }

    TEST_F(X8664BackendTest, FxrstorClassifiesTheRegistersInUseByTheirContents)
    {
        if (!machine->supports_x87_registers())
        {
            GTEST_SKIP() << "The " << machine->get_name() << " backend has no x87 registers";
        }

        constexpr uint16_t default_control_word = 0x037F;
        constexpr uint16_t top_7 = 7 << 11;
        constexpr uint8_t only_register_7_in_use = 0x80;
        constexpr uint64_t environment = 0x200;
        constexpr uint64_t environment_tag_word = 8;
        // fxrstor [rdi]; fnstenv [rdi+0x200]; syscall
        load_code(std::array<uint8_t, 12>{0x0F, 0xAE, 0x0F, 0xD9, 0xB7, 0x00, 0x02, 0x00, 0x00, 0x0F, 0x05, 0x90});
        machine->reg(x86_register::rdi, data_address);
        stop_on_syscall();

        struct register_case
        {
            uint64_t significand;
            uint16_t sign_and_exponent;
            uint16_t full_tag_word;
        };

        // +0.0 is tagged zero, 1.0 valid, +infinity special; the other registers are empty.
        for (const auto& [significand, sign_and_exponent, full_tag_word] :
             {register_case{0, 0, 0x7FFF}, register_case{0x8000000000000000, 0x3FFF, 0x3FFF},
              register_case{0x8000000000000000, 0x7FFF, 0xBFFF}})
        {
            const std::array<uint8_t, 512> empty_area{};
            machine->write_memory(data_address, empty_area.data(), empty_area.size());
            machine->write_memory<uint16_t>(data_address, default_control_word);
            machine->write_memory<uint16_t>(data_address + 2, top_7);
            machine->write_memory<uint8_t>(data_address + 4, only_register_7_in_use);
            machine->write_memory<uint64_t>(data_address + 32, significand);
            machine->write_memory<uint16_t>(data_address + 40, sign_and_exponent);
            machine->reg(x86_register::rip, code_address);

            machine->start();
            EXPECT_EQ(machine->read_memory<uint16_t>(data_address + environment + environment_tag_word), full_tag_word)
                << std::hex << sign_and_exponent;
        }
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

    TEST_F(X8664BackendTest, UserCodeReloadsTheUserStackSegment)
    {
        constexpr uint16_t user_data_selector = 0x2B;
        constexpr uint16_t user_code_selector = 0x33;
        machine->write_memory<uint64_t>(data_address + (user_data_selector & ~7), 0x00CFF3000000FFFF);
        machine->write_memory<uint64_t>(data_address + (user_code_selector & ~7), 0x00AFFB000000FFFF);
        machine->load_gdt(data_address, 0x7F);
        machine->reg<uint16_t>(x86_register::cs, user_code_selector);
        machine->reg<uint16_t>(x86_register::ss, user_data_selector);

        // mov ax, ss; mov ss, ax; mov eax, 9; syscall
        load_code(std::array<uint8_t, 12>{0x66, 0x8C, 0xD0, 0x8E, 0xD0, 0xB8, 0x09, 0x00, 0x00, 0x00, 0x0F, 0x05});
        std::vector<int> interrupts{};
        machine->hook_interrupt([&](cpu_interface& raw, const int interrupt) {
            interrupts.push_back(interrupt);
            dynamic_cast<x86_64_cpu&>(raw).reg(x86_register::rip, code_address + 5);
        });
        stop_on_syscall();

        ASSERT_TRUE(run_to_syscall());
        EXPECT_EQ(interrupts, std::vector<int>{});
        EXPECT_EQ(machine->reg<uint16_t>(x86_register::ss), user_data_selector);
        EXPECT_EQ(machine->reg<uint32_t>(x86_register::eax), 9u);
    }

    TEST_F(X8664BackendTest, KvmStopDuringCompatExceptionReturnsTheGuestContext)
    {
        if (machine->get_name() != "Linux KVM")
        {
            GTEST_SKIP() << "Requires KVM's compatibility-mode exception trampoline";
        }

        constexpr uint32_t compat_code = 0x200000;
        constexpr uint32_t compat_stack = 0x210000;
        ASSERT_TRUE(memory.allocate_memory(compat_code, 0x1000, memory_permission::read_exec));
        ASSERT_TRUE(memory.allocate_memory(compat_stack, 0x1000, memory_permission::read_write));
        machine->write_memory<uint64_t>(data_address + 0x20, 0x00CFFB000000FFFF);
        machine->write_memory<uint64_t>(data_address + 0x28, 0x00CFF3000000FFFF);
        machine->write_memory<uint64_t>(data_address + 0x30, 0x00AFFB000000FFFF);
        machine->load_gdt(data_address, 0x7F);
        machine->reg<uint16_t>(x86_register::cs, 0x33);
        machine->reg<uint16_t>(x86_register::ss, 0x2B);
        machine->reg<uint64_t>(x86_register::rsp, compat_stack + 0x1000);
        // push 0x23; push 0x200000; retfq
        load_code(std::array<uint8_t, 9>{0x6A, 0x23, 0x68, 0, 0, 0x20, 0, 0x48, 0xCB});
        machine->write_memory<uint8_t>(compat_code, 0xCC);
        machine->hook_interrupt([&](cpu_interface& raw, const int vector) {
            EXPECT_EQ(vector, 3);
            dynamic_cast<x86_64_cpu&>(raw).reg(x86_register::rip, compat_code + 1);
            raw.stop();
        });

        machine->start();
        EXPECT_EQ(machine->reg<uint64_t>(x86_register::rip), compat_code + 1);
        EXPECT_EQ(machine->reg<uint64_t>(x86_register::rsp), compat_stack + 0x1000);
        EXPECT_EQ(machine->reg<uint16_t>(x86_register::cs), 0x23);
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

#include <backend_selection.hpp>
#include <memory_manager.hpp>
#include <scoped_hook.hpp>
#include <utils/finally.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <set>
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

    TEST_F(X8664BackendTest, ExtendedRegistersAndMxcsrStayCoherent)
    {
        if (machine->get_name() != "Linux KVM")
        {
            GTEST_SKIP() << "Extended KVM register and XSAVE/MXCSR checks are KVM-specific";
        }

        machine->reg<uint16_t>(x86_register::ldtr, 0);
        EXPECT_EQ(machine->reg<uint16_t>(x86_register::ldtr), 0u);
        EXPECT_EQ(machine->reg<uint16_t>(x86_register::fcs), 0u);
        EXPECT_EQ(machine->reg<uint16_t>(x86_register::fds), 0u);

        constexpr uint64_t expected_fip = 0x123456789ABCDEF0ull;
        constexpr uint64_t expected_fdp = 0x0FEDCBA987654321ull;
        constexpr uint16_t expected_fop = 0x0355u;
        constexpr uint32_t expected_mxcsr = 0x1F80u | 0x40u;

        machine->reg<uint64_t>(x86_register::fip, expected_fip);
        machine->reg<uint64_t>(x86_register::fdp, expected_fdp);
        machine->reg<uint16_t>(x86_register::fop, expected_fop);
        machine->reg<uint32_t>(x86_register::mxcsr, expected_mxcsr);

        EXPECT_EQ(machine->reg<uint64_t>(x86_register::fip), expected_fip);
        EXPECT_EQ(machine->reg<uint64_t>(x86_register::fdp), expected_fdp);
        EXPECT_EQ(machine->reg<uint16_t>(x86_register::fop), expected_fop);
        EXPECT_EQ(machine->reg<uint32_t>(x86_register::mxcsr), expected_mxcsr);

        const auto saved = machine->save_registers();
        machine->reg<uint32_t>(x86_register::mxcsr, 0x1F80u);
        machine->restore_registers(saved);
        EXPECT_EQ(machine->reg<uint32_t>(x86_register::mxcsr), expected_mxcsr);
    }

    TEST_F(X8664BackendTest, GpaRecyclingAndDirtyPageTrackingWork)
    {
        const uint64_t scratch_a = base_address + 0x70000;
        const uint64_t scratch_b = base_address + 0x71000;
        ASSERT_TRUE(memory.allocate_memory(scratch_a, 0x2000, memory_permission::read_write));

        for (uint64_t i = 0; i < 32; ++i)
        {
            ASSERT_TRUE(memory.release_memory(scratch_a, 0x2000));
            ASSERT_TRUE(memory.allocate_memory(scratch_a, 0x2000, memory_permission::read_write));
            machine->write_memory(scratch_a, i + 1);
            EXPECT_EQ(machine->read_memory<uint64_t>(scratch_a), i + 1);
        }

        if (!machine->enable_dirty_page_tracking())
        {
            GTEST_SKIP() << "Backend does not support dirty-page tracking";
        }

        // Write immediately after enabling tracking without calling clear_dirty_pages() first:
        // the first dirty-log harvest must report real guest writes rather than discarding them.
        // mov qword ptr [rcx], 0x55; syscall
        load_code(std::array<uint8_t, 9>{0x48, 0xC7, 0x01, 0x55, 0x00, 0x00, 0x00, 0x0F, 0x05});
        machine->reg(x86_register::rip, code_address);
        machine->reg(x86_register::rcx, scratch_a);
        stop_on_syscall();
        ASSERT_TRUE(run_to_syscall());
        EXPECT_EQ(machine->read_memory<uint64_t>(scratch_a), 0x55u);

        std::array<uint8_t, 2> dirty_bitmap{};
        ASSERT_TRUE(machine->get_dirty_pages(scratch_a, dirty_bitmap.size(), dirty_bitmap.data()));
        EXPECT_EQ(dirty_bitmap[0], 1u);
        EXPECT_EQ(dirty_bitmap[1], 0u);

        std::vector<uint64_t> dirty_addresses{};
        ASSERT_TRUE(machine->get_dirty_page_addresses(dirty_addresses));
        EXPECT_TRUE(std::ranges::find(dirty_addresses, scratch_a) != dirty_addresses.end());
        EXPECT_TRUE(std::ranges::find(dirty_addresses, scratch_b) == dirty_addresses.end());

        machine->clear_dirty_pages();
        dirty_bitmap.fill(1);
        ASSERT_TRUE(machine->get_dirty_pages(scratch_a, dirty_bitmap.size(), dirty_bitmap.data()));
        EXPECT_EQ(dirty_bitmap[0], 0u);
        EXPECT_EQ(dirty_bitmap[1], 0u);
    }

    TEST_F(X8664BackendTest, ExitFreeExecutionCoverageDiscoversBlocksAndIndirectJumps)
    {
        if (!machine->supports_exit_free_execution_coverage())
        {
            GTEST_SKIP() << "Backend does not support exit-free execution coverage";
        }

        // Install a minimal GDT so ring-3 -> ring-0 #BP/#DB gates and iretq work natively in KVM.
        const uint64_t gdt_address = data_address;
        std::array<uint64_t, 16> gdt{};
        gdt[1] = 0x00AF9B000000FFFFull; // 0x08: ring-0 64-bit code
        gdt[2] = 0x00CF93000000FFFFull; // 0x10: ring-0 data
        gdt[4] = 0x00CFFB000000FFFFull; // 0x23: ring-3 32-bit compat code
        gdt[5] = 0x00CFF3000000FFFFull; // 0x2B: ring-3 data
        gdt[6] = 0x00AFFB000000FFFFull; // 0x33: ring-3 64-bit code
        machine->write_memory(gdt_address, gdt.data(), sizeof(gdt));
        machine->load_gdt(gdt_address, sizeof(gdt) - 1);

        const std::array<uint8_t, 29> program{
            0x31, 0xC0,                   // 0x00: xor eax, eax
            0x48, 0x85, 0xC9,             // 0x02: test rcx, rcx
            0x75, 0x02,                   // 0x05: jne 0x09
            0x0F, 0x0B,                   // 0x07: ud2 (untaken)
            0xFF, 0xC0,                   // 0x09: inc eax (1)
            0xFF, 0xE6,                   // 0x0B: jmp rsi -> 0x0D
            0xFF, 0xC0,                   // 0x0D: inc eax (2)
            0xFF, 0xE7,                   // 0x0F: jmp rdi -> 0x11
            0xE8, 0x04, 0x00, 0x00, 0x00, // 0x11: call 0x1A
            0xFF, 0xC0,                   // 0x16: inc eax (4)
            0x0F, 0x05,                   // 0x18: syscall
            0xFF, 0xC0,                   // 0x1A: inc eax (3)
            0xC3,                         // 0x1C: ret -> 0x16
        };
        load_code(program);

        std::set<uint64_t> covered{};
        auto* hook = machine->hook_execution_coverage(code_address, 0x1000, [&](const uint64_t address) { covered.insert(address); });

        // Reading guest memory must mask internal coverage breakpoints.
        std::array<uint8_t, program.size()> observed_code{};
        ASSERT_TRUE(machine->try_read_memory(code_address, observed_code.data(), observed_code.size()));
        EXPECT_EQ(observed_code, program);

        const auto run_program = [&] {
            machine->reg(x86_register::rip, code_address);
            machine->reg(x86_register::rcx, uint64_t{1});
            machine->reg(x86_register::rsi, code_address + 0x0D);
            machine->reg(x86_register::rdi, code_address + 0x11);
            ASSERT_TRUE(run_to_syscall());
            EXPECT_EQ(machine->reg<uint32_t>(x86_register::eax), 4u);
        };

        stop_on_syscall();

        // Run 1 covers entry -> taken branch -> jmp rsi target (0x0D) and discovers 0x0F (jmp rdi).
        run_program();
        EXPECT_TRUE(covered.contains(code_address + 0x00));
        EXPECT_FALSE(covered.contains(code_address + 0x07));
        EXPECT_TRUE(covered.contains(code_address + 0x09));
        EXPECT_TRUE(covered.contains(code_address + 0x0D));

        // Run 2 hits jmp rdi (0x0F -> 0x11) and statically discovers call 0x1A and return site 0x16;
        // Run 3 executes the newly patched 0x1A and 0x16 blocks exit-free.
        run_program();
        EXPECT_TRUE(covered.contains(code_address + 0x11));

        run_program();
        EXPECT_TRUE(covered.contains(code_address + 0x1A));
        EXPECT_TRUE(covered.contains(code_address + 0x16));
        EXPECT_FALSE(covered.contains(code_address + 0x07));

        machine->delete_hook(hook);
        covered.clear();

        // Deleting the hook restores all code bytes and stops reporting coverage.
        run_program();
        EXPECT_TRUE(covered.empty());
    }

    TEST_F(X8664BackendTest, SingleAddressExecutionHookStopsRearmsAndMasksMemory)
    {
        if (machine->supports_exit_free_execution_coverage())
        {
            const uint64_t gdt_address = data_address;
            std::array<uint64_t, 16> gdt{};
            gdt[1] = 0x00AF9B000000FFFFull; // 0x08: ring-0 64-bit code
            gdt[2] = 0x00CF93000000FFFFull; // 0x10: ring-0 data
            gdt[4] = 0x00CFFB000000FFFFull; // 0x23: ring-3 32-bit compat code
            gdt[5] = 0x00CFF3000000FFFFull; // 0x2B: ring-3 data
            gdt[6] = 0x00AFFB000000FFFFull; // 0x33: ring-3 64-bit code
            machine->write_memory(gdt_address, gdt.data(), sizeof(gdt));
            machine->load_gdt(gdt_address, sizeof(gdt) - 1);
        }

        const std::array<uint8_t, 12> program{
            0x31, 0xC0, // 0x00: xor eax, eax
            0xFF, 0xC0, // 0x02: inc eax (1)
            0xFF, 0xC0, // 0x04: inc eax (2) <- hook
            0xFF, 0xC0, // 0x06: inc eax (3)
            0xFF, 0xC0, // 0x08: inc eax (4)
            0x0F, 0x05, // 0x0A: syscall
        };
        load_code(program);

        const uint64_t hook_address = code_address + 0x04;
        size_t hits = 0;
        uint32_t eax_at_hit = 0;
        auto* hook = machine->hook_memory_execution(hook_address, [&](cpu_interface&, const uint64_t address) {
            EXPECT_EQ(address, hook_address);
            ++hits;
            eax_at_hit = machine->reg<uint32_t>(x86_register::eax);
            machine->stop();
        });

        // Host reads must mask any guest-resident breakpoint byte.
        std::array<uint8_t, program.size()> observed{};
        ASSERT_TRUE(machine->try_read_memory(code_address, observed.data(), observed.size()));
        EXPECT_EQ(observed, program);

        stop_on_syscall();
        machine->reg(x86_register::rip, code_address);
        machine->start();

        EXPECT_EQ(hits, 1u);
        EXPECT_EQ(eax_at_hit, 1u);
        EXPECT_EQ(machine->read_instruction_pointer(), hook_address);

        if (machine->supports_exit_free_execution_coverage())
        {
            // On KVM, resuming from a stopped guest-resident breakpoint steps over it and re-arms.
            machine->start();
            EXPECT_EQ(hits, 1u);
            EXPECT_EQ(machine->reg<uint32_t>(x86_register::eax), 4u);

            machine->reg(x86_register::rip, code_address);
            machine->start();
            EXPECT_EQ(hits, 2u);
            EXPECT_EQ(machine->read_instruction_pointer(), hook_address);
        }

        machine->delete_hook(hook);
        machine->start();
        EXPECT_EQ(machine->reg<uint32_t>(x86_register::eax), 4u);
    }

    TEST_F(X8664BackendTest, SingleAddressExecutionHookRearmsAcrossLoopIterations)
    {
        if (machine->supports_exit_free_execution_coverage())
        {
            const uint64_t gdt_address = data_address;
            std::array<uint64_t, 16> gdt{};
            gdt[1] = 0x00AF9B000000FFFFull;
            gdt[2] = 0x00CF93000000FFFFull;
            gdt[5] = 0x00CFF3000000FFFFull;
            gdt[6] = 0x00AFFB000000FFFFull;
            machine->write_memory(gdt_address, gdt.data(), sizeof(gdt));
            machine->load_gdt(gdt_address, sizeof(gdt) - 1);
        }

        const std::array<uint8_t, 13> program{
            0x31, 0xC0, // 0x00: xor eax, eax
            0x01, 0xC8, // 0x02: add eax, ecx <- loop body hook
            0xFF, 0xC9, // 0x04: dec ecx
            0x75, 0xFA, // 0x06: jne 0x02
            0x9C,       // 0x08: pushfq
            0x5A,       // 0x09: pop rdx
            0x0F, 0x05, // 0x0A: syscall
            0x90,
        };
        load_code(program);

        size_t hits = 0;
        auto* hook = machine->hook_memory_execution(code_address + 0x02, [&](cpu_interface&, const uint64_t) { ++hits; });

        stop_on_syscall();
        machine->reg(x86_register::rip, code_address);
        machine->reg<uint64_t>(x86_register::rcx, 5);
        ASSERT_TRUE(run_to_syscall());

        EXPECT_EQ(hits, 5u);
        EXPECT_EQ(machine->reg<uint32_t>(x86_register::eax), 15u);
        EXPECT_EQ(machine->reg<uint64_t>(x86_register::rdx) & (uint64_t{1} << 8), 0u);
        machine->delete_hook(hook);
    }

    TEST_F(X8664BackendTest, SingleAddressExecutionHookCoexistsWithExitFreeCoverage)
    {
        if (!machine->supports_exit_free_execution_coverage())
        {
            GTEST_SKIP() << "Backend does not support exit-free execution coverage";
        }

        const uint64_t gdt_address = data_address;
        std::array<uint64_t, 16> gdt{};
        gdt[1] = 0x00AF9B000000FFFFull;
        gdt[2] = 0x00CF93000000FFFFull;
        gdt[4] = 0x00CFFB000000FFFFull;
        gdt[5] = 0x00CFF3000000FFFFull;
        gdt[6] = 0x00AFFB000000FFFFull;
        machine->write_memory(gdt_address, gdt.data(), sizeof(gdt));
        machine->load_gdt(gdt_address, sizeof(gdt) - 1);

        const std::array<uint8_t, 17> program{
            0xE8, 0x04, 0x00, 0x00, 0x00, // 0x00: call 0x09
            0x90,                         // 0x05: nop <- return-site stop hook
            0x0F, 0x05,                   // 0x06: syscall (should not be reached)
            0x90,                         // 0x08: nop
            0xB8, 0x2A, 0x00, 0x00, 0x00, // 0x09: mov eax, 42
            0xFF, 0xC0,                   // 0x0E: inc eax (43)
            0xC3,                         // 0x10: ret -> 0x05
        };
        load_code(program);

        const uint64_t return_site = code_address + 0x05;
        std::set<uint64_t> covered{};
        auto* coverage_hook =
            machine->hook_execution_coverage(code_address, 0x1000, [&](const uint64_t address) { covered.insert(address); });

        size_t stop_hits = 0;
        auto* stop_hook = machine->hook_memory_execution(return_site, [&](cpu_interface&, const uint64_t address) {
            EXPECT_EQ(address, return_site);
            ++stop_hits;
            machine->stop();
        });

        for (size_t i = 0; i < 3; ++i)
        {
            machine->reg(x86_register::rip, code_address);
            machine->reg(x86_register::rsp, stack_address + stack_size - 0x10);
            machine->reg<uint32_t>(x86_register::eax, 0);
            machine->start();

            EXPECT_EQ(stop_hits, i + 1);
            EXPECT_EQ(machine->read_instruction_pointer(), return_site);
            EXPECT_EQ(machine->reg<uint32_t>(x86_register::eax), 43u);
        }

        EXPECT_TRUE(covered.contains(code_address + 0x00));
        EXPECT_TRUE(covered.contains(code_address + 0x09));

        machine->delete_hook(stop_hook);
        machine->delete_hook(coverage_hook);

        std::array<uint8_t, program.size()> observed{};
        ASSERT_TRUE(machine->try_read_memory(code_address, observed.data(), observed.size()));
        EXPECT_EQ(observed, program);
    }

    TEST_F(X8664BackendTest, CompatModeExecutionHookSupportsSnapshotAndReturnRollback)
    {
        if (!machine->supports_exit_free_execution_coverage())
        {
            GTEST_SKIP() << "Compat-mode iretq snapshot test targets KVM";
        }

        constexpr uint64_t low_code = 0x200000;
        constexpr uint64_t low_stack = 0x210000;
        constexpr uint64_t low_gdt = 0x220000;
        ASSERT_TRUE(memory.allocate_memory(low_code, 0x1000, memory_permission::read_exec));
        ASSERT_TRUE(memory.allocate_memory(low_stack, 0x1000, memory_permission::read_write));
        ASSERT_TRUE(memory.allocate_memory(low_gdt, 0x1000, memory_permission::read_write));

        std::array<uint64_t, 16> gdt{};
        gdt[1] = 0x00AF9B000000FFFFull;  // 0x08: ring-0 64-bit code
        gdt[2] = 0x00CF93000000FFFFull;  // 0x10: ring-0 data
        gdt[4] = 0x00CFFB000000FFFFull;  // 0x23: ring-3 32-bit compat code
        gdt[5] = 0x00CFF3000000FFFFull;  // 0x2B: ring-3 data
        gdt[6] = 0x00AFFB000000FFFFull;  // 0x33: ring-3 64-bit code
        gdt[10] = 0x0040F30000000FFFull; // 0x53: ring-3 FS
        machine->write_memory(low_gdt, gdt.data(), sizeof(gdt));
        machine->load_gdt(low_gdt, sizeof(gdt) - 1);

        // 32-bit compatibility mode program:
        //   0x00: call 0x08
        //   0x05: nop          <- return site
        //   0x06: ud2
        //   0x08: mov eax, ebx <- target function entry
        //   0x0A: add eax, 7
        //   0x0D: ret
        const std::array<uint8_t, 14> program32{
            0xE8, 0x03, 0x00, 0x00, 0x00, // call +3 -> 0x08
            0x90,                         // nop
            0x0F, 0x0B,                   // ud2
            0x89, 0xD8,                   // mov eax, ebx
            0x83, 0xC0, 0x07,             // add eax, 7
            0xC3,                         // ret
        };
        machine->write_memory(low_code, program32.data(), program32.size());

        const uint64_t entry_addr = low_code + 0x08;
        const uint64_t return_addr = low_code + 0x05;

        bool entry_hit = false;
        auto* entry_hook = machine->hook_memory_execution(entry_addr, [&](cpu_interface&, const uint64_t address) {
            EXPECT_EQ(address, entry_addr);
            entry_hit = true;
            machine->stop();
        });

        machine->reg<uint16_t>(x86_register::cs, 0x23);
        machine->reg<uint16_t>(x86_register::ss, 0x2B);
        machine->reg<uint16_t>(x86_register::ds, 0x2B);
        machine->reg<uint16_t>(x86_register::es, 0x2B);
        machine->reg<uint16_t>(x86_register::fs, 0x53);
        machine->reg<uint64_t>(x86_register::rip, low_code);
        machine->reg<uint64_t>(x86_register::rsp, low_stack + 0x800);
        machine->reg<uint32_t>(x86_register::ebx, 100);
        machine->start();

        ASSERT_TRUE(entry_hit);
        EXPECT_EQ(machine->reg<uint16_t>(x86_register::cs), 0x23u);
        EXPECT_EQ(machine->read_instruction_pointer(), entry_addr);

        const auto esp = machine->reg<uint32_t>(x86_register::esp);
        EXPECT_EQ(machine->read_memory<uint32_t>(esp), static_cast<uint32_t>(return_addr));

        machine->delete_hook(entry_hook);
        const auto saved_regs = machine->save_registers();
        std::array<std::byte, 0x1000> saved_stack{};
        machine->read_memory(low_stack, saved_stack.data(), saved_stack.size());

        size_t return_hits = 0;
        auto* stop_hook = machine->hook_memory_execution(return_addr, [&](cpu_interface&, const uint64_t address) {
            EXPECT_EQ(address, return_addr);
            ++return_hits;
            machine->stop();
        });

        for (uint32_t input : {10u, 20u, 35u})
        {
            machine->write_memory(low_stack, saved_stack.data(), saved_stack.size());
            machine->restore_registers(saved_regs);
            machine->reg<uint32_t>(x86_register::ebx, input);
            machine->start();

            EXPECT_EQ(machine->reg<uint16_t>(x86_register::cs), 0x23u);
            EXPECT_EQ(machine->read_instruction_pointer(), return_addr);
            EXPECT_EQ(machine->reg<uint32_t>(x86_register::eax), input + 7u);
        }

        EXPECT_EQ(return_hits, 3u);
        machine->delete_hook(stop_hook);
    }

    TEST_F(X8664BackendTest, ExitFreeCoverageSaturatedTransitionRearmsOnDeserializeState)
    {
        if (!machine->supports_exit_free_execution_coverage())
        {
            GTEST_SKIP() << "Backend does not provide exit-free execution coverage";
        }

        const uint64_t gdt_address = data_address;
        std::array<uint64_t, 16> gdt{};
        gdt[1] = 0x00AF9B000000FFFFull; // 0x08: ring-0 64-bit code
        gdt[2] = 0x00CF93000000FFFFull; // 0x10: ring-0 data
        gdt[4] = 0x00CFFB000000FFFFull; // 0x23: ring-3 32-bit compat code
        gdt[5] = 0x00CFF3000000FFFFull; // 0x2B: ring-3 data
        gdt[6] = 0x00AFFB000000FFFFull; // 0x33: ring-3 64-bit code
        machine->write_memory(gdt_address, gdt.data(), sizeof(gdt));
        machine->load_gdt(gdt_address, sizeof(gdt) - 1);

        const std::array<uint8_t, 23> program{
            0x31, 0xC0,       // 0x00: xor eax, eax
            0x48, 0x85, 0xC9, // 0x02: test rcx, rcx
            0x74, 0x07,       // 0x05: jz 0x0E
            0xFF, 0xD3,       // 0x07: call rbx
            0x48, 0xFF, 0xC9, // 0x09: dec rcx
            0x75, 0xF9,       // 0x0C: jnz 0x07
            0x0F, 0x05,       // 0x0E: syscall
            0xFF, 0xC0,       // 0x10: inc eax (Target A)
            0xC3,             // 0x12: ret
            0x83, 0xC0, 0x02, // 0x13: add eax, 2 (Target B)
            0xC3,             // 0x16: ret
        };
        load_code(program);

        const uint64_t target_a = code_address + 0x10;
        const uint64_t target_b = code_address + 0x13;

        machine->reg(x86_register::rip, code_address);
        machine->reg(x86_register::rsp, stack_address + 0x800);
        utils::buffer_serializer saved_state{};
        machine->serialize_state(saved_state, false);

        std::set<uint64_t> covered{};
        auto* hook = machine->hook_execution_coverage(code_address, 0x1000, [&](const uint64_t address) { covered.insert(address); });
        stop_on_syscall();

        // Run 1: execute 64 monomorphic iterations through call rbx -> target_a, saturating the transition.
        machine->reg(x86_register::rcx, uint64_t{64});
        machine->reg(x86_register::rbx, target_a);
        ASSERT_TRUE(run_to_syscall());
        EXPECT_EQ(machine->reg<uint32_t>(x86_register::eax), 64u);
        EXPECT_TRUE(covered.contains(target_a));
        EXPECT_FALSE(covered.contains(target_b));

        // Snapshot restore via deserialize_state must re-arm saturated transitions for the next run.
        utils::buffer_deserializer restore_buffer{saved_state.get_buffer()};
        machine->deserialize_state(restore_buffer, false);

        machine->reg(x86_register::rcx, uint64_t{4});
        machine->reg(x86_register::rbx, target_b);
        ASSERT_TRUE(run_to_syscall());
        EXPECT_EQ(machine->reg<uint32_t>(x86_register::eax), 8u);
        EXPECT_TRUE(covered.contains(target_b));

        machine->delete_hook(hook);
    }

    TEST_F(X8664BackendTest, ExitFreeCoverageProtectsCompatJumpTableAfterNoreturnCall)
    {
        if (!machine->supports_exit_free_execution_coverage())
        {
            GTEST_SKIP() << "Backend does not provide exit-free execution coverage";
        }

        const uint64_t low_code = 0x200000;
        const uint64_t low_stack = 0x210000;
        const uint64_t low_gdt = 0x220000;
        ASSERT_TRUE(memory.allocate_memory(low_code, 0x1000, memory_permission::all));
        ASSERT_TRUE(memory.allocate_memory(low_stack, 0x1000, memory_permission::read_write));
        ASSERT_TRUE(memory.allocate_memory(low_gdt, 0x1000, memory_permission::read_write));

        std::array<uint64_t, 16> gdt{};
        gdt[1] = 0x00AF9B000000FFFFull;  // 0x08: ring-0 64-bit code
        gdt[2] = 0x00CF93000000FFFFull;  // 0x10: ring-0 data
        gdt[4] = 0x00CFFB000000FFFFull;  // 0x23: ring-3 32-bit compat code
        gdt[5] = 0x00CFF3000000FFFFull;  // 0x2B: ring-3 data
        gdt[6] = 0x00AFFB000000FFFFull;  // 0x33: ring-3 64-bit code
        gdt[10] = 0x0040F30000000FFFull; // 0x53: ring-3 FS
        machine->write_memory(low_gdt, gdt.data(), sizeof(gdt));
        machine->load_gdt(low_gdt, sizeof(gdt) - 1);

        const auto table_addr = static_cast<uint32_t>(low_code + 0x18);
        const auto after_helper = static_cast<uint32_t>(low_code + 0x05);
        const auto case0_addr = static_cast<uint32_t>(low_code + 0xCB);
        const auto case1_addr = static_cast<uint32_t>(low_code + 0xD8);
        const auto done_addr = static_cast<uint32_t>(low_code + 0xE2);

        std::array<uint8_t, 0x100> program32{};
        program32.fill(0x90);

        const std::array<uint8_t, 24> entry_code{
            0xE8,
            0x3B,
            0x00,
            0x00,
            0x00, // 0x00: call helper (0x40)
            0x83,
            0xF8,
            0x01, // 0x05: cmp eax, 1
            0x77,
            0x07, // 0x08: ja bad (0x11)
            0xFF,
            0x24,
            0x85, // 0x0A: jmp dword ptr [eax*4 + table]
            static_cast<uint8_t>(table_addr & 0xFFu),
            static_cast<uint8_t>((table_addr >> 8) & 0xFFu),
            static_cast<uint8_t>((table_addr >> 16) & 0xFFu),
            static_cast<uint8_t>((table_addr >> 24) & 0xFFu),
            0xE8,
            0x3A,
            0x00,
            0x00,
            0x00, // 0x11: call abort_stub (0x50)
            0x90,
            0x90, // 0x16: padding
        };
        std::ranges::copy(entry_code, program32.begin());

        const std::array<uint32_t, 2> jump_table{case0_addr, case1_addr};
        std::memcpy(program32.data() + 0x18, jump_table.data(), sizeof(jump_table));

        // 0x40: helper -> add ebx, 1; ret
        program32[0x40] = 0x83;
        program32[0x41] = 0xC3;
        program32[0x42] = 0x01;
        program32[0x43] = 0xC3;

        // 0x50: noreturn abort_stub -> int 0x29
        program32[0x50] = 0xCD;
        program32[0x51] = 0x29;

        // 0xCB: case0 (low byte 0xCB mimics retf opcode if misread as code) -> add ebx, 0x10; jmp done (0xE2)
        program32[0xCB] = 0x83;
        program32[0xCC] = 0xC3;
        program32[0xCD] = 0x10;
        program32[0xCE] = 0xEB;
        program32[0xCF] = 0x12;

        // 0xD8: case1 -> add ebx, 0x20; jmp done (0xE2)
        program32[0xD8] = 0x83;
        program32[0xD9] = 0xC3;
        program32[0xDA] = 0x20;
        program32[0xDB] = 0xEB;
        program32[0xDC] = 0x05;

        // 0xE2: done -> nop; ud2
        program32[0xE2] = 0x90;
        program32[0xE3] = 0x0F;
        program32[0xE4] = 0x0B;

        machine->write_memory(low_code, program32.data(), program32.size());

        machine->reg<uint16_t>(x86_register::cs, 0x23);
        machine->reg<uint16_t>(x86_register::ss, 0x2B);
        machine->reg<uint16_t>(x86_register::ds, 0x2B);
        machine->reg<uint16_t>(x86_register::es, 0x2B);
        machine->reg<uint16_t>(x86_register::fs, 0x53);
        machine->reg<uint64_t>(x86_register::rip, low_code);
        machine->reg<uint64_t>(x86_register::rsp, low_stack + 0x800);
        machine->reg<uint32_t>(x86_register::ebx, 0);

        utils::buffer_serializer saved_state{};
        machine->serialize_state(saved_state, false);

        std::set<uint64_t> covered{};
        auto* cov_hook = machine->hook_execution_coverage(low_code, 0x1000, [&](const uint64_t address) { covered.insert(address); });

        size_t done_hits = 0;
        auto* stop_hook = machine->hook_memory_execution(done_addr, [&](cpu_interface&, const uint64_t address) {
            EXPECT_EQ(address, done_addr);
            ++done_hits;
            machine->stop();
        });

        for (const auto& [case_index, expected_ebx] : std::array<std::pair<uint32_t, uint32_t>, 3>{{{0u, 0x11u}, {0u, 0x11u}, {1u, 0x21u}}})
        {
            utils::buffer_deserializer restore_buffer{saved_state.get_buffer()};
            machine->deserialize_state(restore_buffer, false);
            machine->reg<uint32_t>(x86_register::eax, case_index);
            machine->reg<uint32_t>(x86_register::ebx, 0);
            machine->start();

            EXPECT_EQ(machine->read_instruction_pointer(), done_addr);
            EXPECT_EQ(machine->reg<uint32_t>(x86_register::ebx), expected_ebx);
            EXPECT_EQ(machine->read_memory<uint32_t>(table_addr), case0_addr);
            EXPECT_EQ(machine->read_memory<uint32_t>(table_addr + 4), case1_addr);
        }

        EXPECT_EQ(done_hits, 3u);
        EXPECT_TRUE(covered.contains(after_helper));
        EXPECT_TRUE(covered.contains(case0_addr));
        EXPECT_TRUE(covered.contains(case1_addr));
        EXPECT_FALSE(covered.contains(table_addr));

        machine->delete_hook(stop_hook);
        machine->delete_hook(cov_hook);
    }

    TEST_F(X8664BackendTest, ExitFreeCoverageCompatFastRetJmpRegAndFaultRecovery)
    {
        if (!machine->supports_exit_free_execution_coverage())
        {
            GTEST_SKIP() << "Backend does not provide exit-free execution coverage";
        }

        const uint64_t low_code = 0x200000;
        const uint64_t low_stack = 0x210000;
        const uint64_t low_gdt = 0x220000;
        ASSERT_TRUE(memory.allocate_memory(low_code, 0x1000, memory_permission::all));
        ASSERT_TRUE(memory.allocate_memory(low_stack, 0x1000, memory_permission::read_write));
        ASSERT_TRUE(memory.allocate_memory(low_gdt, 0x1000, memory_permission::read_write));

        std::array<uint64_t, 16> gdt{};
        gdt[1] = 0x00AF9B000000FFFFull;
        gdt[2] = 0x00CF93000000FFFFull;
        gdt[4] = 0x00CFFB000000FFFFull; // 0x23: ring-3 32-bit compat code
        gdt[5] = 0x00CFF3000000FFFFull; // 0x2B: ring-3 data
        gdt[6] = 0x00AFFB000000FFFFull; // 0x33: ring-3 64-bit code
        gdt[10] = 0x0040F30000000FFFull;
        machine->write_memory(low_gdt, gdt.data(), sizeof(gdt));
        machine->load_gdt(low_gdt, sizeof(gdt) - 1);

        const auto jmp_target = static_cast<uint32_t>(low_code + 0x50);
        const auto done_addr = static_cast<uint32_t>(low_code + 0x60);
        const auto ret_fault_entry = static_cast<uint32_t>(low_code + 0x70);

        std::array<uint8_t, 0x80> program32{};
        program32.fill(0x90);

        // 0x00: loop ecx times:
        //   0x00: push 0x12345678        (68 78 56 34 12)
        //   0x05: call stdcall_fn (0x30) (E8 26 00 00 00)
        //   0x0A: call cdecl_fn   (0x40) (E8 31 00 00 00)
        //   0x0F: dec ecx                (49)
        //   0x10: jnz 0x00               (75 EE)
        //   0x12: mov eax, jmp_target    (B8 imm32)
        //   0x17: jmp eax                (FF E0)
        const std::array<uint8_t, 25> loop_code{
            0x68,
            0x78,
            0x56,
            0x34,
            0x12,
            0xE8,
            0x26,
            0x00,
            0x00,
            0x00,
            0xE8,
            0x31,
            0x00,
            0x00,
            0x00,
            0x49,
            0x75,
            0xEE,
            0xB8,
            static_cast<uint8_t>(jmp_target & 0xFFu),
            static_cast<uint8_t>((jmp_target >> 8) & 0xFFu),
            static_cast<uint8_t>((jmp_target >> 16) & 0xFFu),
            static_cast<uint8_t>((jmp_target >> 24) & 0xFFu),
            0xFF,
            0xE0,
        };
        std::ranges::copy(loop_code, program32.begin());

        // 0x30: stdcall_fn -> add ebx, 2; ret 4
        program32[0x30] = 0x83;
        program32[0x31] = 0xC3;
        program32[0x32] = 0x02;
        program32[0x33] = 0xC2;
        program32[0x34] = 0x04;
        program32[0x35] = 0x00;

        // 0x40: cdecl_fn -> add ebx, 1; ret
        program32[0x40] = 0x83;
        program32[0x41] = 0xC3;
        program32[0x42] = 0x01;
        program32[0x43] = 0xC3;

        // 0x50: jmp_target -> add ebx, 10; jmp done (0x60)
        program32[0x50] = 0x83;
        program32[0x51] = 0xC3;
        program32[0x52] = 0x0A;
        program32[0x53] = 0xEB;
        program32[0x54] = 0x0B;

        // 0x60: done -> nop; ud2
        program32[0x60] = 0x90;
        program32[0x61] = 0x0F;
        program32[0x62] = 0x0B;

        // 0x70: ret_fault_entry -> xor esp, esp; jmp cdecl_fn (0x40) -> faults on ret with esp == 0
        program32[0x70] = 0x31;
        program32[0x71] = 0xE4;
        program32[0x72] = 0xEB;
        program32[0x73] = 0xCC; // 0x74 + (-0x34) = 0x40

        machine->write_memory(low_code, program32.data(), program32.size());

        machine->reg<uint16_t>(x86_register::cs, 0x23);
        machine->reg<uint16_t>(x86_register::ss, 0x2B);
        machine->reg<uint16_t>(x86_register::ds, 0x2B);
        machine->reg<uint16_t>(x86_register::es, 0x2B);
        machine->reg<uint16_t>(x86_register::fs, 0x53);
        machine->reg<uint64_t>(x86_register::rip, low_code);
        machine->reg<uint64_t>(x86_register::rsp, low_stack + 0x800);

        utils::buffer_serializer saved_state{};
        machine->serialize_state(saved_state, false);

        std::set<uint64_t> covered{};
        auto* cov_hook = machine->hook_execution_coverage(low_code, 0x1000, [&](const uint64_t address) { covered.insert(address); });

        size_t done_hits = 0;
        auto* stop_hook = machine->hook_memory_execution(done_addr, [&](cpu_interface&, const uint64_t) {
            ++done_hits;
            machine->stop();
        });

        // Run 40 iterations across 3 runs (hop 1: ret 4 -> 0x0A; hop 2: ret -> 0x0F/0x17; hop 3: jmp eax -> jmp_target).
        for (int run = 0; run < 3; ++run)
        {
            utils::buffer_deserializer restore_buffer{saved_state.get_buffer()};
            machine->deserialize_state(restore_buffer, false);
            machine->reg<uint32_t>(x86_register::ecx, 40u);
            machine->reg<uint32_t>(x86_register::ebx, 0u);
            machine->start();

            EXPECT_EQ(machine->read_instruction_pointer(), done_addr);
            EXPECT_EQ(machine->reg<uint32_t>(x86_register::ebx), 40u * 3u + 10u);
            EXPECT_EQ(machine->reg<uint32_t>(x86_register::esp), static_cast<uint32_t>(low_stack + 0x800));
        }

        EXPECT_EQ(done_hits, 3u);
        EXPECT_TRUE(covered.contains(low_code + 0x0A));
        EXPECT_TRUE(covered.contains(low_code + 0x0F));
        EXPECT_TRUE(covered.contains(jmp_target));

        // Now verify corrupted esp == 0 at a fast-ret site recovers cleanly and delivers a native ring-3 #PF.
        bool saw_fault = false;
        uint64_t fault_addr = UINT64_MAX;
        uint64_t fault_rip = 0;
        auto* fault_hook =
            machine->hook_memory_violation([&](cpu_interface&, const uint64_t address, size_t, memory_operation, memory_violation_type) {
                saw_fault = true;
                fault_addr = address;
                fault_rip = machine->read_instruction_pointer();
                machine->stop();
                return memory_violation_continuation::stop;
            });

        utils::buffer_deserializer restore_buffer{saved_state.get_buffer()};
        machine->deserialize_state(restore_buffer, false);
        machine->reg<uint64_t>(x86_register::rip, ret_fault_entry);
        machine->start();

        EXPECT_TRUE(saw_fault);
        EXPECT_EQ(fault_addr, 0u);
        EXPECT_EQ(fault_rip, low_code + 0x43);

        machine->delete_hook(fault_hook);
        machine->delete_hook(stop_hook);
        machine->delete_hook(cov_hook);
    }

    TEST_F(X8664BackendTest, ExitFreeCoverageHandlesPageCrossingSaturatedCallFallthroughRearmAndKeptRemap)
    {
        if (!machine->supports_exit_free_execution_coverage())
        {
            GTEST_SKIP() << "Backend does not provide exit-free execution coverage";
        }

        const uint64_t two_page_code = base_address + 0x70000;
        ASSERT_TRUE(memory.allocate_memory(two_page_code, 0x2000, memory_permission::read_exec));

        const uint64_t gdt_address = data_address;
        std::array<uint64_t, 16> gdt{};
        gdt[1] = 0x00AF9B000000FFFFull;
        gdt[2] = 0x00CF93000000FFFFull;
        gdt[4] = 0x00CFFB000000FFFFull;
        gdt[5] = 0x00CFF3000000FFFFull;
        gdt[6] = 0x00AFFB000000FFFFull;
        machine->write_memory(gdt_address, gdt.data(), sizeof(gdt));
        machine->load_gdt(gdt_address, sizeof(gdt) - 1);

        // Place a basic block straddling the 4 KiB page boundary (0xFF8 -> 0x1000) that calls a helper 64 times
        // (saturating the helper's ret), then calls the helper from a second site and jumps to a final block.
        std::array<uint8_t, 0x2000> code{};
        code.fill(0x90);

        const uint64_t entry = two_page_code + 0xFF8;
        const uint64_t after_second_call = two_page_code + 0x1013;
        const uint64_t final_block = two_page_code + 0x1030;
        const uint64_t helper_addr = two_page_code + 0x1050;

        // 0xFF8: mov ecx, 64 (B9 40 00 00 00) -> 5 bytes (ends at 0xFFD)
        // 0xFFD: add eax, 1 (83 C0 01) -> 3 bytes (ends at 0x1000)
        // 0x1000: mov edx, 1 (BA 01 00 00 00) -> 5 bytes (ends at 0x1005)
        // 0x1005: call helper (+0x46 -> 0x1050) (E8 46 00 00 00)
        // 0x100A: dec ecx (FF C9)
        // 0x100C: jnz 0x1005 (75 F7)
        // 0x100E: call helper (+0x3D -> 0x1050) (E8 3D 00 00 00)
        // 0x1013: add eax, 10 (83 C0 0A) -> after_second_call
        // 0x1016: jmp final_block (+0x18 -> 0x1030) (EB 18)
        const std::array<uint8_t, 32> main_seq{
            0xB9, 0x40, 0x00, 0x00, 0x00, 0x83, 0xC0, 0x01, 0xBA, 0x01, 0x00, 0x00, 0x00, 0xE8, 0x46, 0x00,
            0x00, 0x00, 0xFF, 0xC9, 0x75, 0xF7, 0xE8, 0x3D, 0x00, 0x00, 0x00, 0x83, 0xC0, 0x0A, 0xEB, 0x18,
        };
        std::ranges::copy(main_seq, code.begin() + 0xFF8);

        // 0x1030: add eax, 5; syscall
        code[0x1030] = 0x83;
        code[0x1031] = 0xC0;
        code[0x1032] = 0x05;
        code[0x1033] = 0x0F;
        code[0x1034] = 0x05;

        // 0x1050: add eax, 2; rep ret (F3 C3)
        code[0x1050] = 0x83;
        code[0x1051] = 0xC0;
        code[0x1052] = 0x02;
        code[0x1053] = 0xF3;
        code[0x1054] = 0xC3;

        machine->write_memory(two_page_code, code.data(), code.size());
        machine->reg(x86_register::rip, entry);
        machine->reg(x86_register::rsp, stack_address + 0x800);
        machine->reg(x86_register::rax, uint64_t{0});

        utils::buffer_serializer saved_state{};
        machine->serialize_state(saved_state, false);

        std::set<uint64_t> run1{};
        std::set<uint64_t>* active = &run1;
        auto* cov_hook = machine->hook_execution_coverage(two_page_code, 0x2000, [&](const uint64_t address) { active->insert(address); });
        stop_on_syscall();

        ASSERT_TRUE(run_to_syscall());
        EXPECT_EQ(machine->reg<uint32_t>(x86_register::eax), 1u + 65u * 2u + 10u + 5u);
        EXPECT_TRUE(run1.contains(entry));
        EXPECT_TRUE(run1.contains(helper_addr));
        EXPECT_TRUE(run1.contains(after_second_call));
        EXPECT_TRUE(run1.contains(final_block));

        // Full-coverage measurement pass re-reports all previously fired blocks cleanly.
        std::set<uint64_t> run2{};
        active = &run2;
        const auto previously_fired = machine->begin_full_execution_coverage();
        utils::buffer_deserializer restore2{saved_state.get_buffer()};
        machine->deserialize_state(restore2, false);
        ASSERT_TRUE(run_to_syscall());
        machine->end_full_execution_coverage(previously_fired);
        EXPECT_TRUE(run2.contains(entry));
        EXPECT_TRUE(run2.contains(helper_addr));
        EXPECT_TRUE(run2.contains(after_second_call));
        EXPECT_TRUE(run2.contains(final_block));

        // Subsequent normal run remains incremental (already-fired blocks stay retired).
        std::set<uint64_t> run3{};
        active = &run3;
        utils::buffer_deserializer restore3{saved_state.get_buffer()};
        machine->deserialize_state(restore3, false);
        ASSERT_TRUE(run_to_syscall());
        EXPECT_TRUE(run3.empty());

        // unmap_memory_keeping + remap_kept_memory must restore original bytes so no orphaned INT3 faults occur.
        ASSERT_TRUE(machine->unmap_memory_keeping(two_page_code, 0x2000));
        ASSERT_TRUE(machine->remap_kept_memory(two_page_code, 0x2000, memory_permission::read_exec));
        utils::buffer_deserializer restore4{saved_state.get_buffer()};
        machine->deserialize_state(restore4, false);
        ASSERT_TRUE(run_to_syscall());
        EXPECT_EQ(machine->reg<uint32_t>(x86_register::eax), 1u + 65u * 2u + 10u + 5u);

        machine->delete_hook(cov_hook);
    }

    TEST_F(X8664BackendTest, ExitFreeCoverageSeedsExportsDiscoversIndirectTargetImmediatelyAndRejectsSupervisorRsp)
    {
        if (!machine->supports_exit_free_execution_coverage())
        {
            GTEST_SKIP() << "Backend does not provide exit-free execution coverage";
        }

        const uint64_t caller_page = base_address + 0x80000;
        const uint64_t target_page = base_address + 0x90000;
        ASSERT_TRUE(memory.allocate_memory(caller_page, 0x1000, memory_permission::read_exec));
        ASSERT_TRUE(memory.allocate_memory(target_page, 0x1000, memory_permission::read_exec));

        const uint64_t gdt_address = data_address;
        std::array<uint64_t, 16> gdt{};
        gdt[1] = 0x00AF9B000000FFFFull;
        gdt[2] = 0x00CF93000000FFFFull;
        gdt[4] = 0x00CFFB000000FFFFull;
        gdt[5] = 0x00CFF3000000FFFFull;
        gdt[6] = 0x00AFFB000000FFFFull;
        machine->write_memory(gdt_address, gdt.data(), sizeof(gdt));
        machine->load_gdt(gdt_address, sizeof(gdt) - 1);

        const uint64_t export_a = target_page + 0x00;
        const uint64_t export_b = target_page + 0x20;
        const uint64_t indirect_sub = target_page + 0x40;
        const uint64_t indirect_branch = target_page + 0x60;
        const uint64_t fast_ret_site = target_page + 0x80;

        // target_page:
        // 0x00 (export_a): add eax, 1; ret
        // 0x20 (export_b): mov rbx, indirect_sub; jmp rbx
        // 0x40 (indirect_sub): test eax, eax; jnz indirect_branch (0x60); ret
        // 0x60 (indirect_branch): add eax, 0x100; ret
        // 0x80 (fast_ret_site): ret
        std::array<uint8_t, 0x100> target_code{};
        target_code.fill(0x90);
        target_code[0x00] = 0x83;
        target_code[0x01] = 0xC0;
        target_code[0x02] = 0x01;
        target_code[0x03] = 0xC3;

        target_code[0x20] = 0x48;
        target_code[0x21] = 0xBB; // mov rbx, imm64
        std::memcpy(target_code.data() + 0x22, &indirect_sub, sizeof(indirect_sub));
        target_code[0x2A] = 0xFF;
        target_code[0x2B] = 0xE3; // jmp rbx

        target_code[0x40] = 0x85;
        target_code[0x41] = 0xC0; // test eax, eax
        target_code[0x42] = 0x75;
        target_code[0x43] = 0x1C; // jnz 0x60
        target_code[0x44] = 0xC3;

        target_code[0x60] = 0x05;
        target_code[0x61] = 0x00;
        target_code[0x62] = 0x01;
        target_code[0x63] = 0x00;
        target_code[0x64] = 0x00; // add eax, 0x100
        target_code[0x65] = 0xC3;

        target_code[0x80] = 0xC3;
        machine->write_memory(target_page, target_code.data(), target_code.size());

        // caller_page (OUTSIDE coverage range):
        // 0x00: mov r10, export_a; call r10; test rcx, rcx; jz done; mov r10, export_b; call r10; done: syscall
        std::array<uint8_t, 0x40> caller_code{};
        caller_code.fill(0x90);
        size_t off = 0;
        caller_code[off++] = 0x49;
        caller_code[off++] = 0xBA;
        std::memcpy(caller_code.data() + off, &export_a, sizeof(export_a));
        off += 8;
        caller_code[off++] = 0x41;
        caller_code[off++] = 0xFF;
        caller_code[off++] = 0xD2; // call r10
        caller_code[off++] = 0x48;
        caller_code[off++] = 0x85;
        caller_code[off++] = 0xC9; // test rcx, rcx
        caller_code[off++] = 0x74;
        caller_code[off++] = 0x0D; // jz +13 (skip mov r10 + call r10)
        caller_code[off++] = 0x49;
        caller_code[off++] = 0xBA;
        std::memcpy(caller_code.data() + off, &export_b, sizeof(export_b));
        off += 8;
        caller_code[off++] = 0x41;
        caller_code[off++] = 0xFF;
        caller_code[off++] = 0xD2; // call r10
        caller_code[off++] = 0x0F;
        caller_code[off++] = 0x05; // syscall
        machine->write_memory(caller_page, caller_code.data(), caller_code.size());

        machine->reg(x86_register::rip, caller_page);
        machine->reg(x86_register::rsp, stack_address + 0x800);
        machine->reg(x86_register::rax, uint64_t{0});

        utils::buffer_serializer saved_state{};
        machine->serialize_state(saved_state, false);

        std::set<uint64_t> covered{};
        auto* cov_hook = machine->hook_execution_coverage(target_page, 0x1000, [&](const uint64_t address) { covered.insert(address); });
        const std::array<uint64_t, 3> seeds{export_a, export_b, fast_ret_site};
        machine->seed_execution_coverage(seeds);
        stop_on_syscall();

        // Run 1: caller enters export_a only (setting coverage_target_discovered_ = true).
        machine->reg(x86_register::rcx, uint64_t{0});
        ASSERT_TRUE(run_to_syscall());
        EXPECT_EQ(machine->reg<uint32_t>(x86_register::eax), 1u);
        EXPECT_TRUE(covered.contains(export_a));
        EXPECT_FALSE(covered.contains(export_b));

        // Run 2: caller enters export_b (seeded export) which does jmp rbx -> indirect_sub -> indirect_branch
        // with NO syscalls in between. Both export_b AND indirect_branch must be covered immediately on Run 2.
        utils::buffer_deserializer restore2{saved_state.get_buffer()};
        machine->deserialize_state(restore2, false);
        machine->reg(x86_register::rcx, uint64_t{1});
        ASSERT_TRUE(run_to_syscall());
        EXPECT_EQ(machine->reg<uint32_t>(x86_register::eax), 0x101u);
        EXPECT_TRUE(covered.contains(export_b));
        EXPECT_TRUE(covered.contains(indirect_sub));
        EXPECT_TRUE(covered.contains(indirect_branch));

        // Verify 64-bit fast ret with supervisor RSP (0xFFFF800000000000) faults natively in ring 3 instead of
        // reading internal CPL0 memory.
        bool saw_fault = false;
        uint64_t fault_rip = 0;
        auto* fault_hook = machine->hook_memory_violation([&](cpu_interface&, uint64_t, size_t, memory_operation, memory_violation_type) {
            saw_fault = true;
            fault_rip = machine->read_instruction_pointer();
            machine->stop();
            return memory_violation_continuation::stop;
        });

        utils::buffer_deserializer restore3{saved_state.get_buffer()};
        machine->deserialize_state(restore3, false);
        machine->reg(x86_register::rip, fast_ret_site);
        machine->reg(x86_register::rsp, uint64_t{0xFFFF800000000000ull});
        machine->start();

        EXPECT_TRUE(saw_fault);
        EXPECT_EQ(fault_rip, fast_ret_site);

        machine->delete_hook(fault_hook);
        machine->delete_hook(cov_hook);
    }

    TEST_F(X8664BackendTest, ExitFreeCoveragePreemptionDoesNotLeakExceptionsAcrossThreadSwitch)
    {
        if (!machine->supports_exit_free_execution_coverage() || !machine->is_stop_thread_safe())
        {
            GTEST_SKIP() << "Backend does not support thread-safe stop with exit-free execution coverage";
        }

        const uint64_t code_a = base_address + 0x80000;
        const uint64_t code_b = base_address + 0x90000;
        const uint64_t stack_a = base_address + 0xA0000;
        const uint64_t stack_b = base_address + 0xB0000;
        const uint64_t jump_table = base_address + 0xC0000;

        ASSERT_TRUE(memory.allocate_memory(code_a, 0x1000, memory_permission::read_exec));
        ASSERT_TRUE(memory.allocate_memory(code_b, 0x1000, memory_permission::read_exec));
        ASSERT_TRUE(memory.allocate_memory(stack_a, 0x1000, memory_permission::read_write));
        ASSERT_TRUE(memory.allocate_memory(stack_b, 0x1000, memory_permission::read_write));
        ASSERT_TRUE(memory.allocate_memory(jump_table, 0x1000, memory_permission::read_write));

        const uint64_t gdt_address = data_address;
        std::array<uint64_t, 16> gdt{};
        gdt[1] = 0x00AF9B000000FFFFull;
        gdt[2] = 0x00CF93000000FFFFull;
        gdt[4] = 0x00CFFB000000FFFFull;
        gdt[5] = 0x00CFF3000000FFFFull;
        gdt[6] = 0x00AFFB000000FFFFull;
        machine->write_memory(gdt_address, gdt.data(), sizeof(gdt));
        machine->load_gdt(gdt_address, sizeof(gdt) - 1);

        // Thread A executes a tight loop of indirect calls/jumps that trigger coverage #BP/#DB traps continuously.
        // 0x00: xor ecx, ecx
        // 0x02: mov eax, ecx; and eax, 1; mov rax, [jump_table + rax*8]; inc rcx; call rax; jmp 0x02
        // 0x20: nop; ret
        // 0x30: nop; ret
        const std::array<uint64_t, 2> targets{code_a + 0x20, code_a + 0x30};
        machine->write_memory(jump_table, targets.data(), sizeof(targets));

        std::array<uint8_t, 0x40> prog_a{};
        prog_a.fill(0x90);
        size_t off = 0;
        prog_a[off++] = 0x31;
        prog_a[off++] = 0xC9; // xor ecx, ecx
        const size_t loop_off = off;
        prog_a[off++] = 0x89;
        prog_a[off++] = 0xC8; // mov eax, ecx
        prog_a[off++] = 0x83;
        prog_a[off++] = 0xE0;
        prog_a[off++] = 0x01; // and eax, 1
        prog_a[off++] = 0x48;
        prog_a[off++] = 0xBA;
        std::memcpy(prog_a.data() + off, &jump_table, sizeof(jump_table));
        off += 8; // mov rdx, jump_table
        prog_a[off++] = 0x48;
        prog_a[off++] = 0x8B;
        prog_a[off++] = 0x04;
        prog_a[off++] = 0xC2; // mov rax, [rdx + rax*8]
        prog_a[off++] = 0x48;
        prog_a[off++] = 0xFF;
        prog_a[off++] = 0xC1; // inc rcx
        prog_a[off++] = 0xFF;
        prog_a[off++] = 0xD0; // call rax
        prog_a[off++] = 0xEB;
        const auto rel_disp = static_cast<uint8_t>(static_cast<int8_t>(loop_off) - static_cast<int8_t>(off + 1));
        prog_a[off++] = rel_disp; // jmp loop
        prog_a[0x20] = 0x90;
        prog_a[0x21] = 0xC3; // ret
        prog_a[0x30] = 0x90;
        prog_a[0x31] = 0xC3; // ret
        machine->write_memory(code_a, prog_a.data(), prog_a.size());

        // Thread B runs outside the coverage range and immediately executes ret + syscall (no INT3 anywhere).
        std::array<uint8_t, 0x20> prog_b{};
        prog_b.fill(0x90);
        prog_b[0x00] = 0xC3; // ret -> lands at code_b + 0x10
        prog_b[0x10] = 0x0F;
        prog_b[0x11] = 0x05; // syscall
        machine->write_memory(code_b, prog_b.data(), prog_b.size());

        // Save initial Thread B context (analogous to a background thread waking from NtDelayExecution).
        const uint64_t b_return_addr = code_b + 0x10;
        machine->write_memory(stack_b + 0x800, &b_return_addr, sizeof(b_return_addr));

        int unexpected_interrupt = -1;
        uint64_t unexpected_rip = 0;
        auto* int_hook = machine->hook_interrupt([&](cpu_interface&, const int interrupt) {
            unexpected_interrupt = interrupt;
            unexpected_rip = machine->read_instruction_pointer();
            machine->stop();
        });

        bool hit_syscall = false;
        auto* sys_hook = machine->hook_instruction(x86_hookable_instructions::syscall, [&](cpu_interface&, uint64_t) {
            hit_syscall = true;
            machine->stop();
            return instruction_hook_continuation::skip_instruction;
        });

        std::atomic_uint64_t armed_epoch{0};
        std::atomic_uint64_t signaled_epoch{0};
        size_t coverage_events = 0;
        bool stop_in_cov = false;
        auto* cov_hook = machine->hook_execution_coverage(code_a, 0x1000, [&](const uint64_t) {
            ++coverage_events;
            if (stop_in_cov)
            {
                machine->stop();
            }
        });

        // Deterministic trigger hook at loop head signals the async stopper once Thread A is inside the coverage loop.
        auto* loop_probe = machine->hook_memory_execution(code_a + 0x02, [&](cpu_interface&, uint64_t) {
            if (const auto target = armed_epoch.load(std::memory_order_acquire);
                target != 0 && signaled_epoch.load(std::memory_order_relaxed) < target)
            {
                signaled_epoch.store(target, std::memory_order_release);
                signaled_epoch.notify_one();
            }
        });

        machine->reg(x86_register::rip, code_b);
        machine->reg(x86_register::rsp, stack_b + 0x800);
        const auto saved_thread_b = machine->save_registers();

        // Set up Thread A context.
        machine->reg(x86_register::rip, code_a);
        machine->reg(x86_register::rsp, stack_a + 0x800);
        auto saved_thread_a = machine->save_registers();

        const auto verify_thread_b = [&](const bool use_restore_registers) {
            hit_syscall = false;
            if (use_restore_registers)
            {
                machine->restore_registers(saved_thread_b);
            }
            else
            {
                machine->reg(x86_register::rip, code_b);
                machine->reg(x86_register::rsp, stack_b + 0x800);
            }
            machine->start();
            ASSERT_EQ(unexpected_interrupt, -1)
                << "Spurious interrupt " << unexpected_interrupt << " leaked into Thread B at 0x" << std::hex << unexpected_rip;
            ASSERT_TRUE(hit_syscall);
        };

        // 1. Deterministic stop directly inside the coverage callback.
        stop_in_cov = true;
        machine->restore_registers(saved_thread_a);
        machine->start();
        EXPECT_GT(coverage_events, 0u);
        ASSERT_EQ(unexpected_interrupt, -1) << "Spurious interrupt " << unexpected_interrupt << " on Thread A at 0x" << std::hex
                                            << unexpected_rip;
        EXPECT_EQ(machine->reg<uint64_t>(x86_register::rflags) & (uint64_t{1} << 8), 0u);
        saved_thread_a = machine->save_registers();
        verify_thread_b(true);
        verify_thread_b(false);

        // 2. Asynchronous stop synchronized on loop entry inside the active coverage region (no fixed sleeps).
        stop_in_cov = false;
        {
            std::atomic_bool done{false};
            std::jthread kicker([&] {
                uint64_t handled_epoch = 0;
                while (true)
                {
                    signaled_epoch.wait(handled_epoch, std::memory_order_acquire);
                    if (done.load(std::memory_order_acquire))
                    {
                        break;
                    }
                    handled_epoch = signaled_epoch.load(std::memory_order_acquire);
                    machine->stop();
                }
            });
            const auto stop_kicker = utils::finally([&] {
                done.store(true, std::memory_order_release);
                signaled_epoch.fetch_add(1, std::memory_order_release);
                signaled_epoch.notify_one();
                if (kicker.joinable())
                {
                    kicker.join();
                }
            });

            for (uint64_t iter = 1; iter <= 20 && unexpected_interrupt < 0; ++iter)
            {
                machine->restore_registers(saved_thread_a);
                armed_epoch.store(iter, std::memory_order_release);
                machine->start();
                ASSERT_EQ(signaled_epoch.load(std::memory_order_acquire), iter);
                saved_thread_a = machine->save_registers();
                ASSERT_EQ(unexpected_interrupt, -1)
                    << "Spurious interrupt " << unexpected_interrupt << " on Thread A at 0x" << std::hex << unexpected_rip;
                EXPECT_EQ(machine->reg<uint64_t>(x86_register::rflags) & (uint64_t{1} << 8), 0u);

                verify_thread_b((iter % 2) == 0);
            }
        }

        machine->delete_hook(loop_probe);
        machine->delete_hook(cov_hook);
        machine->delete_hook(sys_hook);
        machine->delete_hook(int_hook);
    }

    TEST_F(X8664BackendTest, StaticExecutionCoverageTracksBlocksRearmsAndCoexistsWithExecutionHooks)
    {
        if (!machine->supports_exit_free_execution_coverage())
        {
            GTEST_SKIP() << "Backend does not support exit-free execution coverage";
        }

        const uint64_t gdt_address = data_address;
        std::array<uint64_t, 16> gdt{};
        gdt[1] = 0x00AF9B000000FFFFull;
        gdt[2] = 0x00CF93000000FFFFull;
        gdt[4] = 0x00CFFB000000FFFFull;
        gdt[5] = 0x00CFF3000000FFFFull;
        gdt[6] = 0x00AFFB000000FFFFull;
        machine->write_memory(gdt_address, gdt.data(), sizeof(gdt));
        machine->load_gdt(gdt_address, sizeof(gdt) - 1);

        const uint64_t code_page = base_address + 0xD0000;
        const uint64_t stack_page = base_address + 0xE0000;
        ASSERT_TRUE(memory.allocate_memory(code_page, 0x1000, memory_permission::read_exec));
        ASSERT_TRUE(memory.allocate_memory(stack_page, 0x1000, memory_permission::read_write));

        // 0x00: test rdi, rdi; jnz 0x10; jmp 0x20
        // 0x10: mov eax, 1; jmp 0x30
        // 0x20: mov eax, 2; jmp 0x30
        // 0x30: nop; syscall
        std::array<uint8_t, 0x40> code{};
        code.fill(0x90);
        // 0x00: 48 85 ff (test rdi, rdi); 75 0b (jnz +11 -> 0x10); eb 19 (jmp +25 -> 0x20)
        code[0x00] = 0x48;
        code[0x01] = 0x85;
        code[0x02] = 0xFF;
        code[0x03] = 0x75;
        code[0x04] = 0x0B;
        code[0x05] = 0xEB;
        code[0x06] = 0x19;
        // 0x10: b8 01 00 00 00 (mov eax, 1); eb 19 (jmp +25 -> 0x30)
        code[0x10] = 0xB8;
        code[0x11] = 0x01;
        code[0x12] = 0x00;
        code[0x13] = 0x00;
        code[0x14] = 0x00;
        code[0x15] = 0xEB;
        code[0x16] = 0x19;
        // 0x20: b8 02 00 00 00 (mov eax, 2); eb 09 (jmp +9 -> 0x30)
        code[0x20] = 0xB8;
        code[0x21] = 0x02;
        code[0x22] = 0x00;
        code[0x23] = 0x00;
        code[0x24] = 0x00;
        code[0x25] = 0xEB;
        code[0x26] = 0x09;
        // 0x30: 90 (nop); 0f 05 (syscall)
        code[0x30] = 0x90;
        code[0x31] = 0x0F;
        code[0x32] = 0x05;
        machine->write_memory(code_page, code.data(), code.size());

        bool hit_syscall = false;
        auto* sys_hook = machine->hook_instruction(x86_hookable_instructions::syscall, [&](cpu_interface&, uint64_t) {
            hit_syscall = true;
            machine->stop();
            return instruction_hook_continuation::skip_instruction;
        });

        size_t exec_hook_hits = 0;
        auto* exec_hook = machine->hook_memory_execution(code_page + 0x30, [&](cpu_interface&, const uint64_t addr) {
            EXPECT_EQ(addr, code_page + 0x30);
            ++exec_hook_hits;
        });

        std::vector<uint64_t> fired{};
        const std::array<uint64_t, 4> static_blocks{code_page + 0x00, code_page + 0x10, code_page + 0x20, code_page + 0x30};
        auto* cov_hook =
            machine->hook_static_execution_coverage(code_page, 0x1000, static_blocks, [&](const uint64_t addr) { fired.push_back(addr); });

        // try_read_memory must mask all INT3 patches back to original bytes.
        std::array<uint8_t, 0x40> read_back{};
        ASSERT_TRUE(machine->try_read_memory(code_page, read_back.data(), read_back.size()));
        EXPECT_EQ(read_back, code);

        // Run 1: rdi = 0 -> executes 0x00 -> 0x20 -> 0x30 (coexisting exec hook + coverage).
        machine->reg(x86_register::rip, code_page);
        machine->reg(x86_register::rsp, stack_page + 0x800);
        machine->reg<uint64_t>(x86_register::rdi, 0);
        hit_syscall = false;
        machine->start();
        EXPECT_TRUE(hit_syscall);
        EXPECT_EQ(machine->reg<uint32_t>(x86_register::eax), 2u);
        EXPECT_EQ(exec_hook_hits, 1u);
        std::unordered_set<uint64_t> seen(fired.begin(), fired.end());
        EXPECT_TRUE(seen.contains(code_page + 0x00));
        EXPECT_FALSE(seen.contains(code_page + 0x10));
        EXPECT_TRUE(seen.contains(code_page + 0x20));
        EXPECT_TRUE(seen.contains(code_page + 0x30));

        // Run 2: same path -> one-shot blocks are retired, so zero new coverage events fire.
        fired.clear();
        machine->reg(x86_register::rip, code_page);
        machine->reg(x86_register::rsp, stack_page + 0x800);
        machine->reg<uint64_t>(x86_register::rdi, 0);
        hit_syscall = false;
        machine->start();
        EXPECT_TRUE(hit_syscall);
        EXPECT_EQ(exec_hook_hits, 2u);
        EXPECT_TRUE(fired.empty());

        // Run 3: rdi = 1 -> hits previously unseen block 0x10 only.
        fired.clear();
        machine->reg(x86_register::rip, code_page);
        machine->reg(x86_register::rsp, stack_page + 0x800);
        machine->reg<uint64_t>(x86_register::rdi, 1);
        hit_syscall = false;
        machine->start();
        EXPECT_TRUE(hit_syscall);
        EXPECT_EQ(machine->reg<uint32_t>(x86_register::eax), 1u);
        ASSERT_EQ(fired.size(), 1u);
        EXPECT_EQ(fired[0], code_page + 0x10);

        // Full-coverage measurement re-arms all previously fired blocks, then restores retired state.
        fired.clear();
        const auto previously_fired = machine->begin_full_execution_coverage();
        EXPECT_EQ(previously_fired.size(), 4u);
        machine->reg(x86_register::rip, code_page);
        machine->reg(x86_register::rsp, stack_page + 0x800);
        machine->reg<uint64_t>(x86_register::rdi, 0);
        hit_syscall = false;
        machine->start();
        machine->end_full_execution_coverage(previously_fired);
        EXPECT_TRUE(hit_syscall);
        std::unordered_set<uint64_t> full_seen(fired.begin(), fired.end());
        EXPECT_EQ(full_seen.size(), 3u);
        EXPECT_TRUE(full_seen.contains(code_page + 0x00));
        EXPECT_TRUE(full_seen.contains(code_page + 0x20));
        EXPECT_TRUE(full_seen.contains(code_page + 0x30));

        // Rearm one block (0x20) explicitly and verify it fires again.
        fired.clear();
        const std::array<uint64_t, 1> to_rearm{code_page + 0x20};
        machine->rearm_execution_coverage_blocks(to_rearm);
        machine->reg(x86_register::rip, code_page);
        machine->reg(x86_register::rsp, stack_page + 0x800);
        machine->reg<uint64_t>(x86_register::rdi, 0);
        hit_syscall = false;
        machine->start();
        EXPECT_TRUE(hit_syscall);
        ASSERT_EQ(fired.size(), 1u);
        EXPECT_EQ(fired[0], code_page + 0x20);

        machine->delete_hook(cov_hook);
        machine->delete_hook(exec_hook);
        machine->delete_hook(sys_hook);

        // After teardown, all original bytes must be cleanly restored.
        read_back.fill(0);
        ASSERT_TRUE(machine->try_read_memory(code_page, read_back.data(), read_back.size()));
        EXPECT_EQ(read_back, code);
    }

    TEST_F(X8664BackendTest, PreemptionDuringFaultsAndExecutionHooksDoesNotLeakTrapFlag)
    {
        if (!machine->supports_exit_free_execution_coverage() || !machine->is_stop_thread_safe())
        {
            GTEST_SKIP() << "Backend does not support thread-safe stop with exit-free execution coverage";
        }

        const uint64_t gdt_address = data_address;
        std::array<uint64_t, 16> gdt{};
        gdt[1] = 0x00AF9B000000FFFFull;
        gdt[2] = 0x00CF93000000FFFFull;
        gdt[4] = 0x00CFFB000000FFFFull;
        gdt[5] = 0x00CFF3000000FFFFull;
        gdt[6] = 0x00AFFB000000FFFFull;
        machine->write_memory(gdt_address, gdt.data(), sizeof(gdt));
        machine->load_gdt(gdt_address, sizeof(gdt) - 1);

        const uint64_t code_a = base_address + 0xF0000;
        const uint64_t code_b = base_address + 0xF4000;
        const uint64_t stack_a = base_address + 0xF8000;
        const uint64_t stack_b = base_address + 0xFC000;
        ASSERT_TRUE(memory.allocate_memory(code_a, 0x1000, memory_permission::read_exec));
        ASSERT_TRUE(memory.allocate_memory(code_b, 0x1000, memory_permission::read_exec));
        ASSERT_TRUE(memory.allocate_memory(stack_a, 0x1000, memory_permission::read_write));
        ASSERT_TRUE(memory.allocate_memory(stack_b, 0x1000, memory_permission::read_write));

        // Thread A loops through:
        // 0x00: xor ecx, ecx
        // 0x02: mov eax, [rcx]  (2 bytes: 8B 01 -> triggers #PF; violation hook skips 2 bytes)
        // 0x04: nop             (execution hook installed here; forces TF single-step re-arm)
        // 0x05: nop
        // 0x06: jmp 0x02        (EB FA)
        std::array<uint8_t, 0x20> prog_a{};
        prog_a.fill(0x90);
        prog_a[0x00] = 0x31;
        prog_a[0x01] = 0xC9;
        prog_a[0x02] = 0x8B;
        prog_a[0x03] = 0x01;
        prog_a[0x04] = 0x90;
        prog_a[0x05] = 0x90;
        prog_a[0x06] = 0xEB;
        prog_a[0x07] = 0xFA;
        machine->write_memory(code_a, prog_a.data(), prog_a.size());

        // Thread B runs a couple of NOPs then syscall.
        std::array<uint8_t, 0x10> prog_b{};
        prog_b.fill(0x90);
        prog_b[0x04] = 0x0F;
        prog_b[0x05] = 0x05;
        machine->write_memory(code_b, prog_b.data(), prog_b.size());

        int unexpected_interrupt = -1;
        uint64_t unexpected_rip = 0;
        auto* int_hook = machine->hook_interrupt([&](cpu_interface&, const int interrupt) {
            unexpected_interrupt = interrupt;
            unexpected_rip = machine->read_instruction_pointer();
            machine->stop();
        });

        bool stop_in_fault = false;
        bool stop_in_exec = false;
        size_t pf_count = 0;
        auto* fault_hook = machine->hook_memory_violation([&](cpu_interface&, uint64_t, size_t, memory_operation, memory_violation_type) {
            ++pf_count;
            machine->reg(x86_register::rip, code_a + 0x04);
            if (stop_in_fault)
            {
                machine->stop();
            }
            return memory_violation_continuation::resume;
        });

        std::atomic_uint64_t armed_epoch{0};
        std::atomic_uint64_t signaled_epoch{0};
        size_t exec_hook_hits = 0;
        auto* exec_hook = machine->hook_memory_execution(code_a + 0x04, [&](cpu_interface&, uint64_t) {
            ++exec_hook_hits;
            if (stop_in_exec)
            {
                machine->stop();
            }
            else if (const auto target = armed_epoch.load(std::memory_order_acquire);
                     target != 0 && signaled_epoch.load(std::memory_order_relaxed) < target)
            {
                signaled_epoch.store(target, std::memory_order_release);
                signaled_epoch.notify_one();
            }
        });

        bool hit_syscall = false;
        auto* sys_hook = machine->hook_instruction(x86_hookable_instructions::syscall, [&](cpu_interface&, uint64_t) {
            hit_syscall = true;
            machine->stop();
            return instruction_hook_continuation::skip_instruction;
        });

        machine->reg(x86_register::rip, code_b);
        machine->reg(x86_register::rsp, stack_b + 0x800);
        const auto saved_thread_b = machine->save_registers();

        machine->reg(x86_register::rip, code_a);
        machine->reg(x86_register::rsp, stack_a + 0x800);
        auto saved_thread_a = machine->save_registers();

        const auto verify_thread_b = [&] {
            hit_syscall = false;
            machine->restore_registers(saved_thread_b);
            machine->start();
            ASSERT_EQ(unexpected_interrupt, -1)
                << "Spurious interrupt " << unexpected_interrupt << " leaked into Thread B at 0x" << std::hex << unexpected_rip;
            ASSERT_TRUE(hit_syscall);
        };

        // 1. Deterministic stop inside #PF violation handler.
        stop_in_fault = true;
        machine->restore_registers(saved_thread_a);
        machine->start();
        EXPECT_EQ(pf_count, 1u);
        ASSERT_EQ(unexpected_interrupt, -1);
        EXPECT_EQ(machine->reg<uint64_t>(x86_register::rflags) & (uint64_t{1} << 8), 0u);
        saved_thread_a = machine->save_registers();
        verify_thread_b();

        // 2. Deterministic stop inside single-address execution hook while re-arm is pending.
        stop_in_fault = false;
        stop_in_exec = true;
        machine->restore_registers(saved_thread_a);
        machine->start();
        EXPECT_EQ(exec_hook_hits, 1u);
        ASSERT_EQ(unexpected_interrupt, -1);
        EXPECT_EQ(machine->reg<uint64_t>(x86_register::rflags) & (uint64_t{1} << 8), 0u);
        saved_thread_a = machine->save_registers();
        verify_thread_b();

        // 3. Asynchronous stop synchronized on exec_hook entry (no fixed sleeps).
        stop_in_exec = false;
        {
            std::atomic_bool done{false};
            std::jthread kicker([&] {
                uint64_t handled_epoch = 0;
                while (true)
                {
                    signaled_epoch.wait(handled_epoch, std::memory_order_acquire);
                    if (done.load(std::memory_order_acquire))
                    {
                        break;
                    }
                    handled_epoch = signaled_epoch.load(std::memory_order_acquire);
                    machine->stop();
                }
            });
            const auto stop_kicker = utils::finally([&] {
                done.store(true, std::memory_order_release);
                signaled_epoch.fetch_add(1, std::memory_order_release);
                signaled_epoch.notify_one();
                if (kicker.joinable())
                {
                    kicker.join();
                }
            });

            for (uint64_t iter = 1; iter <= 20 && unexpected_interrupt < 0; ++iter)
            {
                const auto hits_before = exec_hook_hits;
                machine->restore_registers(saved_thread_a);
                armed_epoch.store(iter, std::memory_order_release);
                machine->start();
                ASSERT_GT(exec_hook_hits, hits_before);
                const auto rflags_a = machine->reg<uint64_t>(x86_register::rflags);
                saved_thread_a = machine->save_registers();

                ASSERT_EQ(unexpected_interrupt, -1)
                    << "Spurious interrupt " << unexpected_interrupt << " on Thread A at 0x" << std::hex << unexpected_rip;
                ASSERT_EQ(rflags_a & (uint64_t{1} << 8), 0u) << "Leaked RFLAGS.TF=1 on Thread A at iteration " << iter;

                verify_thread_b();
            }
        }

        EXPECT_GT(pf_count, 0u);
        EXPECT_GT(exec_hook_hits, 0u);

        machine->delete_hook(sys_hook);
        machine->delete_hook(exec_hook);
        machine->delete_hook(fault_hook);
        machine->delete_hook(int_hook);
    }

    TEST_F(X8664BackendTest, CompatModeExceptionStopDoesNotRunPastIretqTrampoline)
    {
        if (!machine->supports_exit_free_execution_coverage())
        {
            GTEST_SKIP() << "Backend does not use the KVM compat exception trampoline";
        }

        const uint64_t gdt_address = data_address;
        std::array<uint64_t, 16> gdt{};
        gdt[1] = 0x00AF9B000000FFFFull;
        gdt[2] = 0x00CF93000000FFFFull;
        gdt[4] = 0x00CFFB000000FFFFull;
        gdt[5] = 0x00CFF3000000FFFFull;
        gdt[6] = 0x00AFFB000000FFFFull;
        machine->write_memory(gdt_address, gdt.data(), sizeof(gdt));
        machine->load_gdt(gdt_address, sizeof(gdt) - 1);

        const uint64_t code32 = base_address + 0x100000;
        const uint64_t code64 = base_address + 0x104000;
        const uint64_t stack32 = base_address + 0x108000;
        const uint64_t stack64 = base_address + 0x10C000;
        ASSERT_TRUE(memory.allocate_memory(code32, 0x1000, memory_permission::read_exec));
        ASSERT_TRUE(memory.allocate_memory(code64, 0x1000, memory_permission::read_exec));
        ASSERT_TRUE(memory.allocate_memory(stack32, 0x1000, memory_permission::read_write));
        ASSERT_TRUE(memory.allocate_memory(stack64, 0x1000, memory_permission::read_write));

        // 32-bit compat code: xor ecx, ecx; mov eax, [ecx] -> triggers #PF.
        const std::array<uint8_t, 4> prog32{0x31, 0xC9, 0x8B, 0x01};
        machine->write_memory(code32, prog32.data(), prog32.size());

        // 64-bit exception handler (analogous to KiUserExceptionDispatcher): mov eax, 0x36; syscall.
        const std::array<uint8_t, 7> prog64{0xB8, 0x36, 0x00, 0x00, 0x00, 0x0F, 0x05};
        machine->write_memory(code64, prog64.data(), prog64.size());

        bool saw_fault = false;
        bool saw_unexpected_fault = false;
        auto* fault_hook = machine->hook_memory_violation([&](cpu_interface&, uint64_t, size_t, memory_operation, memory_violation_type) {
            if (!saw_fault)
            {
                saw_fault = true;
                // Redirect to 64-bit handler and stop immediately (mirroring preemption during dispatch).
                machine->reg<uint16_t>(x86_register::cs, 0x33);
                machine->reg<uint16_t>(x86_register::ss, 0x2B);
                machine->reg(x86_register::rip, code64);
                machine->reg(x86_register::rsp, stack64 + 0x800);
                machine->stop();
                return memory_violation_continuation::resume;
            }
            saw_unexpected_fault = true;
            machine->stop();
            return memory_violation_continuation::resume;
        });

        size_t syscalls = 0;
        uint64_t syscall_rax = 0;
        auto* sys_hook = machine->hook_instruction(x86_hookable_instructions::syscall, [&](cpu_interface&, uint64_t) {
            ++syscalls;
            syscall_rax = machine->reg<uint64_t>(x86_register::rax);
            machine->stop();
            return instruction_hook_continuation::skip_instruction;
        });

        machine->reg<uint16_t>(x86_register::cs, 0x23);
        machine->reg<uint16_t>(x86_register::ss, 0x2B);
        machine->reg<uint16_t>(x86_register::ds, 0x2B);
        machine->reg<uint16_t>(x86_register::es, 0x2B);
        machine->reg(x86_register::rip, code32);
        machine->reg(x86_register::rsp, stack32 + 0x800);

        // First run stops right after #PF dispatch while return is staged on iretq_trampoline_.
        // Settle must unwind iretq_trampoline_ without running into code64 or syscall_hook_page_ + 1.
        machine->start();
        EXPECT_TRUE(saw_fault);
        EXPECT_FALSE(saw_unexpected_fault);
        EXPECT_EQ(syscalls, 0u);
        EXPECT_EQ(machine->reg<uint16_t>(x86_register::cs), 0x33u);
        EXPECT_EQ(machine->read_instruction_pointer(), code64);

        // Resuming must cleanly execute the 64-bit handler and reach syscall with rax == 0x36.
        machine->start();
        EXPECT_FALSE(saw_unexpected_fault);
        EXPECT_EQ(syscalls, 1u);
        EXPECT_EQ(syscall_rax, 0x36u);

        machine->delete_hook(sys_hook);
        machine->delete_hook(fault_hook);
    }

    TEST_F(X8664BackendTest, UnmappingLargeTransientSlabsReleasesBackingMemory)
    {
        if (!machine->supports_exit_free_execution_coverage())
        {
            GTEST_SKIP() << "KVM-specific slab retention test";
        }

        // Repeatedly map and unmap a 32 MiB region: unmap_memory must not pin the multi-page
        // backing slab in retained_rw_pages_, otherwise virtual address space grows unboundedly.
        constexpr uint64_t slab_base = 0x20000000ULL;
        constexpr size_t slab_size = 32ULL * 1024 * 1024;
        const auto read_vm_size_bytes = []() -> size_t {
#ifdef __linux__
            std::ifstream statm("/proc/self/statm");
            size_t total_pages = 0;
            if (statm >> total_pages)
            {
                return total_pages * 4096ULL;
            }
#endif
            return 0;
        };

        // Warm one cycle so page-table structures are allocated before baseline measurement.
        ASSERT_TRUE(memory.allocate_memory(slab_base, slab_size, memory_permission::read_write));
        ASSERT_TRUE(memory.release_memory(slab_base, slab_size));
        const auto baseline_vm = read_vm_size_bytes();

        for (int iter = 0; iter < 6; ++iter)
        {
            ASSERT_TRUE(memory.allocate_memory(slab_base, slab_size, memory_permission::read_write));
            uint64_t probe = 0x123456789ABCDEF0ULL + static_cast<uint64_t>(iter);
            ASSERT_TRUE(machine->try_write_memory(slab_base, &probe, sizeof(probe)));
            ASSERT_TRUE(machine->try_write_memory(slab_base + slab_size - sizeof(probe), &probe, sizeof(probe)));
            uint64_t read_back = 0;
            ASSERT_TRUE(machine->try_read_memory(slab_base + slab_size - sizeof(probe), &read_back, sizeof(read_back)));
            EXPECT_EQ(read_back, probe);
            ASSERT_TRUE(memory.release_memory(slab_base, slab_size));
        }

        const auto final_vm = read_vm_size_bytes();
        if (baseline_vm > 0 && final_vm > baseline_vm)
        {
            EXPECT_LT(final_vm - baseline_vm, slab_size)
                << "Unmapping 6x32 MiB transient slabs leaked virtual address space into retained page pool";
        }
    }

    TEST_F(X8664BackendTest, KvmNxProtectionAndLifoViolationHooks)
    {
        if (!machine->supports_exit_free_execution_coverage())
        {
            GTEST_SKIP() << "KVM-specific NX and LIFO violation hook test";
        }

        const uint64_t gdt_address = data_address;
        std::array<uint64_t, 16> gdt{};
        gdt[1] = 0x00AF9B000000FFFFull;
        gdt[2] = 0x00CF93000000FFFFull;
        gdt[4] = 0x00CFFB000000FFFFull;
        gdt[5] = 0x00CFF3000000FFFFull;
        gdt[6] = 0x00AFFB000000FFFFull;
        machine->write_memory(gdt_address, gdt.data(), sizeof(gdt));
        machine->load_gdt(gdt_address, sizeof(gdt) - 1);

        const uint64_t mod_a = base_address + 0x100000;
        const uint64_t mod_b = base_address + 0x110000;
        ASSERT_TRUE(memory.allocate_memory(mod_a, 0x1000, memory_permission::read_exec));
        ASSERT_TRUE(memory.allocate_memory(mod_b, 0x1000, memory_permission::read_exec));

        // mod_a: call r8; call r8; syscall
        constexpr std::array<uint8_t, 8> code_a{0x41, 0xFF, 0xD0, 0x41, 0xFF, 0xD0, 0x0F, 0x05};
        // mod_b: inc eax; ret
        constexpr std::array<uint8_t, 3> code_b{0xFF, 0xC0, 0xC3};
        machine->write_memory(mod_a, code_a.data(), code_a.size());
        machine->write_memory(mod_b, code_b.data(), code_b.size());

        ASSERT_TRUE(memory.protect_memory(mod_b, 0x1000, memory_permission::read));

        bool hit_syscall = false;
        auto* const sys_hook = machine->hook_instruction(x86_hookable_instructions::syscall, [&](cpu_interface&, uint64_t) {
            hit_syscall = true;
            machine->stop();
            return instruction_hook_continuation::skip_instruction;
        });

        size_t fallback_hits = 0;
        auto* const fallback_hook =
            machine->hook_memory_violation([&](cpu_interface&, uint64_t, size_t, memory_operation, memory_violation_type) {
                ++fallback_hits;
                machine->stop();
                return memory_violation_continuation::resume;
            });

        size_t probe_hits = 0;
        auto* const probe_hook = machine->hook_memory_violation(
            [&](cpu_interface&, const uint64_t address, size_t, const memory_operation operation, const memory_violation_type type) {
                if (operation == memory_operation::exec && type == memory_violation_type::protection && address >= mod_b &&
                    address < mod_b + 0x1000)
                {
                    ++probe_hits;
                    EXPECT_TRUE(memory.protect_memory(mod_b, 0x1000, memory_permission::read_exec));
                    return memory_violation_continuation::restart;
                }
                return memory_violation_continuation::stop;
            });

        machine->reg<uint64_t>(x86_register::rax, 0);
        machine->reg<uint64_t>(x86_register::r8, mod_b);
        machine->reg<uint64_t>(x86_register::rip, mod_a);
        machine->start();

        EXPECT_TRUE(hit_syscall);
        EXPECT_EQ(fallback_hits, 0u);
        EXPECT_EQ(probe_hits, 1u);
        EXPECT_EQ(machine->reg<uint64_t>(x86_register::rax), 2u);

        machine->delete_hook(probe_hook);
        machine->delete_hook(fallback_hook);
        machine->delete_hook(sys_hook);
    }

    TEST_F(X8664BackendTest, StaticExecutionCoverageMultiModuleTableResizeAndDynamicDetach)
    {
        if (!machine->supports_exit_free_execution_coverage())
        {
            GTEST_SKIP() << "Backend does not support exit-free execution coverage";
        }

        const uint64_t gdt_address = data_address;
        std::array<uint64_t, 16> gdt{};
        gdt[1] = 0x00AF9B000000FFFFull;
        gdt[2] = 0x00CF93000000FFFFull;
        gdt[4] = 0x00CFFB000000FFFFull;
        gdt[5] = 0x00CFF3000000FFFFull;
        gdt[6] = 0x00AFFB000000FFFFull;
        machine->write_memory(gdt_address, gdt.data(), sizeof(gdt));
        machine->load_gdt(gdt_address, sizeof(gdt) - 1);

        // Install a higher-address module first, then a lower-address module whose block count
        // forces the static coverage hash table to resize across a 2 MiB page-table boundary.
        constexpr size_t mod_a_size = 0x40000;
        constexpr size_t mod_b_size = 0x240000;
        const uint64_t mod_b = base_address + 0x200000;
        const uint64_t mod_a = base_address + 0x500000;
        ASSERT_TRUE(memory.allocate_memory(mod_a, mod_a_size, memory_permission::read_exec));
        ASSERT_TRUE(memory.allocate_memory(mod_b, mod_b_size, memory_permission::read_exec));

        std::vector<uint8_t> nops_a(mod_a_size, 0x90);
        // mod_a+0x00: call r8; syscall
        nops_a[0] = 0x41;
        nops_a[1] = 0xFF;
        nops_a[2] = 0xD0;
        nops_a[3] = 0x0F;
        nops_a[4] = 0x05;
        machine->write_memory(mod_a, nops_a.data(), nops_a.size());

        std::vector<uint8_t> nops_b(mod_b_size, 0x90);
        // mod_b+0x00: nop; ret
        nops_b[0x00] = 0x90;
        nops_b[0x01] = 0xC3;
        // mod_b+0x10: nop; ret
        nops_b[0x10] = 0x90;
        nops_b[0x11] = 0xC3;
        machine->write_memory(mod_b, nops_b.data(), nops_b.size());

        std::vector<uint64_t> blocks_a{};
        blocks_a.reserve(10000);
        for (size_t i = 0; i < 10000; ++i)
        {
            blocks_a.push_back(mod_a + i * 16);
        }

        std::vector<uint64_t> blocks_b{};
        blocks_b.reserve(140000);
        for (size_t i = 0; i < 140000; ++i)
        {
            blocks_b.push_back(mod_b + i * 16);
        }

        std::vector<uint64_t> hits{};
        const auto on_block = [&](const uint64_t addr) { hits.push_back(addr); };

        auto* const hook_a = machine->hook_static_execution_coverage(mod_a, mod_a_size, blocks_a, on_block);
        auto* hook_b = machine->hook_static_execution_coverage(mod_b, mod_b_size, blocks_b, on_block);

        bool hit_syscall = false;
        auto* const sys_hook = machine->hook_instruction(x86_hookable_instructions::syscall, [&](cpu_interface&, uint64_t) {
            hit_syscall = true;
            machine->stop();
            return instruction_hook_continuation::skip_instruction;
        });

        machine->reg<uint64_t>(x86_register::r8, mod_b);
        machine->reg<uint64_t>(x86_register::rip, mod_a);
        machine->start();
        EXPECT_TRUE(hit_syscall);
        EXPECT_NE(std::ranges::find(hits, mod_a), hits.end());
        EXPECT_NE(std::ranges::find(hits, mod_b), hits.end());

        // Detach mod_b (simulating dynamic DLL cleanup across iterations) and re-attach it at the same base.
        machine->delete_hook(hook_b);
        hook_b = machine->hook_static_execution_coverage(mod_b, mod_b_size, blocks_b, on_block);

        hits.clear();
        hit_syscall = false;
        machine->reg<uint64_t>(x86_register::r8, mod_b + 0x10);
        machine->reg<uint64_t>(x86_register::rip, mod_a);
        machine->start();
        EXPECT_TRUE(hit_syscall);
        EXPECT_EQ(std::ranges::find(hits, mod_b), hits.end());
        EXPECT_NE(std::ranges::find(hits, mod_b + 0x10), hits.end());

        machine->delete_hook(hook_b);
        machine->delete_hook(hook_a);
        machine->delete_hook(sys_hook);
    }

    TEST_F(X8664BackendTest, PreemptionBeforeKvmRunPreservesRestoredThreadRegisters)
    {
        if (!machine->is_stop_thread_safe())
        {
            GTEST_SKIP() << "Backend does not support thread-safe stop";
        }

        const uint64_t code_a = base_address + 0x100000;
        const uint64_t code_b = base_address + 0x104000;
        const uint64_t stack_a = base_address + 0x108000;
        const uint64_t stack_b = base_address + 0x10C000;
        ASSERT_TRUE(memory.allocate_memory(code_a, 0x1000, memory_permission::read_exec));
        ASSERT_TRUE(memory.allocate_memory(code_b, 0x1000, memory_permission::read_exec));
        ASSERT_TRUE(memory.allocate_memory(stack_a, 0x1000, memory_permission::read_write));
        ASSERT_TRUE(memory.allocate_memory(stack_b, 0x1000, memory_permission::read_write));

        // Both threads spin in place without modifying RSP/RBX/GS.
        constexpr std::array<uint8_t, 2> spin{0xEB, 0xFE};
        machine->write_memory(code_a, spin.data(), spin.size());
        machine->write_memory(code_b, spin.data(), spin.size());

        const uint64_t rsp_a = stack_a + 0x800;
        const uint64_t rsp_b = stack_b + 0x800;
        constexpr uint64_t rbx_a = 0xAAAAAAAAAAAAAAAAull;
        constexpr uint64_t rbx_b = 0xBBBBBBBBBBBBBBBBull;
        constexpr uint64_t gs_a = 0x11110000ull;
        constexpr uint64_t gs_b = 0x22220000ull;

        machine->reg<uint64_t>(x86_register::rip, code_a);
        machine->reg<uint64_t>(x86_register::rsp, rsp_a);
        machine->reg<uint64_t>(x86_register::rbx, rbx_a);
        machine->set_segment_base(x86_register::gs, gs_a);
        auto saved_a = machine->save_registers();

        machine->reg<uint64_t>(x86_register::rip, code_b);
        machine->reg<uint64_t>(x86_register::rsp, rsp_b);
        machine->reg<uint64_t>(x86_register::rbx, rbx_b);
        machine->set_segment_base(x86_register::gs, gs_b);
        auto saved_b = machine->save_registers();

        // Repeatedly trigger stop() right around start() entry and while running so both
        // immediate_exit-before-sync_regs and mid-run EINTR paths are exercised across thread switches.
        std::atomic_bool stop_kicker{false};
        std::jthread kicker([&](const std::stop_token& token) {
            while (!token.stop_requested() && !stop_kicker.load(std::memory_order_relaxed))
            {
                machine->stop();
                std::this_thread::yield();
            }
        });

        for (int i = 0; i < 400; ++i)
        {
            const bool run_a = (i & 1) == 0;
            auto& current = run_a ? saved_a : saved_b;
            const uint64_t expected_rip = run_a ? code_a : code_b;
            const uint64_t expected_rsp = run_a ? rsp_a : rsp_b;
            const uint64_t expected_rbx = run_a ? rbx_a : rbx_b;
            const uint64_t expected_gs = run_a ? gs_a : gs_b;

            machine->restore_registers(current);
            machine->start();

            ASSERT_EQ(machine->read_instruction_pointer(), expected_rip) << "iter " << i;
            ASSERT_EQ(machine->reg<uint64_t>(x86_register::rsp), expected_rsp) << "iter " << i;
            ASSERT_EQ(machine->reg<uint64_t>(x86_register::rbx), expected_rbx) << "iter " << i;
            ASSERT_EQ(machine->get_segment_base(x86_register::gs), expected_gs) << "iter " << i;
            current = machine->save_registers();
        }

        stop_kicker.store(true, std::memory_order_relaxed);
    }

    TEST_F(X8664BackendTest, CoverageAndExecutionHookTeardownPreservesGuestWritesOnReprotectedAndRwxPages)
    {
        if (!machine->supports_exit_free_execution_coverage())
        {
            GTEST_SKIP() << "Backend does not support exit-free execution coverage";
        }

        const uint64_t gdt_address = data_address;
        std::array<uint64_t, 16> gdt{};
        gdt[1] = 0x00AF9B000000FFFFull;
        gdt[2] = 0x00CF93000000FFFFull;
        gdt[4] = 0x00CFFB000000FFFFull;
        gdt[5] = 0x00CFF3000000FFFFull;
        gdt[6] = 0x00AFFB000000FFFFull;
        machine->write_memory(gdt_address, gdt.data(), sizeof(gdt));
        machine->load_gdt(gdt_address, sizeof(gdt) - 1);

        const uint64_t jit_page = base_address + 0x120000;
        const uint64_t driver_page = base_address + 0x124000;
        ASSERT_TRUE(memory.allocate_memory(jit_page, 0x1000, memory_permission::read_exec));
        ASSERT_TRUE(memory.allocate_memory(driver_page, 0x1000, memory_permission::read_exec));

        // Writer at driver_page: writes 0x90 (nop) to [r8], then syscall.
        const std::array<uint8_t, 6> writer_code{0x41, 0xC6, 0x00, 0x90, 0x0F, 0x05};
        machine->write_memory(driver_page, writer_code.data(), writer_code.size());

        stop_on_syscall();

        size_t violations = 0;
        auto* violation_hook =
            machine->hook_memory_violation([&](cpu_interface&, uint64_t, size_t, memory_operation, memory_violation_type) {
                ++violations;
                machine->stop();
                return memory_violation_continuation::stop;
            });
        const auto remove_violation_hook = utils::finally([&] { machine->delete_hook(violation_hook); });

        // Case 1: Static coverage on RX page -> guest reprotects to RW and overwrites patched block -> teardown must NOT overwrite 0x90.
        const std::array<uint8_t, 6> initial_code{0xB8, 0x01, 0x00, 0x00, 0x00, 0xC3};
        machine->write_memory(jit_page, initial_code.data(), initial_code.size());

        const std::array<uint64_t, 1> blocks{jit_page};
        auto* static_hook = machine->hook_static_execution_coverage(jit_page, 0x1000, blocks, [&](uint64_t) {});

        ASSERT_TRUE(memory.protect_memory(jit_page, 0x1000, memory_permission::read_write));
        machine->reg<uint64_t>(x86_register::r8, jit_page);
        machine->reg<uint64_t>(x86_register::rip, driver_page);
        ASSERT_TRUE(run_to_syscall());
        EXPECT_EQ(violations, 0u);

        machine->delete_hook(static_hook);
        uint8_t observed = 0;
        machine->read_memory(jit_page, &observed, sizeof(observed));
        EXPECT_EQ(observed, 0x90u);

        // Case 2: Static coverage on RWX page -> guest directly overwrites patched block -> teardown must NOT overwrite 0x90.
        ASSERT_TRUE(memory.protect_memory(jit_page, 0x1000, memory_permission::all));
        machine->write_memory(jit_page, initial_code.data(), initial_code.size());
        auto* rwx_static_hook = machine->hook_static_execution_coverage(jit_page, 0x1000, blocks, [&](uint64_t) {});

        machine->reg<uint64_t>(x86_register::r8, jit_page);
        machine->reg<uint64_t>(x86_register::rip, driver_page);
        ASSERT_TRUE(run_to_syscall());
        EXPECT_EQ(violations, 0u);

        machine->delete_hook(rwx_static_hook);
        machine->read_memory(jit_page, &observed, sizeof(observed));
        EXPECT_EQ(observed, 0x90u);

        // Case 3: Static coverage on RWX page torn down without a prior write -> guest write after teardown must succeed without faulting.
        machine->write_memory(jit_page, initial_code.data(), initial_code.size());
        auto* rwx_teardown_hook = machine->hook_static_execution_coverage(jit_page, 0x1000, blocks, [&](uint64_t) {});
        machine->delete_hook(rwx_teardown_hook);

        machine->reg<uint64_t>(x86_register::r8, jit_page);
        machine->reg<uint64_t>(x86_register::rip, driver_page);
        ASSERT_TRUE(run_to_syscall());
        EXPECT_EQ(violations, 0u);
        machine->read_memory(jit_page, &observed, sizeof(observed));
        EXPECT_EQ(observed, 0x90u);

        // Case 4: Static coverage on RWX page -> executing the sole patched block retires it exit-free in CPL0, then the guest immediately
        // writes to the same RWX page in the same run (must restore PTE.W and succeed with zero violations).
        machine->write_memory(jit_page, writer_code.data(), writer_code.size());
        uint8_t zero = 0;
        machine->write_memory(jit_page + 0x10, &zero, sizeof(zero));
        std::vector<uint64_t> fired_static{};
        auto* rwx_exec_static_hook =
            machine->hook_static_execution_coverage(jit_page, 0x1000, blocks, [&](const uint64_t addr) { fired_static.push_back(addr); });

        machine->reg<uint64_t>(x86_register::r8, jit_page + 0x10);
        machine->reg<uint64_t>(x86_register::rip, jit_page);
        ASSERT_TRUE(run_to_syscall());
        EXPECT_EQ(violations, 0u);
        ASSERT_EQ(fired_static.size(), 1u);
        EXPECT_EQ(fired_static[0], jit_page);
        machine->read_memory(jit_page + 0x10, &observed, sizeof(observed));
        EXPECT_EQ(observed, 0x90u);
        machine->delete_hook(rwx_exec_static_hook);

        // Case 5: Dynamic coverage on RWX page -> executing the block retires it exit-free in CPL0, then guest writes to the RWX page;
        // also verify guest write after teardown succeeds without faulting.
        machine->write_memory(jit_page, writer_code.data(), writer_code.size());
        machine->write_memory(jit_page + 0x10, &zero, sizeof(zero));
        std::vector<uint64_t> fired_dynamic{};
        auto* rwx_dynamic_hook =
            machine->hook_execution_coverage(jit_page, 0x1000, [&](const uint64_t addr) { fired_dynamic.push_back(addr); });

        machine->reg<uint64_t>(x86_register::r8, jit_page + 0x10);
        machine->reg<uint64_t>(x86_register::rip, jit_page);
        ASSERT_TRUE(run_to_syscall());
        EXPECT_EQ(violations, 0u);
        EXPECT_FALSE(fired_dynamic.empty());
        machine->read_memory(jit_page + 0x10, &observed, sizeof(observed));
        EXPECT_EQ(observed, 0x90u);
        machine->delete_hook(rwx_dynamic_hook);

        machine->write_memory(jit_page + 0x11, &zero, sizeof(zero));
        machine->reg<uint64_t>(x86_register::r8, jit_page + 0x11);
        machine->reg<uint64_t>(x86_register::rip, driver_page);
        ASSERT_TRUE(run_to_syscall());
        EXPECT_EQ(violations, 0u);
        machine->read_memory(jit_page + 0x11, &observed, sizeof(observed));
        EXPECT_EQ(observed, 0x90u);
    }
}

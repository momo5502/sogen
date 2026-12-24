#include "std_include.hpp"

namespace sogen::syscalls
{
    NTSTATUS handle_NtAllocateVirtualMemoryEx(const syscall_context& c, handle process_handle, emulator_object<uint64_t> base_address,
                                              emulator_object<uint64_t> bytes_to_allocate, uint32_t allocation_type,
                                              uint32_t page_protection, emulator_object<MEM_EXTENDED_PARAMETER64> extended_parameters,
                                              ULONG extended_parameter_count);
    NTSTATUS handle_NtFreeVirtualMemory(const syscall_context& c, handle process_handle, emulator_object<uint64_t> base_address,
                                        emulator_object<uint64_t> bytes_to_allocate, uint32_t free_type);
    NTSTATUS handle_NtCreateSection(const syscall_context& c, emulator_object<handle> section_handle, ACCESS_MASK desired_access,
                                    emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes,
                                    emulator_object<ULARGE_INTEGER> maximum_size, ULONG section_page_protection,
                                    ULONG allocation_attributes, handle file_handle);
    NTSTATUS handle_NtMapViewOfSection(const syscall_context& c, handle section_handle, handle process_handle,
                                       emulator_object<uint64_t> base_address,
                                       EMULATOR_CAST(EmulatorTraits<Emu64>::ULONG_PTR, ULONG_PTR) zero_bits,
                                       EMULATOR_CAST(EmulatorTraits<Emu64>::SIZE_T, SIZE_T) commit_size,
                                       emulator_object<LARGE_INTEGER> section_offset,
                                       emulator_object<EMULATOR_CAST(EmulatorTraits<Emu64>::SIZE_T, SIZE_T)> view_size,
                                       SECTION_INHERIT inherit_disposition, ULONG allocation_type, ULONG win32_protect);
    NTSTATUS handle_NtUnmapViewOfSectionEx(const syscall_context& c, handle process_handle, uint64_t base_address, ULONG flags);
    NTSTATUS handle_NtClose(const syscall_context& c, handle h);
}

namespace sogen::test
{
    namespace
    {
        class PlaceholderMemoryTest : public testing::Test
        {
          protected:
            void SetUp() override
            {
                emulator_interfaces interfaces{};
                interfaces.ui = std::make_unique<null_ui_backend>();
                interfaces.audio = std::make_unique<null_audio_backend>();
                interfaces.console = std::make_unique<null_console_backend>();
                this->emu = std::make_unique<windows_emulator>(
                    create_x86_64_emulator_from_environment(),
                    emulator_settings{.disable_logging = true, .emulation_root = get_emulator_root(), .load_registry = false},
                    emulator_callbacks{}, std::move(interfaces));
                this->storage = this->emu->memory.allocate_memory(0x10000, memory_permission::read_write);
            }

            NTSTATUS allocate(uint64_t& address, uint64_t size, uint32_t flags, uint32_t protection = PAGE_NOACCESS)
            {
                const emulator_object<uint64_t> base{this->emu->memory, this->storage};
                const emulator_object<uint64_t> bytes{this->emu->memory, this->storage + 8};
                base.write(address);
                bytes.write(size);
                const syscall_context context{
                    .win_emu = *this->emu, .emu = this->emu->vcpu(0).cpu, .vcpu = this->emu->vcpu(0), .proc = this->emu->process};
                const auto result = syscalls::handle_NtAllocateVirtualMemoryEx(context, CURRENT_PROCESS, base, bytes, flags, protection,
                                                                               {this->emu->memory}, 0);
                address = base.read();
                return result;
            }

            NTSTATUS free(uint64_t address, uint64_t size, uint32_t flags)
            {
                const emulator_object<uint64_t> base{this->emu->memory, this->storage};
                const emulator_object<uint64_t> bytes{this->emu->memory, this->storage + 8};
                base.write(address);
                bytes.write(size);
                const syscall_context context{
                    .win_emu = *this->emu, .emu = this->emu->vcpu(0).cpu, .vcpu = this->emu->vcpu(0), .proc = this->emu->process};
                return syscalls::handle_NtFreeVirtualMemory(context, CURRENT_PROCESS, base, bytes, flags);
            }

            syscall_context context() const
            {
                return {.win_emu = *this->emu, .emu = this->emu->vcpu(0).cpu, .vcpu = this->emu->vcpu(0), .proc = this->emu->process};
            }

            handle create_pagefile_section(const uint64_t size)
            {
                const emulator_object<handle> section{this->emu->memory, this->storage};
                const emulator_object<ULARGE_INTEGER> maximum_size{this->emu->memory, this->storage + 8};
                maximum_size.write(ULARGE_INTEGER{.QuadPart = size});
                EXPECT_EQ(syscalls::handle_NtCreateSection(this->context(), section, 0, {this->emu->memory}, maximum_size, PAGE_READWRITE,
                                                           SEC_COMMIT, {}),
                          STATUS_SUCCESS);
                return section.read();
            }

            NTSTATUS map_view(const handle section, const uint64_t address, const uint64_t size, const ULONG allocation_type,
                              const uint64_t zero_bits = 0)
            {
                const emulator_object<uint64_t> base{this->emu->memory, this->storage};
                const emulator_object<EmulatorTraits<Emu64>::SIZE_T> view_size{this->emu->memory, this->storage + 8};
                base.write(address);
                view_size.write(size);
                return syscalls::handle_NtMapViewOfSection(this->context(), section, CURRENT_PROCESS, base, zero_bits, 0,
                                                           {this->emu->memory}, view_size, ViewUnmap, allocation_type, PAGE_READWRITE);
            }

            std::unique_ptr<windows_emulator> emu;
            uint64_t storage{};
        };
    }

    TEST_F(PlaceholderMemoryTest, ReserveSplitReplacePreserveAndCoalesce)
    {
        constexpr uint64_t size = sizeof(size_t) > 4 ? 0x200000000 : 0x20000000;
        constexpr uint64_t segment = 0x10000;
        uint64_t base{};
        ASSERT_EQ(this->allocate(base, size, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER), STATUS_SUCCESS);
        EXPECT_EQ(this->emu->memory.get_region_kind(base), memory_region_kind::placeholder);
        EXPECT_FALSE(this->emu->memory.get_region_info(base).is_committed);
        ASSERT_EQ(this->free(base, segment, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER), STATUS_SUCCESS);
        EXPECT_EQ(this->emu->memory.get_region_info(base).allocation_length, segment);
        EXPECT_EQ(this->emu->memory.get_region_info(base + segment).allocation_length, size - segment);
        auto replaced = base;
        ASSERT_EQ(this->allocate(replaced, segment, MEM_RESERVE | MEM_COMMIT | MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE), STATUS_SUCCESS);
        constexpr uint64_t pattern = 0x1234;
        this->emu->memory.write_memory(base, &pattern, sizeof(pattern));
        EXPECT_EQ(this->emu->memory.read_memory<uint64_t>(base), 0x1234u);
        ASSERT_EQ(this->free(base, segment, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER), STATUS_SUCCESS);
        EXPECT_FALSE(this->emu->memory.get_region_info(base).is_committed);
        ASSERT_EQ(this->free(base, size, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS), STATUS_SUCCESS);
        EXPECT_EQ(this->emu->memory.get_region_info(base).allocation_length, size);
        EXPECT_EQ(this->free(base, 0, MEM_RELEASE), STATUS_SUCCESS);
        EXPECT_FALSE(this->emu->memory.get_region_info(base).is_reserved);
    }

    TEST_F(PlaceholderMemoryTest, ReplacementMustMatchAnEntirePlaceholder)
    {
        uint64_t base{};
        ASSERT_EQ(this->allocate(base, 0x30000, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER), STATUS_SUCCESS);
        auto partial = base;
        EXPECT_EQ(this->allocate(partial, 0x10000, MEM_RESERVE | MEM_REPLACE_PLACEHOLDER), STATUS_CONFLICTING_ADDRESSES);
        EXPECT_EQ(this->emu->memory.get_region_info(base).allocation_length, 0x30000u);
        ASSERT_EQ(this->free(base, 0x10000, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER), STATUS_SUCCESS);
        auto replacement = base;
        ASSERT_EQ(this->allocate(replacement, 0x10000, MEM_RESERVE | MEM_REPLACE_PLACEHOLDER), STATUS_SUCCESS);
        EXPECT_EQ(this->free(base, 0x30000, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS), STATUS_CONFLICTING_ADDRESSES);
        EXPECT_EQ(this->free(base, 0, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER), STATUS_SUCCESS);
        EXPECT_EQ(this->free(base, 0x30000, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS), STATUS_SUCCESS);
    }

    TEST_F(PlaceholderMemoryTest, APlaceholderSplitAtAPageIsReplacedAtThatPage)
    {
        uint64_t base{};
        ASSERT_EQ(this->allocate(base, 0x10000, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER), STATUS_SUCCESS);
        ASSERT_EQ(this->free(base, 0x3000, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER), STATUS_SUCCESS);

        const auto split = base + 0x3000;
        auto replacement = split;
        EXPECT_EQ(this->allocate(replacement, 0xD000, MEM_RESERVE | MEM_COMMIT | MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE), STATUS_SUCCESS);
        EXPECT_EQ(replacement, split);
    }

    TEST_F(PlaceholderMemoryTest, PlaceholderCannotBeCommittedWithoutReplacement)
    {
        uint64_t base{};
        ASSERT_EQ(this->allocate(base, 0x10000, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER), STATUS_SUCCESS);
        auto address = base;
        EXPECT_NE(this->allocate(address, 0x10000, MEM_COMMIT, PAGE_READWRITE), STATUS_SUCCESS);
        EXPECT_FALSE(this->emu->memory.get_region_info(base).is_committed);
        uint64_t invalid{};
        EXPECT_EQ(this->allocate(invalid, 0x10000, MEM_RESERVE | MEM_COMMIT | MEM_RESERVE_PLACEHOLDER), STATUS_INVALID_PARAMETER);
        invalid = 0;
        EXPECT_EQ(this->allocate(invalid, 0x10000, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_READWRITE), STATUS_INVALID_PARAMETER);
    }

    TEST_F(PlaceholderMemoryTest, ReplacementNotifiesAllocationObserversOnlyOnSuccess)
    {
        uint64_t base{};
        ASSERT_EQ(this->allocate(base, 0x20000, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER), STATUS_SUCCESS);
        size_t notifications{};
        this->emu->callbacks.on_memory_allocate = [&](const uint64_t address, const uint64_t size, const memory_permission protection,
                                                      const bool committed) {
            ++notifications;
            EXPECT_EQ(address, base);
            EXPECT_EQ(size, 0x20000u);
            EXPECT_EQ(protection, memory_permission::read_write);
            EXPECT_TRUE(committed);
        };
        auto replacement = base;
        EXPECT_EQ(this->allocate(replacement, 0x10000, MEM_RESERVE | MEM_COMMIT | MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE),
                  STATUS_CONFLICTING_ADDRESSES);
        EXPECT_EQ(notifications, 0u);
        replacement = base;
        EXPECT_EQ(this->allocate(replacement, 0x20000, MEM_RESERVE | MEM_COMMIT | MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE), STATUS_SUCCESS);
        EXPECT_EQ(notifications, 1u);
    }

    TEST_F(PlaceholderMemoryTest, ReservedReplacementReportsUncommittedAllocation)
    {
        uint64_t base{};
        ASSERT_EQ(this->allocate(base, 0x10000, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER), STATUS_SUCCESS);
        size_t notifications{};
        this->emu->callbacks.on_memory_allocate = [&](const uint64_t address, const uint64_t size, const memory_permission protection,
                                                      const bool committed) {
            ++notifications;
            EXPECT_EQ(address, base);
            EXPECT_EQ(size, 0x10000u);
            EXPECT_EQ(protection, memory_permission::none);
            EXPECT_FALSE(committed);
        };
        auto replacement = base;
        EXPECT_EQ(this->allocate(replacement, 0x10000, MEM_RESERVE | MEM_REPLACE_PLACEHOLDER), STATUS_SUCCESS);
        EXPECT_EQ(notifications, 1u);
    }

    TEST_F(PlaceholderMemoryTest, PreservingUntouchedPlaceholderRequiresAPartialSize)
    {
        uint64_t base{};
        ASSERT_EQ(this->allocate(base, 0x20000, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER), STATUS_SUCCESS);
        EXPECT_EQ(this->free(base, 0, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER), STATUS_INVALID_PARAMETER_3);
        EXPECT_EQ(this->free(base, 0x20000, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER), STATUS_CONFLICTING_ADDRESSES);
        EXPECT_EQ(this->emu->memory.get_region_info(base).allocation_length, 0x20000u);
        EXPECT_EQ(this->free(base, 0x10000, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER), STATUS_SUCCESS);
    }

    TEST_F(PlaceholderMemoryTest, SectionViewsReplacingPlaceholdersAliasTheSamePages)
    {
        if (!this->emu->memory.can_alias_host_memory_anywhere())
        {
            GTEST_SKIP() << "The backend cannot map host memory at a second address";
        }

        constexpr uint64_t size = 0x10000;
        uint64_t base{};
        ASSERT_EQ(this->allocate(base, size * 2, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER), STATUS_SUCCESS);
        ASSERT_EQ(this->free(base, size, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER), STATUS_SUCCESS);

        const auto section = this->create_pagefile_section(size);
        ASSERT_EQ(this->map_view(section, base, size, MEM_REPLACE_PLACEHOLDER), STATUS_SUCCESS);
        ASSERT_EQ(this->map_view(section, base + size, size, MEM_REPLACE_PLACEHOLDER), STATUS_SUCCESS);
        EXPECT_NE(this->emu->memory.get_region_kind(base), memory_region_kind::placeholder);
        EXPECT_NE(this->emu->memory.get_region_kind(base + size), memory_region_kind::placeholder);

        this->emu->memory.write_memory<uint32_t>(base, 0x11223344);
        this->emu->memory.write_memory<uint32_t>(base + (2 * size) - 4, 0x55667788);
        EXPECT_EQ(this->emu->memory.read_memory<uint32_t>(base + size), 0x11223344u);
        EXPECT_EQ(this->emu->memory.read_memory<uint32_t>(base + size - 4), 0x55667788u);

        EXPECT_EQ(syscalls::handle_NtUnmapViewOfSectionEx(this->context(), CURRENT_PROCESS, base, MEM_PRESERVE_PLACEHOLDER),
                  STATUS_SUCCESS);
        EXPECT_EQ(this->emu->memory.get_region_kind(base), memory_region_kind::placeholder);
        EXPECT_EQ(syscalls::handle_NtClose(this->context(), section), STATUS_SUCCESS);
        EXPECT_EQ(this->emu->memory.read_memory<uint32_t>(base + size), 0x11223344u);

        EXPECT_EQ(syscalls::handle_NtUnmapViewOfSectionEx(this->context(), CURRENT_PROCESS, base + size, 0), STATUS_SUCCESS);
        EXPECT_FALSE(this->emu->process.section_views.contains(base + size, 1));
    }

    TEST_F(PlaceholderMemoryTest, RequestedViewBaseStaysInsideTheAllocationRange)
    {
        constexpr uint64_t size = 0x1000;
        const auto section = this->create_pagefile_section(size);

        for (const auto base : {uint64_t{0x1000}, UINT64_MAX - size + 1, this->emu->highest_user_address() - size + 2})
        {
            EXPECT_EQ(this->map_view(section, base, size, 0), STATUS_CONFLICTING_ADDRESSES) << std::hex << base;
            EXPECT_FALSE(this->emu->memory.get_region_info(base).is_reserved) << std::hex << base;
            EXPECT_FALSE(this->emu->process.section_views.contains(base, 1)) << std::hex << base;
        }
    }

    TEST_F(PlaceholderMemoryTest, RequestedViewBaseRespectsZeroBits)
    {
        constexpr uint64_t size = 0x1000;
        const auto section = this->create_pagefile_section(size);

        constexpr uint64_t above_the_32_bit_limit = 0x3000'0000'0000;
        ASSERT_FALSE(this->emu->memory.get_region_info(above_the_32_bit_limit).is_reserved);

        EXPECT_EQ(this->map_view(section, above_the_32_bit_limit, size, 0, 32), STATUS_CONFLICTING_ADDRESSES);
        EXPECT_FALSE(this->emu->memory.get_region_info(above_the_32_bit_limit).is_reserved);
        EXPECT_FALSE(this->emu->process.section_views.contains(above_the_32_bit_limit, 1));
    }
}

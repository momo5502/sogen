#include "std_include.hpp"

namespace sogen::syscalls
{
    NTSTATUS handle_NtCreateSection(const syscall_context& c, emulator_object<handle> section_handle, ACCESS_MASK desired_access,
                                    emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes,
                                    emulator_object<ULARGE_INTEGER> maximum_size, ULONG section_page_protection,
                                    ULONG allocation_attributes, handle file_handle);
    NTSTATUS handle_NtMapViewOfSection(const syscall_context& c, handle section_handle, handle process_handle,
                                       emulator_object<uint64_t> base_address, EMULATOR_CAST(EmulatorTraits<Emu64>::ULONG_PTR, ULONG_PTR),
                                       EMULATOR_CAST(EmulatorTraits<Emu64>::SIZE_T, SIZE_T), emulator_object<LARGE_INTEGER> section_offset,
                                       emulator_object<EMULATOR_CAST(EmulatorTraits<Emu64>::SIZE_T, SIZE_T)> view_size, SECTION_INHERIT,
                                       ULONG allocation_type, ULONG win32_protect);
    NTSTATUS handle_NtUnmapViewOfSection(const syscall_context& c, handle process_handle, uint64_t base_address);
    NTSTATUS handle_NtClose(const syscall_context& c, handle handle);
}

namespace sogen::test
{
    namespace
    {
        constexpr size_t section_size = 0x2000;

        class SectionViewLifetimeTest : public testing::Test
        {
          protected:
            void SetUp() override
            {
                this->emu = create_section_test_emulator();
                this->storage = this->emu->memory.allocate_memory(0x1000, memory_permission::read_write);
            }

            syscall_context context()
            {
                return {.win_emu = *this->emu, .emu = this->emu->vcpu(0).cpu, .vcpu = this->emu->vcpu(0), .proc = this->emu->process};
            }

            handle create_section(const uint64_t size = section_size)
            {
                const emulator_object<handle> output{this->emu->memory, this->storage};
                const emulator_object<ULARGE_INTEGER> maximum_size{this->emu->memory, this->storage + 0x100};
                maximum_size.write(ULARGE_INTEGER{.QuadPart = size});

                EXPECT_EQ(STATUS_SUCCESS, syscalls::handle_NtCreateSection(this->context(), output, 0, {this->emu->memory}, maximum_size,
                                                                           PAGE_READWRITE, SEC_COMMIT, {}));
                return output.read();
            }

            NTSTATUS try_map_view(const handle section, uint64_t& address, const uint64_t offset = 0, const uint64_t size = 0)
            {
                const emulator_object<uint64_t> base_address{this->emu->memory, this->storage + 0x200};
                const emulator_object<EMULATOR_CAST(EmulatorTraits<Emu64>::SIZE_T, SIZE_T)> view_size{this->emu->memory,
                                                                                                      this->storage + 0x300};
                const emulator_object<LARGE_INTEGER> section_offset{this->emu->memory, this->storage + 0x400};
                base_address.write(address);
                view_size.write(size);
                section_offset.write(LARGE_INTEGER{.QuadPart = static_cast<int64_t>(offset)});

                const auto status = syscalls::handle_NtMapViewOfSection(this->context(), section, CURRENT_PROCESS, base_address, 0, 0,
                                                                        section_offset, view_size, ViewUnmap, 0, PAGE_READWRITE);
                address = base_address.read();
                return status;
            }

            uint64_t map_view(const handle section, const uint64_t offset = 0, const uint64_t size = 0, uint64_t address = 0)
            {
                EXPECT_EQ(STATUS_SUCCESS, this->try_map_view(section, address, offset, size));
                return address;
            }

            bool is_committed(const uint64_t address)
            {
                return this->emu->memory.get_region_info(address).is_committed;
            }

            std::unique_ptr<windows_emulator> emu{};
            uint64_t storage{};
        };
    }

    TEST_F(SectionViewLifetimeTest, ViewSurvivesClosingTheSectionHandle)
    {
        const auto section = this->create_section();
        const auto view = this->map_view(section);
        ASSERT_NE(view, 0u);

        this->emu->memory.write_memory<uint32_t>(view, 0x600df00d);
        ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtClose(this->context(), section));

        ASSERT_TRUE(this->is_committed(view));
        EXPECT_EQ(0x600df00du, this->emu->memory.read_memory<uint32_t>(view));
        this->emu->memory.write_memory<uint32_t>(view, 0x1badb002);
        EXPECT_EQ(0x1badb002u, this->emu->memory.read_memory<uint32_t>(view));

        ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtUnmapViewOfSection(this->context(), CURRENT_PROCESS, view));
        EXPECT_FALSE(this->is_committed(view));
    }

    TEST_F(SectionViewLifetimeTest, AutomaticViewPlacementSurvivesAPartiallyReleasedReservation)
    {
        auto& memory = this->emu->memory;
        const auto section = this->create_section();
        const auto base =
            memory.allocate_memory(2 * ALLOCATION_GRANULARITY, memory_permission::read_write, false, DEFAULT_ALLOCATION_ADDRESS_64BIT);
        ASSERT_NE(base, 0u);
        const auto retained = base + ALLOCATION_GRANULARITY;
        memory.write_memory<uint32_t>(retained, 0x600df00d);
        ASSERT_TRUE(memory.release_memory(base, ALLOCATION_GRANULARITY));

        const auto view = this->map_view(section);
        ASSERT_NE(view, 0u);
        memory.write_memory<uint32_t>(view, 0x1badb002);
        EXPECT_EQ(0x1badb002u, memory.read_memory<uint32_t>(view));
        EXPECT_EQ(0x600df00du, memory.read_memory<uint32_t>(retained));
    }

    TEST_F(SectionViewLifetimeTest, ViewsLandWhereTheCallerPlacesThem)
    {
        if (!this->emu->memory.can_alias_host_memory_anywhere())
        {
            GTEST_SKIP() << "The backend cannot map host memory at a second address";
        }

        constexpr uint64_t view_size = ALLOCATION_GRANULARITY;
        const auto section = this->create_section(view_size);
        const auto base = this->emu->memory.allocate_memory(3 * view_size, memory_permission::read_write, true);
        ASSERT_NE(base, 0u);
        ASSERT_TRUE(this->emu->memory.release_memory(base, 0));

        const std::array<uint64_t, 3> views{base, base + view_size, base + 2 * view_size};
        for (const auto requested : views)
        {
            auto address = requested;
            ASSERT_EQ(STATUS_SUCCESS, this->try_map_view(section, address, 0, view_size));
            ASSERT_EQ(requested, address);
        }

        this->emu->memory.write_memory<uint32_t>(views[1] + 0x100, 0x600df00d);
        for (const auto view : views)
        {
            EXPECT_EQ(0x600df00du, this->emu->memory.read_memory<uint32_t>(view + 0x100));
        }

        this->emu->memory.write_memory<uint64_t>(views[2] - sizeof(uint32_t), 0x1badb002cafef00dull);
        for (const auto view : views)
        {
            EXPECT_EQ(0xcafef00du, this->emu->memory.read_memory<uint32_t>(view + view_size - sizeof(uint32_t)));
            EXPECT_EQ(0x1badb002u, this->emu->memory.read_memory<uint32_t>(view));
        }

        for (const auto requested : {views[1], views[1] + 0x1234})
        {
            auto conflicting = requested;
            EXPECT_EQ(STATUS_CONFLICTING_ADDRESSES, this->try_map_view(section, conflicting, 0, view_size));
            EXPECT_EQ(requested, conflicting);
            for (const auto view : views)
            {
                EXPECT_EQ(0x600df00du, this->emu->memory.read_memory<uint32_t>(view + 0x100));
            }
        }

        ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtUnmapViewOfSection(this->context(), CURRENT_PROCESS, views[1]));
        EXPECT_FALSE(this->is_committed(views[1]));
        for (const auto view : {views.front(), views.back()})
        {
            ASSERT_TRUE(this->is_committed(view));
        }
        this->emu->memory.write_memory<uint32_t>(views.front() + 0x100, 0x12345678);
        EXPECT_EQ(0x12345678u, this->emu->memory.read_memory<uint32_t>(views.back() + 0x100));

        auto replacement = views[1];
        ASSERT_EQ(STATUS_SUCCESS, this->try_map_view(section, replacement, 0, view_size));
        ASSERT_EQ(views[1], replacement);
        EXPECT_EQ(0x12345678u, this->emu->memory.read_memory<uint32_t>(replacement + 0x100));
        this->emu->memory.write_memory<uint32_t>(replacement + 0x100, 0xabcdef01);
        ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtClose(this->context(), section));

        ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtUnmapViewOfSection(this->context(), CURRENT_PROCESS, replacement));
        EXPECT_FALSE(this->is_committed(replacement));
        for (const auto view : {views.front(), views.back()})
        {
            ASSERT_TRUE(this->is_committed(view));
            EXPECT_EQ(0xabcdef01u, this->emu->memory.read_memory<uint32_t>(view + 0x100));
        }
        this->emu->memory.write_memory<uint32_t>(views.back() + 0x100, 0x87654321);
        EXPECT_EQ(0x87654321u, this->emu->memory.read_memory<uint32_t>(views.front() + 0x100));

        for (const auto view : {views.front(), views.back()})
        {
            ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtUnmapViewOfSection(this->context(), CURRENT_PROCESS, view));
            EXPECT_FALSE(this->is_committed(view));
        }
    }

    TEST_F(SectionViewLifetimeTest, BackingIsReleasedWithTheLastViewOnly)
    {
        const auto section = this->create_section();
        const auto first = this->map_view(section, 0, 0x1000);
        const auto second = this->map_view(section, 0x1000, 0x1000);
        ASSERT_NE(first, 0u);
        ASSERT_NE(second, 0u);
        ASSERT_NE(first, second);

        ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtClose(this->context(), section));

        ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtUnmapViewOfSection(this->context(), CURRENT_PROCESS, first));
        EXPECT_TRUE(this->is_committed(second));

        ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtUnmapViewOfSection(this->context(), CURRENT_PROCESS, second));
        EXPECT_FALSE(this->is_committed(second));
    }

    TEST_F(SectionViewLifetimeTest, BackingIsReleasedWhenTheHandleIsClosedAfterTheViews)
    {
        const auto section = this->create_section();
        const auto view = this->map_view(section);
        ASSERT_NE(view, 0u);

        ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtUnmapViewOfSection(this->context(), CURRENT_PROCESS, view));
        ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtClose(this->context(), section));
        EXPECT_FALSE(this->is_committed(view));
    }

    TEST_F(SectionViewLifetimeTest, OverlappingViewsShareMemory)
    {
        const auto section = this->create_section();
        const auto whole = this->map_view(section, 0, section_size);
        const auto tail = this->map_view(section, 0x1000, 0x1000);
        ASSERT_NE(whole, 0u);
        ASSERT_NE(tail, 0u);

        this->emu->memory.write_memory<uint32_t>(whole + 0x1000, 0x600df00d);
        EXPECT_EQ(0x600df00du, this->emu->memory.read_memory<uint32_t>(tail));

        ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtUnmapViewOfSection(this->context(), CURRENT_PROCESS, whole));
        this->emu->memory.write_memory<uint32_t>(tail + 4, 0x1badb002);
        EXPECT_EQ(0x600df00du, this->emu->memory.read_memory<uint32_t>(tail));
        EXPECT_EQ(0x1badb002u, this->emu->memory.read_memory<uint32_t>(tail + 4));
    }

    TEST_F(SectionViewLifetimeTest, SplitProtectionViewCanBeUnmappedAndReplaced)
    {
        if (!this->emu->memory.can_alias_host_memory_anywhere())
        {
            GTEST_SKIP() << "The backend cannot map host memory at a second address";
        }

        constexpr uint64_t view_size = ALLOCATION_GRANULARITY;
        const auto section = this->create_section(view_size);
        const auto base = this->emu->memory.allocate_memory(3 * view_size, memory_permission::read_write, true);
        ASSERT_NE(base, 0u);
        ASSERT_TRUE(this->emu->memory.release_memory(base, 0));

        const std::array<uint64_t, 3> views{base, base + view_size, base + 2 * view_size};
        for (const auto requested : views)
        {
            auto address = requested;
            ASSERT_EQ(STATUS_SUCCESS, this->try_map_view(section, address, 0, view_size));
            ASSERT_EQ(requested, address);
        }

        this->emu->memory.write_memory<uint32_t>(views.front(), 0x600df00d);
        this->emu->memory.write_memory<uint32_t>(views.back() + 0x1000, 0x1badb002);
        ASSERT_TRUE(this->emu->memory.protect_memory(views[1], 0x1000, memory_permission::read, nullptr));
        EXPECT_EQ(nt_memory_permission{memory_permission::read}, this->emu->memory.get_region_info(views[1]).permissions);
        EXPECT_EQ(nt_memory_permission{memory_permission::read_write}, this->emu->memory.get_region_info(views[1] + 0x1000).permissions);

        ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtUnmapViewOfSection(this->context(), CURRENT_PROCESS, views[1]));
        EXPECT_FALSE(this->is_committed(views[1]));
        EXPECT_FALSE(this->is_committed(views[1] + view_size - 0x1000));
        for (const auto view : {views.front(), views.back()})
        {
            ASSERT_TRUE(this->is_committed(view));
            EXPECT_EQ(0x600df00du, this->emu->memory.read_memory<uint32_t>(view));
            EXPECT_EQ(0x1badb002u, this->emu->memory.read_memory<uint32_t>(view + 0x1000));
        }
        this->emu->memory.write_memory<uint32_t>(views.front(), 0x12345678);
        EXPECT_EQ(0x12345678u, this->emu->memory.read_memory<uint32_t>(views.back()));

        auto replacement = views[1];
        ASSERT_EQ(STATUS_SUCCESS, this->try_map_view(section, replacement, 0, view_size));
        ASSERT_EQ(views[1], replacement);
        EXPECT_EQ(0x12345678u, this->emu->memory.read_memory<uint32_t>(replacement));
        EXPECT_EQ(0x1badb002u, this->emu->memory.read_memory<uint32_t>(replacement + 0x1000));
        this->emu->memory.write_memory<uint32_t>(replacement, 0xabcdef01);
        this->emu->memory.write_memory<uint32_t>(replacement + 0x1000, 0x87654321);
        for (const auto view : {views.front(), views.back()})
        {
            EXPECT_EQ(0xabcdef01u, this->emu->memory.read_memory<uint32_t>(view));
            EXPECT_EQ(0x87654321u, this->emu->memory.read_memory<uint32_t>(view + 0x1000));
        }

        ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtClose(this->context(), section));
        for (const auto view : views)
        {
            ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtUnmapViewOfSection(this->context(), CURRENT_PROCESS, view));
        }
    }

    TEST_F(SectionViewLifetimeTest, OverlappingViewsSurviveASnapshot)
    {
        const auto section = this->create_section();
        const auto whole = this->map_view(section, 0, section_size);
        const auto tail = this->map_view(section, 0x1000, 0x1000);
        ASSERT_NE(whole, 0u);
        ASSERT_NE(tail, 0u);
        this->emu->memory.write_memory<uint32_t>(tail, 0x600df00d);
        ASSERT_TRUE(this->emu->memory.protect_memory(whole, 0x1000, memory_permission::read, nullptr));

        this->emu->save_snapshot();
        this->emu->memory.write_memory<uint32_t>(tail, 0x1badb002);
        this->emu->restore_snapshot();

        EXPECT_EQ(0x600df00du, this->emu->memory.read_memory<uint32_t>(whole + 0x1000));
        EXPECT_EQ(nt_memory_permission{memory_permission::read}, this->emu->memory.get_region_info(whole).permissions);
        EXPECT_EQ(nt_memory_permission{memory_permission::read_write}, this->emu->memory.get_region_info(tail).permissions);
        this->emu->memory.write_memory<uint32_t>(whole + 0x1004, 0xcafef00d);
        EXPECT_EQ(0xcafef00du, this->emu->memory.read_memory<uint32_t>(tail + 4));

        ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtClose(this->context(), section));
        ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtUnmapViewOfSection(this->context(), CURRENT_PROCESS, whole));
        EXPECT_EQ(0x600df00du, this->emu->memory.read_memory<uint32_t>(tail));
    }
}

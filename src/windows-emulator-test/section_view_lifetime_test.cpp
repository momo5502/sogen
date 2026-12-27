#include "std_include.hpp"

#include <array>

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

    TEST_F(SectionViewLifetimeTest, SnapshotRestoresZeroBlocksAndPartialTailsThroughAliases)
    {
        constexpr size_t block_size = 0x10000;
        constexpr size_t size = 2 * block_size + 0x1000;
        const auto section = this->create_section(size);
        const auto whole = this->map_view(section, 0, size);
        const auto alias = this->map_view(section, block_size, size - block_size);
        const std::vector<uint8_t> initial(size, 0);
        this->emu->memory.write_memory(whole, initial.data(), initial.size());
        this->emu->memory.write_memory<uint8_t>(whole + block_size - 1, 0x42);

        this->emu->save_snapshot();
        for (const auto offset : {size_t{0}, block_size - 1, block_size, 2 * block_size - 1, size - 1})
        {
            this->emu->memory.write_memory<uint8_t>(whole + offset, 0x99);
        }
        this->emu->restore_snapshot();

        auto expected = initial;
        expected[block_size - 1] = 0x42;
        std::vector<uint8_t> restored(size);
        this->emu->memory.read_memory(whole, restored.data(), restored.size());
        EXPECT_EQ(restored, expected);
        EXPECT_EQ(this->emu->memory.read_memory<uint8_t>(alias), 0);
        EXPECT_EQ(this->emu->memory.read_memory<uint8_t>(alias + block_size + 0xFFF), 0);

        this->emu->memory.write_memory<uint8_t>(alias + block_size + 0xFFF, 0x77);
        this->emu->restore_snapshot();
        EXPECT_EQ(this->emu->memory.read_memory<uint8_t>(whole + size - 1), 0);
    }

    TEST_F(SectionViewLifetimeTest, SnapshotRestoresBackingAfterATemporaryViewIsUnmapped)
    {
        const auto section = this->create_section();
        const auto before = this->map_view(section);
        this->emu->memory.write_memory<uint32_t>(before, 0x12345678);
        ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtUnmapViewOfSection(this->context(), CURRENT_PROCESS, before));

        this->emu->save_snapshot();
        for (size_t iteration = 0; iteration < 2; ++iteration)
        {
            const auto temporary = this->map_view(section);
            this->emu->memory.write_memory<uint32_t>(temporary, 0xDEADBEEF);
            ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtUnmapViewOfSection(this->context(), CURRENT_PROCESS, temporary));
            this->emu->restore_snapshot();

            const auto restored = this->map_view(section);
            EXPECT_EQ(this->emu->memory.read_memory<uint32_t>(restored), 0x12345678u);
            ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtUnmapViewOfSection(this->context(), CURRENT_PROCESS, restored));
        }
    }

    TEST_F(SectionViewLifetimeTest, SnapshotRestoresUnviewedFileStorageAfterFileWritesAndGrowth)
    {
        constexpr size_t size = 0x11000;
        utils::shared_host_buffer backing{size};
        backing.data()[0] = 0x42;
        backing.data()[size - 1] = 0x24;
        const file_identity file{};
        auto& views = this->emu->process.section_views;
        const auto storage_id = views.adopt_file_storage(std::move(backing), file, u"cached.bin", {.size = size});
        this->emu->save_snapshot();

        const std::array<std::byte, 1> changed{std::byte{0x99}};
        for (const auto offset : {size_t{0}, size - 1})
        {
            views.write_file_storage(file, offset, changed, {.size = size});
            this->emu->restore_snapshot();
            const auto data = views.storage_data(storage_id);
            ASSERT_TRUE(data.has_value());
            EXPECT_EQ(data->front(), 0x42);
            EXPECT_EQ(data->back(), 0x24);
        }

        views.grow_storage(this->emu->memory, storage_id, utils::shared_host_buffer{2 * size});
        this->emu->restore_snapshot();
        const auto data = views.storage_data(storage_id);
        ASSERT_TRUE(data.has_value());
        ASSERT_EQ(data->size(), size);
        EXPECT_EQ(data->front(), 0x42);
        EXPECT_EQ(data->back(), 0x24);
    }

    TEST_F(SectionViewLifetimeTest, SnapshotRestoresUnviewedNamedStorageAfterExternalWrites)
    {
        auto backing = utils::shared_host_buffer::create_named(section_size);
        if (backing.name().empty())
        {
            GTEST_SKIP() << "This host has no named shared memory";
        }
        auto external = utils::shared_host_buffer::open_named(backing.name(), section_size);
        ASSERT_TRUE(external.has_value());
        backing.data()[0] = 0x42;
        auto& views = this->emu->process.section_views;
        const auto storage_id = views.adopt_storage(std::move(backing));
        this->emu->save_snapshot();

        for (size_t iteration = 0; iteration < 2; ++iteration)
        {
            external->data()[0] = 0x99;
            external->data()[section_size - 1] = 0x99;
            this->emu->restore_snapshot();
            const auto data = views.storage_data(storage_id);
            ASSERT_TRUE(data.has_value());
            EXPECT_EQ(data->front(), 0x42);
            EXPECT_EQ(data->back(), 0);
            EXPECT_EQ(external->data()[0], 0x42);
        }
    }

    TEST_F(SectionViewLifetimeTest, StateFileRestoreDoesNotTrustSnapshotCleanMarkers)
    {
        auto& views = this->emu->process.section_views;
        utils::shared_host_buffer original{section_size};
        original.data()[0] = 0x42;
        const auto storage_id = views.adopt_storage(std::move(original));
        utils::buffer_serializer snapshot{};
        views.serialize(snapshot, this->emu->memory);
        views.capture_snapshot();

        section_view_manager different{};
        utils::shared_host_buffer changed{section_size};
        changed.data()[0] = 0x99;
        ASSERT_EQ(different.adopt_storage(std::move(changed)), storage_id);
        utils::buffer_serializer state{};
        different.serialize(state, this->emu->memory);
        utils::buffer_deserializer state_buffer{state};
        views.deserialize(state_buffer);
        ASSERT_EQ(views.storage_data(storage_id)->front(), 0x99);

        utils::buffer_deserializer snapshot_buffer{snapshot};
        views.deserialize(snapshot_buffer, true);
        ASSERT_EQ(views.storage_data(storage_id)->front(), 0x42);
    }

    TEST_F(SectionViewLifetimeTest, InterruptedSnapshotRestoreKeepsTheBackingDirtyForRetry)
    {
        constexpr size_t block_size = 0x10000;
        constexpr size_t size = block_size + 0x1000;
        auto& views = this->emu->process.section_views;
        utils::shared_host_buffer backing{size};
        backing.data()[0] = 0x42;
        std::memset(backing.data() + block_size, 0x24, size - block_size);
        const file_identity file{};
        const auto storage_id = views.adopt_file_storage(std::move(backing), file, u"cached.bin", {.size = size});
        utils::buffer_serializer snapshot{};
        views.serialize(snapshot, this->emu->memory);
        views.capture_snapshot();

        const std::array<std::byte, 1> changed{std::byte{0x99}};
        views.write_file_storage(file, 0, changed, {.size = size});
        views.write_file_storage(file, size - 1, changed, {.size = size});
        const auto& saved = snapshot.get_buffer();
        const std::vector<std::byte> tail(size - block_size, std::byte{0x24});
        const auto payload = std::search(saved.begin(), saved.end(), tail.begin(), tail.end());
        ASSERT_NE(payload, saved.end());
        const auto truncated_size = static_cast<size_t>(payload - saved.begin()) + tail.size() - 1;
        utils::buffer_deserializer truncated{std::span(saved).first(truncated_size)};
        EXPECT_THROW(views.deserialize(truncated, true), std::runtime_error);
        ASSERT_EQ(views.storage_data(storage_id)->back(), 0x99);

        utils::buffer_deserializer retry{snapshot};
        views.deserialize(retry, true);
        EXPECT_EQ(views.storage_data(storage_id)->front(), 0x42);
        EXPECT_EQ(views.storage_data(storage_id)->back(), 0x24);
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

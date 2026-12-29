#include "std_include.hpp"

namespace sogen::syscalls
{
    NTSTATUS handle_NtGdiDdDDICreateAllocation(const syscall_context& c, emulator_object<EMU_D3DKMT_CREATEALLOCATION> allocation);
    NTSTATUS handle_NtGdiDdDDIShareObjects(const syscall_context& c, uint32_t count, emulator_pointer objects,
                                           emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> attributes, ACCESS_MASK access,
                                           emulator_object<handle> shared_handle);
    NTSTATUS handle_NtGdiDdDDIQueryResourceInfoFromNtHandle(const syscall_context& c,
                                                            emulator_object<EMU_D3DKMT_QUERYRESOURCEINFOFROMNTHANDLE> resource_info);
    NTSTATUS handle_NtGdiDdDDIOpenResourceFromNtHandle(const syscall_context& c,
                                                       emulator_object<EMU_D3DKMT_OPENRESOURCEFROMNTHANDLE> open_resource);
    NTSTATUS handle_NtClose(const syscall_context& c, handle object);
}

namespace sogen::test
{
    namespace
    {
        class DxgkSharedResourceTest : public testing::Test
        {
          protected:
            void SetUp() override
            {
                this->emu.setup_process_if_necessary();
                this->source_device = this->emu.process.dxgk.create_device();
                this->target_device = this->emu.process.dxgk.create_device();
                this->storage = this->emu.memory.allocate_memory(0x4000, memory_permission::read_write);
                ASSERT_NE(0u, this->source_device);
                ASSERT_NE(0u, this->target_device);
                ASSERT_NE(0u, this->storage);
            }

            syscall_context context()
            {
                return {.win_emu = this->emu, .emu = this->emu.vcpu(0).cpu, .vcpu = this->emu.vcpu(0), .proc = this->emu.process};
            }

            struct shared_fixture
            {
                uint32_t resource{};
                uint32_t allocation{};
                handle shared{};
            };

            shared_fixture create_resource(const uint32_t flags, const uint64_t runtime_address = 0, const uint64_t driver_address = 0)
            {
                const std::array<uint8_t, 8> runtime{11, 12, 13, 14, 15, 16, 17, 18};
                const std::array<uint8_t, 4> resource_private{21, 22, 23, 24};
                const std::array<uint32_t, 7> allocation_private{1, 16, 0, 0, 0, 16, 16};
                this->emu.memory.write_memory(this->storage + 0x100, runtime);
                this->emu.memory.write_memory(this->storage + 0x200, resource_private);
                this->emu.memory.write_memory(this->storage + 0x300, allocation_private);

                EMU_D3DDDI_ALLOCATIONINFO allocation_info{};
                allocation_info.pPrivateDriverData = this->storage + 0x300;
                allocation_info.PrivateDriverDataSize = sizeof(allocation_private);
                this->emu.memory.write_memory(this->storage + 0x400, allocation_info);

                EMU_D3DKMT_CREATEALLOCATION create{};
                create.hDevice = this->source_device;
                create.pPrivateRuntimeData = runtime_address ? runtime_address : this->storage + 0x100;
                create.PrivateRuntimeDataSize = sizeof(runtime);
                create.pPrivateDriverData = driver_address ? driver_address : this->storage + 0x200;
                create.PrivateDriverDataSize = sizeof(resource_private);
                create.NumAllocations = 1;
                create.pAllocationInfo = this->storage + 0x400;
                create.Flags = flags;
                this->emu.memory.write_memory(this->storage, create);
                EXPECT_EQ(STATUS_SUCCESS, syscalls::handle_NtGdiDdDDICreateAllocation(this->context(), {this->emu.memory, this->storage}));
                create = this->emu.memory.read_memory<EMU_D3DKMT_CREATEALLOCATION>(this->storage);
                allocation_info = this->emu.memory.read_memory<EMU_D3DDDI_ALLOCATIONINFO>(this->storage + 0x400);
                EXPECT_NE(0u, create.hResource);
                EXPECT_NE(0u, allocation_info.hAllocation);
                return {create.hResource, allocation_info.hAllocation, {}};
            }

            NTSTATUS share_object(const uint32_t object)
            {
                this->emu.memory.write_memory(this->storage + 0x500, object);
                return syscalls::handle_NtGdiDdDDIShareObjects(this->context(), 1, this->storage + 0x500, {this->emu.memory, 0}, 0x20000,
                                                               {this->emu.memory, this->storage + 0x508});
            }

            shared_fixture create_and_share()
            {
                auto created = this->create_resource(0x43);
                EXPECT_EQ(STATUS_SUCCESS, this->share_object(created.resource));
                created.shared = this->emu.memory.read_memory<handle>(this->storage + 0x508);
                EXPECT_NE(0u, created.shared.bits);
                return created;
            }

            windows_emulator emu = create_sample_emulator();
            uint64_t storage{};
            uint32_t source_device{};
            uint32_t target_device{};
        };
    }

    TEST_F(DxgkSharedResourceTest, WarpVolumeTextureBacksEveryDepthSlice)
    {
        const std::array<uint32_t, 7> texture{4, 32, 32, 32, 28, 128, 131072};
        this->emu.memory.write_memory(this->storage + 0x200, texture);

        EMU_D3DDDI_ALLOCATIONINFO info{};
        info.pPrivateDriverData = this->storage + 0x200;
        info.PrivateDriverDataSize = sizeof(texture);
        this->emu.memory.write_memory(this->storage + 0x100, info);

        EMU_D3DKMT_CREATEALLOCATION create{};
        create.hDevice = this->source_device;
        create.NumAllocations = 1;
        create.pAllocationInfo = this->storage + 0x100;
        this->emu.memory.write_memory(this->storage, create);
        ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtGdiDdDDICreateAllocation(this->context(), {this->emu.memory, this->storage}));

        info = this->emu.memory.read_memory<EMU_D3DDDI_ALLOCATIONINFO>(this->storage + 0x100);
        const auto* allocation = this->emu.process.dxgk.get_allocation(info.hAllocation);
        ASSERT_NE(nullptr, allocation);
        EXPECT_GE(allocation->backing_size, 32u * 32 * 32 * sizeof(uint32_t));
    }

    TEST_F(DxgkSharedResourceTest, NtHandleQueryAndOpenRoundTripPrivateDataAndShareBacking)
    {
        const auto created = this->create_and_share();
        ASSERT_NE(0u, created.shared.bits);
        const auto* original = this->emu.process.dxgk.get_allocation(created.allocation);
        ASSERT_NE(nullptr, original);
        const auto backing = original->backing_memory;
        this->emu.memory.write_memory(backing, uint32_t{0x12345678});

        EMU_D3DKMT_QUERYRESOURCEINFOFROMNTHANDLE query{};
        query.hDevice = this->target_device;
        query.hNtHandle = created.shared.bits;
        this->emu.memory.write_memory(this->storage + 0x600, query);
        ASSERT_EQ(STATUS_SUCCESS,
                  syscalls::handle_NtGdiDdDDIQueryResourceInfoFromNtHandle(this->context(), {this->emu.memory, this->storage + 0x600}));
        query = this->emu.memory.read_memory<EMU_D3DKMT_QUERYRESOURCEINFOFROMNTHANDLE>(this->storage + 0x600);
        EXPECT_EQ(8u, query.PrivateRuntimeDataSize);
        EXPECT_EQ(28u, query.TotalPrivateDriverDataSize);
        EXPECT_EQ(4u, query.ResourcePrivateDriverDataSize);
        EXPECT_EQ(1u, query.NumAllocations);

        query.pPrivateRuntimeData = this->storage + 0x700;
        const std::array<uint8_t, 8> unchanged{0xA5, 0xA5, 0xA5, 0xA5, 0xA5, 0xA5, 0xA5, 0xA5};
        this->emu.memory.write_memory(this->storage + 0x700, unchanged);
        query.PrivateRuntimeDataSize = 7;
        this->emu.memory.write_memory(this->storage + 0x600, query);
        EXPECT_EQ(STATUS_BUFFER_TOO_SMALL,
                  syscalls::handle_NtGdiDdDDIQueryResourceInfoFromNtHandle(this->context(), {this->emu.memory, this->storage + 0x600}));
        EXPECT_EQ(unchanged, (this->emu.memory.read_memory<std::array<uint8_t, 8>>(this->storage + 0x700)));
        EXPECT_EQ(8u, this->emu.memory.read_memory<EMU_D3DKMT_QUERYRESOURCEINFOFROMNTHANDLE>(this->storage + 0x600).PrivateRuntimeDataSize);
        query.PrivateRuntimeDataSize = 8;
        this->emu.memory.write_memory(this->storage + 0x600, query);
        ASSERT_EQ(STATUS_SUCCESS,
                  syscalls::handle_NtGdiDdDDIQueryResourceInfoFromNtHandle(this->context(), {this->emu.memory, this->storage + 0x600}));
        EXPECT_EQ((std::array<uint8_t, 8>{11, 12, 13, 14, 15, 16, 17, 18}),
                  (this->emu.memory.read_memory<std::array<uint8_t, 8>>(this->storage + 0x700)));

        EMU_D3DKMT_OPENRESOURCEFROMNTHANDLE open{};
        open.hDevice = this->target_device;
        open.hNtHandle = created.shared.bits;
        open.NumAllocations = 1;
        open.pOpenAllocationInfo2 = this->storage + 0x800;
        open.PrivateRuntimeDataSize = query.PrivateRuntimeDataSize;
        open.pPrivateRuntimeData = this->storage + 0x900;
        open.ResourcePrivateDriverDataSize = query.ResourcePrivateDriverDataSize;
        open.pResourcePrivateDriverData = this->storage + 0xA00;
        open.TotalPrivateDriverDataBufferSize = query.TotalPrivateDriverDataSize;
        open.pTotalPrivateDriverDataBuffer = this->storage + 0xB00;
        this->emu.memory.write_memory(this->storage + 0x600, open);
        ASSERT_EQ(STATUS_SUCCESS,
                  syscalls::handle_NtGdiDdDDIOpenResourceFromNtHandle(this->context(), {this->emu.memory, this->storage + 0x600}));
        open = this->emu.memory.read_memory<EMU_D3DKMT_OPENRESOURCEFROMNTHANDLE>(this->storage + 0x600);
        const auto info = this->emu.memory.read_memory<EMU_D3DDDI_OPENALLOCATIONINFO2>(this->storage + 0x800);
        EXPECT_NE(created.resource, open.hResource);
        EXPECT_EQ(0u, open.hKeyedMutex);
        EXPECT_EQ(0u, open.hSyncObject);
        EXPECT_EQ(this->storage + 0xB00, info.pPrivateDriverData);
        EXPECT_EQ(28u, info.PrivateDriverDataSize);
        EXPECT_EQ(backing, info.GpuVirtualAddress);
        EXPECT_EQ((std::array<uint8_t, 4>{21, 22, 23, 24}), (this->emu.memory.read_memory<std::array<uint8_t, 4>>(this->storage + 0xA00)));
        EXPECT_EQ((std::array<uint32_t, 7>{1, 16, 0, 0, 0, 16, 16}),
                  (this->emu.memory.read_memory<std::array<uint32_t, 7>>(this->storage + 0xB00)));
        EXPECT_EQ(0x12345678u, this->emu.memory.read_memory<uint32_t>(info.GpuVirtualAddress));

        ASSERT_TRUE(this->emu.process.dxgk.destroy_allocation(this->emu.memory, created.allocation));
        EXPECT_EQ(0x12345678u, this->emu.memory.read_memory<uint32_t>(info.GpuVirtualAddress));
        EXPECT_EQ(STATUS_SUCCESS, syscalls::handle_NtClose(this->context(), created.shared));
        EXPECT_EQ(0x12345678u, this->emu.memory.read_memory<uint32_t>(info.GpuVirtualAddress));
        utils::buffer_serializer saved{};
        this->emu.process.dxgk.serialize(saved);
        utils::buffer_deserializer restore{saved};
        this->emu.process.dxgk.deserialize(restore);
        EXPECT_EQ(0x12345678u, this->emu.memory.read_memory<uint32_t>(info.GpuVirtualAddress));
        EXPECT_EQ(1u, this->emu.process.dxgk.destroy_resource_allocations(this->emu.memory, open.hResource));
        EXPECT_FALSE(this->emu.memory.get_region_info(backing).is_committed);
    }

    TEST_F(DxgkSharedResourceTest, QueryRejectsUnknownNtHandleAndOpenRejectsShortBuffers)
    {
        EMU_D3DKMT_QUERYRESOURCEINFOFROMNTHANDLE query{};
        query.hDevice = this->target_device;
        query.hNtHandle = 0x1234;
        this->emu.memory.write_memory(this->storage, query);
        EXPECT_EQ(STATUS_INVALID_HANDLE,
                  syscalls::handle_NtGdiDdDDIQueryResourceInfoFromNtHandle(this->context(), {this->emu.memory, this->storage}));

        const auto created = this->create_and_share();
        EMU_D3DKMT_OPENRESOURCEFROMNTHANDLE open{};
        open.hDevice = this->target_device;
        open.hNtHandle = created.shared.bits;
        open.NumAllocations = 1;
        open.pOpenAllocationInfo2 = this->storage + 0x800;
        open.PrivateRuntimeDataSize = 8;
        open.pPrivateRuntimeData = this->storage + 0x900;
        open.ResourcePrivateDriverDataSize = 4;
        open.pResourcePrivateDriverData = this->storage + 0xA00;
        open.TotalPrivateDriverDataBufferSize = 27;
        std::array<uint8_t, 28> sentinel{};
        sentinel.fill(0x5A);
        this->emu.memory.write_memory(this->storage + 0xB00, sentinel);
        open.pTotalPrivateDriverDataBuffer = this->storage + 0xB00;
        this->emu.memory.write_memory(this->storage + 0x600, open);
        EXPECT_EQ(STATUS_BUFFER_TOO_SMALL,
                  syscalls::handle_NtGdiDdDDIOpenResourceFromNtHandle(this->context(), {this->emu.memory, this->storage + 0x600}));
        EXPECT_EQ(sentinel, (this->emu.memory.read_memory<std::array<uint8_t, 28>>(this->storage + 0xB00)));
        EXPECT_EQ(STATUS_SUCCESS, syscalls::handle_NtClose(this->context(), created.shared));
    }

    TEST_F(DxgkSharedResourceTest, SharingRequiresNtSecurityFlagAndResourceHandle)
    {
        const auto private_resource = this->create_resource(1);
        ASSERT_NE(0u, private_resource.resource);
        EXPECT_EQ(STATUS_INVALID_PARAMETER, this->share_object(private_resource.resource));

        const auto shared_resource = this->create_resource(0x43);
        ASSERT_NE(0u, shared_resource.allocation);
        EXPECT_EQ(STATUS_INVALID_PARAMETER, this->share_object(shared_resource.allocation));
        ASSERT_EQ(STATUS_SUCCESS, this->share_object(shared_resource.resource));
        const auto shared = this->emu.memory.read_memory<handle>(this->storage + 0x508);
        EXPECT_EQ(STATUS_SUCCESS, syscalls::handle_NtClose(this->context(), shared));
    }

    TEST_F(DxgkSharedResourceTest, NonSharedResourceDoesNotReadNtSharePrivateData)
    {
        const auto created = this->create_resource(1, 0xDEADBEEF, 0xDEADBEEF);
        ASSERT_NE(0u, created.allocation);
        const auto* metadata = this->emu.process.dxgk.get_resource_private_data(created.resource);
        ASSERT_NE(nullptr, metadata);
        EXPECT_TRUE(metadata->runtime_private_data.empty());
        EXPECT_TRUE(metadata->resource_private_data.empty());
    }

    TEST_F(DxgkSharedResourceTest, SharedResourcePrivateDataCanSpanReadableRegions)
    {
        const auto region = this->emu.memory.allocate_memory(0x2000, memory_permission::read_write);
        ASSERT_NE(0u, region);
        const std::array<uint8_t, 8> runtime{31, 32, 33, 34, 35, 36, 37, 38};
        this->emu.memory.write_memory(region + 0xFFC, runtime);
        ASSERT_TRUE(this->emu.memory.protect_memory(region + 0x1000, 0x1000, memory_permission::read));
        ASSERT_NE(this->emu.memory.get_region_info(region + 0xFFC).start, this->emu.memory.get_region_info(region + 0x1000).start);

        const auto created = this->create_resource(0x43, region + 0xFFC);
        ASSERT_NE(0u, created.allocation);
        ASSERT_EQ(STATUS_SUCCESS, this->share_object(created.resource));
        const auto shared = this->emu.memory.read_memory<handle>(this->storage + 0x508);
        ASSERT_NE(0u, shared.bits);

        EMU_D3DKMT_QUERYRESOURCEINFOFROMNTHANDLE query{};
        query.hDevice = this->target_device;
        query.hNtHandle = shared.bits;
        query.pPrivateRuntimeData = this->storage + 0x700;
        query.PrivateRuntimeDataSize = sizeof(runtime);
        this->emu.memory.write_memory(this->storage + 0x600, query);
        ASSERT_EQ(STATUS_SUCCESS,
                  syscalls::handle_NtGdiDdDDIQueryResourceInfoFromNtHandle(this->context(), {this->emu.memory, this->storage + 0x600}));
        EXPECT_EQ(runtime, (this->emu.memory.read_memory<std::array<uint8_t, 8>>(this->storage + 0x700)));
        EXPECT_EQ(STATUS_SUCCESS, syscalls::handle_NtClose(this->context(), shared));
    }

    TEST_F(DxgkSharedResourceTest, ZeroAllocationResourceIsRejectedWithoutPublishingAHandle)
    {
        EMU_D3DKMT_CREATEALLOCATION request{};
        request.hDevice = this->source_device;
        request.Flags = 0x43;
        this->emu.memory.write_memory(this->storage, request);
        EXPECT_EQ(STATUS_INVALID_PARAMETER,
                  syscalls::handle_NtGdiDdDDICreateAllocation(this->context(), {this->emu.memory, this->storage}));
        EXPECT_EQ(0u, this->emu.memory.read_memory<EMU_D3DKMT_CREATEALLOCATION>(this->storage).hResource);
    }

    TEST_F(DxgkSharedResourceTest, FailedFirstAllocationDoesNotPublishResourceOrAllocation)
    {
        EMU_D3DDDI_ALLOCATIONINFO info{};
        info.pPrivateDriverData = 0xDEADBEEF;
        info.PrivateDriverDataSize = 8;
        info.hAllocation = 0x12345678;
        this->emu.memory.write_memory(this->storage + 0x400, info);

        EMU_D3DKMT_CREATEALLOCATION request{};
        request.hDevice = this->source_device;
        request.Flags = 0x43;
        request.NumAllocations = 1;
        request.pAllocationInfo = this->storage + 0x400;
        this->emu.memory.write_memory(this->storage, request);
        EXPECT_EQ(STATUS_ACCESS_VIOLATION, syscalls::handle_NtGdiDdDDICreateAllocation(this->context(), {this->emu.memory, this->storage}));
        EXPECT_EQ(0u, this->emu.memory.read_memory<EMU_D3DKMT_CREATEALLOCATION>(this->storage).hResource);
        EXPECT_EQ(info.hAllocation, this->emu.memory.read_memory<EMU_D3DDDI_ALLOCATIONINFO>(this->storage + 0x400).hAllocation);
    }

    TEST_F(DxgkSharedResourceTest, DestroyingEmptyResourceRemovesItsMetadata)
    {
        auto& dxgk = this->emu.process.dxgk;
        const auto resource = dxgk.create_resource();
        ASSERT_NE(nullptr, dxgk.get_resource_private_data(resource));
        EXPECT_EQ(0u, dxgk.destroy_resource_allocations(this->emu.memory, resource));
        EXPECT_EQ(nullptr, dxgk.get_resource_private_data(resource));
    }

    TEST_F(DxgkSharedResourceTest, CreateAllocationRejectsUnknownResourceWithoutChangingOutputs)
    {
        EMU_D3DDDI_ALLOCATIONINFO info{};
        info.hAllocation = 0x12345678;
        this->emu.memory.write_memory(this->storage + 0x400, info);

        EMU_D3DKMT_CREATEALLOCATION request{};
        request.hDevice = this->source_device;
        request.hResource = 0xDEADBEEF;
        request.NumAllocations = 1;
        request.pAllocationInfo = this->storage + 0x400;

        for (const uint32_t flags : {0u, 1u})
        {
            request.Flags = flags;
            this->emu.memory.write_memory(this->storage, request);
            EXPECT_NE(STATUS_SUCCESS, syscalls::handle_NtGdiDdDDICreateAllocation(this->context(), {this->emu.memory, this->storage}));
            EXPECT_EQ(info.hAllocation, this->emu.memory.read_memory<EMU_D3DDDI_ALLOCATIONINFO>(this->storage + 0x400).hAllocation);
            EXPECT_EQ(request.hResource, this->emu.memory.read_memory<EMU_D3DKMT_CREATEALLOCATION>(this->storage).hResource);
        }
    }

    TEST_F(DxgkSharedResourceTest, SharedResourceRejectsHugeUnmappedPrivateDataBeforeAllocating)
    {
        EMU_D3DKMT_CREATEALLOCATION request{};
        request.hDevice = this->source_device;
        request.Flags = 0x43;
        request.NumAllocations = 1;
        request.pAllocationInfo = this->storage + 0x400;
        request.PrivateRuntimeDataSize = UINT32_MAX;

        for (const auto address : {uint64_t{0xDEADBEEF}, this->storage + 0x100})
        {
            request.pPrivateRuntimeData = address;
            this->emu.memory.write_memory(this->storage, request);
            EXPECT_EQ(STATUS_ACCESS_VIOLATION,
                      syscalls::handle_NtGdiDdDDICreateAllocation(this->context(), {this->emu.memory, this->storage}));
            EXPECT_EQ(0u, this->emu.memory.read_memory<EMU_D3DKMT_CREATEALLOCATION>(this->storage).hResource);
        }
    }

    TEST_F(DxgkSharedResourceTest, AddingAllocationToShareableResourcePreservesOriginalPrivateData)
    {
        const auto created = this->create_resource(0x43);
        ASSERT_NE(0u, created.resource);

        EMU_D3DDDI_ALLOCATIONINFO info{};
        info.pPrivateDriverData = this->storage + 0x300;
        info.PrivateDriverDataSize = 28;
        this->emu.memory.write_memory(this->storage + 0x400, info);

        EMU_D3DKMT_CREATEALLOCATION request{};
        request.hDevice = this->source_device;
        request.hResource = created.resource;
        request.Flags = 1;
        request.NumAllocations = 1;
        request.pAllocationInfo = this->storage + 0x400;
        request.pPrivateRuntimeData = 0xDEADBEEF;
        request.PrivateRuntimeDataSize = UINT32_MAX;
        request.pPrivateDriverData = 0xDEADBEEF;
        request.PrivateDriverDataSize = UINT32_MAX;
        this->emu.memory.write_memory(this->storage, request);
        ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtGdiDdDDICreateAllocation(this->context(), {this->emu.memory, this->storage}));
        EXPECT_EQ(created.resource, this->emu.memory.read_memory<EMU_D3DKMT_CREATEALLOCATION>(this->storage).hResource);
        ASSERT_NE(0u, this->emu.memory.read_memory<EMU_D3DDDI_ALLOCATIONINFO>(this->storage + 0x400).hAllocation);

        ASSERT_EQ(STATUS_SUCCESS, this->share_object(created.resource));
        const auto shared = this->emu.memory.read_memory<handle>(this->storage + 0x508);
        ASSERT_NE(0u, shared.bits);

        EMU_D3DKMT_QUERYRESOURCEINFOFROMNTHANDLE query{};
        query.hDevice = this->target_device;
        query.hNtHandle = shared.bits;
        query.PrivateRuntimeDataSize = 8;
        query.pPrivateRuntimeData = this->storage + 0x700;
        this->emu.memory.write_memory(this->storage + 0x600, query);
        ASSERT_EQ(STATUS_SUCCESS,
                  syscalls::handle_NtGdiDdDDIQueryResourceInfoFromNtHandle(this->context(), {this->emu.memory, this->storage + 0x600}));
        query = this->emu.memory.read_memory<EMU_D3DKMT_QUERYRESOURCEINFOFROMNTHANDLE>(this->storage + 0x600);
        EXPECT_EQ(8u, query.PrivateRuntimeDataSize);
        EXPECT_EQ(4u, query.ResourcePrivateDriverDataSize);
        EXPECT_EQ(56u, query.TotalPrivateDriverDataSize);
        EXPECT_EQ(2u, query.NumAllocations);
        EXPECT_EQ((std::array<uint8_t, 8>{11, 12, 13, 14, 15, 16, 17, 18}),
                  (this->emu.memory.read_memory<std::array<uint8_t, 8>>(this->storage + 0x700)));
        EXPECT_EQ(STATUS_SUCCESS, syscalls::handle_NtClose(this->context(), shared));
    }
}

#include "std_include.hpp"

namespace sogen::syscalls
{
    NTSTATUS handle_NtGdiDdDDICreateSynchronizationObject(const syscall_context& c,
                                                          emulator_object<EMU_D3DKMT_CREATESYNCHRONIZATIONOBJECT2> sync_object_desc);
    NTSTATUS handle_NtGdiDdDDIDestroySynchronizationObject(const syscall_context& c,
                                                           emulator_object<EMU_D3DKMT_DESTROYSYNCHRONIZATIONOBJECT> sync_object_desc);
    NTSTATUS handle_NtGdiDdDDIShareObjects(const syscall_context& c, uint32_t count, emulator_pointer objects,
                                           emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> attributes, ACCESS_MASK access,
                                           emulator_object<handle> shared_handle);
    NTSTATUS handle_NtGdiDdDDIOpenSyncObjectFromNtHandle2(const syscall_context& c,
                                                          emulator_object<EMU_D3DKMT_OPENSYNCOBJECTFROMNTHANDLE2> sync_object_desc);
    NTSTATUS handle_NtGdiDdDDISignalSynchronizationObjectFromCpu(
        const syscall_context& c, emulator_object<EMU_D3DKMT_SIGNALSYNCHRONIZATIONOBJECTFROMCPU> signal_desc);
    NTSTATUS handle_NtGdiDdDDIWaitForSynchronizationObjectFromCpu(
        const syscall_context& c, emulator_object<EMU_D3DKMT_WAITFORSYNCHRONIZATIONOBJECTFROMCPU> wait_desc);
    NTSTATUS handle_NtGdiDdDDIWaitForSynchronizationObjectFromGpu(
        const syscall_context& c, emulator_object<EMU_D3DKMT_WAITFORSYNCHRONIZATIONOBJECTFROMGPU> wait_desc);
    NTSTATUS handle_NtClose(const syscall_context& c, handle object);
}

namespace sogen::test
{
    namespace
    {
        class DxgkSharedSyncTest : public testing::Test
        {
          protected:
            void SetUp() override
            {
                this->emu.setup_process_if_necessary();
                this->source_device = this->emu.process.dxgk.create_device();
                this->target_device = this->emu.process.dxgk.create_device();
                this->storage = this->emu.memory.allocate_memory(0x1000, memory_permission::read_write);
                ASSERT_NE(0u, this->source_device);
                ASSERT_NE(0u, this->target_device);
                ASSERT_NE(0u, this->storage);
            }

            syscall_context context()
            {
                return {.win_emu = this->emu, .emu = this->emu.vcpu(0).cpu, .vcpu = this->emu.vcpu(0), .proc = this->emu.process};
            }

            windows_emulator emu = create_sample_emulator();
            uint64_t storage{};
            uint32_t source_device{};
            uint32_t target_device{};

            NTSTATUS wait_from_gpu(const EMU_D3DKMT_WAITFORSYNCHRONIZATIONOBJECTFROMGPU& wait)
            {
                this->emu.memory.write_memory(this->storage, wait);
                return syscalls::handle_NtGdiDdDDIWaitForSynchronizationObjectFromGpu(this->context(), {this->emu.memory, this->storage});
            }
        };
    }

    TEST_F(DxgkSharedSyncTest, GpuWaitAcceptsScalarFenceValueOnlyForLegacyObjects)
    {
        EMU_D3DKMT_CREATESYNCHRONIZATIONOBJECT2 create{};
        create.hDevice = this->source_device;
        create.Info.Type = 3;
        this->emu.memory.write_memory(this->storage, create);
        ASSERT_EQ(STATUS_SUCCESS,
                  syscalls::handle_NtGdiDdDDICreateSynchronizationObject(this->context(), {this->emu.memory, this->storage}));
        const auto legacy = this->emu.memory.read_memory<EMU_D3DKMT_CREATESYNCHRONIZATIONOBJECT2>(this->storage).hSyncObject;
        ASSERT_NE(0u, legacy);

        auto& dxgk = this->emu.process.dxgk;
        EMU_D3DKMT_WAITFORSYNCHRONIZATIONOBJECTFROMGPU wait{};
        wait.hContext = dxgk.create_context(this->emu.memory, this->source_device, false);
        wait.ObjectCount = 1;
        wait.ObjectHandleArray = this->storage + 0x100;
        this->emu.memory.write_memory(wait.ObjectHandleArray, legacy);
        wait.Value.FenceValue = 7;
        EXPECT_EQ(STATUS_SUCCESS, this->wait_from_gpu(wait));
        wait.ObjectCount = 0;
        EXPECT_EQ(STATUS_INVALID_PARAMETER, this->wait_from_gpu(wait));
        wait.ObjectCount = 1;
        wait.Value.FenceValue = 0;
        EXPECT_EQ(STATUS_SUCCESS, this->wait_from_gpu(wait));

        wait.ObjectCount = 2;
        const auto second = wait.ObjectHandleArray + sizeof(legacy);
        this->emu.memory.write_memory(second, legacy);
        EXPECT_EQ(STATUS_SUCCESS, this->wait_from_gpu(wait));
        this->emu.memory.write_memory(second, uint32_t{0xDEADBEEF});
        EXPECT_EQ(STATUS_INVALID_PARAMETER, this->wait_from_gpu(wait));
        this->emu.memory.write_memory(wait.ObjectHandleArray, uint32_t{0xDEADBEEF});
        wait.ObjectCount = 1;
        wait.Value.MonitoredFenceValueArray = this->storage + 0x200;
        EXPECT_EQ(STATUS_INVALID_PARAMETER, this->wait_from_gpu(wait));
    }

    TEST_F(DxgkSharedSyncTest, GpuWaitValidatesGuestArraysAndQueuesMonitoredFence)
    {
        auto& dxgk = this->emu.process.dxgk;
        uint64_t cpu_address{};
        uint64_t gpu_address{};
        const auto fence = dxgk.create_monitored_fence(this->emu.memory, this->source_device, 0, cpu_address, gpu_address);
        ASSERT_NE(0u, fence);
        EMU_D3DKMT_WAITFORSYNCHRONIZATIONOBJECTFROMGPU wait{};
        wait.hContext = dxgk.create_context(this->emu.memory, this->source_device, false);
        wait.ObjectCount = 2;
        wait.ObjectHandleArray = this->storage + 0x100;
        wait.Value.MonitoredFenceValueArray = this->storage + 0x200;
        this->emu.memory.write_memory(wait.ObjectHandleArray, dxgk_state::legacy_sync_object_handle);
        this->emu.memory.write_memory(wait.ObjectHandleArray + sizeof(fence), fence);
        EXPECT_EQ(STATUS_INVALID_PARAMETER, this->wait_from_gpu(wait));

        wait.ObjectHandleArray = 0;
        EXPECT_EQ(STATUS_INVALID_PARAMETER, this->wait_from_gpu(wait));
        wait.ObjectHandleArray = 7;
        EXPECT_EQ(STATUS_INVALID_PARAMETER, this->wait_from_gpu(wait));
        wait.ObjectHandleArray = this->storage + 0x100;
        this->emu.memory.write_memory(wait.ObjectHandleArray, fence);
        wait.ObjectCount = 1;
        wait.Value.FenceValue = 7;
        EXPECT_EQ(STATUS_INVALID_PARAMETER, this->wait_from_gpu(wait));
        wait.Value.MonitoredFenceValueArray = this->storage + 0x200;
        this->emu.memory.write_memory(wait.Value.MonitoredFenceValueArray, uint64_t{7});
        ASSERT_EQ(STATUS_SUCCESS, this->wait_from_gpu(wait));

        const auto notification = this->emu.process.events.store(event{});
        const std::array contexts{wait.hContext};
        ASSERT_EQ(STATUS_SUCCESS, dxgk.signal_from_gpu(this->emu, contexts, {}, notification, false, false));
        dxgk.advance(this->emu);
        EXPECT_FALSE(this->emu.process.events.get(notification)->is_signaled());
        ASSERT_EQ(STATUS_SUCCESS, dxgk.signal_from_cpu(this->emu, {{.handle = fence, .value = 7}}, false));
        dxgk.advance(this->emu);
        EXPECT_TRUE(this->emu.process.events.get(notification)->is_signaled());
    }

    TEST_F(DxgkSharedSyncTest, NtHandleOpenSharesMonitoredFenceValueThroughSourceAndHandleClose)
    {
        EMU_D3DKMT_CREATESYNCHRONIZATIONOBJECT2 create{};
        create.hDevice = this->source_device;
        create.Info.Type = 5;
        create.Info.Flags = 0x3;
        create.Info.Value.MonitoredFence.InitialFenceValue = 3;
        this->emu.memory.write_memory(this->storage, create);
        ASSERT_EQ(STATUS_SUCCESS,
                  syscalls::handle_NtGdiDdDDICreateSynchronizationObject(this->context(), {this->emu.memory, this->storage}));
        create = this->emu.memory.read_memory<EMU_D3DKMT_CREATESYNCHRONIZATIONOBJECT2>(this->storage);
        ASSERT_NE(0u, create.hSyncObject);
        const auto source_address = create.Info.Value.MonitoredFence.FenceValueCPUVirtualAddress;
        ASSERT_NE(0u, source_address);
        EXPECT_EQ(3u, this->emu.memory.read_memory<uint64_t>(source_address));

        this->emu.memory.write_memory(this->storage + 0x100, create.hSyncObject);
        ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtGdiDdDDIShareObjects(this->context(), 1, this->storage + 0x100, {this->emu.memory, 0},
                                                                          0x20000, {this->emu.memory, this->storage + 0x108}));
        const auto shared = this->emu.memory.read_memory<handle>(this->storage + 0x108);
        ASSERT_NE(0u, shared.bits);

        EMU_D3DKMT_OPENSYNCOBJECTFROMNTHANDLE2 open{};
        open.hDevice = this->target_device;
        open.hNtHandle = shared.bits;
        this->emu.memory.write_memory(this->storage + 0x200, open);
        ASSERT_EQ(STATUS_SUCCESS,
                  syscalls::handle_NtGdiDdDDIOpenSyncObjectFromNtHandle2(this->context(), {this->emu.memory, this->storage + 0x200}));
        open = this->emu.memory.read_memory<EMU_D3DKMT_OPENSYNCOBJECTFROMNTHANDLE2>(this->storage + 0x200);
        ASSERT_NE(0u, open.hSyncObject);
        EXPECT_NE(create.hSyncObject, open.hSyncObject);
        const auto opened_address = open.Value.MonitoredFence.FenceValueCPUVirtualAddress;
        ASSERT_NE(0u, opened_address);
        EXPECT_EQ(3u, this->emu.memory.read_memory<uint64_t>(opened_address));

        this->emu.memory.write_memory(this->storage + 0x400, create.hSyncObject);
        this->emu.memory.write_memory(this->storage + 0x408, uint64_t{17});
        EMU_D3DKMT_SIGNALSYNCHRONIZATIONOBJECTFROMCPU signal{};
        signal.hDevice = this->source_device;
        signal.ObjectCount = 1;
        signal.ObjectHandleArray = this->storage + 0x400;
        signal.FenceValueArray = this->storage + 0x408;
        this->emu.memory.write_memory(this->storage + 0x500, signal);
        ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtGdiDdDDISignalSynchronizationObjectFromCpu(this->context(),
                                                                                                {this->emu.memory, this->storage + 0x500}));
        EXPECT_EQ(17u, this->emu.memory.read_memory<uint64_t>(opened_address));

        const auto notification = this->emu.process.events.store(event{});
        this->emu.memory.write_memory(this->storage + 0x400, open.hSyncObject);
        EMU_D3DKMT_WAITFORSYNCHRONIZATIONOBJECTFROMCPU wait{};
        wait.hDevice = this->target_device;
        wait.ObjectCount = 1;
        wait.ObjectHandleArray = this->storage + 0x400;
        wait.FenceValueArray = this->storage + 0x408;
        wait.hAsyncEvent = notification.bits;
        this->emu.memory.write_memory(this->storage + 0x500, wait);
        ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtGdiDdDDIWaitForSynchronizationObjectFromCpu(
                                      this->context(), {this->emu.memory, this->storage + 0x500}));
        EXPECT_TRUE(this->emu.process.events.get(notification)->is_signaled());
        EMU_D3DKMT_DESTROYSYNCHRONIZATIONOBJECT destroy{create.hSyncObject};
        this->emu.memory.write_memory(this->storage + 0x300, destroy);
        ASSERT_EQ(STATUS_SUCCESS,
                  syscalls::handle_NtGdiDdDDIDestroySynchronizationObject(this->context(), {this->emu.memory, this->storage + 0x300}));
        ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtClose(this->context(), shared));
        EXPECT_EQ(17u, this->emu.memory.read_memory<uint64_t>(opened_address));
        utils::buffer_serializer saved{};
        this->emu.process.dxgk.serialize(saved);
        utils::buffer_deserializer restore{saved};
        this->emu.process.dxgk.deserialize(restore);
        EXPECT_EQ(17u, this->emu.memory.read_memory<uint64_t>(opened_address));
        destroy.hSyncObject = open.hSyncObject;
        this->emu.memory.write_memory(this->storage + 0x300, destroy);
        ASSERT_EQ(STATUS_SUCCESS,
                  syscalls::handle_NtGdiDdDDIDestroySynchronizationObject(this->context(), {this->emu.memory, this->storage + 0x300}));
        EXPECT_FALSE(this->emu.memory.get_region_info(source_address).is_committed);
        EXPECT_FALSE(this->emu.memory.get_region_info(opened_address).is_committed);
    }

    TEST_F(DxgkSharedSyncTest, OpenRejectsUnknownNtHandleAndInvalidDevice)
    {
        EMU_D3DKMT_OPENSYNCOBJECTFROMNTHANDLE2 open{};
        open.hDevice = this->target_device;
        open.hNtHandle = 0x1234;
        this->emu.memory.write_memory(this->storage, open);
        EXPECT_EQ(STATUS_INVALID_HANDLE,
                  syscalls::handle_NtGdiDdDDIOpenSyncObjectFromNtHandle2(this->context(), {this->emu.memory, this->storage}));
        EMU_D3DKMT_CREATESYNCHRONIZATIONOBJECT2 create{};
        create.hDevice = this->source_device;
        create.Info.Type = 5;
        create.Info.Flags = 0x3;
        this->emu.memory.write_memory(this->storage + 0x100, create);
        ASSERT_EQ(STATUS_SUCCESS,
                  syscalls::handle_NtGdiDdDDICreateSynchronizationObject(this->context(), {this->emu.memory, this->storage + 0x100}));
        create = this->emu.memory.read_memory<EMU_D3DKMT_CREATESYNCHRONIZATIONOBJECT2>(this->storage + 0x100);
        ASSERT_NE(0u, create.hSyncObject);
        this->emu.memory.write_memory(this->storage + 0x200, create.hSyncObject);
        ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtGdiDdDDIShareObjects(this->context(), 1, this->storage + 0x200, {this->emu.memory, 0},
                                                                          0x20000, {this->emu.memory, this->storage + 0x208}));
        const auto shared = this->emu.memory.read_memory<handle>(this->storage + 0x208);
        ASSERT_NE(0u, shared.bits);

        open.hDevice = 0xDEADBEEF;
        open.hNtHandle = shared.bits;
        this->emu.memory.write_memory(this->storage, open);
        EXPECT_EQ(STATUS_INVALID_HANDLE,
                  syscalls::handle_NtGdiDdDDIOpenSyncObjectFromNtHandle2(this->context(), {this->emu.memory, this->storage}));
        ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtClose(this->context(), shared));
        EMU_D3DKMT_DESTROYSYNCHRONIZATIONOBJECT destroy{create.hSyncObject};
        this->emu.memory.write_memory(this->storage + 0x300, destroy);
        ASSERT_EQ(STATUS_SUCCESS,
                  syscalls::handle_NtGdiDdDDIDestroySynchronizationObject(this->context(), {this->emu.memory, this->storage + 0x300}));
    }

    TEST_F(DxgkSharedSyncTest, SharingRequiresNtSecurityFlag)
    {
        EMU_D3DKMT_CREATESYNCHRONIZATIONOBJECT2 create{};
        create.hDevice = this->source_device;
        create.Info.Type = 5;
        this->emu.memory.write_memory(this->storage, create);
        ASSERT_EQ(STATUS_SUCCESS,
                  syscalls::handle_NtGdiDdDDICreateSynchronizationObject(this->context(), {this->emu.memory, this->storage}));
        create = this->emu.memory.read_memory<EMU_D3DKMT_CREATESYNCHRONIZATIONOBJECT2>(this->storage);
        ASSERT_NE(0u, create.hSyncObject);

        this->emu.memory.write_memory(this->storage + 0x100, create.hSyncObject);
        EXPECT_NE(STATUS_SUCCESS, syscalls::handle_NtGdiDdDDIShareObjects(this->context(), 1, this->storage + 0x100, {this->emu.memory, 0},
                                                                          0x20000, {this->emu.memory, this->storage + 0x108}));

        EMU_D3DKMT_DESTROYSYNCHRONIZATIONOBJECT destroy{create.hSyncObject};
        this->emu.memory.write_memory(this->storage + 0x200, destroy);
        EXPECT_EQ(STATUS_SUCCESS,
                  syscalls::handle_NtGdiDdDDIDestroySynchronizationObject(this->context(), {this->emu.memory, this->storage + 0x200}));
    }
}

#include "std_include.hpp"

#include <gpu_bridge_protocol.hpp>
#include <vulkan/vulkan_core.h>

namespace sogen::syscalls
{
    NTSTATUS handle_NtClose(const syscall_context& c, handle h);
}

namespace sogen::test
{
    namespace
    {
        constexpr int32_t vk_success = 0;
        constexpr int32_t vk_error_initialization_failed = -3;
        constexpr uint64_t output_offset = 0x100;
        // Past the largest response a test reads at output_offset, VkPhysicalDeviceMemoryProperties.
        constexpr uint64_t input_offset = 0x800;
        // Half a record header past the boundary every record starts on.
        constexpr uint32_t head_off_the_boundary = gpu_bridge::command_ring_alignment / 2;

        // A SogenGpu handle whose command ring a test writes as the shim does. No host Vulkan device is needed: a record for
        // a device the bridge does not know fails at once, as a record whose call failed on the host.
        class GpuBridgeRingTest : public testing::Test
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
                const auto thread =
                    this->emu->process.threads.store(emulator_thread{this->emu->memory, this->emu->process, 0, 0, 0x100000, 0, 8, true});
                this->emu->vcpu(0).active_thread = this->emu->process.threads.get(thread);
                this->storage = this->emu->memory.allocate_memory(0x1000, memory_permission::read_write);
                this->bridge = this->emu->process.devices.store(io_device_container{u"SogenGpu", *this->emu, {}});
            }

            syscall_context context() const
            {
                return {.win_emu = *this->emu, .emu = this->emu->vcpu(0).cpu, .vcpu = this->emu->vcpu(0), .proc = this->emu->process};
            }

            // Under the kernel lock, as the shim's calls are: the bridge gives up the lock around calls into the host driver.
            template <typename Response, typename Request = std::nullptr_t>
            Response call(const uint32_t code, const Request& input = nullptr, const uint32_t output_size = sizeof(Response))
            {
                io_device_context request{this->emu->memory};
                request.source_handle = this->bridge;
                request.io_control_code = code;
                request.io_status_block = emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>>{this->emu->memory, this->storage};
                if constexpr (!std::is_null_pointer_v<Request>)
                {
                    this->emu->memory.write_memory(this->storage + input_offset, &input, sizeof(input));
                    request.input_buffer = this->storage + input_offset;
                    request.input_buffer_length = sizeof(input);
                }
                request.output_buffer = this->storage + output_offset;
                request.output_buffer_length = output_size;
                request.vcpu = &this->emu->vcpu(0);
                EXPECT_EQ(STATUS_SUCCESS, this->emu->synchronize([&] {
                    return this->emu->process.devices.get(this->bridge)->execute_ioctl(*this->emu, request);
                }));
                return this->emu->memory.read_memory<Response>(this->storage + output_offset);
            }

            // The ring's guest address, or 0 where the backend maps no host memory into the guest.
            uint64_t create_ring()
            {
                const auto response = this->call<gpu_bridge::create_command_ring_response>(gpu_bridge::ioctl_create_command_ring);
                return response.vk_result == vk_success ? response.guest_address : 0;
            }

            int32_t drain()
            {
                return this->call<gpu_bridge::result_response>(gpu_bridge::ioctl_drain_command_ring).vk_result;
            }

            gpu_bridge::command_ring_header header() const
            {
                return this->emu->memory.read_memory<gpu_bridge::command_ring_header>(this->ring);
            }

            void publish(const uint32_t head) const
            {
                this->emu->memory.write_memory(this->ring + offsetof(gpu_bridge::command_ring_header, head), &head, sizeof(head));
            }

            // Writes a record at `head` as the shim's ring_append does, and moves `head` past it.
            template <typename Payload>
            void append(uint32_t& head, const gpu_bridge::command command, const Payload& payload) const
            {
                const gpu_bridge::command_ring_record record{
                    .size = sizeof(payload), .command = static_cast<uint32_t>(command), .thread_id = 0, .sequence = 1};
                const auto at = this->ring + gpu_bridge::command_ring_data_offset + head;
                this->emu->memory.write_memory(at, &record, sizeof(record));
                this->emu->memory.write_memory(at + sizeof(record), &payload, sizeof(payload));
                head += gpu_bridge::command_ring_record_bytes(sizeof(payload));
            }

            std::unique_ptr<windows_emulator> emu{};
            uint64_t storage{};
            handle bridge{};
            uint64_t ring{};
        };

        class GpuBridgeMappingTest : public GpuBridgeRingTest
        {
          protected:
            // Whole pages, so mapped into the guest the memory takes exactly this much of its address space.
            static constexpr size_t device_memory_size = 0x10000;

            void SetUp() override
            {
                GpuBridgeRingTest::SetUp();

                const auto instance = this->call<gpu_bridge::create_instance_response>(gpu_bridge::ioctl_create_instance);
                if (instance.vk_result != vk_success)
                {
                    GTEST_SKIP() << "No host Vulkan driver (vkCreateInstance returned " << instance.vk_result << ")";
                }

                const auto physical_devices = this->call<gpu_bridge::enumerate_physical_devices_response>(
                    gpu_bridge::ioctl_enumerate_physical_devices,
                    gpu_bridge::enumerate_physical_devices_request{.instance = instance.instance, .max_count = 1, .reserved = 0},
                    sizeof(gpu_bridge::enumerate_physical_devices_response) + sizeof(gpu_bridge::object_id));
                if (physical_devices.vk_result < vk_success || physical_devices.count == 0)
                {
                    GTEST_SKIP() << "No host Vulkan device";
                }

                const auto physical_device = this->emu->memory.read_memory<gpu_bridge::object_id>(
                    this->storage + output_offset + sizeof(gpu_bridge::enumerate_physical_devices_response));
                gpu_bridge::create_device_request create_device{};
                create_device.physical_device = physical_device;
                const auto created = this->call<gpu_bridge::create_device_response>(gpu_bridge::ioctl_create_device, create_device);
                ASSERT_EQ(vk_success, created.vk_result);
                this->device = created.device;

                const auto properties = this->call<VkPhysicalDeviceMemoryProperties>(
                    gpu_bridge::ioctl_get_physical_device_memory_properties,
                    gpu_bridge::get_physical_device_memory_properties_request{.physical_device = physical_device});
                uint32_t type = 0;
                while (type < properties.memoryTypeCount &&
                       (properties.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) == 0)
                {
                    ++type;
                }
                ASSERT_LT(type, properties.memoryTypeCount) << "Vulkan requires a host-visible memory type";

                const auto allocated = this->call<gpu_bridge::allocate_memory_response>(
                    gpu_bridge::ioctl_allocate_memory, gpu_bridge::allocate_memory_request{.device = this->device,
                                                                                           .size = device_memory_size,
                                                                                           .memory_type_index = type,
                                                                                           .flags = 0,
                                                                                           .device_mask = 0,
                                                                                           .reserved = 0});
                ASSERT_EQ(vk_success, allocated.vk_result);
                this->memory = allocated.memory;
            }

            uint64_t map_memory()
            {
                const auto mapped = this->call<gpu_bridge::map_memory_direct_response>(
                    gpu_bridge::ioctl_map_memory_direct,
                    gpu_bridge::map_memory_direct_request{
                        .device = this->device, .memory = this->memory, .offset = 0, .size = gpu_bridge::whole_size});
                return mapped.vk_result == vk_success ? mapped.guest_address : 0;
            }

            void unmap_memory()
            {
                this->call<gpu_bridge::result_response>(
                    gpu_bridge::ioctl_unmap_memory_direct,
                    gpu_bridge::unmap_memory_direct_request{.device = this->device, .memory = this->memory}, 0);
            }

            gpu_bridge::object_id device{};
            gpu_bridge::object_id memory{};
        };
    }

    // Closing the last SogenGpu handle unmaps its ring from the guest before the ring's host memory is freed: the guest
    // keeps the address, and its writes there reached freed host memory.
    TEST_F(GpuBridgeRingTest, ClosingTheHandleUnmapsTheRing)
    {
        this->ring = this->create_ring();
        if (this->ring == 0)
        {
            GTEST_SKIP() << "No command ring here: the " << this->emu->emu().get_name()
                         << " backend maps no host memory into the guest, or the host has no threads";
        }

        EXPECT_EQ(STATUS_SUCCESS, syscalls::handle_NtClose(this->context(), this->bridge));
        EXPECT_EQ(memory_region_kind::free, this->emu->memory.get_region_info(this->ring).kind);
    }

    // Closing the last SogenGpu handle unmaps the device memory the guest mapped through it, as it unmaps the ring: the guest
    // keeps the address, and its accesses there reached host memory the driver unmapped when the device went.
    TEST_F(GpuBridgeMappingTest, ClosingTheHandleUnmapsDeviceMemoryMappedIntoTheGuest)
    {
        const auto mapped = this->map_memory();
        if (mapped == 0)
        {
            GTEST_SKIP() << "The driver maps the memory where the guest cannot alias it";
        }

        EXPECT_EQ(STATUS_SUCCESS, syscalls::handle_NtClose(this->context(), this->bridge));
        EXPECT_EQ(memory_region_kind::free, this->emu->memory.get_region_info(mapped).kind);
    }

    // A restore unmaps the device memory the guest mapped while its range is still the mapping's: once the snapshot's
    // memory is back, the range can hold the snapshot's own memory, as here, where the memory was mapped after the snapshot.
    TEST_F(GpuBridgeMappingTest, ARestoreKeepsTheSnapshotsMemoryWhereDeviceMemoryWasMappedAfterIt)
    {
        const auto mapped = this->map_memory();
        if (mapped == 0)
        {
            GTEST_SKIP() << "The driver maps the memory where the guest cannot alias it";
        }

        this->unmap_memory();
        if (this->emu->memory.get_region_info(mapped).kind != memory_region_kind::free)
        {
            GTEST_SKIP() << "The memory is guest memory imported into the device, which unmapping leaves allocated";
        }

        ASSERT_TRUE(this->emu->memory.allocate_memory(mapped, device_memory_size, memory_permission::read_write));

        utils::buffer_serializer snapshot{};
        this->emu->prepare_serialization();
        this->emu->serialize(snapshot);

        ASSERT_TRUE(this->emu->memory.release_memory(mapped, 0));
        ASSERT_EQ(mapped, this->map_memory()) << "the memory is mapped where the snapshot has guest memory";

        utils::buffer_deserializer input{snapshot};
        this->emu->deserialize(input);
        EXPECT_EQ(memory_region_kind::private_allocation, this->emu->memory.get_region_info(mapped).kind);
    }

    // A head off the record boundary, which no writer of records publishes, stops the ring and is reported once. The tail
    // stays on the boundary, where every record header fits before the end of the data; moved to that head, it made the
    // next records read from past the end of the ring's host memory.
    TEST_F(GpuBridgeRingTest, AHeadOffTheRecordBoundaryStopsTheRing)
    {
        this->ring = this->create_ring();
        if (this->ring == 0)
        {
            GTEST_SKIP() << "No command ring here: the " << this->emu->emu().get_name()
                         << " backend maps no host memory into the guest, or the host has no threads";
        }

        this->publish(head_off_the_boundary);
        EXPECT_EQ(vk_error_initialization_failed, this->drain());
        EXPECT_EQ(0u, this->header().tail);
        EXPECT_EQ(1u, this->header().failed_records);

        this->drain();
        EXPECT_EQ(0u, this->header().tail);
        EXPECT_EQ(1u, this->header().failed_records) << "a stopped ring runs no record";
    }

    // A failure the app has not been told of stays in the ring across a snapshot, though the ring's header page is host
    // memory, which a snapshot leaves out.
    TEST_F(GpuBridgeRingTest, AFailureNotReportedYetSurvivesASnapshot)
    {
        this->ring = this->create_ring();
        if (this->ring == 0)
        {
            GTEST_SKIP() << "No command ring here: the " << this->emu->emu().get_name()
                         << " backend maps no host memory into the guest, or the host has no threads";
        }

        uint32_t head = 0;
        this->append(head, gpu_bridge::command::reset_command_pool, gpu_bridge::reset_command_pool_request{});
        this->publish(head);
        EXPECT_EQ(vk_error_initialization_failed, this->drain());

        utils::buffer_serializer snapshot{};
        this->emu->prepare_serialization();
        this->emu->serialize(snapshot);
        utils::buffer_deserializer input{snapshot};
        this->emu->deserialize(input);

        const auto restored = this->header();
        EXPECT_EQ(vk_error_initialization_failed, restored.first_error);
        EXPECT_EQ(1u, restored.failed_records);
        EXPECT_EQ(head, restored.tail);
    }

    TEST_F(GpuBridgeRingTest, DisabledGpuBridgeRefusesInstanceCreation)
    {
        const char* previous_raw = std::getenv("SOGEN_DISABLE_GPU");
        const std::optional<std::string> previous = previous_raw ? std::optional<std::string>{previous_raw} : std::nullopt;
        const auto restore = utils::finally([&] {
#ifdef _WIN32
            _putenv_s("SOGEN_DISABLE_GPU", previous ? previous->c_str() : "");
#else
            if (previous)
            {
                setenv("SOGEN_DISABLE_GPU", previous->c_str(), 1);
            }
            else
            {
                unsetenv("SOGEN_DISABLE_GPU");
            }
#endif
        });

#ifdef _WIN32
        ASSERT_EQ(0, _putenv_s("SOGEN_DISABLE_GPU", "1"));
#else
        ASSERT_EQ(0, setenv("SOGEN_DISABLE_GPU", "1", 1));
#endif

        const auto response = this->call<gpu_bridge::create_instance_response>(gpu_bridge::ioctl_create_instance);
        EXPECT_EQ(vk_error_initialization_failed, response.vk_result);
        EXPECT_EQ(gpu_bridge::null_object, response.instance);
    }
}

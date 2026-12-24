#pragma once

#include "handles.hpp"
#include <platform/status.hpp>
#include <platform/gdi.hpp>
#include "resource_table.hpp"

#include <array>
#include <list>
#include <map>
#include <optional>
#include <span>
#include <variant>
#include <vector>

namespace sogen
{
    class windows_emulator;
    struct process_context;
    struct event;

    struct dxgk_shared_resource
    {
        struct allocation_data
        {
            uint32_t handle{};
            std::vector<uint8_t> private_data{};

            void serialize(utils::buffer_serializer& buffer) const
            {
                buffer.write(this->handle);
                buffer.write_vector(this->private_data);
            }

            void deserialize(utils::buffer_deserializer& buffer)
            {
                buffer.read(this->handle);
                buffer.read_vector(this->private_data);
            }
        };

        uint32_t handle{};
        bool nt_security_sharing{};
        std::vector<uint8_t> runtime_private_data{};
        std::vector<uint8_t> resource_private_data{};
        std::vector<allocation_data> allocations{};

        void serialize(utils::buffer_serializer& buffer) const
        {
            buffer.write(this->handle);
            buffer.write(this->nt_security_sharing);
            buffer.write_vector(this->runtime_private_data);
            buffer.write_vector(this->resource_private_data);
            buffer.write_vector(this->allocations);
        }

        void deserialize(utils::buffer_deserializer& buffer)
        {
            buffer.read(this->handle);
            buffer.read(this->nt_security_sharing);
            buffer.read_vector(this->runtime_private_data);
            buffer.read_vector(this->resource_private_data);
            buffer.read_vector(this->allocations);
        }
    };

    class dxgk_state
    {
      public:
        static constexpr uint32_t warp_adapter_handle = 0x400001C0;
        static constexpr uint32_t discrete_adapter_handle = 0x40000000;
        static constexpr uint32_t shared_primary_handle = 0x7000;
        static constexpr uint32_t legacy_sync_object_handle = 0x40000380;
        static constexpr LUID warp_adapter_luid = {.LowPart = 0x1000, .HighPart = 0};
        static constexpr LUID discrete_adapter_luid = {.LowPart = 0x1001, .HighPart = 0};
        static constexpr std::array adapters{
            EMU_D3DKMT_ADAPTERINFO{.hAdapter = discrete_adapter_handle,
                                   .AdapterLuid = discrete_adapter_luid,
                                   .NumOfSources = 4,
                                   .bPrecisePresentRegionsPreferred = FALSE},
            EMU_D3DKMT_ADAPTERINFO{.hAdapter = warp_adapter_handle,
                                   .AdapterLuid = warp_adapter_luid,
                                   .NumOfSources = 1,
                                   .bPrecisePresentRegionsPreferred = FALSE},
        };

        static constexpr bool is_warp_adapter_luid(const LUID& luid) noexcept
        {
            return luid.LowPart == warp_adapter_luid.LowPart && luid.HighPart == warp_adapter_luid.HighPart;
        }

        static constexpr bool is_discrete_adapter_luid(const LUID& luid) noexcept
        {
            return luid.LowPart == discrete_adapter_luid.LowPart && luid.HighPart == discrete_adapter_luid.HighPart;
        }

        static constexpr bool has_adapter(uint32_t handle) noexcept
        {
            for (const auto& adapter : adapters)
            {
                if (adapter.hAdapter == handle)
                {
                    return true;
                }
            }

            return false;
        }

        static constexpr uint32_t allocation_list_entry_size = 8;
        static constexpr uint32_t patch_location_list_entry_size = 24;
        static constexpr uint64_t dedicated_video_memory_size = 4ull * 1024 * 1024 * 1024;
        static constexpr uint64_t shared_system_memory_size = 8ull * 1024 * 1024 * 1024;
        static constexpr uint32_t open_resource_resource_private_size = 0x18;
        static constexpr uint32_t open_resource_allocation_private_size = 0x18;
        static constexpr uint32_t open_resource_descriptor_size = 0x80;
        static constexpr uint32_t open_resource_total_private_size = open_resource_allocation_private_size + open_resource_descriptor_size;

        struct surface_layout
        {
            uint32_t width{};
            uint32_t height{};
            uint32_t pitch{};
        };

        struct dxgk_allocation
        {
            uint32_t device{};
            uint32_t resource_handle{};
            uint64_t backing_memory{};
            uint64_t backing_size{};
            surface_layout surface{};

            uint32_t shared_source_handle{};

            void serialize(utils::buffer_serializer& buffer) const
            {
                buffer.write(this->device);
                buffer.write(this->resource_handle);
                buffer.write(this->backing_memory);
                buffer.write(this->backing_size);
                buffer.write(this->surface.width);
                buffer.write(this->surface.height);
                buffer.write(this->surface.pitch);
                buffer.write(this->shared_source_handle);
            }

            void deserialize(utils::buffer_deserializer& buffer)
            {
                buffer.read(this->device);
                buffer.read(this->resource_handle);
                buffer.read(this->backing_memory);
                buffer.read(this->backing_size);
                buffer.read(this->surface.width);
                buffer.read(this->surface.height);
                buffer.read(this->surface.pitch);
                buffer.read(this->shared_source_handle);
            }

            void release_backing(memory_manager& memory) const;
        };

        struct dxgk_buffer
        {
            uint64_t address{};
            uint32_t size{};

            void serialize(utils::buffer_serializer& buffer) const
            {
                buffer.write(this->address);
                buffer.write(this->size);
            }

            void deserialize(utils::buffer_deserializer& buffer)
            {
                buffer.read(this->address);
                buffer.read(this->size);
            }
        };

        struct fence_point
        {
            uint32_t handle{};
            uint64_t value{};

            void serialize(utils::buffer_serializer& buffer) const
            {
                buffer.write(this->handle);
                buffer.write(this->value);
            }

            void deserialize(utils::buffer_deserializer& buffer)
            {
                buffer.read(this->handle);
                buffer.read(this->value);
            }
        };

        struct present_request
        {
            uint64_t window_handle{};
            uint32_t source_handle{};
            uint32_t destination_handle{};

            std::optional<bool> vsync{};
            uint32_t flags{};

            int32_t source_left{};
            int32_t source_top{};
            int32_t source_right{};
            int32_t source_bottom{};
            int32_t destination_left{};
            int32_t destination_top{};
            int32_t destination_right{};
            int32_t destination_bottom{};
            uint64_t composition_binding_id{};
            uint64_t flip_fence_value{};
            std::vector<RECT> source_rects{};

            void serialize(utils::buffer_serializer& buffer) const
            {
                buffer.write(this->window_handle);
                buffer.write(this->source_handle);
                buffer.write(this->destination_handle);
                buffer.write_optional(this->vsync);
                buffer.write(this->flags);
                buffer.write(this->source_left);
                buffer.write(this->source_top);
                buffer.write(this->source_right);
                buffer.write(this->source_bottom);
                buffer.write(this->destination_left);
                buffer.write(this->destination_top);
                buffer.write(this->destination_right);
                buffer.write(this->destination_bottom);
                buffer.write(this->composition_binding_id);
                buffer.write(this->flip_fence_value);
                buffer.write_vector(this->source_rects);
            }

            void deserialize(utils::buffer_deserializer& buffer)
            {
                buffer.read(this->window_handle);
                buffer.read(this->source_handle);
                buffer.read(this->destination_handle);
                buffer.read_optional(this->vsync);
                buffer.read(this->flags);
                buffer.read(this->source_left);
                buffer.read(this->source_top);
                buffer.read(this->source_right);
                buffer.read(this->source_bottom);
                buffer.read(this->destination_left);
                buffer.read(this->destination_top);
                buffer.read(this->destination_right);
                buffer.read(this->destination_bottom);
                buffer.read(this->composition_binding_id);
                buffer.read(this->flip_fence_value);
                buffer.read_vector(this->source_rects);
            }
        };

        struct submission_events
        {
            handle start{};
            handle completion{};
        };

        struct submission_buffers
        {
            dxgk_buffer command_buffer{};
            dxgk_buffer allocation_list{};
            dxgk_buffer patch_location_list{};
        };

        struct paging_queue
        {
            uint32_t handle{};
            uint32_t fence{};
            uint64_t fence_address{};
        };

        bool properties_set{};

        uint32_t create_device();
        bool has_device(uint32_t handle) const;
        bool destroy_device(windows_emulator& win_emu, uint32_t handle);

        uint32_t create_context(memory_manager& memory, uint32_t device, bool legacy);
        bool has_context(uint32_t handle) const;
        bool destroy_context(windows_emulator& win_emu, uint32_t context_handle, handle& completion);

        uint32_t create_resource();
        bool has_resource(uint32_t resource, std::optional<uint32_t> device = {}) const;
        void record_resource_private_data(uint32_t resource, std::vector<uint8_t> runtime, std::vector<uint8_t> driver,
                                          bool nt_security_sharing);
        void record_allocation_private_data(uint32_t allocation, std::vector<uint8_t> driver);
        const dxgk_shared_resource* get_resource_private_data(uint32_t resource) const;

        const submission_buffers* get_submission_buffers(uint32_t context_handle) const;
        const submission_buffers& reserve_submission_buffers(memory_manager& memory, uint32_t context_handle, uint32_t command_size,
                                                             uint32_t allocation_count, uint32_t patch_count);
        uint32_t queued_submission_count(uint32_t context_handle) const;
        static bool valid_submission_events(process_context& proc, const submission_events& events);

        NTSTATUS submit(process_context& proc, std::span<const uint32_t> context_handles, const std::optional<submission_events>& events);
        NTSTATUS present(windows_emulator& win_emu, uint32_t context_handle, present_request request, handle composition_surface = {});

        NTSTATUS signal_from_gpu(windows_emulator& win_emu, std::span<const uint32_t> context_handles, std::vector<fence_point> points,
                                 handle notification, bool at_submission, bool allow_rewind);
        NTSTATUS signal_from_cpu(windows_emulator& win_emu, const std::vector<fence_point>& points, bool allow_rewind);
        NTSTATUS wait_from_gpu(uint32_t context_handle, std::vector<fence_point> points);
        NTSTATUS wait_from_cpu(windows_emulator& win_emu, uint32_t device, std::vector<fence_point> points, bool wait_any,
                               handle notification, handle& internal_event);

        void advance(windows_emulator& win_emu);
        void notify_event_signal(process_context& proc, event& entry);

        paging_queue create_paging_queue(memory_manager& memory, uint32_t device);
        bool destroy_paging_queue(windows_emulator& win_emu, uint32_t handle);

        NTSTATUS can_make_resident(uint32_t queue, std::span<const uint32_t> handles) const;
        bool can_share(uint32_t handle) const;

        uint32_t create_monitored_fence(memory_manager& memory, uint32_t device, uint64_t initial_value, uint64_t& cpu_address,
                                        uint64_t& gpu_address, bool nt_security_sharing = false);
        bool destroy_monitored_fence(windows_emulator& win_emu, uint32_t fence_handle);
        bool is_monitored_fence(uint32_t handle) const;
        bool retain_monitored_fence(uint32_t handle);
        void release_monitored_fence(memory_manager& memory, uint32_t handle);
        uint32_t open_shared_monitored_fence(uint32_t source_handle, uint32_t device, uint64_t& cpu_address, uint64_t& gpu_address);

        uint32_t create_allocation(memory_manager& memory, uint32_t device, uint32_t resource_handle, uint64_t backing_size,
                                   surface_layout surface);
        const dxgk_allocation* get_allocation(uint32_t handle) const;
        bool retain_allocation(uint32_t handle);
        void release_allocation(memory_manager& memory, uint32_t handle);
        uint32_t open_shared_allocation(uint32_t source_handle, uint32_t device, uint32_t resource);
        bool destroy_allocation(memory_manager& memory, uint32_t handle);
        size_t destroy_resource_allocations(memory_manager& memory, uint32_t resource_handle);

        void serialize(utils::buffer_serializer& buffer) const;
        void deserialize(utils::buffer_deserializer& buffer);

      private:
        struct monitored_fence
        {
            uint32_t device{};
            dxgk_buffer value{};
            uint64_t gpu_address{};
            uint32_t shared_source_handle{};
            bool nt_security_sharing{};

            void release_backing(memory_manager& memory) const;

            void serialize(utils::buffer_serializer& buffer) const
            {
                buffer.write(this->value);
                buffer.write(this->gpu_address);
                buffer.write(this->device);
                buffer.write(this->shared_source_handle);
                buffer.write(this->nt_security_sharing);
            }

            void deserialize(utils::buffer_deserializer& buffer)
            {
                buffer.read(this->value);
                buffer.read(this->gpu_address);
                buffer.read(this->device);
                buffer.read(this->shared_source_handle);
                buffer.read(this->nt_security_sharing);
            }
        };

        struct warp_submission
        {
            enum class phase : uint8_t
            {
                queued,
                waiting,
                completed,
            };

            object_reference start{};
            object_reference completion{};
            phase state{};

            void serialize(utils::buffer_serializer& buffer) const
            {
                buffer.write(this->start);
                buffer.write(this->completion);
                buffer.write(this->state);
            }

            void deserialize(utils::buffer_deserializer& buffer)
            {
                buffer.read(this->start);
                buffer.read(this->completion);
                buffer.read(this->state);
            }
        };

        struct pending_present
        {
            present_request request;
            object_reference present_limit_semaphore{};
            fence_point flip_fence{};

            void serialize(utils::buffer_serializer& buffer) const;
            void deserialize(utils::buffer_deserializer& buffer);
        };

        struct fence_wait
        {
            uint32_t device{};
            object_reference notification{};
            std::vector<fence_point> fences{};
            bool wait_any{};

            void serialize(utils::buffer_serializer& buffer) const
            {
                buffer.write(this->device);
                buffer.write(this->notification);
                buffer.write_vector(this->fences);
                buffer.write(this->wait_any);
            }

            void deserialize(utils::buffer_deserializer& buffer)
            {
                buffer.read(this->device);
                buffer.read(this->notification);
                buffer.read_vector(this->fences);
                buffer.read(this->wait_any);
            }
        };

        struct queued_operation
        {
            std::variant<warp_submission, pending_present, uint64_t, fence_wait> value{warp_submission{}};

            void serialize(utils::buffer_serializer& buffer) const;
            void deserialize(utils::buffer_deserializer& buffer);
        };

        struct context
        {
            uint32_t device{};
            std::list<queued_operation> queue{};
            submission_buffers buffers{};
            object_reference close_notification{};

            void serialize(utils::buffer_serializer& buffer) const
            {
                buffer.write(this->device);
                buffer.write_list(this->queue);
                buffer.write(this->close_notification);
                buffer.write(this->buffers.command_buffer);
                buffer.write(this->buffers.allocation_list);
                buffer.write(this->buffers.patch_location_list);
            }

            void deserialize(utils::buffer_deserializer& buffer)
            {
                buffer.read(this->device);
                buffer.read_list(this->queue);
                buffer.read(this->close_notification);
                buffer.read(this->buffers.command_buffer);
                buffer.read(this->buffers.allocation_list);
                buffer.read(this->buffers.patch_location_list);
            }
        };

        struct gpu_signal
        {
            std::vector<fence_point> fences{};
            object_reference notification{};
            uint32_t remaining_contexts{};
            bool at_submission{};
            bool allow_rewind{};

            void serialize(utils::buffer_serializer& buffer) const
            {
                buffer.write_vector(this->fences);
                buffer.write(this->notification);
                buffer.write(this->remaining_contexts);
                buffer.write(this->at_submission);
                buffer.write(this->allow_rewind);
            }

            void deserialize(utils::buffer_deserializer& buffer)
            {
                buffer.read_vector(this->fences);
                buffer.read(this->notification);
                buffer.read(this->remaining_contexts);
                buffer.read(this->at_submission);
                buffer.read(this->allow_rewind);
            }
        };

        struct device_state
        {
            std::vector<uint32_t> paging_fences{};

            void serialize(utils::buffer_serializer& buffer) const
            {
                buffer.write_vector(this->paging_fences);
            }

            void deserialize(utils::buffer_deserializer& buffer)
            {
                buffer.read_vector(this->paging_fences);
            }
        };

        uint32_t next_resource_handle{0x8000};
        uint32_t next_allocation_handle{0x9000};
        uint32_t next_monitored_fence_handle{0x400003C0};
        uint64_t next_monitored_fence_gpu_address{0x100000000};
        uint32_t next_context_handle{0x41000000};
        uint32_t next_device_handle{0x42000000};
        uint32_t next_paging_queue_handle{0x43000000};

        std::map<uint32_t, device_state> devices{};
        std::map<uint32_t, uint32_t> paging_queues{};
        resource_table<dxgk_allocation> allocations{};
        std::map<uint32_t, dxgk_shared_resource> resources_{};
        resource_table<monitored_fence> monitored_fences{};
        std::map<uint32_t, context> contexts{};
        std::map<uint64_t, gpu_signal> gpu_signals{};
        std::vector<fence_wait> fence_waits{};
        std::vector<uint32_t> present_staging_pixels{};

        uint64_t next_signal_id{1};

        uint64_t fence_address(uint32_t fence_handle, bool retained) const;
        bool valid_fence_points(const std::vector<fence_point>& points) const;
        void retain_fences(const std::vector<fence_point>& points);
        void release_fences(memory_manager& memory, const std::vector<fence_point>& points);
        bool wait_satisfied(const memory_manager& memory, const fence_wait& wait, bool retained) const;
        void complete_fence_waits(windows_emulator& win_emu, uint32_t closed_fence = 0);
        void complete_fence_wait(windows_emulator& win_emu, fence_wait& wait);
        void signal_fences(windows_emulator& win_emu, std::span<const fence_point> points, bool allow_rewind, bool retained);

        void release_signal(windows_emulator& win_emu, gpu_signal& signal);
        void finish_signal(windows_emulator& win_emu, gpu_signal& signal);
        void reach_signal(windows_emulator& win_emu, uint64_t signal_id);

        static void complete_present(windows_emulator& win_emu, object_reference semaphore, fence_point fence);
        void retire_present(windows_emulator& win_emu, pending_present& present);
        NTSTATUS execute_present(windows_emulator& win_emu, pending_present& present, const dxgk_allocation* allocation,
                                 const std::optional<RECT>& source);

        bool advance_context(windows_emulator& win_emu, context& context);
        void discard_context(windows_emulator& win_emu, context& context);
        static void finish_context(windows_emulator& win_emu, context& context);

        static void reserve_buffer(memory_manager& memory, dxgk_buffer& buffer, uint32_t size);
    };
}

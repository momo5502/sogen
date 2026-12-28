#include "../std_include.hpp"
#include "../dxgk_state.hpp"
#include "../emulator_utils.hpp"
#include "../syscall_utils.hpp"

namespace sogen
{

    namespace syscalls
    {
        NTSTATUS handle_NtDCompositionCreateChannel(const syscall_context& c, const emulator_pointer channel,
                                                    const emulator_object<uint32_t> buffer_size, const emulator_pointer buffer_address)
        {
            if (!channel || !buffer_size || !buffer_address)
            {
                return STATUS_INVALID_PARAMETER;
            }

            const auto requested_size = buffer_size.try_read();
            if (!requested_size)
            {
                return STATUS_ACCESS_VIOLATION;
            }

            const auto aligned_size = page_align_up(*requested_size);
            if (aligned_size == 0 || aligned_size > std::numeric_limits<uint32_t>::max())
            {
                return STATUS_INVALID_PARAMETER;
            }

            const auto id = c.proc.next_dcomposition_channel_id;
            if (id == 0)
            {
                return STATUS_NO_MEMORY;
            }

            auto& buffers = c.proc.dcomposition_channel_buffers;
            const auto entry = buffers.try_emplace(id).first;
            const auto highest_address = c.proc.is_wow64_process ? 0x7FFFFFFFULL : MAX_ALLOCATION_END_EXCL - 1;
            const auto size = static_cast<uint32_t>(aligned_size);
            auto& memory = c.win_emu.memory;
            const auto address = memory.allocate_memory(size, memory_permission::read_write, false, 0,
                                                        memory_region_kind::pagefile_section_view, highest_address);
            if (!address)
            {
                buffers.erase(entry);
                return STATUS_NO_MEMORY;
            }

            const auto address_written = c.proc.is_wow64_process
                                             ? emulator_object<uint32_t>{c.emu, buffer_address}.try_write(static_cast<uint32_t>(address))
                                             : emulator_object<uint64_t>{c.emu, buffer_address}.try_write(address);
            if (!address_written || !buffer_size.try_write(size) || !emulator_object<uint32_t>{c.emu, channel}.try_write(id))
            {
                memory.release_memory(address, 0);
                buffers.erase(entry);
                return STATUS_ACCESS_VIOLATION;
            }

            entry->second = address;
            ++c.proc.next_dcomposition_channel_id;
            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtDCompositionDestroyChannel(const syscall_context& c, const uint32_t channel_id)
        {
            auto& buffers = c.proc.dcomposition_channel_buffers;
            const auto entry = buffers.find(channel_id);
            if (entry == buffers.end())
            {
                return STATUS_ACCESS_DENIED;
            }

            c.win_emu.memory.release_memory(entry->second, 0);
            buffers.erase(entry);
            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtDCompositionSetChannelConnectionId(const syscall_context& c, const uint32_t channel_id)
        {
            return c.proc.dcomposition_channel_buffers.contains(channel_id) ? STATUS_SUCCESS : STATUS_ACCESS_DENIED;
        }

        NTSTATUS handle_NtDCompositionCommitChannel(const syscall_context& c, const uint32_t channel_id,
                                                    const emulator_object<ULONG> processed_commands,
                                                    const emulator_object<BOOLEAN> commands_pending)
        {
            if (!c.proc.dcomposition_channel_buffers.contains(channel_id))
            {
                return STATUS_ACCESS_DENIED;
            }

            return processed_commands.try_write(0) && commands_pending.try_write(FALSE) ? STATUS_SUCCESS : STATUS_ACCESS_VIOLATION;
        }

        NTSTATUS handle_NtDCompositionGetBatchId(const syscall_context& c, const uint32_t channel_id, ULONG,
                                                 const emulator_object<ULONG> batch_id)
        {
            if (!c.proc.dcomposition_channel_buffers.contains(channel_id))
            {
                return STATUS_ACCESS_DENIED;
            }

            return batch_id.try_write(1) ? STATUS_SUCCESS : STATUS_ACCESS_VIOLATION;
        }

        NTSTATUS handle_NtDCompositionBoostCompositorClock()
        {
            return STATUS_SUCCESS;
        }

        BOOL handle_NtUserCreateDCompositionHwndTarget(const syscall_context& c)
        {
            constexpr uint32_t error_not_supported = 50;
            set_guest_last_error(c, error_not_supported);
            return FALSE;
        }

        NTSTATUS handle_NtBindCompositionSurface(const syscall_context& c, const handle surface_handle, const uint32_t flags,
                                                 const uint32_t /*window_mode*/, const uint8_t /*bind_flags*/,
                                                 const emulator_pointer binding_info, const emulator_object<uint64_t> binding_id)
        {
            struct flip_binding_desc
            {
                uint32_t buffer_type{};
                std::array<std::byte, 0xA0> properties{};
                uint32_t buffer_count{};

                struct buffer_desc
                {
                    handle shared_resource{};
                    std::array<std::byte, 0x18> properties{};
                };

                std::array<buffer_desc, 31> buffers{};
                uint64_t window{};
                handle present_limit_semaphore{};
                handle flip_fence{};
                std::array<std::byte, 0x80> trailing_properties{};
            };

            static_assert(sizeof(flip_binding_desc) == 0x520);
            static_assert(offsetof(flip_binding_desc, buffer_count) == 0xA4);
            static_assert(offsetof(flip_binding_desc, buffers) == 0xA8);
            static_assert(offsetof(flip_binding_desc, window) == 0x488);
            static_assert(offsetof(flip_binding_desc, present_limit_semaphore) == 0x490);
            // CFlipExBuffer::Initialize, dxgkrnl 10.0.26100.10248, imports SharedSyncObjectType here.
            static_assert(offsetof(flip_binding_desc, flip_fence) == 0x498);

            auto* surface = c.proc.composition_surfaces.get(surface_handle);
            if (!surface)
            {
                return STATUS_INVALID_HANDLE;
            }

            const auto desc = emulator_object<flip_binding_desc>{c.emu, binding_info}.try_read();
            if (!desc)
            {
                return STATUS_ACCESS_VIOLATION;
            }

            constexpr uint32_t flip_buffer_type = 2;
            if (desc->buffer_type != flip_buffer_type || flags != 1)
            {
                return STATUS_NOT_SUPPORTED;
            }

            if (desc->buffer_count > desc->buffers.size())
            {
                return STATUS_INVALID_PARAMETER;
            }

            if (desc->window != 0 && !c.proc.windows.get(desc->window))
            {
                return STATUS_INVALID_HANDLE;
            }

            if (desc->present_limit_semaphore.bits != 0 && !c.proc.semaphores.get(desc->present_limit_semaphore))
            {
                return STATUS_INVALID_HANDLE;
            }

            for (uint32_t i = 0; i < desc->buffer_count; ++i)
            {
                if (!c.proc.dxgk_shared_objects.get(desc->buffers[i].shared_resource))
                {
                    return STATUS_INVALID_HANDLE;
                }
            }

            uint32_t flip_fence{};
            if (desc->flip_fence.bits != 0)
            {
                const auto* shared = c.proc.dxgk_shared_objects.get(desc->flip_fence);
                if (!shared || shared->monitored_fence == 0 || !c.proc.dxgk.retain_monitored_fence(shared->monitored_fence))
                {
                    return STATUS_INVALID_HANDLE;
                }
                flip_fence = shared->monitored_fence;
            }

            const auto id = surface->next_binding_id;
            if (!binding_id.try_write(id))
            {
                c.proc.dxgk.release_monitored_fence(c.win_emu.memory, flip_fence);
                return STATUS_ACCESS_VIOLATION;
            }

            auto present_limit_semaphore = c.proc.retain_object(desc->present_limit_semaphore).value_or(object_reference{});
            c.proc.dxgk.release_monitored_fence(c.win_emu.memory, surface->binding.flip_fence);
            c.proc.release_object(surface->binding.present_limit_semaphore);
            surface->binding = {
                .id = id, .window = desc->window, .present_limit_semaphore = present_limit_semaphore, .flip_fence = flip_fence};
            ++surface->next_binding_id;
            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtCreateCompositionSurfaceHandle(const syscall_context& c,
                                                         const emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes,
                                                         const ACCESS_MASK /*desired_access*/, const emulator_object<handle> surface_handle)
        {
            if (object_attributes && !object_attributes.try_read())
            {
                return STATUS_ACCESS_VIOLATION;
            }

            const auto handle = c.proc.composition_surfaces.store(composition_surface{});
            if (!surface_handle.try_write(handle))
            {
                c.proc.composition_surfaces.erase(handle);
                return STATUS_ACCESS_VIOLATION;
            }

            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtUnBindCompositionSurface(const syscall_context& c, const handle surface_handle, const uint32_t /*flags*/)
        {
            auto* surface = c.proc.composition_surfaces.get(surface_handle);
            if (!surface)
            {
                return STATUS_INVALID_HANDLE;
            }

            c.proc.dxgk.release_monitored_fence(c.win_emu.memory, surface->binding.flip_fence);
            c.proc.release_object(surface->binding.present_limit_semaphore);
            surface->binding = {};
            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtNotifyPresentToCompositionSurface(const syscall_context& c, const handle surface_handle,
                                                            const emulator_pointer /*present_history_token*/)
        {
            return c.proc.composition_surfaces.get(surface_handle) ? STATUS_SUCCESS : STATUS_INVALID_HANDLE;
        }

        NTSTATUS handle_NtDCompositionGetFrameStatistics(const syscall_context&, const emulator_pointer statistics, const emulator_pointer)
        {
            if (!statistics)
            {
                return STATUS_INVALID_PARAMETER;
            }

            // Direct presentation does not register a process or session DWM connection for the guest.
            return STATUS_ACCESS_DENIED;
        }

        NTSTATUS handle_NtQueryCompositionSurfaceStatistics(const syscall_context& c, const handle surface_handle,
                                                            const emulator_pointer statistics)
        {
            if (statistics == 0)
            {
                return STATUS_INVALID_PARAMETER;
            }

            constexpr std::array<std::byte, 0x50> empty_statistics{};
            if (!c.emu.try_write_memory(statistics, empty_statistics.data(), empty_statistics.size()))
            {
                return STATUS_ACCESS_VIOLATION;
            }
            return c.proc.composition_surfaces.get(surface_handle) ? STATUS_SUCCESS : STATUS_INVALID_HANDLE;
        }
    }
}

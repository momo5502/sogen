#include "../std_include.hpp"
#include "../dxgk_state.hpp"
#include "../emulator_utils.hpp"
#include "../syscall_utils.hpp"

namespace sogen
{

    namespace syscalls
    {
        NTSTATUS handle_NtDCompositionCreateChannel(const syscall_context&, const emulator_pointer channel,
                                                    const emulator_object<uint32_t> size, const emulator_pointer buffer)
        {
            if (!channel || !size || !buffer)
            {
                return STATUS_INVALID_PARAMETER;
            }

            if (!size.try_read())
            {
                return STATUS_ACCESS_VIOLATION;
            }

            // Win32k checks the input size before looking up the process or session connection.
            // Sogen presents directly, so no guest DWM has registered a DirectComposition connection.
            return STATUS_ACCESS_DENIED;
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

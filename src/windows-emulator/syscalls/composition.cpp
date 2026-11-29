#include "../std_include.hpp"
#include "../emulator_utils.hpp"
#include "../syscall_utils.hpp"

namespace sogen
{

    void composition_surface::replace_binding(process_context& proc, composition_binding replacement)
    {
        proc.release_object(this->binding.present_limit_semaphore);
        this->binding = std::move(replacement);
    }

    namespace syscalls
    {
        namespace
        {
            constexpr uint64_t flip_binding_version = 2;

            struct flip_binding_desc
            {
                uint64_t composition_token{};
                std::array<std::byte, 0x94> properties{};
                uint32_t buffer_count{};

                struct buffer_desc
                {
                    handle shared_resource{};
                    std::array<std::byte, 0x18> properties{};
                };

                std::array<buffer_desc, 31> buffers{};
                uint64_t window{};
                handle present_limit_semaphore{};
            };

            static_assert(offsetof(flip_binding_desc, buffer_count) == 0x9C);
            static_assert(offsetof(flip_binding_desc, window) == 0x480);
            static_assert(offsetof(flip_binding_desc, present_limit_semaphore) == 0x488);
        }

        NTSTATUS handle_NtBindCompositionSurface(const syscall_context& c, const handle surface_handle, const uint32_t flags,
                                                 const uint32_t /*window_mode*/, const uint8_t /*bind_flags*/,
                                                 const emulator_pointer binding_version, const emulator_pointer binding_desc)
        {
            auto* surface = c.proc.composition_surfaces.get(surface_handle);
            if (!surface)
            {
                return STATUS_INVALID_HANDLE;
            }

            const auto version = emulator_object<uint64_t>{c.emu, binding_version}.try_read();
            const auto desc = emulator_object<flip_binding_desc>{c.emu, binding_desc}.try_read();
            if (!version || !desc)
            {
                return STATUS_ACCESS_VIOLATION;
            }

            if (*version != flip_binding_version || flags != 1)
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

            std::vector<uint32_t> objects;
            for (uint32_t i = 0; i < desc->buffer_count; ++i)
            {
                const auto* shared = c.proc.dxgk_shared_objects.get(desc->buffers[i].shared_resource);
                if (!shared)
                {
                    return STATUS_INVALID_HANDLE;
                }
                objects.insert(objects.end(), shared->objects.begin(), shared->objects.end());
            }

            const emulator_object<uint64_t> composition_token{c.emu, binding_desc + offsetof(flip_binding_desc, composition_token)};
            if (!composition_token.try_write(0))
            {
                return STATUS_ACCESS_VIOLATION;
            }

            surface->replace_binding(
                c.proc, {.window = desc->window,
                         .present_limit_semaphore = c.proc.retain_object(desc->present_limit_semaphore).value_or(object_reference{}),
                         .objects = std::move(objects)});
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

            surface->replace_binding(c.proc, {});
            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtNotifyPresentToCompositionSurface(const syscall_context& c, const handle surface_handle,
                                                            const emulator_pointer /*present_history_token*/)
        {
            return c.proc.composition_surfaces.get(surface_handle) ? STATUS_SUCCESS : STATUS_INVALID_HANDLE;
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

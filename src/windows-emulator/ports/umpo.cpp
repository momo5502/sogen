#include "../std_include.hpp"
#include "umpo.hpp"
#include "../registry/registry_utils.hpp"
#include "../windows_emulator.hpp"
#include <binary_writer.hpp>

namespace sogen
{
    namespace
    {
        struct game_profile
        {
            uint32_t revision{};
            uint32_t flags{};
        };

        uint32_t query_dword(registry_manager& registry, const registry_key& key, const std::string_view name)
        {
            const auto value = registry.get_value(key, name);
            return value ? value->as_dword().value_or(0) : 0;
        }

        std::filesystem::path game_config_store_path(registry_manager& registry)
        {
            return std::filesystem::path{u"\\Registry\\User"} / registry_utils::get_user_sid_string(registry) / u"System" /
                   u"GameConfigStore";
        }

        uint32_t query_honor_fse_windows_compatible(registry_manager& registry)
        {
            const auto key = registry.get_key(game_config_store_path(registry));
            const auto value = key ? query_dword(registry, *key, "GameDVR_DXGIHonorFSEWindowsCompatible") : 0;
            return value <= 1 ? value : 0;
        }

        std::optional<game_profile> find_game_profile(registry_manager& registry, const windows_path& executable)
        {
            const auto children_path = game_config_store_path(registry) / u"Children";
            const auto children = registry.get_key(children_path);
            if (!children)
            {
                return std::nullopt;
            }

            for (size_t index = 0; const auto name = registry.get_sub_key_name(*children, index); ++index)
            {
                const auto child = registry.get_key(children_path / *name);
                if (!child)
                {
                    continue;
                }
                const auto path = registry_utils::read_registry_string(registry, *child, "MatchedExeFullPath");
                if (path && windows_path{*path} == executable)
                {
                    return game_profile{.revision = query_dword(registry, *child, "Revision"),
                                        .flags = query_dword(registry, *child, "Flags")};
                }
            }

            return std::nullopt;
        }

        void write_game_profile_error(utils::aligned_binary_writer& writer, const std::optional<uint32_t> capacity, const uint32_t size,
                                      const uint32_t error)
        {
            // Procedure 3 marshals the output array on failure too, with its count correlated to the returned size.
            writer.write<uint32_t>(capacity.value_or(size));
            if (capacity)
            {
                writer.write_pointer_sized(*capacity);
                if (*capacity != 0)
                {
                    writer.pad(*capacity);
                }
            }
            writer.write<uint32_t>(error);
        }

        void write_game_profile(utils::aligned_binary_writer& writer, const game_profile& profile, const std::u16string& filename,
                                const std::optional<uint32_t> capacity)
        {
            // DXGI reads the flags at byte 32 and expects the filename offset to be relative to this record.
            struct profile_header
            {
                uint32_t revision;
                std::array<uint32_t, 4> reserved{};
                uint32_t match_count;
                uint32_t filename_offset;
                uint32_t reserved2{};
                uint32_t flags;
                uint32_t reserved3{};
            };

            const profile_header header{
                .revision = profile.revision, .match_count = 1, .filename_offset = sizeof(profile_header), .flags = profile.flags};
            const auto size = static_cast<uint32_t>((sizeof(header) + (filename.size() + 1) * sizeof(char16_t) + 3) & ~size_t{3});
            if (!capacity || *capacity < size)
            {
                write_game_profile_error(writer, capacity, size, 0x800700ea); // HRESULT_FROM_WIN32(ERROR_MORE_DATA)
                return;
            }

            writer.write<uint32_t>(size);
            writer.write_pointer_sized(size);
            writer.write(header);
            writer.write(filename.c_str(), (filename.size() + 1) * sizeof(char16_t), 1);
            writer.align_to(sizeof(uint32_t));
            writer.write<uint32_t>(0);
        }

        NTSTATUS handle_game_config_store_call(windows_emulator& win_emu, const uint32_t procedure, const lpc_request_context& context,
                                               utils::aligned_binary_writer& writer)
        {
            constexpr uint32_t query_current_game_size = 2;
            constexpr uint32_t query_current_game = 3;
            constexpr uint32_t query_feature = 16;
            if (procedure == query_feature)
            {
                constexpr auto prefix_size = 2 * sizeof(uint32_t);
                const auto count_size = writer.pointer_size();
                const auto request_size = prefix_size + count_size + sizeof(uint32_t);
                if (context.send_buffer_length < request_size)
                {
                    return STATUS_INVALID_PARAMETER;
                }

                std::array<uint8_t, prefix_size + sizeof(uint64_t) + sizeof(uint32_t)> request{};
                if (!win_emu.memory.try_read_memory(context.send_buffer, request.data(), request_size))
                {
                    return STATUS_ACCESS_VIOLATION;
                }

                uint32_t feature{};
                uint32_t size{};
                uint64_t count{};
                std::memcpy(&feature, request.data(), sizeof(feature));
                std::memcpy(&size, request.data() + sizeof(feature), sizeof(size));
                std::memcpy(&count, request.data() + prefix_size, count_size);
                constexpr uint32_t honor_fse_windows_compatible = 7;
                if (feature != honor_fse_windows_compatible || size != sizeof(uint32_t) || count != size)
                {
                    return STATUS_NOT_SUPPORTED;
                }
                writer.write<uint32_t>(sizeof(uint32_t));
                writer.write_pointer_sized(sizeof(uint32_t));
                writer.write<uint32_t>(query_honor_fse_windows_compatible(win_emu.registry));
                writer.write<uint32_t>(0);
                return STATUS_SUCCESS;
            }
            if (procedure != query_current_game_size && procedure != query_current_game)
            {
                return STATUS_NOT_SUPPORTED;
            }

            std::optional<uint32_t> capacity;
            if (procedure == query_current_game)
            {
                if (context.send_buffer_length < sizeof(uint32_t))
                {
                    return STATUS_INVALID_PARAMETER;
                }
                capacity = emulator_object<uint32_t>{win_emu.memory, context.send_buffer}.try_read();
                if (!capacity)
                {
                    return STATUS_ACCESS_VIOLATION;
                }
                // The RPC parameter is range-limited to 1 MiB in both transfer syntaxes.
                constexpr uint32_t max_profile_buffer_size = 1u << 20;
                if (*capacity > max_profile_buffer_size)
                {
                    return STATUS_INVALID_PARAMETER;
                }
            }

            if (!win_emu.mod_manager.executable)
            {
                return STATUS_INVALID_PARAMETER;
            }
            const auto& executable = win_emu.mod_manager.executable->module_path;
            const auto profile = find_game_profile(win_emu.registry, executable);
            if (!profile)
            {
                write_game_profile_error(writer, capacity, 0, 0x80070490); // HRESULT_FROM_WIN32(ERROR_NOT_FOUND)
                return STATUS_SUCCESS;
            }

            write_game_profile(writer, *profile, executable.leaf(), capacity);
            return STATUS_SUCCESS;
        }

        struct umpo_rpc_port : rpc_port
        {
            NTSTATUS handle_rpc(windows_emulator& win_emu, const uint32_t procedure_id, const lpc_request_context& context,
                                utils::aligned_binary_writer& writer, std::vector<alpc_reply_handle>&) override
            {
                if (this->bound_interface() == game_config_store_interface)
                {
                    return handle_game_config_store_call(win_emu, procedure_id, context, writer);
                }

                // The audio stack only checks the HRESULT from fire-and-forget power registrations.
                writer.write<uint32_t>(0);
                return STATUS_SUCCESS;
            }
        };
    }

    std::unique_ptr<port> create_umpo_port()
    {
        return std::make_unique<umpo_rpc_port>();
    }
}

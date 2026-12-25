#include "app_virtualization.hpp"

#include <binary_writer.hpp>
#include "../registry/registry_utils.hpp"
#include "../windows_emulator.hpp"
#include <utils/string.hpp>

namespace sogen
{
    namespace
    {
        constexpr uint32_t appv_runtime_disabled = 0x80040200;

        struct click_to_run_port final : rpc_port
        {
            NTSTATUS handle_rpc(windows_emulator& win_emu, uint32_t procedure_id, const lpc_request_context& c,
                                utils::aligned_binary_writer& writer, std::vector<alpc_reply_handle>&) override
            {
                constexpr std::array<uint8_t, 16> c2r_interface{0x0e, 0x3a, 0x9d, 0x46, 0x64, 0xe1, 0x2e, 0x42,
                                                                0xa6, 0x62, 0x9c, 0xbe, 0x06, 0x21, 0x40, 0x7e};
                if (this->bound_interface() != c2r_interface || procedure_id != 31 ||
                    writer.pointer_size() != utils::aligned_binary_writer::pointer_size_32)
                {
                    return STATUS_NOT_SUPPORTED;
                }

                const auto read = [&](uint64_t offset, void* data, size_t size) {
                    return offset <= c.send_buffer_length && size <= c.send_buffer_length - offset &&
                           win_emu.memory.try_read_memory(c.send_buffer + offset, data, size);
                };
                constexpr std::u16string_view product_setting = u"ProductReleaseId";
                std::array<uint32_t, 4> request{};
                if (!read(0, request.data(), sizeof(request)) || request[0] != 2 || request[2] != 0 ||
                    request[3] != product_setting.size() + 1 || request[3] > request[1])
                {
                    return STATUS_NOT_SUPPORTED;
                }
                std::array<char16_t, product_setting.size() + 1> name{};
                if (!read(sizeof(request), name.data(), sizeof(name)) || name.back() != u'\0' ||
                    !utils::string::equals_ignore_case(std::u16string_view{name.data(), name.size() - 1}, product_setting))
                {
                    return STATUS_NOT_SUPPORTED;
                }

                auto offset = align_up(sizeof(request) + sizeof(name), sizeof(uint32_t));
                std::array<uint32_t, 3> buffer_header{};
                if (!read(offset, buffer_header.data(), sizeof(buffer_header)) || buffer_header[1] != 0 || buffer_header[2] == 0 ||
                    buffer_header[2] > buffer_header[0] ||
                    buffer_header[2] > (c.send_buffer_length - offset - sizeof(buffer_header)) / sizeof(char16_t))
                {
                    return STATUS_NOT_SUPPORTED;
                }
                const auto buffer_offset = offset + sizeof(buffer_header);
                char16_t terminator{};
                if (!read(buffer_offset + (buffer_header[2] - 1) * sizeof(char16_t), &terminator, sizeof(terminator)) ||
                    terminator != u'\0')
                {
                    return STATUS_NOT_SUPPORTED;
                }
                offset = align_up(buffer_offset + buffer_header[2] * sizeof(char16_t), sizeof(uint32_t));
                std::array<uint32_t, 2> count_and_version{};
                if (!read(offset, count_and_version.data(), sizeof(count_and_version)))
                {
                    return STATUS_NOT_SUPPORTED;
                }
                const auto [cch, office_major_version] = count_and_version;
                if (cch > buffer_header[0] || office_major_version != 16)
                {
                    return STATUS_NOT_SUPPORTED;
                }

                const auto installed = registry_utils::read_registry_string(
                    win_emu.registry, R"(\Registry\Machine\SOFTWARE\Microsoft\Office\ClickToRun\Configuration)", "ProductReleaseIds");
                const auto product = installed ? std::u16string_view{*installed} : std::u16string_view{};

                constexpr uint32_t insufficient_buffer = 0x8007007A;
                const auto result = product.size() >= cch ? insufficient_buffer : uint32_t{0};
                const auto actual = result == 0 ? static_cast<uint32_t>(product.size() + 1) : uint32_t{1};
                writer.write(buffer_header[0]);
                writer.write(uint32_t{0});
                writer.write(actual);
                if (result == 0 && !product.empty())
                {
                    writer.write(product.data(), product.size() * sizeof(char16_t));
                }
                writer.write(char16_t{0});
                writer.write(result);
                return STATUS_SUCCESS;
            }
        };

        struct appv_notification_port final : rpc_port
        {
            NTSTATUS handle_rpc(windows_emulator& win_emu, const uint32_t procedure_id, const lpc_request_context& c,
                                utils::aligned_binary_writer& writer, std::vector<alpc_reply_handle>&) override
            {
                constexpr std::array<uint8_t, 16> interface_id = {0xdd, 0x2a, 0x9d, 0xd9, 0x00, 0x4f, 0xb8, 0x41,
                                                                  0xbf, 0x99, 0xbb, 0x03, 0x12, 0x7f, 0x01, 0x5f};
                if (this->bound_interface() != interface_id || procedure_id != 0)
                {
                    return STATUS_NOT_SUPPORTED;
                }
                if (c.send_buffer_length < sizeof(uint32_t))
                {
                    return STATUS_INVALID_PARAMETER;
                }
                const auto process_id = emulator_object<uint32_t>{win_emu.memory, c.send_buffer}.try_read();
                if (!process_id)
                {
                    return STATUS_ACCESS_VIOLATION;
                }
                if (*process_id != win_emu.process.process_id)
                {
                    return STATUS_INVALID_PARAMETER;
                }

                writer.write<uint32_t>(0);
                return STATUS_SUCCESS;
            }
        };

        struct appv_rsod_port final : rpc_port
        {
            NTSTATUS handle_rpc(windows_emulator& win_emu, const uint32_t procedure_id, const lpc_request_context& c,
                                utils::aligned_binary_writer& writer, std::vector<alpc_reply_handle>&) override
            {
                constexpr std::array<uint8_t, 16> interface_id = {0xa0, 0xca, 0x14, 0xd6, 0x0e, 0x0d, 0x3f, 0x4b,
                                                                  0xa2, 0x85, 0xce, 0x1c, 0x56, 0x0b, 0x3d, 0x7d};
                if (this->bound_interface() != interface_id || procedure_id != 0)
                {
                    return STATUS_NOT_SUPPORTED;
                }
                if (c.send_buffer_length < sizeof(uint32_t))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                const auto base = registry_utils::get_user_profile_path(win_emu.registry) + u"\\AppData\\Local\\Sogen\\AppV";
                const std::array<std::u16string, 2> trees = {base + u"\\rsod", base + u"\\rsodWoW6432"};
                for (const auto& tree : trees)
                {
                    if (const auto status = win_emu.file_sys.create_directories(windows_path{tree}); status != STATUS_SUCCESS)
                    {
                        return status;
                    }
                }

                writer.write<uint8_t>(1);
                for (const auto& tree : trees)
                {
                    writer.write<uint32_t>(static_cast<uint32_t>(tree.size() + 1));
                    writer.write_ndr_pointer(true);
                    writer.write_pointer_sized(tree.size() + 1);
                    writer.write(tree.data(), tree.size() * sizeof(char16_t), alignof(char16_t));
                    writer.write<char16_t>(0);
                }
                writer.write<uint32_t>(0);
                return STATUS_SUCCESS;
            }
        };

        struct appv_vreg_port final : rpc_port
        {
            NTSTATUS handle_rpc(windows_emulator&, const uint32_t procedure_id, const lpc_request_context& c,
                                utils::aligned_binary_writer& writer, std::vector<alpc_reply_handle>&) override
            {
                constexpr std::array<uint8_t, 16> interface_id = {0x1c, 0x06, 0x17, 0x8d, 0x4a, 0x53, 0x1b, 0x4f,
                                                                  0xbd, 0x77, 0xf6, 0x15, 0x42, 0x1c, 0xf3, 0x79};
                if (this->bound_interface() != interface_id || procedure_id != 0)
                {
                    return STATUS_NOT_SUPPORTED;
                }
                if (c.send_buffer_length < sizeof(uint32_t) + 2 * sizeof(GUID))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                writer.write<uint32_t>(0);
                writer.write<uint8_t>(0);
                writer.align_to(sizeof(uint32_t));
                for (const auto fields : {1u, 2u, 3u, 2u})
                {
                    for (auto i = 0u; i < fields; ++i)
                    {
                        writer.write<uint32_t>(0);
                        writer.write_ndr_pointer(false);
                    }
                }
                writer.write(appv_runtime_disabled);
                return STATUS_SUCCESS;
            }
        };

        struct appv_vfs_port final : rpc_port
        {
            NTSTATUS handle_rpc(windows_emulator&, const uint32_t procedure_id, const lpc_request_context& c,
                                utils::aligned_binary_writer& writer, std::vector<alpc_reply_handle>&) override
            {
                constexpr std::array<uint8_t, 16> interface_id = {0xb0, 0xbd, 0x7f, 0x8c, 0x13, 0x85, 0xf9, 0x44,
                                                                  0xa8, 0xb1, 0x1a, 0x3b, 0x49, 0x32, 0x2b, 0xf4};
                if (this->bound_interface() != interface_id || procedure_id != 0)
                {
                    return STATUS_NOT_SUPPORTED;
                }
                if (c.send_buffer_length < sizeof(uint32_t) + 2 * sizeof(GUID))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                writer.write<uint32_t>(0);
                writer.write_ndr_pointer(false);
                writer.write(appv_runtime_disabled);
                return STATUS_SUCCESS;
            }
        };
    }

    std::unique_ptr<port> create_app_virtualization_port(const std::u16string_view name)
    {
        if (name == u"\\RPC Control\\C2RClientAPI_Server_System16")
        {
            return std::make_unique<click_to_run_port>();
        }

        if (name == u"\\RPC Control\\AppV-ISV-APPV-VIRTMAN-NOTIFICATIONS")
        {
            return std::make_unique<appv_notification_port>();
        }

        if (name == u"\\RPC Control\\AppV-ISV-APPV-RSOD_SERVER")
        {
            return std::make_unique<appv_rsod_port>();
        }

        if (name == u"\\RPC Control\\AppV-ISV-APPV-VREG_SERVER")
        {
            return std::make_unique<appv_vreg_port>();
        }

        if (name == u"\\RPC Control\\AppV-ISV-vfs_subsystem")
        {
            return std::make_unique<appv_vfs_port>();
        }

        return {};
    }
}

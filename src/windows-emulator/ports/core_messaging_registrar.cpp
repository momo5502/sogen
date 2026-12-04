#include "core_messaging_registrar.hpp"

#include <logger.hpp>
#include "../windows_emulator.hpp"

namespace sogen
{

    namespace
    {
        constexpr uint32_t k_request_kind = 0x00000002;
        constexpr uint32_t k_sync_flags = 0x00010000;
        constexpr ULONG k_min_request_size = 0x30;

        constexpr uint16_t k_registrar_server_interface = 1;
        constexpr uint16_t k_registrar_client_interface = 0;

        enum class registrar_call
        {
            register_thread,
            prepare_connection,
            get_extended_information,
            register_port,
            unregister_port,
            get_or_create_reverse_connection_port_id,
            register_conversation_client,
            register_pending_conversation_client_for_server,
        };

        struct registrar_method
        {
            registrar_call call{};
            uint16_t request{};
            uint16_t reply{};
        };

        // coremessaging.dll numbers its IRegistrarServer requests and IRegistrarClient replies in declaration order.
        // Windows 11 24H2 declares methods that Windows 10 does not have, which renumbers every method after them.
        constexpr std::array windows_10_registrar_methods{
            registrar_method{.call = registrar_call::register_thread, .request = 0x01, .reply = 0x04},
            registrar_method{.call = registrar_call::prepare_connection, .request = 0x03, .reply = 0x06},
            registrar_method{.call = registrar_call::register_port, .request = 0x0D, .reply = 0x10},
            registrar_method{.call = registrar_call::unregister_port, .request = 0x0E, .reply = 0x11},
            registrar_method{.call = registrar_call::get_or_create_reverse_connection_port_id, .request = 0x0F, .reply = 0x12},
            registrar_method{.call = registrar_call::register_conversation_client, .request = 0x16, .reply = 0x1B},
            registrar_method{.call = registrar_call::register_pending_conversation_client_for_server, .request = 0x17, .reply = 0x1C},
        };

        constexpr std::array windows_11_registrar_methods{
            registrar_method{.call = registrar_call::register_thread, .request = 0x01, .reply = 0x04},
            registrar_method{.call = registrar_call::prepare_connection, .request = 0x03, .reply = 0x06},
            registrar_method{.call = registrar_call::get_extended_information, .request = 0x0A, .reply = 0x0D},
            registrar_method{.call = registrar_call::register_port, .request = 0x0E, .reply = 0x11},
            registrar_method{.call = registrar_call::unregister_port, .request = 0x0F, .reply = 0x12},
            registrar_method{.call = registrar_call::get_or_create_reverse_connection_port_id, .request = 0x10, .reply = 0x13},
            registrar_method{.call = registrar_call::register_conversation_client, .request = 0x17, .reply = 0x1D},
            registrar_method{.call = registrar_call::register_pending_conversation_client_for_server, .request = 0x18, .reply = 0x1E},
        };

        constexpr ULONG o_kind = 0x10;
        constexpr ULONG o_id = 0x14;
        constexpr ULONG o_flags = 0x18;
        constexpr ULONG o_nested = 0x20;
        constexpr ULONG o_body0 = 0x28;
        constexpr ULONG o_interface = 0x2C;
        constexpr ULONG o_method = 0x2E;
        constexpr ULONG o_first_parameter_size = 0x30;
        constexpr ULONG o_first_parameter = 0x34;

        constexpr std::array<uint8_t, 16> guid_generated_identity = {
            0xA7, 0x78, 0x8F, 0xF0, 0x89, 0x98, 0x26, 0x4C, 0xBE, 0x93, 0x92, 0x36, 0x31, 0xDD, 0xA2, 0x0F,
        };

        constexpr std::array<uint8_t, 16> guid_input_delivery = {
            0x46, 0x97, 0x07, 0x7D, 0x22, 0xFC, 0xA7, 0x4D, 0xAA, 0x55, 0x13, 0xC6, 0x0D, 0x91, 0x36, 0xB0,
        };

        constexpr std::array<uint8_t, 16> guid_input_system_conversation = {
            0xF8, 0x5B, 0x7D, 0x1E, 0xBD, 0x6D, 0x12, 0x42, 0xA1, 0xC5, 0x59, 0xFE, 0x49, 0xDD, 0x38, 0x50,
        };

        // The registrar names each registered thread's context with a GUID that the client only stores.
        constexpr std::array<uint8_t, 16> guid_registered_thread_context = {
            0x53, 0x6F, 0x67, 0x65, 0x6E, 0x43, 0x4D, 0x52, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
        };

        constexpr std::array<uint8_t, 16> guid_host_partition{};
        constexpr uint64_t k_host_partition_id = 0;
        constexpr uint64_t k_registered_client_id = 0x7B;
        constexpr uint64_t k_input_host_client_id = 0x02;
        constexpr ULONG o_conversation_peer_routing_id = 0x74;
        constexpr uint32_t k_first_group = 1;
        constexpr uint32_t k_messaging_succeeded = 0;

        constexpr std::u16string_view input_system_conversation_name = u"System\\InputSystemConversation";

        // RegisteredConversation::IsKnownConversation: clients register these system conversations under an alias.
        constexpr std::array<std::pair<std::u16string_view, std::u16string_view>, 5> conversation_aliases{{
            {u"System\\MPCManagerConversation_BAMO", u"System\\MPCManagerConversation"},
            {u"System\\InputSystemConversation_BAMO", u"System\\InputSystemConversation"},
            {u"System\\CompositionEngineDataProvider_BAMO", u"System\\CompositionEngineDataProvider"},
            {u"System\\WindowManagementConversation_BAMO", u"System\\WindowManagementConversation"},
            {u"System\\WindowAdapterConversation_BAMO", u"System\\WindowAdapterConversation"},
        }};

        bool uses_windows_10_registrar(const windows_emulator& win_emu)
        {
            return win_emu.version.is_build_after_or_equal(WINDOWS_VERSION::WINDOWS_10_2004) &&
                   win_emu.version.is_build_before_or_equal(WINDOWS_VERSION::WINDOWS_10_22H2);
        }

        std::span<const registrar_method> registrar_methods(const windows_emulator& win_emu)
        {
            if (uses_windows_10_registrar(win_emu))
            {
                return windows_10_registrar_methods;
            }

            return windows_11_registrar_methods;
        }

        uint32_t reply_selector(const uint16_t reply_method)
        {
            return static_cast<uint32_t>(reply_method) << 16 | k_registrar_client_interface;
        }

        struct request
        {
            ULONG length{};
            uint32_t kind{};
            uint32_t id{};
            uint32_t flags{};
            uint32_t nested_size{};
            uint32_t body0{};
            uint16_t interface_id{};
            uint16_t method{};

            bool common_shape() const
            {
                return kind == k_request_kind && flags == k_sync_flags;
            }

            bool has_body() const
            {
                return nested_size >= 0x08 && length >= 0x30;
            }

            bool is_at_least(const uint32_t min_nested, const ULONG min_length) const
            {
                return nested_size >= min_nested && length >= min_length;
            }

            bool has_no_parameters() const
            {
                return length == 0x30 && nested_size == 0x08 && body0 == 0x02;
            }
        };

        struct packet
        {
            explicit packet(const uint32_t length, const uint32_t request_id, const uint32_t nested_size)
                : data(length, 0)
            {
                u32(o_kind, 0);
                u32(o_id, request_id);
                u32(o_flags, k_sync_flags);
                u32(o_nested, nested_size);
            }

            std::vector<uint8_t> data;

            void u16(const ULONG offset, const uint16_t value)
            {
                if (offset + sizeof(value) <= data.size())
                {
                    std::memcpy(data.data() + offset, &value, sizeof(value));
                }
            }

            void u32(const ULONG offset, const uint32_t value)
            {
                if (offset + sizeof(value) <= data.size())
                {
                    std::memcpy(data.data() + offset, &value, sizeof(value));
                }
            }

            void u32s(ULONG offset, std::initializer_list<uint32_t> values)
            {
                for (const auto value : values)
                {
                    u32(offset, value);
                    offset += sizeof(uint32_t);
                }
            }

            void bytes(const ULONG offset, const void* source, const size_t size)
            {
                if (source && offset + size <= data.size())
                {
                    std::memcpy(data.data() + offset, source, size);
                }
            }

            void guid(const ULONG offset, const std::array<uint8_t, 16>& value)
            {
                bytes(offset, value.data(), value.size());
            }

            template <typename T>
            ULONG parameter(const ULONG offset, const T& value)
            {
                u32(offset, sizeof(value));
                bytes(offset + sizeof(uint32_t), &value, sizeof(value));
                return offset + static_cast<ULONG>(sizeof(uint32_t) + sizeof(value));
            }

            void utf16z(ULONG offset, const char16_t* text)
            {
                if (!text)
                {
                    return;
                }

                for (;;)
                {
                    const auto ch = static_cast<uint16_t>(*text++);
                    u16(offset, ch);
                    offset += sizeof(uint16_t);

                    if (ch == 0)
                    {
                        return;
                    }
                }
            }

            std::vector<uint8_t> finish()
            {
                return std::move(data);
            }
        };

        size_t utf16z_size(const char16_t* text)
        {
            if (!text)
            {
                return 0;
            }

            size_t chars = 0;
            while (text[chars])
            {
                ++chars;
            }

            return (chars + 1) * sizeof(uint16_t);
        }

        bool guid_equal(const uint8_t* lhs, const std::array<uint8_t, 16>& rhs)
        {
            return std::memcmp(lhs, rhs.data(), rhs.size()) == 0;
        }

        request read_request(windows_emulator& win_emu, const lpc_request_context& c)
        {
            return {
                .length = c.send_buffer_length,
                .kind = win_emu.emu().read_memory<uint32_t>(c.send_buffer + o_kind),
                .id = win_emu.emu().read_memory<uint32_t>(c.send_buffer + o_id),
                .flags = win_emu.emu().read_memory<uint32_t>(c.send_buffer + o_flags),
                .nested_size = win_emu.emu().read_memory<uint32_t>(c.send_buffer + o_nested),
                .body0 = win_emu.emu().read_memory<uint32_t>(c.send_buffer + o_body0),
                .interface_id = win_emu.emu().read_memory<uint16_t>(c.send_buffer + o_interface),
                .method = win_emu.emu().read_memory<uint16_t>(c.send_buffer + o_method),
            };
        }

        const registrar_method* find_method(const windows_emulator& win_emu, const request& req)
        {
            if (req.interface_id != k_registrar_server_interface)
            {
                return nullptr;
            }

            for (const auto& method : registrar_methods(win_emu))
            {
                if (method.request == req.method)
                {
                    return &method;
                }
            }

            return nullptr;
        }

        std::u16string read_conversation_name(windows_emulator& win_emu, const lpc_request_context& c)
        {
            const auto name_size = win_emu.emu().read_memory<uint32_t>(c.send_buffer + o_first_parameter_size);
            if (name_size < sizeof(char16_t) || name_size % sizeof(char16_t) != 0 ||
                static_cast<uint64_t>(o_first_parameter) + name_size > c.send_buffer_length)
            {
                return {};
            }

            std::u16string name(name_size / sizeof(char16_t) - 1, u'\0');
            win_emu.emu().read_memory(c.send_buffer + o_first_parameter, name.data(), name.size() * sizeof(char16_t));
            return name;
        }

        std::u16string_view canonical_conversation_name(const std::u16string_view name)
        {
            for (const auto& [alias, canonical] : conversation_aliases)
            {
                if (name == alias)
                {
                    return canonical;
                }
            }

            return name;
        }

        std::vector<uint8_t> make_simple_reply(const uint32_t request_id, const uint16_t reply_method)
        {
            packet out(0x30, request_id, 0x08);
            out.u32s(o_body0, {0x02, reply_selector(reply_method)});
            return out.finish();
        }

        std::vector<uint8_t> make_register_thread_reply(const uint32_t request_id, const uint16_t reply_method, const bool windows_10)
        {
            packet out(0x60, request_id, 0x38);
            out.u32s(o_body0, {0x0E, reply_selector(reply_method)});

            auto offset = out.parameter(o_first_parameter_size, k_messaging_succeeded);
            if (windows_10)
            {
                offset = out.parameter(offset, guid_registered_thread_context);
                offset = out.parameter(offset, k_host_partition_id);
            }
            else
            {
                offset = out.parameter(offset, k_registered_client_id);
                offset = out.parameter(offset, guid_host_partition);
            }

            out.parameter(offset, k_first_group);
            return out.finish();
        }

        std::vector<uint8_t> make_extended_information_reply(const uint32_t request_id, const uint16_t reply_method)
        {
            packet out(0x4C, request_id, 0x24);
            out.u32s(o_body0, {0x09, reply_selector(reply_method), 0x04, 0x00, 0x10});
            return out.finish();
        }

        std::vector<uint8_t> make_reverse_connection_port_id_reply(const uint32_t request_id, const uint16_t reply_method)
        {
            packet out(0x44, request_id, 0x1C);
            out.u32s(o_body0, {0x07, reply_selector(reply_method), 0x10});
            out.guid(0x34, guid_generated_identity);
            return out.finish();
        }

        std::vector<uint8_t> make_pending_conversation_client_reply(const uint32_t request_id, const uint16_t reply_method)
        {
            packet out(0x38, request_id, 0x10);
            out.u32s(o_body0, {0x04, reply_selector(reply_method), 0x04, 0x00});
            return out.finish();
        }

        void append_conversation_client_payload(packet& out, const bool input_system_conversation)
        {
            if (input_system_conversation)
            {
                out.u32s(0x3C, {0x23, 0x08, 0xF6, 0x00, 0x10, 0x03, 0x03, 0x02, 0x00, 0x38, 0x6C4, 0x8A8, 0x00200004, 0x8000});
                out.guid(0x7C, guid_input_system_conversation);
                out.u32s(0x8C, {0x00200005, 0x8000, 0x01, 0x280});
                return;
            }

            out.u32s(0x3C, {0x0A, 0x08, 0xF5, 0x00, 0x10, 0x05, 0x03, 0x01, 0x00, 0x38, 0x6C4, 0x8A8, 0x00200010, 0x8000});
            out.guid(0x7C, guid_input_delivery);
            out.u32s(0x8C, {0x00200011, 0x8000, 0x01, 0x280});
        }

        std::vector<uint8_t> make_conversation_client_reply(windows_emulator& win_emu, const lpc_request_context& c, const request& req,
                                                            const uint16_t reply_method, const bool windows_10)
        {
            packet out(0x9C, req.id, 0x74);
            out.u32s(o_body0, {0x1D, reply_selector(reply_method), 0x04, 0x00, 0x04});
            const auto name = read_conversation_name(win_emu, c);
            append_conversation_client_payload(out, canonical_conversation_name(name) == input_system_conversation_name);

            // The peer's RoutingInfo names its partition on Windows 10, where MessageSessionCommon::CreateConnection compares it
            // with the registered thread's, and its registrar client on Windows 11 24H2.
            const auto peer_routing_id = windows_10 ? k_host_partition_id : k_input_host_client_id;
            out.bytes(o_conversation_peer_routing_id, &peer_routing_id, sizeof(peer_routing_id));
            return out.finish();
        }

        std::vector<uint8_t> make_prepare_connection_reply(windows_emulator& win_emu, const lpc_request_context& c, const request& req,
                                                           const uint16_t reply_method, const bool windows_10)
        {
            std::array<uint8_t, 16> requested_guid{};
            win_emu.emu().read_memory(c.send_buffer + 0x4C, requested_guid.data(), requested_guid.size());

            const bool conversation_variant = guid_equal(requested_guid.data(), guid_input_system_conversation);
            const char16_t* name = conversation_variant
                                       ? u"\\BaseNamedObjects\\[CoreUI]-PID(1732)-TID(2216) 1e7d5bf8-6dbd-4212-a1c5-59fe49dd3850"
                                       : u"\\BaseNamedObjects\\[CoreUI]-PID(1732)-TID(2216) 7d079746-fc22-4da7-aa55-13c60d9136b0";

            const uint32_t tail_slot0 = conversation_variant ? 0x03 : 0x02;
            const uint32_t tail_slot1 = conversation_variant ? 0x4A : 0x49;
            const std::array<uint32_t, 25> tail = {
                0x10,       0x00,   0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00,       0x00,       0x38,       0x00,   0x00,
                0x00200000, 0x8000, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, tail_slot0, tail_slot1, 0x00200001, 0x8000,
            };

            // Windows 11 24H2 put the partition's GUID before the port's; Windows 10's reply has only the port's.
            constexpr size_t partition_guid_parameter_words = 5;
            const auto parameters = std::span{tail}.subspan(windows_10 ? partition_guid_parameter_words : 0);

            const auto name_size = static_cast<uint32_t>(utf16z_size(name));
            const auto tail_size = static_cast<uint32_t>(parameters.size_bytes());
            const auto data_size = static_cast<uint32_t>(0x3C + name_size + tail_size);
            const auto call_size = data_size - o_body0;

            packet out(data_size, req.id, call_size);
            out.u32s(o_body0, {call_size / static_cast<uint32_t>(sizeof(uint32_t)), reply_selector(reply_method), 0x04, 0x00, name_size});
            out.utf16z(0x3C, name);

            auto tail_offset = 0x3C + name_size;
            for (const auto value : parameters)
            {
                out.u32(tail_offset, value);
                tail_offset += static_cast<ULONG>(sizeof(uint32_t));
            }

            return out.finish();
        }

        struct core_messaging_registrar_port : port
        {
            lpc_request_result handle_request(windows_emulator& win_emu, const lpc_request_context& c) override
            {
                if (c.send_buffer_length < k_min_request_size)
                {
                    win_emu.log.error("CoreMessagingRegistrar request too small: 0x%X\n", static_cast<uint32_t>(c.send_buffer_length));
                    return STATUS_INVALID_PARAMETER;
                }

                const auto req = read_request(win_emu, c);

                if (!req.common_shape())
                {
                    win_emu.log.error("Unsupported CoreMessagingRegistrar common shape: kind=0x%X flags=0x%X\n", req.kind, req.flags);
                    return STATUS_NOT_SUPPORTED;
                }

                if (!req.has_body())
                {
                    win_emu.log.error("Unsupported CoreMessagingRegistrar nested body: len=0x%X nested=0x%X body=[0x%X, 0x%X/0x%X]\n",
                                      static_cast<uint32_t>(req.length), req.nested_size, req.body0, req.interface_id, req.method);
                    return STATUS_NOT_SUPPORTED;
                }

                const bool windows_10 = uses_windows_10_registrar(win_emu);
                if (const auto* method = find_method(win_emu, req))
                {
                    switch (method->call)
                    {
                    case registrar_call::register_thread:
                        if (req.has_no_parameters())
                        {
                            return {STATUS_SUCCESS, make_register_thread_reply(req.id, method->reply, windows_10)};
                        }
                        break;

                    case registrar_call::register_port:
                        if (req.is_at_least(0x1C, 0x44))
                        {
                            return {STATUS_SUCCESS, make_simple_reply(req.id, method->reply)};
                        }
                        break;

                    case registrar_call::register_conversation_client:
                        if (req.is_at_least(0x38, 0x60))
                        {
                            return {STATUS_SUCCESS, make_conversation_client_reply(win_emu, c, req, method->reply, windows_10)};
                        }
                        break;

                    case registrar_call::get_extended_information:
                        if (req.is_at_least(0x24, 0x5C))
                        {
                            return {STATUS_SUCCESS, make_extended_information_reply(req.id, method->reply)};
                        }
                        break;

                    case registrar_call::prepare_connection:
                        if (req.is_at_least(0x44, 0x6C))
                        {
                            return {STATUS_SUCCESS, make_prepare_connection_reply(win_emu, c, req, method->reply, windows_10)};
                        }
                        break;

                    case registrar_call::get_or_create_reverse_connection_port_id:
                        if (req.is_at_least(0x1C, 0x44))
                        {
                            return {STATUS_SUCCESS, make_reverse_connection_port_id_reply(req.id, method->reply)};
                        }
                        break;

                    case registrar_call::register_pending_conversation_client_for_server:
                        if (req.is_at_least(0x10, 0x38))
                        {
                            return {STATUS_SUCCESS, make_pending_conversation_client_reply(req.id, method->reply)};
                        }
                        break;

                    case registrar_call::unregister_port:
                        if (req.is_at_least(0x1C, 0x44))
                        {
                            return {STATUS_SUCCESS, make_simple_reply(req.id, method->reply)};
                        }
                        break;
                    }
                }

                win_emu.log.error("Unsupported CoreMessagingRegistrar request: len=0x%X kind=0x%X id=0x%X flags=0x%X "
                                  "nested=0x%X body=[0x%X, 0x%X/0x%X]\n",
                                  static_cast<uint32_t>(req.length), req.kind, req.id, req.flags, req.nested_size, req.body0,
                                  req.interface_id, req.method);
                return STATUS_NOT_SUPPORTED;
            }
        };
    }

    std::unique_ptr<port> create_core_messaging_registrar_port()
    {
        return std::make_unique<core_messaging_registrar_port>();
    }

} // namespace sogen

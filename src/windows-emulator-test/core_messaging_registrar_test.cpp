#include "std_include.hpp"

#include "rpc_test_utils.hpp"
#include <ports/core_messaging_registrar.hpp>

namespace sogen::test
{
    namespace
    {
        constexpr uint32_t message_kind_offset = 0x10;
        constexpr uint32_t message_id_offset = 0x14;
        constexpr uint32_t message_chunk_offset = 0x18;
        constexpr uint32_t message_call_size_offset = 0x20;
        constexpr uint32_t message_call_offset = 0x28;
        constexpr uint32_t request_with_reply = 2;
        constexpr uint32_t single_chunk = 0x10000;
        constexpr uint32_t call_size_mask = (1u << 26) - 1;
        constexpr uint64_t reply_buffer_offset = 0x10000;
        constexpr ULONG reply_buffer_size = 0x10000;

        constexpr uint16_t registrar_server_interface = 1;
        constexpr uint16_t registrar_client_interface = 0;

        constexpr size_t string_parameter = 0;

        using guid_bytes = std::array<uint8_t, 16>;
        using parameters = std::vector<std::vector<uint8_t>>;

        constexpr guid_bytes input_delivery_endpoint{0x46, 0x97, 0x07, 0x7D, 0x22, 0xFC, 0xA7, 0x4D,
                                                     0xAA, 0x55, 0x13, 0xC6, 0x0D, 0x91, 0x36, 0xB0};
        constexpr guid_bytes input_system_conversation_endpoint{0xF8, 0x5B, 0x7D, 0x1E, 0xBD, 0x6D, 0x12, 0x42,
                                                                0xA1, 0xC5, 0x59, 0xFE, 0x49, 0xDD, 0x38, 0x50};

        constexpr size_t pending_connection_endpoint_offset = 0x18;
        constexpr size_t peer_info_partition_offset = 0x10;
        constexpr size_t peer_info_endpoint_offset = 0x18;

        struct message_call
        {
            uint16_t interface_id{};
            uint16_t method{};
            parameters values{};
        };

        struct registrar_case
        {
            std::string_view call{};
            uint16_t request{};
            parameters arguments{};
            uint16_t reply{};
            std::vector<size_t> reply_sizes{};
        };

        std::vector<uint8_t> bytes_of(const size_t size, const uint8_t fill = 0)
        {
            return std::vector<uint8_t>(size, fill);
        }

        std::vector<uint8_t> utf16z(const std::u16string_view text)
        {
            std::vector<uint8_t> bytes((text.size() + 1) * sizeof(char16_t));
            std::memcpy(bytes.data(), text.data(), text.size() * sizeof(char16_t));
            return bytes;
        }

        std::vector<uint8_t> pending_connection_for(const guid_bytes& endpoint)
        {
            auto connection = bytes_of(56);
            std::ranges::copy(endpoint, connection.begin() + pending_connection_endpoint_offset);
            return connection;
        }

        // CoreMessaging::Calling::ReceiveProcessor::UnmarshalReceive: the call's size in dwords, its interface and method, then
        // each parameter as its size and its bytes padded to four.
        message_call parse_message_call(const std::span<const uint8_t> message)
        {
            message_call call{};
            const auto read_u32 = [&](const size_t offset) {
                uint32_t value{};
                if (offset + sizeof(value) <= message.size())
                {
                    std::memcpy(&value, message.data() + offset, sizeof(value));
                }
                return value;
            };

            const auto call_size = static_cast<size_t>(read_u32(message_call_offset) & call_size_mask) * sizeof(uint32_t);
            EXPECT_EQ(call_size, read_u32(message_call_size_offset));
            EXPECT_EQ(message_call_offset + call_size, message.size());

            const auto selector = read_u32(message_call_offset + sizeof(uint32_t));
            call.interface_id = static_cast<uint16_t>(selector);
            call.method = static_cast<uint16_t>(selector >> 16);

            const auto end = std::min(message.size(), message_call_offset + call_size);
            for (size_t offset = message_call_offset + 2 * sizeof(uint32_t); offset + sizeof(uint32_t) <= end;)
            {
                const auto size = read_u32(offset);
                offset += sizeof(uint32_t);
                if (size > end - offset)
                {
                    ADD_FAILURE() << "Parameter of " << size << " bytes overruns the call at " << offset;
                    break;
                }

                call.values.emplace_back(message.begin() + static_cast<std::ptrdiff_t>(offset),
                                         message.begin() + static_cast<std::ptrdiff_t>(offset + size));
                offset += (static_cast<size_t>(size) + 3) & ~size_t{3};
            }

            return call;
        }

        std::vector<uint8_t> marshal_request(const uint16_t method, const parameters& arguments)
        {
            std::vector<uint8_t> message(message_call_offset + 2 * sizeof(uint32_t));
            const auto append_u32 = [&](const uint32_t value) {
                const auto offset = message.size();
                message.resize(offset + sizeof(value));
                std::memcpy(message.data() + offset, &value, sizeof(value));
            };

            for (const auto& argument : arguments)
            {
                append_u32(static_cast<uint32_t>(argument.size()));
                message.insert(message.end(), argument.begin(), argument.end());
                message.resize((message.size() + 3) & ~size_t{3});
            }

            const auto write_u32 = [&](const size_t offset, const uint32_t value) {
                std::memcpy(message.data() + offset, &value, sizeof(value));
            };
            const auto call_size = static_cast<uint32_t>(message.size() - message_call_offset);
            write_u32(message_kind_offset, request_with_reply);
            write_u32(message_id_offset, 1);
            write_u32(message_chunk_offset, single_chunk);
            write_u32(message_call_size_offset, call_size);
            write_u32(message_call_offset, call_size / static_cast<uint32_t>(sizeof(uint32_t)));
            write_u32(message_call_offset + sizeof(uint32_t), static_cast<uint32_t>(method) << 16 | registrar_server_interface);
            return message;
        }

        template <typename T>
        T read_value(const std::span<const uint8_t> bytes, const size_t offset = 0)
        {
            T value{};
            if (offset > bytes.size() || bytes.size() - offset < sizeof(value))
            {
                ADD_FAILURE() << "Reading " << sizeof(value) << " bytes at " << offset << " of " << bytes.size();
                return value;
            }

            std::memcpy(&value, bytes.data() + offset, sizeof(value));
            return value;
        }

        bool is_utf16z(const std::span<const uint8_t> bytes)
        {
            return bytes.size() >= sizeof(char16_t) && bytes.size() % sizeof(char16_t) == 0 && bytes[bytes.size() - 1] == 0 &&
                   bytes[bytes.size() - 2] == 0;
        }

        // coremessaging.dll 19041 (Windows 10): IRegistrarServer requests and IRegistrarClient replies with their formats.
        std::vector<registrar_case> windows_10_calls()
        {
            return {
                {"RegisterThread", 0x01, {}, 0x04, {4, 16, 8, 4}},
                {"PrepareConnection", 0x03, {pending_connection_for(input_delivery_endpoint)}, 0x06, {4, string_parameter, 16, 56}},
                {"RegisterPort", 0x0D, {bytes_of(16), utf16z(u"\\BaseNamedObjects\\[CoreUI]-PID(1)-TID(2) port"), bytes_of(16)}, 0x10, {}},
                {"UnregisterPort", 0x0E, {bytes_of(16)}, 0x11, {}},
                {"GetOrCreateReverseConnectionPortID", 0x0F, {bytes_of(16)}, 0x12, {16}},
                {"RegisterConversationClient",
                 0x16,
                 {utf16z(u"System\\InputDelivery"), bytes_of(28), bytes_of(4)},
                 0x1B,
                 {4, 4, 8, 16, 56}},
                {"RegisterPendingConversationClientForServer",
                 0x17,
                 {utf16z(u"System\\InputDelivery"), bytes_of(28), bytes_of(4), bytes_of(56)},
                 0x1C,
                 {4}},
            };
        }

        // coremessaging.dll 26100 (Windows 11 24H2).
        std::vector<registrar_case> windows_11_calls()
        {
            return {
                {"RegisterThread", 0x01, {}, 0x04, {4, 8, 16, 4}},
                {"PrepareConnection", 0x03, {pending_connection_for(input_delivery_endpoint)}, 0x06, {4, string_parameter, 16, 16, 56}},
                {"GetExtendedInformation", 0x0A, {bytes_of(40)}, 0x0D, {4, 16}},
                {"RegisterPort", 0x0E, {bytes_of(16), utf16z(u"\\BaseNamedObjects\\[CoreUI]-PID(1)-TID(2) port"), bytes_of(16)}, 0x11, {}},
                {"UnregisterPort", 0x0F, {bytes_of(16)}, 0x12, {}},
                {"GetOrCreateReverseConnectionPortID", 0x10, {bytes_of(16)}, 0x13, {16}},
                {"RegisterConversationClient",
                 0x17,
                 {utf16z(u"System\\InputDelivery"), bytes_of(24), bytes_of(4), bytes_of(1), utf16z(u"x"), bytes_of(4), bytes_of(4)},
                 0x1D,
                 {4, 4, 8, 16, 56}},
                {"RegisterPendingConversationClientForServer",
                 0x18,
                 {utf16z(u"System\\InputDelivery"), bytes_of(24), bytes_of(4), bytes_of(56)},
                 0x1E,
                 {4}},
            };
        }

        class CoreMessagingRegistrarTest : public RpcProtocolTest
        {
          protected:
            message_call send(const uint32_t build, const uint16_t method, const parameters& arguments)
            {
                this->emu->version.set_windows_build_number(build);
                this->endpoint = create_core_messaging_registrar_port();

                const auto request = marshal_request(method, arguments);
                this->emu->memory.write_memory(this->storage, request.data(), request.size());

                const auto result = this->endpoint->handle_request(*this->emu, {.send_buffer = this->storage,
                                                                                .send_buffer_length = static_cast<ULONG>(request.size()),
                                                                                .recv_buffer = this->storage + reply_buffer_offset,
                                                                                .recv_buffer_length = reply_buffer_size});
                EXPECT_EQ(STATUS_SUCCESS, result.status);
                if (!result.payload)
                {
                    ADD_FAILURE() << "No reply";
                    return {};
                }

                const auto reply = parse_message_call(*result.payload);
                EXPECT_EQ(registrar_client_interface, reply.interface_id);
                return reply;
            }

            void expect_layouts(const uint32_t build, const std::vector<registrar_case>& calls)
            {
                for (const auto& call : calls)
                {
                    SCOPED_TRACE(std::string(call.call));
                    const auto reply = this->send(build, call.request, call.arguments);
                    EXPECT_EQ(call.reply, reply.method);
                    ASSERT_EQ(call.reply_sizes.size(), reply.values.size());
                    for (size_t i = 0; i < reply.values.size(); ++i)
                    {
                        if (call.reply_sizes[i] == string_parameter)
                        {
                            EXPECT_TRUE(is_utf16z(reply.values[i])) << "parameter " << i;
                        }
                        else
                        {
                            EXPECT_EQ(call.reply_sizes[i], reply.values[i].size()) << "parameter " << i;
                        }
                    }
                }
            }
        };
    }

    TEST_F(CoreMessagingRegistrarTest, AnswersEachCallInTheLayoutOfWindows10)
    {
        this->expect_layouts(WINDOWS_VERSION::WINDOWS_10_22H2, windows_10_calls());
    }

    TEST_F(CoreMessagingRegistrarTest, AnswersEachCallInTheLayoutOfWindows11)
    {
        this->expect_layouts(WINDOWS_VERSION::WINDOWS_11_24H2, windows_11_calls());
    }

    TEST_F(CoreMessagingRegistrarTest, Windows10RegisterThreadNamesTheThreadAndTheHostPartition)
    {
        const auto reply = this->send(WINDOWS_VERSION::WINDOWS_10_22H2, 0x01, {});

        ASSERT_EQ(4u, reply.values.size());
        EXPECT_EQ(0u, read_value<uint32_t>(reply.values[0]));
        EXPECT_NE(guid_bytes{}, read_value<guid_bytes>(reply.values[1]));
        EXPECT_EQ(0u, read_value<uint64_t>(reply.values[2]));
        EXPECT_EQ(1u, read_value<uint32_t>(reply.values[3]));
    }

    TEST_F(CoreMessagingRegistrarTest, Windows11RegisterThreadNamesTheHostPartition)
    {
        const auto reply = this->send(WINDOWS_VERSION::WINDOWS_11_24H2, 0x01, {});

        ASSERT_EQ(4u, reply.values.size());
        EXPECT_EQ(0u, read_value<uint32_t>(reply.values[0]));
        EXPECT_EQ(guid_bytes{}, read_value<guid_bytes>(reply.values[2]));
        EXPECT_EQ(1u, read_value<uint32_t>(reply.values[3]));
    }

    TEST_F(CoreMessagingRegistrarTest, Windows10ConversationClientJoinsTheConversationItNamesInItsPartition)
    {
        const auto thread = this->send(WINDOWS_VERSION::WINDOWS_10_22H2, 0x01, {});
        ASSERT_EQ(4u, thread.values.size());
        const auto partition_id = read_value<uint64_t>(thread.values[2]);

        std::set<uint64_t> unique_ids{};
        for (const auto& [name, peer_endpoint] : {std::pair{u"System\\InputDelivery", input_delivery_endpoint},
                                                  std::pair{u"System\\InputSystemConversation_BAMO", input_system_conversation_endpoint}})
        {
            const auto reply = this->send(WINDOWS_VERSION::WINDOWS_10_22H2, 0x16, {utf16z(name), bytes_of(28), bytes_of(4)});

            ASSERT_EQ(5u, reply.values.size());
            EXPECT_TRUE(unique_ids.insert(read_value<uint64_t>(reply.values[2])).second);
            EXPECT_EQ(peer_endpoint, read_value<guid_bytes>(reply.values[4], peer_info_endpoint_offset));
            EXPECT_EQ(partition_id, read_value<uint64_t>(reply.values[4], peer_info_partition_offset));
        }
    }
}

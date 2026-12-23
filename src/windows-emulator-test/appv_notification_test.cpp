#include "std_include.hpp"
#include "rpc_test_utils.hpp"

namespace sogen::test
{
    TEST_F(RpcProtocolTest, AppVNotificationRegistersOnlyCurrentGuestProcess)
    {
        constexpr std::array<uint8_t, 16> notification_interface = {0xdd, 0x2a, 0x9d, 0xd9, 0x00, 0x4f, 0xb8, 0x41,
                                                                    0xbf, 0x99, 0xbb, 0x03, 0x12, 0x7f, 0x01, 0x5f};
        this->bind(u"\\RPC Control\\AppV-ISV-APPV-VIRTMAN-NOTIFICATIONS", notification_interface, 4);

        std::array<uint8_t, sizeof(uint32_t)> payload{};
        const uint32_t current_process_id = this->emu->process.process_id;
        std::memcpy(payload.data(), &current_process_id, payload.size());
        const auto reply = this->call(0, payload);
        ASSERT_EQ(STATUS_SUCCESS, reply.status);
        ASSERT_TRUE(reply.payload);
        ASSERT_EQ(28u, reply.payload->size());
        EXPECT_EQ(0u, this->read<uint32_t>(*reply.payload, 24));

        EXPECT_EQ(STATUS_INVALID_PARAMETER, this->call(0, {}).status);
        const auto other_process_id = current_process_id + 4;
        std::memcpy(payload.data(), &other_process_id, payload.size());
        EXPECT_EQ(STATUS_INVALID_PARAMETER, this->call(0, payload).status);
        EXPECT_EQ(STATUS_NOT_SUPPORTED, this->call(1, payload).status);
    }
}

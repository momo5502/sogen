#include "std_include.hpp"
#include "rpc_test_utils.hpp"

#include <registry/registry_utils.hpp>
#include <utils/finally.hpp>

namespace sogen::test
{
    namespace
    {
        class ClickToRunTest : public RpcProtocolTest
        {
          protected:
            ClickToRunTest()
            {
                this->load_registry = true;
            }
        };

        class AppVirtualizationTest : public RpcProtocolTest
        {
        };
    }

    TEST_F(AppVirtualizationTest, ManagementProbeReportsListeningButUnknownInterfacesAreRejected)
    {
        constexpr std::array<uint8_t, 16> management = {0x80, 0xbd, 0xa8, 0xaf, 0x8a, 0x7d, 0xc9, 0x11,
                                                        0xbe, 0xf4, 0x08, 0x00, 0x2b, 0x10, 0x29, 0x89};
        constexpr std::u16string_view service = u"\\RPC Control\\C2RClientAPI_Server_System16";
        this->bind(service, management, 4);
        const auto reply = this->call(2, {});
        ASSERT_EQ(STATUS_SUCCESS, reply.status);
        ASSERT_TRUE(reply.payload);
        EXPECT_EQ(0u, read<uint32_t>(*reply.payload, 24));
        EXPECT_EQ(1u, read<uint32_t>(*reply.payload, 28));
        this->bind(service, {0x42}, 4);
        EXPECT_EQ(STATUS_NOT_SUPPORTED, this->call(0, {}).status);
    }

    TEST_F(ClickToRunTest, ProductSettingUsesOnlyGuestConfigurationAndNdr32Bounds)
    {
        constexpr std::array<uint8_t, 16> c2r_interface{0x0e, 0x3a, 0x9d, 0x46, 0x64, 0xe1, 0x2e, 0x42,
                                                        0xa6, 0x62, 0x9c, 0xbe, 0x06, 0x21, 0x40, 0x7e};
        constexpr std::u16string_view service = u"\\RPC Control\\C2RClientAPI_Server_System16";
        this->bind(service, c2r_interface, utils::aligned_binary_writer::pointer_size_32);

        struct setting_request
        {
            std::u16string_view name = u"ProductReleaseId";
            uint32_t kind = 2;
            uint32_t office_major_version = 16;
            uint32_t buffer_max = 260;
            bool terminate_name = true;
            bool terminate_buffer = true;
            size_t truncate{};
        };

        const auto query = [&](uint32_t cch, const setting_request& input = {}) {
            std::vector<uint8_t> ndr;
            utils::aligned_binary_writer writer(ndr, utils::aligned_binary_writer::pointer_size_32);
            writer.write(input.kind);
            writer.write_ndr_u16string(input.name);
            if (!input.terminate_name)
            {
                writer.write_at(writer.offset() - sizeof(char16_t), u'X');
            }
            writer.write(input.buffer_max);
            writer.write(uint32_t{0});
            writer.write(uint32_t{1});
            writer.write(input.terminate_buffer ? u'\0' : u'X');
            writer.write(cch);
            writer.write(input.office_major_version);
            return this->call(31, std::span{ndr}.first(ndr.size() - input.truncate));
        };
        const auto expect_product = [&](const lpc_request_result& reply, std::u16string_view expected, uint32_t cch, uint32_t hresult) {
            ASSERT_EQ(STATUS_SUCCESS, reply.status);
            ASSERT_TRUE(reply.payload);
            const auto& data = *reply.payload;
            EXPECT_EQ(cch, read<uint32_t>(data, 24));
            EXPECT_EQ(0u, read<uint32_t>(data, 28));
            ASSERT_EQ(expected.size() + 1, read<uint32_t>(data, 32));
            const auto terminator = 36 + expected.size() * sizeof(char16_t);
            const auto result = align_up(terminator + sizeof(char16_t), sizeof(uint32_t));
            ASSERT_EQ(result + sizeof(uint32_t), data.size());
            EXPECT_EQ(0, std::memcmp(data.data() + 36, expected.data(), expected.size() * sizeof(char16_t)));
            EXPECT_EQ(u'\0', read<char16_t>(data, terminator));
            EXPECT_EQ(hresult, read<uint32_t>(data, static_cast<size_t>(result)));
        };

        constexpr std::u16string_view installed = u"SampleProduct";
        const auto key = this->emu->registry.create_key(u"\\Registry\\Machine\\SOFTWARE\\Microsoft\\Office\\ClickToRun\\Configuration");
        ASSERT_TRUE(key);
        this->emu->registry.set_value(*key, "ProductReleaseIds", REG_SZ, std::as_bytes(std::span{installed.data(), installed.size() + 1}));
        constexpr auto length = static_cast<uint32_t>(installed.size());
        expect_product(query(length + 1, {.name = u"productreleaseid", .buffer_max = length + 1}), installed, length + 1, 0);
        expect_product(query(length, {.buffer_max = length}), u"", length, 0x8007007Au);
        expect_product(query(0), u"", 260, 0x8007007Au);
        expect_product(query(260), installed, 260, 0);
        ASSERT_TRUE(this->emu->registry.delete_value(*key, "ProductReleaseIds"));
        expect_product(query(260), u"", 260, 0);

        EXPECT_EQ(STATUS_NOT_SUPPORTED, query(260, {.name = u"SharedComputerLicensing"}).status);
        EXPECT_EQ(STATUS_NOT_SUPPORTED, query(260, {.kind = 1}).status);
        EXPECT_EQ(STATUS_NOT_SUPPORTED, query(260, {.office_major_version = 15}).status);
        EXPECT_EQ(STATUS_NOT_SUPPORTED, query(260, {.buffer_max = 259}).status);
        EXPECT_EQ(STATUS_NOT_SUPPORTED, query(260, {.terminate_name = false}).status);
        EXPECT_EQ(STATUS_NOT_SUPPORTED, query(260, {.terminate_buffer = false}).status);
        EXPECT_EQ(STATUS_NOT_SUPPORTED, query(260, {.truncate = 1}).status);
        this->bind(service, c2r_interface, utils::aligned_binary_writer::pointer_size_64);
        EXPECT_EQ(STATUS_NOT_SUPPORTED, query(260).status);
    }

    TEST_F(AppVirtualizationTest, AppVNotificationRegistersOnlyTheCurrentGuestProcess)
    {
        constexpr std::array<uint8_t, 16> notification_interface = {0xdd, 0x2a, 0x9d, 0xd9, 0x00, 0x4f, 0xb8, 0x41,
                                                                    0xbf, 0x99, 0xbb, 0x03, 0x12, 0x7f, 0x01, 0x5f};
        auto service_port = create_port(u"\\RPC Control\\AppV-ISV-APPV-VIRTMAN-NOTIFICATIONS");
        const auto request = [&](const ULONG size) {
            return service_port->handle_request(*this->emu, {.send_buffer = this->storage,
                                                             .send_buffer_length = size,
                                                             .recv_buffer = this->storage + 0x800,
                                                             .recv_buffer_length = 0x800});
        };
        this->emu->memory.set_memory(this->storage, 0, 0x800);
        this->emu->memory.write_memory(this->storage, uint32_t{1});
        this->emu->memory.write_memory(this->storage + 12, notification_interface.data(), notification_interface.size());
        this->emu->memory.write_memory(this->storage + 32, uint32_t{2});
        ASSERT_EQ(STATUS_SUCCESS, request(72).status);

        const auto call = [&](const uint32_t procedure, const uint32_t process_id, const ULONG size) {
            this->emu->memory.set_memory(this->storage, 0, 0x800);
            this->emu->memory.write_memory(this->storage + 20, procedure);
            this->emu->memory.write_memory(this->storage + 64, process_id);
            return request(size);
        };
        const auto current_process_id = this->emu->process.process_id;
        const auto reply = call(0, current_process_id, 68);
        ASSERT_EQ(STATUS_SUCCESS, reply.status);
        ASSERT_TRUE(reply.payload);
        ASSERT_EQ(28u, reply.payload->size());
        uint32_t result{};
        std::memcpy(&result, reply.payload->data() + 24, sizeof(result));
        EXPECT_EQ(0u, result);
        EXPECT_EQ(STATUS_INVALID_PARAMETER, call(0, current_process_id, 64).status);
        EXPECT_EQ(STATUS_INVALID_PARAMETER, call(0, current_process_id + 4, 68).status);
        EXPECT_EQ(STATUS_NOT_SUPPORTED, call(1, current_process_id, 68).status);
    }

    TEST_F(AppVirtualizationTest, AppVRSODReportsPublishedGuestTreesWithoutRegistryHooks)
    {
        const auto guest_profile = registry_utils::get_user_profile_path(this->emu->registry);
        const auto temporary_directory =
            std::filesystem::temp_directory_path() /
            ("sogen-rsod-test-" + std::to_string(std::random_device{}()) + std::to_string(std::random_device{}()));
        ASSERT_TRUE(std::filesystem::create_directory(temporary_directory));
        const auto cleanup = utils::finally([&] {
            std::error_code error{};
            std::filesystem::remove_all(temporary_directory, error);
        });
        this->emu->file_sys.map(windows_path{guest_profile}, temporary_directory, filesystem_mode::read_write);

        constexpr std::array<uint8_t, 16> rsod_interface = {0xa0, 0xca, 0x14, 0xd6, 0x0e, 0x0d, 0x3f, 0x4b,
                                                            0xa2, 0x85, 0xce, 0x1c, 0x56, 0x0b, 0x3d, 0x7d};
        auto service_port = create_port(u"\\RPC Control\\AppV-ISV-APPV-RSOD_SERVER");
        const auto request = [&](const ULONG size) {
            return service_port->handle_request(*this->emu, {.send_buffer = this->storage,
                                                             .send_buffer_length = size,
                                                             .recv_buffer = this->storage + 0x800,
                                                             .recv_buffer_length = 0x800});
        };
        for (const auto syntax : {uint32_t{1}, uint32_t{3}})
        {
            this->emu->memory.set_memory(this->storage, 0, 0x800);
            this->emu->memory.write_memory(this->storage, uint32_t{1});
            this->emu->memory.write_memory(this->storage + 12, rsod_interface.data(), rsod_interface.size());
            this->emu->memory.write_memory(this->storage + 32, syntax);
            ASSERT_EQ(STATUS_SUCCESS, request(72).status);

            this->emu->memory.set_memory(this->storage, 0, 0x800);
            const auto width = syntax == 3 ? size_t{8} : size_t{4};
            this->emu->memory.write_memory(this->storage + 16, uint16_t{0});
            EXPECT_EQ(STATUS_INVALID_PARAMETER, request(64).status);
            const auto reply = request(68);
            ASSERT_EQ(STATUS_SUCCESS, reply.status);
            ASSERT_TRUE(reply.payload);
            const auto& payload = *reply.payload;
            size_t offset = 24;
            ASSERT_GT(payload.size(), offset);
            EXPECT_EQ(1u, payload[offset++]);

            const auto read_number = [&](const size_t size) {
                offset = (offset + size - 1) / size * size;
                uint64_t value{};
                if (offset + size <= payload.size())
                {
                    std::memcpy(&value, payload.data() + offset, size);
                }
                else
                {
                    ADD_FAILURE() << "Truncated RSOD RPC response";
                }
                offset += size;
                return value;
            };
            for (size_t i = 0; i < 2; ++i)
            {
                const auto length = static_cast<uint32_t>(read_number(4));
                ASSERT_GT(length, 1u);
                EXPECT_NE(0u, read_number(width));
                EXPECT_EQ(length, read_number(width));
                ASSERT_LE(offset + length * sizeof(char16_t), payload.size());
                std::u16string path(length - 1, u'\0');
                std::memcpy(path.data(), payload.data() + offset, path.size() * sizeof(char16_t));
                char16_t terminator{};
                std::memcpy(&terminator, payload.data() + offset + path.size() * sizeof(char16_t), sizeof(terminator));
                EXPECT_EQ(u'\0', terminator);
                const auto directory = this->emu->file_sys.stat(windows_path{path});
                EXPECT_TRUE(directory && (directory->st_mode & S_IFMT) == S_IFDIR);
                offset += length * sizeof(char16_t);
            }
            EXPECT_EQ(0u, read_number(4));
            EXPECT_EQ(offset, payload.size());

            this->emu->memory.write_memory(this->storage + 20, uint32_t{1});
            EXPECT_EQ(STATUS_NOT_SUPPORTED, request(68).status);
        }
        this->emu->memory.set_memory(this->storage, 0, 0x800);
        auto unrelated_interface = rsod_interface;
        unrelated_interface[0] ^= 1;
        this->emu->memory.write_memory(this->storage, uint32_t{1});
        this->emu->memory.write_memory(this->storage + 12, unrelated_interface.data(), unrelated_interface.size());
        this->emu->memory.write_memory(this->storage + 32, uint32_t{2});
        ASSERT_EQ(STATUS_SUCCESS, request(72).status);
        this->emu->memory.set_memory(this->storage, 0, 0x800);
        EXPECT_EQ(STATUS_NOT_SUPPORTED, request(68).status);
    }

    TEST_F(AppVirtualizationTest, AppVVirtualRegistryReportsDisabledRuntimeWithoutVirtualizedConfiguration)
    {
        constexpr std::array<uint8_t, 16> vreg_interface = {0x1c, 0x06, 0x17, 0x8d, 0x4a, 0x53, 0x1b, 0x4f,
                                                            0xbd, 0x77, 0xf6, 0x15, 0x42, 0x1c, 0xf3, 0x79};
        auto service_port = create_port(u"\\RPC Control\\AppV-ISV-APPV-VREG_SERVER");
        const auto request = [&](const ULONG size) {
            return service_port->handle_request(*this->emu, {.send_buffer = this->storage,
                                                             .send_buffer_length = size,
                                                             .recv_buffer = this->storage + 0x800,
                                                             .recv_buffer_length = 0x800});
        };
        for (const auto syntax : {uint32_t{1}, uint32_t{3}})
        {
            this->emu->memory.set_memory(this->storage, 0, 0x800);
            this->emu->memory.write_memory(this->storage, uint32_t{1});
            this->emu->memory.write_memory(this->storage + 12, vreg_interface.data(), vreg_interface.size());
            this->emu->memory.write_memory(this->storage + 32, syntax);
            ASSERT_EQ(STATUS_SUCCESS, request(72).status);

            this->emu->memory.set_memory(this->storage, 0, 0x800);
            const auto width = syntax == 3 ? size_t{8} : size_t{4};
            EXPECT_EQ(STATUS_INVALID_PARAMETER, request(64).status);
            const auto reply = request(100);
            ASSERT_EQ(STATUS_SUCCESS, reply.status);
            ASSERT_TRUE(reply.payload);

            const auto& payload = *reply.payload;
            size_t offset = 24;
            const auto read_zero = [&](const size_t size) {
                offset = (offset + size - 1) / size * size;
                uint64_t value{};
                if (offset + size <= payload.size())
                {
                    std::memcpy(&value, payload.data() + offset, size);
                }
                else
                {
                    ADD_FAILURE() << "Truncated VREG RPC response";
                }
                offset += size;
                return value;
            };
            EXPECT_EQ(0u, read_zero(4));
            EXPECT_EQ(0u, read_zero(1));
            for (const auto fields : {1u, 2u, 3u, 2u})
            {
                for (auto i = 0u; i < fields; ++i)
                {
                    EXPECT_EQ(0u, read_zero(4));
                    EXPECT_EQ(0u, read_zero(width));
                }
            }
            ASSERT_LE(offset + sizeof(uint32_t), payload.size());
            uint32_t disabled_status{};
            std::memcpy(&disabled_status, payload.data() + offset, sizeof(disabled_status));
            EXPECT_EQ(0x80040200u, disabled_status);
            EXPECT_EQ(offset + sizeof(disabled_status), payload.size());

            this->emu->memory.write_memory(this->storage + 20, uint32_t{1});
            EXPECT_EQ(STATUS_NOT_SUPPORTED, request(100).status);
        }
        this->emu->memory.set_memory(this->storage, 0, 0x800);
        auto unrelated_interface = vreg_interface;
        unrelated_interface[0] ^= 1;
        this->emu->memory.write_memory(this->storage, uint32_t{1});
        this->emu->memory.write_memory(this->storage + 12, unrelated_interface.data(), unrelated_interface.size());
        this->emu->memory.write_memory(this->storage + 32, uint32_t{2});
        ASSERT_EQ(STATUS_SUCCESS, request(72).status);
        this->emu->memory.set_memory(this->storage, 0, 0x800);
        EXPECT_EQ(STATUS_NOT_SUPPORTED, request(100).status);
    }

    TEST_F(AppVirtualizationTest, AppVVirtualFilesystemReportsDisabledRuntimeWithoutPackagePolicies)
    {
        constexpr std::array<uint8_t, 16> vfs_interface = {0xb0, 0xbd, 0x7f, 0x8c, 0x13, 0x85, 0xf9, 0x44,
                                                           0xa8, 0xb1, 0x1a, 0x3b, 0x49, 0x32, 0x2b, 0xf4};
        auto service_port = create_port(u"\\RPC Control\\AppV-ISV-vfs_subsystem");
        const auto request = [&](const ULONG size) {
            return service_port->handle_request(*this->emu, {.send_buffer = this->storage,
                                                             .send_buffer_length = size,
                                                             .recv_buffer = this->storage + 0x800,
                                                             .recv_buffer_length = 0x800});
        };
        for (const auto syntax : {uint32_t{1}, uint32_t{3}})
        {
            this->emu->memory.set_memory(this->storage, 0, 0x800);
            this->emu->memory.write_memory(this->storage, uint32_t{1});
            this->emu->memory.write_memory(this->storage + 12, vfs_interface.data(), vfs_interface.size());
            this->emu->memory.write_memory(this->storage + 32, syntax);
            ASSERT_EQ(STATUS_SUCCESS, request(72).status);

            this->emu->memory.set_memory(this->storage, 0, 0x800);
            const auto width = syntax == 3 ? size_t{8} : size_t{4};
            EXPECT_EQ(STATUS_INVALID_PARAMETER, request(64).status);
            const auto reply = request(100);
            ASSERT_EQ(STATUS_SUCCESS, reply.status);
            ASSERT_TRUE(reply.payload);
            const auto& payload = *reply.payload;
            size_t offset = 24;
            ASSERT_LE(offset + sizeof(uint32_t), payload.size());
            uint32_t policy_count{};
            std::memcpy(&policy_count, payload.data() + offset, sizeof(policy_count));
            EXPECT_EQ(0u, policy_count);
            offset += sizeof(policy_count);
            offset = (offset + width - 1) / width * width;
            ASSERT_LE(offset + width + sizeof(uint32_t), payload.size());
            uint64_t policy_pointer{};
            std::memcpy(&policy_pointer, payload.data() + offset, width);
            EXPECT_EQ(0u, policy_pointer);
            offset += width;
            uint32_t disabled_status{};
            std::memcpy(&disabled_status, payload.data() + offset, sizeof(disabled_status));
            EXPECT_EQ(0x80040200u, disabled_status);
            EXPECT_EQ(offset + sizeof(disabled_status), payload.size());

            this->emu->memory.write_memory(this->storage + 20, uint32_t{1});
            EXPECT_EQ(STATUS_NOT_SUPPORTED, request(100).status);
        }
        this->emu->memory.set_memory(this->storage, 0, 0x800);
        auto unrelated_interface = vfs_interface;
        unrelated_interface[0] ^= 1;
        this->emu->memory.write_memory(this->storage, uint32_t{1});
        this->emu->memory.write_memory(this->storage + 12, unrelated_interface.data(), unrelated_interface.size());
        this->emu->memory.write_memory(this->storage + 32, uint32_t{2});
        ASSERT_EQ(STATUS_SUCCESS, request(72).status);
        this->emu->memory.set_memory(this->storage, 0, 0x800);
        EXPECT_EQ(STATUS_NOT_SUPPORTED, request(100).status);
    }
}

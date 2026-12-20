#include "std_include.hpp"

#include <devices/afd_types.hpp>
#include <network/tcp_client_socket.hpp>

#include <set>

namespace sogen::syscalls
{
    NTSTATUS handle_NtClose(const syscall_context& c, handle h);
    NTSTATUS handle_NtCancelIoFile(const syscall_context& c, handle file_handle,
                                   emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_status_block);
    NTSTATUS handle_NtDuplicateObject(const syscall_context& c, handle source_process_handle, handle source_handle,
                                      handle target_process_handle, emulator_object<handle> target_handle, ACCESS_MASK desired_access,
                                      ULONG handle_attributes, ULONG options);
    NTSTATUS handle_NtSetInformationFile(const syscall_context& c, handle file_handle,
                                         emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_status_block, uint64_t file_information,
                                         ULONG length, FILE_INFORMATION_CLASS info_class);
    NTSTATUS handle_NtDeviceIoControlFile(const syscall_context& c, handle file_handle, handle event, emulator_pointer apc_routine,
                                          emulator_pointer apc_context,
                                          emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_status_block, ULONG io_control_code,
                                          emulator_pointer input_buffer, ULONG input_buffer_length, emulator_pointer output_buffer,
                                          ULONG output_buffer_length);
}

namespace sogen::test
{
    namespace
    {
        constexpr ULONG ioctl_afd_bind = 0x12003;
        constexpr ULONG ioctl_afd_start_listen = 0x1200B;
        constexpr ULONG ioctl_afd_wait_for_listen = 0x1200C;
        constexpr ULONG ioctl_afd_accept = 0x12010;
        constexpr ULONG ioctl_afd_receive = 0x12017;
        constexpr ULONG ioctl_afd_poll = 0x12024;
        constexpr ULONG ioctl_afd_send = 0x1201F;
        constexpr ULONG ioctl_afd_super_connect = 0x120C7;
        constexpr ULONG ioctl_afd_get_address = 0x1202F;
        constexpr ULONG ioctl_afd_get_remote_address = 0x1203F;
        constexpr ULONG ioctl_afd_set_context = 0x12047;

        constexpr ULONG socket_context_size = 168;
        constexpr ULONG super_connect_info_size = 26;
        constexpr ULONG aligned_connect_info_size = 28;

        constexpr uint16_t listener_port = 28971;
        constexpr uint16_t closed_port = 28972;

        struct endpoint_creation_data
        {
            uint64_t flags{};
            std::array<char, 16> packet{};
            uint64_t group{};
            int32_t address_family{2};
            int32_t type{1};
            int32_t protocol{6};
        };

        struct guest_sockaddr_in
        {
            int16_t family{};
            uint16_t port{};
            std::array<uint8_t, 4> address{};
            std::array<uint8_t, 8> zero{};
        };

        static_assert(sizeof(guest_sockaddr_in) == 16);

        guest_sockaddr_in loopback(const uint16_t port)
        {
            return {.family = 2, .port = htons(port), .address = {127, 0, 0, 1}};
        }

        struct send_limit
        {
            std::optional<size_t> remaining{};
        };

        struct limited_send_socket : network::i_socket
        {
            limited_send_socket(std::unique_ptr<network::i_socket> inner_socket, std::shared_ptr<send_limit> shared_limit)
                : inner(std::move(inner_socket)),
                  limit(std::move(shared_limit))
            {
            }

            void set_blocking(const bool blocking) override
            {
                this->inner->set_blocking(blocking);
            }

            int get_last_error() override
            {
                return this->would_block ? SERR(EWOULDBLOCK) : this->inner->get_last_error();
            }

            std::optional<int> get_socket_error() override
            {
                return this->inner->get_socket_error();
            }

            bool is_ready(const bool in_poll) override
            {
                return this->inner->is_ready(in_poll);
            }

            bool is_listening() override
            {
                return this->inner->is_listening();
            }

            std::optional<network::address> get_local_address() override
            {
                return this->inner->get_local_address();
            }

            std::optional<network::address> get_remote_address() override
            {
                return this->inner->get_remote_address();
            }

            bool bind(const network::address& addr) override
            {
                this->would_block = false;
                return this->inner->bind(addr);
            }

            bool connect(const network::address& addr) override
            {
                this->would_block = false;
                return this->inner->connect(addr);
            }

            bool listen(const int backlog) override
            {
                this->would_block = false;
                return this->inner->listen(backlog);
            }

            std::unique_ptr<network::i_socket> accept(network::address& peer) override
            {
                this->would_block = false;
                return this->inner->accept(peer);
            }

            sent_size send(const std::span<const std::byte> data) override
            {
                const auto allowed = std::min(data.size(), this->limit->remaining.value_or(data.size()));
                this->would_block = allowed == 0 && !data.empty();
                if (this->would_block)
                {
                    return -1;
                }

                const auto sent = this->inner->send(data.first(allowed));
                if (sent > 0 && this->limit->remaining)
                {
                    *this->limit->remaining -= static_cast<size_t>(sent);
                }

                return sent;
            }

            sent_size sendto(const network::address& destination, const std::span<const std::byte> data) override
            {
                this->would_block = false;
                return this->inner->sendto(destination, data);
            }

            sent_size recv(const std::span<std::byte> data) override
            {
                this->would_block = false;
                return this->inner->recv(data);
            }

            sent_size recvfrom(network::address& source, const std::span<std::byte> data) override
            {
                this->would_block = false;
                return this->inner->recvfrom(source, data);
            }

            std::unique_ptr<network::i_socket> inner{};
            std::shared_ptr<send_limit> limit{};
            bool would_block{};
        };

        struct limited_send_socket_factory : network::socket_factory
        {
            std::unique_ptr<network::i_socket> create_socket(const int af, const int type, const int protocol) override
            {
                return std::make_unique<limited_send_socket>(this->inner->create_socket(af, type, protocol), this->limit);
            }

            int poll_sockets(const std::span<network::poll_entry> entries) override
            {
                std::vector<network::poll_entry> inner_entries(entries.begin(), entries.end());
                for (auto& entry : inner_entries)
                {
                    if (auto* limited = dynamic_cast<limited_send_socket*>(entry.s))
                    {
                        entry.s = limited->inner.get();
                    }
                }

                this->inner->poll_sockets(inner_entries);

                constexpr auto write_events = static_cast<int16_t>(POLLOUT | POLLWRNORM);
                const bool can_send = this->limit->remaining.value_or(1) != 0;

                int ready_count = 0;
                for (size_t i = 0; i < entries.size(); ++i)
                {
                    auto revents = static_cast<int16_t>(inner_entries[i].revents & ~write_events);
                    if (can_send)
                    {
                        revents = static_cast<int16_t>(revents | (entries[i].events & write_events));
                    }

                    entries[i].revents = revents;
                    ready_count += revents != 0 ? 1 : 0;
                }

                return ready_count;
            }

            std::unique_ptr<network::socket_factory> inner = network::create_static_socket_factory();
            std::shared_ptr<send_limit> limit = std::make_shared<send_limit>();
        };

        class AfdConnectTest : public testing::Test
        {
          protected:
            void SetUp() override
            {
                emulator_interfaces interfaces{};
                interfaces.ui = std::make_unique<null_ui_backend>();
                interfaces.audio = std::make_unique<null_audio_backend>();
                interfaces.console = std::make_unique<null_console_backend>();
                auto factory = std::make_unique<limited_send_socket_factory>();
                this->send_budget = factory->limit;
                interfaces.socket_factory = std::move(factory);
                this->emu = std::make_unique<windows_emulator>(
                    create_x86_64_emulator_from_environment(),
                    emulator_settings{.disable_logging = true, .emulation_root = get_emulator_root(), .load_registry = false},
                    emulator_callbacks{}, std::move(interfaces));
                this->storage = this->emu->memory.allocate_memory(0x1000, memory_permission::read_write);
                this->open_endpoint();

                this->listener = this->emu->socket_factory().create_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
                ASSERT_TRUE(this->listener->bind(network::address{"127.0.0.1", listener_port}));
                ASSERT_TRUE(this->listener->listen(1));
            }

            void open_endpoint()
            {
                const endpoint_creation_data creation{};
                this->emu->memory.write_memory(this->storage + creation_offset, &creation, sizeof(creation));
                this->endpoint = this->emu->process.devices.store(io_device_container{
                    u"Afd\\Endpoint", *this->emu, {.buffer = this->storage + creation_offset, .length = sizeof(creation)}});
            }

            // WSABUF: len, then the buffer pointer at 8.
            void write_receive_descriptor(const uint64_t buffer_offset) const
            {
                std::array<std::byte, 16> wsabuf{};
                memcpy(wsabuf.data(), &receive_buffer_length, sizeof(receive_buffer_length));
                const auto buffer = this->storage + buffer_offset;
                memcpy(wsabuf.data() + 8, &buffer, sizeof(buffer));
                this->emu->memory.write_memory(this->storage + descriptors_offset, wsabuf.data(), wsabuf.size());
            }

            ULONG write_receive_info(const uint64_t request_offset) const
            {
                std::array<std::byte, 24> info{};
                const auto descriptors = this->storage + descriptors_offset;
                constexpr ULONG count = 1;
                constexpr ULONG tdi_receive_normal = 0x20;
                memcpy(info.data(), &descriptors, sizeof(descriptors));
                memcpy(info.data() + 8, &count, sizeof(count));
                memcpy(info.data() + 16, &tdi_receive_normal, sizeof(tdi_receive_normal));
                this->emu->memory.write_memory(this->storage + request_offset, info.data(), info.size());
                return static_cast<ULONG>(info.size());
            }

            emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> status_block() const
            {
                return {this->emu->memory, this->storage + status_offset};
            }

            NTSTATUS ioctl(const ULONG code, const uint64_t input, const ULONG input_length, const uint64_t output,
                           const ULONG output_length)
            {
                io_device_context request{this->emu->memory};
                request.source_handle = this->endpoint;
                request.io_control_code = code;
                request.io_status_block = this->status_block();
                request.input_buffer = input;
                request.input_buffer_length = input_length;
                request.output_buffer = output;
                request.output_buffer_length = output_length;
                return this->emu->process.devices.get(this->endpoint)->execute_ioctl(*this->emu, request);
            }

            NTSTATUS bind(const guest_sockaddr_in& address = {.family = 2})
            {
                std::array<std::byte, 20> info{};
                memcpy(info.data() + 4, &address, sizeof(address));
                this->emu->memory.write_memory(this->storage + input_offset, info.data(), info.size());
                return this->ioctl(ioctl_afd_bind, this->storage + input_offset, static_cast<ULONG>(info.size()), 0, 0);
            }

            NTSTATUS listen(const ULONG backlog = 0)
            {
                // AFD_LISTEN_INFO: SanActive, MaximumConnectionQueue at 4, UseDelayedAcceptance.
                std::array<std::byte, 12> info{};
                memcpy(info.data() + 4, &backlog, sizeof(backlog));
                this->emu->memory.write_memory(this->storage + input_offset, info.data(), info.size());
                return this->ioctl(ioctl_afd_start_listen, this->storage + input_offset, static_cast<ULONG>(info.size()), 0, 0);
            }

            NTSTATUS set_context()
            {
                const std::vector<std::byte> context(socket_context_size);
                this->emu->memory.write_memory(this->storage + context_offset, context.data(), context.size());
                return this->ioctl(ioctl_afd_set_context, this->storage + context_offset, socket_context_size, 0, 0);
            }

            static std::array<std::byte, 32> connect_info(const guest_sockaddr_in& target, const USHORT address_length = 14,
                                                          const LONG address_count = 1)
            {
                std::array<std::byte, 32> info{};
                memcpy(info.data() + 4, &address_count, sizeof(address_count));
                memcpy(info.data() + 8, &address_length, sizeof(address_length));
                memcpy(info.data() + 10, &target, sizeof(target));
                return info;
            }

            NTSTATUS super_connect(const guest_sockaddr_in& target, const std::string_view send_data = {},
                                   const ULONG input_length = super_connect_info_size, const USHORT address_length = 14,
                                   const LONG address_count = 1)
            {
                const auto info = connect_info(target, address_length, address_count);
                this->emu->memory.write_memory(this->storage + input_offset, info.data(), info.size());
                this->emu->memory.write_memory(this->storage + data_offset, send_data.data(), send_data.size());

                return this->ioctl(ioctl_afd_super_connect, this->storage + input_offset, input_length, this->storage + data_offset,
                                   static_cast<ULONG>(send_data.size()));
            }

            NTSTATUS super_connect_from(const uint64_t input, const ULONG declared_length)
            {
                const auto info = connect_info(loopback(listener_port));
                this->emu->memory.write_memory(input, info.data(), aligned_connect_info_size);

                return this->ioctl(ioctl_afd_super_connect, input, declared_length, 0, 0);
            }

            NTSTATUS query_remote_address(const ULONG output_length)
            {
                return this->ioctl(ioctl_afd_get_remote_address, 0, 0, this->storage + output_offset, output_length);
            }

            bool listener_has_connection() const
            {
                network::address peer{};
                return this->listener->accept(peer) != nullptr;
            }

            static constexpr uint64_t descriptors_offset = 0x600;
            static constexpr ULONG receive_buffer_length = 16;
            static constexpr uint64_t creation_offset = 0x000;
            static constexpr uint64_t status_offset = 0x100;
            static constexpr uint64_t input_offset = 0x200;
            static constexpr uint64_t data_offset = 0x300;
            static constexpr uint64_t output_offset = 0x400;
            static constexpr uint64_t context_offset = 0x500;

            std::unique_ptr<windows_emulator> emu{};
            std::unique_ptr<network::i_socket> listener{};
            std::shared_ptr<send_limit> send_budget{};
            handle endpoint{};
            uint64_t storage{};
        };

        // Endpoints driven through their AFD requests, on host sockets as in a game run or on the in-process network that
        // runs without network access (the default).
        class AfdConnectionRestoreTest : public testing::TestWithParam<network::network_mode>
        {
          protected:
            void SetUp() override
            {
                emulator_interfaces interfaces{};
                interfaces.ui = std::make_unique<null_ui_backend>();
                interfaces.audio = std::make_unique<null_audio_backend>();
                interfaces.console = std::make_unique<null_console_backend>();
                interfaces.socket_factory = network::create_socket_factory(GetParam());
                this->emu = std::make_unique<windows_emulator>(
                    create_x86_64_emulator_from_environment(),
                    emulator_settings{.disable_logging = true, .emulation_root = get_emulator_root(), .load_registry = false},
                    emulator_callbacks{}, std::move(interfaces));
                this->storage = this->emu->memory.allocate_memory(0x1000, memory_permission::read_write);
            }

            handle open()
            {
                const endpoint_creation_data creation{};
                this->emu->memory.write_memory(this->storage + input_offset, &creation, sizeof(creation));
                return this->emu->process.devices.store(io_device_container{
                    u"Afd\\Endpoint", *this->emu, {.buffer = this->storage + input_offset, .length = sizeof(creation)}});
            }

            template <typename T>
            static void put(std::vector<std::byte>& bytes, const size_t offset, const T& value)
            {
                bytes.resize(std::max(bytes.size(), offset + sizeof(T)));
                memcpy(bytes.data() + offset, &value, sizeof(T));
            }

            // Runs a request to its end: one that pends is worked on until its status block is written.
            NTSTATUS request(const handle endpoint, const ULONG code, const std::span<const std::byte> input, const ULONG output_length = 0)
            {
                this->emu->memory.write_memory(this->storage + input_offset, input.data(), input.size());
                const emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> status_block{this->emu->memory,
                                                                                           this->storage + status_offset};
                auto block = status_block.read();
                block.Status = STATUS_PENDING;
                status_block.write(block);

                io_device_context context{this->emu->memory};
                context.source_handle = endpoint;
                context.io_control_code = code;
                context.io_status_block = status_block;
                context.input_buffer = this->storage + input_offset;
                context.input_buffer_length = static_cast<ULONG>(input.size());
                context.output_buffer = this->storage + output_offset;
                context.output_buffer_length = output_length;

                auto* device = this->emu->process.devices.get(endpoint);
                auto status = device->execute_ioctl(*this->emu, context);
                for (int i = 0; status == STATUS_PENDING && i < 2000; ++i)
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                    device->work(*this->emu);
                    status = status_block.read().Status;
                }

                this->information = status_block.read().Information;
                return status;
            }

            NTSTATUS bind(const handle endpoint, const guest_sockaddr_in& address)
            {
                std::vector<std::byte> info{};
                put(info, 4, address);
                return this->request(endpoint, ioctl_afd_bind, info);
            }

            NTSTATUS listen(const handle endpoint)
            {
                std::vector<std::byte> info{};
                put(info, 4, ULONG{4});
                put(info, 8, ULONG{0});
                return this->request(endpoint, ioctl_afd_start_listen, info);
            }

            NTSTATUS connect(const handle endpoint, const guest_sockaddr_in& target)
            {
                std::vector<std::byte> info{};
                put(info, 4, LONG{1});
                put(info, 8, USHORT{14});
                put(info, 10, target);
                info.resize(super_connect_info_size);
                return this->request(endpoint, ioctl_afd_super_connect, info);
            }

            // The sequence of the connection the listener has waiting.
            std::optional<LONG> wait_for_listen(const handle listener)
            {
                if (this->request(listener, ioctl_afd_wait_for_listen, {}, 20) != STATUS_SUCCESS)
                {
                    return std::nullopt;
                }

                return this->emu->memory.read_memory<LONG>(this->storage + output_offset);
            }

            NTSTATUS accept(const handle listener, const LONG sequence, const handle accepted)
            {
                std::vector<std::byte> info{};
                put(info, 4, sequence);
                put(info, 8, accepted.bits);
                return this->request(listener, ioctl_afd_accept, info);
            }

            // AFD_SEND_INFO and AFD_RECV_INFO: the WSABUF array, its count and the AFD and TDI flags.
            std::vector<std::byte> one_buffer(const ULONG length)
            {
                std::vector<std::byte> wsabuf{};
                put(wsabuf, 0, length);
                put(wsabuf, 8, this->storage + data_offset);
                this->emu->memory.write_memory(this->storage + wsabuf_offset, wsabuf.data(), wsabuf.size());

                std::vector<std::byte> info{};
                put(info, 0, this->storage + wsabuf_offset);
                put(info, 8, ULONG{1});
                put(info, 16, ULONG{0});
                info.resize(24);
                return info;
            }

            NTSTATUS send(const handle endpoint, const std::string_view text)
            {
                this->emu->memory.write_memory(this->storage + data_offset, text.data(), text.size());
                return this->request(endpoint, ioctl_afd_send, this->one_buffer(static_cast<ULONG>(text.size())));
            }

            std::string receive(const handle endpoint)
            {
                const auto status = this->request(endpoint, ioctl_afd_receive, this->one_buffer(64));
                if (status != STATUS_SUCCESS)
                {
                    return "status " + std::to_string(static_cast<uint32_t>(status));
                }

                std::string text(static_cast<size_t>(this->information), '\0');
                this->emu->memory.read_memory(this->storage + data_offset, text.data(), text.size());
                return text;
            }

            uint16_t local_port(const handle endpoint)
            {
                EXPECT_EQ(STATUS_SUCCESS, this->request(endpoint, ioctl_afd_get_address, {}, sizeof(guest_sockaddr_in)));
                return ntohs(this->emu->memory.read_memory<guest_sockaddr_in>(this->storage + output_offset).port);
            }

            // A listener on the port the host assigns for a bind to port 0, a client connected to it and the end the
            // listener accepted, with "PING" waiting unread at the accepted end and "PONG" at the client.
            void connect_pair(handle& listener, handle& client, handle& server, uint16_t& port)
            {
                listener = this->open();
                ASSERT_EQ(STATUS_SUCCESS, this->bind(listener, loopback(0)));
                ASSERT_EQ(STATUS_SUCCESS, this->listen(listener));
                port = this->local_port(listener);
                ASSERT_NE(0, port);

                client = this->open();
                ASSERT_EQ(STATUS_SUCCESS, this->bind(client, {.family = 2}));
                ASSERT_EQ(STATUS_SUCCESS, this->connect(client, loopback(port)));

                server = this->open();
                const auto sequence = this->wait_for_listen(listener);
                ASSERT_TRUE(sequence);
                ASSERT_EQ(STATUS_SUCCESS, this->accept(listener, *sequence, server));

                ASSERT_EQ(STATUS_SUCCESS, this->send(client, "PING"));
                ASSERT_EQ(STATUS_SUCCESS, this->send(server, "PONG"));
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }

            // Saves the endpoints, drops them with their host sockets as the end of the saving run does, and loads them
            // again in the same order.
            std::vector<handle> save_and_load(const std::vector<handle>& endpoints)
            {
                utils::buffer_serializer snapshot{};
                for (const auto endpoint : endpoints)
                {
                    this->emu->process.devices.get(endpoint)->serialize(snapshot);
                }

                for (const auto endpoint : endpoints)
                {
                    EXPECT_TRUE(this->emu->process.devices.erase(endpoint));
                }

                utils::buffer_deserializer input{snapshot};
                input.register_factory<windows_emulator_wrapper>([&] { return windows_emulator_wrapper{*this->emu}; });
                input.register_factory<socket_factory_wrapper>([&] { return socket_factory_wrapper{this->emu->socket_factory()}; });
                input.register_factory<memory_manager_wrapper>([&] { return memory_manager_wrapper{this->emu->memory}; });

                std::vector<handle> restored{};
                for (size_t i = 0; i < endpoints.size(); ++i)
                {
                    io_device_container container{};
                    container.deserialize(input);
                    restored.push_back(this->emu->process.devices.store(std::move(container)));
                }

                for (const auto endpoint : restored)
                {
                    this->emu->process.devices.get(endpoint)->restore_after_state_restore(*this->emu);
                }

                return restored;
            }

            static constexpr uint64_t status_offset = 0x000;
            static constexpr uint64_t input_offset = 0x100;
            static constexpr uint64_t output_offset = 0x200;
            static constexpr uint64_t wsabuf_offset = 0x300;
            static constexpr uint64_t data_offset = 0x400;

            std::unique_ptr<windows_emulator> emu{};
            uint64_t storage{};
            uint64_t information{};
        };
    }

    TEST_F(AfdConnectTest, SuperConnectSendsTheConnectDataAndReportsItsLength)
    {
        constexpr std::string_view request = "SOGEN-CONNECTEX";
        ASSERT_EQ(STATUS_SUCCESS, this->bind());
        ASSERT_EQ(STATUS_SUCCESS, this->super_connect(loopback(listener_port), request));
        EXPECT_EQ(request.size(), this->status_block().read().Information);

        network::address peer{};
        const auto accepted = this->listener->accept(peer);
        ASSERT_NE(accepted, nullptr);

        std::array<std::byte, 64> received{};
        ASSERT_EQ(static_cast<sent_size>(request.size()), accepted->recv(received));
        EXPECT_EQ(0, memcmp(received.data(), request.data(), request.size()));
    }

    TEST_F(AfdConnectTest, ClosingASocketsLastHandleCompletesThePollsWatchingItBeforeCancellingItsOwnRequests)
    {
        const syscall_context c{
            .win_emu = *this->emu, .emu = this->emu->vcpu(0).cpu, .vcpu = this->emu->vcpu(0), .proc = this->emu->process};
        const auto port = this->emu->process.io_completions.store(io_completion{});
        const auto connect = [&](const uint64_t key) {
            EXPECT_EQ(STATUS_SUCCESS, this->bind());
            EXPECT_EQ(STATUS_SUCCESS, this->super_connect(loopback(listener_port)));
            network::address peer{};
            auto accepted = this->listener->accept(peer);
            EXPECT_NE(accepted, nullptr);
            this->emu->memory.write_memory(this->storage + output_offset, port);
            this->emu->memory.write_memory(this->storage + output_offset + 8, key);
            EXPECT_EQ(STATUS_SUCCESS, syscalls::handle_NtSetInformationFile(c, this->endpoint, this->status_block(),
                                                                            this->storage + output_offset, 16, FileCompletionInformation));
            return accepted;
        };
        constexpr uint64_t closing_key = 0x5150;
        constexpr uint64_t watcher_key = 0x5151;
        const auto closing_peer = connect(closing_key);
        const auto closing = this->endpoint;
        this->open_endpoint();
        const auto watcher_peer = connect(watcher_key);
        const auto watcher = this->endpoint;
        this->endpoint = closing;
        ASSERT_NE(closing_peer, nullptr);
        ASSERT_NE(watcher_peer, nullptr);

        constexpr NTSTATUS not_completed = static_cast<NTSTATUS>(0xC0DE0000);
        const auto request = [&](const handle on, const uint64_t apc_context, const uint64_t status, const ULONG code, const uint64_t input,
                                 const ULONG input_length, const uint64_t output, const ULONG output_length) {
            this->emu->memory.write_memory(this->storage + status, not_completed);
            return syscalls::handle_NtDeviceIoControlFile(c, on, {}, 0, apc_context, {this->emu->memory, this->storage + status}, code,
                                                          input, input_length, output, output_length);
        };
        const auto poll_for_receive = [&](const handle on, const handle target, const uint64_t apc_context, const uint64_t offset,
                                          const uint64_t status) {
            AFD_POLL_INFO<EmulatorTraits<Emu64>> poll{};
            poll.Timeout.QuadPart = std::numeric_limits<LONGLONG>::max();
            poll.NumberOfHandles = 1;
            poll.Handles[0].Handle = target.bits;
            poll.Handles[0].PollEvents = AFD_POLL_RECEIVE;
            this->emu->memory.write_memory(this->storage + offset, &poll, sizeof(poll));
            return request(on, apc_context, status, ioctl_afd_poll, this->storage + offset, sizeof(poll), this->storage + offset,
                           sizeof(poll));
        };

        constexpr uint64_t receive_status = 0x900;
        constexpr uint64_t own_poll = 0x980;
        constexpr uint64_t own_poll_status = 0x9E0;
        constexpr uint64_t other_poll = 0xA00;
        constexpr uint64_t other_poll_status = 0xA60;
        constexpr uint64_t watcher_poll = 0xA80;
        constexpr uint64_t watcher_poll_status = 0xAE0;
        constexpr uint64_t receive_context = 0xA0;
        constexpr uint64_t own_poll_context = 0xA1;
        constexpr uint64_t other_poll_context = 0xA2;
        constexpr uint64_t watcher_poll_context = 0xA3;
        this->write_receive_descriptor(data_offset);
        const auto receive_length = this->write_receive_info(input_offset);
        ASSERT_EQ(STATUS_PENDING,
                  request(closing, receive_context, receive_status, ioctl_afd_receive, this->storage + input_offset, receive_length, 0, 0));
        ASSERT_EQ(STATUS_PENDING, poll_for_receive(closing, closing, own_poll_context, own_poll, own_poll_status));
        ASSERT_EQ(STATUS_PENDING, poll_for_receive(closing, watcher, other_poll_context, other_poll, other_poll_status));
        ASSERT_EQ(STATUS_PENDING, poll_for_receive(watcher, closing, watcher_poll_context, watcher_poll, watcher_poll_status));

        // The other socket becomes readable, which the poll watching it must not report: it is the closing socket's request.
        constexpr std::string_view data = "SOGEN";
        ASSERT_EQ(static_cast<sent_size>(data.size()), watcher_peer->send(std::as_bytes(std::span{data})));

        const auto next_packet = [&]() -> std::optional<io_completion_message> {
            io_completion_message message{};
            if (!this->emu->process.io_completions.get(port)->dequeue(message))
            {
                return std::nullopt;
            }
            return message;
        };
        const auto status = [&](const uint64_t offset) { return this->emu->memory.read_memory<NTSTATUS>(this->storage + offset); };
        const auto reported_close = [&](const uint64_t offset) {
            const auto info = this->emu->memory.read_memory<AFD_POLL_INFO<EmulatorTraits<Emu64>>>(this->storage + offset);
            return info.NumberOfHandles == 1 && info.Handles[0].Handle == closing.bits &&
                   info.Handles[0].PollEvents == AFD_POLL_LOCAL_CLOSE;
        };

        const emulator_object<handle> duplicate{this->emu->memory, this->storage + output_offset};
        ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtDuplicateObject(c, CURRENT_PROCESS, closing, CURRENT_PROCESS, duplicate, 0, 0, 0x2));
        ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtClose(c, closing));
        EXPECT_FALSE(next_packet());
        for (const auto offset : {receive_status, own_poll_status, other_poll_status, watcher_poll_status})
        {
            EXPECT_TRUE(status(offset) == not_completed || status(offset) == STATUS_PENDING) << std::hex << status(offset);
        }

        ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtClose(c, duplicate.read()));
        std::vector<io_completion_message> completed{};
        while (auto packet = next_packet())
        {
            completed.push_back(*packet);
        }
        ASSERT_EQ(4u, completed.size());

        const auto contexts = [&](const size_t first, const size_t count) {
            std::set<uint64_t> out{};
            for (size_t i = first; i < first + count; ++i)
            {
                out.insert(completed[i].apc_context);
            }
            return out;
        };
        EXPECT_EQ((std::set<uint64_t>{own_poll_context, watcher_poll_context}), contexts(0, 2));
        EXPECT_EQ((std::set<uint64_t>{receive_context, other_poll_context}), contexts(2, 2));
        for (const auto& packet : completed)
        {
            SCOPED_TRACE(packet.apc_context);
            const bool reports_close = packet.apc_context == own_poll_context || packet.apc_context == watcher_poll_context;
            EXPECT_EQ(packet.apc_context == watcher_poll_context ? watcher_key : closing_key, packet.key_context);
            EXPECT_EQ(reports_close ? STATUS_SUCCESS : STATUS_CANCELLED, packet.io_status_block.Status);
        }
        EXPECT_TRUE(reported_close(own_poll));
        EXPECT_TRUE(reported_close(watcher_poll));
        EXPECT_EQ(STATUS_SUCCESS, status(own_poll_status));
        EXPECT_EQ(STATUS_SUCCESS, status(watcher_poll_status));
        EXPECT_EQ(STATUS_CANCELLED, status(receive_status));
        EXPECT_EQ(STATUS_CANCELLED, status(other_poll_status));
    }

    TEST_F(AfdConnectTest, APollKeptOnTheThreadKeepsWatchingTheOtherSocketAfterItsOwnSocketCloses)
    {
        const syscall_context c{
            .win_emu = *this->emu, .emu = this->emu->vcpu(0).cpu, .vcpu = this->emu->vcpu(0), .proc = this->emu->process};
        const auto port = this->emu->process.io_completions.store(io_completion{});
        const auto thread =
            this->emu->process.threads.store(emulator_thread{this->emu->memory, this->emu->process, 0, 0, 0x100000, 0, 8, true});
        this->emu->vcpu(0).active_thread = this->emu->process.threads.get(thread);

        struct request_kind
        {
            bool completion_port;
            bool with_event;
            uint64_t apc_routine;
        };

        for (const auto [completion_port, with_event, apc_routine] :
             {request_kind{false, true, 0}, request_kind{true, true, 0}, request_kind{false, false, 0xB0B0}})
        {
            SCOPED_TRACE(completion_port);
            SCOPED_TRACE(with_event);
            SCOPED_TRACE(apc_routine);
            const auto connect = [&] {
                this->open_endpoint();
                EXPECT_EQ(STATUS_SUCCESS, this->bind());
                EXPECT_EQ(STATUS_SUCCESS, this->super_connect(loopback(listener_port)));
                network::address peer{};
                auto accepted = this->listener->accept(peer);
                if (completion_port)
                {
                    this->emu->memory.write_memory(this->storage + output_offset, port);
                    this->emu->memory.write_memory(this->storage + output_offset + 8, uint64_t{0x5150});
                    EXPECT_EQ(STATUS_SUCCESS,
                              syscalls::handle_NtSetInformationFile(c, this->endpoint, this->status_block(), this->storage + output_offset,
                                                                    16, FileCompletionInformation));
                }
                return accepted;
            };
            const auto closing_peer = connect();
            const auto closing = this->endpoint;
            const auto watched_peer = connect();
            const auto watched = this->endpoint;
            ASSERT_NE(closing_peer, nullptr);
            ASSERT_NE(watched_peer, nullptr);

            constexpr uint64_t poll_offset = 0x980;
            constexpr uint64_t poll_status = 0x9E0;
            const auto event_handle = with_event ? this->emu->process.events.store(event{}) : handle{};
            AFD_POLL_INFO<EmulatorTraits<Emu64>> poll{};
            poll.Timeout.QuadPart = std::numeric_limits<LONGLONG>::max();
            poll.NumberOfHandles = 1;
            poll.Handles[0].Handle = watched.bits;
            poll.Handles[0].PollEvents = AFD_POLL_RECEIVE;
            this->emu->memory.write_memory(this->storage + poll_offset, &poll, sizeof(poll));
            ASSERT_EQ(STATUS_PENDING, syscalls::handle_NtDeviceIoControlFile(c, closing, event_handle, apc_routine, 0xA1,
                                                                             {this->emu->memory, this->storage + poll_status},
                                                                             ioctl_afd_poll, this->storage + poll_offset, sizeof(poll),
                                                                             this->storage + poll_offset, sizeof(poll)));

            ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtClose(c, closing));
            EXPECT_EQ(STATUS_PENDING, this->emu->memory.read_memory<NTSTATUS>(this->storage + poll_status));
            ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtCancelIoFile(c, watched, {this->emu->memory, this->storage + 0xB80}));
            EXPECT_EQ(STATUS_PENDING, this->emu->memory.read_memory<NTSTATUS>(this->storage + poll_status));
            if (with_event)
            {
                EXPECT_FALSE(this->emu->process.events.get(event_handle)->is_signaled());
            }

            constexpr std::string_view data = "SOGEN";
            ASSERT_EQ(static_cast<sent_size>(data.size()), watched_peer->send(std::as_bytes(std::span{data})));
            this->emu->process.devices.get(watched)->work(*this->emu);

            if (with_event)
            {
                EXPECT_TRUE(this->emu->process.events.get(event_handle)->is_signaled());
            }
            EXPECT_EQ(STATUS_SUCCESS, this->emu->memory.read_memory<NTSTATUS>(this->storage + poll_status));
            const auto result = this->emu->memory.read_memory<AFD_POLL_INFO<EmulatorTraits<Emu64>>>(this->storage + poll_offset);
            EXPECT_EQ(1u, result.NumberOfHandles);
            EXPECT_EQ(watched.bits, result.Handles[0].Handle);
            EXPECT_EQ(static_cast<ULONG>(AFD_POLL_RECEIVE), result.Handles[0].PollEvents);
        }
    }

    TEST_F(AfdConnectTest, PendedReceiveFillsTheBuffersItWasGiven)
    {
        ASSERT_EQ(STATUS_SUCCESS, this->bind());
        ASSERT_EQ(STATUS_SUCCESS, this->super_connect(loopback(listener_port)));
        network::address peer{};
        const auto accepted = this->listener->accept(peer);
        ASSERT_NE(accepted, nullptr);

        constexpr uint64_t second_request_offset = 0x680;
        constexpr uint64_t first_buffer_offset = 0x700;
        constexpr uint64_t second_buffer_offset = 0x800;
        const auto receive = [&](const uint64_t request_offset) {
            const auto length = this->write_receive_info(request_offset);
            return this->ioctl(ioctl_afd_receive, this->storage + request_offset, length, 0, 0);
        };

        this->write_receive_descriptor(first_buffer_offset);
        ASSERT_EQ(STATUS_PENDING, receive(input_offset));

        // The caller's descriptor array is gone once the receive pends; its memory now describes another buffer, which a
        // second receive hands in while the first is still pending.
        this->write_receive_descriptor(second_buffer_offset);
        (void)receive(second_request_offset);

        constexpr std::string_view data = "SOGEN-RECEIVE";
        ASSERT_EQ(static_cast<sent_size>(data.size()), accepted->send(std::as_bytes(std::span{data})));
        this->emu->process.devices.get(this->endpoint)->work(*this->emu);

        std::array<char, data.size()> first{};
        this->emu->memory.read_memory(this->storage + first_buffer_offset, first.data(), first.size());
        EXPECT_EQ(data, std::string_view(first.data(), first.size()));
        EXPECT_EQ(data.size(), this->status_block().read().Information);
    }

    TEST_F(AfdConnectTest, SuperConnectCompletesOnlyOnceAllConnectDataIsSent)
    {
        constexpr std::string_view request = "SOGEN-CONNECTEX-SENT-IN-PARTS";
        ASSERT_EQ(STATUS_SUCCESS, this->bind());

        this->send_budget->remaining = 10;
        ASSERT_EQ(STATUS_PENDING, this->super_connect(loopback(listener_port), request));

        this->send_budget->remaining.reset();
        this->emu->process.devices.get(this->endpoint)->work(*this->emu);

        const auto block = this->status_block().read();
        EXPECT_EQ(STATUS_SUCCESS, block.Status);
        EXPECT_EQ(request.size(), block.Information);

        network::address peer{};
        const auto accepted = this->listener->accept(peer);
        ASSERT_NE(accepted, nullptr);

        std::array<std::byte, 64> received{};
        ASSERT_EQ(static_cast<sent_size>(request.size()), accepted->recv(received));
        EXPECT_EQ(0, memcmp(received.data(), request.data(), request.size()));
    }

    TEST_F(AfdConnectTest, RefusedSuperConnectStillReportsTheConnectDataLength)
    {
        constexpr std::string_view request = "SOGEN-CONNECTEX";
        ASSERT_EQ(STATUS_SUCCESS, this->bind());
        EXPECT_EQ(STATUS_CONNECTION_REFUSED, this->super_connect(loopback(closed_port), request));
        EXPECT_EQ(request.size(), this->status_block().read().Information);
    }

    TEST_F(AfdConnectTest, SuperConnectOnAnUnboundSocketIsRejected)
    {
        EXPECT_EQ(STATUS_INVALID_PARAMETER, this->super_connect(loopback(listener_port)));
        EXPECT_FALSE(this->listener_has_connection());
    }

    TEST_F(AfdConnectTest, SuperConnectOnAConnectedSocketIsRejected)
    {
        ASSERT_EQ(STATUS_SUCCESS, this->bind());
        ASSERT_EQ(STATUS_SUCCESS, this->super_connect(loopback(listener_port)));
        EXPECT_EQ(STATUS_CONNECTION_ACTIVE, this->super_connect(loopback(listener_port)));
    }

    TEST_F(AfdConnectTest, SuperConnectOnAListeningSocketIsRejected)
    {
        ASSERT_EQ(STATUS_SUCCESS, this->bind());
        ASSERT_EQ(STATUS_SUCCESS, this->listen());
        EXPECT_EQ(STATUS_INVALID_PARAMETER, this->super_connect(loopback(listener_port)));
        EXPECT_FALSE(this->listener_has_connection());
    }

    TEST_F(AfdConnectTest, SuperConnectNeedsTheAddressTypeAndTheWholeSockaddr)
    {
        ASSERT_EQ(STATUS_SUCCESS, this->bind());
        for (const ULONG length : {0u, 4u, 9u, 10u, 11u})
        {
            EXPECT_EQ(STATUS_INVALID_PARAMETER, this->super_connect(loopback(listener_port), {}, length)) << length;
        }
        for (const ULONG length : {12u, 13u, 14u, 16u, 20u, 24u, 25u})
        {
            EXPECT_EQ(STATUS_INVALID_ADDRESS, this->super_connect(loopback(listener_port), {}, length)) << length;
        }
        EXPECT_FALSE(this->listener_has_connection());
    }

    TEST_F(AfdConnectTest, SuperConnectIgnoresTheAddressLengthAndCount)
    {
        struct request_shape
        {
            ULONG input_length;
            USHORT address_length;
            LONG address_count;
        };

        for (const auto& shape : {request_shape{.input_length = 26, .address_length = 14, .address_count = 1},
                                  request_shape{.input_length = 32, .address_length = 14, .address_count = 1},
                                  request_shape{.input_length = 26, .address_length = 0, .address_count = 1},
                                  request_shape{.input_length = 26, .address_length = 13, .address_count = 1},
                                  request_shape{.input_length = 26, .address_length = 28, .address_count = 1},
                                  request_shape{.input_length = 26, .address_length = 14, .address_count = 0},
                                  request_shape{.input_length = 26, .address_length = 14, .address_count = -1}})
        {
            this->open_endpoint();
            ASSERT_EQ(STATUS_SUCCESS, this->bind());
            EXPECT_EQ(STATUS_SUCCESS,
                      this->super_connect(loopback(listener_port), {}, shape.input_length, shape.address_length, shape.address_count))
                << shape.input_length << " " << shape.address_length << " " << shape.address_count;
            EXPECT_TRUE(this->listener_has_connection());
        }
    }

    TEST_F(AfdConnectTest, SuperConnectNeedsTheWholeDeclaredInputToBeReadable)
    {
        const auto region = this->emu->memory.allocate_memory(0x2000, memory_permission::read_write);
        ASSERT_TRUE(this->emu->memory.decommit_memory(region + 0x1000, 0x1000));
        const auto input = region + 0x1000 - aligned_connect_info_size;

        ASSERT_EQ(STATUS_SUCCESS, this->bind());
        EXPECT_EQ(STATUS_ACCESS_VIOLATION, this->super_connect_from(input, 0x1D));
        EXPECT_EQ(STATUS_ACCESS_VIOLATION, this->super_connect_from(input, 0x1000));
        EXPECT_EQ(STATUS_INSUFFICIENT_RESOURCES, this->super_connect_from(input, 0x100000));
        EXPECT_FALSE(this->listener_has_connection());

        EXPECT_EQ(STATUS_SUCCESS, this->super_connect_from(input, 0x1C));
        EXPECT_TRUE(this->listener_has_connection());
    }

    TEST_F(AfdConnectTest, SuperConnectIgnoresAReadableTailUpToTheInputLimit)
    {
        const auto input = this->emu->memory.allocate_memory(0x100000, memory_permission::read_write);

        ASSERT_EQ(STATUS_SUCCESS, this->bind());
        EXPECT_EQ(STATUS_INSUFFICIENT_RESOURCES, this->super_connect_from(input, 0x18000));
        EXPECT_EQ(STATUS_INSUFFICIENT_RESOURCES, this->super_connect_from(input, 0x100000));
        EXPECT_FALSE(this->listener_has_connection());

        for (const ULONG length : {0x1000u, 0x10001u})
        {
            this->open_endpoint();
            ASSERT_EQ(STATUS_SUCCESS, this->bind());
            EXPECT_EQ(STATUS_SUCCESS, this->super_connect_from(input, length)) << length;
            EXPECT_TRUE(this->listener_has_connection()) << length;
        }
    }

    TEST_F(AfdConnectTest, RemoteAddressIsThePeerSockaddrWithTheContextLength)
    {
        ASSERT_EQ(STATUS_SUCCESS, this->set_context());
        ASSERT_EQ(STATUS_SUCCESS, this->bind());
        ASSERT_EQ(STATUS_SUCCESS, this->super_connect(loopback(listener_port)));

        for (const ULONG length : {64u, 16u})
        {
            ASSERT_EQ(STATUS_SUCCESS, this->query_remote_address(length)) << length;
            EXPECT_EQ(socket_context_size, this->status_block().read().Information);

            const auto remote = this->emu->memory.read_memory<guest_sockaddr_in>(this->storage + output_offset);
            const auto expected = loopback(listener_port);
            EXPECT_EQ(expected.family, remote.family);
            EXPECT_EQ(expected.port, remote.port);
            EXPECT_EQ(expected.address, remote.address);
        }

        EXPECT_EQ(STATUS_BUFFER_TOO_SMALL, this->query_remote_address(8));
        EXPECT_EQ(STATUS_BUFFER_TOO_SMALL, this->query_remote_address(0));
    }

    // A load gives every socket a new host socket. A listening one takes its address and backlog again, so a server the
    // guest runs (Destiny 2's server listens on 127.0.0.1:30974) accepts connections after the load as before the save.
    TEST_F(AfdConnectTest, ListeningSocketListensAgainAfterARestore)
    {
#ifdef __EMSCRIPTEN__
        GTEST_SKIP() << "WebAssembly has no host sockets to listen on";
#else
        constexpr uint16_t restored_port = 28973;
        ASSERT_EQ(STATUS_SUCCESS, this->bind(loopback(restored_port)));
        ASSERT_EQ(STATUS_SUCCESS, this->listen(4));

        utils::buffer_serializer snapshot{};
        this->emu->process.devices.get(this->endpoint)->serialize(snapshot);

        // The saving run is gone before the load, and its host socket with it.
        ASSERT_TRUE(this->emu->process.devices.erase(this->endpoint));

        // The load uses host sockets, as a game run does. (The in-process network the fixture saves with keeps a closed
        // listener's queue, so it would accept the connection without a restore.)
        const auto host_sockets = network::create_socket_factory(network::network_mode::live);
        utils::buffer_deserializer input{snapshot};
        input.register_factory<windows_emulator_wrapper>([&] { return windows_emulator_wrapper{*this->emu}; });
        input.register_factory<socket_factory_wrapper>([&] { return socket_factory_wrapper{*host_sockets}; });
        input.register_factory<memory_manager_wrapper>([&] { return memory_manager_wrapper{this->emu->memory}; });
        io_device_container restored{};
        restored.deserialize(input);

        network::tcp_client_socket client{AF_INET};
        EXPECT_TRUE(client.connect(network::address{"127.0.0.1", restored_port}));
#endif
    }

    // A listener bound to port 0 tells its clients the port the host assigned, so a load listens on that port again.
    TEST_F(AfdConnectTest, ListenerOnPortZeroListensOnItsAssignedPortAfterARestore)
    {
        ASSERT_EQ(STATUS_SUCCESS, this->bind(loopback(0)));
        ASSERT_EQ(STATUS_SUCCESS, this->listen(4));
        ASSERT_EQ(STATUS_SUCCESS,
                  this->ioctl(ioctl_afd_get_address, 0, 0, this->storage + output_offset, static_cast<ULONG>(sizeof(guest_sockaddr_in))));
        const auto assigned = this->emu->memory.read_memory<guest_sockaddr_in>(this->storage + output_offset);
        ASSERT_NE(0, assigned.port);

        utils::buffer_serializer snapshot{};
        this->emu->process.devices.get(this->endpoint)->serialize(snapshot);
        ASSERT_TRUE(this->emu->process.devices.erase(this->endpoint));

        // A new in-process network, whose first ports go to sockets made before the load: the restored socket gets a port of
        // its own past the assigned one, so only a socket that binds the assigned port again accepts there.
        const auto sockets = network::create_static_socket_factory();
        for (uint16_t port = 0; port < ntohs(assigned.port); ++port)
        {
            (void)sockets->create_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        }

        utils::buffer_deserializer input{snapshot};
        input.register_factory<windows_emulator_wrapper>([&] { return windows_emulator_wrapper{*this->emu}; });
        input.register_factory<socket_factory_wrapper>([&] { return socket_factory_wrapper{*sockets}; });
        input.register_factory<memory_manager_wrapper>([&] { return memory_manager_wrapper{this->emu->memory}; });
        io_device_container restored{};
        restored.deserialize(input);

        const auto client = sockets->create_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        EXPECT_TRUE(client->connect(network::address{"127.0.0.1", ntohs(assigned.port)}));
    }

    // The host connection ends with the run that saved it. When both ends are sockets of the process (Destiny 2's BAP
    // client and the server it runs), a load connects them again, and the bytes each had waiting unread are there to be
    // read as before.
    TEST_P(AfdConnectionRestoreTest, ConnectionBetweenTwoGuestSocketsIsMadeAgainWithItsUnreadBytes)
    {
        handle listener{};
        handle client{};
        handle server{};
        uint16_t port{};
        ASSERT_NO_FATAL_FAILURE(this->connect_pair(listener, client, server, port));

        const auto restored = this->save_and_load({listener, client, server});
        EXPECT_EQ("PING", this->receive(restored[2]));
        EXPECT_EQ("PONG", this->receive(restored[1]));
        ASSERT_EQ(STATUS_SUCCESS, this->send(restored[1], "MORE"));
        EXPECT_EQ("MORE", this->receive(restored[2]));

        // The listener is back on the port the host assigned it.
        const auto another = this->emu->socket_factory().create_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        (void)another->connect(network::address{"127.0.0.1", port});
        EXPECT_TRUE(this->wait_for_listen(restored[0]));
    }

    // A connection outlives its listener, as with a server that accepts one connection and closes its listening socket:
    // the accepted end listens at its own address while the other end connects again.
    TEST_P(AfdConnectionRestoreTest, ConnectionWhoseListenerWasClosedIsMadeAgain)
    {
        handle listener{};
        handle client{};
        handle server{};
        uint16_t port{};
        ASSERT_NO_FATAL_FAILURE(this->connect_pair(listener, client, server, port));
        ASSERT_TRUE(this->emu->process.devices.erase(listener));

        const auto restored = this->save_and_load({client, server});
        EXPECT_EQ("PING", this->receive(restored[1]));
        EXPECT_EQ("PONG", this->receive(restored[0]));
        ASSERT_EQ(STATUS_SUCCESS, this->send(restored[0], "MORE"));
        EXPECT_EQ("MORE", this->receive(restored[1]));
    }

    // A peer outside the process lost its state with the saving run: the socket comes back unconnected, and bound to its
    // address again, as a socket that was not connected does.
    TEST_P(AfdConnectionRestoreTest, ConnectedSocketWhosePeerIsOutsideTheProcessIsBoundAgain)
    {
        const auto outside = this->emu->socket_factory().create_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        ASSERT_TRUE(outside->bind(network::address{"127.0.0.1", 0}));
        ASSERT_TRUE(outside->listen(1));
        const auto port = outside->get_local_address()->get_port();

        const auto client = this->open();
        ASSERT_EQ(STATUS_SUCCESS, this->bind(client, loopback(0)));
        ASSERT_EQ(STATUS_SUCCESS, this->connect(client, loopback(port)));

        const auto restored = this->save_and_load({client});
        ASSERT_EQ(STATUS_SUCCESS, this->request(restored[0], ioctl_afd_get_address, {}, sizeof(guest_sockaddr_in)));
        const auto local = this->emu->memory.read_memory<guest_sockaddr_in>(this->storage + output_offset);
        EXPECT_EQ((std::array<uint8_t, 4>{127, 0, 0, 1}), local.address);
    }

    // WebAssembly's host sockets are HTTP requests, which cannot listen, so there only the in-process network is restored.
#ifdef __EMSCRIPTEN__
    constexpr std::array restore_networks{network::network_mode::offline};
#else
    constexpr std::array restore_networks{network::network_mode::live, network::network_mode::offline};
#endif

    INSTANTIATE_TEST_SUITE_P(Networks, AfdConnectionRestoreTest, testing::ValuesIn(restore_networks),
                             [](const testing::TestParamInfo<network::network_mode>& info) {
                                 return info.param == network::network_mode::live ? "HostSockets" : "InProcessNetwork";
                             });

    TEST_F(AfdConnectTest, RemoteAddressWithoutAPeerIsRejected)
    {
        EXPECT_EQ(STATUS_INVALID_CONNECTION, this->query_remote_address(64));
        ASSERT_EQ(STATUS_SUCCESS, this->bind());
        EXPECT_EQ(STATUS_INVALID_CONNECTION, this->query_remote_address(64));
        ASSERT_EQ(STATUS_SUCCESS, this->listen());
        EXPECT_EQ(STATUS_INVALID_CONNECTION, this->query_remote_address(64));
    }
}

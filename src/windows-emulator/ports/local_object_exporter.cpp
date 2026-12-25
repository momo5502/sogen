#include "../std_include.hpp"
#include "local_object_exporter.hpp"
#include "nsi_service.hpp"
#include "umpo.hpp"
#include "../windows_emulator.hpp"
#include <binary_writer.hpp>

namespace sogen
{
    namespace
    {
        constexpr std::array<uint8_t, 16> exporter_interface{0xe6, 0x73, 0x0c, 0xe6, 0xf9, 0x88, 0xcf, 0x11,
                                                             0x9a, 0xf1, 0x00, 0x20, 0xaf, 0x6e, 0x72, 0xf4};
        constexpr std::array<uint8_t, 16> endpoint_mapper_interface{0x08, 0x83, 0xaf, 0xe1, 0x1f, 0x5d, 0xc9, 0x11,
                                                                    0x91, 0xa4, 0x08, 0x00, 0x2b, 0x14, 0xa0, 0xfa};
        constexpr uint32_t endpoint_mapper_map = 3;
        constexpr std::array<uint32_t, 3> endpoint_mapper_map_procedures{endpoint_mapper_map, 7, 8};
        constexpr uint32_t endpoint_not_registered = 0x16c9a0d6;
        constexpr uint32_t maximum_reserved_ids = 0x20000;
        constexpr uint32_t maximum_object_ids = 0x100000;

        // The optional third Connect parameter, a flat NDR structure (layout from rpcss.dll's IDL).
        struct connect_process_info
        {
            uint32_t flags;
            uint64_t value;
            std::array<uint32_t, 16> fields;
            std::array<uint8_t, 16> id;
        };

        class connect_reader
        {
          public:
            connect_reader(std::span<const uint8_t> data, size_t width)
                : data_(data),
                  width_(width)
            {
            }

            template <typename T>
            T read()
            {
                this->offset_ = (this->offset_ + alignof(T) - 1) & ~(alignof(T) - 1);
                if (this->offset_ > this->data_.size() || sizeof(T) > this->data_.size() - this->offset_)
                {
                    throw std::out_of_range("Truncated local object exporter request");
                }
                T result{};
                std::memcpy(&result, this->data_.data() + this->offset_, sizeof(result));
                this->offset_ += sizeof(result);
                return result;
            }

            uint64_t pointer()
            {
                return this->width_ == 8 ? this->read<uint64_t>() : this->read<uint32_t>();
            }

            std::span<const uint8_t> remaining() const
            {
                return this->data_.subspan(this->offset_);
            }

            std::span<const uint8_t> bytes(const size_t count)
            {
                if (count > this->data_.size() - this->offset_)
                {
                    throw std::out_of_range("Truncated local object exporter request");
                }
                const auto result = this->data_.subspan(this->offset_, count);
                this->offset_ += count;
                return result;
            }

            std::u16string string()
            {
                if (this->pointer() == 0)
                {
                    return {};
                }
                const auto maximum = this->pointer();
                const auto offset = this->pointer();
                const auto count = this->pointer();
                if (offset != 0 || count == 0 || count > maximum || maximum > 32768)
                {
                    throw std::out_of_range("Invalid local object exporter string");
                }
                std::u16string value(static_cast<size_t>(count), u'\0');
                for (auto& character : value)
                {
                    character = this->read<char16_t>();
                }
                if (value.back() != u'\0')
                {
                    throw std::out_of_range("Unterminated local object exporter string");
                }
                value.pop_back();
                return value;
            }

          private:
            std::span<const uint8_t> data_;
            size_t width_;
            size_t offset_{};
        };

        std::vector<uint8_t> make_com_security_descriptor(std::span<const uint8_t> user_sid)
        {
            constexpr std::array<uint8_t, 12> system_sid{1, 1, 0, 0, 0, 0, 0, 5, 18, 0, 0, 0};
            constexpr auto descriptor_size = sizeof(SECURITY_DESCRIPTOR_RELATIVE);
            const auto acl_offset = descriptor_size + user_sid.size() * 2;
            const auto acl_size = sizeof(ACL) + 16 + user_sid.size() + system_sid.size();
            std::vector<uint8_t> data;
            utils::aligned_binary_writer writer(data);
            SECURITY_DESCRIPTOR_RELATIVE descriptor{};
            descriptor.Revision = SECURITY_DESCRIPTOR_REVISION;
            descriptor.Control = SE_SELF_RELATIVE | SE_DACL_PRESENT;
            descriptor.Owner = descriptor_size;
            descriptor.Group = static_cast<ULONG>(descriptor_size + user_sid.size());
            descriptor.Dacl = static_cast<ULONG>(acl_offset);
            writer.write(descriptor);
            writer.write(user_sid.data(), user_sid.size());
            writer.write(user_sid.data(), user_sid.size());
            ACL acl{};
            acl.AclRevision = ACL_REVISION;
            acl.AclSize = static_cast<USHORT>(acl_size);
            acl.AceCount = 2;
            writer.write(acl);
            for (const auto sid : {user_sid, std::span<const uint8_t>{system_sid}})
            {
                ACE_HEADER ace{};
                ace.AceType = ACCESS_ALLOWED_ACE_TYPE;
                ace.AceSize = static_cast<USHORT>(8 + sid.size());
                writer.write(ace);
                writer.write<ULONG>(0x0b);
                writer.write(sid.data(), sid.size());
            }
            return data;
        }

        class local_object_exporter_port final : public rpc_port
        {
          public:
            NTSTATUS handle_rpc(windows_emulator& win_emu, uint32_t procedure, const lpc_request_context& context,
                                utils::aligned_binary_writer& writer, std::vector<alpc_reply_handle>&) override
            {
                const auto interface_id = this->bound_interface();
                if (interface_id != exporter_interface && interface_id != endpoint_mapper_interface)
                {
                    return STATUS_NOT_SUPPORTED;
                }
                size_t request_size{};
                try
                {
                    std::vector<uint8_t> request(context.send_buffer_length);
                    request_size = request.size();
                    if (!win_emu.memory.try_read_memory(context.send_buffer, request.data(), request.size()))
                    {
                        return STATUS_ACCESS_VIOLATION;
                    }
                    connect_reader reader(request, writer.pointer_size());
                    if (interface_id == endpoint_mapper_interface)
                    {
                        return map_endpoint(procedure, reader, writer);
                    }
                    if (procedure == 6)
                    {
                        return this->allocate_apartment(win_emu, reader, writer);
                    }
                    if (procedure == 8)
                    {
                        return this->free_apartment(reader, writer);
                    }
                    if (procedure == 10)
                    {
                        const auto connection = this->read_connection(reader);
                        (void)reader.read<uint32_t>();
                        writer.write(std::array<uint8_t, 20>{});
                        writer.write<uint32_t>(0);
                        this->clients_.at(static_cast<size_t>(connection - 1)).connected = false;
                        std::erase_if(this->apartments_, [&](const auto& entry) { return entry.second.connection == connection; });
                        return STATUS_SUCCESS;
                    }
                    if (procedure != 0)
                    {
                        return STATUS_NOT_SUPPORTED;
                    }
                    const auto desktop = reader.string();
                    const auto executable = reader.string();
                    if (reader.pointer() != 0)
                    {
                        (void)reader.read<connect_process_info>();
                    }
                    const auto process_flags = reader.read<uint32_t>();
                    // On 19041-19045 Connect has no process architecture parameter.
                    const auto architecture = win_emu.version.is_build_within(19041, 19046) ? uint16_t{} : reader.read<uint16_t>();
                    const auto reserve_count = reader.read<uint32_t>();
                    if (reserve_count > maximum_reserved_ids)
                    {
                        return STATUS_INVALID_PARAMETER;
                    }
                    return this->connect(win_emu, writer, desktop, executable, process_flags, architecture, reserve_count);
                }
                catch (const std::out_of_range& error)
                {
                    win_emu.log.warn("COM exporter malformed request (procedure %u, %zu bytes): %s\n", procedure, request_size,
                                     error.what());
                    return STATUS_INVALID_PARAMETER;
                }
                catch (const std::bad_alloc&)
                {
                    return STATUS_NO_MEMORY;
                }
            }

            void serialize_object(utils::buffer_serializer& buffer) const override
            {
                rpc_port::serialize_object(buffer);
                buffer.write(this->next_id_);
                buffer.write(this->next_server_oxid_);
                buffer.write_vector(this->clients_);
                buffer.write_map(this->apartments_);
            }

            void deserialize_object(utils::buffer_deserializer& buffer) override
            {
                rpc_port::deserialize_object(buffer);
                buffer.read(this->next_id_);
                buffer.read(this->next_server_oxid_);
                buffer.read_vector(this->clients_);
                buffer.read_map(this->apartments_);
            }

          private:
            struct apartment_registration
            {
                uint64_t connection{};
                uint32_t thread_id{};
                std::vector<uint64_t> object_ids{};
                std::vector<uint8_t> metadata{};

                void serialize(utils::buffer_serializer& buffer) const
                {
                    buffer.write(this->connection);
                    buffer.write(this->thread_id);
                    buffer.write_vector(this->object_ids);
                    buffer.write_vector(this->metadata);
                }

                void deserialize(utils::buffer_deserializer& buffer)
                {
                    buffer.read(this->connection);
                    buffer.read(this->thread_id);
                    buffer.read_vector(this->object_ids);
                    buffer.read_vector(this->metadata);
                }
            };

            static NTSTATUS map_endpoint(const uint32_t procedure, connect_reader& reader, utils::aligned_binary_writer& writer)
            {
                if (std::ranges::find(endpoint_mapper_map_procedures, procedure) == endpoint_mapper_map_procedures.end())
                {
                    return STATUS_NOT_SUPPORTED;
                }

                // Every map procedure starts with the object UUID and the lookup tower (a conformant twr_t: its conformance, its
                // length and its octets). ept_map passes both as full pointers; the authenticated map procedures that rpcrt4
                // uses to resolve endpoints pass both by reference, inline. Some add parameters before the entry handle;
                // max_towers is always the last argument.
                const bool by_reference = procedure != endpoint_mapper_map;
                if (by_reference || reader.pointer() != 0)
                {
                    (void)reader.read<std::array<uint32_t, 4>>();
                }

                std::span<const uint8_t> lookup_tower{};
                if (by_reference || reader.pointer() != 0)
                {
                    (void)reader.pointer();
                    const auto tower_length = reader.read<uint32_t>();
                    const auto octets = reader.bytes(tower_length);
                    lookup_tower = octets;
                }

                const auto arguments = reader.remaining();
                if (arguments.size() < sizeof(uint32_t))
                {
                    throw std::out_of_range("Truncated endpoint mapper request");
                }
                uint32_t maximum_towers{};
                std::memcpy(&maximum_towers, arguments.data() + arguments.size() - sizeof(maximum_towers), sizeof(maximum_towers));

                const auto tower = maximum_towers != 0 ? hosted_service_tower(lookup_tower) : std::nullopt;
                writer.write(std::array<uint8_t, 20>{});
                writer.write<uint32_t>(tower ? 1 : 0);
                writer.write_pointer_sized(maximum_towers);
                writer.write_pointer_sized(0);
                writer.write_pointer_sized(tower ? 1 : 0);
                if (tower)
                {
                    writer.write_ndr_pointer(true);
                    writer.write_pointer_sized(tower->size());
                    writer.write<uint32_t>(static_cast<uint32_t>(tower->size()));
                    writer.write(tower->data(), tower->size(), 1);
                    writer.align_to(sizeof(uint32_t));
                }
                writer.write<uint32_t>(tower ? 0 : endpoint_not_registered);
                return STATUS_SUCCESS;
            }

            // An ncalrpc tower names the interface (protocol 0x0d, its UUID and major version, then the
            // minor version), the NDR or NDR64 transfer syntax the same way, LRPC (0x0c) and the endpoint name (0x10).
            static bool is_supported_floor(const uint16_t floor, const std::span<const uint8_t> lhs, const std::span<const uint8_t> rhs,
                                           std::u16string_view& endpoint)
            {
                constexpr uint8_t uuid_protocol = 0x0d;
                constexpr uint8_t lrpc_protocol = 0x0c;
                constexpr uint8_t endpoint_protocol = 0x10;
                constexpr std::array<uint8_t, 16> ndr_syntax{0x04, 0x5d, 0x88, 0x8a, 0xeb, 0x1c, 0xc9, 0x11,
                                                             0x9f, 0xe8, 0x08, 0x00, 0x2b, 0x10, 0x48, 0x60};
                constexpr std::array<uint8_t, 16> ndr64_syntax{0x33, 0x05, 0x71, 0x71, 0xba, 0xbe, 0x37, 0x49,
                                                               0x83, 0x19, 0xb5, 0xdb, 0xef, 0x9c, 0xcc, 0x36};

                const auto version = [](const std::span<const uint8_t> bytes) {
                    uint16_t value{};
                    std::memcpy(&value, bytes.data(), sizeof(value));
                    return value;
                };
                const auto names_uuid = [&](const std::array<uint8_t, 16>& uuid, const uint16_t major) {
                    return lhs.size() == 1 + uuid.size() + sizeof(uint16_t) && rhs.size() == sizeof(uint16_t) && lhs[0] == uuid_protocol &&
                           std::ranges::equal(lhs.subspan(1, uuid.size()), uuid) && version(lhs.subspan(1 + uuid.size())) == major &&
                           version(rhs) == 0;
                };

                switch (floor)
                {
                case 0:
                    if (names_uuid(nsi_service_interface, nsi_service_interface_major_version))
                    {
                        endpoint = nsi_service_endpoint;
                    }
                    else if (names_uuid(game_config_store_interface, 0))
                    {
                        endpoint = umpo_endpoint;
                    }
                    return !endpoint.empty();
                case 1:
                    return names_uuid(ndr_syntax, 2) || names_uuid(ndr64_syntax, 1);
                case 2:
                    return lhs.size() == 1 && lhs[0] == lrpc_protocol && rhs.size() == sizeof(uint16_t);
                case 3:
                    return lhs.size() == 1 && lhs[0] == endpoint_protocol;
                default:
                    return false;
                }
            }

            // Answers the lookup tower of an interface an emulated service hosts: the same floors, with the endpoint floor
            // naming that service's LRPC endpoint. A tower is a floor count, then floors of a length-prefixed protocol id and
            // a length-prefixed address.
            static std::optional<std::vector<uint8_t>> hosted_service_tower(const std::span<const uint8_t> lookup)
            {
                constexpr uint16_t floor_count = 4;

                size_t offset = 0;
                const auto read_u16 = [&](const size_t at) -> std::optional<uint16_t> {
                    if (at > lookup.size() || lookup.size() - at < sizeof(uint16_t))
                    {
                        return std::nullopt;
                    }
                    uint16_t value{};
                    std::memcpy(&value, lookup.data() + at, sizeof(value));
                    return value;
                };

                if (read_u16(0) != floor_count)
                {
                    return std::nullopt;
                }
                offset += sizeof(uint16_t);

                std::vector<uint8_t> tower(lookup.begin(), lookup.begin() + sizeof(uint16_t));
                std::u16string_view endpoint_name;
                for (uint16_t floor = 0; floor < floor_count; ++floor)
                {
                    const auto lhs = read_u16(offset);
                    if (!lhs || lookup.size() - offset - sizeof(uint16_t) < *lhs)
                    {
                        return std::nullopt;
                    }
                    const auto lhs_data = lookup.subspan(offset + sizeof(uint16_t), *lhs);
                    const auto rhs_at = offset + sizeof(uint16_t) + *lhs;
                    const auto rhs = read_u16(rhs_at);
                    if (!rhs || lookup.size() - rhs_at - sizeof(uint16_t) < *rhs)
                    {
                        return std::nullopt;
                    }

                    if (!is_supported_floor(floor, lhs_data, lookup.subspan(rhs_at + sizeof(uint16_t), *rhs), endpoint_name))
                    {
                        return std::nullopt;
                    }

                    tower.insert(tower.end(), lookup.begin() + static_cast<ptrdiff_t>(offset),
                                 lookup.begin() + static_cast<ptrdiff_t>(rhs_at));
                    if (floor + 1 == floor_count)
                    {
                        std::string endpoint{};
                        for (const auto character : endpoint_name)
                        {
                            endpoint.push_back(static_cast<char>(character));
                        }
                        endpoint.push_back('\0');
                        const auto size = static_cast<uint16_t>(endpoint.size());
                        tower.insert(tower.end(), reinterpret_cast<const uint8_t*>(&size),
                                     reinterpret_cast<const uint8_t*>(&size) + sizeof(size));
                        tower.insert(tower.end(), endpoint.begin(), endpoint.end());
                    }
                    else
                    {
                        tower.insert(tower.end(), lookup.begin() + static_cast<ptrdiff_t>(rhs_at),
                                     lookup.begin() + static_cast<ptrdiff_t>(rhs_at + sizeof(uint16_t) + *rhs));
                    }
                    offset = rhs_at + sizeof(uint16_t) + *rhs;
                }

                if (offset != lookup.size())
                {
                    return std::nullopt;
                }
                return tower;
            }

            uint64_t read_connection(connect_reader& reader) const
            {
                const auto context = reader.read<std::array<uint8_t, 20>>();
                constexpr std::array<uint8_t, 8> prefix{'S', 'o', 'g', 'e', 'n', 'C', 'O', 'M'};
                uint64_t id{};
                std::memcpy(&id, context.data() + 12, sizeof(id));
                if (std::ranges::any_of(std::span{context}.first(4), [](uint8_t byte) { return byte != 0; }) ||
                    !std::ranges::equal(prefix, std::span{context}.subspan(4, 8)) || id == 0 || id > this->clients_.size() ||
                    !this->clients_.at(static_cast<size_t>(id - 1)).connected)
                {
                    throw std::out_of_range("Invalid local object exporter context");
                }
                return id;
            }

            static void write_empty_bindings(utils::aligned_binary_writer& writer)
            {
                writer.write_ndr_pointer(true);
                writer.write_pointer_sized(4);
                writer.write<uint16_t>(4);
                writer.write<uint16_t>(2);
                for (size_t index = 0; index < 4; ++index)
                {
                    writer.write<uint16_t>(0);
                }
            }

            NTSTATUS allocate_apartment(windows_emulator& win_emu, connect_reader& reader, utils::aligned_binary_writer& writer)
            {
                apartment_registration registration{};
                registration.connection = this->read_connection(reader);
                const auto count = reader.read<uint32_t>();
                registration.thread_id = reader.read<uint32_t>();
                const auto process_id = reader.read<uint32_t>();
                if (count > maximum_object_ids || process_id != win_emu.process.process_id)
                {
                    return STATUS_INVALID_PARAMETER;
                }
                (void)reader.read<uint32_t>();
                (void)reader.read<uint16_t>();
                (void)reader.read<uint16_t>();
                (void)reader.read<uint32_t>();
                (void)reader.read<uint64_t>();
                if (reader.pointer() != 0)
                {
                    return STATUS_NOT_SUPPORTED;
                }
                (void)reader.read<std::array<uint8_t, 16>>();
                (void)reader.read<uint32_t>();
                if (reader.pointer() != 0)
                {
                    return STATUS_NOT_SUPPORTED;
                }
                (void)reader.read<std::array<uint8_t, 16>>();
                (void)reader.read<uint64_t>();
                (void)reader.read<uint32_t>();
                const auto metadata = reader.remaining();
                registration.metadata.assign(metadata.begin(), metadata.end());

                auto& client = this->clients_.at(static_cast<size_t>(registration.connection - 1));
                const bool needs_primary_oxid = client.primary_oxid == 0;
                const auto required_ids = static_cast<uint64_t>(count) + (needs_primary_oxid ? 1 : 0);
                if (this->next_id_ > std::numeric_limits<uint64_t>::max() - required_ids ||
                    this->next_server_oxid_ == std::numeric_limits<uint64_t>::max())
                {
                    return STATUS_INVALID_PARAMETER;
                }

                if (needs_primary_oxid)
                {
                    client.primary_oxid = this->next_id_++;
                }
                if (!this->apartments_.contains(client.primary_oxid))
                {
                    this->apartments_.emplace(client.primary_oxid, apartment_registration{.connection = registration.connection,
                                                                                          .thread_id = registration.thread_id});
                }

                const auto server_oxid = this->next_server_oxid_++;
                writer.write(server_oxid);
                writer.write(client.primary_oxid);
                writer.write_pointer_sized(count);
                writer.write_pointer_sized(0);
                writer.write_pointer_sized(count);
                registration.object_ids.reserve(count);
                for (uint32_t index = 0; index < count; ++index)
                {
                    const auto id = this->next_id_++;
                    writer.write(id);
                    registration.object_ids.push_back(id);
                }
                writer.write(count);
                writer.write<uint64_t>(0);
                write_empty_bindings(writer);
                writer.write<uint32_t>(0);
                this->apartments_.emplace(server_oxid, std::move(registration));
                return STATUS_SUCCESS;
            }

            NTSTATUS free_apartment(connect_reader& reader, utils::aligned_binary_writer& writer)
            {
                const auto connection = this->read_connection(reader);
                const auto oxid = reader.read<uint64_t>();
                const auto count = reader.read<uint32_t>();
                const auto array_count = reader.read<uint32_t>();
                if (count > maximum_object_ids || array_count != count)
                {
                    return STATUS_INVALID_PARAMETER;
                }
                std::vector<uint64_t> object_ids{};
                object_ids.reserve(count);
                for (uint32_t index = 0; index < count; ++index)
                {
                    object_ids.push_back(reader.read<uint64_t>());
                }
                const auto apartment = this->apartments_.find(oxid);
                if (apartment == this->apartments_.end() || apartment->second.connection != connection)
                {
                    return STATUS_INVALID_HANDLE;
                }
                const auto all_object_ids_registered = std::ranges::all_of(object_ids, [&](const uint64_t object_id) {
                    return std::ranges::find(apartment->second.object_ids, object_id) != apartment->second.object_ids.end();
                });
                if (!all_object_ids_registered)
                {
                    return STATUS_INVALID_PARAMETER;
                }
                writer.write<uint32_t>(0);
                this->apartments_.erase(apartment);
                return STATUS_SUCCESS;
            }

            struct client_connection
            {
                std::u16string desktop{};
                std::u16string executable{};
                uint32_t flags{};
                uint16_t architecture{};
                uint64_t primary_oxid{};
                bool connected{true};

                void serialize(utils::buffer_serializer& buffer) const
                {
                    buffer.write_string(this->desktop);
                    buffer.write_string(this->executable);
                    buffer.write(this->flags);
                    buffer.write(this->architecture);
                    buffer.write(this->primary_oxid);
                    buffer.write(this->connected);
                }

                void deserialize(utils::buffer_deserializer& buffer)
                {
                    buffer.read_string(this->desktop);
                    buffer.read_string(this->executable);
                    buffer.read(this->flags);
                    buffer.read(this->architecture);
                    buffer.read(this->primary_oxid);
                    buffer.read(this->connected);
                }
            };

            NTSTATUS connect(windows_emulator& win_emu, utils::aligned_binary_writer& writer, const std::u16string& desktop,
                             const std::u16string& executable, uint32_t process_flags, uint16_t architecture, uint32_t reserve_count)
            {
                const auto process_id = static_cast<uint32_t>(win_emu.process.process_id);
                const auto context_id = static_cast<uint64_t>(this->clients_.size()) + 1;
                if (this->next_id_ > std::numeric_limits<uint64_t>::max() - reserve_count)
                {
                    return STATUS_INVALID_PARAMETER;
                }
                std::array<uint8_t, 20> context{};
                constexpr std::array<uint8_t, 8> prefix{'S', 'o', 'g', 'e', 'n', 'C', 'O', 'M'};
                std::memcpy(context.data() + 4, prefix.data(), prefix.size());
                std::memcpy(context.data() + 12, &context_id, sizeof(context_id));
                writer.write(context);
                writer.write<uint32_t>(360);
                writer.write_ndr_pointer(true);
                writer.write_pointer_sized(4);
                writer.write<uint16_t>(4);
                writer.write<uint16_t>(2);
                writer.write<uint16_t>(0);
                writer.write<uint16_t>(0);
                writer.write<uint16_t>(0);
                writer.write<uint16_t>(0);
                writer.write<uint64_t>(process_id);
                writer.write_pointer_sized(reserve_count);
                for (uint32_t index = 0; index < reserve_count; ++index)
                {
                    writer.write<uint64_t>(this->next_id_ + index);
                }
                writer.write(reserve_count);
                writer.write<uint32_t>(1);
                writer.write<uint32_t>(0);
                writer.write<uint32_t>(0);
                writer.write_ndr_pointer(false);
                writer.write<uint32_t>(2);
                writer.write<uint32_t>(2);
                writer.write<uint32_t>(1);
                writer.write_ndr_pointer(true);
                writer.write_pointer_sized(1);
                writer.write<uint16_t>(10);
                writer.write<uint32_t>(1);
                writer.write_ndr_pointer(true);
                writer.write_pointer_sized(1);
                writer.write_ndr_pointer(true);
                writer.write<uint16_t>(10);
                writer.write_ndr_u16string(u"NTLM");
                writer.write<int32_t>(0);
                writer.write_ndr_pointer(false);
                writer.write(process_id);
                writer.write(process_id);
                writer.write<uint64_t>(static_cast<uint64_t>(process_id) << 32);
                std::array<uint8_t, 16> service_id{};
                std::memcpy(service_id.data(), prefix.data(), prefix.size());
                std::memcpy(service_id.data() + 8, &process_id, sizeof(process_id));
                writer.write(service_id);
                const auto descriptor = make_com_security_descriptor(win_emu.process.sid);
                for (size_t index = 0; index < 5; ++index)
                {
                    writer.write(static_cast<uint32_t>(descriptor.size()));
                }
                const auto blob_size = descriptor.size() * 5;
                writer.write(static_cast<uint32_t>(blob_size));
                writer.write_ndr_pointer(true);
                writer.write_pointer_sized(blob_size);
                for (size_t index = 0; index < 5; ++index)
                {
                    writer.write(descriptor.data(), descriptor.size());
                }
                writer.write<uint32_t>(0);
                this->clients_.push_back(
                    {.desktop = desktop, .executable = executable, .flags = process_flags, .architecture = architecture});
                this->next_id_ += reserve_count;
                return STATUS_SUCCESS;
            }

            uint64_t next_id_{1};
            uint64_t next_server_oxid_{0x100000000};
            std::vector<client_connection> clients_{};
            std::map<uint64_t, apartment_registration> apartments_{};
        };
    }

    std::unique_ptr<port> create_local_object_exporter_port()
    {
        return std::make_unique<local_object_exporter_port>();
    }
}

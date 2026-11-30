#pragma once

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include <arch_emulator.hpp>
#include <serialization.hpp>

#include "emulator_utils.hpp"
#include "handles.hpp"

namespace sogen
{

    class windows_emulator;
    struct process_context;
    struct vcpu_context;
    class emulator_thread;

    struct io_device_context
    {
        handle source_handle{};
        object_reference event{};
        // The low bit of the OVERLAPPED event value tells the I/O manager not to queue a completion packet. It is a
        // property of the value the guest passed, not of the event object, so it is kept separately.
        bool event_low_bit{};
        emulator_pointer /*PIO_APC_ROUTINE*/ apc_routine{};
        emulator_pointer apc_context{};
        emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_status_block;
        emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu32>>> wow64_io_status_block;
        ULONG io_control_code{};
        emulator_pointer input_buffer{};
        ULONG input_buffer_length{};
        emulator_pointer output_buffer{};
        ULONG output_buffer_length{};
        object_reference completion_port{};
        uint64_t completion_key{};
        ULONG completion_notification_flags{};
        ACCESS_MASK granted_access{};
        uint32_t issuing_thread_id{};

        // The vCPU whose thread issued this I/O request. Set on syscall-originated ioctls;
        // null (and not serialized) for deserialized delayed ioctls re-executed from the
        // scheduler's device pump, which must not depend on an issuing thread.
        vcpu_context* vcpu{};

        emulator_thread& thread() const;

        // Windows queues no completion packet for a request without an ApcContext, which is how
        // synchronous Win32 calls reach a handle bound to a port (mswsock's internal AFD requests on a
        // thread-pool socket, for one). An OVERLAPPED whose hEvent has the low-order bit set tells the
        // I/O manager not to queue a completion packet either; the caller is notified through the
        // event instead. libuv depends on this under UV_HANDLE_EMULATE_IOCP, where it pairs the tagged
        // event with RegisterWaitForSingleObject. Queue the packet anyway and the loop sees one
        // completion more than it armed, which trips "assert(handle->reqs_pending > 0)" in
        // uv__process_pipe_read_req.
        bool suppresses_completion_packet() const
        {
            return !this->apc_context || this->event_low_bit;
        }

        io_device_context(memory_interface& emu)
            : io_status_block(emu),
              wow64_io_status_block(emu)
        {
        }

        io_device_context(utils::buffer_deserializer& buffer)
            : io_device_context(buffer.read<guest_machine_wrapper>().get())
        {
        }

        void serialize(utils::buffer_serializer& buffer) const
        {
            buffer.write(source_handle);
            buffer.write(event);
            buffer.write(event_low_bit);
            buffer.write(apc_routine);
            buffer.write(apc_context);
            buffer.write(io_status_block);
            buffer.write(wow64_io_status_block);
            buffer.write(io_control_code);
            buffer.write(input_buffer);
            buffer.write(input_buffer_length);
            buffer.write(output_buffer);
            buffer.write(output_buffer_length);
            buffer.write(completion_port);
            buffer.write(completion_key);
            buffer.write(completion_notification_flags);
            buffer.write(granted_access);
            buffer.write(issuing_thread_id);
        }

        void deserialize(utils::buffer_deserializer& buffer)
        {
            buffer.read(source_handle);
            buffer.read(event);
            buffer.read(event_low_bit);
            buffer.read(apc_routine);
            buffer.read(apc_context);
            buffer.read(io_status_block);
            buffer.read(wow64_io_status_block);
            buffer.read(io_control_code);
            buffer.read(input_buffer);
            buffer.read(input_buffer_length);
            buffer.read(output_buffer);
            buffer.read(output_buffer_length);
            buffer.read(completion_port);
            buffer.read(completion_key);
            buffer.read(completion_notification_flags);
            buffer.read(granted_access);
            buffer.read(issuing_thread_id);
        }
    };

    struct io_device_creation_data
    {
        uint64_t buffer;
        uint32_t length;
    };

    inline NTSTATUS write_io_status(const emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_status_block, const NTSTATUS status,
                                    const bool clear_struct = false)
    {
        io_status_block.access([=](IO_STATUS_BLOCK<EmulatorTraits<Emu64>>& status_block) {
            if (clear_struct)
            {
                status_block = {};
            }

            status_block.Status = status;
        });

        return status;
    }

    inline NTSTATUS write_io_status(const io_device_context& context, const NTSTATUS status, const bool clear_struct = false)
    {
        const auto result = write_io_status(context.io_status_block, status, clear_struct);
        if (context.io_status_block && context.wow64_io_status_block)
        {
            const auto native_status = context.io_status_block.read();
            context.wow64_io_status_block.access([&](IO_STATUS_BLOCK<EmulatorTraits<Emu32>>& status_block) {
                status_block.Status = native_status.Status;
                status_block.Information = static_cast<EmulatorTraits<Emu32>::ULONG_PTR>(native_status.Information);
            });
        }

        return result;
    }

    struct io_device : ref_counted_object
    {
        io_device() = default;
        ~io_device() override = default;

        io_device(io_device&&) = default;
        io_device& operator=(io_device&&) = default;

        io_device(const io_device&) = delete;
        io_device& operator=(const io_device&) = delete;

        virtual NTSTATUS io_control(windows_emulator& win_emu, const io_device_context& context) = 0;

        virtual io_device_context prepare_io_context(const io_device_context& context) const
        {
            return context;
        }

        static void queue_io_completion(windows_emulator& win_emu, const io_device_context& context,
                                        std::optional<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_status = std::nullopt);

        virtual void release_references(process_context& process)
        {
            (void)process;
        }

        virtual bool cancel_io(windows_emulator& win_emu, uint64_t io_status_block, std::optional<uint32_t> issuing_thread_id = {})
        {
            (void)win_emu;
            (void)io_status_block;
            (void)issuing_thread_id;
            return false;
        }

        virtual void cleanup(windows_emulator& win_emu, const object_reference& self)
        {
            (void)self;
            this->cancel_io(win_emu, 0);
        }

        virtual bool has_pending_io(uint32_t issuing_thread_id) const
        {
            (void)issuing_thread_id;
            return false;
        }

        virtual void create(windows_emulator& win_emu, const io_device_creation_data& data)
        {
            (void)win_emu;
            (void)data;
        }

        // Before a restore unmaps the guest's memory, while the guest still maps what the device mapped into it.
        virtual void prepare_for_state_restore(windows_emulator& win_emu)
        {
            (void)win_emu;
        }

        virtual void restore_after_state_restore(windows_emulator& win_emu)
        {
            (void)win_emu;
        }

        // See process_context::move_absolute_deadlines.
        virtual void move_absolute_deadlines(const std::chrono::steady_clock::duration system_time_ahead)
        {
            (void)system_time_ahead;
        }

        virtual bool supports_serialization() const
        {
            return true;
        }

        // Runs before any emulator state is captured, so that work still writing guest memory can finish first.
        virtual void prepare_serialization(windows_emulator& win_emu)
        {
            (void)win_emu;
        }

        virtual bool suspends_at_frame_end() const
        {
            return false;
        }

        // A device that overrides work() has to return true: the scheduler calls work() only on those. It is read once,
        // when the device is created or restored, so it can't follow whether work is pending.
        virtual bool does_work() const
        {
            return false;
        }

        virtual void work(windows_emulator& win_emu)
        {
            (void)win_emu;
        }

        NTSTATUS execute_ioctl(windows_emulator& win_emu, const io_device_context& c);
    };

    struct stateless_device : io_device
    {
        void create(windows_emulator&, const io_device_creation_data&) final
        {
        }

        void serialize_object(utils::buffer_serializer&) const override
        {
        }

        void deserialize_object(utils::buffer_deserializer&) override
        {
        }
    };

    bool needs_32_bit_devices(const windows_emulator& win_emu);

    struct device_creation_context
    {
        bool is_32_bit{};
        std::shared_ptr<void> provider{};
    };

    using device_factory = std::unique_ptr<io_device> (*)(const device_creation_context& context);

    // Ordered built-in factories; aliases share a factory so the handler fuzzer can deduplicate them.
    const std::map<std::u16string_view, device_factory>& get_device_registry();

    using device_open_validator = NTSTATUS (*)(const device_creation_context& context);

    struct device_registration
    {
        std::u16string name{};
        device_factory factory{};
        bool dos_alias{};
        device_open_validator validate_open{};
        std::shared_ptr<void> lifetime{};
    };

    class device_registry
    {
      public:
        struct entry
        {
            device_factory factory{};
            bool dos_alias{};
            device_open_validator validate_open{};
            std::shared_ptr<void> lifetime{};
            bool external{};
        };

        explicit device_registry(std::vector<device_registration> registrations = {});
        const entry* find(std::u16string_view name) const;
        bool is_dos_alias(std::u16string_view name) const;

      private:
        std::map<std::u16string, entry, std::less<>> entries_{};
    };

    struct device_completion_association
    {
        object_reference completion_port{};
        uint64_t key{};

        void serialize(utils::buffer_serializer& buffer) const
        {
            buffer.write(this->completion_port);
            buffer.write(this->key);
        }

        void deserialize(utils::buffer_deserializer& buffer)
        {
            buffer.read(this->completion_port);
            buffer.read(this->key);
        }
    };

    NTSTATUS associate_completion_port(process_context& process, const emulator_thread* active_thread,
                                       std::optional<device_completion_association>& association, handle completion_port, uint64_t key);
    NTSTATUS replace_completion_port(process_context& process, const emulator_thread* active_thread,
                                     std::optional<device_completion_association>& association, handle completion_port, uint64_t key);
    void release_completion_association(process_context& process, std::optional<device_completion_association>& association);

    class io_device_container : public io_device
    {
      public:
        io_device_container() = default;

        io_device_container(std::u16string device, windows_emulator& win_emu, const io_device_creation_data& data);

        ACCESS_MASK granted_access{GENERIC_ALL};

        io_device_container duplicate(ACCESS_MASK access, bool inheritable) const;

        bool is_last_file_reference() const
        {
            return this->file_.use_count() == 1;
        }

        bool does_work() const final
        {
            this->assert_validity();
            return this->file_->does_work;
        }

        void work(windows_emulator& win_emu) final
        {
            this->assert_validity();
            this->file_->device->work(win_emu);
        }

        void prepare_for_state_restore(windows_emulator& win_emu) override;
        void restore_after_state_restore(windows_emulator& win_emu) override;
        bool supports_serialization() const override;
        void prepare_serialization(windows_emulator& win_emu) override;
        bool suspends_at_frame_end() const override;
        NTSTATUS io_control(windows_emulator& win_emu, const io_device_context& context) override;
        io_device_context prepare_io_context(const io_device_context& context) const override;
        bool cancel_io(windows_emulator& win_emu, uint64_t io_status_block, std::optional<uint32_t> issuing_thread_id = {}) override;
        void cleanup(windows_emulator& win_emu, const object_reference& self) override;
        bool has_pending_io(uint32_t issuing_thread_id) const override;
        NTSTATUS set_completion_association(process_context& process, const emulator_thread* active_thread, handle completion_port,
                                            uint64_t key);
        NTSTATUS replace_completion_association(process_context& process, const emulator_thread* active_thread, handle completion_port,
                                                uint64_t key);
        void set_completion_notification_flags(ULONG flags);
        void release_references(process_context& process) override;

        void serialize_object(utils::buffer_serializer& buffer) const override;
        void deserialize_object(utils::buffer_deserializer& buffer) override;

        template <typename T = io_device>
            requires(std::is_base_of_v<io_device, T> || std::is_same_v<io_device, T>)
        T* get_internal_device() const
        {
            this->assert_validity();
            auto* value = this->file_->device.get();
            return dynamic_cast<T*>(value);
        }

        std::u16string_view get_device_name() const
        {
            this->assert_validity();
            return this->device_name_;
        }

        std::u16string get_device_path() const
        {
            this->assert_validity();
            return u"\\Device\\" + this->device_name_;
        }

      private:
        bool is_32_bit_{};
        std::u16string device_name_{};

        struct file_state
        {
            std::shared_ptr<void> provider{};
            std::unique_ptr<io_device> device{};
            bool external{};
            bool does_work{};
            std::optional<device_completion_association> completion_association{};
            ULONG completion_notification_flags{};

            void create(const device_registry::entry& registration, device_creation_context context);
        };

        std::shared_ptr<file_state> file_{};

        void assert_validity() const
        {
            if (!this->file_ || !this->file_->device)
            {
                throw std::runtime_error("Device not created!");
            }
        }
    };

} // namespace sogen

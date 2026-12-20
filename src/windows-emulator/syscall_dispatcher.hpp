#pragma once

#include "process_context.hpp"

namespace sogen
{

    struct syscall_context;
    struct user_callback_result;
    using syscall_handler = void (*)(const syscall_context& c);

    struct syscall_handler_entry
    {
        syscall_handler handler{};
        std::string name{};
    };

    enum class dispatch_result
    {
        completed,
        new_callback,
        error
    };

    struct completion_state
    {
        virtual ~completion_state() = default;

        void serialize(utils::buffer_serializer& buffer) const
        {
            this->serialize_object(buffer);
        }

        void deserialize(utils::buffer_deserializer& buffer)
        {
            this->deserialize_object(buffer);
        }

      private:
        virtual void serialize_object(utils::buffer_serializer&) const
        {
        }

        virtual void deserialize_object(utils::buffer_deserializer&)
        {
        }
    };

    enum class window_activation_stage : uint8_t
    {
        idle,
        notify_child,
        deactivate_frame,
        deactivate,
        change_active_window,
        reorder,
        notify_application,
        activate_frame,
        activate,
        move_focus,
        kill_focus,
        set_focus,
    };

    struct window_activation_data
    {
        hwnd window{};
        hwnd previous_active{};
        hwnd previous_focus{};
        hwnd next_focus{};
        uint64_t reorder_window_pos{};
        window_activation_stage stage{};
        bool notifies_application{};

        void serialize(utils::buffer_serializer& buffer) const
        {
            buffer.write(this->window);
            buffer.write(this->previous_active);
            buffer.write(this->previous_focus);
            buffer.write(this->next_focus);
            buffer.write(this->reorder_window_pos);
            buffer.write(this->stage);
            buffer.write(this->notifies_application);
        }

        void deserialize(utils::buffer_deserializer& buffer)
        {
            buffer.read(this->window);
            buffer.read(this->previous_active);
            buffer.read(this->previous_focus);
            buffer.read(this->next_focus);
            buffer.read(this->reorder_window_pos);
            buffer.read(this->stage);
            buffer.read(this->notifies_application);
        }
    };

    struct window_show_data
    {
        hwnd handle{};
        emulator_stack_allocation window_pos_alloc{};
        emulator_stack_allocation activation_window_pos_alloc{};
        emulator_stack_allocation changed_window_pos_alloc{};
        std::vector<qmsg> message_queue{};
        uint64_t pending_window_pos_address{};
        hwnd pending_erase_window{};

        hdc erase_background_dc{};
        hwnd parent_erase_window{};
        hdc parent_erase_background_dc{};
        bool parent_erase_pending{};

        std::vector<hwnd> visible_descendants{};
        std::vector<qmsg> descendant_message_queue{};
        hdc descendant_erase_background_dc{};

        window_activation_data activation{};
        std::optional<size_t> activation_queue_size{};
        std::optional<LONG> show_command_after_activation{};

        void serialize(utils::buffer_serializer& buffer) const
        {
            buffer.write(this->handle);
            buffer.write(this->window_pos_alloc);
            buffer.write(this->activation_window_pos_alloc);
            buffer.write(this->changed_window_pos_alloc);
            buffer.write_vector(this->message_queue);
            buffer.write(this->pending_window_pos_address);
            buffer.write(this->pending_erase_window);
            buffer.write(this->erase_background_dc);
            buffer.write(this->parent_erase_window);
            buffer.write(this->parent_erase_background_dc);
            buffer.write(this->parent_erase_pending);
            buffer.write_vector(this->visible_descendants);
            buffer.write_vector(this->descendant_message_queue);
            buffer.write(this->descendant_erase_background_dc);
            this->activation.serialize(buffer);
            buffer.write_optional(this->activation_queue_size);
            buffer.write_optional(this->show_command_after_activation);
        }

        void deserialize(utils::buffer_deserializer& buffer)
        {
            buffer.read(this->handle);
            buffer.read(this->window_pos_alloc);
            buffer.read(this->activation_window_pos_alloc);
            buffer.read(this->changed_window_pos_alloc);
            buffer.read_vector(this->message_queue);
            buffer.read(this->pending_window_pos_address);
            buffer.read(this->pending_erase_window);
            buffer.read(this->erase_background_dc);
            buffer.read(this->parent_erase_window);
            buffer.read(this->parent_erase_background_dc);
            buffer.read(this->parent_erase_pending);
            buffer.read_vector(this->visible_descendants);
            buffer.read_vector(this->descendant_message_queue);
            buffer.read(this->descendant_erase_background_dc);
            this->activation.deserialize(buffer);
            buffer.read_optional(this->activation_queue_size);
            buffer.read_optional(this->show_command_after_activation);
        }
    };

    enum class window_create_phase : uint8_t
    {
        cbt_create,
        creation_messages,
        min_max_info,
    };

    struct window_create_state : completion_state
    {
        hwnd handle{};
        hwnd parent_handle{};
        window_create_phase phase{window_create_phase::cbt_create};

        emulator_stack_allocation min_max_info_alloc{};
        emulator_stack_allocation window_rect_alloc{};
        emulator_stack_allocation create_struct_alloc{};
        std::vector<uint64_t> converted_create_struct_text{};
        std::vector<qmsg> message_queue{};
        window_show_data show_data{};
        int requested_width{};
        int requested_height{};
        std::optional<uint8_t> show_command{};

      private:
        void serialize_object(utils::buffer_serializer& buffer) const override
        {
            buffer.write(this->handle);
            buffer.write(this->parent_handle);
            buffer.write(this->phase);

            buffer.write(this->min_max_info_alloc);
            buffer.write(this->window_rect_alloc);
            buffer.write(this->create_struct_alloc);
            buffer.write_vector(this->converted_create_struct_text);
            buffer.write_vector(this->message_queue);
            this->show_data.serialize(buffer);
            buffer.write(this->requested_width);
            buffer.write(this->requested_height);
            buffer.write_optional(this->show_command);
        }

        void deserialize_object(utils::buffer_deserializer& buffer) override
        {
            buffer.read(this->handle);
            buffer.read(this->parent_handle);
            buffer.read(this->phase);

            buffer.read(this->min_max_info_alloc);
            buffer.read(this->window_rect_alloc);
            buffer.read(this->create_struct_alloc);
            buffer.read_vector(this->converted_create_struct_text);
            buffer.read_vector(this->message_queue);
            this->show_data.deserialize(buffer);
            buffer.read(this->requested_width);
            buffer.read(this->requested_height);
            buffer.read_optional(this->show_command);
        }
    };

    enum class window_destroy_phase : uint8_t
    {
        messages,
        children,
        nc_destroy,
        finalize
    };

    struct window_destroy_frame
    {
        hwnd handle{};
        hwnd parent_notify_handle{};
        emulator_stack_allocation window_pos_alloc{};
        emulator_stack_allocation changed_window_pos_alloc{};
        std::vector<qmsg> message_queue{};
        window_destroy_phase phase{window_destroy_phase::messages};
        bool unlink_pending{true};
        bool is_direct_target{};
        bool owned_windows_pending{};
        uint64_t pending_window_pos_address{};

        void serialize(utils::buffer_serializer& buffer) const
        {
            buffer.write(this->handle);
            buffer.write(this->parent_notify_handle);
            buffer.write(this->window_pos_alloc);
            buffer.write(this->changed_window_pos_alloc);
            buffer.write_vector(this->message_queue);
            buffer.write(this->phase);
            buffer.write(this->unlink_pending);
            buffer.write(this->is_direct_target);
            buffer.write(this->owned_windows_pending);
            buffer.write(this->pending_window_pos_address);
        }

        void deserialize(utils::buffer_deserializer& buffer)
        {
            buffer.read(this->handle);
            buffer.read(this->parent_notify_handle);
            buffer.read(this->window_pos_alloc);
            buffer.read(this->changed_window_pos_alloc);
            buffer.read_vector(this->message_queue);
            buffer.read(this->phase);
            buffer.read(this->unlink_pending);
            buffer.read(this->is_direct_target);
            buffer.read(this->owned_windows_pending);
            buffer.read(this->pending_window_pos_address);
        }
    };

    struct window_destroy_data
    {
        std::vector<window_destroy_frame> frames{};
        std::vector<window_destroy_frame> nc_destroy_frames{};
        uint32_t nc_destroy_index{};

        void serialize(utils::buffer_serializer& buffer) const
        {
            buffer.write_vector(this->frames);
            buffer.write_vector(this->nc_destroy_frames);
            buffer.write(this->nc_destroy_index);
        }

        void deserialize(utils::buffer_deserializer& buffer)
        {
            buffer.read_vector(this->frames);
            buffer.read_vector(this->nc_destroy_frames);
            buffer.read(this->nc_destroy_index);
        }
    };

    struct window_destroy_state : completion_state
    {
        window_destroy_data destruction{};

      private:
        void serialize_object(utils::buffer_serializer& buffer) const override
        {
            this->destruction.serialize(buffer);
        }

        void deserialize_object(utils::buffer_deserializer& buffer) override
        {
            this->destruction.deserialize(buffer);
        }
    };

    struct window_show_state : completion_state
    {
        bool was_visible{};
        window_show_data data{};

      private:
        void serialize_object(utils::buffer_serializer& buffer) const override
        {
            buffer.write(this->was_visible);
            this->data.serialize(buffer);
        }

        void deserialize_object(utils::buffer_deserializer& buffer) override
        {
            buffer.read(this->was_visible);
            this->data.deserialize(buffer);
        }
    };

    struct window_position_state : completion_state
    {
        emulator_stack_allocation window_pos_alloc{};
        emulator_stack_allocation changed_window_pos_alloc{};
        std::vector<qmsg> message_queue{};
        bool position_applied{};
        hwnd activation_window{};
        window_activation_data activation{};

      private:
        void serialize_object(utils::buffer_serializer& buffer) const override
        {
            buffer.write(this->window_pos_alloc);
            buffer.write(this->changed_window_pos_alloc);
            buffer.write_vector(this->message_queue);
            buffer.write(this->position_applied);
            buffer.write(this->activation_window);
            this->activation.serialize(buffer);
        }

        void deserialize_object(utils::buffer_deserializer& buffer) override
        {
            buffer.read(this->window_pos_alloc);
            buffer.read(this->changed_window_pos_alloc);
            buffer.read_vector(this->message_queue);
            buffer.read(this->position_applied);
            buffer.read(this->activation_window);
            this->activation.deserialize(buffer);
        }
    };

    struct deferred_window_position_state : completion_state
    {
        std::vector<EMU_WINDOWPOS> positions{};
        size_t next_position{};
        emulator_stack_allocation window_pos_alloc{};
        std::vector<window_position_state> changes{};
        size_t next_change{};
        hwnd activation_window{};
        window_activation_data activation{};

      private:
        void serialize_object(utils::buffer_serializer& buffer) const override
        {
            buffer.write_vector(this->positions);
            buffer.write(this->next_position);
            buffer.write(this->window_pos_alloc);
            buffer.write_vector(this->changes);
            buffer.write(this->next_change);
            buffer.write(this->activation_window);
            this->activation.serialize(buffer);
        }

        void deserialize_object(utils::buffer_deserializer& buffer) override
        {
            buffer.read_vector(this->positions);
            buffer.read(this->next_position);
            buffer.read(this->window_pos_alloc);
            buffer.read_vector(this->changes);
            buffer.read(this->next_change);
            buffer.read(this->activation_window);
            this->activation.deserialize(buffer);
        }
    };

    struct window_style_change_state : completion_state
    {
        emulator_stack_allocation style_alloc{};
        uint32_t old_style{};
        bool style_applied{};

      private:
        void serialize_object(utils::buffer_serializer& buffer) const override
        {
            buffer.write(this->style_alloc);
            buffer.write(this->old_style);
            buffer.write(this->style_applied);
        }

        void deserialize_object(utils::buffer_deserializer& buffer) override
        {
            buffer.read(this->style_alloc);
            buffer.read(this->old_style);
            buffer.read(this->style_applied);
        }
    };

    struct message_call_state : completion_state
    {
        hwnd window{};
        UINT message{};
        uint64_t scratch_text{}; // guest buffer holding a re-encoded text payload; freed on completion
        bool dispatching_result_callback{};
        bool dispatching_nested_send{};
        bool destroying_window{};
        window_destroy_data destruction{};
        emulator_stack_allocation min_max_info_alloc{};
        uint64_t result_info{};

      private:
        void serialize_object(utils::buffer_serializer& buffer) const override
        {
            buffer.write(this->window);
            buffer.write(this->message);
            buffer.write(this->scratch_text);
            buffer.write(this->dispatching_result_callback);
            buffer.write(this->dispatching_nested_send);
            buffer.write(this->destroying_window);
            this->destruction.serialize(buffer);
            buffer.write(this->min_max_info_alloc);
            buffer.write(this->result_info);
        }

        void deserialize_object(utils::buffer_deserializer& buffer) override
        {
            buffer.read(this->window);
            buffer.read(this->message);
            buffer.read(this->scratch_text);
            buffer.read(this->dispatching_result_callback);
            buffer.read(this->dispatching_nested_send);
            buffer.read(this->destroying_window);
            this->destruction.deserialize(buffer);
            buffer.read(this->min_max_info_alloc);
            buffer.read(this->result_info);
        }
    };

    struct foreground_activation_state : completion_state
    {
        enum class phase : uint8_t
        {
            deactivate_window,
            change_foreground,
            activate_application,
            activate_frame,
            activate_window,
            change_focus,
            notify_focus,
            done,
        };

        hwnd target{};
        hwnd previous{};
        hwnd previous_focus{};
        std::vector<hwnd> app_windows{};
        phase next{};

      private:
        void serialize_object(utils::buffer_serializer& buffer) const override
        {
            buffer.write(this->target);
            buffer.write(this->previous);
            buffer.write(this->previous_focus);
            buffer.write(this->app_windows);
            buffer.write(this->next);
        }

        void deserialize_object(utils::buffer_deserializer& buffer) override
        {
            buffer.read(this->target);
            buffer.read(this->previous);
            buffer.read(this->previous_focus);
            buffer.read(this->app_windows);
            buffer.read(this->next);
        }
    };

    struct focus_change_state : completion_state
    {
        uint64_t previous{};
        uint64_t next{};
        bool kill_focus_sent{};
        bool set_focus_sent{};

      private:
        void serialize_object(utils::buffer_serializer& buffer) const override
        {
            buffer.write(this->previous);
            buffer.write(this->next);
            buffer.write(this->kill_focus_sent);
            buffer.write(this->set_focus_sent);
        }

        void deserialize_object(utils::buffer_deserializer& buffer) override
        {
            buffer.read(this->previous);
            buffer.read(this->next);
            buffer.read(this->kill_focus_sent);
            buffer.read(this->set_focus_sent);
        }
    };

    struct window_update_state : completion_state
    {
        // Window handles still to be painted (WM_PAINT), back() is dispatched next.
        std::vector<uint64_t> pending{};

      private:
        void serialize_object(utils::buffer_serializer& buffer) const override
        {
            buffer.write_vector(this->pending);
        }

        void deserialize_object(utils::buffer_deserializer& buffer) override
        {
            buffer.read_vector(this->pending);
        }
    };

    enum class message_retrieval_callback : uint8_t
    {
        get_message_hook,
        sent_message,
    };

    struct message_retrieval_state : completion_state
    {
        message_retrieval_callback callback{};
        msg message{};

      private:
        void serialize_object(utils::buffer_serializer& buffer) const override
        {
            buffer.write(this->callback);
            buffer.write(this->message);
        }

        void deserialize_object(utils::buffer_deserializer& buffer) override
        {
            buffer.read(this->callback);
            buffer.read(this->message);
        }
    };

    struct hook_call_state : completion_state
    {
        int hook_id{};
        std::vector<uint64_t> converted_text{};

      private:
        void serialize_object(utils::buffer_serializer& buffer) const override
        {
            buffer.write(this->hook_id);
            buffer.write_vector(this->converted_text);
        }

        void deserialize_object(utils::buffer_deserializer& buffer) override
        {
            buffer.read(this->hook_id);
            buffer.read_vector(this->converted_text);
        }
    };

    class windows_emulator;
    struct vcpu_context;

    class syscall_dispatcher
    {
      public:
        syscall_dispatcher() = default;
        syscall_dispatcher(const exported_symbols& ntdll_exports, std::span<const std::byte> ntdll_data,
                           const exported_symbols& win32u_exports, std::span<const std::byte> win32u_data);

        void dispatch(windows_emulator& win_emu, vcpu_context& vcpu);
        static void dispatch_callback(windows_emulator& win_emu, std::string& syscall_name);
        dispatch_result dispatch_completion(windows_emulator& win_emu, vcpu_context& vcpu, callback_id callback_id,
                                            completion_state* completion_state, const user_callback_result& callback_result,
                                            uint64_t trap_stack_pointer);

        void serialize(utils::buffer_serializer& buffer) const;
        void deserialize(utils::buffer_deserializer& buffer);

        void setup(const exported_symbols& ntdll_exports, std::span<const std::byte> ntdll_data, const exported_symbols& win32u_exports,
                   std::span<const std::byte> win32u_data, const arch_syscall_abi& abi = x86_64_syscall_abi_instance());

        std::string get_syscall_name(const uint64_t id)
        {
            return this->handlers_.at(id).name;
        }

        static std::unique_ptr<completion_state> create_completion_state(callback_id id)
        {
            const auto& factories = completion_state_factories();
            if (auto it = factories.find(id); it != factories.end())
            {
                return it->second();
            }
            return {};
        }

      private:
        std::map<uint64_t, syscall_handler_entry> handlers_{};
        std::map<callback_id, syscall_handler> completion_handlers_;

        static std::map<callback_id, std::function<std::unique_ptr<completion_state>()>>& completion_state_factories()
        {
            static std::map<callback_id, std::function<std::unique_ptr<completion_state>()>> factories{};
            return factories;
        }

        static void add_handlers(std::map<std::string, syscall_handler>& handler_mapping);
        void add_handlers();
        void add_callbacks();
    };

} // namespace sogen

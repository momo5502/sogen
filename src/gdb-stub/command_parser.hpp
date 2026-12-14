#pragma once
#include <CLI/CLI.hpp>
#include <utils/function.hpp>

namespace sogen::gdb_stub
{
    using cleanup_callback = std::function<void()>;
    using immediate_output_callback = std::function<void(const std::string_view)>;

    class command_parser
    {
      public:
        explicit command_parser(std::string description);

        command_parser(command_parser&&) = delete;
        command_parser(const command_parser&) = delete;
        command_parser& operator=(command_parser&&) = delete;
        command_parser& operator=(const command_parser&) = delete;

        CLI::App& get_parser()
        {
            return parser_;
        }

        const std::string& get_output() const
        {
            return output_;
        }

        void parse(std::string_view command_line);
        // add text to the output of a command execution
        void append_output(std::string_view text);
        // send text directly to the debugger without waiting for the command to complete
        void print_immediate_text(std::string_view text);
        void set_immediate_output_callback(immediate_output_callback output);

        utils::callback_list<void()> on_state_cleanup{};

      private:
        void clear_state();
        void error_msg(const std::exception& e);

        immediate_output_callback immediate_output_{};

        CLI::App parser_{};
        std::string output_{};
        std::vector<std::string> command_{};
    };
}

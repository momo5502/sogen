#include "command_parser.hpp"
#include <forward_list>

namespace sogen::gdb_stub
{
    namespace
    {
        class custom_formatter final : public CLI::Formatter
        {
          public:
            std::string make_description(const CLI::App* app) const override
            {
                const auto [short_desc, full_desc] = split_description(app->get_description());
                if (!full_desc.empty())
                {
                    return full_desc;
                }

                if (!short_desc.empty())
                {
                    return short_desc;
                }

                return {};
            }

            static std::string get_path(const CLI::App* app)
            {
                std::forward_list<std::string> list;
                const auto* p = app;

                while (p)
                {
                    if (const auto& name = p->get_name(); name.empty())
                    {
                        break;
                    }

                    list.push_front(p->get_name());
                    p = p->get_parent();
                }

                return CLI::detail::join(list, " ");
            }

            std::string make_help(const CLI::App* app, std::string, CLI::AppFormatMode) const override
            {
                std::ostringstream out;

                const auto bare_help = app->get_parent() == nullptr;
                if (!bare_help)
                {
                    out << app->get_name();

                    if (const auto& aliases = app->get_aliases(); !aliases.empty())
                    {
                        out << ", " << CLI::detail::join(aliases, ", ");
                    }

                    out << "\n";
                }

                if (const auto desc = make_description(app); !desc.empty())
                {
                    CLI::detail::streamOutAsParagraph(out, desc, get_description_paragraph_width());
                    out << "\n";
                }

                out << "\n";

                const auto subcommands = get_sorted_subcommands(app);
                const auto is_group = !subcommands.empty();
                const auto command_path = get_path(app);

                if (is_group)
                {
                    if (bare_help)
                    {
                        out << "List of commands:\n\n";
                    }
                    else
                    {
                        out << "List of \"" << app->get_name() << "\" subcommands:\n\n";
                    }

                    for (const CLI::App* sub : subcommands)
                    {
                        const auto [short_description, ignored] = split_description(sub->get_description());

                        out << sub->get_name();

                        if (!short_description.empty())
                        {
                            out << " -- " << short_description << '\n';
                        }
                        else
                        {
                            out << "\n";
                        }
                    }
                }
                else
                {
                    if (!bare_help)
                    {
                        auto usage = make_usage(app, "  " + command_path);
                        if (usage.ends_with("\n\n"))
                        {
                            usage.pop_back();
                        }
                        out << "Usage:" << usage;
                    }

                    out << make_positionals(app);
                    out << make_groups(app, CLI::AppFormatMode::Normal);
                }

                CLI::detail::streamOutAsParagraph(out, make_footer(app), get_description_paragraph_width());

                if (is_group)
                {
                    if (bare_help)
                    {
                        out << "\nType \"help\" followed by command name for full documentation\n";
                    }
                    else
                    {
                        out << "\nType \"help " << command_path << "\" followed by subcommand name for full documentation\n";
                    }
                }
                return out.str();
            }

          private:
            static std::pair<std::string, std::string> split_description(const std::string& description)
            {
                const auto pos = description.find('\n');
                if (pos == std::string::npos)
                {
                    return {description, {}};
                }

                return {description.substr(0, pos), description.substr(pos + 1)};
            }

            static std::vector<const CLI::App*> get_sorted_subcommands(const CLI::App* app)
            {
                auto commands = app->get_subcommands([](const CLI::App* sub) { //
                    return !sub->get_name().empty() && !sub->get_disabled() && sub->get_name() != "help";
                });

                std::ranges::sort(commands, [](const CLI::App* lhs, const CLI::App* rhs) { //
                    return lhs->get_name() < rhs->get_name();
                });

                return commands;
            }
        };
    }

    command_parser::command_parser(std::string description)
        : parser_(std::move(description))
    {
        parser_.require_subcommand(1);
        parser_.allow_extras(false);
        parser_.set_help_flag();
        parser_.formatter(std::make_shared<custom_formatter>());

        auto* help_command = parser_.add_subcommand("help", "Show help");
        help_command->alias("?");
        help_command->allow_extras(false);
        help_command->add_option("command", command_, "Show help for the command");
        help_command->callback([this]() {
            try
            {
                CLI::App* subcmd = &parser_;
                parser_.clear();

                for (const auto& command : command_)
                {
                    subcmd = subcmd->get_subcommand(command);
                }

                output_.append(subcmd->help());
            }
            catch (const std::exception& e)
            {
                error_msg(e);
            }
        });
    }

    void command_parser::append_output(std::string_view text)
    {
        output_.append(text);
    }

    void command_parser::set_immediate_output_callback(immediate_output_callback output)
    {
        immediate_output_.swap(output);
    }

    void command_parser::print_immediate_text(std::string_view text)
    {
        if (immediate_output_)
        {
            immediate_output_(text);
        }
    }

    void command_parser::clear_state()
    {
        parser_.clear();
        output_.clear();
        command_.clear();
        on_state_cleanup();
    }

    void command_parser::error_msg(const std::exception& e)
    {
        output_.append(e.what());
        output_.append(". Try \"help\"\n");
    }

    void command_parser::parse(std::string_view command_line)
    {
        try
        {
            clear_state();
            parser_.parse(std::string{command_line});
        }
        catch (const std::exception& e)
        {
            error_msg(e);
        }
    }
}

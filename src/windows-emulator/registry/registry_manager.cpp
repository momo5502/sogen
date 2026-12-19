#include "../std_include.hpp"
#include "registry_manager.hpp"
#include "registry_utils.hpp"

#include <serialization_helper.hpp>

#include "hive_parser.hpp"

namespace sogen
{

    namespace
    {
        constexpr size_t max_lookup_cache_entries = 4096;

        bool is_subpath(const utils::path_key& root, const utils::path_key& p)
        {
            auto root_it = root.get().begin();
            auto p_it = p.get().begin();

            for (; root_it != root.get().end(); ++root_it, ++p_it)
            {
                if (p_it == p.get().end() || *root_it != *p_it)
                {
                    return false;
                }
            }

            return true;
        }

        void register_hive(registry_manager::hive_map& hives, const utils::path_key& key, const std::filesystem::path& file)
        {
            hives[key] = std::make_unique<hive_parser>(file);
        }

        void register_optional_hive(registry_manager::hive_map& hives, const utils::path_key& key, const std::filesystem::path& file)
        {
            if (!std::filesystem::is_regular_file(file))
            {
                return;
            }

            hives[key] = std::make_unique<hive_parser>(file);
        }

        std::pair<utils::path_key, bool> perform_path_substitution(const std::map<utils::path_key, utils::path_key>& path_mapping,
                                                                   utils::path_key path)
        {
            std::filesystem::path prefix{};
            for (const auto& component : path.get())
            {
                prefix /= component;
                const auto mapping = path_mapping.find(utils::path_key{prefix});
                if (mapping != path_mapping.end())
                {
                    if (path == mapping->first)
                    {
                        return {mapping->second, true};
                    }

                    return {mapping->second.get() / path.get().lexically_relative(prefix), true};
                }
            }

            return {std::move(path), false};
        }

        // lexically_relative names a hive's own root ".", which no sub key of the hive matches.
        utils::path_key path_below_hive(const utils::path_key& key, const utils::path_key& hive)
        {
            return key == hive ? utils::path_key{} : utils::path_key{key.get().lexically_relative(hive.get())};
        }

        // path_key splits a key path at '/' as well as '\'.
        std::optional<std::vector<std::u16string_view>> split_plain_key_path(const std::u16string_view path)
        {
            if (path.empty() || path.find(u':') != std::u16string_view::npos)
            {
                return std::nullopt;
            }

            std::vector<std::u16string_view> parts{};
            for (size_t start = 0;;)
            {
                const auto end = std::min(path.find_first_of(u"\\/", start), path.size());
                const auto part = path.substr(start, end - start);
                if (part.empty() || part == u"." || part == u"..")
                {
                    return std::nullopt;
                }

                parts.push_back(part);
                if (end == path.size())
                {
                    return parts;
                }

                start = end + 1;
            }
        }
    }

    registry_manager::registry_manager() = default;
    registry_manager::~registry_manager() = default;
    registry_manager::registry_manager(registry_manager&&) noexcept = default;
    registry_manager& registry_manager::operator=(registry_manager&&) noexcept = default;

    registry_manager::registry_manager(const std::filesystem::path& hive_path)
        : hive_path_(std::filesystem::absolute(hive_path))
    {
        this->setup();
    }

    void registry_manager::setup()
    {
        this->path_mapping_.clear();
        this->overlay_values_.clear();
        this->key_generations_.clear();
        this->normalized_paths_.clear();
        this->backing_keys_.clear();
        this->hives_.clear();

        const std::filesystem::path root = R"(\registry)";
        const std::filesystem::path machine = root / "machine";
        const std::filesystem::path user = root / "user";

        register_hive(this->hives_, machine / "system", this->hive_path_ / "SYSTEM");
        register_hive(this->hives_, machine / "software", this->hive_path_ / "SOFTWARE");
        register_optional_hive(this->hives_, machine / "hardware", this->hive_path_ / "HARDWARE");

        // SYSTEM-only hives that applications cannot open. Newer Windows builds refuse REG SAVE for them,
        // even from SYSTEM, so a root grabbed there has none.
        register_optional_hive(this->hives_, machine / "security", this->hive_path_ / "SECURITY");
        register_optional_hive(this->hives_, machine / "sam", this->hive_path_ / "SAM");

        register_hive(this->hives_, root / "user", this->hive_path_ / "NTUSER.DAT");

        this->add_path_mapping(user / registry_utils::get_user_sid_string(*this), user);
        this->add_path_mapping(user / ".Default", user);

        this->add_path_mapping(machine / "system" / "CurrentControlSet", machine / "system" / "ControlSet001");
        this->add_path_mapping(machine / "system" / "ControlSet001" / "Control" / "ComputerName" / "ActiveComputerName",
                               machine / "system" / "ControlSet001" / "Control" / "ComputerName" / "ComputerName");

        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Classes", machine / "SOFTWARE" / "Classes" / "Wow6432Node");
        this->add_path_mapping(machine / "SOFTWARE" / "Classes" / "Wow6432Node" / "AppID", machine / "SOFTWARE" / "Classes" / "AppID");
        this->add_path_mapping(machine / "SOFTWARE" / "Classes" / "Wow6432Node" / "PROTOCOLS",
                               machine / "SOFTWARE" / "Classes" / "PROTOCOLS");
        this->add_path_mapping(machine / "SOFTWARE" / "Classes" / "Wow6432Node" / "TypeLib", machine / "SOFTWARE" / "Classes" / "TypeLib");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Clients", machine / "SOFTWARE" / "Clients");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "Cellular",
                               machine / "SOFTWARE" / "Microsoft" / "Cellular");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "COM3", machine / "SOFTWARE" / "Microsoft" / "COM3");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "Cryptography" / "Calais" / "Current",
                               machine / "SOFTWARE" / "Microsoft" / "Cryptography" / "Calais" / "Current");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "Cryptography" / "Calais" / "Readers",
                               machine / "SOFTWARE" / "Microsoft" / "Cryptography" / "Calais" / "Readers");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "Cryptography" / "Services",
                               machine / "SOFTWARE" / "Microsoft" / "Cryptography" / "Services");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "CTF" / "SystemShared",
                               machine / "SOFTWARE" / "Microsoft" / "CTF" / "SystemShared");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "CTF" / "TIP",
                               machine / "SOFTWARE" / "Microsoft" / "CTF" / "TIP");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "DeviceReg",
                               machine / "SOFTWARE" / "Microsoft" / "DeviceReg");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "DFS", machine / "SOFTWARE" / "Microsoft" / "DFS");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "Driver Signing",
                               machine / "SOFTWARE" / "Microsoft" / "Driver Signing");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "EnterpriseCertificates",
                               machine / "SOFTWARE" / "Microsoft" / "EnterpriseCertificates");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "EventSystem",
                               machine / "SOFTWARE" / "Microsoft" / "EventSystem");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "FingerKB",
                               machine / "SOFTWARE" / "Microsoft" / "FingerKB");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "FuzzyDS",
                               machine / "SOFTWARE" / "Microsoft" / "FuzzyDS");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "Input", machine / "SOFTWARE" / "Microsoft" / "Input");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "LanguageOverlay",
                               machine / "SOFTWARE" / "Microsoft" / "LanguageOverlay");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "Messaging",
                               machine / "SOFTWARE" / "Microsoft" / "Messaging");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "MSMQ", machine / "SOFTWARE" / "Microsoft" / "MSMQ");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "MTF", machine / "SOFTWARE" / "Microsoft" / "MTF");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "MTFFuzzyFactors",
                               machine / "SOFTWARE" / "Microsoft" / "MTFFuzzyFactors");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "MTFInputType",
                               machine / "SOFTWARE" / "Microsoft" / "MTFInputType");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "MTFKeyboardMappings",
                               machine / "SOFTWARE" / "Microsoft" / "MTFKeyboardMappings");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "Non-Driver Signing",
                               machine / "SOFTWARE" / "Microsoft" / "Non-Driver Signing");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "Notepad" / "DefaultFonts",
                               machine / "SOFTWARE" / "Microsoft" / "Notepad" / "DefaultFonts");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "Ole", machine / "SOFTWARE" / "Microsoft" / "Ole");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "Phone", machine / "SOFTWARE" / "Microsoft" / "Phone");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "Pim", machine / "SOFTWARE" / "Microsoft" / "Pim");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "Poom", machine / "SOFTWARE" / "Microsoft" / "Poom");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "Ras", machine / "SOFTWARE" / "Microsoft" / "Ras");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "Rpc", machine / "SOFTWARE" / "Microsoft" / "Rpc");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "SecurityManager",
                               machine / "SOFTWARE" / "Microsoft" / "SecurityManager");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "Semgr", machine / "SOFTWARE" / "Microsoft" / "Semgr");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "Shell", machine / "SOFTWARE" / "Microsoft" / "Shell");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "Software" / "Microsoft" / "Shared Tools" / "Msinfo",
                               machine / "SOFTWARE" / "Microsoft" / "Software" / "Microsoft" / "Shared Tools" / "Msinfo");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "SystemCertificates",
                               machine / "SOFTWARE" / "Microsoft" / "SystemCertificates");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "TermServLicensing",
                               machine / "SOFTWARE" / "Microsoft" / "TermServLicensing");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "Transaction Server",
                               machine / "SOFTWARE" / "Microsoft" / "Transaction Server");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "Unified Store",
                               machine / "SOFTWARE" / "Microsoft" / "Unified Store");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "UserData",
                               machine / "SOFTWARE" / "Microsoft" / "UserData");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "Windows NT" / "CurrentVersion" / "Console",
                               machine / "SOFTWARE" / "Microsoft" / "Windows NT" / "CurrentVersion" / "Console");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "Windows NT" / "CurrentVersion" / "Containers",
                               machine / "SOFTWARE" / "Microsoft" / "Windows NT" / "CurrentVersion" / "Containers");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "Windows NT" / "CurrentVersion" / "FontDPI",
                               machine / "SOFTWARE" / "Microsoft" / "Windows NT" / "CurrentVersion" / "FontDPI");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "Windows NT" / "CurrentVersion" / "FontLink",
                               machine / "SOFTWARE" / "Microsoft" / "Windows NT" / "CurrentVersion" / "FontLink");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "Windows NT" / "CurrentVersion" / "FontMapper",
                               machine / "SOFTWARE" / "Microsoft" / "Windows NT" / "CurrentVersion" / "FontMapper");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "Windows NT" / "CurrentVersion" / "Fonts",
                               machine / "SOFTWARE" / "Microsoft" / "Windows NT" / "CurrentVersion" / "Fonts");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "Windows NT" / "CurrentVersion" / "FontSubstitutes",
                               machine / "SOFTWARE" / "Microsoft" / "Windows NT" / "CurrentVersion" / "FontSubstitutes");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "Windows NT" / "CurrentVersion" / "GRE_Initialize",
                               machine / "SOFTWARE" / "Microsoft" / "Windows NT" / "CurrentVersion" / "GRE_Initialize");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "Windows NT" / "CurrentVersion" /
                                   "Image File Execution Options",
                               machine / "SOFTWARE" / "Microsoft" / "Windows NT" / "CurrentVersion" / "Image File Execution Options");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "Windows NT" / "CurrentVersion" / "LanguagePack",
                               machine / "SOFTWARE" / "Microsoft" / "Windows NT" / "CurrentVersion" / "LanguagePack");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "Windows NT" / "CurrentVersion" / "NetworkCards",
                               machine / "SOFTWARE" / "Microsoft" / "Windows NT" / "CurrentVersion" / "NetworkCards");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "Windows NT" / "CurrentVersion" / "Perflib",
                               machine / "SOFTWARE" / "Microsoft" / "Windows NT" / "CurrentVersion" / "Perflib");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "Windows NT" / "CurrentVersion" / "Ports",
                               machine / "SOFTWARE" / "Microsoft" / "Windows NT" / "CurrentVersion" / "Ports");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "Windows NT" / "CurrentVersion" / "Print",
                               machine / "SOFTWARE" / "Microsoft" / "Windows NT" / "CurrentVersion" / "Print");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "Windows NT" / "CurrentVersion" / "ProfileList",
                               machine / "SOFTWARE" / "Microsoft" / "Windows NT" / "CurrentVersion" / "ProfileList");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "Windows NT" / "CurrentVersion" / "Time Zones",
                               machine / "SOFTWARE" / "Microsoft" / "Windows NT" / "CurrentVersion" / "Time Zones");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "Windows NT" / "CurrentVersion" / "Virtualization" /
                                   "HvSocket",
                               machine / "SOFTWARE" / "Microsoft" / "Windows NT" / "CurrentVersion" / "Virtualization" / "HvSocket");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "Windows Search",
                               machine / "SOFTWARE" / "Microsoft" / "Windows Search");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "Windows" / "CurrentVersion" / "App Paths",
                               machine / "SOFTWARE" / "Microsoft" / "Windows" / "CurrentVersion" / "App Paths");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "Windows" / "CurrentVersion" / "Control Panel" /
                                   "Cursors" / "Schemes",
                               machine / "SOFTWARE" / "Microsoft" / "Windows" / "CurrentVersion" / "Control Panel" / "Cursors" / "Schemes");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "Windows" / "CurrentVersion" / "Control Panel" /
                                   "Theme",
                               machine / "SOFTWARE" / "Microsoft" / "Windows" / "CurrentVersion" / "Control Panel" / "Theme");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "Windows" / "CurrentVersion" / "Control Panel" /
                                   "ThemeVolatile",
                               machine / "SOFTWARE" / "Microsoft" / "Windows" / "CurrentVersion" / "Control Panel" / "ThemeVolatile");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "Windows" / "CurrentVersion" / "Explorer" /
                                   "AutoplayHandlers",
                               machine / "SOFTWARE" / "Microsoft" / "Windows" / "CurrentVersion" / "Explorer" / "AutoplayHandlers");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "Windows" / "CurrentVersion" / "Explorer" /
                                   "DriveIcons",
                               machine / "SOFTWARE" / "Microsoft" / "Windows" / "CurrentVersion" / "Explorer" / "DriveIcons");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "Windows" / "CurrentVersion" / "Explorer" / "KindMap",
                               machine / "SOFTWARE" / "Microsoft" / "Windows" / "CurrentVersion" / "Explorer" / "KindMap");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "Windows" / "CurrentVersion" / "Group Policy",
                               machine / "SOFTWARE" / "Microsoft" / "Windows" / "CurrentVersion" / "Group Policy");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "Windows" / "CurrentVersion" / "Parental Controls",
                               machine / "SOFTWARE" / "Microsoft" / "Windows" / "CurrentVersion" / "Parental Controls");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "Windows" / "CurrentVersion" / "Policies",
                               machine / "SOFTWARE" / "Microsoft" / "Windows" / "CurrentVersion" / "Policies");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "Windows" / "CurrentVersion" / "PreviewHandlers",
                               machine / "SOFTWARE" / "Microsoft" / "Windows" / "CurrentVersion" / "PreviewHandlers");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "Windows" / "CurrentVersion" / "Setup",
                               machine / "SOFTWARE" / "Microsoft" / "Windows" / "CurrentVersion" / "Setup");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "Windows" / "CurrentVersion" / "Telephony" /
                                   "Locations",
                               machine / "SOFTWARE" / "Microsoft" / "Windows" / "CurrentVersion" / "Telephony" / "Locations");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Microsoft" / "XAML", machine / "SOFTWARE" / "Microsoft" / "XAML");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "Policies", machine / "SOFTWARE" / "Policies");
        this->add_path_mapping(machine / "SOFTWARE" / "Wow6432Node" / "RegisteredApplications",
                               machine / "SOFTWARE" / "RegisteredApplications");
    }

    utils::path_key registry_manager::normalize_path(utils::path_key path) const
    {
        if (const auto cached = this->normalized_paths_.find(path); cached != this->normalized_paths_.end())
        {
            return cached->second;
        }

        const auto original_path = path;
        for (size_t i = 0; i < 10; ++i)
        {
            auto [new_path, changed] = perform_path_substitution(this->path_mapping_, std::move(path));
            path = std::move(new_path);

            if (!changed)
            {
                break;
            }
        }

        if (this->normalized_paths_.size() >= max_lookup_cache_entries)
        {
            this->normalized_paths_.clear();
        }
        this->normalized_paths_.emplace(original_path, path);

        return path;
    }

    void registry_manager::add_path_mapping(const utils::path_key& key, const utils::path_key& value)
    {
        this->path_mapping_[key] = value;
        this->normalized_paths_.clear();
    }

    const utils::path_key& registry_manager::get_full_key_path(const registry_key& key)
    {
        if (!key.full_path)
        {
            key.full_path = utils::path_key{key.hive.get() / key.path.get()};
        }

        return *key.full_path;
    }

    uint64_t registry_manager::get_generation(const utils::path_key& full_path) const
    {
        const auto entry = this->key_generations_.find(full_path);
        if (entry == this->key_generations_.end())
        {
            return 0;
        }

        return entry->second;
    }

    std::optional<registry_key> registry_manager::get_key(const utils::path_key& key)
    {
        static const utils::path_key machine_root{"\\registry\\machine"};
        static const utils::path_key user_root{"\\registry\\user"};

        const auto normal_key = this->normalize_path(key);

        if (is_subpath(normal_key, machine_root) || is_subpath(normal_key, user_root))
        {
            registry_key reg_key{};
            reg_key.hive = normal_key;
            return {std::move(reg_key)};
        }

        const auto iterator = this->find_hive(normal_key);
        if (iterator == this->hives_.end())
        {
            return {};
        }

        registry_key reg_key{};
        reg_key.hive = iterator->first.get();
        reg_key.path = path_below_hive(normal_key, reg_key.hive);
        reg_key.generation = this->get_generation(registry_manager::get_full_key_path(reg_key));

        if (!this->key_exists(reg_key))
        {
            return std::nullopt;
        }

        return {std::move(reg_key)};
    }

    std::optional<registry_key> registry_manager::get_sub_key(const registry_key& parent, const std::u16string_view relative_path)
    {
        auto full_path = this->get_unmapped_sub_key_path(parent, relative_path);
        if (!full_path)
        {
            return this->get_key(utils::path_key{parent.hive.get() / parent.path.get() / relative_path});
        }

        registry_key reg_key{};
        reg_key.hive = parent.hive;
        reg_key.path = utils::path_key{parent.path.get() / relative_path};
        reg_key.generation = this->get_generation(*full_path);
        reg_key.full_path = std::move(full_path);

        if (!this->key_exists(reg_key))
        {
            return std::nullopt;
        }

        return {std::move(reg_key)};
    }

    std::optional<utils::path_key> registry_manager::get_unmapped_sub_key_path(const registry_key& parent,
                                                                               const std::u16string_view relative_path) const
    {
        const auto parts = split_plain_key_path(relative_path);
        if (!parts || !this->hives_.contains(parent.hive))
        {
            return std::nullopt;
        }

        auto full_path = registry_manager::get_full_key_path(parent);
        for (const auto part : *parts)
        {
            full_path = utils::path_key{full_path.get() / part};
            if (this->path_mapping_.contains(full_path))
            {
                return std::nullopt;
            }
        }

        return full_path;
    }

    bool registry_manager::key_exists(const registry_key& key)
    {
        if (key.path.get().empty())
        {
            return true;
        }

        const auto& full_path = registry_manager::get_full_key_path(key);
        if (key.generation != this->get_generation(full_path) || this->is_deleted_hive_key(full_path))
        {
            return false;
        }

        return this->overlay_values_.contains(full_path) || this->get_hive_key(key).has_value();
    }

    bool registry_manager::is_root_key(const registry_key& key)
    {
        return registry_manager::get_full_key_path(key) == key.hive;
    }

    bool registry_manager::is_deleted_hive_key(const utils::path_key& full_path) const
    {
        const auto parent = this->overlay_values_.find(utils::path_key{full_path.get().parent_path()});
        if (parent == this->overlay_values_.end())
        {
            return false;
        }

        const auto entry = parent->second.sub_keys.find(u16_to_u8(full_path.get().filename().u16string()));
        return entry != parent->second.sub_keys.end() && !entry->second;
    }

    std::optional<registry_key> registry_manager::create_key(const std::filesystem::path& key)
    {
        const auto normal_key = this->normalize_path(utils::path_key{key});
        const auto iterator = this->find_hive(normal_key);
        if (iterator == this->hives_.end())
        {
            return std::nullopt;
        }

        if (auto existing = this->get_key(normal_key))
        {
            return existing;
        }

        registry_key reg_key{};
        reg_key.hive = iterator->first.get();
        reg_key.path = path_below_hive(normal_key, reg_key.hive);
        reg_key.generation = this->get_generation(registry_manager::get_full_key_path(reg_key));

        auto display_path_string = key.u16string();
        std::ranges::replace(display_path_string, u'\\', u'/');
        const auto display_path = std::filesystem::path{display_path_string}.lexically_normal();

        std::vector<std::filesystem::path> display_components{};
        for (const auto& component : display_path)
        {
            if (!component.empty() && component != display_path.root_directory())
            {
                display_components.push_back(component);
            }
        }

        const auto normalized_component_count = static_cast<size_t>(std::ranges::count_if(
            normal_key.get(), [&](const auto& component) { return !component.empty() && component != normal_key.get().root_directory(); }));
        if (display_components.size() != normalized_component_count)
        {
            throw std::logic_error("Registry path normalization changed the component count");
        }

        const auto component_count = static_cast<size_t>(std::ranges::distance(reg_key.path.get()));
        const auto display_offset = display_components.size() - component_count;

        auto current_path = reg_key.hive.get();
        size_t component_index = 0;
        for (const auto& component : reg_key.path.get())
        {
            const auto parent_path = current_path;
            current_path /= component;

            const auto display_component_index = display_offset + component_index;
            const auto& display_component = display_components[display_component_index];
            const utils::path_key current_key{current_path};
            if (!this->get_key(current_key))
            {
                auto& parent_bucket = this->overlay_values_[utils::path_key{parent_path}];
                parent_bucket.sub_keys.insert_or_assign(u16_to_u8(display_component.u16string()), true);
                this->overlay_values_.try_emplace(current_key);
            }
            ++component_index;
        }

        return {std::move(reg_key)};
    }

    bool registry_manager::can_create_key(const std::filesystem::path& key) const
    {
        const auto normal_key = this->normalize_path(utils::path_key{key});
        return this->find_hive(normal_key) != this->hives_.end();
    }

    void registry_manager::delete_key(const registry_key& key)
    {
        const auto full_path = registry_manager::get_full_key_path(key);
        const auto name = u16_to_u8(full_path.get().filename().u16string());
        auto& parent = this->overlay_values_[utils::path_key{full_path.get().parent_path()}];
        ++this->key_generations_[full_path];

        const auto backing_key = this->get_hive_key(key);
        if (!backing_key)
        {
            parent.sub_keys.erase(name);
            this->overlay_values_.erase(full_path);
            return;
        }

        parent.sub_keys.insert_or_assign(name, false);

        auto& values = this->overlay_values_[full_path].values;
        values.clear();

        for (size_t index = 0; index < backing_key->key.get_value_count(backing_key->file); ++index)
        {
            if (const auto* value = backing_key->key.get_value(backing_key->file, index))
            {
                values[value->name].deleted = true;
            }
        }
    }

    std::optional<registry_value> registry_manager::get_value(const registry_key& key, const std::string_view name)
    {
        if (const auto overlay_entry = this->overlay_values_.find(registry_manager::get_full_key_path(key));
            overlay_entry != this->overlay_values_.end())
        {
            if (const auto value_entry = overlay_entry->second.values.find(std::string{name});
                value_entry != overlay_entry->second.values.end())
            {
                if (value_entry->second.deleted)
                {
                    return std::nullopt;
                }

                registry_value v{};
                v.type = value_entry->second.type;
                v.name = value_entry->first;
                v.data = value_entry->second.data;
                return v;
            }
        }

        const auto backing_key = this->get_hive_key(key);
        if (!backing_key)
        {
            return std::nullopt;
        }

        const auto* entry = backing_key->key.get_value(backing_key->file, name);
        if (!entry)
        {
            return std::nullopt;
        }

        registry_value v{};
        v.type = entry->type;
        v.name = entry->name;
        v.data = entry->data;
        v.name_u16 = entry->name_u16;

        return v;
    }

    std::optional<registry_value> registry_manager::get_value(const registry_key& key, const size_t index)
    {
        const auto overlay_entry = this->overlay_values_.find(registry_manager::get_full_key_path(key));
        const auto* bucket = overlay_entry == this->overlay_values_.end() ? nullptr : &overlay_entry->second;
        const auto backing_key = this->get_hive_key(key);

        auto remaining = index;
        auto skip_hive_values = false;
        if (backing_key)
        {
            const auto has_deleted_values =
                bucket && std::ranges::any_of(bucket->values, [](const auto& entry) { return entry.second.deleted; });

            if (!has_deleted_values)
            {
                const auto backing_count = backing_key->key.get_value_count(backing_key->file);
                if (index < backing_count)
                {
                    const auto* entry = backing_key->key.get_value(backing_key->file, index);
                    if (!entry)
                    {
                        return std::nullopt;
                    }

                    if (bucket)
                    {
                        if (const auto overlay_value = bucket->values.find(entry->name); overlay_value != bucket->values.end())
                        {
                            if (overlay_value->second.deleted)
                            {
                                return std::nullopt;
                            }

                            return registry_value{
                                .type = overlay_value->second.type,
                                .name = overlay_value->first,
                                .data = overlay_value->second.data,
                            };
                        }
                    }

                    return registry_value{
                        .type = entry->type,
                        .name = entry->name,
                        .data = entry->data,
                        .name_u16 = entry->name_u16,
                    };
                }

                remaining = index - backing_count;
                skip_hive_values = true;
            }
        }

        std::optional<registry_value> result{};
        walk_values(bucket, backing_key, skip_hive_values, [&](const registry_value& value) {
            if (remaining > 0)
            {
                --remaining;
                return true;
            }

            result = value;
            return false;
        });

        return result;
    }

    void registry_manager::for_each_value(const registry_key& key, const value_visitor& visit)
    {
        const auto overlay_entry = this->overlay_values_.find(registry_manager::get_full_key_path(key));
        const auto* bucket = overlay_entry == this->overlay_values_.end() ? nullptr : &overlay_entry->second;
        walk_values(bucket, this->get_hive_key(key), false, visit);
    }

    bool registry_manager::walk_values(const overlay_bucket* bucket, const std::optional<exposed_hive_key>& backing_key,
                                       const bool skip_hive_values, const value_visitor& visit)
    {
        if (backing_key && !skip_hive_values)
        {
            const auto backing_count = backing_key->key.get_value_count(backing_key->file);
            for (size_t backing_index = 0; backing_index < backing_count; ++backing_index)
            {
                const auto* entry = backing_key->key.get_value(backing_key->file, backing_index);
                if (!entry)
                {
                    continue;
                }

                if (bucket)
                {
                    if (const auto overlay_value = bucket->values.find(entry->name); overlay_value != bucket->values.end())
                    {
                        if (!overlay_value->second.deleted && !visit(registry_value{
                                                                  .type = overlay_value->second.type,
                                                                  .name = overlay_value->first,
                                                                  .data = overlay_value->second.data,
                                                              }))
                        {
                            return false;
                        }
                        continue;
                    }
                }

                if (!visit(registry_value{.type = entry->type, .name = entry->name, .data = entry->data, .name_u16 = entry->name_u16}))
                {
                    return false;
                }
            }
        }

        if (!bucket)
        {
            return true;
        }

        for (const auto& [name, value] : bucket->values)
        {
            if (value.deleted || (backing_key && backing_key->key.get_value(backing_key->file, name)))
            {
                continue;
            }

            if (!visit(registry_value{.type = value.type, .name = name, .data = value.data}))
            {
                return false;
            }
        }

        return true;
    }

    size_t registry_manager::get_value_count(const registry_key& key)
    {
        const auto backing_key = this->get_hive_key(key);
        size_t result = backing_key ? backing_key->key.get_value_count(backing_key->file) : 0;

        const auto overlay_entry = this->overlay_values_.find(registry_manager::get_full_key_path(key));
        if (overlay_entry == this->overlay_values_.end())
        {
            return result;
        }

        for (const auto& [name, value] : overlay_entry->second.values)
        {
            const auto in_hive = backing_key && backing_key->key.get_value(backing_key->file, name);
            if (value.deleted && in_hive)
            {
                --result;
            }
            else if (!value.deleted && !in_hive)
            {
                ++result;
            }
        }

        return result;
    }

    void registry_manager::set_value(const registry_key& key, std::string name, const uint32_t type, const std::span<const std::byte> data)
    {
        auto& bucket = this->overlay_values_[registry_manager::get_full_key_path(key)];
        auto& value = bucket.values[std::move(name)];
        value.type = type;
        value.data.assign(data.begin(), data.end());
        value.deleted = false;
    }

    bool registry_manager::delete_value(const registry_key& key, const std::string_view name)
    {
        const auto full_path = registry_manager::get_full_key_path(key);
        const auto backing_key = this->get_hive_key(key);
        const auto in_hive = backing_key && backing_key->key.get_value(backing_key->file, name);

        if (const auto overlay_entry = this->overlay_values_.find(full_path); overlay_entry != this->overlay_values_.end())
        {
            auto& values = overlay_entry->second.values;
            if (const auto value_entry = values.find(std::string{name}); value_entry != values.end())
            {
                if (value_entry->second.deleted)
                {
                    return false;
                }

                if (in_hive)
                {
                    value_entry->second = overlay_value{.deleted = true};
                }
                else
                {
                    values.erase(value_entry);
                }

                return true;
            }
        }

        if (!in_hive)
        {
            return false;
        }

        this->overlay_values_[full_path].values[std::string{name}].deleted = true;
        return true;
    }

    void registry_manager::serialize_runtime_state(utils::buffer_serializer& buffer) const
    {
        buffer.write_map(this->overlay_values_);
        buffer.write_map(this->key_generations_);
    }

    void registry_manager::deserialize_runtime_state(utils::buffer_deserializer& buffer)
    {
        auto values = buffer.read_map<decltype(this->overlay_values_)>();
        auto generations = buffer.read_map<decltype(this->key_generations_)>();
        this->overlay_values_ = std::move(values);
        this->key_generations_ = std::move(generations);
    }

    registry_manager::hive_map::iterator registry_manager::find_hive(const utils::path_key& key)
    {
        for (auto i = this->hives_.begin(); i != this->hives_.end(); ++i)
        {
            if (is_subpath(i->first, key))
            {
                return i;
            }
        }

        return this->hives_.end();
    }

    registry_manager::hive_map::const_iterator registry_manager::find_hive(const utils::path_key& key) const
    {
        for (auto i = this->hives_.begin(); i != this->hives_.end(); ++i)
        {
            if (is_subpath(i->first, key))
            {
                return i;
            }
        }

        return this->hives_.end();
    }

    std::optional<exposed_hive_key> registry_manager::get_hive_key(const registry_key& key)
    {
        if (!key.backing_key)
        {
            const auto& full_path = registry_manager::get_full_key_path(key);
            if (const auto cached = this->backing_keys_.find(full_path); cached != this->backing_keys_.end())
            {
                key.backing_key = cached->second;
            }
            else
            {
                const auto iterator = this->hives_.find(key.hive);
                auto* hive = iterator == this->hives_.end() ? nullptr : iterator->second.get();
                const auto resolved = std::pair{hive, hive ? hive->get_sub_key(key.path.get()) : nullptr};
                if (resolved.second != nullptr)
                {
                    if (this->backing_keys_.size() >= max_lookup_cache_entries)
                    {
                        this->backing_keys_.clear();
                    }
                    this->backing_keys_.emplace(full_path, resolved);
                }
                key.backing_key = resolved;
            }
        }

        const auto [hive, hive_key] = *key.backing_key;
        if (!hive_key)
        {
            return std::nullopt;
        }

        return exposed_hive_key{
            .key = *hive_key,
            .file = hive->get_file(),
        };
    }

    std::optional<exposed_hive_key> registry_manager::get_original_hive_key(const registry_key& key)
    {
        if (this->get_generation(registry_manager::get_full_key_path(key)) != 0)
        {
            return std::nullopt;
        }

        return this->get_hive_key(key);
    }

    std::vector<std::byte> registry_manager::get_class_name(const registry_key& key)
    {
        const auto backing_key = this->get_original_hive_key(key);
        return backing_key ? backing_key->key.get_class_name(backing_key->file) : std::vector<std::byte>{};
    }

    uint32_t registry_manager::get_max_sub_key_class_length(const registry_key& key)
    {
        const auto backing_key = this->get_original_hive_key(key);
        return backing_key ? backing_key->key.get_max_sub_key_class_length() : 0;
    }

    std::optional<std::string_view> registry_manager::get_sub_key_name(const registry_key& key, const size_t index)
    {
        const auto overlay_entry = this->overlay_values_.find(registry_manager::get_full_key_path(key));
        const auto* bucket = overlay_entry == this->overlay_values_.end() ? nullptr : &overlay_entry->second;
        const auto backing_key = this->get_hive_key(key);

        auto overlay_index = index;
        if (backing_key)
        {
            const auto backing_count = backing_key->key.get_sub_key_count(backing_key->file);
            const auto has_deleted_sub_keys =
                bucket && std::ranges::any_of(bucket->sub_keys, [](const auto& entry) { return !entry.second; });

            if (!has_deleted_sub_keys)
            {
                if (index < backing_count)
                {
                    if (const auto* name = backing_key->key.get_sub_key_name(backing_key->file, index))
                    {
                        return *name;
                    }
                    return std::nullopt;
                }

                overlay_index = index - backing_count;
            }
            else
            {
                for (size_t backing_index = 0; backing_index < backing_count; ++backing_index)
                {
                    const auto* name = backing_key->key.get_sub_key_name(backing_key->file, backing_index);
                    if (!name)
                    {
                        continue;
                    }

                    if (const auto sub_key = bucket->sub_keys.find(std::string{*name});
                        sub_key != bucket->sub_keys.end() && !sub_key->second)
                    {
                        continue;
                    }

                    if (overlay_index == 0)
                    {
                        return *name;
                    }
                    --overlay_index;
                }
            }
        }

        if (!bucket)
        {
            return std::nullopt;
        }

        for (const auto& [name, present] : bucket->sub_keys)
        {
            if (!present || (backing_key && backing_key->key.get_sub_key(backing_key->file, name)))
            {
                continue;
            }

            if (overlay_index == 0)
            {
                return name;
            }
            --overlay_index;
        }

        return std::nullopt;
    }

    size_t registry_manager::get_sub_key_count(const registry_key& key)
    {
        const auto backing_key = this->get_hive_key(key);
        size_t result = backing_key ? backing_key->key.get_sub_key_count(backing_key->file) : 0;

        const auto overlay_entry = this->overlay_values_.find(registry_manager::get_full_key_path(key));
        if (overlay_entry == this->overlay_values_.end())
        {
            return result;
        }

        for (const auto& [name, present] : overlay_entry->second.sub_keys)
        {
            const auto in_hive = backing_key && backing_key->key.get_sub_key(backing_key->file, name);
            if (!present && in_hive)
            {
                --result;
            }
            else if (present && !in_hive)
            {
                ++result;
            }
        }

        return result;
    }

    std::optional<std::u16string> registry_manager::read_u16string(const registry_key& key, size_t index)
    {
        const auto value_opt = this->get_value(key, index);
        if (!value_opt)
        {
            return {};
        }

        return registry_utils::decode_registry_string(*value_opt);
    }

} // namespace sogen

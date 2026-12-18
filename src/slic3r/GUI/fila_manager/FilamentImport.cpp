#include "FilamentImport.hpp"

#ifdef __linux__

#include "FilamentImportSocket.hpp"
#include "wgtFilaManagerCloudDispatcher.h"
#include "wgtFilaManagerCloudSync.h"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/Utils/NetworkAgent.hpp"
#include "libslic3r/AppConfig.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Thread.hpp"
#include "libslic3r/PresetImport.hpp"
#include "libslic3r/Utils.hpp"

#include <boost/algorithm/string/predicate.hpp>
#include <boost/log/trivial.hpp>
#include <boost/uuid/random_generator.hpp>
#include <boost/uuid/uuid_io.hpp>
#include <openssl/evp.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <fcntl.h>
#include <sys/file.h>
#include <memory>
#include <stdexcept>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace Slic3r::GUI {
namespace {

using json = nlohmann::json;
using Clock = std::chrono::steady_clock;
namespace fs = std::filesystem;

struct ImportError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct FileDescriptor {
    int fd;
    ~FileDescriptor() { if (fd >= 0) close(fd); }
};

std::string new_id()
{
    return boost::uuids::to_string(boost::uuids::random_generator()());
}

bool valid_id(const std::string &id)
{
    if (id.size() != 36)
        return false;
    for (size_t i = 0; i < id.size(); ++i) {
        const bool dash = i == 8 || i == 13 || i == 18 || i == 23;
        if (dash ? id[i] != '-' : std::string_view("0123456789abcdef").find(id[i]) == std::string_view::npos)
            return false;
    }
    return true;
}

const char *inventory_error(int code)
{
    return code == 401 || code == 403 ? "cloud_authentication_required" : "inventory_read_failed";
}

json failure(const std::string &code)
{
    return {{"status", "failed"}, {"error", code}};
}

std::string required_string(const json &value, const char *key)
{
    const auto it = value.find(key);
    if (it == value.end() || !it->is_string() || it->get_ref<const std::string&>().empty())
        throw ImportError(std::string("required_field: ") + key);
    return it->get<std::string>();
}

bool safe_name(const std::string &name)
{
    return !name.empty() && name.size() <= 160 && name != "." && name != ".." &&
        name.front() != ' ' && name.back() != ' ' &&
        std::none_of(name.begin(), name.end(), [](unsigned char ch) {
            return ch < 32 || ch == 127 || ch == '/' || ch == '\\';
        });
}

const Preset &exact_preset(PresetCollection &collection, const std::string &name, const char *error)
{
    const Preset *preset = collection.find_preset(name, false, true);
    if (!preset || preset->is_default || preset->is_project_embedded)
        throw ImportError(std::string(error) + ": " + name);
    return *preset;
}

struct PresetPlan {
    Preset preset{Preset::TYPE_INVALID, {}};
    bool reuse = false;
};

struct PresetPlans {
    Preset printer{Preset::TYPE_INVALID, {}};
    std::string family_id;
    std::optional<PresetPlan> family;
    PresetPlan filament;
    std::optional<PresetPlan> process;

    std::vector<const PresetPlan *> entries() const
    {
        std::vector<const PresetPlan *> plans;
        if (family && family->preset.name != filament.preset.name)
            plans.push_back(&*family);
        plans.push_back(&filament);
        if (process)
            plans.push_back(&*process);
        return plans;
    }
};

PresetPlan prepare_preset(PresetCollection &collection, const json &input, const char *type,
                          const PresetWithVendorProfile &printer, const std::string &family_id,
                          bool family_root = false, const Preset *new_family = nullptr)
{
    if (input.contains("reuse")) {
        const auto &preset = exact_preset(collection, required_string(input, "reuse"), "preset_missing");
        if (!preset.is_user() || preset.filament_id != family_id ||
            !is_compatible_with_printer(collection.get_preset_with_vendor_profile(preset), printer))
            throw ImportError("incompatible_reused_preset: " + preset.name);
        return {preset, true};
    }
    const std::string name = required_string(input, "name");
    const std::string kind = required_string(input, "type");
    if (!safe_name(name) || kind != type || input.value("from", "") != "User")
        throw ImportError("invalid_user_preset: " + name);

    // Feed the normal preset parser an immutable copy of the request, with no temp
    // files in the data directory and no paths supplied by the client.
    const std::string bytes = input.dump();
    FileDescriptor file{memfd_create("studio-filament-preset", MFD_CLOEXEC)};
    if (file.fd < 0 || write(file.fd, bytes.data(), bytes.size()) != static_cast<ssize_t>(bytes.size()))
        throw ImportError("preset_input_unavailable");

    DynamicPrintConfig raw;
    std::map<std::string, std::string> metadata;
    std::string reason;
    ConfigSubstitutionContext substitutions(ForwardCompatibilitySubstitutionRule::Disable);
    if (raw.load_from_json("/proc/self/fd/" + std::to_string(file.fd), substitutions, true, metadata, reason) != 0)
        throw ImportError("invalid_preset_config: " + name);

    auto version = Semver::parse(metadata["version"]);
    if (!version || version->maj() > Semver::parse(SLIC3R_VERSION)->maj())
        throw ImportError("invalid_preset_version: " + name);
    const auto *inherits_option = raw.option<ConfigOptionString>("inherits");
    const std::string inherits = inherits_option ? inherits_option->value : std::string();
    const bool inherit_new_family = new_family && inherits == new_family->name;
    const Preset *parent = inherits.empty() ? nullptr :
        inherit_new_family ? new_family : &exact_preset(collection, inherits, "preset_parent_missing");
    const bool filament = collection.type() == Preset::TYPE_FILAMENT;
    if (filament) {
        const auto *names = raw.option<ConfigOptionStrings>("filament_settings_id");
        if (!names || names->values != std::vector<std::string>{name} ||
            raw.has("print_settings_id") || raw.has("printer_settings_id"))
            throw ImportError("invalid_filament_preset_identity: " + name);
        const std::string supplied = metadata["filament_id"];
        if ((!supplied.empty() && supplied != family_id) ||
            (!family_root && parent && parent->filament_id != family_id))
            throw ImportError("filament_family_mismatch: " + name);
    } else {
        const auto *name_option = raw.option<ConfigOptionString>("print_settings_id");
        if (!name_option || name_option->value != name || raw.has("filament_settings_id") ||
            raw.has("printer_settings_id") || !metadata["filament_id"].empty())
            throw ImportError("invalid_process_preset_identity: " + name);
    }

    const auto &defaults = collection.default_preset_for(raw).config;
    for (const auto &key : raw.keys()) {
        if (!defaults.has(key))
            throw ImportError("invalid_preset_key: " + name + ": " + key);
    }
    PreparedPresetConfig prepared;
    if (inherit_new_family) {
        prepared.config = parent->config;
        prepared.config.apply(raw);
    } else {
        prepared = prepare_preset_config(collection, std::move(raw));
    }
    if (!prepared.missing_parent.empty())
        throw ImportError("preset_parent_missing: " + prepared.missing_parent);

    Preset preset(collection.type(), name);
    preset.version = *version;
    preset.config = std::move(prepared.config);
    preset.filament_id = filament ? family_id : std::string();
    if (family_root)
        preset.inherits().clear();
    preset.base_id = parent && !family_root ? parent->setting_id : std::string();
    preset.file = collection.path_from_name(name, parent == nullptr || family_root);
    preset.loaded = true;
    Preset::normalize(preset.config);
    // System parents can carry additional options. Match the user-file loader
    // and drop those inherited keys after validating the input's own options.
    Preset::remove_invalid_keys(preset.config, defaults);

    const auto *printers = preset.config.option<ConfigOptionStrings>("compatible_printers");
    if (!printers || printers->values.empty() ||
        !is_compatible_with_printer(collection.get_preset_with_vendor_profile(preset), printer))
        throw ImportError("incompatible_preset: " + name);

    const Preset *existing = collection.find_preset(name, false, true);
    if (existing && (!existing->is_user() || existing->filament_id != preset.filament_id ||
                     !(existing->config == preset.config)))
        throw ImportError("preset_conflict: " + name);
    return {std::move(preset), existing != nullptr};
}

// Custom filament names use the same account-scoped MD5 prefix as Studio's
// Create Filament dialog. A collision with another family needs an explicit name.
std::string custom_family_id(const PresetCollection &collection, const std::string &name, const std::string &account)
{
    const std::string identity = name + "@" + account;
    unsigned char digest[EVP_MAX_MD_SIZE];
    if (EVP_Digest(identity.data(), identity.size(), digest, nullptr, EVP_md5(), nullptr) != 1)
        throw ImportError("filament_family_id_unavailable");
    const char hex[] = "0123456789abcdef";
    std::string id = "P";
    for (size_t i = 0; i < 7; ++i)
        id += hex[i % 2 == 0 ? digest[i / 2] >> 4 : digest[i / 2] & 15];
    for (const auto &preset : collection.get_presets()) {
        if (preset.filament_id == id)
            throw ImportError("filament_family_id_collision");
    }
    return id;
}

PresetPlans prepare_presets(PresetBundle &presets, const json &manifest, const std::string &account)
{
    std::lock_guard<PresetCollection> printer_lock(presets.printers);
    std::lock_guard<PresetCollection> filament_lock(presets.filaments);
    std::lock_guard<PresetCollection> process_lock(presets.prints);
    const Preset &printer = exact_preset(presets.printers, required_string(manifest, "printer_preset"), "printer_preset_missing");
    if (printer.printer_technology() != ptFFF)
        throw ImportError("printer_preset_requires_fff");
    const auto target = presets.printers.get_preset_with_vendor_profile(printer);
    const std::string family_name = required_string(manifest, "family_preset");
    const std::string material = required_string(manifest.at("spool"), "material_type");
    const std::string vendor = required_string(manifest.at("spool"), "brand");
    const Preset *family = presets.filaments.find_preset(family_name, false, true);

    PresetPlans plans;
    plans.printer = printer;
    if (family) {
        if (!family->is_user() || !family->inherits().empty() || family->filament_id.empty() || family->filament_id == "null")
            throw ImportError("existing_custom_filament_family_required");
        plans.family_id = family->filament_id;
    } else if (manifest.contains("family")) {
        const std::string suffix = " @" + printer.name;
        const std::string prefix = vendor + " " + material + " ";
        if (!safe_name(family_name) || !boost::starts_with(family_name, prefix) ||
            !boost::ends_with(family_name, suffix) || family_name.size() <= prefix.size() + suffix.size() ||
            family_name.find_first_of("@;") != family_name.size() - suffix.size() + 1 ||
            boost::iequals(vendor, "Bambu") || boost::iequals(vendor, "Bambu Lab") || boost::iequals(vendor, "Generic"))
            throw ImportError("invalid_custom_family_name");
        const std::string alias = family_name.substr(0, family_name.size() - suffix.size());
        for (const auto &saved : presets.filaments.get_presets()) {
            if (!boost::starts_with(saved.name, alias + " @") || !saved.inherits().empty())
                continue;
            if (!saved.is_user() || saved.filament_id.empty() || saved.filament_id == "null" ||
                saved.config.get_filament_type() != material ||
                !boost::iequals(saved.config.get_filament_vendor(), vendor) ||
                (!plans.family_id.empty() && plans.family_id != saved.filament_id))
                throw ImportError("ambiguous_filament_family");
            plans.family_id = saved.filament_id;
        }
        if (plans.family_id.empty())
            plans.family_id = custom_family_id(presets.filaments, alias, account);
    } else {
        throw ImportError("filament_family_missing: " + family_name);
    }

    if (manifest.contains("family")) {
        const auto &input = manifest.at("family");
        if (required_string(input, "name") != family_name || input.contains("reuse"))
            throw ImportError("invalid_family_preset_identity");
        plans.family = prepare_preset(presets.filaments, input, "filament", target, plans.family_id, true);
        family = &plans.family->preset;
    }
    if (family->config.get_filament_type() != material || !boost::iequals(family->config.get_filament_vendor(), vendor))
        throw ImportError("filament_family_material_mismatch");

    if (!manifest.contains("filament") ||
        (plans.family && manifest.at("filament") == json{{"reuse", family_name}})) {
        plans.filament = plans.family ? *plans.family :
            prepare_preset(presets.filaments, json{{"reuse", family_name}}, "filament", target, plans.family_id);
    } else {
        if (plans.family && manifest.at("filament").value("name", "") == family_name)
            throw ImportError("family_and_filament_name_conflict");
        plans.filament = prepare_preset(presets.filaments, manifest.at("filament"), "filament", target,
            plans.family_id, false, plans.family && !plans.family->reuse ? family : nullptr);
    }
    if (manifest.contains("process"))
        plans.process = prepare_preset(presets.prints, manifest.at("process"), "process", target, {});
    if (plans.filament.preset.config.get_filament_type() != material ||
        !boost::iequals(plans.filament.preset.config.get_filament_vendor(), vendor))
        throw ImportError("filament_preset_material_mismatch");
    if (manifest.at("spool").contains("create_key")) {
        const auto *diameter = plans.filament.preset.config.option<ConfigOptionFloats>("filament_diameter");
        if (!diameter || diameter->values.empty() ||
            std::any_of(diameter->values.begin(), diameter->values.end(), [](double value) { return value != 1.75; }))
            throw ImportError("filament_preset_diameter_mismatch");
    }
    return plans;
}

json preset_snapshot(const PresetPlans &plans)
{
    const auto snapshot = [](const Preset &preset) {
        json options = json::object();
        for (const auto &key : preset.config.keys())
            options[key] = preset.config.opt_serialize(key);
        return json{{"options", std::move(options)}, {"file", preset.file},
                    {"name", preset.name}, {"filament_id", preset.filament_id}};
    };
    json result = {{"printer", snapshot(plans.printer)}, {"entries", json::array()}};
    for (const auto *entry : plans.entries())
        result["entries"].push_back(snapshot(entry->preset));
    return result;
}

json read_json_file(const fs::path &path)
{
    std::ifstream input(path);
    return json::parse(input);
}

void install_preset(PresetCollection &collection, const PresetPlan &plan, const std::string &account,
                    bool compatible_with_active_printer)
{
    if (plan.reuse)
        return;
    Preset preset = plan.preset;
    preset.user_id = account;
    preset.is_compatible = compatible_with_active_printer;
    const fs::path destination = preset.file;
    fs::path info = destination;
    info.replace_extension(".info");
    if (fs::symlink_status(destination).type() != fs::file_type::not_found ||
        fs::symlink_status(info).type() != fs::file_type::not_found)
        throw ImportError("preset_path_exists: " + preset.name);

    fs::create_directories(destination.parent_path());
    const fs::path staged = destination.parent_path() / (".import-" + new_id());
    fs::create_directory(staged);
    bool published_info = false;
    bool published_config = false;
    try {
        preset.file = (staged / destination.filename()).string();
        Preset *parent = preset.inherits().empty() ? nullptr : collection.find_preset(preset.inherits(), false, true);
        if (!preset.save(parent ? &parent->config : nullptr))
            throw ImportError("preset_save_failed: " + preset.name);
        const fs::path staged_info = staged / info.filename();
        std::ifstream metadata(staged_info);
        const std::string info_text((std::istreambuf_iterator<char>(metadata)), {});
        const json config = read_json_file(preset.file);
        if (info_text.find("updated_time = ") == std::string::npos ||
            config.value("name", "") != preset.name)
            throw ImportError("preset_save_failed: " + preset.name);

        // Hard-link from the same filesystem so a concurrent file with this
        // name is never replaced. Publish the discoverable JSON last.
        fs::create_hard_link(staged_info, info);
        published_info = true;
        fs::create_hard_link(preset.file, destination);
        published_config = true;
        preset.file = destination.string();
        if (!collection.insert_saved_preset(std::move(preset)))
            throw ImportError("preset_conflict: " + plan.preset.name);
    } catch (...) {
        std::error_code ignored;
        if (published_config)
            fs::remove(destination, ignored);
        if (published_info)
            fs::remove(info, ignored);
        fs::remove_all(staged, ignored);
        throw;
    }
    std::error_code ignored;
    fs::remove_all(staged, ignored);
}

std::string spool_id(const json &spool)
{
    const std::string id = required_string(spool, "id");
    int64_t numeric_id = 0;
    const auto parsed = std::from_chars(id.data(), id.data() + id.size(), numeric_id);
    if (parsed.ec != std::errc{} || parsed.ptr != id.data() + id.size() || numeric_id <= 0 ||
        std::to_string(numeric_id) != id)
        throw ImportError("invalid_spool_id");
    return id;
}

void check_spool(const FilamentSpool &spool, const json &expected, const wgtFilaManagerStore *store)
{
    const auto *local = store ? store->get_spool(spool.spool_id) : nullptr;
    if (spool.in_printer || (local && local->in_printer))
        throw ImportError("spool_is_loaded");
    if (!boost::iequals(spool.brand, required_string(expected, "brand")) ||
        spool.material_type != required_string(expected, "material_type") ||
        !boost::iequals(spool.color_code, required_string(expected, "color_code")))
        throw ImportError("spool_identity_mismatch");
    if (expected.contains("series") && expected.at("series") != spool.series)
        throw ImportError("spool_series_mismatch");
    if (expected.contains("diameter_mm") && expected.at("diameter_mm") != spool.diameter)
        throw ImportError("spool_diameter_mismatch");
    if ((expected.contains("remaining_g") && expected.at("remaining_g") != spool.net_weight) ||
        (expected.contains("total_g") && expected.at("total_g") != spool.effective_total_net_weight()))
        throw ImportError("spool_weight_mismatch");
}

const json &cloud_records(const json &result)
{
    const json *list = &result;
    if (list->is_object() && list->contains("data"))
        list = &list->at("data");
    if (list->is_object() && list->contains("hits"))
        list = &list->at("hits");
    if (list->is_object() && list->contains("filaments"))
        list = &list->at("filaments");
    if (!list->is_array())
        throw ImportError("inventory_invalid_response");
    return *list;
}

json exact_cloud_record(const json &result, const std::string &id)
{
    json match;
    for (const json &item : cloud_records(result)) {
        if (wgtFilaManagerCloudSync::cloud_json_to_spool(item).spool_id != id)
            continue;
        if (!match.is_null())
            throw ImportError("inventory_duplicate_id");
        match = item;
    }
    if (match.is_null())
        throw ImportError("spool_missing");
    return match;
}

json spool_patch(const FilamentSpool &spool, const json &manifest, const std::string &family_id)
{
    json patch = json::object();
    if (spool.filament_id != family_id)
        patch["setting_id"] = family_id;
    if (manifest.contains("note") && manifest.at("note") != spool.note)
        patch["note"] = manifest.at("note");
    return patch;
}

struct Operation {
    std::string id;
    std::string account;
    std::string region;
    unsigned generation = 0;
    Clock::time_point expires;
    json manifest;
    json result;
    json confirmed_record;
    json preset_snapshot;
    json creation;
    std::string marker;
    std::string previous_link;
    bool applying = false;
    std::function<void()> queue_done;
};

class FilamentImport : public std::enable_shared_from_this<FilamentImport> {
public:
    FilamentImport(AppConfig &config, PresetBundle &bundle, GUI_App *app, NetworkAgent *agent = nullptr)
        : m_app(app), m_agent(agent), m_config(config), m_bundle(bundle)
        , m_data_dir(fs::canonical(data_dir()).string())
        , m_receipt_dir(fs::path(m_data_dir) / "cache" / "filament-import")
    {}

    void start();
    void stop();
    void invalidate() { ++m_generation; }
    json handle(const json &request);

private:
    using OperationPtr = std::shared_ptr<Operation>;
    using CloudCall = std::function<int(NetworkAgent&, std::string&)>;
    using CloudReply = std::function<void(int, json)>;

    json context();
    json plan(const json &manifest);
    json list(int offset);
    OperationPtr begin_read();
    json apply(const std::string &id);
    json status(const std::string &id);
    void apply_queued(const OperationPtr &op);
    void verify_cloud(const OperationPtr &op);
    void finish(const OperationPtr &op, const std::string &error = {});
    void guard(const Operation &op);
    bool closing() const { return m_app && m_app->is_closing(); }
    NetworkAgent *agent() const { return m_app ? m_app->getAgent() : m_agent; }
    wgtFilaManagerStore *store() const { return m_app ? m_app->fila_manager_store() : nullptr; }
    std::string link(const std::string &id) const { return m_config.get("spool_slicer_presets", id); }
    void resolve_spool(const OperationPtr &op, std::function<void(const json&)> reply);
    void create_spool(const OperationPtr &op);
    void update_spool(const OperationPtr &op, const FilamentSpool &spool, const json &patch);
    void sync_headless_presets(const OperationPtr &op);
    void save_creation(const Operation &op, const std::string &id);
    json load_creation(const Operation &op);
    void ready(const OperationPtr &op, const json &record);
    void ensure_receipt_directory();
    void request_cloud(const OperationPtr &op, CloudCall call, CloudReply reply);
    void read_spool(const OperationPtr &op, std::function<void(const json&)> reply);
    void write_receipt(const Operation &op);
    json load_receipt(const std::string &id);
    void report_preset_sync(json &result);
    std::string account() const;

    GUI_App *m_app;
    NetworkAgent *m_agent;
    AppConfig &m_config;
    PresetBundle &m_bundle;
    const std::string m_data_dir;
    const fs::path m_receipt_dir;
    std::unique_ptr<FilamentImportSocket> m_socket;
    std::thread m_network;
    std::atomic<unsigned> m_generation{0};
    std::map<std::string, OperationPtr> m_operations;
    OperationPtr m_active;
};

void FilamentImport::start()
{
    m_socket = std::make_unique<FilamentImportSocket>(m_data_dir,
        [weak = weak_from_this(), app = m_app](json request, const std::atomic<bool> &stopping) {
            auto promise = std::make_shared<std::promise<json>>();
            auto cancelled = std::make_shared<std::atomic<bool>>(false);
            auto future = promise->get_future();
            app->CallAfter([weak, request = std::move(request), promise, cancelled] {
                if (*cancelled)
                    return;
                auto owner = weak.lock();
                promise->set_value(owner && !owner->closing() ? owner->handle(request) : failure("studio_closing"));
            });
            // A received apply can still run if the client disconnects. The
            // plan ID also identifies its result, including after a timeout.
            const auto deadline = Clock::now() + std::chrono::seconds(4);
            while (!stopping && Clock::now() < deadline) {
                if (future.wait_for(std::chrono::milliseconds(50)) == std::future_status::ready)
                    return future.get();
            }
            *cancelled = true;
            return failure(stopping ? "studio_closing" : "studio_unresponsive");
        });
}

void FilamentImport::stop()
{
    invalidate();
    m_socket.reset();
    // The NetworkAgent belongs to GUI_App. Its SDK calls cannot be cancelled.
    // Join before GUI_App destroys it, with no dependency on the wx callback.
    if (m_network.joinable())
        m_network.join();
}

std::string FilamentImport::account() const
{
    auto *network = agent();
    return network && network->is_user_login() ? network->get_user_id() : std::string();
}

json FilamentImport::context()
{
    auto *network = agent();
    const std::string user = account();
    return {{"status", "complete"}, {"studio_version", SLIC3R_VERSION}, {"data_dir", m_data_dir},
        {"account", user}, {"signed_in", !user.empty()}, {"online", network && network->is_server_connected()},
        {"transport", m_app ? "running" : "headless"}, {"import_version", 2},
        {"preset_folder", m_config.get("preset_folder")}, {"region", m_config.get("region")},
        {"prepare_printer_preset", m_bundle.printers.get_edited_preset().name}};
}

void FilamentImport::guard(const Operation &op)
{
    if (closing())
        throw ImportError("studio_closing");
    if (op.generation != m_generation || op.account != account() ||
        op.account != m_config.get("preset_folder") || op.region != m_config.get("region"))
        throw ImportError("account_changed");
}

json FilamentImport::handle(const json &request)
{
    try {
        if (!request.is_object() || request.value("version", 0) != 1 ||
            request.value("data_dir", "") != m_data_dir)
            return failure("protocol_or_instance_mismatch");
        const std::string action = required_string(request, "action");
        if (action == "context")
            return context();
        if (action == "plan")
            return plan(request.at("manifest"));
        if (action == "list")
            return list(request.value("offset", 0));
        const std::string id = required_string(request, "id");
        if (!valid_id(id))
            return failure("invalid_operation_id");
        if (action == "apply")
            return apply(id);
        if (action == "status")
            return status(id);
        return failure("unknown_action");
    } catch (const ImportError &error) {
        return failure(error.what());
    } catch (const json::exception &) {
        return failure("invalid_request");
    } catch (const std::exception &error) {
        BOOST_LOG_TRIVIAL(error) << "Filament import request failed: " << error.what();
        return failure("request_failed");
    }
}

FilamentImport::OperationPtr FilamentImport::begin_read()
{
    if (m_active)
        throw ImportError("filament_import_busy");
    const std::string user = account();
    if (user.empty())
        throw ImportError("sign_in_required");
    auto op = std::make_shared<Operation>();
    op->id = new_id();
    op->account = user;
    op->region = m_config.get("region");
    op->generation = m_generation;
    op->expires = Clock::now() + std::chrono::minutes(10);
    guard(*op);
    if (!agent()->is_server_connected())
        throw ImportError("cloud_unavailable");

    // Keep the complete receipts on disk and bound the number of plans held in memory.
    for (auto it = m_operations.begin(); it != m_operations.end();) {
        if (it->second->expires <= Clock::now())
            it = m_operations.erase(it);
        else
            ++it;
    }
    if (m_operations.size() >= 32) {
        auto oldest = m_operations.end();
        for (auto it = m_operations.begin(); it != m_operations.end(); ++it) {
            if (it->second->result.at("status") != "ready" &&
                (oldest == m_operations.end() || it->second->expires < oldest->second->expires))
                oldest = it;
        }
        if (oldest == m_operations.end())
            throw ImportError("too_many_recent_plans");
        m_operations.erase(oldest);
    }
    return op;
}

json FilamentImport::list(int offset)
{
    if (offset < 0 || offset > 1000000)
        throw ImportError("invalid_inventory_offset");
    constexpr int page_size = 20;
    auto op = begin_read();
    op->result = {{"status", "planning"}, {"operation_id", op->id}, {"offset", offset}};
    m_operations.emplace(op->id, op);
    m_active = op;
    try {
        request_cloud(op, [offset](NetworkAgent &agent, std::string &body) {
            FilamentQueryParams query;
            query.offset = offset;
            query.limit = page_size;
            return agent.get_filament_spools(query, &body);
        }, [this, op, offset](int code, json result) {
            if (code != BAMBU_NETWORK_SUCCESS) {
                op->result["cloud_code"] = code;
                throw ImportError(inventory_error(code));
            }
            const auto &records = cloud_records(result);
            json page = json::array();
            for (const auto &record : records) {
                const auto spool = wgtFilaManagerCloudSync::cloud_json_to_spool(record);
                page.push_back({{"id", spool.spool_id}, {"brand", spool.brand}, {"material_type", spool.material_type},
                    {"series", spool.series}, {"color_code", spool.color_code}, {"loaded", spool.in_printer},
                    {"remaining_g", spool.net_weight}, {"total_g", spool.effective_total_net_weight()},
                    {"note", spool.note}, {"filament_id", spool.filament_id}});
            }
            op->result["spools"] = std::move(page);
            const int next = offset + static_cast<int>(records.size());
            const json &payload = result.is_object() && result.contains("data") ? result.at("data") : result;
            const int total = payload.is_object() ? payload.value("total", -1) : -1;
            if (!records.empty() && (total >= 0 ? next < total : records.size() == page_size))
                op->result["next_offset"] = next;
            op->result["status"] = "complete";
            m_active.reset();
        });
    } catch (...) {
        finish(op, "inventory_request_failed");
    }
    return op->result;
}

json FilamentImport::plan(const json &manifest)
{
    const auto &expected = manifest.at("spool");
    const bool create = expected.contains("create_key");
    if (create && expected.contains("id"))
        throw ImportError("choose_spool_id_or_create_key");
    const std::string id = create ? std::string() : spool_id(expected);
    if (manifest.contains("note") && (!manifest.at("note").is_string() ||
        manifest.at("note").get_ref<const std::string&>().size() > 200))
        throw ImportError("invalid_spool_note");
    for (const char *key : {"remaining_g", "total_g"}) {
        if (!expected.contains(key)) {
            if (create)
                throw ImportError(std::string("required_field: ") + key);
            continue;
        }
        const auto &value = expected.at(key);
        if (!value.is_number_integer() || value.get<double>() < 0 || value.get<double>() > 999999999)
            throw ImportError(std::string("invalid_weight: ") + key);
    }
    if ((expected.contains("total_g") && expected.at("total_g") == 0) ||
        (expected.contains("total_g") && expected.contains("remaining_g") && expected.at("remaining_g") > expected.at("total_g")))
        throw ImportError("invalid_spool_weights");

    auto op = begin_read();
    op->manifest = manifest;
    const auto plans = prepare_presets(m_bundle, manifest, op->account);
    op->preset_snapshot = preset_snapshot(plans);
    op->result = {
        {"status", "planning"}, {"operation_id", op->id}, {"context", context()},
        {"printer_preset", plans.printer.name}, {"filament_id", plans.family_id},
        {"family_action", plans.family && !plans.family->reuse ? "create" : "reuse"},
        {"spool_id", id}, {"spool_action", "reuse"}, {"presets", json::object()},
        {"slicer_preset", plans.filament.preset.name},
        {"spool_cloud", "not_started"}, {"slicer_link_local", "not_started"}
    };
    if (create) {
        const auto key = required_string(expected, "create_key");
        if (!valid_id(key))
            throw ImportError("invalid_spool_create_key");
        const auto color = required_string(expected, "color_code");
        const auto series = required_string(expected, "series");
        if (color.size() != 7 || color.front() != '#' ||
            color.find_first_not_of("0123456789abcdefABCDEF", 1) != std::string::npos)
            throw ImportError("invalid_spool_color");
        if (!safe_name(series) || !safe_name(required_string(expected, "brand")))
            throw ImportError("invalid_spool_identity");
        if (!expected.contains("diameter_mm"))
            throw ImportError("required_field: diameter_mm");
        if (!expected.at("diameter_mm").is_number() || expected.at("diameter_mm") != 1.75)
            throw ImportError("unsupported_spool_diameter");
        op->marker = "[bambu-studioctl " + key + "]";
        op->creation = {{"spool", expected}, {"filament_id", plans.family_id},
                        {"note", manifest.value("note", "")}};
        op->result["create_key"] = key;
    }
    for (const auto *entry : plans.entries()) {
        op->result["presets"][entry->preset.name] = {
            {"local", entry->reuse ? "reuse" : "install"}, {"cloud", "unverified"},
            {"kind", entry->preset.type == Preset::TYPE_FILAMENT ? "filament" : "process"}
        };
    }

    m_operations.emplace(op->id, op);
    m_active = op;
    try {
        resolve_spool(op, [this, op](const json &record) { ready(op, record); });
    } catch (const ImportError &error) {
        finish(op, error.what());
    } catch (const std::exception &) {
        finish(op, "inventory_request_failed");
    }
    return op->result;
}

void FilamentImport::ready(const OperationPtr &op, const json &record)
{
    op->confirmed_record = record;
    if (record.is_null()) {
        op->result["spool"] = op->manifest.at("spool");
        op->result["spool_action"] = "create";
    } else {
        const auto spool = wgtFilaManagerCloudSync::cloud_json_to_spool(record);
        check_spool(spool, op->manifest.at("spool"), store());
        if (!op->creation.is_null() && (spool.filament_id != op->result.at("filament_id") ||
            (spool.note != op->marker && spool.note != op->creation.at("note"))))
            throw ImportError("spool_creation_changed");
        spool_id({{"id", spool.spool_id}});
        op->previous_link = link(spool.spool_id);
        op->result["spool_id"] = spool.spool_id;
        op->result["spool"] = {{"brand", spool.brand}, {"material_type", spool.material_type},
            {"color_code", spool.color_code}, {"remaining_g", spool.net_weight},
            {"total_g", spool.effective_total_net_weight()}, {"series", spool.series}};
        op->result["spool_patch"] = spool_patch(spool, op->manifest, op->result.at("filament_id"));
        if (spool.note == op->marker && !op->marker.empty())
            op->result["spool_patch"]["note"] = op->creation.at("note");
    }
    op->result["plan_id"] = op->id;
    op->result["status"] = "ready";
    write_receipt(*op);
    m_active.reset();
}

json FilamentImport::apply(const std::string &id)
{
    auto it = m_operations.find(id);
    if (it == m_operations.end()) {
        auto result = load_receipt(id);
        if (result.value("status", "") != "ready")
            return result;
        const auto receipt = read_json_file(m_receipt_dir / (id + ".json"));
        auto restored = std::make_shared<Operation>();
        restored->id = id;
        restored->account = receipt.at("account");
        restored->region = receipt.at("region");
        restored->generation = m_generation;
        restored->expires = Clock::now() + std::chrono::seconds(
            receipt.at("expires_at").get<std::time_t>() - std::time(nullptr));
        restored->result = std::move(result);
        restored->manifest = receipt.at("manifest");
        restored->previous_link = receipt.at("previous_link");
        restored->confirmed_record = receipt.at("confirmed_record");
        restored->preset_snapshot = receipt.at("preset_snapshot");
        restored->creation = receipt.at("creation");
        restored->marker = receipt.at("marker");
        it = m_operations.emplace(id, std::move(restored)).first;
    }
    const auto &op = it->second;
    guard(*op);
    if (op->applying)
        return status(id);
    if (op->result.at("status") != "ready" || op->expires <= Clock::now())
        throw ImportError("plan_not_ready_or_expired");
    if (m_active)
        throw ImportError("filament_import_busy");
    if (!agent()->is_server_connected())
        throw ImportError("cloud_unavailable");

    op->result["status"] = "queued";
    try {
        write_receipt(*op);
    } catch (...) {
        op->result["status"] = "ready";
        throw;
    }
    op->applying = true;
    m_active = op;
    if (!m_app) {
        apply_queued(op);
        return status(id);
    }
    m_app->fila_manager_cloud_disp()->enqueue_spool_import(
        [weak = weak_from_this(), op](std::function<void()> done) {
            if (auto owner = weak.lock(); owner && !owner->closing()) {
                op->queue_done = std::move(done);
                owner->apply_queued(op);
            } else {
                done();
            }
        },
        [weak = weak_from_this(), op] {
            if (auto owner = weak.lock())
                owner->finish(op, "dropped");
        });
    return op->result;
}

void FilamentImport::apply_queued(const OperationPtr &op)
{
    try {
        guard(*op);
        op->result["status"] = "applying";
        resolve_spool(op, [this, op](const json &record) {
            if (record != op->confirmed_record ||
                link(op->result.at("spool_id").get<std::string>()) != op->previous_link)
                throw ImportError("spool_changed_since_plan");

            if (!record.is_null())
                check_spool(wgtFilaManagerCloudSync::cloud_json_to_spool(record), op->manifest.at("spool"), store());
            const auto current = prepare_presets(m_bundle, op->manifest, op->account);
            if (preset_snapshot(current) != op->preset_snapshot)
                throw ImportError("presets_changed_since_plan");

            const auto active_printer = m_bundle.printers.get_edited_preset_with_vendor_profile();
            for (const auto *entry : current.entries()) {
                auto &collection = entry->preset.type == Preset::TYPE_FILAMENT ?
                    static_cast<PresetCollection&>(m_bundle.filaments) : m_bundle.prints;
                const bool compatible = is_compatible_with_printer(
                    collection.get_preset_with_vendor_profile(entry->preset), active_printer);
                install_preset(collection, *entry, op->account, compatible);
                op->result["presets"][entry->preset.name]["local"] = entry->reuse ? "reused" : "saved";
                write_receipt(*op);
            }
            if (record.is_null()) {
                create_spool(op);
                return;
            }
            const auto spool = wgtFilaManagerCloudSync::cloud_json_to_spool(record);
            auto patch = spool_patch(spool, op->manifest, current.family_id);
            if (!op->creation.is_null()) {
                save_creation(*op, spool.spool_id);
                if (spool.note == op->marker)
                    patch["note"] = op->creation.at("note");
            }
            update_spool(op, spool, patch);
        });
    } catch (const ImportError &error) {
        finish(op, error.what());
    } catch (const std::exception &error) {
        BOOST_LOG_TRIVIAL(error) << "Filament import startup failed: " << error.what();
        finish(op, "apply_failed");
    }
}

void FilamentImport::update_spool(const OperationPtr &op, const FilamentSpool &spool, const json &patch)
{
    if (patch.empty()) {
        verify_cloud(op);
        return;
    }
    json body = wgtFilaManagerCloudSync::spool_to_cloud_update_json(spool, patch, m_app ? nullptr : &m_bundle);
    body["id"] = std::stoll(spool.spool_id);
    op->result["spool_cloud"] = "in_flight";
    write_receipt(*op);
    request_cloud(op, [id = spool.spool_id, body = body.dump()](NetworkAgent &agent, std::string &response) {
        return agent.update_filament_spool(id, body, &response);
    }, [this, op](int code, json) {
        if (code != BAMBU_NETWORK_SUCCESS) {
            op->result["spool_cloud"] = code == 404 ? "missing" : "in_flight_unknown";
            op->result["cloud_code"] = code;
            finish(op, code == 404 ? "spool_missing" : "cloud_update_unconfirmed");
            return;
        }
        op->result["spool_cloud"] = "acknowledged";
        write_receipt(*op);
        verify_cloud(op);
    });
}

void FilamentImport::verify_cloud(const OperationPtr &op)
{
    read_spool(op, [this, op](const json &record) {
        auto spool = wgtFilaManagerCloudSync::cloud_json_to_spool(record);
        check_spool(spool, op->manifest.at("spool"), store());
        if (!spool_patch(spool, op->manifest, op->result.at("filament_id")).empty() ||
            (!op->creation.is_null() && spool.note != op->creation.at("note")))
            throw ImportError("cloud_readback_mismatch");
        op->result["spool_cloud"] = "verified";
        write_receipt(*op);

        if (link(spool.spool_id) != op->previous_link)
            throw ImportError("slicer_link_changed_since_plan");
        const auto current = prepare_presets(m_bundle, op->manifest, op->account);
        if (preset_snapshot(current) != op->preset_snapshot || !current.filament.reuse)
            throw ImportError("slicer_preset_changed_since_plan");
        const std::string &name = current.filament.preset.name;
        const auto &config_path = m_config.config_path();
        const auto saved_link = [&] {
            return read_json_file(config_path).value("spool_slicer_presets", json::object()).value(spool.spool_id, "");
        };
        if (saved_link() != name) {
            m_config.set("spool_slicer_presets", spool.spool_id, name);
            op->result["slicer_link_local"] = "save_unverified";
            try {
                m_config.save();
                if (saved_link() != name)
                    throw ImportError("slicer_link_not_persisted");
            } catch (...) {
                if (op->previous_link.empty())
                    m_config.erase("spool_slicer_presets", spool.spool_id);
                else
                    m_config.set("spool_slicer_presets", spool.spool_id, op->previous_link);
                throw;
            }
        }
        op->result["slicer_link_local"] = op->previous_link == name ? "reused" : "saved";
        op->result["slicer_link_usable_for_target"] = true;

        if (auto *inventory = store()) {
            if (inventory->get_spool(spool.spool_id)) {
                inventory->apply_patch(spool.spool_id, {{"setting_id", spool.filament_id}, {"note", spool.note}});
            } else {
                inventory->add_spool(spool);
            }
            inventory->mark_synced(spool.spool_id, true);
        }
        write_receipt(*op);
        if (!m_app)
            sync_headless_presets(op);
        finish(op);
    });
}

void FilamentImport::request_cloud(const OperationPtr &op, CloudCall call, CloudReply reply)
{
    auto execute = [this, network = agent(), op, call = std::move(call)] {
        int code = BAMBU_NETWORK_ERR_INVALID_HANDLE;
        std::string body;
        try {
            if (op->generation == m_generation && network && network->is_user_login() &&
                network->get_user_id() == op->account)
                code = call(*network, body);
        } catch (...) {
            // An SDK write can have reached the server before it threw.
        }
        return std::make_pair(code, json::parse(body, nullptr, false));
    };
    auto complete = [weak = weak_from_this(), op, reply = std::move(reply)](int code, json parsed) {
        auto owner = weak.lock();
        if (!owner || owner->closing())
            return;
        try {
            owner->guard(*op);
            reply(code, std::move(parsed));
        } catch (const ImportError &error) {
            owner->finish(op, error.what());
        } catch (const std::exception &error) {
            BOOST_LOG_TRIVIAL(error) << "Filament import cloud step failed: " << error.what();
            owner->finish(op, "cloud_step_failed");
        }
    };
    if (!m_app) {
        auto [code, parsed] = execute();
        complete(code, std::move(parsed));
        return;
    }
    if (m_network.joinable())
        m_network.join();
    m_network = std::thread([app = m_app, execute = std::move(execute), complete = std::move(complete)] {
        auto [code, parsed] = execute();
        app->CallAfter([complete, code, parsed = std::move(parsed)]() mutable {
            complete(code, std::move(parsed));
        });
    });
}

void FilamentImport::resolve_spool(const OperationPtr &op, std::function<void(const json&)> reply)
{
    if (op->creation.is_null()) {
        read_spool(op, std::move(reply));
        return;
    }
    const auto journal = load_creation(*op);
    if (journal.is_null()) {
        reply(nullptr);
        return;
    }
    if (const auto id = journal.value("spool_id", ""); !id.empty()) {
        op->result["spool_id"] = id;
        read_spool(op, std::move(reply));
        return;
    }

    // Without an acknowledged ID, only the exact marker can identify our roll.
    // A missing result is inconclusive. Never make a second POST for this key.
    request_cloud(op, [marker = op->marker](NetworkAgent &agent, std::string &body) {
        FilamentQueryParams query;
        json matches = json::array();
        do {
            std::string page;
            const int code = agent.get_filament_spools(query, &page);
            if (code != BAMBU_NETWORK_SUCCESS)
                return code;
            const auto response = json::parse(page);
            const auto &records = cloud_records(response);
            for (const auto &record : records) {
                if (wgtFilaManagerCloudSync::cloud_json_to_spool(record).note == marker)
                    matches.push_back(record);
            }
            query.offset += static_cast<int>(records.size());
            const auto &payload = response.is_object() && response.contains("data") ? response.at("data") : response;
            const int total = payload.is_object() ? payload.value("total", -1) : -1;
            if (records.empty() || (total >= 0 ? query.offset >= total : records.size() < size_t(query.limit))) {
                body = matches.dump();
                return BAMBU_NETWORK_SUCCESS;
            }
        } while (query.offset <= 1000000);
        return BAMBU_NETWORK_ERR_INVALID_HANDLE;
    }, [op, reply = std::move(reply)](int code, json result) {
        if (code != BAMBU_NETWORK_SUCCESS)
            throw ImportError(inventory_error(code));
        if (result.size() != 1) {
            op->result["spool_cloud"] = "creation_unconfirmed";
            throw ImportError(result.empty() ? "cloud_create_unconfirmed" : "spool_create_key_ambiguous");
        }
        reply(result.front());
    });
}

void FilamentImport::create_spool(const OperationPtr &op)
{
    const auto &expected = op->manifest.at("spool");
    FilamentSpool spool;
    spool.brand = expected.at("brand");
    spool.material_type = expected.at("material_type");
    spool.series = expected.at("series");
    spool.color_code = expected.at("color_code");
    spool.net_weight = expected.at("remaining_g");
    spool.initial_weight = expected.at("total_g");
    spool.filament_id = op->result.at("filament_id");
    spool.note = op->marker;
    auto body = wgtFilaManagerCloudSync::spool_to_cloud_json(spool, m_app ? nullptr : &m_bundle);
    // Studio's serializer defaults a missing weight to full. The manifest
    // supplies a confirmed value, including a possible zero.
    body["netWeight"] = expected.at("remaining_g");
    op->result["spool_cloud"] = "in_flight";
    save_creation(*op, {});
    write_receipt(*op);
    request_cloud(op, [body = body.dump()](NetworkAgent &agent, std::string &response) {
        return agent.create_filament_spool(body, &response);
    }, [this, op](int code, json response) {
        const auto &object = response.is_object() && response.contains("data") ? response.at("data") : response;
        std::string id;
        if (code == BAMBU_NETWORK_SUCCESS && object.is_object() && object.contains("id")) {
            const auto &value = object.at("id");
            if (value.is_string() || value.is_number_integer())
                id = spool_id({{"id", value.is_string() ? value.get<std::string>() : value.dump()}});
        }
        if (id.empty()) {
            op->result["cloud_code"] = code;
            finish(op, "cloud_create_unconfirmed");
            return;
        }
        op->result["spool_id"] = id;
        read_spool(op, [this, op, id](const json &record) {
            const auto created = wgtFilaManagerCloudSync::cloud_json_to_spool(record);
            check_spool(created, op->manifest.at("spool"), store());
            if (created.note != op->marker || created.filament_id != op->result.at("filament_id"))
                throw ImportError("cloud_create_readback_mismatch");
            op->previous_link = link(id);
            save_creation(*op, id); // Keep the ID before removing the server-side marker.
            update_spool(op, created, {{"note", op->creation.at("note")}});
        });
    });
}

void FilamentImport::read_spool(const OperationPtr &op, std::function<void(const json&)> reply)
{
    const auto id = op->result.at("spool_id").get<std::string>();
    request_cloud(op, [id](NetworkAgent &agent, std::string &body) {
        FilamentQueryParams query;
        query.spool_id = id;
        query.offset = 0;
        query.limit = 2;
        return agent.get_filament_spools(query, &body);
    }, [op, id, reply = std::move(reply)](int code, json result) {
        if (code != BAMBU_NETWORK_SUCCESS) {
            op->result["cloud_code"] = code;
            throw ImportError(code == 404 ? "spool_missing" : inventory_error(code));
        }
        reply(exact_cloud_record(result, id));
    });
}

void FilamentImport::ensure_receipt_directory()
{
    fs::create_directories(m_receipt_dir.parent_path());
    if (mkdir(m_receipt_dir.c_str(), 0700) != 0 && errno != EEXIST)
        throw ImportError("receipt_directory_unavailable");
    FileDescriptor parent{open(m_receipt_dir.parent_path().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC)};
    if (parent.fd < 0 || fsync(parent.fd) != 0)
        throw ImportError("receipt_directory_unavailable");
    struct stat info {};
    if (lstat(m_receipt_dir.c_str(), &info) != 0 || !S_ISDIR(info.st_mode) ||
        info.st_uid != geteuid() || (info.st_mode & 0077) != 0)
        throw ImportError("receipt_directory_not_private");
}

void durable_json(const fs::path &path, const json &value)
{
    const auto staged = path.parent_path() / (".receipt-" + new_id());
    try {
        FileDescriptor file{open(staged.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600)};
        const auto bytes = value.dump();
        size_t written = 0;
        while (file.fd >= 0 && written < bytes.size()) {
            const auto count = write(file.fd, bytes.data() + written, bytes.size() - written);
            if (count < 0 && errno == EINTR)
                continue;
            if (count <= 0)
                break;
            written += count;
        }
        if (written != bytes.size() || fsync(file.fd) != 0)
            throw ImportError("receipt_save_failed");
        fs::rename(staged, path);
        FileDescriptor directory{open(path.parent_path().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC)};
        if (directory.fd < 0 || fsync(directory.fd) != 0)
            throw ImportError("receipt_save_failed");
    } catch (...) {
        std::error_code ignored;
        fs::remove(staged, ignored);
        throw;
    }
}

void FilamentImport::save_creation(const Operation &op, const std::string &id)
{
    ensure_receipt_directory();
    const auto previous = load_creation(op);
    if (!previous.is_null() && (id.empty() ||
        (!previous.value("spool_id", "").empty() && previous.at("spool_id") != id)))
        throw ImportError("spool_create_key_conflict");
    durable_json(m_receipt_dir / ("create-" + op.result.at("create_key").get<std::string>() + ".json"),
        {{"account", op.account}, {"region", op.region}, {"creation", op.creation}, {"spool_id", id}});
}

json FilamentImport::load_creation(const Operation &op)
{
    const auto path = m_receipt_dir / ("create-" + op.result.at("create_key").get<std::string>() + ".json");
    if (fs::symlink_status(path).type() == fs::file_type::not_found)
        return nullptr;
    ensure_receipt_directory();
    const auto saved = read_json_file(path);
    if (saved.at("account") != op.account || saved.at("region") != op.region || saved.at("creation") != op.creation)
        throw ImportError("spool_create_key_conflict");
    return saved;
}

void FilamentImport::write_receipt(const Operation &op)
{
    ensure_receipt_directory();
    json receipt = {{"version", 1}, {"account", op.account}, {"region", op.region}, {"result", op.result}};
    if (op.result.at("status") == "ready") {
        receipt.update({{"expires_at", std::time(nullptr) +
            std::chrono::duration_cast<std::chrono::seconds>(op.expires - Clock::now()).count()},
            {"manifest", op.manifest}, {"confirmed_record", op.confirmed_record},
            {"previous_link", op.previous_link}, {"preset_snapshot", op.preset_snapshot},
            {"creation", op.creation}, {"marker", op.marker}});
    }
    durable_json(m_receipt_dir / (op.id + ".json"), receipt);
}

json FilamentImport::load_receipt(const std::string &id)
{
    const fs::path path = m_receipt_dir / (id + ".json");
    if (!fs::exists(path))
        return failure("operation_not_found");
    const json receipt = read_json_file(path);
    if (receipt.value("version", 0) != 1)
        return failure("receipt_version_mismatch");
    if (receipt.at("account") != account() || receipt.at("region") != m_config.get("region"))
        return failure("account_changed");
    json result = receipt.at("result");
    if (result.at("status") == "ready") {
        if (receipt.at("expires_at").get<std::time_t>() <= std::time(nullptr))
            result["status"] = "expired";
        return result;
    }
    if (result.at("status") == "queued" || result.at("status") == "applying") {
        result["status"] = "interrupted";
        if (result.at("spool_cloud") == "in_flight")
            result["spool_cloud"] = "in_flight_unknown";
    }
    report_preset_sync(result);
    return result;
}

void FilamentImport::sync_headless_presets(const OperationPtr &op)
{
    if (m_config.get("sync_user_preset") != "true")
        return;
    report_preset_sync(op->result);
    const auto &entries = op->result.at("presets");
    if (std::none_of(entries.begin(), entries.end(), [](const json &entry) { return entry.at("cloud") == "pending"; }))
        return;

    // Use Studio's settings list and diff serializer. Only publish presets
    // involved in the import, and never overwrite a remote preset by name.
    using Values = std::map<std::string, std::string>;
    std::map<std::pair<std::string, std::string>, std::set<std::string>> cloud_ids;
    auto *network = agent();
    const auto version = m_bundle.get_vendor_profile_version(PresetBundle::BBL_BUNDLE).to_string();
    const int code = network->get_setting_list2(version, [&cloud_ids](Values info) {
        cloud_ids[{info[BBL_JSON_KEY_TYPE], info[BBL_JSON_KEY_NAME]}].insert(info[BBL_JSON_KEY_SETTING_ID]);
        return true;
    }, nullptr, [] { return false; });
    std::map<std::string, Values> cloud_values;
    const bool readable = code == BAMBU_NETWORK_SUCCESS &&
        network->get_user_presets(&cloud_values) == BAMBU_NETWORK_SUCCESS;
    for (auto &[id, fields] : cloud_values)
        cloud_ids[{fields[BBL_JSON_KEY_TYPE], fields[BBL_JSON_KEY_NAME]}].insert(id);
    const auto comparable = [](Values fields) {
        for (const char *key : {BBL_JSON_KEY_SETTING_ID, BBL_JSON_KEY_UPDATE_TIME, BBL_JSON_KEY_NAME,
                                BBL_JSON_KEY_USER_ID, BBL_JSON_KEY_FROM})
            fields.erase(key);
        return fields;
    };

    const auto plans = prepare_presets(m_bundle, op->manifest, op->account);
    for (const auto *entry : plans.entries()) {
        guard(*op);
        const auto &name = entry->preset.name;
        auto &result = op->result["presets"][name];
        if (result.at("cloud") == "synced")
            continue;
        auto &collection = entry->preset.type == Preset::TYPE_FILAMENT ?
            static_cast<PresetCollection&>(m_bundle.filaments) : m_bundle.prints;
        Preset preset = exact_preset(collection, name, "preset_missing");
        if (preset.sync_info == "hold" || !preset.setting_id.empty() ||
            (!preset.sync_info.empty() && preset.sync_info != "create"))
            continue;
        if (!readable) {
            result["cloud_error"] = "preset_cloud_list_unavailable";
            continue;
        }
        if (!preset.inherits().empty()) {
            const auto &parent = exact_preset(collection, preset.inherits(), "preset_parent_missing");
            preset.base_id = parent.setting_id;
            if (preset.base_id.empty())
                continue;
        }
        Values values;
        if (m_bundle.get_differed_values_to_update(preset, values) != 0) {
            result["cloud_error"] = "preset_cloud_diff_unavailable";
            continue;
        }
        const auto match = cloud_ids.find({values.at(BBL_JSON_KEY_TYPE), name});
        std::string id;
        if (match != cloud_ids.end()) {
            if (match->second.size() == 1) {
                const auto &candidate = *match->second.begin();
                const auto remote = cloud_values.find(candidate);
                if (!candidate.empty() && remote != cloud_values.end() &&
                    comparable(values) == comparable(remote->second)) {
                    id = candidate;
                    const auto timestamp = remote->second.find(BBL_JSON_KEY_UPDATE_TIME);
                    if (timestamp != remote->second.end())
                        values[BBL_JSON_KEY_UPDATE_TIME] = timestamp->second;
                }
            }
            if (id.empty()) {
                result["cloud"] = "conflict";
                result["cloud_error"] = "preset_cloud_name_conflict";
                continue;
            }
        } else {
            unsigned int http_code = 0;
            id = network->request_setting_id(name, &values, &http_code);
            guard(*op);
            if (id.empty()) {
                result["cloud"] = "pending";
                result["cloud_error"] = "preset_cloud_upload_unconfirmed";
                result["cloud_code"] = http_code;
                continue;
            }
        }
        const auto update_time = std::atoll(values[BBL_JSON_KEY_UPDATE_TIME].c_str());
        collection.set_sync_info_and_save(name, id, "", update_time);
    }
}

void FilamentImport::report_preset_sync(json &result)
{
    const bool enabled = m_config.get("sync_user_preset") == "true";
    for (auto it = result["presets"].begin(); it != result["presets"].end(); ++it) {
        auto &entry = it.value();
        auto &bundle = m_bundle;
        auto &collection = entry.at("kind") == "filament" ? static_cast<PresetCollection&>(bundle.filaments) :
                                                             static_cast<PresetCollection&>(bundle.prints);
        std::lock_guard<PresetCollection> lock(collection);
        const Preset *preset = collection.find_preset(it.key(), false, true);
        if (preset && !preset->setting_id.empty() && preset->sync_info.empty()) {
            entry["cloud"] = "synced";
            entry["setting_id"] = preset->setting_id;
            entry.erase("cloud_error");
            entry.erase("cloud_code");
            continue;
        }
        if (entry.contains("cloud_error"))
            continue;
        if (!preset || !preset->is_user())
            entry["cloud"] = "unavailable";
        else if (preset->sync_info == "hold")
            entry["cloud"] = "held";
        else if (!enabled)
            entry["cloud"] = "disabled";
        else if (preset->base_id.empty() && !preset->inherits().empty())
            entry["cloud"] = "waiting_for_parent_id";
        else
            entry["cloud"] = "pending";
    }
}

json FilamentImport::status(const std::string &id)
{
    auto it = m_operations.find(id);
    if (it == m_operations.end())
        return load_receipt(id);
    const auto &op = it->second;
    if (op->account != account() || op->region != m_config.get("region"))
        return failure("account_changed");
    json result = op->result;
    if (op->applying)
        report_preset_sync(result);
    else if (result.at("status") == "ready" && op->expires <= Clock::now())
        result["status"] = "expired";
    return result;
}

void FilamentImport::finish(const OperationPtr &op, const std::string &error)
{
    bool changed = false;
    for (const auto &preset : op->result.value("presets", json::object()))
        changed |= preset.at("local") == "saved";
    if (op->result.contains("spool_cloud")) {
        auto &cloud = op->result["spool_cloud"];
        if (cloud == "in_flight")
            cloud = "in_flight_unknown";
        changed |= cloud == "acknowledged" || cloud == "verified" || cloud == "in_flight_unknown";
    }
    op->result["status"] = error.empty() ? "complete" : changed ? "partial" : "failed";
    if (!error.empty())
        op->result["error"] = error;
    if (op->applying) {
        try {
            write_receipt(*op);
        } catch (const std::exception &) {
            op->result["receipt_error"] = "receipt_save_failed";
        }
    }
    if (m_active == op)
        m_active.reset();
    if (auto done = std::move(op->queue_done))
        done();
}

// All current GUI builds take a shared data-directory lease before loading
// AppConfig. The noninteractive process holds the exclusive lease until it exits.
int open_data_lease()
{
    const fs::path cache = fs::path(data_dir()) / "cache";
    fs::create_directories(cache);
    return open((cache / "filament-import.lock").c_str(), O_NOFOLLOW | O_CLOEXEC | O_RDWR | O_CREAT, 0600);
}

bool legacy_studio_running()
{
    // Older Studio builds use a process-scoped fcntl lock named after the
    // executable. Never edit their data directory through the fallback.
    for (const auto &entry : fs::directory_iterator(fs::path(data_dir()) / "cache")) {
        const std::string name = entry.path().stem().string();
        if (entry.path().extension() != ".lock" || name.empty() ||
            name.find_first_not_of("0123456789") != std::string::npos)
            continue;
        FileDescriptor lock{open(entry.path().c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK)};
        if (lock.fd < 0)
            continue;
        struct flock query {};
        query.l_type = F_WRLCK;
        query.l_whence = SEEK_SET;
        query.l_len = 1;
        if (fcntl(lock.fd, F_GETLK, &query) == 0 && query.l_type != F_UNLCK)
            return true;
    }
    return false;
}

json headless_request(const json &request)
{
    AppConfig config;
    if (data_dir().empty() || !fs::is_directory(data_dir()) || !config.exists())
        return failure("studio_data_dir_not_initialized");
    FileDescriptor lock{open_data_lease()};
    if (lock.fd < 0)
        return failure("studio_data_lock_unavailable");
    if (flock(lock.fd, LOCK_EX | LOCK_NB) != 0 || legacy_studio_running())
        return failure("studio_data_in_use");

    if (!config.load().empty())
        return failure("studio_config_unreadable");
    const auto available = [&config](bool backup) {
        if (NetworkAgent::initialize_network_module(backup, !config.get_bool("ignore_module_cert")) == 0 &&
            NetworkAgent::get_bambu_source_entry() &&
            NetworkAgent::get_version().compare(0, 8, SLIC3R_VERSION, 0, 8) == 0)
            return true;
        NetworkAgent::unload_network_module();
        return false;
    };
    if (!available(false) && !available(true))
        return failure("network_plugin_unavailable");
    NetworkAgent network(data_dir());
    network.set_config_dir(data_dir());
    network.init_log();
    network.set_cert_file(resources_dir() + "/cert", "slicer_base64.cer");
    network.set_extra_http_header(studio_http_headers(&config, config.get("language")));
    network.set_country_code(config.get_country_code());
    network.start();
    if (!network.is_user_login())
        return failure("sign_in_required");
    const auto user = network.get_user_id();
    if (!safe_name(user))
        return failure("sign_in_required");
    const auto folder = config.get("preset_folder");
    if (!folder.empty() && folder != user)
        return failure("account_changed");
    config.set("preset_folder", user);
    if (!network.is_server_connected()) {
        network.connect_server();
        const auto deadline = Clock::now() + std::chrono::seconds(4);
        while (!network.is_server_connected() && network.is_user_login() && Clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    if (!network.is_user_login())
        return failure("sign_in_required");

    PresetBundle bundle;
    AppConfig selections = config;
    bundle.set_default_suppressed(true);
    const auto loaded = bundle.load_presets(selections, ForwardCompatibilitySubstitutionRule::EnableSystemSilent);
    if (!loaded.second.empty())
        return failure("studio_presets_unreadable");
    return std::make_shared<FilamentImport>(config, bundle, nullptr, &network)->handle(request);
}

std::shared_ptr<FilamentImport> service;

} // namespace

void lock_filament_import_gui_data()
{
    static const FileDescriptor lock{open_data_lease()};
    if (lock.fd < 0 || flock(lock.fd, LOCK_SH) != 0)
        BOOST_LOG_TRIVIAL(warning) << "Could not acquire the filament import data directory lock";
}

int run_filament_import_headless()
{
    // Keep stdout for the protocol even when the network SDK prints to stdout.
    FileDescriptor output{dup(STDOUT_FILENO)};
    if (output.fd < 0 || dup2(STDERR_FILENO, STDOUT_FILENO) < 0)
        return 1;
    json result;
    try {
        std::string request(64 * 1024 + 1, '\0');
        std::cin.read(request.data(), request.size());
        request.resize(std::cin.gcount());
        result = request.size() <= 64 * 1024 ? headless_request(json::parse(request)) : failure("request_too_large");
    } catch (const json::exception &) {
        result = failure("invalid_request");
    } catch (const std::exception &error) {
        BOOST_LOG_TRIVIAL(error) << "Noninteractive filament import failed: " << error.what();
        result = failure("headless_request_failed");
    }
    const std::string bytes = result.dump() + "\n";
    size_t written = 0;
    while (written < bytes.size()) {
        const auto count = write(output.fd, bytes.data() + written, bytes.size() - written);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            return 1;
        written += count;
    }
    return 0;
}

void start_filament_import(GUI_App &app)
{
    if (!app.is_editor() || !app.fila_manager_cloud_disp() || service)
        return;
    try {
        auto owner = std::make_shared<FilamentImport>(*app.app_config, *app.preset_bundle, &app);
        owner->start();
        service = std::move(owner);
    } catch (const std::exception &error) {
        BOOST_LOG_TRIVIAL(warning) << "Filament import service unavailable: " << error.what();
    }
}

void stop_filament_import()
{
    if (service) {
        service->stop();
        service.reset();
    }
}

void invalidate_filament_import_session()
{
    if (service)
        service->invalidate();
}

} // namespace Slic3r::GUI

#endif

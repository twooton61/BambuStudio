#include "FilamentImport.hpp"

#ifdef __linux__

#include "FilamentImportSocket.hpp"
#include "wgtFilaManagerCloudDispatcher.h"
#include "wgtFilaManagerCloudSync.h"
#include "slic3r/GUI/DeviceWeb/DeviceWebPage.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/MainFrame.hpp"
#include "slic3r/GUI/Tab.hpp"
#include "slic3r/Utils/NetworkAgent.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/PresetImport.hpp"
#include "libslic3r/Utils.hpp"

#include <boost/algorithm/string/predicate.hpp>
#include <boost/log/trivial.hpp>
#include <boost/uuid/random_generator.hpp>
#include <boost/uuid/uuid_io.hpp>
#include <wx/dialog.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <future>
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
    return id.size() == 36 && id.find_first_not_of("0123456789abcdef-") == std::string::npos;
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
    return name.size() <= 160 && name != "." && name != ".." &&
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
    PresetPlan filament;
    PresetPlan process;
};

PresetPlan prepare_preset(PresetCollection &collection, const json &input, const char *type,
                          const PresetWithVendorProfile &printer, const std::string &family_id)
{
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
    const Preset *parent = inherits.empty() ? nullptr : &exact_preset(collection, inherits, "preset_parent_missing");
    const bool filament = collection.type() == Preset::TYPE_FILAMENT;
    if (filament) {
        const auto *names = raw.option<ConfigOptionStrings>("filament_settings_id");
        if (!names || names->values != std::vector<std::string>{name} ||
            raw.has("print_settings_id") || raw.has("printer_settings_id"))
            throw ImportError("invalid_filament_preset_identity: " + name);
        const std::string supplied = metadata["filament_id"];
        if ((!supplied.empty() && supplied != family_id) || (parent && parent->filament_id != family_id))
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
    PreparedPresetConfig prepared = prepare_preset_config(collection, std::move(raw));
    if (!prepared.missing_parent.empty())
        throw ImportError("preset_parent_missing: " + prepared.missing_parent);

    Preset preset(collection.type(), name);
    preset.version = *version;
    preset.config = std::move(prepared.config);
    preset.filament_id = filament ? family_id : std::string();
    preset.base_id = parent ? parent->setting_id : std::string();
    preset.file = collection.path_from_name(name, parent == nullptr);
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

PresetPlans prepare_presets(PresetBundle &presets, const json &manifest)
{
    std::lock_guard<PresetCollection> printer_lock(presets.printers);
    std::lock_guard<PresetCollection> filament_lock(presets.filaments);
    std::lock_guard<PresetCollection> process_lock(presets.prints);
    const Preset &printer = exact_preset(presets.printers, required_string(manifest, "printer_preset"), "printer_preset_missing");
    if (printer.printer_technology() != ptFFF)
        throw ImportError("printer_preset_requires_fff");
    const Preset &family = exact_preset(presets.filaments, required_string(manifest, "family_preset"), "filament_family_missing");
    if (!family.is_user() || !family.inherits().empty() || family.filament_id.empty() || family.filament_id == "null")
        throw ImportError("existing_custom_filament_family_required");

    const std::string material = required_string(manifest.at("spool"), "material_type");
    const std::string vendor = required_string(manifest.at("spool"), "brand");
    if (family.config.get_filament_type() != material || !boost::iequals(family.config.get_filament_vendor(), vendor))
        throw ImportError("filament_family_material_mismatch");

    const auto target = presets.printers.get_preset_with_vendor_profile(printer);
    auto filament = prepare_preset(presets.filaments, manifest.at("filament"), "filament", target, family.filament_id);
    auto process = prepare_preset(presets.prints, manifest.at("process"), "process", target, {});
    if (filament.preset.config.get_filament_type() != material ||
        !boost::iequals(filament.preset.config.get_filament_vendor(), vendor))
        throw ImportError("filament_preset_material_mismatch");
    return {printer, family.filament_id, std::move(filament), std::move(process)};
}

bool same_presets(const PresetPlans &left, const PresetPlans &right)
{
    return left.printer.config == right.printer.config && left.family_id == right.family_id &&
        left.filament.preset.config == right.filament.preset.config && left.process.preset.config == right.process.preset.config &&
        left.filament.preset.file == right.filament.preset.file && left.process.preset.file == right.process.preset.file &&
        left.filament.preset.base_id == right.filament.preset.base_id && left.process.preset.base_id == right.process.preset.base_id;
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

bool modal_open()
{
    for (wxWindow *window : wxTopLevelWindows) {
        auto *dialog = dynamic_cast<wxDialog*>(window);
        if (dialog && dialog->IsModal())
            return true;
    }
    return false;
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
    PresetPlans presets;
    std::string previous_link;
    bool applying = false;
    std::function<void()> queue_done;
};

class FilamentImport : public std::enable_shared_from_this<FilamentImport> {
public:
    explicit FilamentImport(GUI_App &app)
        : m_app(app)
        , m_data_dir(fs::canonical(data_dir()).string())
        , m_receipt_dir(fs::path(m_data_dir) / "cache" / "filament-import")
    {}

    void start();
    void stop();
    void invalidate() { ++m_generation; }

private:
    using OperationPtr = std::shared_ptr<Operation>;
    using CloudCall = std::function<int(NetworkAgent&, std::string&)>;
    using CloudReply = std::function<void(int, json)>;

    json handle(const json &request);
    json context();
    json plan(const json &manifest);
    json list(int offset);
    OperationPtr begin_read();
    json apply(const std::string &id);
    json status(const std::string &id);
    void apply_queued(const OperationPtr &op);
    void verify_cloud(const OperationPtr &op);
    void finish(const OperationPtr &op, const std::string &error = {});
    void guard(const Operation &op, bool writing = false);
    void request_cloud(const OperationPtr &op, CloudCall call, CloudReply reply);
    void read_spool(const OperationPtr &op, std::function<void(const json&)> reply);
    void write_receipt(const Operation &op);
    json load_receipt(const std::string &id);
    void report_preset_sync(json &result);
    std::string account() const;

    GUI_App &m_app;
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
        [weak = weak_from_this(), app = &m_app](json request, const std::atomic<bool> &stopping) {
            auto promise = std::make_shared<std::promise<json>>();
            auto cancelled = std::make_shared<std::atomic<bool>>(false);
            auto future = promise->get_future();
            app->CallAfter([weak, request = std::move(request), promise, cancelled] {
                if (*cancelled)
                    return;
                auto owner = weak.lock();
                promise->set_value(owner && !owner->m_app.is_closing() ? owner->handle(request) : failure("studio_closing"));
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
    auto *agent = m_app.getAgent();
    return agent && agent->is_user_login() ? agent->get_user_id() : std::string();
}

json FilamentImport::context()
{
    auto *agent = m_app.getAgent();
    const std::string user = account();
    return {{"status", "complete"}, {"studio_version", SLIC3R_VERSION}, {"data_dir", m_data_dir},
        {"account", user}, {"signed_in", !user.empty()}, {"online", agent && agent->is_server_connected()},
        {"preset_folder", m_app.app_config->get("preset_folder")}, {"region", m_app.app_config->get("region")},
        {"prepare_printer_preset", m_app.preset_bundle->printers.get_edited_preset().name}};
}

void FilamentImport::guard(const Operation &op, bool writing)
{
    if (m_app.is_closing())
        throw ImportError("studio_closing");
    if (op.generation != m_generation || op.account != account() ||
        op.account != m_app.app_config->get("preset_folder") ||
        op.region != m_app.app_config->get("region"))
        throw ImportError("account_changed");
    if (writing) {
        if (modal_open())
            throw ImportError("studio_dialog_open");
        const auto *page = m_app.mainframe->web_device();
        // The WebView can hold a draft edit even though wx has no modal open.
        if (page && page->IsShown())
            throw ImportError("filament_manager_tab_open");
    }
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
    op->region = m_app.app_config->get("region");
    op->generation = m_generation;
    op->expires = Clock::now() + std::chrono::minutes(10);
    guard(*op);
    if (!m_app.getAgent()->is_server_connected())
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
            if (code != BAMBU_NETWORK_SUCCESS)
                throw ImportError("inventory_read_failed");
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
    const std::string id = spool_id(expected);
    if (manifest.contains("note") && (!manifest.at("note").is_string() ||
        manifest.at("note").get_ref<const std::string&>().size() > 200))
        throw ImportError("invalid_spool_note");
    for (const char *key : {"remaining_g", "total_g"}) {
        if (!expected.contains(key))
            continue;
        const auto &value = expected.at(key);
        if (!value.is_number_integer() || value.get<double>() < 0 || value.get<double>() > 999999999)
            throw ImportError(std::string("invalid_weight: ") + key);
    }
    if ((expected.contains("total_g") && expected.at("total_g") == 0) ||
        (expected.contains("total_g") && expected.contains("remaining_g") && expected.at("remaining_g") > expected.at("total_g")))
        throw ImportError("invalid_spool_weights");

    auto op = begin_read();
    op->manifest = manifest;
    op->presets = prepare_presets(*m_app.preset_bundle, manifest);

    op->result = {
        {"status", "planning"}, {"operation_id", op->id}, {"context", context()},
        {"printer_preset", op->presets.printer.name}, {"filament_id", op->presets.family_id},
        {"spool_id", id}, {"presets", json::object()},
        {"spool_cloud", "not_started"}, {"slicer_link_local", "not_started"}
    };
    op->previous_link = get_spool_slicer_preset(id);
    for (const auto *entry : {&op->presets.filament, &op->presets.process}) {
        op->result["presets"][entry->preset.name] = {
            {"local", entry->reuse ? "reuse" : "install"}, {"cloud", "unverified"},
            {"kind", entry->preset.type == Preset::TYPE_FILAMENT ? "filament" : "process"}
        };
    }

    m_operations.emplace(op->id, op);
    m_active = op;
    try {
        read_spool(op, [this, op](const json &record) {
            const auto spool = wgtFilaManagerCloudSync::cloud_json_to_spool(record);
            check_spool(spool, op->manifest.at("spool"), m_app.fila_manager_store());
            op->confirmed_record = record;
            op->result["spool"] = {{"brand", spool.brand}, {"material_type", spool.material_type},
                {"color_code", spool.color_code}, {"remaining_g", spool.net_weight},
                {"total_g", spool.effective_total_net_weight()}};
            op->result["spool_patch"] = spool_patch(spool, op->manifest, op->presets.family_id);
            op->result["slicer_preset"] = op->presets.filament.preset.name;
            op->result["plan_id"] = op->id;
            op->result["status"] = "ready";
            m_active.reset();
        });
    } catch (...) {
        finish(op, "inventory_request_failed");
    }
    return op->result;
}

json FilamentImport::apply(const std::string &id)
{
    auto it = m_operations.find(id);
    if (it == m_operations.end())
        return load_receipt(id);
    const auto &op = it->second;
    if (op->account != account() || op->region != m_app.app_config->get("region"))
        throw ImportError("account_changed");
    if (op->applying)
        return status(id);
    if (op->result.at("status") != "ready" || op->expires <= Clock::now())
        throw ImportError("plan_not_ready_or_expired");
    if (m_active)
        throw ImportError("filament_import_busy");
    guard(*op, true);

    op->result["status"] = "queued";
    try {
        write_receipt(*op);
    } catch (...) {
        op->result["status"] = "ready";
        throw;
    }
    op->applying = true;
    m_active = op;
    m_app.fila_manager_cloud_disp()->enqueue_spool_import(
        [weak = weak_from_this(), op](std::function<void()> done) {
            if (auto owner = weak.lock(); owner && !owner->m_app.is_closing()) {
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
        guard(*op, true);
        op->result["status"] = "applying";
        read_spool(op, [this, op](const json &record) {
            guard(*op, true);
            if (record != op->confirmed_record ||
                get_spool_slicer_preset(op->result.at("spool_id").get<std::string>()) != op->previous_link)
                throw ImportError("spool_changed_since_plan");

            const auto spool = wgtFilaManagerCloudSync::cloud_json_to_spool(record);
            check_spool(spool, op->manifest.at("spool"), m_app.fila_manager_store());
            auto &bundle = *m_app.preset_bundle;
            const auto current = prepare_presets(bundle, op->manifest);
            if (!same_presets(current, op->presets))
                throw ImportError("presets_changed_since_plan");

            const auto active_printer = bundle.printers.get_edited_preset_with_vendor_profile();
            const auto save = [&](PresetCollection &collection, const PresetPlan &plan) {
                const bool compatible = is_compatible_with_printer(
                    collection.get_preset_with_vendor_profile(plan.preset), active_printer);
                install_preset(collection, plan, op->account, compatible);
                op->result["presets"][plan.preset.name]["local"] = plan.reuse ? "reused" : "saved";
                write_receipt(*op);
                if (!plan.reuse) {
                    for (auto *tab : m_app.tabs_list) {
                        if (tab->type() == plan.preset.type)
                            tab->update_tab_ui(false);
                    }
                }
            };
            save(bundle.filaments, current.filament);
            save(bundle.prints, current.process);

            const auto patch = spool_patch(spool, op->manifest, current.family_id);
            if (patch.empty()) {
                verify_cloud(op);
                return;
            }
            json body = wgtFilaManagerCloudSync::spool_to_cloud_update_json(spool, patch);
            body["id"] = std::stoll(spool.spool_id);
            op->result["spool_cloud"] = "in_flight";
            write_receipt(*op); // Durable before the only cloud write.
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
        });
    } catch (const ImportError &error) {
        finish(op, error.what());
    } catch (const std::exception &error) {
        BOOST_LOG_TRIVIAL(error) << "Filament import startup failed: " << error.what();
        finish(op, "apply_failed");
    }
}

void FilamentImport::verify_cloud(const OperationPtr &op)
{
    read_spool(op, [this, op](const json &record) {
        auto spool = wgtFilaManagerCloudSync::cloud_json_to_spool(record);
        check_spool(spool, op->manifest.at("spool"), m_app.fila_manager_store());
        if (!spool_patch(spool, op->manifest, op->presets.family_id).empty())
            throw ImportError("cloud_readback_mismatch");
        op->result["spool_cloud"] = "verified";
        write_receipt(*op);

        guard(*op, true);
        if (get_spool_slicer_preset(spool.spool_id) != op->previous_link)
            throw ImportError("slicer_link_changed_since_plan");
        auto &bundle = *m_app.preset_bundle;
        const auto current = prepare_presets(bundle, op->manifest);
        if (!same_presets(current, op->presets) || !current.filament.reuse)
            throw ImportError("slicer_preset_changed_since_plan");
        const std::string &name = current.filament.preset.name;
        if (op->previous_link != name) {
            set_spool_slicer_preset(spool.spool_id, name);
            op->result["slicer_link_local"] = "save_unverified";
        }
        const json saved = read_json_file(m_app.app_config->config_path());
        if (saved.value("spool_slicer_presets", json::object()).value(spool.spool_id, "") != name)
            throw ImportError("slicer_link_not_persisted");
        op->result["slicer_link_local"] = op->previous_link == name ? "reused" : "saved";
        op->result["slicer_link_usable_for_target"] = true;

        if (auto *store = m_app.fila_manager_store()) {
            if (store->get_spool(spool.spool_id)) {
                // Preserve local device/weight history. The page will obtain
                // the rest of the server record on its next normal refresh.
                store->apply_patch(spool.spool_id, {{"setting_id", spool.filament_id}, {"note", spool.note}});
                store->mark_synced(spool.spool_id, true);
            }
        }
        finish(op);
    });
}

void FilamentImport::request_cloud(const OperationPtr &op, CloudCall call, CloudReply reply)
{
    if (m_network.joinable())
        m_network.join();
    auto *agent = m_app.getAgent();
    m_network = std::thread([this, weak = weak_from_this(), agent, op, call = std::move(call), reply = std::move(reply)] {
        int code = BAMBU_NETWORK_ERR_INVALID_HANDLE;
        std::string body;
        try {
            if (op->generation == m_generation && agent && agent->is_user_login() &&
                agent->get_user_id() == op->account)
                code = call(*agent, body);
        } catch (...) {
            // The outcome of an SDK write that throws is unknown.
        }
        json parsed = json::parse(body, nullptr, false);
        m_app.CallAfter([weak, op, reply, code, parsed = std::move(parsed)]() mutable {
            auto owner = weak.lock();
            if (!owner || owner->m_app.is_closing())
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
            throw ImportError(code == 404 ? "spool_missing" : "inventory_read_failed");
        }
        reply(exact_cloud_record(result, id));
    });
}

void FilamentImport::write_receipt(const Operation &op)
{
    fs::create_directories(m_receipt_dir.parent_path());
    if (mkdir(m_receipt_dir.c_str(), 0700) != 0 && errno != EEXIST)
        throw ImportError("receipt_directory_unavailable");
    struct stat info {};
    if (lstat(m_receipt_dir.c_str(), &info) != 0 || !S_ISDIR(info.st_mode) ||
        info.st_uid != geteuid() || (info.st_mode & 0077) != 0)
        throw ImportError("receipt_directory_not_private");
    const fs::path receipt = m_receipt_dir / (op.id + ".json");
    const fs::path staged = m_receipt_dir / (op.id + ".tmp");
    try {
        std::ofstream output(staged);
        output.exceptions(std::ios::badbit | std::ios::failbit);
        output << json{{"version", 1}, {"account", op.account}, {"region", op.region}, {"result", op.result}}.dump();
        output.close();
        fs::rename(staged, receipt);
    } catch (...) {
        std::error_code ignored;
        fs::remove(staged, ignored);
        throw ImportError("receipt_save_failed");
    }
}

json FilamentImport::load_receipt(const std::string &id)
{
    const fs::path path = m_receipt_dir / (id + ".json");
    if (!fs::exists(path))
        return failure("operation_not_found");
    const json receipt = read_json_file(path);
    if (receipt.value("version", 0) != 1)
        return failure("receipt_version_mismatch");
    if (receipt.at("account") != account() || receipt.at("region") != m_app.app_config->get("region"))
        return failure("account_changed");
    json result = receipt.at("result");
    if (result.at("status") == "queued" || result.at("status") == "applying") {
        result["status"] = "interrupted";
        if (result.at("spool_cloud") == "in_flight")
            result["spool_cloud"] = "in_flight_unknown";
    }
    report_preset_sync(result);
    return result;
}

void FilamentImport::report_preset_sync(json &result)
{
    const bool enabled = m_app.app_config->get("sync_user_preset") == "true";
    for (auto it = result["presets"].begin(); it != result["presets"].end(); ++it) {
        auto &entry = it.value();
        auto &bundle = *m_app.preset_bundle;
        auto &collection = entry.at("kind") == "filament" ? static_cast<PresetCollection&>(bundle.filaments) :
                                                             static_cast<PresetCollection&>(bundle.prints);
        std::lock_guard<PresetCollection> lock(collection);
        const Preset *preset = collection.find_preset(it.key(), false, true);
        if (!preset || !preset->is_user())
            entry["cloud"] = "unavailable";
        else if (preset->sync_info == "hold")
            entry["cloud"] = "held";
        else if (!preset->setting_id.empty() && preset->sync_info.empty()) {
            entry["cloud"] = "synced";
            entry["setting_id"] = preset->setting_id;
        } else if (!enabled)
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
    if (op->account != account() || op->region != m_app.app_config->get("region"))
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

std::shared_ptr<FilamentImport> service;

} // namespace

void start_filament_import(GUI_App &app)
{
    if (!app.is_editor() || !app.fila_manager_cloud_disp() || service)
        return;
    try {
        auto owner = std::make_shared<FilamentImport>(app);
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

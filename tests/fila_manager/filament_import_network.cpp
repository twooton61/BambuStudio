// Minimal SDK fixture for the Linux filament-import integration test.
// All requests are handled against the test's temporary JSON inventory.
#include "slic3r/Utils/bambu_networking.hpp"
#include "nlohmann/json.hpp"

#include <filesystem>
#include <fstream>
#include <mutex>

namespace {

using json = nlohmann::json;
std::filesystem::path fixture;
std::mutex inventory_mutex;
bool has_studio_headers = false;

json inventory()
{
    std::ifstream input(fixture / "inventory.json");
    return json::parse(input);
}

void save(const json &inventory)
{
    auto temporary = fixture / "inventory.tmp";
    std::ofstream(temporary) << inventory.dump();
    std::filesystem::rename(temporary, fixture / "inventory.json");
}

std::string mode()
{
    std::ifstream input(fixture / "mode");
    std::string value;
    std::getline(input, value);
    return value;
}

} // namespace

extern "C" {

std::string bambu_network_get_version() { return BAMBU_NETWORK_AGENT_VERSION; }
void *bambu_network_create_agent(std::string) {
    fixture = std::getenv("BAMBU_FILAMENT_TEST_FIXTURE");
    std::ofstream(fixture / "sessions", std::ios::app)
        << (std::getenv("DISPLAY") || std::getenv("WAYLAND_DISPLAY") ? "display" : "headless") << '\n';
    return &fixture;
}
int bambu_network_set_extra_http_header(void *, std::map<std::string, std::string> headers)
{
    has_studio_headers = headers["X-BBL-Client-Type"] == "slicer" &&
        !headers["X-BBL-Client-Version"].empty() && headers["X-BBL-OS-Type"] == "linux";
    return 0;
}

bool bambu_network_is_user_login(void *) { return mode() != "signed-out"; }
bool bambu_network_is_server_connected(void *) { return true; }
std::string bambu_network_get_user_id(void *) { return mode() == "other-account" ? "other" : "fixture"; }
std::string bambu_network_get_user_name(void *) { return "Test account"; }

int bambu_network_get_filament_spools(void *, BBL::FilamentQueryParams query, std::string *response)
{
    std::lock_guard<std::mutex> lock(inventory_mutex);
    if (!has_studio_headers)
        return 400;
    const auto state = inventory();
    const auto &records = state.at("spools");
    json hits = json::array();
    for (const auto &item : records) {
        if (!query.spool_id.empty()) {
            if (std::to_string(item.at("id").get<int>()) == query.spool_id)
                hits.push_back(item);
        }
    }
    if (query.spool_id.empty()) {
        const int end = std::min(static_cast<int>(records.size()), query.offset + query.limit);
        for (int index = query.offset; index < end; ++index)
            hits.push_back(records.at(index));
    }
    const size_t total = query.spool_id.empty() ? records.size() : hits.size();
    *response = json{{"total", total}, {"hits", hits}}.dump();
    return 0;
}

int bambu_network_update_filament_spool(void *, std::string id, std::string request, std::string *)
{
    std::lock_guard<std::mutex> lock(inventory_mutex);
    auto state = inventory();
    const json patch = json::parse(request);
    state["puts"].push_back(patch);
    const auto behavior = mode();
    if (behavior != "404") {
        for (auto &item : state["spools"]) {
            if (std::to_string(item.at("id").get<int>()) == id) {
                item.update(patch);
                break;
            }
        }
    }
    save(state);
    return behavior == "404" ? 404 : behavior == "timeout_after_write" ? BAMBU_NETWORK_ERR_TIMEOUT : 0;
}

int bambu_network_create_filament_spool(void *, std::string request, std::string *response)
{
    std::lock_guard<std::mutex> lock(inventory_mutex);
    auto state = inventory();
    state["creates"] = state.at("creates").get<int>() + 1;
    const auto behavior = mode();
    if (behavior == "timeout_without_create") {
        save(state);
        return BAMBU_NETWORK_ERR_TIMEOUT;
    }
    auto spool = json::parse(request);
    if (spool.value("rolls", 0) != 1 || spool.value("createType", "") != "manual" ||
        spool.contains("RFID") || spool.contains("id"))
        return 400;
    spool["id"] = 25 + state.at("creates").get<int>();
    state["spools"].push_back(spool);
    save(state);
    if (behavior == "exit_after_create")
        std::_Exit(88);
    *response = json{{"data", {{"id", spool.at("id")}}}}.dump();
    return 0;
}

int bambu_network_get_setting_list2(void *, std::string, BBL::CheckFn check, BBL::ProgressFn, BBL::WasCancelledFn)
{
    const auto state = inventory();
    for (const auto &entry : state.at("settings"))
        check(entry.get<std::map<std::string, std::string>>());
    return 0;
}

int bambu_network_get_user_presets(void *, std::map<std::string, std::map<std::string, std::string>> *presets)
{
    const auto state = inventory();
    *presets = state.at("settings").get<std::map<std::string, std::map<std::string, std::string>>>();
    return 0;
}

std::string bambu_network_request_setting_id(void *, std::string name,
    std::map<std::string, std::string> *values, unsigned int *code)
{
    std::lock_guard<std::mutex> lock(inventory_mutex);
    auto state = inventory();
    auto &settings = state.at("settings");
    for (const auto &existing : settings) {
        if (existing.at("name") == name && existing.at("type") == values->at("type")) {
            *code = 409;
            return {};
        }
    }
    const auto id = "fixture-setting-" + std::to_string(settings.size() + 1);
    (*values)["name"] = name;
    (*values)["setting_id"] = id;
    settings[id] = *values;
    save(state);
    *code = 200;
    return id;
}

} // extern "C"

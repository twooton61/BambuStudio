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
    return &fixture;
}
bool bambu_network_is_user_login(void *) { return true; }
bool bambu_network_is_server_connected(void *) { return true; }
std::string bambu_network_get_user_id(void *) { return mode() == "other-account" ? "other" : "fixture"; }
std::string bambu_network_get_user_name(void *) { return "Test account"; }

int bambu_network_get_filament_spools(void *, BBL::FilamentQueryParams query, std::string *response)
{
    std::lock_guard<std::mutex> lock(inventory_mutex);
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

int bambu_network_create_filament_spool(void *, std::string, std::string *)
{
    std::lock_guard<std::mutex> lock(inventory_mutex);
    auto state = inventory();
    state["creates"] = state.at("creates").get<int>() + 1;
    save(state);
    return 500;
}

} // extern "C"

#ifndef slic3r_FilamentImportSocket_hpp_
#define slic3r_FilamentImportSocket_hpp_

#ifdef __linux__

#include "nlohmann/json.hpp"

#include <atomic>
#include <functional>
#include <string>
#include <thread>

namespace Slic3r::GUI {

class FilamentImportSocket {
public:
    using Request = std::function<nlohmann::json(nlohmann::json, const std::atomic<bool>&)>;
    FilamentImportSocket(const std::string &data_dir, Request request);
    ~FilamentImportSocket();

private:
    void listen(const Request &request);

    std::string m_path;
    int m_lock = -1;
    int m_listener = -1;
    std::atomic<bool> m_stopping{false};
    std::thread m_worker;
};

} // namespace Slic3r::GUI

#endif
#endif

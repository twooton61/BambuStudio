#include "FilamentImportSocket.hpp"

#ifdef __linux__

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iomanip>
#include <sstream>
#include <stdexcept>
#include <system_error>

#include <fcntl.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace Slic3r::GUI {
namespace {

using json = nlohmann::json;
constexpr size_t max_packet = 64 * 1024;

struct Connection {
    int fd;
    ~Connection() { if (fd >= 0) close(fd); }
};

void require_private_dir(const std::string &path)
{
    struct stat info {};
    if (lstat(path.c_str(), &info) != 0 || !S_ISDIR(info.st_mode) ||
        info.st_uid != geteuid() || (info.st_mode & 0077) != 0)
        throw std::runtime_error("Filament import requires a private, user-owned runtime directory");
}

std::string socket_path(const std::string &data_dir)
{
    const char *runtime = std::getenv("XDG_RUNTIME_DIR");
    if (!runtime || !*runtime || *runtime != '/')
        throw std::runtime_error("XDG_RUNTIME_DIR is unavailable");
    require_private_dir(runtime);
    const std::string directory = std::string(runtime) + "/bambu-studio-import";
    if (mkdir(directory.c_str(), 0700) != 0 && errno != EEXIST)
        throw std::system_error(errno, std::generic_category(), "mkdir filament import socket directory");
    require_private_dir(directory);

    uint64_t hash = UINT64_C(14695981039346656037);
    for (unsigned char byte : data_dir) {
        hash ^= byte;
        hash *= UINT64_C(1099511628211);
    }
    std::ostringstream path;
    path << directory << '/' << std::hex << std::setw(16) << std::setfill('0') << hash << ".sock";
    return path.str();
}

} // namespace

FilamentImportSocket::FilamentImportSocket(const std::string &data_dir, Request request)
    : m_path(socket_path(data_dir))
{
    sockaddr_un address {};
    address.sun_family = AF_UNIX;
    if (m_path.size() >= sizeof(address.sun_path))
        throw std::runtime_error("Filament import socket path is too long");
    m_path.copy(address.sun_path, m_path.size());
    Connection lock{open((m_path + ".lock").c_str(), O_CLOEXEC | O_NOFOLLOW | O_CREAT | O_RDWR, 0600)};
    if (lock.fd < 0 || flock(lock.fd, LOCK_EX | LOCK_NB) != 0)
        throw std::runtime_error("A Studio instance already owns the filament import socket, or its lock is unavailable");
    Connection listener{socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0)};
    if (listener.fd < 0)
        throw std::system_error(errno, std::generic_category(), "create filament import socket");

    if (unlink(m_path.c_str()) != 0 && errno != ENOENT)
        throw std::system_error(errno, std::generic_category(), "remove stale filament import socket");
    if (bind(listener.fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0)
        throw std::system_error(errno, std::generic_category(), "bind filament import socket");
    try {
        if (chmod(m_path.c_str(), 0600) != 0 || ::listen(listener.fd, 8) != 0)
            throw std::system_error(errno, std::generic_category(), "listen on filament import socket");
        m_listener = listener.fd;
        m_worker = std::thread([this, request = std::move(request)] { listen(request); });
    } catch (...) {
        unlink(m_path.c_str());
        throw;
    }
    listener.fd = -1;
    m_lock = lock.fd;
    lock.fd = -1;
}

FilamentImportSocket::~FilamentImportSocket()
{
    m_stopping = true;
    m_worker.join();
    close(m_listener);
    unlink(m_path.c_str());
    close(m_lock);
}

void FilamentImportSocket::listen(const Request &request)
{
    std::string buffer(max_packet, '\0');
    while (!m_stopping) {
        pollfd listener{m_listener, POLLIN, 0};
        if (poll(&listener, 1, 100) <= 0)
            continue;
        Connection client{accept4(m_listener, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK)};
        if (client.fd < 0)
            continue;

        ucred peer {};
        socklen_t size = sizeof(peer);
        if (getsockopt(client.fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) != 0 || peer.uid != geteuid())
            continue;
        pollfd incoming{client.fd, POLLIN, 0};
        if (poll(&incoming, 1, 250) <= 0)
            continue;
        const ssize_t received = recv(client.fd, buffer.data(), buffer.size(), MSG_TRUNC);
        if (received <= 0)
            continue;

        json response;
        try {
            if (static_cast<size_t>(received) > buffer.size())
                throw std::runtime_error("Request exceeds 64 KiB");
            response = request(json::parse(buffer.begin(), buffer.begin() + received), m_stopping);
        } catch (const json::exception &) {
            response = {{"status", "failed"}, {"error", "invalid_request"}};
        } catch (const std::exception &error) {
            response = {{"status", "failed"}, {"error", error.what()}};
        }
        std::string message = response.dump(-1, ' ', false, json::error_handler_t::replace);
        if (message.size() > max_packet)
            message = R"({"status":"failed","error":"response_too_large"})";
        send(client.fd, message.data(), message.size(), MSG_NOSIGNAL);
    }
}

} // namespace Slic3r::GUI

#endif

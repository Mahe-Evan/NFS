#include "nfs/rpc_client.hpp"

#include <cerrno>
#include <memory>
#include <netdb.h>
#include <system_error>
#include <sys/socket.h>
#include <unistd.h>
#include <utility>

namespace nfs {
namespace {

int connect_to(const std::string& host, const std::string& port) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* raw = nullptr;
    const auto result = ::getaddrinfo(host.c_str(), port.c_str(), &hints, &raw);
    if (result != 0) throw std::system_error(EHOSTUNREACH, std::generic_category(), ::gai_strerror(result));
    std::unique_ptr<addrinfo, decltype(&::freeaddrinfo)> addresses(raw, ::freeaddrinfo);
    int last_error = ECONNREFUSED;
    for (auto* item = raw; item != nullptr; item = item->ai_next) {
        const int fd = ::socket(item->ai_family, item->ai_socktype | SOCK_CLOEXEC, item->ai_protocol);
        if (fd < 0) {
            last_error = errno;
            continue;
        }
        if (::connect(fd, item->ai_addr, item->ai_addrlen) == 0) return fd;
        last_error = errno;
        ::close(fd);
    }
    throw std::system_error(last_error, std::generic_category(), "connect to NFS server");
}

} // namespace

int errno_from_status(Status status) {
    switch (status) {
    case Status::ok: return 0;
    case Status::invalid_request: return EINVAL;
    case Status::unauthorized:
    case Status::permission_denied: return EACCES;
    case Status::not_found: return ENOENT;
    case Status::already_exists: return EEXIST;
    case Status::not_directory: return ENOTDIR;
    case Status::is_directory: return EISDIR;
    case Status::io_error: return EIO;
    case Status::too_large: return EFBIG;
    case Status::not_empty: return ENOTEMPTY;
    }
    return EIO;
}

RpcClient::RpcClient(const std::string& host, const std::string& port, const std::string& token)
    : fd_(connect_to(host, port)) {
    try {
        std::vector<std::uint8_t> payload;
        append_string(payload, token);
        const auto response = exchange(Operation::authenticate, std::move(payload));
        if (response.status != Status::ok) {
            throw std::system_error(EACCES, std::generic_category(), "authentication failed");
        }
    } catch (...) {
        ::close(fd_);
        fd_ = -1;
        throw;
    }
}

RpcClient::~RpcClient() {
    if (fd_ >= 0) ::close(fd_);
}

Frame RpcClient::exchange(Operation operation, std::vector<std::uint8_t> payload) {
    Frame request{operation, next_id_++, Status::ok, std::move(payload)};
    send_frame(fd_, request);
    auto response = receive_frame(fd_);
    if (response.request_id != request.request_id || response.operation != operation) {
        throw ProtocolError("response does not match request");
    }
    return response;
}

Frame RpcClient::call(Operation operation, std::vector<std::uint8_t> payload) {
    std::lock_guard lock(mutex_);
    if (fd_ < 0) throw std::system_error(ENOTCONN, std::generic_category(), "server connection is closed");
    Frame response;
    try {
        response = exchange(operation, std::move(payload));
    } catch (const std::exception& error) {
        ::close(fd_);
        fd_ = -1;
        throw std::system_error(EIO, std::generic_category(), error.what());
    }
    if (response.status != Status::ok) {
        std::string detail = status_message(response.status);
        if (!response.payload.empty()) {
            std::size_t offset = 0;
            detail = read_string(response.payload, offset);
        }
        throw std::system_error(errno_from_status(response.status), std::generic_category(), detail);
    }
    return response;
}

} // namespace nfs

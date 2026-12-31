#include "nfs/protocol.hpp"
#include "nfs/storage.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <condition_variable>
#include <iostream>
#include <memory>
#include <mutex>
#include <netdb.h>
#include <set>
#include <string>
#include <system_error>
#include <thread>
#include <sys/socket.h>
#include <unistd.h>

namespace {

volatile std::sig_atomic_t listen_fd = -1;
volatile std::sig_atomic_t stop_requested = 0;
std::mutex clients_mutex;
std::condition_variable clients_changed;
std::set<int> clients;

void stop_server(int) {
    stop_requested = 1;
    const int fd = listen_fd;
    listen_fd = -1;
    if (fd >= 0) ::close(fd);
}

bool constant_time_equal(const std::string& lhs, const std::string& rhs) {
    std::size_t difference = lhs.size() ^ rhs.size();
    const auto count = std::max(lhs.size(), rhs.size());
    for (std::size_t i = 0; i < count; ++i) {
        const auto a = i < lhs.size() ? static_cast<unsigned char>(lhs[i]) : 0U;
        const auto b = i < rhs.size() ? static_cast<unsigned char>(rhs[i]) : 0U;
        difference |= static_cast<std::size_t>(a ^ b);
    }
    return difference == 0;
}

void require_consumed(const std::vector<std::uint8_t>& payload, std::size_t offset) {
    if (offset != payload.size()) throw nfs::ProtocolError("unexpected trailing request data");
}

nfs::Frame dispatch(const nfs::Frame& request, nfs::Storage& storage) {
    nfs::Frame response{request.operation, request.request_id, nfs::Status::ok, {}};
    std::size_t offset = 0;
    const auto bytes = std::span<const std::uint8_t>(request.payload);
    try {
        switch (request.operation) {
        case nfs::Operation::list: {
            const auto path = nfs::read_string(bytes, offset);
            require_consumed(request.payload, offset);
            const auto entries = storage.list(path);
            std::vector<std::uint8_t> result;
            if (entries.size() > 100000) throw std::system_error(EFBIG, std::generic_category());
            const auto count = static_cast<std::uint32_t>(entries.size());
            result.push_back(static_cast<std::uint8_t>((count >> 24U) & 0xffU));
            result.push_back(static_cast<std::uint8_t>((count >> 16U) & 0xffU));
            result.push_back(static_cast<std::uint8_t>((count >> 8U) & 0xffU));
            result.push_back(static_cast<std::uint8_t>(count & 0xffU));
            for (const auto& entry : entries) {
                nfs::append_string(result, entry.name);
                nfs::append_u32(result, entry.mode);
                nfs::append_u64(result, entry.size);
            }
            response.payload = std::move(result);
            break;
        }
        case nfs::Operation::read: {
            const auto path = nfs::read_string(bytes, offset);
            require_consumed(request.payload, offset);
            response.payload = storage.read(path);
            break;
        }
        case nfs::Operation::stat: {
            const auto path = nfs::read_string(bytes, offset);
            require_consumed(request.payload, offset);
            const auto info = storage.stat(path);
            nfs::append_u32(response.payload, info.mode);
            nfs::append_u32(response.payload, info.uid);
            nfs::append_u32(response.payload, info.gid);
            nfs::append_u32(response.payload, info.link_count);
            nfs::append_u64(response.payload, info.size);
            nfs::append_u64(response.payload, static_cast<std::uint64_t>(info.access_seconds));
            nfs::append_u32(response.payload, info.access_nanoseconds);
            nfs::append_u64(response.payload, static_cast<std::uint64_t>(info.modify_seconds));
            nfs::append_u32(response.payload, info.modify_nanoseconds);
            nfs::append_u64(response.payload, static_cast<std::uint64_t>(info.change_seconds));
            nfs::append_u32(response.payload, info.change_nanoseconds);
            break;
        }
        case nfs::Operation::read_range: {
            const auto path = nfs::read_string(bytes, offset);
            const auto start = nfs::read_u64(bytes, offset);
            const auto length = nfs::read_u32(bytes, offset);
            require_consumed(request.payload, offset);
            response.payload = storage.read_range(path, start, length);
            break;
        }
        case nfs::Operation::write_range: {
            const auto path = nfs::read_string(bytes, offset);
            const auto start = nfs::read_u64(bytes, offset);
            const auto length = nfs::read_u32(bytes, offset);
            if (length != bytes.size() - offset) throw nfs::ProtocolError("invalid write range length");
            std::vector<std::uint8_t> contents(bytes.begin() + static_cast<std::ptrdiff_t>(offset), bytes.end());
            storage.write_range(path, start, contents);
            break;
        }
        case nfs::Operation::append_range: {
            const auto path = nfs::read_string(bytes, offset);
            std::vector<std::uint8_t> contents(bytes.begin() + static_cast<std::ptrdiff_t>(offset), bytes.end());
            storage.append_range(path, contents);
            break;
        }
        case nfs::Operation::create_file: {
            const auto path = nfs::read_string(bytes, offset);
            const auto mode = nfs::read_u32(bytes, offset);
            const auto exclusive = nfs::read_u32(bytes, offset);
            require_consumed(request.payload, offset);
            if (exclusive > 1) throw nfs::ProtocolError("invalid create flags");
            storage.create_file(path, mode, exclusive != 0);
            break;
        }
        case nfs::Operation::truncate: {
            const auto path = nfs::read_string(bytes, offset);
            const auto size = nfs::read_u64(bytes, offset);
            require_consumed(request.payload, offset);
            storage.truncate(path, size);
            break;
        }
        case nfs::Operation::sync_file: {
            const auto path = nfs::read_string(bytes, offset);
            const auto data_only = nfs::read_u32(bytes, offset);
            require_consumed(request.payload, offset);
            if (data_only > 1) throw nfs::ProtocolError("invalid sync flags");
            storage.sync_file(path, data_only != 0);
            break;
        }
        case nfs::Operation::rename: {
            const auto source = nfs::read_string(bytes, offset);
            const auto destination = nfs::read_string(bytes, offset);
            const auto flags = nfs::read_u32(bytes, offset);
            require_consumed(request.payload, offset);
            storage.rename(source, destination, flags);
            break;
        }
        case nfs::Operation::write: {
            const auto path = nfs::read_string(bytes, offset);
            const auto length = nfs::read_u64(bytes, offset);
            if (length > nfs::max_payload_size || length != bytes.size() - offset) {
                throw nfs::ProtocolError("invalid write payload length");
            }
            std::vector<std::uint8_t> contents(bytes.begin() + static_cast<std::ptrdiff_t>(offset), bytes.end());
            storage.write(path, contents);
            break;
        }
        case nfs::Operation::make_directory:
        case nfs::Operation::remove_file:
        case nfs::Operation::remove_directory: {
            const auto path = nfs::read_string(bytes, offset);
            const auto mode = request.operation == nfs::Operation::make_directory
                                  ? nfs::read_u32(bytes, offset) : 0755U;
            require_consumed(request.payload, offset);
            if (request.operation == nfs::Operation::make_directory) storage.make_directory(path, mode);
            else if (request.operation == nfs::Operation::remove_file) storage.remove_file(path);
            else storage.remove_directory(path);
            break;
        }
        default:
            response.status = nfs::Status::invalid_request;
            nfs::append_error(response.payload, "unsupported operation");
            break;
        }
    } catch (const nfs::ProtocolError& error) {
        response.status = nfs::Status::invalid_request;
        response.payload.clear();
        nfs::append_error(response.payload, error.what());
    } catch (const std::system_error& error) {
        response.status = nfs::status_from_errno(error.code().value());
        response.payload.clear();
        nfs::append_error(response.payload, error.what());
    } catch (const std::exception& error) {
        response.status = nfs::Status::io_error;
        response.payload.clear();
        nfs::append_error(response.payload, error.what());
    }
    return response;
}

void serve_client(int fd, const std::string& token, nfs::Storage& storage) {
    try {
        const auto auth = nfs::receive_frame(fd);
        bool valid = auth.operation == nfs::Operation::authenticate;
        std::string supplied;
        if (valid) {
            std::size_t offset = 0;
            supplied = nfs::read_string(auth.payload, offset);
            valid = offset == auth.payload.size() && constant_time_equal(token, supplied);
        }
        nfs::Frame reply{nfs::Operation::authenticate, auth.request_id,
                         valid ? nfs::Status::ok : nfs::Status::unauthorized, {}};
        if (!valid) nfs::append_error(reply.payload, "authentication failed");
        nfs::send_frame(fd, reply);
        if (valid) {
            while (true) {
                const auto request = nfs::receive_frame(fd);
                const auto response = dispatch(request, storage);
                nfs::send_frame(fd, response);
            }
        }
    } catch (const std::exception&) {
    }
    {
        std::lock_guard lock(clients_mutex);
        ::close(fd);
        clients.erase(fd);
    }
    clients_changed.notify_one();
}

int make_listener(const std::string& address, const std::string& port) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;
    addrinfo* raw = nullptr;
    const auto result = ::getaddrinfo(address.empty() ? nullptr : address.c_str(), port.c_str(), &hints, &raw);
    if (result != 0) throw std::runtime_error(::gai_strerror(result));
    std::unique_ptr<addrinfo, decltype(&::freeaddrinfo)> addresses(raw, ::freeaddrinfo);
    for (auto* item = raw; item != nullptr; item = item->ai_next) {
        const int fd = ::socket(item->ai_family, item->ai_socktype | SOCK_CLOEXEC, item->ai_protocol);
        if (fd < 0) continue;
        int enabled = 1;
        ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof(enabled));
        if (::bind(fd, item->ai_addr, item->ai_addrlen) == 0 && ::listen(fd, 128) == 0) return fd;
        ::close(fd);
    }
    throw std::runtime_error("could not bind listening socket");
}

void usage(const char* program) {
    std::cerr << "Usage: " << program << " --root DIRECTORY [--bind ADDRESS] [--port PORT]\n"
              << "Set NFS_TOKEN to a non-empty shared bearer token before starting.\n";
}

} // namespace

int main(int argc, char** argv) {
    std::string root;
    std::string address = "127.0.0.1";
    std::string port = "9040";
    for (int i = 1; i < argc; ++i) {
        const std::string option(argv[i]);
        if ((option == "--root" || option == "--bind" || option == "--port") && i + 1 >= argc) {
            usage(argv[0]);
            return 2;
        }
        if (option == "--root") root = argv[++i];
        else if (option == "--bind") address = argv[++i];
        else if (option == "--port") port = argv[++i];
        else {
            usage(argv[0]);
            return 2;
        }
    }
    const char* token_env = std::getenv("NFS_TOKEN");
    if (root.empty() || token_env == nullptr || std::strlen(token_env) < 16) {
        usage(argv[0]);
        std::cerr << "NFS_TOKEN must contain at least 16 characters.\n";
        return 2;
    }

    try {
        nfs::Storage storage(root);
        const int fd = make_listener(address, port);
        listen_fd = fd;
        std::signal(SIGINT, stop_server);
        std::signal(SIGTERM, stop_server);
        std::cout << "Serving " << root << " on " << address << ":" << port << '\n';
        while (stop_requested == 0) {
            const int client = ::accept4(fd, nullptr, nullptr, SOCK_CLOEXEC);
            if (client < 0) {
                if (errno == EINTR) continue;
                if (stop_requested != 0 || errno == EBADF || errno == EINVAL) break;
                std::cerr << "nfs-server: accept: " << std::strerror(errno) << '\n';
                stop_requested = 1;
                break;
            }
            {
                std::lock_guard lock(clients_mutex);
                if (clients.size() >= 128) {
                    ::close(client);
                    continue;
                }
                clients.insert(client);
            }
            try {
                std::thread(serve_client, client, std::string(token_env), std::ref(storage)).detach();
            } catch (const std::exception& error) {
                std::lock_guard lock(clients_mutex);
                ::close(client);
                clients.erase(client);
                std::cerr << "nfs-server: could not start client worker: " << error.what() << '\n';
            }
        }
        {
            std::lock_guard lock(clients_mutex);
            for (const int client : clients) ::shutdown(client, SHUT_RDWR);
        }
        std::unique_lock lock(clients_mutex);
        clients_changed.wait(lock, [] { return clients.empty(); });
    } catch (const std::exception& error) {
        std::cerr << "nfs-server: " << error.what() << '\n';
        return 1;
    }
    return 0;
}

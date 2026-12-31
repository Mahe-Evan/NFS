#pragma once

#include "nfs/protocol.hpp"

#include <mutex>
#include <string>

namespace nfs {

class RpcClient {
public:
    RpcClient(const std::string& host, const std::string& port, const std::string& token);
    ~RpcClient();
    RpcClient(const RpcClient&) = delete;
    RpcClient& operator=(const RpcClient&) = delete;

    Frame call(Operation operation, std::vector<std::uint8_t> payload);

private:
    Frame exchange(Operation operation, std::vector<std::uint8_t> payload);

    int fd_{-1};
    std::uint64_t next_id_{1};
    std::mutex mutex_;
};

int errno_from_status(Status status);

} // namespace nfs

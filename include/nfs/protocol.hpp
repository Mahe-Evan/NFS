#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

namespace nfs {

constexpr std::uint32_t max_payload_size = 16U *  1024U * 1024U;
constexpr std::size_t header_size = 20;

enum class Operation : std::uint8_t {
    authenticate = 1,
    list = 2,
    read = 3,
    write = 4,
    make_directory = 5,
    remove_file = 6,
    remove_directory = 7,
    stat = 8,
    read_range = 9,
    write_range = 10,
    create_file = 11,
    truncate = 12,
    rename = 13,
    sync_file = 14,
    append_range = 15,
};

enum class Status : std::uint16_t {
    ok = 0,
    invalid_request = 1,
    unauthorized = 2,
    not_found = 3,
    already_exists = 4,
    not_directory = 5,
    is_directory = 6,
    permission_denied = 7,
    io_error = 8,
    too_large = 9,
    not_empty = 10,
};

struct Frame {
    Operation operation{};
    std::uint64_t request_id{};
    Status status{Status::ok};
    std::vector<std::uint8_t> payload;
};

class ProtocolError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

void send_frame(int fd, const Frame& frame);
Frame receive_frame(int fd);
void append_string(std::vector<std::uint8_t>& out, const std::string& value);
std::string read_string(std::span<const std::uint8_t> data, std::size_t& offset);
void append_u32(std::vector<std::uint8_t>& out, std::uint32_t value);
std::uint32_t read_u32(std::span<const std::uint8_t> data, std::size_t& offset);
void append_u64(std::vector<std::uint8_t>& out, std::uint64_t value);
std::uint64_t read_u64(std::span<const std::uint8_t> data, std::size_t& offset);
void append_error(std::vector<std::uint8_t>& out, const std::string& message);
std::string status_message(Status status);

} // namespace nfs

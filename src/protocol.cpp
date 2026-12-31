#include "nfs/protocol.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <sys/socket.h>

namespace nfs {
namespace {

constexpr std::array<std::uint8_t, 4> magic{'N', 'F', 'S', '1'};

void send_all(int fd, const std::uint8_t* data, std::size_t size) {
    std::size_t sent = 0;
    while (sent < size) {
        const auto result = ::send(fd, data + sent, size - sent, MSG_NOSIGNAL);
        if (result < 0 && errno == EINTR) continue;
        if (result <= 0) throw ProtocolError("socket send failed");
        sent += static_cast<std::size_t>(result);
    }
}

void receive_all(int fd, std::uint8_t* data, std::size_t size) {
    std::size_t received = 0;
    while (received < size) {
        const auto result = ::recv(fd, data + received, size - received, 0);
        if (result < 0 && errno == EINTR) continue;
        if (result <= 0) throw ProtocolError("connection closed while reading frame");
        received += static_cast<std::size_t>(result);
    }
}

void put_u16(std::uint8_t* out, std::uint16_t value) {
    out[0] = static_cast<std::uint8_t>((value >> 8U) & 0xffU);
    out[1] = static_cast<std::uint8_t>(value & 0xffU);
}

std::uint16_t get_u16(const std::uint8_t* in) {
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(in[0]) << 8U) |
                                      static_cast<std::uint16_t>(in[1]));
}

void put_u32(std::uint8_t* out, std::uint32_t value) {
    for (unsigned int i = 0; i < 4; ++i) {
        out[i] = static_cast<std::uint8_t>((value >> ((3U - i) * 8U)) & 0xffU);
    }
}

std::uint32_t get_u32(const std::uint8_t* in) {
    std::uint32_t value = 0;
    for (unsigned int i = 0; i < 4; ++i) value = (value << 8U) | in[i];
    return value;
}

void put_u64(std::uint8_t* out, std::uint64_t value) {
    for (unsigned int i = 0; i < 8; ++i) {
        out[i] = static_cast<std::uint8_t>((value >> ((7U - i) * 8U)) & 0xffU);
    }
}

std::uint64_t get_u64(const std::uint8_t* in) {
    std::uint64_t value = 0;
    for (unsigned int i = 0; i < 8; ++i) value = (value << 8U) | in[i];
    return value;
}

} // namespace

void send_frame(int fd, const Frame& frame) {
    if (frame.payload.size() > max_payload_size) throw ProtocolError("frame exceeds size limit");
    std::array<std::uint8_t, header_size> header{};
    std::copy(magic.begin(), magic.end(), header.begin());
    header[4] = 2;
    header[5] = static_cast<std::uint8_t>(frame.operation);
    put_u16(header.data() + 6, static_cast<std::uint16_t>(frame.status));
    put_u64(header.data() + 8, frame.request_id);
    put_u32(header.data() + 16, static_cast<std::uint32_t>(frame.payload.size()));
    send_all(fd, header.data(), header.size());
    if (!frame.payload.empty()) send_all(fd, frame.payload.data(), frame.payload.size());
}

Frame receive_frame(int fd) {
    std::array<std::uint8_t, header_size> header{};
    receive_all(fd, header.data(), header.size());
    if (!std::equal(magic.begin(), magic.end(), header.begin()) || header[4] != 2) {
        throw ProtocolError("unsupported protocol frame");
    }
    const auto length = get_u32(header.data() + 16);
    if (length > max_payload_size) throw ProtocolError("incoming frame exceeds size limit");

    Frame frame;
    frame.operation = static_cast<Operation>(header[5]);
    frame.status = static_cast<Status>(get_u16(header.data() + 6));
    frame.request_id = get_u64(header.data() + 8);
    frame.payload.resize(length);
    if (length != 0) receive_all(fd, frame.payload.data(), frame.payload.size());
    return frame;
}

void append_string(std::vector<std::uint8_t>& out, const std::string& value) {
    if (value.size() > max_payload_size) throw ProtocolError("string exceeds size limit");
    const auto length = static_cast<std::uint32_t>(value.size());
    out.push_back(static_cast<std::uint8_t>((length >> 24U) & 0xffU));
    out.push_back(static_cast<std::uint8_t>((length >> 16U) & 0xffU));
    out.push_back(static_cast<std::uint8_t>((length >> 8U) & 0xffU));
    out.push_back(static_cast<std::uint8_t>(length & 0xffU));
    out.insert(out.end(), value.begin(), value.end());
}

void append_u32(std::vector<std::uint8_t>& out, std::uint32_t value) {
    out.push_back(static_cast<std::uint8_t>((value >> 24U) & 0xffU));
    out.push_back(static_cast<std::uint8_t>((value >> 16U) & 0xffU));
    out.push_back(static_cast<std::uint8_t>((value >> 8U) & 0xffU));
    out.push_back(static_cast<std::uint8_t>(value & 0xffU));
}

std::uint32_t read_u32(std::span<const std::uint8_t> data, std::size_t& offset) {
    if (offset > data.size() || data.size() - offset < 4) throw ProtocolError("truncated integer");
    const auto value = get_u32(data.data() + offset);
    offset += 4;
    return value;
}

std::string read_string(std::span<const std::uint8_t> data, std::size_t& offset) {
    if (offset > data.size() || data.size() - offset < 4) throw ProtocolError("truncated string length");
    const auto length = get_u32(data.data() + offset);
    offset += 4;
    if (length > data.size() - offset) throw ProtocolError("truncated string");
    std::string value(data.begin() + static_cast<std::ptrdiff_t>(offset),
                      data.begin() + static_cast<std::ptrdiff_t>(offset + length));
    offset += length;
    return value;
}

void append_u64(std::vector<std::uint8_t>& out, std::uint64_t value) {
    std::array<std::uint8_t, 8> bytes{};
    put_u64(bytes.data(), value);
    out.insert(out.end(), bytes.begin(), bytes.end());
}

std::uint64_t read_u64(std::span<const std::uint8_t> data, std::size_t& offset) {
    if (offset > data.size() || data.size() - offset < 8) throw ProtocolError("truncated integer");
    const auto value = get_u64(data.data() + offset);
    offset += 8;
    return value;
}

void append_error(std::vector<std::uint8_t>& out, const std::string& message) {
    append_string(out, message);
}

std::string status_message(Status status) {
    switch (status) {
    case Status::ok: return "ok";
    case Status::invalid_request: return "invalid request";
    case Status::unauthorized: return "unauthorized";
    case Status::not_found: return "not found";
    case Status::already_exists: return "already exists";
    case Status::not_directory: return "not a directory";
    case Status::is_directory: return "is a directory";
    case Status::permission_denied: return "permission denied";
    case Status::io_error: return "I/O error";
    case Status::too_large: return "request too large";
    case Status::not_empty: return "directory not empty";
    }
    return "unknown status";
}

} // namespace nfs

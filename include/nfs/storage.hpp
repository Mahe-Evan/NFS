#pragma once

#include "nfs/protocol.hpp"

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace nfs {

struct DirectoryEntry {
    std::string name;
    bool is_directory{};
    std::uint64_t size{};
    std::uint32_t mode{};
};

struct FileInfo {
    std::uint32_t mode{};
    std::uint32_t uid{};
    std::uint32_t gid{};
    std::uint32_t link_count{};
    std::uint64_t size{};
    std::int64_t access_seconds{};
    std::uint32_t access_nanoseconds{};
    std::int64_t modify_seconds{};
    std::uint32_t modify_nanoseconds{};
    std::int64_t change_seconds{};
    std::uint32_t change_nanoseconds{};
};

class Storage {
public:
    explicit Storage(const std::string& root);
    ~Storage();
    Storage(const Storage&) = delete;
    Storage& operator=(const Storage&) = delete;

    std::vector<DirectoryEntry> list(const std::string& path) const;
    FileInfo stat(const std::string& path) const;
    std::vector<std::uint8_t> read(const std::string& path) const;
    std::vector<std::uint8_t> read_range(const std::string& path, std::uint64_t offset,
                                         std::uint32_t length) const;
    void write(const std::string& path, const std::vector<std::uint8_t>& data) const;
    void write_range(const std::string& path, std::uint64_t offset,
                     const std::vector<std::uint8_t>& data) const;
    void append_range(const std::string& path, const std::vector<std::uint8_t>& data) const;
    void create_file(const std::string& path, std::uint32_t mode, bool exclusive) const;
    void truncate(const std::string& path, std::uint64_t size) const;
    void sync_file(const std::string& path, bool data_only) const;
    void rename(const std::string& source, const std::string& destination,
                std::uint32_t flags) const;
    void make_directory(const std::string& path, std::uint32_t mode = 0755) const;
    void remove_file(const std::string& path) const;
    void remove_directory(const std::string& path) const;

private:
    int root_fd_;
    mutable std::mutex mutex_;
};

Status status_from_errno(int error);

} // namespace nfs

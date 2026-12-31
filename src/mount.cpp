#define FUSE_USE_VERSION 31

#include "nfs/protocol.hpp"
#include "nfs/rpc_client.hpp"
#include "nfs/storage.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fuse3/fuse.h>
#include <iostream>
#include <limits>
#include <memory>
#include <string>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {

constexpr std::uint32_t io_chunk_size = 1024U * 1024U;

struct MountState {
    MountState(const std::string& host, const std::string& port, const std::string& token)
        : rpc(host, port, token) {}
    nfs::RpcClient rpc;
};

MountState& state() {
    auto* context = fuse_get_context();
    if (context == nullptr || context->private_data == nullptr) {
        throw std::system_error(EIO, std::generic_category(), "missing mount state");
    }
    return *static_cast<MountState*>(context->private_data);
}

std::string remote_path(const char* path) {
    std::string result(path == nullptr ? "" : path);
    const auto first = result.find_first_not_of('/');
    if (first == std::string::npos) return ".";
    result.erase(0, first);
    return result;
}

template <typename Function>
int with_error(Function&& function) noexcept {
    try {
        return function();
    } catch (const std::system_error& error) {
        const auto value = error.code().value();
        return -(value > 0 ? value : EIO);
    } catch (const std::exception&) {
        return -EIO;
    } catch (...) {
        return -EIO;
    }
}

nfs::FileInfo get_info(const std::string& path) {
    std::vector<std::uint8_t> payload;
    nfs::append_string(payload, path);
    const auto response = state().rpc.call(nfs::Operation::stat, std::move(payload));
    std::size_t offset = 0;
    const auto bytes = std::span<const std::uint8_t>(response.payload);
    nfs::FileInfo info;
    info.mode = nfs::read_u32(bytes, offset);
    info.uid = nfs::read_u32(bytes, offset);
    info.gid = nfs::read_u32(bytes, offset);
    info.link_count = nfs::read_u32(bytes, offset);
    info.size = nfs::read_u64(bytes, offset);
    info.access_seconds = static_cast<std::int64_t>(nfs::read_u64(bytes, offset));
    info.access_nanoseconds = nfs::read_u32(bytes, offset);
    info.modify_seconds = static_cast<std::int64_t>(nfs::read_u64(bytes, offset));
    info.modify_nanoseconds = nfs::read_u32(bytes, offset);
    info.change_seconds = static_cast<std::int64_t>(nfs::read_u64(bytes, offset));
    info.change_nanoseconds = nfs::read_u32(bytes, offset);
    if (offset != bytes.size()) throw nfs::ProtocolError("unexpected stat response data");
    return info;
}

void set_stat(const nfs::FileInfo& info, struct stat* output) {
    std::memset(output, 0, sizeof(*output));
    output->st_mode = static_cast<mode_t>(info.mode);
    output->st_uid = ::getuid();
    output->st_gid = ::getgid();
    output->st_nlink = static_cast<nlink_t>(info.link_count);
    if (info.size > static_cast<std::uint64_t>(std::numeric_limits<off_t>::max())) {
        throw std::system_error(EOVERFLOW, std::generic_category(), "file too large for local stat");
    }
    output->st_size = static_cast<off_t>(info.size);
    output->st_blksize = 4096;
    output->st_blocks = static_cast<blkcnt_t>((info.size + 511U) / 512U);
    output->st_atim.tv_sec = static_cast<time_t>(info.access_seconds);
    output->st_atim.tv_nsec = static_cast<long>(info.access_nanoseconds);
    output->st_mtim.tv_sec = static_cast<time_t>(info.modify_seconds);
    output->st_mtim.tv_nsec = static_cast<long>(info.modify_nanoseconds);
    output->st_ctim.tv_sec = static_cast<time_t>(info.change_seconds);
    output->st_ctim.tv_nsec = static_cast<long>(info.change_nanoseconds);
}

std::vector<nfs::DirectoryEntry> list_directory(const std::string& path) {
    std::vector<std::uint8_t> payload;
    nfs::append_string(payload, path);
    const auto response = state().rpc.call(nfs::Operation::list, std::move(payload));
    const auto bytes = std::span<const std::uint8_t>(response.payload);
    std::size_t offset = 0;
    const auto count = nfs::read_u32(bytes, offset);
    std::vector<nfs::DirectoryEntry> entries;
    entries.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        auto name = nfs::read_string(bytes, offset);
        if (offset >= bytes.size()) throw nfs::ProtocolError("truncated directory entry");
        const auto mode = nfs::read_u32(bytes, offset);
        const auto size = nfs::read_u64(bytes, offset);
        entries.push_back({std::move(name), S_ISDIR(mode), size, mode});
    }
    if (offset != bytes.size()) throw nfs::ProtocolError("unexpected directory response data");
    return entries;
}

int fs_getattr(const char* path, struct stat* output, struct fuse_file_info*) {
    return with_error([&] {
        set_stat(get_info(remote_path(path)), output);
        return 0;
    });
}

int fs_readdir(const char* path, void* buffer, fuse_fill_dir_t filler, off_t offset,
               struct fuse_file_info*, enum fuse_readdir_flags) {
    return with_error([&] {
        if (offset < 0) return -EINVAL;
        if (offset == 0 && filler(buffer, ".", nullptr, 1, FUSE_FILL_DIR_DEFAULTS) != 0) return 0;
        if (offset <= 1 && filler(buffer, "..", nullptr, 2, FUSE_FILL_DIR_DEFAULTS) != 0) return 0;
        const auto directory = remote_path(path);
        const auto entries = list_directory(directory);
        const auto first = static_cast<std::size_t>(std::max<off_t>(offset - 2, 0));
        for (std::size_t i = first; i < entries.size(); ++i) {
            struct stat info {};
            info.st_mode = static_cast<mode_t>(entries[i].mode);
            info.st_uid = ::getuid();
            info.st_gid = ::getgid();
            info.st_nlink = entries[i].is_directory ? 2 : 1;
            info.st_size = static_cast<off_t>(entries[i].size);
            const auto next = static_cast<off_t>(i + 3);
            if (filler(buffer, entries[i].name.c_str(), &info, next, FUSE_FILL_DIR_DEFAULTS) != 0) break;
        }
        return 0;
    });
}

int fs_open(const char* path, struct fuse_file_info* file_info) {
    return with_error([&] {
        const auto info = get_info(remote_path(path));
        if (!S_ISREG(info.mode)) return -EISDIR;
        if ((file_info->flags & O_TRUNC) != 0) {
            std::vector<std::uint8_t> payload;
            nfs::append_string(payload, remote_path(path));
            nfs::append_u64(payload, 0);
            state().rpc.call(nfs::Operation::truncate, std::move(payload));
        }
        file_info->direct_io = 1;
        file_info->keep_cache = 0;
        return 0;
    });
}

int fs_create(const char* path, mode_t mode, struct fuse_file_info* file_info) {
    return with_error([&] {
        std::vector<std::uint8_t> payload;
        nfs::append_string(payload, remote_path(path));
        nfs::append_u32(payload, static_cast<std::uint32_t>(mode));
        nfs::append_u32(payload, (file_info->flags & O_EXCL) != 0 ? 1U : 0U);
        state().rpc.call(nfs::Operation::create_file, std::move(payload));
        file_info->direct_io = 1;
        file_info->keep_cache = 0;
        return 0;
    });
}

int fs_read(const char* path, char* buffer, size_t size, off_t offset, struct fuse_file_info*) {
    return with_error([&] {
        if (offset < 0) return -EINVAL;
        std::size_t completed = 0;
        while (completed < size) {
            const auto chunk = static_cast<std::uint32_t>(
                std::min<std::size_t>(size - completed, io_chunk_size));
            std::vector<std::uint8_t> payload;
            nfs::append_string(payload, remote_path(path));
            nfs::append_u64(payload, static_cast<std::uint64_t>(offset) + completed);
            nfs::append_u32(payload, chunk);
            const auto response = state().rpc.call(nfs::Operation::read_range, std::move(payload));
            if (response.payload.empty()) break;
            std::memcpy(buffer + completed, response.payload.data(), response.payload.size());
            completed += response.payload.size();
            if (response.payload.size() < chunk) break;
        }
        if (completed > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
            return -EOVERFLOW;
        }
        return static_cast<int>(completed);
    });
}

int fs_write(const char* path, const char* buffer, size_t size, off_t offset,
             struct fuse_file_info* file_info) {
    return with_error([&] {
        if (offset < 0) return -EINVAL;
        auto start = static_cast<std::uint64_t>(offset);
        const bool append = (file_info->flags & O_APPEND) != 0;
        std::size_t completed = 0;
        while (completed < size) {
            const auto chunk = std::min<std::size_t>(size - completed, io_chunk_size);
            std::vector<std::uint8_t> payload;
            nfs::append_string(payload, remote_path(path));
            if (!append) {
                nfs::append_u64(payload, start + completed);
                nfs::append_u32(payload, static_cast<std::uint32_t>(chunk));
            }
            const auto* begin = reinterpret_cast<const std::uint8_t*>(buffer + completed);
            payload.insert(payload.end(), begin, begin + chunk);
            state().rpc.call(append ? nfs::Operation::append_range : nfs::Operation::write_range,
                             std::move(payload));
            completed += chunk;
        }
        if (completed > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
            return -EOVERFLOW;
        }
        return static_cast<int>(completed);
    });
}

int fs_truncate(const char* path, off_t size, struct fuse_file_info*) {
    return with_error([&] {
        if (size < 0) return -EINVAL;
        std::vector<std::uint8_t> payload;
        nfs::append_string(payload, remote_path(path));
        nfs::append_u64(payload, static_cast<std::uint64_t>(size));
        state().rpc.call(nfs::Operation::truncate, std::move(payload));
        return 0;
    });
}

int fs_mkdir(const char* path, mode_t mode) {
    return with_error([&] {
        std::vector<std::uint8_t> payload;
        nfs::append_string(payload, remote_path(path));
        nfs::append_u32(payload, static_cast<std::uint32_t>(mode));
        state().rpc.call(nfs::Operation::make_directory, std::move(payload));
        return 0;
    });
}

int fs_unlink(const char* path) {
    return with_error([&] {
        std::vector<std::uint8_t> payload;
        nfs::append_string(payload, remote_path(path));
        state().rpc.call(nfs::Operation::remove_file, std::move(payload));
        return 0;
    });
}

int fs_rmdir(const char* path) {
    return with_error([&] {
        std::vector<std::uint8_t> payload;
        nfs::append_string(payload, remote_path(path));
        state().rpc.call(nfs::Operation::remove_directory, std::move(payload));
        return 0;
    });
}

int fs_rename(const char* source, const char* destination, unsigned int flags) {
    return with_error([&] {
        std::vector<std::uint8_t> payload;
        nfs::append_string(payload, remote_path(source));
        nfs::append_string(payload, remote_path(destination));
        nfs::append_u32(payload, flags);
        state().rpc.call(nfs::Operation::rename, std::move(payload));
        return 0;
    });
}

void* fs_init(struct fuse_conn_info* connection, struct fuse_config* config) {
    connection->max_write = io_chunk_size;
    config->kernel_cache = 0;
    config->auto_cache = 0;
    config->entry_timeout = 0;
    config->attr_timeout = 0;
    config->negative_timeout = 0;
    return fuse_get_context()->private_data;
}

int fs_fsync(const char* path, int data_only, struct fuse_file_info*) {
    return with_error([&] {
        std::vector<std::uint8_t> payload;
        nfs::append_string(payload, remote_path(path));
        nfs::append_u32(payload, data_only != 0 ? 1U : 0U);
        state().rpc.call(nfs::Operation::sync_file, std::move(payload));
        return 0;
    });
}

void usage(const char* program) {
    std::cerr << "Usage: NFS_TOKEN=... " << program
              << " HOST PORT MOUNTPOINT [FUSE_OPTIONS...]\n";
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 4) {
        usage(argv[0]);
        return 2;
    }
    const char* token = std::getenv("NFS_TOKEN");
    if (token == nullptr || std::strlen(token) < 16) {
        std::cerr << "NFS_TOKEN must contain at least 16 characters.\n";
        return 2;
    }
    try {
        MountState mount_state(argv[1], argv[2], token);
        std::vector<char*> fuse_arguments;
        fuse_arguments.reserve(static_cast<std::size_t>(argc));
        fuse_arguments.push_back(argv[0]);
        fuse_arguments.push_back(argv[3]);
        char fuse_option[] = "-o";
        char permissions_option[] = "default_permissions";
        fuse_arguments.push_back(fuse_option);
        fuse_arguments.push_back(permissions_option);
        for (int i = 4; i < argc; ++i) fuse_arguments.push_back(argv[i]);

        struct fuse_operations operations {};
        operations.getattr = fs_getattr;
        operations.readdir = fs_readdir;
        operations.open = fs_open;
        operations.create = fs_create;
        operations.read = fs_read;
        operations.write = fs_write;
        operations.truncate = fs_truncate;
        operations.mkdir = fs_mkdir;
        operations.unlink = fs_unlink;
        operations.rmdir = fs_rmdir;
        operations.rename = fs_rename;
        operations.init = fs_init;
        operations.fsync = fs_fsync;
        return fuse_main(static_cast<int>(fuse_arguments.size()), fuse_arguments.data(),
                         &operations, &mount_state);
    } catch (const std::exception& error) {
        std::cerr << "nfs-mount: " << error.what() << '\n';
        return 1;
    }
}

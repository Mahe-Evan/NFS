#include "nfs/storage.hpp"

#include <algorithm>
#include <cerrno>
#include <dirent.h>
#include <fcntl.h>
#include <limits>
#include <memory>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#include <utility>

namespace nfs {
namespace {

class Fd {
public:
    explicit Fd(int value = -1) : value_(value) {}
    ~Fd() { if (value_ >= 0) ::close(value_); }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    Fd(Fd&& other) noexcept : value_(std::exchange(other.value_, -1)) {}
    Fd& operator=(Fd&& other) noexcept {
        if (this != &other) {
            if (value_ >= 0) ::close(value_);
            value_ = std::exchange(other.value_, -1);
        }
        return *this;
    }
    int get() const { return value_; }
private:
    int value_;
};

struct DirectoryCloser {
    void operator()(DIR* directory) const noexcept {
        if (directory != nullptr) ::closedir(directory);
    }
};

std::vector<std::string> components(const std::string& path, bool allow_root = false) {
    if (path.empty() || path.front() == '/') throw ProtocolError("path must be relative to the share root");
    std::vector<std::string> parts;
    std::size_t begin = 0;
    while (begin <= path.size()) {
        const auto end = path.find('/', begin);
        const auto part = path.substr(begin, end == std::string::npos ? std::string::npos : end - begin);
        if (!part.empty() && part != ".") {
            if (part == ".." || part.find('\0') != std::string::npos) {
                throw ProtocolError("invalid path component");
            }
            parts.push_back(part);
        }
        if (end == std::string::npos) break;
        begin = end + 1;
    }
    if (parts.empty() && !allow_root) throw ProtocolError("path must name an entry");
    return parts;
}

Fd open_directory(int root_fd, const std::vector<std::string>& parts) {
    Fd current(::dup(root_fd));
    if (current.get() < 0) throw std::system_error(errno, std::generic_category(), "dup share root");
    for (const auto& part : parts) {
        const int next = ::openat(current.get(), part.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (next < 0) throw std::system_error(errno, std::generic_category(), "open directory");
        current = Fd(next);
    }
    return current;
}

struct Parent {
    Fd fd;
    std::string name;
};

Parent open_parent(int root_fd, const std::string& path) {
    auto parts = components(path);
    auto name = std::move(parts.back());
    parts.pop_back();
    return Parent{open_directory(root_fd, parts), std::move(name)};
}

FileInfo make_file_info(const struct stat& info) {
    FileInfo result;
    result.mode = static_cast<std::uint32_t>(info.st_mode);
    result.uid = static_cast<std::uint32_t>(info.st_uid);
    result.gid = static_cast<std::uint32_t>(info.st_gid);
    result.link_count = static_cast<std::uint32_t>(info.st_nlink);
    result.size = static_cast<std::uint64_t>(info.st_size);
    result.access_seconds = static_cast<std::int64_t>(info.st_atim.tv_sec);
    result.access_nanoseconds = static_cast<std::uint32_t>(info.st_atim.tv_nsec);
    result.modify_seconds = static_cast<std::int64_t>(info.st_mtim.tv_sec);
    result.modify_nanoseconds = static_cast<std::uint32_t>(info.st_mtim.tv_nsec);
    result.change_seconds = static_cast<std::int64_t>(info.st_ctim.tv_sec);
    result.change_nanoseconds = static_cast<std::uint32_t>(info.st_ctim.tv_nsec);
    return result;
}

void require_regular_or_directory(const struct stat& info) {
    if (!S_ISREG(info.st_mode) && !S_ISDIR(info.st_mode)) {
        throw std::system_error(ELOOP, std::generic_category(), "unsupported filesystem object");
    }
}

} // namespace

Storage::Storage(const std::string& root) : root_fd_(-1) {
    root_fd_ = ::open(root.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (root_fd_ < 0) throw std::system_error(errno, std::generic_category(), "open share root");
}

Storage::~Storage() {
    if (root_fd_ >= 0) ::close(root_fd_);
}

std::vector<DirectoryEntry> Storage::list(const std::string& path) const {
    std::lock_guard lock(mutex_);
    const auto parts = components(path, true);
    auto dir = open_directory(root_fd_, parts);
    const int duplicate = ::dup(dir.get());
    if (duplicate < 0) throw std::system_error(errno, std::generic_category(), "dup directory");
    DIR* raw = ::fdopendir(duplicate);
    if (raw == nullptr) {
        ::close(duplicate);
        throw std::system_error(errno, std::generic_category(), "open directory stream");
    }
    std::unique_ptr<DIR, DirectoryCloser> stream(raw);
    std::vector<DirectoryEntry> result;
    while (true) {
        errno = 0;
        const auto* entry = ::readdir(stream.get());
        if (entry == nullptr) {
            if (errno != 0) throw std::system_error(errno, std::generic_category(), "read directory");
            break;
        }
        const std::string name(entry->d_name);
        if (name == "." || name == "..") continue;
        struct stat info {};
        if (::fstatat(dir.get(), name.c_str(), &info, AT_SYMLINK_NOFOLLOW) < 0) {
            throw std::system_error(errno, std::generic_category(), "stat directory entry");
        }
        if (!S_ISDIR(info.st_mode) && !S_ISREG(info.st_mode)) continue;
        result.push_back({name, S_ISDIR(info.st_mode), static_cast<std::uint64_t>(info.st_size),
                          static_cast<std::uint32_t>(info.st_mode)});
    }
    return result;
}

FileInfo Storage::stat(const std::string& path) const {
    std::lock_guard lock(mutex_);
    auto parts = components(path, true);
    struct stat info {};
    if (parts.empty()) {
        if (::fstat(root_fd_, &info) < 0) throw std::system_error(errno, std::generic_category(), "stat share root");
    } else {
        auto name = std::move(parts.back());
        parts.pop_back();
        auto parent = open_directory(root_fd_, parts);
        if (::fstatat(parent.get(), name.c_str(), &info, AT_SYMLINK_NOFOLLOW) < 0) {
            throw std::system_error(errno, std::generic_category(), "stat path");
        }
    }
    require_regular_or_directory(info);
    return make_file_info(info);
}

std::vector<std::uint8_t> Storage::read(const std::string& path) const {
    std::lock_guard lock(mutex_);
    auto parent = open_parent(root_fd_, path);
    Fd file(::openat(parent.fd.get(), parent.name.c_str(),
                     O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW));
    if (file.get() < 0) throw std::system_error(errno, std::generic_category(), "open file");
    struct stat info {};
    if (::fstat(file.get(), &info) < 0) throw std::system_error(errno, std::generic_category(), "stat file");
    if (!S_ISREG(info.st_mode)) throw std::system_error(EISDIR, std::generic_category(), "read file");
    if (info.st_size < 0 || static_cast<std::uint64_t>(info.st_size) > max_payload_size) {
        throw std::system_error(EFBIG, std::generic_category(), "file exceeds protocol limit");
    }
    std::vector<std::uint8_t> data(static_cast<std::size_t>(info.st_size));
    std::size_t offset = 0;
    while (offset < data.size()) {
        const auto count = ::read(file.get(), data.data() + offset, data.size() - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) throw std::system_error(count == 0 ? EIO : errno, std::generic_category(), "read file");
        offset += static_cast<std::size_t>(count);
    }
    return data;
}

std::vector<std::uint8_t> Storage::read_range(const std::string& path, std::uint64_t offset,
                                             std::uint32_t length) const {
    std::lock_guard lock(mutex_);
    if (offset > static_cast<std::uint64_t>(std::numeric_limits<off_t>::max())) {
        throw std::system_error(EFBIG, std::generic_category(), "read offset too large");
    }
    auto parent = open_parent(root_fd_, path);
    Fd file(::openat(parent.fd.get(), parent.name.c_str(),
                     O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW));
    if (file.get() < 0) throw std::system_error(errno, std::generic_category(), "open file");
    struct stat info {};
    if (::fstat(file.get(), &info) < 0) throw std::system_error(errno, std::generic_category(), "stat file");
    if (!S_ISREG(info.st_mode)) throw std::system_error(EISDIR, std::generic_category(), "read file");
    if (offset >= static_cast<std::uint64_t>(info.st_size)) return {};
    const auto available = static_cast<std::uint64_t>(info.st_size) - offset;
    const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(available, length));
    std::vector<std::uint8_t> data(count);
    std::size_t completed = 0;
    while (completed < data.size()) {
        const auto result = ::pread(file.get(), data.data() + completed, data.size() - completed,
                                    static_cast<off_t>(offset + completed));
        if (result < 0 && errno == EINTR) continue;
        if (result <= 0) {
            throw std::system_error(result == 0 ? EIO : errno, std::generic_category(), "read file range");
        }
        completed += static_cast<std::size_t>(result);
    }
    return data;
}

void Storage::write(const std::string& path, const std::vector<std::uint8_t>& data) const {
    std::lock_guard lock(mutex_);
    auto parent = open_parent(root_fd_, path);
    Fd file(::openat(parent.fd.get(), parent.name.c_str(),
                     O_WRONLY | O_CREAT | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW, 0644));
    if (file.get() < 0) throw std::system_error(errno, std::generic_category(), "open file for writing");
    struct stat info {};
    if (::fstat(file.get(), &info) < 0) throw std::system_error(errno, std::generic_category(), "stat file");
    if (!S_ISREG(info.st_mode)) throw std::system_error(EISDIR, std::generic_category(), "write file");
    if (::ftruncate(file.get(), 0) < 0) throw std::system_error(errno, std::generic_category(), "truncate file");
    std::size_t offset = 0;
    while (offset < data.size()) {
        const auto count = ::write(file.get(), data.data() + offset, data.size() - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) throw std::system_error(errno == 0 ? EIO : errno, std::generic_category(), "write file");
        offset += static_cast<std::size_t>(count);
    }
}

void Storage::write_range(const std::string& path, std::uint64_t offset,
                          const std::vector<std::uint8_t>& data) const {
    std::lock_guard lock(mutex_);
    const auto max_offset = static_cast<std::uint64_t>(std::numeric_limits<off_t>::max());
    if (offset > max_offset || data.size() > max_offset - offset) {
        throw std::system_error(EFBIG, std::generic_category(), "write range too large");
    }
    auto parent = open_parent(root_fd_, path);
    Fd file(::openat(parent.fd.get(), parent.name.c_str(),
                     O_WRONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW));
    if (file.get() < 0) throw std::system_error(errno, std::generic_category(), "open file for writing");
    struct stat info {};
    if (::fstat(file.get(), &info) < 0) throw std::system_error(errno, std::generic_category(), "stat file");
    if (!S_ISREG(info.st_mode)) throw std::system_error(EISDIR, std::generic_category(), "write file");
    std::size_t completed = 0;
    while (completed < data.size()) {
        const auto result = ::pwrite(file.get(), data.data() + completed, data.size() - completed,
                                     static_cast<off_t>(offset + completed));
        if (result < 0 && errno == EINTR) continue;
        if (result <= 0) {
            throw std::system_error(result == 0 ? EIO : errno, std::generic_category(), "write file range");
        }
        completed += static_cast<std::size_t>(result);
    }
}

void Storage::append_range(const std::string& path, const std::vector<std::uint8_t>& data) const {
    std::lock_guard lock(mutex_);
    auto parent = open_parent(root_fd_, path);
    Fd file(::openat(parent.fd.get(), parent.name.c_str(),
                     O_WRONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW));
    if (file.get() < 0) throw std::system_error(errno, std::generic_category(), "open file for append");
    struct stat info {};
    if (::fstat(file.get(), &info) < 0) throw std::system_error(errno, std::generic_category(), "stat file");
    if (!S_ISREG(info.st_mode)) throw std::system_error(EISDIR, std::generic_category(), "append file");
    const auto offset = static_cast<std::uint64_t>(info.st_size);
    const auto max_offset = static_cast<std::uint64_t>(std::numeric_limits<off_t>::max());
    if (offset > max_offset || data.size() > max_offset - offset) {
        throw std::system_error(EFBIG, std::generic_category(), "append would make file too large");
    }
    std::size_t completed = 0;
    while (completed < data.size()) {
        const auto result = ::pwrite(file.get(), data.data() + completed, data.size() - completed,
                                     static_cast<off_t>(offset + completed));
        if (result < 0 && errno == EINTR) continue;
        if (result <= 0) {
            throw std::system_error(result == 0 ? EIO : errno, std::generic_category(), "append file");
        }
        completed += static_cast<std::size_t>(result);
    }
}

void Storage::create_file(const std::string& path, std::uint32_t mode, bool exclusive) const {
    std::lock_guard lock(mutex_);
    auto parent = open_parent(root_fd_, path);
    int flags = O_WRONLY | O_CREAT | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW;
    if (exclusive) flags |= O_EXCL;
    Fd file(::openat(parent.fd.get(), parent.name.c_str(), flags, static_cast<mode_t>(mode & 0777U)));
    if (file.get() < 0) throw std::system_error(errno, std::generic_category(), "create file");
    struct stat info {};
    if (::fstat(file.get(), &info) < 0) throw std::system_error(errno, std::generic_category(), "stat created file");
    if (!S_ISREG(info.st_mode)) throw std::system_error(EISDIR, std::generic_category(), "create file");
}

void Storage::truncate(const std::string& path, std::uint64_t size) const {
    std::lock_guard lock(mutex_);
    if (size > static_cast<std::uint64_t>(std::numeric_limits<off_t>::max())) {
        throw std::system_error(EFBIG, std::generic_category(), "file size too large");
    }
    auto parent = open_parent(root_fd_, path);
    Fd file(::openat(parent.fd.get(), parent.name.c_str(),
                     O_WRONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW));
    if (file.get() < 0) throw std::system_error(errno, std::generic_category(), "open file for truncation");
    struct stat info {};
    if (::fstat(file.get(), &info) < 0) throw std::system_error(errno, std::generic_category(), "stat file");
    if (!S_ISREG(info.st_mode)) throw std::system_error(EISDIR, std::generic_category(), "truncate file");
    if (::ftruncate(file.get(), static_cast<off_t>(size)) < 0) {
        throw std::system_error(errno, std::generic_category(), "truncate file");
    }
}

void Storage::sync_file(const std::string& path, bool data_only) const {
    std::lock_guard lock(mutex_);
    auto parent = open_parent(root_fd_, path);
    Fd file(::openat(parent.fd.get(), parent.name.c_str(),
                     O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW));
    if (file.get() < 0) throw std::system_error(errno, std::generic_category(), "open file for sync");
    struct stat info {};
    if (::fstat(file.get(), &info) < 0) throw std::system_error(errno, std::generic_category(), "stat file");
    if (!S_ISREG(info.st_mode)) throw std::system_error(EISDIR, std::generic_category(), "sync file");
    const int result = data_only ? ::fdatasync(file.get()) : ::fsync(file.get());
    if (result < 0) throw std::system_error(errno, std::generic_category(), "sync file");
}

void Storage::rename(const std::string& source, const std::string& destination,
                     std::uint32_t flags) const {
    std::lock_guard lock(mutex_);
    if (flags != 0) throw std::system_error(EINVAL, std::generic_category(), "unsupported rename flags");
    auto source_parent = open_parent(root_fd_, source);
    auto destination_parent = open_parent(root_fd_, destination);
    struct stat info {};
    if (::fstatat(source_parent.fd.get(), source_parent.name.c_str(), &info, AT_SYMLINK_NOFOLLOW) < 0) {
        throw std::system_error(errno, std::generic_category(), "stat rename source");
    }
    require_regular_or_directory(info);
    if (::fstatat(destination_parent.fd.get(), destination_parent.name.c_str(), &info,
                  AT_SYMLINK_NOFOLLOW) == 0) {
        require_regular_or_directory(info);
    } else if (errno != ENOENT) {
        throw std::system_error(errno, std::generic_category(), "stat rename destination");
    }
    if (::renameat(source_parent.fd.get(), source_parent.name.c_str(),
                   destination_parent.fd.get(), destination_parent.name.c_str()) < 0) {
        throw std::system_error(errno, std::generic_category(), "rename path");
    }
}

void Storage::make_directory(const std::string& path, std::uint32_t mode) const {
    std::lock_guard lock(mutex_);
    auto parent = open_parent(root_fd_, path);
    if (::mkdirat(parent.fd.get(), parent.name.c_str(), static_cast<mode_t>(mode & 0777U)) < 0) {
        throw std::system_error(errno, std::generic_category(), "create directory");
    }
}

void Storage::remove_file(const std::string& path) const {
    std::lock_guard lock(mutex_);
    auto parent = open_parent(root_fd_, path);
    struct stat info {};
    if (::fstatat(parent.fd.get(), parent.name.c_str(), &info, AT_SYMLINK_NOFOLLOW) < 0) {
        throw std::system_error(errno, std::generic_category(), "stat file");
    }
    if (!S_ISREG(info.st_mode)) throw std::system_error(EISDIR, std::generic_category(), "remove file");
    if (::unlinkat(parent.fd.get(), parent.name.c_str(), 0) < 0) {
        throw std::system_error(errno, std::generic_category(), "remove file");
    }
}

void Storage::remove_directory(const std::string& path) const {
    std::lock_guard lock(mutex_);
    auto parent = open_parent(root_fd_, path);
    if (::unlinkat(parent.fd.get(), parent.name.c_str(), AT_REMOVEDIR) < 0) {
        throw std::system_error(errno, std::generic_category(), "remove directory");
    }
}

Status status_from_errno(int error) {
    switch (error) {
    case ENOENT: return Status::not_found;
    case EEXIST: return Status::already_exists;
    case ENOTDIR: return Status::not_directory;
    case EISDIR: return Status::is_directory;
    case EACCES:
    case EPERM: return Status::permission_denied;
    case ELOOP: return Status::permission_denied;
    case EINVAL: return Status::invalid_request;
    case EFBIG:
    case EOVERFLOW: return Status::too_large;
    case ENOTEMPTY: return Status::not_empty;
    default: return Status::io_error;
    }
}

} // namespace nfs

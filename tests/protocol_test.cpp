#include "nfs/protocol.hpp"
#include "nfs/storage.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <stdexcept>
#include <system_error>
#include <sys/stat.h>
#include <sys/socket.h>
#include <unistd.h>

namespace {

void require(bool condition) {
    if (!condition) throw std::runtime_error("test assertion failed");
}

} // namespace

int main() {
    int sockets[2]{};
    require(::socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    nfs::Frame sent{nfs::Operation::read, 42, nfs::Status::ok, {1, 2, 3, 4}};
    nfs::send_frame(sockets[0], sent);
    const auto received = nfs::receive_frame(sockets[1]);
    require(received.operation == sent.operation);
    require(received.request_id == sent.request_id);
    require(received.payload == sent.payload);
    ::close(sockets[0]);
    ::close(sockets[1]);

    std::array<char, 64> template_path{};
    const std::string base = "/tmp/nfs-test-XXXXXX";
    std::copy(base.begin(), base.end(), template_path.begin());
    const char* directory = ::mkdtemp(template_path.data());
    require(directory != nullptr);
    const auto root = std::filesystem::path(directory) / "share";
    std::filesystem::create_directory(root);
    nfs::Storage storage(root.string());
    storage.make_directory("subdir");
    const std::vector<std::uint8_t> contents{'o', 'k'};
    storage.write("subdir/file", contents);
    require(storage.read("subdir/file") == contents);
    require(storage.list("subdir").size() == 1);
    const auto file_info = storage.stat("subdir/file");
    require(S_ISREG(file_info.mode));
    require(file_info.size == contents.size());

    storage.create_file("subdir/range", 0640, true);
    storage.write_range("subdir/range", 2, {'x', 'y'});
    const auto sparse = storage.read_range("subdir/range", 0, 4);
    require(sparse == std::vector<std::uint8_t>({0, 0, 'x', 'y'}));
    storage.append_range("subdir/range", {'z'});
    require(storage.stat("subdir/range").size == 5);
    storage.truncate("subdir/range", 3);
    storage.sync_file("subdir/range", false);
    storage.rename("subdir/range", "subdir/renamed", 0);
    require(storage.stat("subdir/renamed").size == 3);

    bool rejected_traversal = false;
    try {
        static_cast<void>(storage.read("../outside"));
    } catch (const nfs::ProtocolError&) {
        rejected_traversal = true;
    }
    require(rejected_traversal);

    std::filesystem::create_symlink("/etc/passwd", root / "outside-link");
    bool rejected_symlink = false;
    try {
        static_cast<void>(storage.read("outside-link"));
    } catch (const std::system_error&) {
        rejected_symlink = true;
    }
    require(rejected_symlink);
    std::filesystem::remove(root / "outside-link");

    storage.remove_file("subdir/file");
    storage.remove_file("subdir/renamed");
    storage.remove_directory("subdir");
    std::filesystem::remove(root);
    std::filesystem::remove(directory);
    return 0;
}

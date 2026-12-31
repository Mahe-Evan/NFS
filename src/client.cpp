#include "nfs/protocol.hpp"
#include "nfs/rpc_client.hpp"

#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <sys/stat.h>

namespace {

void usage(const char* program) {
    std::cerr << "Usage: NFS_TOKEN=... " << program
              << " HOST PORT {ls PATH|cat PATH|put LOCAL PATH|mkdir PATH|rm PATH|rmdir PATH}\n";
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 5) {
        usage(argv[0]);
        return 2;
    }
    const char* token = std::getenv("NFS_TOKEN");
    if (token == nullptr || std::strlen(token) < 16) {
        std::cerr << "NFS_TOKEN must contain at least 16 characters.\n";
        return 2;
    }
    try {
        nfs::RpcClient client(argv[1], argv[2], token);
        const std::string command(argv[3]);
        std::vector<std::uint8_t> payload;
        nfs::Operation operation{};
        if (command == "ls" || command == "cat" || command == "mkdir" ||
            command == "rm" || command == "rmdir") {
            if (argc != 5) throw std::runtime_error("wrong number of arguments");
            nfs::append_string(payload, argv[4]);
            if (command == "mkdir") nfs::append_u32(payload, 0755);
            if (command == "ls") operation = nfs::Operation::list;
            else if (command == "cat") operation = nfs::Operation::read;
            else if (command == "mkdir") operation = nfs::Operation::make_directory;
            else if (command == "rm") operation = nfs::Operation::remove_file;
            else operation = nfs::Operation::remove_directory;
        } else if (command == "put") {
            if (argc != 6) throw std::runtime_error("put requires LOCAL and PATH arguments");
            std::ifstream input(argv[4], std::ios::binary);
            if (!input) throw std::runtime_error("could not open local input file");
            std::vector<std::uint8_t> data((std::istreambuf_iterator<char>(input)),
                                           std::istreambuf_iterator<char>());
            if (data.size() > nfs::max_payload_size) throw std::runtime_error("file exceeds 16 MiB protocol limit");
            nfs::append_string(payload, argv[5]);
            nfs::append_u64(payload, data.size());
            payload.insert(payload.end(), data.begin(), data.end());
            operation = nfs::Operation::write;
        } else {
            usage(argv[0]);
            return 2;
        }
        const auto response = client.call(operation, std::move(payload));
        if (operation == nfs::Operation::read) {
            std::cout.write(reinterpret_cast<const char*>(response.payload.data()),
                            static_cast<std::streamsize>(response.payload.size()));
        } else if (operation == nfs::Operation::list) {
            std::size_t offset = 0;
            const auto& data = response.payload;
            if (data.size() < 4) throw nfs::ProtocolError("invalid directory response");
            const std::uint32_t count = (static_cast<std::uint32_t>(data[0]) << 24U) |
                                        (static_cast<std::uint32_t>(data[1]) << 16U) |
                                        (static_cast<std::uint32_t>(data[2]) << 8U) |
                                        static_cast<std::uint32_t>(data[3]);
            offset = 4;
            for (std::uint32_t i = 0; i < count; ++i) {
                const auto name = nfs::read_string(data, offset);
                const auto mode = nfs::read_u32(data, offset);
                const auto size = nfs::read_u64(data, offset);
                std::cout << (S_ISDIR(mode) ? "d " : "f ") << size << ' ' << name << '\n';
            }
            if (offset != data.size()) throw nfs::ProtocolError("extra directory response data");
        }
    } catch (const std::exception& error) {
        std::cerr << "nfs-client: " << error.what() << '\n';
        return 1;
    }
    return 0;
}

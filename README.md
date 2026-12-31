# Small Network File System (NFS)

A Linux/C++20 learning project that shares regular files and directories over
TCP. It contains an authenticated server, a command-line client, and a FUSE3
mount client.

## Architecture

```text
local applications -> Linux VFS -> nfs-mount (FUSE3)
                                      |
                             binary protocol over TCP
                                      |
                           nfs-server worker threads
                                      |
                           root-confined POSIX storage
```

`nfs_core` contains the frame codec, RPC client, and server storage layer. The
server accepts multiple clients and serializes storage operations. The FUSE
client disables data, attribute, and directory-entry caching so reads and
metadata lookups are sent to the server rather than served from stale client
caches. Each RPC is processed in server order; a large FUSE write may use
multiple RPCs and can be observed partway through by another client.

The FUSE adapter supports metadata lookup, directory listing, regular-file
create/open/read/write/truncate, directory creation/removal, file removal,
rename, and file `fsync`. Symlinks and special files are not supported. The
CLI still offers whole-file `cat`/`put` operations limited to 16 MiB; mounted
file I/O uses offset-based 1 MiB RPC chunks. Append writes are serialized on
the server.

## Wire protocol, version 2

Each frame uses network byte order:

| Field | Size | Meaning |
|---|---:|---|
| Magic | 4 bytes | ASCII `NFS1` |
| Version | 1 byte | `2` |
| Operation | 1 byte | Operation identifier |
| Status | 2 bytes | `0` in requests; result code in responses |
| Request ID | 8 bytes | Echoed by the response |
| Payload length | 4 bytes | Payload size, at most 16 MiB |

Strings are encoded as a 4-byte byte length followed by UTF-8 bytes. The first
frame on every connection must be `AUTHENTICATE` with one token string.
Operations include `STAT`, `READ_RANGE`, `WRITE_RANGE`, `APPEND_RANGE`,
`CREATE_FILE`, `TRUNCATE`, `RENAME`, `FSYNC`, `LIST`, `READ`, `WRITE`,
`MAKE_DIRECTORY`, `REMOVE_FILE`, and `REMOVE_DIRECTORY`.

## Build and tests

Install a C++20 toolchain, CMake, pkg-config, and FUSE3 development headers.
For example:

```sh
# Fedora
sudo dnf install gcc-c++ cmake pkgconf-pkg-config fuse3 fuse3-devel

# Ubuntu/Debian
sudo apt install build-essential cmake pkg-config fuse3 libfuse3-dev
```

Then build and run the unit tests:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

The real-mount integration test is opt-in because it requires `/dev/fuse` and
permission to mount FUSE:

```sh
cmake -S . -B build -DNFS_ENABLE_MOUNT_TESTS=ON
cmake --build build -j
ctest --test-dir build -R fuse-mount --output-on-failure
```

If FUSE3 development headers are unavailable, the server and CLI can still be
built with `-DNFS_BUILD_FUSE=OFF`.

## Run locally

In the server terminal:

```sh
export NFS_TOKEN="$(openssl rand -hex 32)"
mkdir -p /tmp/nfs-share
./build/nfs-server --root /tmp/nfs-share --bind 127.0.0.1 --port 9040
```

In another terminal, set the same token. To use the CLI:

```sh
export NFS_TOKEN='the-same-token'
./build/nfs-client 127.0.0.1 9040 mkdir docs
./build/nfs-client 127.0.0.1 9040 put ./notes.txt docs/notes.txt
./build/nfs-client 127.0.0.1 9040 ls docs
./build/nfs-client 127.0.0.1 9040 cat docs/notes.txt
```

To mount the share, create a mountpoint and run:

```sh
mkdir -p /tmp/nfs-mount
./build/nfs-mount 127.0.0.1 9040 /tmp/nfs-mount -f
```

While that command remains running, use the mounted directory in another
terminal:

```sh
ls -la /tmp/nfs-mount
mkdir /tmp/nfs-mount/from-local-app
printf 'written through FUSE\n' > /tmp/nfs-mount/from-local-app/hello.txt
cat /tmp/nfs-mount/from-local-app/hello.txt
mv /tmp/nfs-mount/from-local-app/hello.txt /tmp/nfs-mount/from-local-app/renamed.txt
rm /tmp/nfs-mount/from-local-app/renamed.txt
rmdir /tmp/nfs-mount/from-local-app
```

Unmount with `fusermount3 -u /tmp/nfs-mount`, then stop the server with Ctrl+C.
The mount client accepts FUSE options after the mountpoint; `-f` keeps it in
the foreground for easy testing.

The server defaults to loopback. Binding to a non-loopback interface sends the
bearer token and file data in plaintext; only use a trusted network until TLS
is implemented. This is a learning prototype, not a production filesystem:
it has no TLS, per-user authorization, quotas, automatic reconnection, or
retry for writes with an uncertain outcome.

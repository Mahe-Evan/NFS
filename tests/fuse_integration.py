#!/usr/bin/env python3

import os
import pathlib
import signal
import socket
import subprocess
import sys
import tempfile
import time


def wait_for_server(process, host, port):
    deadline = time.monotonic() + 10
    while time.monotonic() < deadline:
        if process.poll() is not None:
            raise RuntimeError(f"server exited early with status {process.returncode}")
        try:
            with socket.create_connection((host, port), timeout=0.2):
                return
        except OSError:
            time.sleep(0.1)
    raise TimeoutError("server did not start listening")


def wait_for_mount(process, mountpoint):
    deadline = time.monotonic() + 10
    while time.monotonic() < deadline:
        if process.poll() is not None:
            raise RuntimeError(f"mount client exited early with status {process.returncode}")
        if os.path.ismount(mountpoint):
            return
        time.sleep(0.1)
    raise TimeoutError("FUSE mount did not become active")


def main():
    server_binary, mount_binary, client_binary = sys.argv[1:4]
    token = "nfs-fuse-integration-test-token"
    host = "127.0.0.1"
    with tempfile.TemporaryDirectory(prefix="nfs-fuse-test-") as temporary:
        base = pathlib.Path(temporary)
        share = base / "share"
        mountpoint = base / "mount"
        share.mkdir()
        mountpoint.mkdir()
        with socket.socket() as reserve:
            reserve.bind((host, 0))
            port = reserve.getsockname()[1]

        environment = os.environ.copy()
        environment["NFS_TOKEN"] = token
        server = subprocess.Popen(
            [server_binary, "--root", str(share), "--bind", host, "--port", str(port)],
            env=environment,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE,
            text=True,
        )
        mount = None
        try:
            wait_for_server(server, host, port)
            client_directory = "cli-smoke"
            local_file = base / "cli-note.txt"
            local_file.write_bytes(b"CLI protocol v2\n")
            subprocess.run(
                [client_binary, host, str(port), "mkdir", client_directory],
                env=environment,
                check=True,
            )
            subprocess.run(
                [client_binary, host, str(port), "put", str(local_file),
                 f"{client_directory}/note.txt"],
                env=environment,
                check=True,
            )
            listing = subprocess.run(
                [client_binary, host, str(port), "ls", client_directory],
                env=environment,
                check=True,
                capture_output=True,
                text=True,
            )
            if "note.txt" not in listing.stdout:
                raise AssertionError("CLI directory listing omitted uploaded file")
            downloaded = subprocess.run(
                [client_binary, host, str(port), "cat", f"{client_directory}/note.txt"],
                env=environment,
                check=True,
                capture_output=True,
            )
            if downloaded.stdout != local_file.read_bytes():
                raise AssertionError("CLI file round-trip failed")
            subprocess.run(
                [client_binary, host, str(port), "rm", f"{client_directory}/note.txt"],
                env=environment,
                check=True,
            )
            subprocess.run(
                [client_binary, host, str(port), "rmdir", client_directory],
                env=environment,
                check=True,
            )
            mount = subprocess.Popen(
                [mount_binary, host, str(port), str(mountpoint), "-f"],
                env=environment,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.PIPE,
                text=True,
            )
            wait_for_mount(mount, mountpoint)

            subdirectory = mountpoint / "docs"
            subdirectory.mkdir()
            source = subdirectory / "large.bin"
            contents = bytes(range(256)) * 8193
            source.write_bytes(contents)
            if source.read_bytes() != contents:
                raise AssertionError("mounted read did not return written bytes")
            with source.open("ab") as file:
                file.write(b"append")
            if source.read_bytes() != contents + b"append":
                raise AssertionError("append write failed")

            with source.open("r+b") as file:
                file.seek(100)
                file.write(b"range-write")
                file.truncate(4096)
                file.flush()
                os.fsync(file.fileno())
            expected = bytearray(contents[:4096])
            expected[100:111] = b"range-write"
            if source.read_bytes() != expected:
                raise AssertionError("offset write or truncate failed")

            renamed = subdirectory / "renamed.bin"
            source.rename(renamed)
            if renamed.stat().st_size != 4096:
                raise AssertionError("stat or rename failed")
            if "renamed.bin" not in {entry.name for entry in subdirectory.iterdir()}:
                raise AssertionError("readdir did not expose renamed file")
            renamed.unlink()
            subdirectory.rmdir()
            print("FUSE file and directory operations passed")
        finally:
            if mount is not None:
                subprocess.run(
                    ["fusermount3", "-u", str(mountpoint)],
                    stdout=subprocess.DEVNULL,
                    stderr=subprocess.DEVNULL,
                    check=False,
                    timeout=5,
                )
                if mount.poll() is None:
                    mount.send_signal(signal.SIGTERM)
                    try:
                        mount.wait(timeout=5)
                    except subprocess.TimeoutExpired:
                        mount.kill()
                        mount.wait(timeout=5)
                if mount.returncode not in (0, -signal.SIGTERM):
                    error = mount.stderr.read() if mount.stderr is not None else ""
                    if error:
                        print(error, file=sys.stderr)
            if server.poll() is None:
                server.send_signal(signal.SIGTERM)
                try:
                    server.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    server.kill()
                    server.wait(timeout=5)


if __name__ == "__main__":
    main()

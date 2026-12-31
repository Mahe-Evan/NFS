cmake_minimum_required(VERSION 3.20)
project(nfs_mvp LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(Threads REQUIRED)

add_library(nfs_core
    src/protocol.cpp
    src/rpc_client.cpp
    src/storage.cpp
)
target_include_directories(nfs_core PUBLIC include)
target_compile_options(nfs_core PRIVATE -Wall -Wextra -Wpedantic -Wconversion)

add_executable(nfs-server src/server.cpp)
target_link_libraries(nfs-server PRIVATE nfs_core Threads::Threads)
target_compile_options(nfs-server PRIVATE -Wall -Wextra -Wpedantic -Wconversion)

add_executable(nfs-client src/client.cpp)
target_link_libraries(nfs-client PRIVATE nfs_core)
target_compile_options(nfs-client PRIVATE -Wall -Wextra -Wpedantic -Wconversion)

option(NFS_BUILD_FUSE "Build the FUSE3 mount client" ON)
if(NFS_BUILD_FUSE)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(FUSE3 REQUIRED IMPORTED_TARGET fuse3)
    add_executable(nfs-mount src/mount.cpp)
    target_link_libraries(nfs-mount PRIVATE nfs_core PkgConfig::FUSE3)
    target_compile_options(nfs-mount PRIVATE -Wall -Wextra -Wpedantic -Wconversion)
endif()

option(NFS_ENABLE_MOUNT_TESTS "Enable tests that mount a FUSE filesystem" OFF)
include(CTest)
if(BUILD_TESTING)
    add_executable(nfs-tests tests/protocol_test.cpp)
    target_link_libraries(nfs-tests PRIVATE nfs_core)
    add_test(NAME protocol COMMAND nfs-tests)
    if(NFS_ENABLE_MOUNT_TESTS)
        if(NOT NFS_BUILD_FUSE)
            message(FATAL_ERROR "NFS_ENABLE_MOUNT_TESTS requires NFS_BUILD_FUSE")
        endif()
        find_package(Python3 COMPONENTS Interpreter REQUIRED)
        add_test(NAME fuse-mount
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/fuse_integration.py
                    $<TARGET_FILE:nfs-server> $<TARGET_FILE:nfs-mount>
                    $<TARGET_FILE:nfs-client>)
        set_tests_properties(fuse-mount PROPERTIES LABELS "integration;fuse" TIMEOUT 45)
    endif()
endif()

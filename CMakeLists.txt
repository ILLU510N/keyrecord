cmake_minimum_required(VERSION 3.20)

# vcpkg 工具链：优先显式传入的 CMAKE_TOOLCHAIN_FILE，其次 VCPKG_ROOT 环境变量，
# 最后回退到常见本地安装路径；避免在 Linux/macOS 上误用 Windows 路径。
if(NOT CMAKE_TOOLCHAIN_FILE)
    if(DEFINED ENV{VCPKG_ROOT} AND EXISTS "$ENV{VCPKG_ROOT}/scripts/buildsystems/vcpkg.cmake")
        set(CMAKE_TOOLCHAIN_FILE "$ENV{VCPKG_ROOT}/scripts/buildsystems/vcpkg.cmake" CACHE STRING "Vcpkg toolchain file")
    elseif(EXISTS "C:/vcpkg/scripts/buildsystems/vcpkg.cmake")
        set(CMAKE_TOOLCHAIN_FILE "C:/vcpkg/scripts/buildsystems/vcpkg.cmake" CACHE STRING "Vcpkg toolchain file")
    elseif(EXISTS "D:/vcpkg/scripts/buildsystems/vcpkg.cmake" AND EXISTS "D:/vcpkg/installed")
        set(CMAKE_TOOLCHAIN_FILE "D:/vcpkg/scripts/buildsystems/vcpkg.cmake" CACHE STRING "Vcpkg toolchain file")
    endif()
endif()

project(keyrecord)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(KEYRECORD_SRC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/src")

if(APPLE)
    enable_language(OBJCXX)
endif()

foreach(candidate_prefix IN ITEMS "C:/vcpkg/installed/x64-windows" "D:/vcpkg/installed/x64-windows")
    if(EXISTS "${candidate_prefix}")
        list(APPEND CMAKE_PREFIX_PATH "${candidate_prefix}")
    endif()
endforeach()

# 目标平台三元组命名，用于发布包命名（keyrecord-<os>-<arch>）。
if(WIN32)
    set(KEYRECORD_OS_NAME "windows")
elseif(APPLE)
    set(KEYRECORD_OS_NAME "darwin")
else()
    set(KEYRECORD_OS_NAME "linux")
endif()
string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" KEYRECORD_ARCH_RAW)
if(KEYRECORD_ARCH_RAW MATCHES "arm64|aarch64")
    set(KEYRECORD_ARCH_NAME "arm64")
elseif(KEYRECORD_ARCH_RAW MATCHES "x86_64|amd64|x64")
    set(KEYRECORD_ARCH_NAME "x64")
elseif(KEYRECORD_ARCH_RAW STREQUAL "")
    set(KEYRECORD_ARCH_NAME "x64")
else()
    set(KEYRECORD_ARCH_NAME "${KEYRECORD_ARCH_RAW}")
endif()
set(KEYRECORD_PACKAGE_BASENAME "keyrecord-${KEYRECORD_OS_NAME}-${KEYRECORD_ARCH_NAME}")

# SQLite：优先 vcpkg 的 unofficial-sqlite3；缺失时回退到 CMake 内置 FindSQLite3。
find_package(unofficial-sqlite3 CONFIG QUIET)
if(TARGET unofficial::sqlite3::sqlite3)
    set(KEYRECORD_SQLITE_TARGET unofficial::sqlite3::sqlite3)
    set(KEYRECORD_SQLITE_FROM_VCPKG ON)
else()
    find_package(SQLite3 REQUIRED)
    set(KEYRECORD_SQLITE_TARGET SQLite::SQLite3)
    set(KEYRECORD_SQLITE_FROM_VCPKG OFF)
endif()

find_package(Threads REQUIRED)
find_package(Python3 COMPONENTS Interpreter QUIET)

find_path(KEYRECORD_BOOST_INCLUDE_DIR
    NAMES boost/beast.hpp
    HINTS
        "C:/vcpkg/installed/x64-windows/include"
        "D:/vcpkg/installed/x64-windows/include"
        "/opt/homebrew/include"
        "/usr/local/include"
        "/usr/include"
    DOC "Directory that contains the Boost headers root (the folder that contains boost/beast.hpp)"
)
if(NOT KEYRECORD_BOOST_INCLUDE_DIR
    OR NOT EXISTS "${KEYRECORD_BOOST_INCLUDE_DIR}/boost/asio.hpp"
    OR NOT EXISTS "${KEYRECORD_BOOST_INCLUDE_DIR}/boost/beast.hpp")
    message(FATAL_ERROR
        "Boost.Asio/Beast headers were not found. Install boost-asio and boost-beast or pass -DKEYRECORD_BOOST_INCLUDE_DIR=<path>.")
endif()

if(WIN32)
    add_definitions(-DUNICODE -D_UNICODE)
endif()

file(GLOB_RECURSE KEYRECORD_STATIC_RESOURCE_FILES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/visualize/public/*"
)
set(KEYRECORD_GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
set(KEYRECORD_GENERATED_RESOURCES_CPP "${KEYRECORD_GENERATED_DIR}/generated_resources.cpp")
set(KEYRECORD_GENERATED_RESOURCES_H "${KEYRECORD_GENERATED_DIR}/generated_resources.h")

set(KEYRECORD_APP_RESOURCE_RC "")
if(WIN32)
    set(KEYRECORD_ICON_FILE "${CMAKE_CURRENT_SOURCE_DIR}/resources/keyrecord.ico")
    set(KEYRECORD_APP_RESOURCE_RC "${CMAKE_CURRENT_BINARY_DIR}/keyrecord.rc")

    if(NOT EXISTS "${KEYRECORD_ICON_FILE}")
        message(FATAL_ERROR "Application icon not found: ${KEYRECORD_ICON_FILE}")
    endif()

    configure_file(
        "${CMAKE_CURRENT_SOURCE_DIR}/src/keyrecord.rc.in"
        "${KEYRECORD_APP_RESOURCE_RC}"
        @ONLY
    )
    set_source_files_properties("${KEYRECORD_APP_RESOURCE_RC}"
        PROPERTIES OBJECT_DEPENDS "${KEYRECORD_ICON_FILE}"
    )
endif()

function(copy_sqlite_dll target_name)
    if(WIN32 AND (KEYRECORD_SQLITE_FROM_VCPKG OR EXISTS "$<TARGET_FILE:${KEYRECORD_SQLITE_TARGET}>"))
        if(KEYRECORD_SQLITE_FROM_VCPKG)
            add_custom_command(TARGET ${target_name} POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    $<TARGET_FILE:${KEYRECORD_SQLITE_TARGET}>
                    $<TARGET_FILE_DIR:${target_name}>
            )
        endif()
    endif()
endfunction()

function(enable_msvc_utf8 target_name)
    if(MSVC)
        target_compile_options(${target_name} PRIVATE /utf-8)
    endif()
endfunction()

add_custom_command(
    OUTPUT
        "${KEYRECORD_GENERATED_RESOURCES_CPP}"
        "${KEYRECORD_GENERATED_RESOURCES_H}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${KEYRECORD_GENERATED_DIR}"
    COMMAND ${CMAKE_COMMAND}
        -DINPUT_DIR=${CMAKE_CURRENT_SOURCE_DIR}/visualize/public
        -DOUTPUT_CPP=${KEYRECORD_GENERATED_RESOURCES_CPP}
        -DOUTPUT_H=${KEYRECORD_GENERATED_RESOURCES_H}
        -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/GenerateEmbeddedResources.cmake"
    DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/cmake/GenerateEmbeddedResources.cmake"
        ${KEYRECORD_STATIC_RESOURCE_FILES}
    VERBATIM
)

# 1. 内嵌静态资源库
add_library(keyrecord_resources STATIC
    src/embedded_resources.cpp
    "${KEYRECORD_GENERATED_RESOURCES_CPP}"
)
target_include_directories(keyrecord_resources
    PUBLIC ${KEYRECORD_SRC_DIR}
    PRIVATE "${KEYRECORD_GENERATED_DIR}"
)

# 2. 核心共享库（配置解析、键位元数据表、SPSC 状态机写入器、只读连接池查询与异步 HTTP 服务）
add_library(keyrecord_core STATIC
    src/app_config.cpp
    src/key_metadata.cpp
    src/key_event_writer.cpp
    src/visualization_service.cpp
    src/server.cpp
    src/platform/platform_util.cpp
)
target_include_directories(keyrecord_core PUBLIC
    ${KEYRECORD_SRC_DIR}
    ${KEYRECORD_BOOST_INCLUDE_DIR}
)
if(WIN32)
    target_compile_definitions(keyrecord_core PUBLIC _WIN32_WINNT=0x0601)
endif()
target_link_libraries(keyrecord_core PUBLIC
    ${KEYRECORD_SQLITE_TARGET}
    keyrecord_resources
    Threads::Threads
)
if(WIN32)
    target_link_libraries(keyrecord_core PUBLIC ws2_32 shell32)
endif()

# 3. 单一主可执行文件（默认采集常驻模式；传入 --server [db_path] 进入独立只读服务模式）
if(WIN32)
    set(KEYRECORD_PLATFORM_SOURCES
        src/platform/capture_backend_windows.cpp
        src/platform/autostart_windows.cpp
        src/platform/tray_windows.cpp
    )
    set(KEYRECORD_EXECUTABLE_OPTIONS WIN32)
elseif(APPLE)
    find_library(KEYRECORD_APPLICATION_SERVICES_FRAMEWORK ApplicationServices REQUIRED)
    find_library(KEYRECORD_APPKIT_FRAMEWORK AppKit REQUIRED)
    set(KEYRECORD_PLATFORM_SOURCES
        src/platform/capture_backend_macos.mm
        src/platform/tray_macos.mm
    )
    set_source_files_properties(
        src/platform/capture_backend_macos.mm
        src/platform/tray_macos.mm
        PROPERTIES COMPILE_OPTIONS "-fobjc-arc"
    )
elseif(UNIX)
    set(KEYRECORD_PLATFORM_SOURCES
        src/platform/capture_backend_linux.cpp
        src/platform/tray_stub.cpp
    )
else()
    message(FATAL_ERROR "Unsupported platform: ${CMAKE_SYSTEM_NAME}")
endif()

add_executable(keyrecord ${KEYRECORD_EXECUTABLE_OPTIONS}
    src/main.cpp
    src/tray_app.cpp
    ${KEYRECORD_PLATFORM_SOURCES}
    ${KEYRECORD_APP_RESOURCE_RC}
)
target_link_libraries(keyrecord PRIVATE keyrecord_core)
if(WIN32)
    target_link_libraries(keyrecord PRIVATE advapi32)
elseif(APPLE)
    target_link_libraries(keyrecord PRIVATE
        ${KEYRECORD_APPLICATION_SERVICES_FRAMEWORK}
        ${KEYRECORD_APPKIT_FRAMEWORK}
    )
endif()
copy_sqlite_dll(keyrecord)

# 发布归档构建目标
if(WIN32)
    set(KEYRECORD_PACKAGE_FILE "${CMAKE_BINARY_DIR}/${KEYRECORD_PACKAGE_BASENAME}.zip")
    set(KEYRECORD_ARCHIVE_FORMAT "zip")
else()
    set(KEYRECORD_PACKAGE_FILE "${CMAKE_BINARY_DIR}/${KEYRECORD_PACKAGE_BASENAME}.tar.gz")
    set(KEYRECORD_ARCHIVE_FORMAT "gztar")
endif()

set(KEYRECORD_RELEASE_PACKAGE_ENV
    BUILD_CONFIG=$<CONFIG>
    SOURCE_DIR=$<TARGET_FILE_DIR:keyrecord>
    TARGET_DIR=${CMAKE_BINARY_DIR}/release_package/$<CONFIG>
    OUTPUT_ARCHIVE=${KEYRECORD_PACKAGE_FILE}
    ARCHIVE_FORMAT=${KEYRECORD_ARCHIVE_FORMAT}
    KEYRECORD_EXE_PATH=$<TARGET_FILE:keyrecord>
    CONFIG_EXAMPLE_PATH=${CMAKE_CURRENT_SOURCE_DIR}/resources/config.example.ini
    MIGRATE_SCRIPT_PATH=${CMAKE_CURRENT_SOURCE_DIR}/scripts/migrate_v1_to_v2.py
)
if(KEYRECORD_SQLITE_FROM_VCPKG)
    list(APPEND KEYRECORD_RELEASE_PACKAGE_ENV SQLITE_DLL_PATH=$<TARGET_FILE:${KEYRECORD_SQLITE_TARGET}>)
else()
    list(APPEND KEYRECORD_RELEASE_PACKAGE_ENV SQLITE_DLL_PATH=)
endif()
if(KEYRECORD_OS_NAME STREQUAL "linux")
    list(APPEND KEYRECORD_RELEASE_PACKAGE_ENV
        SERVICE_FILE_PATH=${CMAKE_CURRENT_SOURCE_DIR}/packaging/keyrecord.service
    )
else()
    list(APPEND KEYRECORD_RELEASE_PACKAGE_ENV SERVICE_FILE_PATH=)
endif()

add_custom_target(keyrecord_release_package ALL
    COMMAND ${CMAKE_COMMAND} -E env
        ${KEYRECORD_RELEASE_PACKAGE_ENV}
        ${CMAKE_COMMAND} -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/PackageRelease.cmake
    COMMENT "Creating release package ${KEYRECORD_PACKAGE_BASENAME}"
    VERBATIM
)
add_dependencies(keyrecord_release_package keyrecord)

# 高层行为测试集合
enable_testing()
set(KEYRECORD_DEBUG_TEST_TARGETS)

function(add_keyrecord_test target_name)
    set(options COPY_SQLITE_DLL)
    set(multiValueArgs SOURCES LINKS DEFINITIONS)
    cmake_parse_arguments(ARG "${options}" "" "${multiValueArgs}" ${ARGN})

    add_executable(${target_name} ${ARG_SOURCES})
    target_include_directories(${target_name} PRIVATE ${KEYRECORD_SRC_DIR})
    if(ARG_LINKS)
        target_link_libraries(${target_name} PRIVATE ${ARG_LINKS})
    endif()
    if(ARG_DEFINITIONS)
        target_compile_definitions(${target_name} PRIVATE ${ARG_DEFINITIONS})
    endif()
    if(ARG_COPY_SQLITE_DLL)
        copy_sqlite_dll(${target_name})
    endif()
    add_test(NAME ${target_name} COMMAND ${target_name})
    set(KEYRECORD_DEBUG_TEST_TARGETS
        ${KEYRECORD_DEBUG_TEST_TARGETS}
        ${target_name}
        PARENT_SCOPE
    )
endfunction()

add_keyrecord_test(end_to_end_tests
    SOURCES src/tests/end_to_end_tests.cpp
    LINKS keyrecord_core
    COPY_SQLITE_DLL
)

set(MIGRATION_TEST_DEFS
    "KEYRECORD_MIGRATE_SCRIPT_PATH=\"${CMAKE_CURRENT_SOURCE_DIR}/scripts/migrate_v1_to_v2.py\""
)
if(Python3_Interpreter_FOUND)
    file(TO_CMAKE_PATH "${Python3_EXECUTABLE}" KEYRECORD_PYTHON_PATH_NORMALIZED)
    list(APPEND MIGRATION_TEST_DEFS
        "KEYRECORD_PYTHON_EXECUTABLE=\"${KEYRECORD_PYTHON_PATH_NORMALIZED}\""
    )
endif()

add_keyrecord_test(benchmark_and_migration_tests
    SOURCES src/tests/benchmark_and_migration_tests.cpp
    LINKS keyrecord_core
    DEFINITIONS ${MIGRATION_TEST_DEFS}
    COPY_SQLITE_DLL
)

add_keyrecord_test(platform_edge_tests
    SOURCES src/tests/platform_edge_tests.cpp
    LINKS keyrecord_core
    COPY_SQLITE_DLL
)

if(WIN32)
    add_keyrecord_test(autostart_tests
        SOURCES src/tests/autostart_tests.cpp src/platform/autostart_windows.cpp
        LINKS keyrecord_core advapi32
        COPY_SQLITE_DLL
    )
endif()

set(KEYRECORD_UTF8_TARGETS
    keyrecord_resources
    keyrecord_core
    keyrecord
    ${KEYRECORD_DEBUG_TEST_TARGETS}
)
foreach(target_name IN LISTS KEYRECORD_UTF8_TARGETS)
    enable_msvc_utf8(${target_name})
endforeach()

add_custom_target(keyrecord_debug_tests)
add_dependencies(keyrecord_debug_tests ${KEYRECORD_DEBUG_TEST_TARGETS})

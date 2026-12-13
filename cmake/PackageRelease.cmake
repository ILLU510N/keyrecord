# keyrecord_release_package 目标调用此脚本生成跨平台单二进制发布归档。

cmake_minimum_required(VERSION 3.20)

set(BUILD_CONFIG "$ENV{BUILD_CONFIG}")
if(BUILD_CONFIG AND NOT BUILD_CONFIG STREQUAL "Release")
    message(STATUS "Skipping release package for ${BUILD_CONFIG} build")
    return()
endif()

set(TARGET_DIR "$ENV{TARGET_DIR}")
set(OUTPUT_ARCHIVE "$ENV{OUTPUT_ARCHIVE}")
set(ARCHIVE_FORMAT "$ENV{ARCHIVE_FORMAT}")
set(SOURCE_DIR "$ENV{SOURCE_DIR}")
set(KEYRECORD_EXE_PATH "$ENV{KEYRECORD_EXE_PATH}")
set(SQLITE_DLL_PATH "$ENV{SQLITE_DLL_PATH}")
set(CONFIG_EXAMPLE_PATH "$ENV{CONFIG_EXAMPLE_PATH}")
set(MIGRATE_SCRIPT_PATH "$ENV{MIGRATE_SCRIPT_PATH}")
set(SERVICE_FILE_PATH "$ENV{SERVICE_FILE_PATH}")

if(NOT TARGET_DIR OR NOT OUTPUT_ARCHIVE OR NOT SOURCE_DIR)
    message(FATAL_ERROR "Missing required environment variables: TARGET_DIR, OUTPUT_ARCHIVE, SOURCE_DIR")
endif()
if(NOT ARCHIVE_FORMAT)
    set(ARCHIVE_FORMAT "gztar")
endif()

file(REMOVE_RECURSE "${TARGET_DIR}")
file(MAKE_DIRECTORY "${TARGET_DIR}")

file(COPY "${CMAKE_CURRENT_LIST_DIR}/../LICENSE" DESTINATION "${TARGET_DIR}")

if(KEYRECORD_EXE_PATH AND EXISTS "${KEYRECORD_EXE_PATH}")
    file(COPY "${KEYRECORD_EXE_PATH}" DESTINATION "${TARGET_DIR}")
endif()

if(SQLITE_DLL_PATH AND EXISTS "${SQLITE_DLL_PATH}")
    file(COPY "${SQLITE_DLL_PATH}" DESTINATION "${TARGET_DIR}")
endif()

file(GLOB runtimeDlls "${SOURCE_DIR}/*.dll")
if(runtimeDlls)
    file(COPY ${runtimeDlls} DESTINATION "${TARGET_DIR}")
endif()

if(CONFIG_EXAMPLE_PATH AND EXISTS "${CONFIG_EXAMPLE_PATH}")
    file(COPY "${CONFIG_EXAMPLE_PATH}" DESTINATION "${TARGET_DIR}")
endif()

if(MIGRATE_SCRIPT_PATH AND EXISTS "${MIGRATE_SCRIPT_PATH}")
    file(COPY "${MIGRATE_SCRIPT_PATH}" DESTINATION "${TARGET_DIR}")
endif()

if(SERVICE_FILE_PATH AND EXISTS "${SERVICE_FILE_PATH}")
    file(COPY "${SERVICE_FILE_PATH}" DESTINATION "${TARGET_DIR}")
endif()

file(REMOVE "${OUTPUT_ARCHIVE}")
if(ARCHIVE_FORMAT STREQUAL "zip")
    set(archiveArgs cf "${OUTPUT_ARCHIVE}" --format=zip -- .)
else()
    set(archiveArgs czf "${OUTPUT_ARCHIVE}" -- .)
endif()

execute_process(
    COMMAND ${CMAKE_COMMAND} -E tar ${archiveArgs}
    WORKING_DIRECTORY "${TARGET_DIR}"
    RESULT_VARIABLE result
)
if(result)
    message(FATAL_ERROR "Failed to create archive: ${result}")
endif()

file(REMOVE_RECURSE "${TARGET_DIR}")

message(STATUS "Created release package: ${OUTPUT_ARCHIVE}")

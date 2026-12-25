cmake_minimum_required(VERSION 3.22.1)

project("freellm_android")

set(NODEJS_MOBILE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../../../.deps-cache/nodejs-mobile")
set(SQLITE3_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../../../.deps-cache/sqlite3")

include_directories(
    "${NODEJS_MOBILE_DIR}/include/node"
    "${SQLITE3_DIR}"
)

add_library(
    node
    SHARED
    IMPORTED
)

set_target_properties(
    node
    PROPERTIES
    IMPORTED_LOCATION "${NODEJS_MOBILE_DIR}/bin/${ANDROID_ABI}/libnode.so"
)

add_library(
    freellm_node
    SHARED
    node_bridge.cpp
)

add_library(
    android_sqlite
    SHARED
    android_sqlite_napi.cpp
    "${SQLITE3_DIR}/sqlite3.c"
)

find_library(
    log-lib
    log
)

target_link_libraries(
    freellm_node
    node
    ${log-lib}
)

target_link_libraries(
    android_sqlite
    node
    ${log-lib}
)

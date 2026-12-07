cmake_minimum_required(VERSION 3.5)

# DuckDB extension name. LOAD rvbbit installs functions in the rvbbit schema.
set(TARGET_NAME rvbbit)

set(EXTENSION_NAME ${TARGET_NAME}_extension)
set(LOADABLE_EXTENSION_NAME ${TARGET_NAME}_loadable_extension)

project(${TARGET_NAME})

set(CMAKE_CXX_STANDARD
    "17"
    CACHE STRING "C++ standard to enforce")
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include_directories(src/include)

set(EXTENSION_SOURCES
    src/json_mini.cpp
    src/http_curl.cpp
    src/engine.cpp
    src/providers.cpp
    src/mcp.cpp
    src/mcp_loopback.cpp
    src/decisions.cpp
    src/llm.cpp
    src/operators.cpp
    src/aggregates.cpp
    src/embeddings.cpp
    src/grammar.cpp
    src/explain_cost.cpp
    src/rvbbit_extension.cpp)

# Apple's spawn.h is not valid C++. The stdio MCP spawn lives in a C file.
if(NOT WIN32 AND NOT EMSCRIPTEN)
  list(APPEND EXTENSION_SOURCES src/stdio_spawn.c)
endif()

build_static_extension(${TARGET_NAME} ${EXTENSION_SOURCES})
build_loadable_extension(${TARGET_NAME} " " ${EXTENSION_SOURCES})

# libcurl is the HTTP client. httpfs is not required. vcpkg.json pins curl
# for a reproducible extension build; this tree also accepts the system library.
find_package(CURL REQUIRED)
target_link_libraries(${EXTENSION_NAME} CURL::libcurl)
target_link_libraries(${LOADABLE_EXTENSION_NAME} CURL::libcurl)
if(WIN32)
  target_link_libraries(${EXTENSION_NAME} ws2_32)
  target_link_libraries(${LOADABLE_EXTENSION_NAME} ws2_32)
endif()

install(
  TARGETS ${EXTENSION_NAME}
  EXPORT "${DUCKDB_EXPORT_SET}"
  LIBRARY DESTINATION "${INSTALL_LIB_DIR}"
  ARCHIVE DESTINATION "${INSTALL_LIB_DIR}")

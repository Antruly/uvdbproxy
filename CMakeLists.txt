cmake_minimum_required(VERSION 3.20)
project(uvdbproxy VERSION 0.2.45 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# --- libuvcpp -------------------------------------------------------------
if(MINGW)
  if(NOT UVCPP_ROOT)
    message(FATAL_ERROR "MinGW build needs -DUVCPP_ROOT=<libuvcpp mingw prefix>")
  endif()
  set(UVP_UVCPP_TARGET "${UVCPP_ROOT}/lib/libuvcpp.dll.a")
  if(NOT EXISTS "${UVP_UVCPP_TARGET}")
    message(FATAL_ERROR "libuvcpp MinGW import library not found: ${UVP_UVCPP_TARGET}")
  endif()
  include_directories("${UVCPP_ROOT}/include")
  set(UVP_UVCPP_ROUTE "MinGW prebuilt (${UVCPP_ROOT})")
  # crypto.cpp uses OpenSSL's libcrypto; a MinGW build needs a Windows
  # OpenSSL prefix (pass -DOPENSSL_ROOT_DIR=<prefix>).
  find_package(OpenSSL REQUIRED)
else()
  # libuvcpp is located either through its CMake package or, for prebuilt
  # release archives, through pkg-config. Both routes are kept.
  option(UVP_USE_PKGCONFIG "Force the pkg-config route for libuvcpp" OFF)
  if(NOT UVP_USE_PKGCONFIG)
    find_package(uvcpp 1.7.0 CONFIG QUIET)
  endif()

  if(uvcpp_FOUND)
    set(UVP_UVCPP_TARGET uvcpp::uvcpp)
    set(UVP_UVCPP_ROUTE "CMake package (${uvcpp_DIR})")
  else()
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(UVCPP REQUIRED IMPORTED_TARGET "uvcpp>=1.7.0")
    set(UVP_UVCPP_TARGET PkgConfig::UVCPP)
    set(UVP_UVCPP_ROUTE "pkg-config (${UVCPP_VERSION})")
  endif()
endif()

message(STATUS "uvp: libuvcpp via ${UVP_UVCPP_ROUTE}")

# --- libmysqlclient -------------------------------------------------------
if(MINGW)
  # A MariaDB Connector/C Windows drop has include/mysql/mysql.h and
  # libdllimp/libdll (import library and runtime DLL).
  set(MYSQLCLIENT_ROOT "" CACHE PATH
      "MariaDB Connector/C Windows prefix (include/mysql and libdllimp)")
  set(MYSQLCLIENT_INCLUDE_DIR "${MYSQLCLIENT_ROOT}/include")
  set(MYSQLCLIENT_LIBRARY "${MYSQLCLIENT_ROOT}/libdllimp")
  if(NOT EXISTS "${MYSQLCLIENT_INCLUDE_DIR}/mysql/mysql.h")
    message(FATAL_ERROR "mysql.h not found under ${MYSQLCLIENT_INCLUDE_DIR}")
  endif()
  if(NOT EXISTS "${MYSQLCLIENT_LIBRARY}")
    message(FATAL_ERROR "MariaDB import library not found: ${MYSQLCLIENT_LIBRARY}")
  endif()
else()
  # The local development drop ships headers under <root>/include/mysql and a
  # static archive under <root>/lib/x86_64-linux-gnu. Its libmysqlclient.so is
  # a dangling symlink, so a static archive is preferred when present and a
  # shared library only when one really resolves.
  set(MYSQLCLIENT_ROOT "" CACHE PATH
      "Prefix whose include/mysql/mysql.h and lib*/libmysqlclient.* are used")

  find_path(MYSQLCLIENT_INCLUDE_DIR
    NAMES mysql/mysql.h
    HINTS "${MYSQLCLIENT_ROOT}/include"
          "${MYSQLCLIENT_ROOT}/usr/include"
          /home/zwy/.local/mysqlclient-dev/usr/include
    DOC "Directory containing mysql/mysql.h")

  set(_mysql_static_candidates
    "${MYSQLCLIENT_ROOT}/lib/x86_64-linux-gnu/libmysqlclient.a"
    "${MYSQLCLIENT_ROOT}/usr/lib/x86_64-linux-gnu/libmysqlclient.a"
    "${MYSQLCLIENT_ROOT}/lib/libmysqlclient.a"
    "${MYSQLCLIENT_ROOT}/usr/lib/libmysqlclient.a")
  set(MYSQLCLIENT_LIBRARY "")
  foreach(_cand ${_mysql_static_candidates})
    if(EXISTS "${_cand}")
      set(MYSQLCLIENT_LIBRARY "${_cand}")
      break()
    endif()
  endforeach()
  if(NOT MYSQLCLIENT_LIBRARY)
    find_library(MYSQLCLIENT_LIBRARY
      NAMES mysqlclient
      HINTS "${MYSQLCLIENT_ROOT}/lib/x86_64-linux-gnu"
            "${MYSQLCLIENT_ROOT}/usr/lib/x86_64-linux-gnu"
            "${MYSQLCLIENT_ROOT}/lib"
            "${MYSQLCLIENT_ROOT}/usr/lib")
  endif()

  if(NOT MYSQLCLIENT_INCLUDE_DIR OR NOT MYSQLCLIENT_LIBRARY)
    message(FATAL_ERROR
      "libmysqlclient not found. Pass -DMYSQLCLIENT_ROOT=<prefix> whose "
      "include/mysql/mysql.h and lib*/libmysqlclient.* live.")
  endif()
  find_package(OpenSSL REQUIRED)
  find_package(ZLIB REQUIRED)
endif()

find_package(Threads REQUIRED)
find_package(SQLite3 REQUIRED)
message(STATUS "SQLite3: ${SQLite3_LIBRARIES}")
message(STATUS "libmysqlclient: ${MYSQLCLIENT_LIBRARY}")
message(STATUS "libmysqlclient headers: ${MYSQLCLIENT_INCLUDE_DIR}")

# Backend-independent code (no libuv): hashing, auth storage, config, the
# MySQL protocol primitives, and the session store. Kept in a library so the
# unit tests link exactly the code the binary runs.
add_library(uvdbproxy_core STATIC
  src/auth.cpp
  src/binlog_log.cpp
  src/compare.cpp
  src/config.cpp
  src/crypto.cpp
  src/fsutil.cpp
  src/json.cpp
  src/mysql_proto.cpp
  src/session.cpp
  src/sql_store.cpp
)

set(CONSOLE_HTML "${CMAKE_CURRENT_SOURCE_DIR}/web/console.html")
set(CONSOLE_HTML_CPP "${CMAKE_CURRENT_BINARY_DIR}/generated/console_html.cpp")
add_custom_command(
  OUTPUT "${CONSOLE_HTML_CPP}"
  COMMAND "${CMAKE_COMMAND}"
          "-DINPUT=${CONSOLE_HTML}"
          "-DOUTPUT=${CONSOLE_HTML_CPP}"
          -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_html.cmake"
  DEPENDS "${CONSOLE_HTML}" "${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_html.cmake"
  COMMENT "Embedding web/console.html"
  VERBATIM)

add_executable(uvdbproxy
  src/main.cpp
  src/auth_pages.cpp
  src/binlog_sync.cpp
  src/dashboard.cpp
  src/replica_ops.cpp
  src/on_update.cpp
  src/insert_rewrite.cpp
  src/system_metrics.cpp
  src/manual_analysis.cpp
  src/tx_outbox.cpp
  src/prepared.cpp
  src/upstream.cpp
  src/state.cpp
  src/proxy.cpp
  "${CONSOLE_HTML_CPP}"
)

target_include_directories(uvdbproxy PRIVATE
  "${MYSQLCLIENT_INCLUDE_DIR}"
  "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_include_directories(uvdbproxy_core PUBLIC
  "${MYSQLCLIENT_INCLUDE_DIR}"
  "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(uvdbproxy_core PUBLIC SQLite::SQLite3)
if(MINGW)
  target_link_libraries(uvdbproxy_core PUBLIC ws2_32)
else()
  target_link_libraries(uvdbproxy_core PUBLIC OpenSSL::Crypto)
endif()
if(NOT MSVC)
  target_compile_options(uvdbproxy_core PRIVATE -Wall -Wextra -Wpedantic)
endif()
target_link_libraries(uvdbproxy PRIVATE uvdbproxy_core)

if(MINGW)
  target_include_directories(uvdbproxy_core PRIVATE ${OPENSSL_INCLUDE_DIR})
  target_link_libraries(uvdbproxy PRIVATE
    ${UVP_UVCPP_TARGET}
    "${MYSQLCLIENT_LIBRARY}"
    OpenSSL::Crypto
    ws2_32 secur32 crypt32 bcrypt advapi32 iphlpapi psapi userenv shell32 ole32
    Threads::Threads)
else()
  target_link_libraries(uvdbproxy PRIVATE
    ${UVP_UVCPP_TARGET}
    uv
    "${MYSQLCLIENT_LIBRARY}"
    OpenSSL::SSL OpenSSL::Crypto
    ZLIB::ZLIB
    Threads::Threads
    ${CMAKE_DL_LIBS}
    resolv
    m)
endif()

# The static libmysqlclient also needs zstd on Ubuntu builds of the client.
if(NOT MINGW)
  find_library(ZSTD_LIBRARY NAMES zstd)
  if(ZSTD_LIBRARY)
    target_link_libraries(uvdbproxy PRIVATE "${ZSTD_LIBRARY}")
  endif()
endif()
# Unit tests use the pure C++ parts of the core library only; linking the
# static libmysqlclient would drag in its full dependency set for no reason.
if(NOT MINGW)
  target_link_libraries(uvdbproxy_core PRIVATE Threads::Threads)
endif()

# glibc resolves a dependency's own dependencies from that library's
# DT_RUNPATH; the prebuilt libuvcpp ships as a shared object next to its
# dependencies. Keep the legacy DT_RPATH tag so the build-tree binary starts.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  target_link_options(uvdbproxy PRIVATE "LINKER:--disable-new-dtags")
endif()

if(MSVC)
  target_compile_options(uvdbproxy PRIVATE /W4 /permissive- /utf-8)
else()
  target_compile_options(uvdbproxy PRIVATE -Wall -Wextra -Wpedantic)
endif()

# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------
include(CTest)

if(BUILD_TESTING)
  add_executable(uvdbproxy_unit_tests tests/unit_tests.cpp)
  target_link_libraries(uvdbproxy_unit_tests PRIVATE uvdbproxy_core)
  target_include_directories(uvdbproxy_unit_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src")
  if(NOT MSVC)
    target_compile_options(uvdbproxy_unit_tests PRIVATE -Wall -Wextra)
  endif()
  add_test(NAME unit_tests COMMAND uvdbproxy_unit_tests)

  # The integration suite drives the real binary over loopback. It creates its
  # data directories through tempfile, so pin TMPDIR to a normal filesystem:
  # some network/FUSE mounts ignore chmod and would defeat the 0600 check.
  find_package(Python3 COMPONENTS Interpreter REQUIRED)
  add_test(NAME integration_tests
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/integration_test.py
            --binary $<TARGET_FILE:uvdbproxy>)
  set_tests_properties(integration_tests PROPERTIES
    ENVIRONMENT "TMPDIR=/tmp"
    TIMEOUT 120)
endif()

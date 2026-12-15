# Windows MinGW-w64 build

Requirements:

- `x86_64-w64-mingw32-g++` (MinGW-w64, win32 thread model in this setup)
- libuvcpp MinGW prebuilt prefix (`UVCPP_ROOT`, must contain `lib/libuvcpp.dll.a`)
- MariaDB Connector/C Windows drop (`MYSQLCLIENT_ROOT`, with `include/mysql/mysql.h`,
  `libdllimp`, and runtime `libdll` copied as `libmariadb.dll`)
- OpenSSL MinGW prefix (`OPENSSL_ROOT_DIR`, static `libcrypto.a`; libcrypto is
  used by `src/crypto.cpp`)
- SQLite3 amalgamation cross-built as a static MinGW library
  (`SQLite3_INCLUDE_DIR`, `SQLite3_LIBRARY`)

Example configure (paths are local examples; pass your own prefixes):

```bash
cmake -S . -B build-mingw \
  -DCMAKE_SYSTEM_NAME=Windows \
  -DCMAKE_CXX_COMPILER=x86_64-w64-mingw32-g++ \
  -DCMAKE_BUILD_TYPE=Release \
  -DUVCPP_ROOT=$HOME/.local/uvcpp-1.15.1-mingw/libuvcpp-1.15.1-mingw-x64 \
  -DMYSQLCLIENT_ROOT=$HOME/.local/mariadb-connector-c-win \
  -DOPENSSL_ROOT_DIR=$HOME/.local/mingw64-molink \
  -DSQLite3_INCLUDE_DIR=<sqlite3-prefix>/include \
  -DSQLite3_LIBRARY=<sqlite3-prefix>/lib/libsqlite3.a \
  -DBUILD_TESTING=OFF
cmake --build build-mingw -j2
```

Package `uvdbproxy.exe` together with `libuvcpp.dll`, `libmariadb.dll`, the
MariaDB auth plugin DLLs, and the MinGW runtime DLLs (`libgcc_s_seh-1.dll`,
`libstdc++-6.dll`, `libwinpthread-1.dll`). See `WINDOWS-README.md` in the
release archive for runtime setup.

#!/bin/sh
set -eu
DIR="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
cd "$DIR"
if [ ! -f proxy.ini ]; then
  cp proxy.ini.example proxy.ini
  echo "已创建 proxy.ini（来自 proxy.ini.example），请先编辑主库/从库连接。"
fi
mkdir -p data
if [ -d lib ]; then
  LD_LIBRARY_PATH="$DIR/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
  export LD_LIBRARY_PATH
fi
exec "$DIR/uvdbproxy" --config proxy.ini --data-dir data "$@"

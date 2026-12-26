#!/bin/sh
# Builds build/leecloud. LEE names the Lee compiler (default: lee on the path).
set -e
cd "$(dirname "$0")"
sh tools/embed.sh
sh tools/ffi.sh
mkdir -p build
${LEE:-lee} build -o build/leecloud

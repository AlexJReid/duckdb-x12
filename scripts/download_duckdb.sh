#!/bin/sh
# Install a matching DuckDB headers/shared-library pair; cache by version/asset.
set -eu

version=${1:?usage: download_duckdb.sh VERSION [DESTINATION] [PLATFORM]}
destination=${2:-third_party/libduckdb}
# PLATFORM names a cross-compile target (windows-amd64); by default the build host is used.
platform=${3:-}
# Normalize trailing slashes so directory replacement has consistent semantics.
while [ "${destination%/}" != "$destination" ]; do destination=${destination%/}; done
case "$destination" in
    '' | . | .. | */. | */..) echo "unsafe destination: $destination" >&2; exit 1 ;;
esac

# A second file the archive must hold: the import library a Windows link needs.
import_library=
if [ -n "$platform" ]; then
    case "$platform" in
    windows-amd64)
        asset=duckdb-shared-libs-windows-amd64.tar.gz
        library=duckdb.dll
        import_library=duckdb.lib
        ;;
    *) echo "unsupported platform: $platform" >&2; exit 1 ;;
    esac
else
    case "$(uname -s)" in
    Darwin)
        asset=duckdb-shared-libs-osx-universal.tar.gz
        library=libduckdb.dylib
        ;;
    Linux)
        case "$(uname -m)" in
        x86_64 | amd64) asset=duckdb-shared-libs-linux-amd64.tar.gz ;;
        aarch64 | arm64) asset=duckdb-shared-libs-linux-arm64.tar.gz ;;
        *) echo "unsupported Linux architecture: $(uname -m)" >&2; exit 1 ;;
        esac
        library=libduckdb.so
        ;;
    *) echo "unsupported platform: $(uname -s)" >&2; exit 1 ;;
    esac
fi
# Every file the install must hold, checked both for the cache and after extraction. The release
# archives carry no licence, and anything that ships the library must ship it.
has_files() {
    [ -f "$1/duckdb.h" ] && [ -f "$1/$library" ] && [ -f "$1/LICENSE" ] &&
        { [ -z "$import_library" ] || [ -f "$1/$import_library" ]; }
}

identity="$version $asset"
if [ -f "$destination/.duckdb-x12" ] &&
    [ "$(cat "$destination/.duckdb-x12")" = "$identity" ] &&
    has_files "$destination"; then
    echo "DuckDB v$version ($asset) already present in $destination"
    exit 0
fi

if [ -e "$destination" ] &&
    { [ ! -d "$destination" ] || [ -L "$destination" ] ||
      { [ ! -f "$destination/duckdb.h" ] && [ ! -f "$destination/.duckdb-x12" ]; }; }; then
    echo "refusing to replace an unrecognized DuckDB directory: $destination" >&2
    exit 1
fi

command -v curl >/dev/null 2>&1 || { echo "curl is required to download DuckDB" >&2; exit 1; }
command -v tar >/dev/null 2>&1 || { echo "tar is required to extract DuckDB" >&2; exit 1; }

parent=$(dirname "$destination")
mkdir -p "$parent"
# Stage beside the destination so publishing uses same-filesystem renames.
staging=$(mktemp -d "$parent/.libduckdb.XXXXXX")
cleanup() {
    if [ -d "$staging/previous" ] && [ ! -e "$destination" ]; then
        mv "$staging/previous" "$destination"
    fi
    rm -rf "$staging"
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM
mkdir "$staging/install"
url="https://github.com/duckdb/duckdb/releases/download/v${version}/${asset}"
echo "Downloading DuckDB v${version} (${asset})"
curl --fail --location --retry 3 --output "$staging/archive.tar.gz" "$url"
tar -xzf "$staging/archive.tar.gz" -C "$staging/install"
curl --fail --location --retry 3 --output "$staging/install/LICENSE" \
    "https://raw.githubusercontent.com/duckdb/duckdb/v${version}/LICENSE"

if ! has_files "$staging/install"; then
    echo "DuckDB archive did not contain the required headers and libraries" >&2
    exit 1
fi
printf '%s\n' "$identity" > "$staging/install/.duckdb-x12"
if [ -e "$destination" ]; then mv "$destination" "$staging/previous"; fi
mv "$staging/install" "$destination"
echo "Installed DuckDB v${version} in $destination"

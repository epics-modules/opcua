#!/bin/bash
#
# This script installs the open62541 library for OPC UA support in EPICS.
# It downloads the specified version of open62541, builds it, and configures the EPICS environment.
# It requires curl, cmake and openssl-dev to be installed on the system.
# If the libxml2 development files are found, structure support is enabled.
#
# Usage: ./install_open62541.sh [version]
# If no version is specified, a default version is defined in the script.

set -euo pipefail

# Default version of open62541 to use
DEFAULT_VERSION="1.5.10"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BUILD_DIR="$SCRIPT_DIR/temp_build"
STAGE_DIR="$BUILD_DIR/install"
LIB_DIR="$SCRIPT_DIR/lib-open62541"
CONFIG_SITE_LOCAL="$(cd "$SCRIPT_DIR/../../configure" && pwd)/CONFIG_SITE.local"
OPEN62541_VERSION=${1:-$DEFAULT_VERSION}

die() {
    echo "Error: $*" >&2
    exit 1
}

# Check if cmake and curl are available
if ! command -v cmake &> /dev/null || ! command -v curl &> /dev/null; then
    die "cmake and/or curl is not installed. Please install them and try again."
fi

# Structure support needs libxml2 (headers and library)
if { command -v pkg-config &> /dev/null && pkg-config --exists libxml-2.0 2> /dev/null; } \
    || [ -e /usr/include/libxml2/libxml/parser.h ]; then
    USE_XMLPARSER=YES
else
    USE_XMLPARSER=NO
    echo "Warning: libxml2 development files not found."
    echo "         Building without structure support (OPEN62541_USE_XMLPARSER = NO)."
fi

rm -rf "$BUILD_DIR"
mkdir -p "$BUILD_DIR"
trap 'rm -rf "$BUILD_DIR"' EXIT

# Download and extract open62541
echo "Downloading open62541 version $OPEN62541_VERSION..."
curl -fsSL "https://github.com/open62541/open62541/archive/refs/tags/v$OPEN62541_VERSION.tar.gz" \
    | tar -xz -C "$BUILD_DIR" --strip-components=1 \
    || die "Failed to download and unpack open62541 v$OPEN62541_VERSION (does that version exist?)."

echo "Building open62541..."
cmake \
    -S "$BUILD_DIR" \
    -B "$BUILD_DIR/build" \
    -DBUILD_SHARED_LIBS=OFF \
    -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    -DCMAKE_INSTALL_PREFIX="$STAGE_DIR" \
    -DCMAKE_INSTALL_LIBDIR=lib \
    -DCMAKE_INTERPROCEDURAL_OPTIMIZATION=OFF \
    -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
    -DOPEN62541_VERSION="v$OPEN62541_VERSION" \
    -DUA_ENABLE_ENCRYPTION=OPENSSL \
    || die "cmake configuration failed."
cmake --build "$BUILD_DIR/build" --parallel || die "build failed."
cmake --install "$BUILD_DIR/build" || die "install failed."

# Only replace an existing installation after a successful build
rm -rf "$LIB_DIR"
mv "$STAGE_DIR" "$LIB_DIR"

if [ -e "$CONFIG_SITE_LOCAL" ]; then
    # Never overwrite an earlier backup (it may be the user's original file)
    BACKUP="$CONFIG_SITE_LOCAL.bak"
    n=1
    while [ -e "$BACKUP" ]; do
        n=$((n + 1))
        BACKUP="$CONFIG_SITE_LOCAL.bak$n"
    done
    cp "$CONFIG_SITE_LOCAL" "$BACKUP"
    echo "Existing $CONFIG_SITE_LOCAL saved as $(basename "$BACKUP")"
fi
echo "Writing configuration to $CONFIG_SITE_LOCAL..."
cat <<EOL > "$CONFIG_SITE_LOCAL"
OPEN62541 = \$(TOP)/devOpcuaSup/open62541/lib-open62541
OPEN62541_DEPLOY_MODE = EMBED
OPEN62541_LIB_DIR = \$(OPEN62541)/lib
OPEN62541_USE_CRYPTO = YES
OPEN62541_USE_XMLPARSER = $USE_XMLPARSER
EOL

# MSYS2/MinGW: the EPICS build needs the location of the MSYS2 environment
if [ -n "${MSYSTEM_PREFIX:-}" ] && command -v cygpath &> /dev/null; then
    echo "MSYSTEM_PREFIX = $(cygpath -m "$MSYSTEM_PREFIX")" >> "$CONFIG_SITE_LOCAL"
fi

echo "open62541 version $OPEN62541_VERSION installed successfully. You should now be able to build the OPC UA support in EPICS."

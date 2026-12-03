#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
THIRD_PARTY="${SCRIPT_DIR}/third_party"

CAPNP_COMMIT="c5f033db867be7849654b1171c625dc84937377a"
QUICKJS_TAG="v0.18.0"
ADA_TAG="v4.0.0"

mkdir -p "${THIRD_PARTY}"

if [ ! -d "${THIRD_PARTY}/capnp-cpp/src" ]; then
  echo "Fetching capnp-cpp (${CAPNP_COMMIT})..."
  mkdir -p "${THIRD_PARTY}/capnp-cpp"
  curl -fsSL "https://github.com/capnproto/capnproto/tarball/${CAPNP_COMMIT}" \
    | tar -xz --strip-components=2 -C "${THIRD_PARTY}/capnp-cpp" '*/c++'
  if [ -f "${SCRIPT_DIR}/patches/capnp-cpp-esp32.patch" ]; then
    echo "Applying ESP32 portability patch to capnp-cpp..."
    patch -p1 -d "${THIRD_PARTY}/capnp-cpp" < "${SCRIPT_DIR}/patches/capnp-cpp-esp32.patch"
  fi
fi

if [ ! -d "${THIRD_PARTY}/quickjs-ng" ] || [ ! -f "${THIRD_PARTY}/quickjs-ng/quickjs.c" ]; then
  echo "Fetching quickjs-ng (${QUICKJS_TAG})..."
  mkdir -p "${THIRD_PARTY}/quickjs-ng"
  curl -fsSL "https://github.com/quickjs-ng/quickjs/archive/refs/tags/${QUICKJS_TAG}.tar.gz" \
    | tar -xz --strip-components=1 -C "${THIRD_PARTY}/quickjs-ng"
fi

if [ ! -d "${THIRD_PARTY}/ada-url" ] || [ ! -f "${THIRD_PARTY}/ada-url/ada.cpp" ]; then
  echo "Fetching ada-url (${ADA_TAG} singleheader)..."
  mkdir -p "${THIRD_PARTY}/ada-url"
  ADA_ZIP="${THIRD_PARTY}/ada-singleheader.zip"
  curl -fsSL "https://github.com/ada-url/ada/releases/download/${ADA_TAG}/singleheader.zip" \
    -o "${ADA_ZIP}"
  unzip -oq "${ADA_ZIP}" -d "${THIRD_PARTY}/ada-url"
  rm -f "${ADA_ZIP}"
fi

# Build host capnp/capnpc-c++ if missing and generate workerd .capnp C++ headers.
CAPNP_HOST_BUILD="${SCRIPT_DIR}/capnp_host_build"
CAPNP_BIN="${CAPNP_HOST_BUILD}/src/capnp/capnp"
CAPNPC_CXX="${CAPNP_HOST_BUILD}/src/capnp/capnpc-c++"
if [ ! -x "${CAPNP_BIN}" ] || [ ! -x "${CAPNPC_CXX}" ]; then
  echo "Building host capnp compiler..."
  cmake -S "${THIRD_PARTY}/capnp-cpp" -B "${CAPNP_HOST_BUILD}" -G Ninja \
    -DBUILD_TESTING=OFF -DCAPNP_LITE=OFF -DWITH_OPENSSL=OFF -DWITH_ZLIB=OFF
  ninja -C "${CAPNP_HOST_BUILD}" capnp_tool capnpc_cpp
fi

REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
GEN_DIR="${SCRIPT_DIR}/generated"
mkdir -p "${GEN_DIR}"
echo "Generating Cap'n Proto C++ schemas into ${GEN_DIR}..."
"${CAPNP_BIN}" compile \
  "-o${CAPNPC_CXX}:${GEN_DIR}" \
  "-I${THIRD_PARTY}/capnp-cpp/src" \
  "-I${REPO_ROOT}/src" \
  "--src-prefix=${REPO_ROOT}/src" \
  "${REPO_ROOT}/src/workerd/io/compatibility-date.capnp" \
  "${REPO_ROOT}/src/workerd/io/outcome.capnp"
"${CAPNP_BIN}" compile \
  "-o${CAPNPC_CXX}:${GEN_DIR}" \
  "-I${THIRD_PARTY}/capnp-cpp/src" \
  "--src-prefix=${THIRD_PARTY}/capnp-cpp/src" \
  "${THIRD_PARTY}/capnp-cpp/src/capnp/compat/byte-stream.capnp" \
  "${THIRD_PARTY}/capnp-cpp/src/capnp/compat/http-over-capnp.capnp"

# Generate QuickJS-NG bytecode bundle from real upstream src/per_isolate/ webstreams TypeScript.
"${SCRIPT_DIR}/tools/gen-per-isolate-bootstrap.sh"

echo "Dependencies and generated schemas ready."

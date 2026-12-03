#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ESP32_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
REPO_ROOT="$(cd "${ESP32_DIR}/.." && pwd)"
QJS_DIR="${ESP32_DIR}/third_party/quickjs-ng"
GEN_DIR="${ESP32_DIR}/generated/per_isolate"
TOOL_BIN="${ESP32_DIR}/host_build/qjs_bc_compile"

mkdir -p "${GEN_DIR}" "$(dirname "${TOOL_BIN}")"

# Build host QuickJS bytecode compiler if missing or older than source.
if [ ! -x "${TOOL_BIN}" ] || [ "${SCRIPT_DIR}/qjs_bc_compile.c" -nt "${TOOL_BIN}" ]; then
  echo "Building host qjs_bc_compile..."
  cc -O2 -std=c11 \
    -D_GNU_SOURCE -DQUICKJS_NG_BUILD -DCONFIG_VERSION='"0.18.0"' \
    -funsigned-char -Wno-sign-compare -Wno-unused-parameter \
    -I"${QJS_DIR}" \
    "${SCRIPT_DIR}/qjs_bc_compile.c" \
    "${QJS_DIR}/quickjs.c" \
    "${QJS_DIR}/dtoa.c" \
    "${QJS_DIR}/libregexp.c" \
    "${QJS_DIR}/libunicode.c" \
    -lm -lpthread \
    -o "${TOOL_BIN}"
fi

TMP_DIR="$(mktemp -d)"
trap 'rm -rf "${TMP_DIR}"' EXIT

MODULES=(
  "primordials:primordials.ts"
  "serialization:serialization.ts"
  "webstreams/common:webstreams/common.ts"
  "webstreams/ring-buffer:webstreams/ring-buffer.ts"
  "webstreams/view-extent:webstreams/view-extent.ts"
  "webstreams/queue:webstreams/queue.ts"
  "webstreams/native:webstreams/native.ts"
  "webstreams/strategies:webstreams/strategies.ts"
  "webstreams/writable:webstreams/writable.ts"
  "webstreams/readable:webstreams/readable.ts"
  "webstreams/transform:webstreams/transform.ts"
  "webstreams/identity:webstreams/identity.ts"
  "webstreams/encoding:webstreams/encoding.ts"
  "webstreams/cpp_exports:webstreams/cpp_exports.ts"
)

echo "Stripping TypeScript types from upstream src/per_isolate/..."
node - "${REPO_ROOT}/src/per_isolate" "${TMP_DIR}" "${MODULES[@]}" <<'EOF'
const fs = require('node:fs');
const path = require('node:path');
const { stripTypeScriptTypes } = require('node:module');

const [srcRoot, tmpDir, ...pairs] = process.argv.slice(2);
for (const pair of pairs) {
  const [name, rel] = pair.split(':');
  const src = fs.readFileSync(path.join(srcRoot, rel), 'utf8');
  const js = stripTypeScriptTypes(src, { mode: 'strip' });
  const outPath = path.join(tmpDir, name.replace(/\//g, '_') + '.js');
  fs.writeFileSync(outPath, js, 'utf8');
}
EOF

ARGS=()
for pair in "${MODULES[@]}"; do
  name="${pair%%:*}"
  js_file="${TMP_DIR}/${name//\//_}.js"
  ARGS+=("${name}" "${js_file}")
done

echo "Compiling QuickJS-NG bytecode bundle into ${GEN_DIR}..."
"${TOOL_BIN}" \
  "${GEN_DIR}/webstreams-bundle.h" \
  "${GEN_DIR}/webstreams-bundle.c++" \
  "${ARGS[@]}"

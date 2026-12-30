#!/usr/bin/env bash
# Downloads and builds the static libraries src/build_payload.sh links, into
# ~/dave-ps5-test/prefix. Run once before the first payload build.
# Versions are listed in DEPENDENCIES.md; keep both in sync. Finished libraries are
# reused, so after changing a version delete its .a files from prefix/lib.
set -euo pipefail
export PS5_PAYLOAD_SDK="${PS5_PAYLOAD_SDK:-$HOME/ps5-payload-sdk}"
export LLVM_CONFIG="${LLVM_CONFIG:-$HOME/bin/llvm-config}"
export PATH="$PS5_PAYLOAD_SDK/bin:$PATH"

ROOT="$HOME/dave-ps5-test"
PFX="$ROOT/prefix"
mkdir -p "$ROOT" "$PFX"
cd "$ROOT"

# fetch <dir> <url> <commit>: check out exactly that commit.
fetch() {
  [ -d "$1/.git" ] || git init -q "$1"
  [ "$(git -C "$1" rev-parse -q --verify HEAD || true)" = "$3" ] && return 0
  git -C "$1" fetch -q --depth 1 "$2" "$3"
  git -C "$1" checkout -q -f --detach "$3"
}

fetch libdave   https://github.com/discord/libdave.git   b5463c443df74db75a713c775b09a847621e6d62 # v1.3.0/cpp
fetch mlspp     https://github.com/cisco/mlspp.git       1cc50a124a3bc4e143a787ec934280dc70c1034d # the version libdave asks for
fetch boringssl https://github.com/google/boringssl.git  e9c7cc6aa4d3b755410958b2b9432b3e1e770956
fetch json      https://github.com/nlohmann/json.git     322063822f66533bb81ef8e938fd07e5f6394917
fetch opus      https://github.com/xiph/opus.git         ddbe48383984d56acd9e1ab6a090c54ca6b735a6 # v1.5.2
fetch dr_libs   https://github.com/mackron/dr_libs.git   dfbebc36e7a17a0f9511798c1bd77d96f0e74413
fetch stb       https://github.com/nothings/stb.git       21866938dc8288aec83f31bb02e655a0d3847cd7
fetch vo-aacenc https://github.com/mstorsjo/vo-aacenc.git a277487e051e92e99a532294eed3c673f4d879f2

sed -i 's/if (getentropy(out, todo) != 0) {/arc4random_buf(out, todo); if (0) {/' boringssl/crypto/rand/getentropy.cc
sed -i '/add_subdirectory(mls_ds)/d; /add_subdirectory(mls_vectors)/d' mlspp/lib/CMakeLists.txt || true

echo "=== 1. nlohmann_json ==="
prospero-cmake -S json -B build-json -DCMAKE_INSTALL_PREFIX="$PFX" -DJSON_BuildTests=OFF
cmake --build build-json --target install

echo "=== 2. BoringSSL (libcrypto + libssl) ==="
if [ ! -f "$PFX/lib/libcrypto.a" ] || [ ! -f "$PFX/lib/libssl.a" ]; then
  prospero-cmake -S boringssl -B build-bssl \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX="$PFX" \
    -DCMAKE_AR:FILEPATH=/usr/bin/ar \
    -DCMAKE_RANLIB:FILEPATH=/usr/bin/ranlib \
    -DBUILD_TESTING=OFF \
    -DOPENSSL_NO_ASM=ON \
    -DCMAKE_C_FLAGS="-DOPENSSL_NO_ASM -Wno-error" \
    -DCMAKE_CXX_FLAGS="-DOPENSSL_NO_ASM -Wno-error"
  cmake --build build-bssl --target crypto ssl -j"$(nproc)"
  mkdir -p "$PFX/lib" "$PFX/include"
  cp -a boringssl/include/openssl "$PFX/include/"
  find build-bssl -name "libcrypto.a" -o -name "libssl.a" | xargs -I{} cp {} "$PFX/lib/"
fi

echo "=== 3. mlspp ==="
if [ ! -f "$PFX/lib/libmlspp.a" ] || ! grep -q "namespace mlspp" "$PFX/include/mlspp/namespace.h" 2>/dev/null; then
  rm -rf build-mlspp
  prospero-cmake -S mlspp -B build-mlspp \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX="$PFX" \
    -DCMAKE_PREFIX_PATH="$PFX" \
    -DCMAKE_FIND_ROOT_PATH_MODE_PACKAGE=BOTH \
    -DCMAKE_FIND_ROOT_PATH_MODE_INCLUDE=BOTH \
    -DCMAKE_FIND_ROOT_PATH_MODE_LIBRARY=BOTH \
    -Dnlohmann_json_DIR="$PFX/share/cmake/nlohmann_json" \
    -DCMAKE_AR:FILEPATH=/usr/bin/ar \
    -DCMAKE_RANLIB:FILEPATH=/usr/bin/ranlib \
    -DOPENSSL_ROOT_DIR="$PFX" \
    -DOPENSSL_INCLUDE_DIR="$PFX/include" \
    -DBORINGSSL_INCLUDE_DIR="$PFX/include" \
    -DOPENSSL_CRYPTO_LIBRARY="$PFX/lib/libcrypto.a" \
    -DOPENSSL_SSL_LIBRARY="$PFX/lib/libssl.a" \
    -DMLS_CXX_NAMESPACE=mlspp \
    -DREQUIRE_BORINGSSL=ON \
    -DTESTING=OFF \
    -DCMAKE_CXX_FLAGS="-Wno-error"
  cmake --build build-mlspp -j"$(nproc)"
  cmake --install build-mlspp
fi

echo "=== 4. libdave ==="
rm -rf build-dave
prospero-cmake -S libdave/cpp -B build-dave \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX="$PFX" \
  -DCMAKE_PREFIX_PATH="$PFX" \
  -DCMAKE_FIND_ROOT_PATH_MODE_PACKAGE=BOTH \
  -DCMAKE_FIND_ROOT_PATH_MODE_INCLUDE=BOTH \
  -DCMAKE_FIND_ROOT_PATH_MODE_LIBRARY=BOTH \
  -Dnlohmann_json_DIR="$PFX/share/cmake/nlohmann_json" \
  -DMLSPP_DIR="$PFX/share/MLSPP" \
  -DCMAKE_AR:FILEPATH=/usr/bin/ar \
  -DCMAKE_RANLIB:FILEPATH=/usr/bin/ranlib \
  -DOPENSSL_ROOT_DIR="$PFX" \
  -DOPENSSL_INCLUDE_DIR="$PFX/include" \
  -DBORINGSSL_INCLUDE_DIR="$PFX/include" \
  -DOPENSSL_CRYPTO_LIBRARY="$PFX/lib/libcrypto.a" \
  -DOPENSSL_SSL_LIBRARY="$PFX/lib/libssl.a" \
  -DREQUIRE_BORINGSSL=ON \
  -DTESTING=OFF \
  -DCMAKE_CXX_FLAGS="-Wno-error"
cmake --build build-dave -j"$(nproc)"
cmake --install build-dave

echo "=== 5. libopus ==="
if [ ! -f "$PFX/lib/libopus.a" ]; then
  rm -rf build-opus
  prospero-cmake -S opus -B build-opus \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX="$PFX" \
    -DCMAKE_AR:FILEPATH=/usr/bin/ar \
    -DCMAKE_RANLIB:FILEPATH=/usr/bin/ranlib \
    -DOPUS_BUILD_TESTING=OFF -DOPUS_BUILD_PROGRAMS=OFF -DBUILD_SHARED_LIBS=OFF
  cmake --build build-opus -j"$(nproc)"
  cmake --install build-opus
fi

echo "=== 6. dr_libs and stb_vorbis (sources only) ==="
mkdir -p "$PFX/include"
cp dr_libs/dr_flac.h dr_libs/dr_mp3.h dr_libs/dr_wav.h stb/stb_vorbis.c "$PFX/include/"

echo "=== 7. vo-aacenc ==="
if [ ! -f "$PFX/lib/libvo-aacenc.a" ]; then
  rm -rf build-vo-aacenc
  mkdir -p build-vo-aacenc "$PFX/include/vo-aacenc"
  for f in vo-aacenc/aacenc/src/*.c vo-aacenc/aacenc/basic_op/*.c vo-aacenc/common/cmnMemory.c; do
    prospero-clang -O2 -w -Ivo-aacenc/aacenc/inc -Ivo-aacenc/aacenc/basic_op -Ivo-aacenc/common/include \
      -c "$f" -o "build-vo-aacenc/$(basename "$f" .c).o"
  done
  prospero-ar rcs "$PFX/lib/libvo-aacenc.a" build-vo-aacenc/*.o
  cp vo-aacenc/common/include/{cmnMemory,voAAC,voAudio,voIndex,voMem,voType}.h "$PFX/include/vo-aacenc/"
fi

echo "=== SUCCESS ==="
ls -lh "$PFX/lib/"*.a

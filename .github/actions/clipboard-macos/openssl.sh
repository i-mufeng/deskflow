#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail

# A universal app needs both static slices, built against the same minimum OS.
export MACOSX_DEPLOYMENT_TARGET=14.0
version=3.5.10
sha256=809c73022dfbda5dc7c6c6908cb838d59cbbace61c02f4e6b5cbf0b3c456ca03
out="$RUNNER_TEMP/deskflow-ssl"
mkdir -p "$out/lib" "$out/include"
cd "$(mktemp -d)"
curl -fL --retry 3 -o openssl.tar.gz \
  "https://github.com/openssl/openssl/releases/download/openssl-$version/openssl-$version.tar.gz"
echo "$sha256  openssl.tar.gz" | shasum -a 256 -c -

IFS=';' read -ra architectures <<< "$MAC_ARCHS"
for arch in "${architectures[@]}"; do
  mkdir "$arch"
  tar -xzf openssl.tar.gz -C "$arch" --strip-components=1
  (
    cd "$arch"
    ./Configure "darwin64-$arch-cc" no-shared no-tests
    make -j4 build_libs > build.log || { tail -n 40 build.log; exit 1; }
  )
done
cp -R "${architectures[0]}/include/openssl" "$out/include/"
for library in libcrypto.a libssl.a; do
  lipo -create */"$library" -output "$out/lib/$library"
  lipo "$out/lib/$library" -verify_arch "${architectures[@]}"
done

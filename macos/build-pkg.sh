#!/bin/sh
# Builds macos/build/Tagbridge.pkg and macos/build/tagbridge-macos (the
# universal agent binary the updater downloads). Needs Xcode command line tools.
# Usage: sh build-pkg.sh 1.2.3
set -e
VERSION="${1:-0.0.0-dev}"
cd "$(dirname "$0")"
rm -rf build && mkdir -p build/root/Library/Application\ Support/Tagbridge build/scripts
sed "s/^let tbVersion = .*/let tbVersion = \"$VERSION\"/" tagbridge.swift > build/tagbridge.swift
swiftc -O -target arm64-apple-macos12 -o build/tb-arm64 build/tagbridge.swift
swiftc -O -target x86_64-apple-macos12 -o build/tb-x86_64 build/tagbridge.swift
lipo -create -output build/tagbridge-macos build/tb-arm64 build/tb-x86_64
codesign --force --sign - build/tagbridge-macos
cp build/tagbridge-macos "build/root/Library/Application Support/Tagbridge/tagbridge"
cp uninstall.sh "build/root/Library/Application Support/Tagbridge/uninstall.sh"
cp postinstall build/scripts/postinstall
chmod 755 build/scripts/postinstall "build/root/Library/Application Support/Tagbridge/"*
pkgbuild --root build/root --scripts build/scripts --identifier app.tagbridge --version "$VERSION" \
  --install-location / build/Tagbridge.pkg
echo "Built macos/build/Tagbridge.pkg ($VERSION)"

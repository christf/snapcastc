#!/bin/sh -e
# Build the debian package; run inside the build container with cwd = source root
: "${VER_SUFFIX:?VER_SUFFIX must be set}"
git config --global --add safe.directory "$(pwd)"
ver=$(dpkg-parsechangelog -S Version)
sed -i "1s/($ver)/($ver$VER_SUFFIX)/" debian/changelog
mkdir -p build
cd build
cmake -DCMAKE_BUILD_TYPE=Release ..
make -j"$(nproc)"
../scripts/make_debian_package
mv /*.deb ../build/

FROM debian:13.8-slim

# Build-Depends are derived from debian/control so the build image and the
# debian package never disagree about dependencies
COPY debian/control /tmp/control
RUN apt-get update && \
    BUILD_DEPS="$(perl -ne 'next if /^#/; $p=(s/^Build-Depends:\s*/ / or (/^ / and $p)); s/,|\n|\([^\)]+\)//mg; print if $p' < /tmp/control)" && \
    apt-get install -y $BUILD_DEPS devscripts clang-format

CMD ['make']

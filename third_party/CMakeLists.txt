# Builds the pinned third-party libraries as static archives into .deps/prefix.
#
#   cmake -S third_party -B .deps/build -G Ninja && cmake --build .deps/build
#
# To update one, change its version and SHA-256 here. Take the hash from the
# upstream release page where one is published.
cmake_minimum_required(VERSION 3.28)
project(twb_deps C CXX)
include(ExternalProject)
include(ProcessorCount)

ProcessorCount(NPROC)
set(TWB_DEPS_JOBS ${NPROC} CACHE STRING "Parallel jobs within one dependency")
set(PREFIX "${CMAKE_SOURCE_DIR}/../.deps/prefix" CACHE PATH "Install prefix")
get_filename_component(PREFIX "${PREFIX}" ABSOLUTE)

# For another processor: a toolchain file, and where the native build of these
# libraries is, whose programs ICU needs. For example:
#   -DCMAKE_TOOLCHAIN_FILE=FILE -DPREFIX=DIR -DTWB_NATIVE_BUILD=$PWD/.deps/build
if(CMAKE_CROSSCOMPILING)
  set(TWB_NATIVE_BUILD "" CACHE PATH "Build directory for this computer")
  set(TOOLCHAIN_ARGS "-DCMAKE_TOOLCHAIN_FILE=${CMAKE_TOOLCHAIN_FILE}")
  set(HOST_ARGS "--host=${CMAKE_SYSTEM_PROCESSOR}-linux-gnu")
  set(ICU_ARGS "--with-cross-build=${TWB_NATIVE_BUILD}/icu-prefix/src/icu-build")
  set(OPENSSL_TARGET "linux-${CMAKE_SYSTEM_PROCESSOR}")
  # For configure scripts and OpenSSL, which know nothing of toolchain files.
  set(WITH_TOOLS ${CMAKE_COMMAND} -E env "CC=${CMAKE_C_COMPILER}" "CXX=${CMAKE_CXX_COMPILER}"
    "AR=${CMAKE_AR}" "RANLIB=${CMAKE_RANLIB}")
endif()

set(HARDEN "-O2 -g1 -fPIC -fstack-protector-strong -D_FORTIFY_SOURCE=2")
set(COMMON_ARGS
  ${TOOLCHAIN_ARGS}
  -DCMAKE_INSTALL_PREFIX=${PREFIX}
  -DCMAKE_PREFIX_PATH=${PREFIX}
  -DCMAKE_INSTALL_LIBDIR=lib
  -DCMAKE_BUILD_TYPE=Release
  "-DCMAKE_C_FLAGS=${HARDEN}"
  -DCMAKE_POSITION_INDEPENDENT_CODE=ON
  -DBUILD_SHARED_LIBS=OFF
  -DBUILD_TESTING=OFF)

function(dep name)
  cmake_parse_arguments(D "" "URL;SHA256;SUBDIR" "ARGS;DEPENDS" ${ARGN})
  ExternalProject_Add(${name}
    URL ${D_URL}
    URL_HASH SHA256=${D_SHA256}
    DOWNLOAD_DIR ${CMAKE_SOURCE_DIR}/../.deps/download
    DOWNLOAD_EXTRACT_TIMESTAMP ON
    SOURCE_SUBDIR "${D_SUBDIR}"
    CMAKE_ARGS ${COMMON_ARGS} ${D_ARGS}
    BUILD_COMMAND ${CMAKE_COMMAND} --build . -j ${TWB_DEPS_JOBS}
    DEPENDS ${D_DEPENDS}
    LOG_CONFIGURE ON LOG_BUILD ON LOG_INSTALL ON LOG_OUTPUT_ON_FAILURE ON)
endfunction()

dep(zlib
  URL https://github.com/madler/zlib/releases/download/v1.3.2/zlib-1.3.2.tar.xz
  SHA256 d7a0654783a4da529d1bb793b7ad9c3318020af77667bcae35f95d0e42a792f3
  ARGS -DZLIB_BUILD_SHARED=OFF -DZLIB_BUILD_TESTING=OFF)

# Upstream publishes no checksum for this archive.
dep(brotli
  URL https://github.com/google/brotli/archive/refs/tags/v1.2.0.tar.gz
  SHA256 816c96e8e8f193b40151dad7e8ff37b1221d019dbcb9c35cd3fadbfe6477dfec
  ARGS -DBROTLI_DISABLE_TESTS=ON -DBROTLI_BUILD_TOOLS=OFF)

dep(zstd
  URL https://github.com/facebook/zstd/releases/download/v1.5.7/zstd-1.5.7.tar.gz
  SHA256 eb33e51f49a15e023950cd7825ca74a4a2b43db8354825ac24fc1b7ee09e6fa3
  SUBDIR build/cmake
  ARGS -DZSTD_BUILD_PROGRAMS=OFF -DZSTD_BUILD_SHARED=OFF -DZSTD_BUILD_TESTS=OFF)

# 3.5 is the long-term support branch, and the first with a QUIC TLS API.
ExternalProject_Add(openssl
  URL https://github.com/openssl/openssl/releases/download/openssl-3.5.10/openssl-3.5.10.tar.gz
  URL_HASH SHA256=809c73022dfbda5dc7c6c6908cb838d59cbbace61c02f4e6b5cbf0b3c456ca03
  DOWNLOAD_DIR ${CMAKE_SOURCE_DIR}/../.deps/download
  DOWNLOAD_EXTRACT_TIMESTAMP ON
  CONFIGURE_COMMAND ${WITH_TOOLS} <SOURCE_DIR>/Configure ${OPENSSL_TARGET} --prefix=${PREFIX} --libdir=lib
    --openssldir=/etc/ssl no-shared no-apps no-docs no-tests no-engine
    no-legacy no-ssl3 no-tls1 no-tls1_1 no-dtls no-comp no-module
  BUILD_COMMAND make -j${TWB_DEPS_JOBS} build_libs
  INSTALL_COMMAND make install_dev
  LOG_CONFIGURE ON LOG_BUILD ON LOG_INSTALL ON LOG_OUTPUT_ON_FAILURE ON)

dep(nghttp2
  URL https://github.com/nghttp2/nghttp2/releases/download/v1.72.0/nghttp2-1.72.0.tar.xz
  SHA256 19c0d906518f5bdd83d15a682380c5feada51af719ba80060d0d8b770ee7ef6e
  ARGS -DENABLE_LIB_ONLY=ON -DBUILD_STATIC_LIBS=ON -DENABLE_DOC=OFF)

dep(nghttp3
  URL https://github.com/ngtcp2/nghttp3/releases/download/v1.20.0/nghttp3-1.20.0.tar.xz
  SHA256 f1a1e398cf4351e9f9949165cb8e5051888762e1c69dc0b0d47deb348d1d7864
  ARGS -DENABLE_LIB_ONLY=ON -DENABLE_SHARED_LIB=OFF -DENABLE_STATIC_LIB=ON)

dep(ngtcp2
  URL https://github.com/ngtcp2/ngtcp2/releases/download/v1.27.0/ngtcp2-1.27.0.tar.xz
  SHA256 47a45831928b84f6829834326820b25ecc5728a4971dd1b0cbd7dd4aed99c4d7
  DEPENDS openssl nghttp3
  ARGS -DENABLE_LIB_ONLY=ON -DENABLE_SHARED_LIB=OFF -DENABLE_STATIC_LIB=ON
    -DENABLE_OPENSSL=ON -DOPENSSL_ROOT_DIR=${PREFIX} -DOPENSSL_USE_STATIC_LIBS=ON)

dep(curl
  URL https://github.com/curl/curl/releases/download/curl-8_24_0/curl-8.24.0.tar.xz
  SHA256 fc2186817a3966cc99567da5d7284bcd5ed0538d654a634f666ebeeeebe4b174
  DEPENDS zlib brotli zstd openssl nghttp2 nghttp3 ngtcp2
  ARGS -DBUILD_CURL_EXE=OFF -DBUILD_STATIC_LIBS=ON -DBUILD_LIBCURL_DOCS=OFF
    -DBUILD_MISC_DOCS=OFF -DENABLE_CURL_MANUAL=OFF -DHTTP_ONLY=ON
    -DCURL_DISABLE_WEBSOCKETS=OFF
    -DCURL_USE_OPENSSL=ON -DOPENSSL_ROOT_DIR=${PREFIX} -DOPENSSL_USE_STATIC_LIBS=ON
    -DUSE_NGHTTP2=ON -DUSE_NGTCP2=ON
    -DCURL_ZLIB=ON -DCURL_BROTLI=ON -DCURL_ZSTD=ON
    -DCURL_USE_LIBPSL=OFF -DCURL_USE_LIBSSH2=OFF -DUSE_LIBIDN2=OFF
    -DCURL_DISABLE_NETRC=ON
    -DCURL_CA_BUNDLE=none -DCURL_CA_PATH=none)

ExternalProject_Add_Step(curl check_features
  COMMAND ${CMAKE_COMMAND} -DCURL_CONFIG=${PREFIX}/bin/curl-config
    -P ${CMAKE_SOURCE_DIR}/check_curl.cmake
  DEPENDEES install)

# Upstream signs this archive but publishes no checksum.
dep(freetype
  URL https://downloads.sourceforge.net/project/freetype/freetype2/2.15.0/freetype-2.15.0.tar.xz
  SHA256 93cd47eb719c325107f2d3cf087d06299e944c3b48a40b55537302304dea1dd5
  DEPENDS brotli
  ARGS -DFT_DISABLE_ZLIB=ON -DFT_DISABLE_BZIP2=ON -DFT_DISABLE_PNG=ON
    -DFT_DISABLE_HARFBUZZ=ON -DFT_DISABLE_BROTLI=OFF -DFT_REQUIRE_BROTLI=ON
    -DBROTLIDEC_INCLUDE_DIRS=${PREFIX}/include -DBROTLIDEC_LIBRARIES=${PREFIX}/lib/libbrotlidec.a)

dep(harfbuzz
  URL https://github.com/harfbuzz/harfbuzz/releases/download/15.2.0/harfbuzz-15.2.0.tar.xz
  SHA256 e2ec49090744383cdbe7df808c1cedaafba06a97be8dc4211fe546ba585f12cb
  ARGS -DHB_HAVE_FREETYPE=OFF -DHB_HAVE_GLIB=OFF -DHB_HAVE_ICU=OFF
    -DHB_BUILD_SUBSET=OFF -DHB_BUILD_UTILS=OFF)

# Window and input only. X11 and Wayland libraries are loaded at run time.
dep(sdl3
  URL https://github.com/libsdl-org/SDL/releases/download/release-3.4.22/SDL3-3.4.22.tar.gz
  SHA256 60311d7eb782ba4db8dcf29c01c25e04071973a464a31dd96016dcdbe3ec9427
  ARGS -DSDL_SHARED=OFF -DSDL_STATIC=ON -DSDL_TEST_LIBRARY=OFF -DSDL_TESTS=OFF
    -DSDL_AUDIO=OFF -DSDL_CAMERA=OFF -DSDL_JOYSTICK=OFF -DSDL_HAPTIC=OFF
    -DSDL_HIDAPI=OFF -DSDL_SENSOR=OFF -DSDL_GPU=OFF -DSDL_RENDER=OFF
    -DSDL_OPENGL=OFF -DSDL_OPENGLES=OFF -DSDL_KMSDRM=OFF -DSDL_IBUS=ON
    -DSDL_X11=ON -DSDL_WAYLAND=ON -DSDL_VULKAN=ON)

# Upstream publishes no checksum for this archive.
dep(png
  URL https://github.com/pnggroup/libpng/archive/refs/tags/v1.6.59.tar.gz
  SHA256 2540302a1844ad2b2b501977abecfa850f265f97b78f065a712ab4074a89f5b5
  DEPENDS zlib
  ARGS -DPNG_SHARED=OFF -DPNG_TESTS=OFF -DPNG_TOOLS=OFF -DZLIB_ROOT=${PREFIX})

dep(jpeg
  URL https://github.com/libjpeg-turbo/libjpeg-turbo/releases/download/3.2.2/libjpeg-turbo-3.2.2.tar.gz
  SHA256 6d47c2b56790451c118a7a5d6a905c7a0f0ca51ba7adeaf5321f576d95ed385a
  ARGS -DENABLE_SHARED=OFF -DWITH_TURBOJPEG=OFF)

dep(expat
  URL https://github.com/libexpat/libexpat/releases/download/R_2_11_0/expat-2.11.0.tar.xz
  SHA256 61e7614b602201c28a189dafee78f5bceaee192bbde46a930752ff09cf5542fa
  ARGS -DEXPAT_SHARED_LIBS=OFF -DEXPAT_BUILD_TOOLS=OFF -DEXPAT_BUILD_EXAMPLES=OFF
    -DEXPAT_BUILD_TESTS=OFF)

# Uses the system's configuration and cache.
ExternalProject_Add(fontconfig
  URL https://www.freedesktop.org/software/fontconfig/release/fontconfig-2.16.0.tar.xz
  URL_HASH SHA256=6a33dc555cc9ba8b10caf7695878ef134eeb36d0af366041f639b1da9b6ed220
  DOWNLOAD_DIR ${CMAKE_SOURCE_DIR}/../.deps/download
  DOWNLOAD_EXTRACT_TIMESTAMP ON
  DEPENDS freetype expat
  CONFIGURE_COMMAND ${WITH_TOOLS} <SOURCE_DIR>/configure ${HOST_ARGS} --prefix=${PREFIX} --libdir=${PREFIX}/lib
    --sysconfdir=/etc --localstatedir=/var --datarootdir=/usr/share
    --disable-shared --enable-static --disable-docs --disable-nls --disable-cache-build
    PKG_CONFIG_PATH=${PREFIX}/lib/pkgconfig "CFLAGS=${HARDEN}"
  BUILD_COMMAND make -C src -j${TWB_DEPS_JOBS}
  # Only the library: a full install would write to /etc.
  INSTALL_COMMAND make -C src install-libLTLIBRARIES
    COMMAND ${CMAKE_COMMAND} -E copy_directory <SOURCE_DIR>/fontconfig ${PREFIX}/include/fontconfig
  LOG_CONFIGURE ON LOG_BUILD ON LOG_INSTALL ON LOG_OUTPUT_ON_FAILURE ON)

# Line breaking, bidirectional text and internationalised domain names. The data
# is linked in, as the renderer cannot open files.
ExternalProject_Add(icu
  URL https://github.com/unicode-org/icu/releases/download/release-79.1/icu4c-79.1-sources.tgz
  URL_HASH SHA256=06fa63ecb521048f8082f12ad988f6b678d90cbd88aafce24cbc94902b191d99
  DOWNLOAD_DIR ${CMAKE_SOURCE_DIR}/../.deps/download
  DOWNLOAD_EXTRACT_TIMESTAMP ON
  CONFIGURE_COMMAND ${WITH_TOOLS} <SOURCE_DIR>/source/configure ${HOST_ARGS} ${ICU_ARGS}
    --prefix=${PREFIX} --libdir=${PREFIX}/lib
    --enable-static --disable-shared --with-data-packaging=static --disable-tests
    --disable-samples --disable-extras --disable-icuio --disable-dyload
    "CFLAGS=${HARDEN}" "CXXFLAGS=${HARDEN}"
  BUILD_COMMAND make -j${TWB_DEPS_JOBS}
  INSTALL_COMMAND make install
  LOG_CONFIGURE ON LOG_BUILD ON LOG_INSTALL ON LOG_OUTPUT_ON_FAILURE ON)

# Upstream signs this archive but publishes no checksum. The programs that come
# with it are not built.
ExternalProject_Add(giflib
  URL https://downloads.sourceforge.net/project/giflib/giflib-6.x/giflib-6.1.3.tar.gz
  URL_HASH SHA256=b65b66b99f0424b93525f987386f22fc5efb9da2bfc92ad4a532249aaffbab0e
  DOWNLOAD_DIR ${CMAKE_SOURCE_DIR}/../.deps/download
  DOWNLOAD_EXTRACT_TIMESTAMP ON
  BUILD_IN_SOURCE ON
  CONFIGURE_COMMAND ""
  BUILD_COMMAND ${WITH_TOOLS} make -e -j${TWB_DEPS_JOBS} "CFLAGS=${HARDEN} -std=gnu99" libgif.a
  INSTALL_COMMAND ${CMAKE_COMMAND} -E copy libgif.a ${PREFIX}/lib/libgif.a
    COMMAND ${CMAKE_COMMAND} -E copy gif_lib.h ${PREFIX}/include/gif_lib.h
  LOG_BUILD ON LOG_INSTALL ON LOG_OUTPUT_ON_FAILURE ON)

# Upstream signs this archive but publishes no checksum.
dep(webp
  URL https://storage.googleapis.com/downloads.webmproject.org/releases/webp/libwebp-1.6.0.tar.gz
  SHA256 e4ab7009bf0629fd11982d4c2aa83964cf244cffba7347ecd39019a9e38c4564
  ARGS -DWEBP_BUILD_ANIM_UTILS=OFF -DWEBP_BUILD_CWEBP=OFF -DWEBP_BUILD_DWEBP=OFF
    -DWEBP_BUILD_GIF2WEBP=OFF -DWEBP_BUILD_IMG2WEBP=OFF -DWEBP_BUILD_VWEBP=OFF
    -DWEBP_BUILD_WEBPINFO=OFF -DWEBP_BUILD_LIBWEBPMUX=ON -DWEBP_BUILD_WEBPMUX=OFF
    -DWEBP_BUILD_EXTRAS=OFF -DWEBP_USE_THREAD=OFF)

# Decodes AV1, for AVIF now and for video later. scripts/deps.sh installs Meson.
set(MESON_CROSS "")
if(CMAKE_CROSSCOMPILING)
  file(WRITE ${CMAKE_BINARY_DIR}/meson-cross.ini
    "[binaries]\nc = '${CMAKE_C_COMPILER}'\nar = '${CMAKE_AR}'\nstrip = '${CMAKE_STRIP}'\n"
    "[host_machine]\nsystem = 'linux'\ncpu_family = '${CMAKE_SYSTEM_PROCESSOR}'\n"
    "cpu = '${CMAKE_SYSTEM_PROCESSOR}'\nendian = 'little'\n")
  set(MESON_CROSS --cross-file ${CMAKE_BINARY_DIR}/meson-cross.ini)
endif()
set(MESON ${CMAKE_SOURCE_DIR}/../.deps/venv/bin/meson)
ExternalProject_Add(dav1d
  URL https://downloads.videolan.org/pub/videolan/dav1d/1.5.5/dav1d-1.5.5.tar.xz
  URL_HASH SHA256=ca96b1d0ba3f01f55de7231d775892b64994ba061aaeeaaa4f662a390b3abf9e
  DOWNLOAD_DIR ${CMAKE_SOURCE_DIR}/../.deps/download
  DOWNLOAD_EXTRACT_TIMESTAMP ON
  CONFIGURE_COMMAND ${MESON} setup --reconfigure ${MESON_CROSS} --prefix=${PREFIX} --libdir=lib
    --buildtype=release --default-library=static -Db_staticpic=true
    "-Dc_args=-g1 -fstack-protector-strong -D_FORTIFY_SOURCE=2"
    -Denable_tools=false -Denable_tests=false -Dlogging=false <BINARY_DIR> <SOURCE_DIR>
  BUILD_COMMAND ninja -C <BINARY_DIR> -j ${TWB_DEPS_JOBS}
  INSTALL_COMMAND ${MESON} install -C <BINARY_DIR> --no-rebuild
  LOG_CONFIGURE ON LOG_BUILD ON LOG_INSTALL ON LOG_OUTPUT_ON_FAILURE ON)

# Upstream publishes no checksum for this archive.
dep(avif
  URL https://github.com/AOMediaCodec/libavif/archive/refs/tags/v1.4.2.tar.gz
  SHA256 2b645287340ba5a631d268b551dc2d72bd73ac33335962dd36dcdb6d8366921d
  DEPENDS dav1d
  ARGS -DAVIF_CODEC_DAV1D=SYSTEM -DAVIF_LIBYUV=OFF -DAVIF_LIBSHARPYUV=OFF
    -DAVIF_ZLIBPNG=OFF -DAVIF_JPEG=OFF -DAVIF_LIBXML2=OFF)

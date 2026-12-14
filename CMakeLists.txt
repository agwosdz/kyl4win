cmake_minimum_required(VERSION 3.20)

if(CMAKE_VERSION VERSION_GREATER_EQUAL 4.0)
	set(CMAKE_POLICY_VERSION_MINIMUM 3.10 CACHE STRING "Minimum policy version for bundled dependencies")
endif()

if(NOT CMAKE_BUILD_TYPE)
	set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

project(kyl4conv_win LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(WIN32)
	add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

set(ZSTD_BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
set(ZSTD_BUILD_SHARED OFF CACHE BOOL "" FORCE)
set(ZSTD_BUILD_STATIC ON CACHE BOOL "" FORCE)
set(ZSTD_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(ZSTD_LEGACY_SUPPORT OFF CACHE BOOL "" FORCE)
set(ZSTD_MULTITHREAD_SUPPORT OFF CACHE BOOL "" FORCE)
add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/third_party/zstd/build/cmake" "${CMAKE_CURRENT_BINARY_DIR}/zstd" EXCLUDE_FROM_ALL)

add_library(kyty_lz4 STATIC
	"${CMAKE_CURRENT_SOURCE_DIR}/third_party/lz4/lib/lz4.c"
	"${CMAKE_CURRENT_SOURCE_DIR}/third_party/lz4/lib/lz4hc.c"
)
target_include_directories(kyty_lz4 PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/third_party/lz4/lib")
if(MSVC)
	target_compile_options(kyty_lz4 PRIVATE /W0)
else()
	target_compile_options(kyty_lz4 PRIVATE -w)
endif()

# miniz (public domain) - zlib-subset DEFLATE for PFSC/FFPFSC block decoding.
add_library(kyty_miniz STATIC
	"${CMAKE_CURRENT_SOURCE_DIR}/third_party/miniz/miniz.c"
	"${CMAKE_CURRENT_SOURCE_DIR}/third_party/miniz/miniz_tdef.c"
	"${CMAKE_CURRENT_SOURCE_DIR}/third_party/miniz/miniz_tinfl.c"
	"${CMAKE_CURRENT_SOURCE_DIR}/third_party/miniz/miniz_zip.c"
)
target_include_directories(kyty_miniz PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/third_party/miniz")
# miniz.h includes "miniz_export.h", which the pinned submodule commit never tracked;
# vendored copy so a clean submodule checkout still builds.
target_include_directories(kyty_miniz PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/third_party/miniz_compat")
if(MSVC)
	target_compile_options(kyty_miniz PRIVATE /W0)
else()
	target_compile_options(kyty_miniz PRIVATE -w)
endif()

add_library(zarchive STATIC
	"${CMAKE_CURRENT_SOURCE_DIR}/third_party/zarchive/src/zarchivereader.cpp"
	"${CMAKE_CURRENT_SOURCE_DIR}/third_party/zarchive/src/zarchivewriter.cpp"
	# SHA-256 with a runtime-detected SHA-NI fast path (src/sha_256_sha32*.c) replaces
	# the vendored third_party/zarchive/src/sha_256.c. Same sha_256.h API and results;
	# the SHA-NI transform is ~6x faster on x86/x64 CPUs with SHA Extensions, which
	# matters for the .zar input-integrity verify on large archives.
	"${CMAKE_CURRENT_SOURCE_DIR}/src/sha_256_sha32.c"
	"${CMAKE_CURRENT_SOURCE_DIR}/src/sha_256_sha32_ni.c"
)
target_include_directories(zarchive PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/third_party/zarchive/include")
target_include_directories(zarchive PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/third_party/zstd/lib")
# sha_256_sha32*.c include "sha_256.h" from the vendored zarchive source tree.
target_include_directories(zarchive PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/third_party/zarchive/src")
target_link_libraries(zarchive PRIVATE libzstd_static kyty_lz4)
target_compile_features(zarchive PRIVATE cxx_std_20)
if(MSVC)
	target_compile_options(zarchive PRIVATE /W0)
else()
	target_compile_options(zarchive PRIVATE -w)
endif()

# The SHA-NI transform needs the SHA/SSE4.1/SSSE3 instruction set enabled at compile
# time. Only src/sha_256_sha32_ni.c gets these flags (the dispatcher in
# sha_256_sha32.c stays portable and picks the path at runtime). On non-x86 the NI
# file compiles to a no-op stub via its #if guard, so the flags are x86-only.
if(MSVC)
	set_source_files_properties("${CMAKE_CURRENT_SOURCE_DIR}/src/sha_256_sha32_ni.c"
		PROPERTIES COMPILE_FLAGS "/arch:AVX2")
else()
	set_source_files_properties("${CMAKE_CURRENT_SOURCE_DIR}/src/sha_256_sha32_ni.c"
		PROPERTIES COMPILE_FLAGS "-msha -msse4.1 -mssse3")
endif()

find_package(Threads REQUIRED)

add_executable(kyl4conv "${CMAKE_CURRENT_SOURCE_DIR}/src/kyl4conv.cpp")
target_include_directories(kyl4conv PRIVATE
	"${CMAKE_CURRENT_SOURCE_DIR}/third_party/zstd/lib"
	"${CMAKE_CURRENT_SOURCE_DIR}/third_party/zarchive/src"
)
target_link_libraries(kyl4conv PRIVATE zarchive libzstd_static kyty_lz4 kyty_miniz Threads::Threads)
if(WIN32)
	target_link_libraries(kyl4conv PRIVATE bcrypt)
else()
	# pkg_crypto uses OpenSSL EVP for AES/SHA on non-Windows.
	target_link_libraries(kyl4conv PRIVATE crypto)
endif()
if(WIN32)
	target_link_libraries(kyl4conv PRIVATE shell32)
endif()

add_executable(kyl4-ztest "${CMAKE_CURRENT_SOURCE_DIR}/src/ztest.cpp")
target_include_directories(kyl4-ztest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/third_party/zarchive/src")
target_link_libraries(kyl4-ztest PRIVATE zarchive)
if(WIN32)
	target_link_libraries(kyl4-ztest PRIVATE shell32)
endif()

add_executable(zarchive_cli "${CMAKE_CURRENT_SOURCE_DIR}/third_party/zarchive/src/main.cpp")
set_target_properties(zarchive_cli PROPERTIES OUTPUT_NAME "zarchive")
target_link_libraries(zarchive_cli PRIVATE zarchive)

# Standalone tests (not part of the shipped binaries).
add_executable(pkg_crypto_test "${CMAKE_CURRENT_SOURCE_DIR}/tests/pkg_crypto_test.cpp")
target_include_directories(pkg_crypto_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
if(WIN32)
	target_link_libraries(pkg_crypto_test PRIVATE bcrypt)
else()
	target_link_libraries(pkg_crypto_test PRIVATE crypto)
endif()

add_executable(tui_demo "${CMAKE_CURRENT_SOURCE_DIR}/tests/tui_demo.cpp")
target_include_directories(tui_demo PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
if(WIN32)
	target_link_libraries(tui_demo PRIVATE kernel32)
endif()

add_executable(clip_test "${CMAKE_CURRENT_SOURCE_DIR}/tests/clip_test.cpp")

add_executable(pfs_test "${CMAKE_CURRENT_SOURCE_DIR}/tests/pfs_test.cpp")
target_include_directories(pfs_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")

add_executable(pfs_blocks_test "${CMAKE_CURRENT_SOURCE_DIR}/tests/pfs_blocks_test.cpp")
target_include_directories(pfs_blocks_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")

add_executable(kraken_test "${CMAKE_CURRENT_SOURCE_DIR}/tests/kraken_test.cpp")
target_include_directories(kraken_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")

# Round-trip validation against Packwright's reference Kraken encoder. Requires vectors.bin from
# the oracle harness (see tests/kraken_oracle_test.cpp header); skips cleanly when absent.
add_executable(kraken_oracle_test "${CMAKE_CURRENT_SOURCE_DIR}/tests/kraken_oracle_test.cpp")
target_include_directories(kraken_oracle_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")

add_executable(pkg_inner_test "${CMAKE_CURRENT_SOURCE_DIR}/tests/pkg_inner_test.cpp")
target_include_directories(pkg_inner_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")

add_executable(tui_live_test "${CMAKE_CURRENT_SOURCE_DIR}/tests/tui_live_test.cpp")
target_include_directories(tui_live_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")

add_executable(sha_256_test "${CMAKE_CURRENT_SOURCE_DIR}/tests/sha_256_test.cpp")
target_include_directories(sha_256_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(sha_256_test PRIVATE zarchive)

if(MINGW)
	enable_language(RC)
	# PE version info + manifest resource (see resources/kyl4conv.rc).
	target_sources(kyl4conv PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/resources/kyl4conv.rc")
	target_include_directories(kyl4conv PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/resources")
	foreach(tgt kyl4conv kyl4-ztest zarchive_cli pkg_crypto_test tui_demo clip_test pfs_test pfs_blocks_test kraken_test kraken_oracle_test pkg_inner_test sha_256_test tui_live_test)
		target_link_options(${tgt} PRIVATE -static -static-libgcc -static-libstdc++)
	endforeach()
	# Strip the shipped binary: the ~2 MB of DWARF debug sections are the main
	# size/entropy trigger for generic-ML AV flags; the executable loses nothing.
	target_link_options(kyl4conv PRIVATE -s)
endif()

add_executable(extract_zfile "${CMAKE_CURRENT_SOURCE_DIR}/tests/extract_zfile.cpp")
target_link_libraries(extract_zfile PRIVATE zarchive)
if(MINGW)
	target_link_options(extract_zfile PRIVATE -static -static-libgcc -static-libstdc++)
endif()
add_executable(list_zfiles "${CMAKE_CURRENT_SOURCE_DIR}/tests/list_zfiles.cpp")
target_link_libraries(list_zfiles PRIVATE zarchive)
if(MINGW)
	target_link_options(list_zfiles PRIVATE -static -static-libgcc -static-libstdc++)
endif()
add_executable(outer_xts_test "${CMAKE_CURRENT_SOURCE_DIR}/tests/outer_xts_test.cpp")
target_include_directories(outer_xts_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
if(WIN32)
	target_link_libraries(outer_xts_test PRIVATE bcrypt)
else()
	target_link_libraries(outer_xts_test PRIVATE crypto)
endif()
if(MINGW)
	target_link_options(outer_xts_test PRIVATE -static -static-libgcc -static-libstdc++)
endif()

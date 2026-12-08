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
if(MSVC)
	target_compile_options(kyty_miniz PRIVATE /W0)
else()
	target_compile_options(kyty_miniz PRIVATE -w)
endif()

add_library(zarchive STATIC
	"${CMAKE_CURRENT_SOURCE_DIR}/third_party/zarchive/src/zarchivereader.cpp"
	"${CMAKE_CURRENT_SOURCE_DIR}/third_party/zarchive/src/zarchivewriter.cpp"
	"${CMAKE_CURRENT_SOURCE_DIR}/third_party/zarchive/src/sha_256.c"
)
target_include_directories(zarchive PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/third_party/zarchive/include")
target_include_directories(zarchive PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/third_party/zstd/lib")
target_link_libraries(zarchive PRIVATE libzstd_static kyty_lz4)
target_compile_features(zarchive PRIVATE cxx_std_20)
if(MSVC)
	target_compile_options(zarchive PRIVATE /W0)
else()
	target_compile_options(zarchive PRIVATE -w)
endif()

find_package(Threads REQUIRED)

add_executable(kyl4conv "${CMAKE_CURRENT_SOURCE_DIR}/src/kyl4conv.cpp")
target_include_directories(kyl4conv PRIVATE
	"${CMAKE_CURRENT_SOURCE_DIR}/third_party/zstd/lib"
	"${CMAKE_CURRENT_SOURCE_DIR}/third_party/zarchive/src"
)
target_link_libraries(kyl4conv PRIVATE zarchive libzstd_static kyty_lz4 kyty_miniz Threads::Threads)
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
target_link_libraries(pkg_crypto_test PRIVATE bcrypt)

add_executable(tui_demo "${CMAKE_CURRENT_SOURCE_DIR}/tests/tui_demo.cpp")
target_include_directories(tui_demo PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(tui_demo PRIVATE kernel32)

add_executable(clip_test "${CMAKE_CURRENT_SOURCE_DIR}/tests/clip_test.cpp")

add_executable(pfs_test "${CMAKE_CURRENT_SOURCE_DIR}/tests/pfs_test.cpp")
target_include_directories(pfs_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")

add_executable(kraken_test "${CMAKE_CURRENT_SOURCE_DIR}/tests/kraken_test.cpp")
target_include_directories(kraken_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")

# Round-trip validation against Packwright's reference Kraken encoder. Requires vectors.bin from
# the oracle harness (see tests/kraken_oracle_test.cpp header); skips cleanly when absent.
add_executable(kraken_oracle_test "${CMAKE_CURRENT_SOURCE_DIR}/tests/kraken_oracle_test.cpp")
target_include_directories(kraken_oracle_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")

add_executable(pkg_inner_test "${CMAKE_CURRENT_SOURCE_DIR}/tests/pkg_inner_test.cpp")
target_include_directories(pkg_inner_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")

if(MINGW)
	foreach(tgt kyl4conv kyl4-ztest zarchive_cli pkg_crypto_test tui_demo clip_test pfs_test kraken_test kraken_oracle_test pkg_inner_test)
		target_link_options(${tgt} PRIVATE -static -static-libgcc -static-libstdc++)
	endforeach()
endif()

cmake_minimum_required(VERSION 3.23)

set(NAME "FasterLoadscreens")
set(VERSION 1.6.3)

message(">>> Start build for '${NAME}' v${VERSION}")

set(ROOT_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
set(SOURCE_DIR "${ROOT_DIR}/src")
set(BUILD_DIR "${CMAKE_CURRENT_BINARY_DIR}")

if(PROJECT_SOURCE_DIR STREQUAL PROJECT_BINARY_DIR)
  message(FATAL_ERROR ">> In-source builds not allowed.")
endif()

# ── vcpkg setup (BEFORE project()) ──────────────────────────────────────────
macro(set_from_environment VARIABLE)
  if(NOT DEFINED ${VARIABLE} AND DEFINED ENV{${VARIABLE}})
    set(${VARIABLE} $ENV{${VARIABLE}})
  endif()
endmacro()

set_from_environment(VCPKG_ROOT)
if(DEFINED VCPKG_ROOT)
  set(CMAKE_TOOLCHAIN_FILE "${VCPKG_ROOT}/scripts/buildsystems/vcpkg.cmake" CACHE STRING "")
  set(VCPKG_TARGET_TRIPLET "x64-windows-static-md" CACHE STRING "")
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL" CACHE STRING "")
else()
  message(FATAL_ERROR ">> Variable VCPKG_ROOT is not set!")
endif()

project(${NAME} VERSION ${VERSION} LANGUAGES CXX)
message(">>> Building project '${PROJECT_NAME}' v${PROJECT_VERSION}")

# ── Compiler settings ────────────────────────────────────────────────────────
add_compile_definitions(_CRT_SECURE_NO_WARNINGS)
set(CMAKE_INTERPROCEDURAL_OPTIMIZATION ON)
set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_DEBUG OFF)

# ── CommonLibSSE-NG (multi-runtime: SE 1.5.97, AE 1.6.1170/1.6.1179/1.7.99/1.7.104, VR 1.4.15) ─
find_package(CommonLibSSE CONFIG REQUIRED)

# ── Additional dependencies ─────────────────────────────────────────────────
find_package(spdlog REQUIRED CONFIG)
find_package(minhook CONFIG REQUIRED)

# ── Sources ──────────────────────────────────────────────────────────────────
file(GLOB_RECURSE SOURCES CONFIGURE_DEPENDS
    "${SOURCE_DIR}/*.cpp"
    "${SOURCE_DIR}/*.h"
)

# add_commonlibsse_plugin handles all the multi-runtime magic.
# NOTE: do NOT pass VERSION here — the macro has a bug that mis-sets the
# version string when VERSION is given; it reads PROJECT_VERSION instead,
# which project() already set from ${VERSION} above.
add_commonlibsse_plugin(${PROJECT_NAME}
    SOURCES ${SOURCES}
    NAME ${NAME}
    AUTHOR "Asciimov"
)

target_compile_features(${PROJECT_NAME} PRIVATE cxx_std_23)
target_precompile_headers(${PROJECT_NAME} PRIVATE "${SOURCE_DIR}/PCH.h")

target_include_directories(${PROJECT_NAME} PRIVATE
    "${SOURCE_DIR}"
)

target_link_libraries(${PROJECT_NAME} PRIVATE
    spdlog::spdlog
    minhook::minhook
)

target_compile_definitions(${PROJECT_NAME} PRIVATE
    UNICODE
    _UNICODE
    NOMINMAX
    WIN32_LEAN_AND_MEAN
)

# Keep the post-1.6 runtime classification contract executable. CommonLibSSE-NG
# 3.6 classified 1.7.99 as SE and could not read its format-5 Address Library;
# the pinned 6.6.3 dependency must continue to identify every 1.7.x build as AE.
include(CTest)
if(BUILD_TESTING)
    add_executable(FasterLoadscreensRuntimeTests
        "${ROOT_DIR}/tests/RuntimeClassification.cpp"
    )
    target_compile_features(FasterLoadscreensRuntimeTests PRIVATE cxx_std_23)
    target_include_directories(FasterLoadscreensRuntimeTests PRIVATE
        "${SOURCE_DIR}"
    )
    target_precompile_headers(FasterLoadscreensRuntimeTests PRIVATE
        "${SOURCE_DIR}/PCH.h"
    )
    target_compile_definitions(FasterLoadscreensRuntimeTests PRIVATE
        ENABLE_COMMONLIBSSE_TESTING
        UNICODE
        _UNICODE
        NOMINMAX
        WIN32_LEAN_AND_MEAN
    )
    target_link_libraries(FasterLoadscreensRuntimeTests PRIVATE
        CommonLibSSE::CommonLibSSE
    )

    # Tiny resource-only DLLs carrying each runtime's version, so the test exercises the
    # load_version() path the game uses instead of mock()'s separate copy of the classifier.
    enable_language(RC)
    set(RUNTIME_FIXTURE_ARGS "")
    foreach(fixture "AE;1;7;99" "AE;1;7;104" "AE;1;6;1170" "AE;1;6;1179" "SE;1;5;97" "VR;1;4;15")
        list(GET fixture 0 FIXTURE_RUNTIME)
        list(GET fixture 1 FIXTURE_MAJOR)
        list(GET fixture 2 FIXTURE_MINOR)
        list(GET fixture 3 FIXTURE_PATCH)
        set(FIXTURE_NAME "FlsVersionFixture_${FIXTURE_MAJOR}_${FIXTURE_MINOR}_${FIXTURE_PATCH}")
        configure_file("${ROOT_DIR}/tests/VersionFixture.rc.in" "${CMAKE_CURRENT_BINARY_DIR}/${FIXTURE_NAME}.rc" @ONLY)
        add_library(${FIXTURE_NAME} MODULE "${CMAKE_CURRENT_BINARY_DIR}/${FIXTURE_NAME}.rc")
        set_target_properties(${FIXTURE_NAME} PROPERTIES LINKER_LANGUAGE CXX INTERPROCEDURAL_OPTIMIZATION OFF)
        target_link_options(${FIXTURE_NAME} PRIVATE /NOENTRY)
        add_dependencies(FasterLoadscreensRuntimeTests ${FIXTURE_NAME})
        list(APPEND RUNTIME_FIXTURE_ARGS
            "${FIXTURE_RUNTIME}" "${FIXTURE_MAJOR}.${FIXTURE_MINOR}.${FIXTURE_PATCH}" "$<TARGET_FILE:${FIXTURE_NAME}>")
    endforeach()
    add_test(NAME RuntimeClassificationAE COMMAND FasterLoadscreensRuntimeTests ${RUNTIME_FIXTURE_ARGS})

    add_executable(FasterLoadscreensAddressLibraryTests
        "${ROOT_DIR}/tests/AddressLibraryAE17.cpp"
    )
    target_compile_features(FasterLoadscreensAddressLibraryTests PRIVATE cxx_std_23)
    target_include_directories(FasterLoadscreensAddressLibraryTests PRIVATE
        "${SOURCE_DIR}"
    )
    target_precompile_headers(FasterLoadscreensAddressLibraryTests PRIVATE
        "${SOURCE_DIR}/PCH.h"
    )
    target_compile_definitions(FasterLoadscreensAddressLibraryTests PRIVATE
        ENABLE_COMMONLIBSSE_TESTING
        UNICODE
        _UNICODE
        NOMINMAX
        WIN32_LEAN_AND_MEAN
    )
    target_link_libraries(FasterLoadscreensAddressLibraryTests PRIVATE
        CommonLibSSE::CommonLibSSE
    )

    # Fixtures live outside build/ so a clean build does not delete them.
    foreach(entry "1.5.97;version-1-5-97-0.bin" "1.6.1170;versionlib-1-6-1170-0.bin" "1.6.1179;versionlib-1-6-1179-0.bin"
                  "1.7.99;versionlib-1-7-99-0.bin" "1.7.104;versionlib-1-7-104-0.bin")
        list(GET entry 0 version)
        list(GET entry 1 database)
        set(fixture "${ROOT_DIR}/tests/fixtures/${database}")
        if(EXISTS "${fixture}")
            add_test(
                NAME AddressLibraryMappings_${version}
                COMMAND FasterLoadscreensAddressLibraryTests "${version}" "${fixture}"
            )
        else()
            message(WARNING "Address Library fixture not found at ${fixture}; its test will not be registered.")
        endif()
    endforeach()
endif()

# ── MSVC-specific options ────────────────────────────────────────────────────
if(CMAKE_GENERATOR MATCHES "Visual Studio")
    target_compile_options(${PROJECT_NAME} PRIVATE
        /MP4
        /W4
        /permissive-
        /Zc:preprocessor
        /Zc:__cplusplus
        /Zi
    )
    target_link_options(${PROJECT_NAME} PRIVATE
        /DEBUG
        /OPT:REF
        /OPT:ICF
    )
endif()

message(">>> ${PROJECT_NAME} configured successfully")

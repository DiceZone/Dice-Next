cmake_minimum_required(VERSION 3.20)
project(dice-next-server VERSION 3.0.0 LANGUAGES C CXX)
option(DICENEXT_PRERELEASE "Mark this binary as a beta release (OFF for stable releases)" ON)

# ─── C++ Standard ─────────────────────────────────────────────
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Bound compiler concurrency separately from MSBuild project concurrency.
set(DICENEXT_MSVC_COMPILE_PROCESSES "0" CACHE STRING "MSVC processes per target (0 disables /MP)")
if(NOT DICENEXT_MSVC_COMPILE_PROCESSES MATCHES "^[0-9]+$")
    message(FATAL_ERROR "DICENEXT_MSVC_COMPILE_PROCESSES must be a non-negative integer")
endif()
function(dicenext_compile_parallelism target)
    if(MSVC AND DICENEXT_MSVC_COMPILE_PROCESSES GREATER 0)
        target_compile_options(${target} PRIVATE
            "$<$<COMPILE_LANGUAGE:C,CXX>:/MP${DICENEXT_MSVC_COMPILE_PROCESSES}>")
    endif()
endfunction()

# Standard and third-party headers shared by every test translation unit are
# compiled once. Project headers are deliberately excluded (see the header).
option(DICENEXT_PCH "Precompile shared standard and third-party headers for tests" ON)
function(dicenext_precompile_headers target)
    if(DICENEXT_PCH)
        target_precompile_headers(${target} PRIVATE
            "$<$<COMPILE_LANGUAGE:CXX>:${PROJECT_SOURCE_DIR}/src/common/precompiled.h>")
        # ccache can only reuse GCC precompiled-header compilations with this flag.
        if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_LAUNCHER MATCHES "ccache")
            target_compile_options(${target} PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:-fpch-preprocess>")
        endif()
    endif()
endfunction()

# ─── vcpkg Toolchain ─────────────────────────────────────────
# Set CMAKE_TOOLCHAIN_FILE to vcpkg.cmake before configuring,
# or use: cmake -B build -S . -DCMAKE_TOOLCHAIN_FILE=<vcpkg-root>/scripts/buildsystems/vcpkg.cmake

# ─── Find Dependencies ───────────────────────────────────────

# drogon — HTTP framework with WebSocket
find_package(Drogon REQUIRED)
find_package(unofficial-brotli CONFIG REQUIRED)

# Fail configuration rather than silently building with unpatched system or
# cached Brotli. Compile/link only (not try_run), including for cross builds.
function(dicenext_require_secure_brotli)
    set(probe_dir "${CMAKE_BINARY_DIR}/CMakeFiles/brotli-security-probe")
    file(WRITE "${probe_dir}/probe.cpp" "#include <brotli/decode.h>
static_assert(BROTLI_DECODER_ERROR_FORMAT_BLOCK_SWITCH == -17);
int main() { return 0; }
")
    try_compile(DICENEXT_BROTLI_HAS_BLOCK_SWITCH_FIX "${probe_dir}/build" "${probe_dir}/probe.cpp"
        LINK_LIBRARIES unofficial::brotli::brotlidec
        CXX_STANDARD 20
        OUTPUT_VARIABLE probe_output)
    if(NOT DICENEXT_BROTLI_HAS_BLOCK_SWITCH_FIX)
        # 把编译器输出带进报错：CI 只留控制台日志，否则看不出是缺补丁还是编译/链接环境出错。
        get_target_property(brotli_includes unofficial::brotli::brotlidec INTERFACE_INCLUDE_DIRECTORIES)
        # 同时列出：装好的 decode.h 里有没有修复，以及编译器实际读的是哪一份 decode.h。
        set(header_report "")
        foreach(dir IN LISTS brotli_includes)
            if(EXISTS "${dir}/brotli/decode.h")
                file(STRINGS "${dir}/brotli/decode.h" lines REGEX "BLOCK_SWITCH|-17 code|BROTLI_VERSION")
                string(APPEND header_report "${dir}/brotli/decode.h:\n  ${lines}\n")
            endif()
        endforeach()
        set(include_flags "")
        foreach(dir IN LISTS brotli_includes)
            list(APPEND include_flags "-isystem" "${dir}")
        endforeach()
        execute_process(
            COMMAND "${CMAKE_CXX_COMPILER}" -std=c++20 ${include_flags} -E -H "${probe_dir}/probe.cpp" -o "${probe_dir}/probe.i"
            ERROR_VARIABLE include_trace OUTPUT_QUIET)
        message(FATAL_ERROR "Brotli is missing the CVE-2026-111497 fix, or the check could not be compiled. "
            "Install dependencies using server/vcpkg-configuration.json (or --overlay-ports=server/vcpkg-overlays).\n"
            "Brotli include directories: ${brotli_includes}\n"
            "Installed headers:\n${header_report}"
            "Headers the compiler included:\n${include_trace}\n"
            "Probe output:\n${probe_output}")
    endif()
endfunction()
dicenext_require_secure_brotli()
find_package(OpenSSL REQUIRED)
find_package(CURL REQUIRED)

# nlohmann/json — JSON parsing
find_package(nlohmann_json REQUIRED)

# sqlite_orm — ORM for SQLite (header-only)
find_package(SqliteOrm CONFIG REQUIRED)
find_package(unofficial-sqlite3 CONFIG REQUIRED)

# spdlog — async logging
find_package(spdlog REQUIRED)

# yaml-cpp — YAML parsing (legacy format support)
find_package(yaml-cpp REQUIRED)
if(NOT WIN32)
    # Legacy GBK data must decode identically on Linux/macOS, not only CP936.
    find_package(Iconv REQUIRED)
endif()

# zlib — SealDice 兼容日志上传（items JSON 需 zlib 压缩），drogon 依赖里已带
find_package(ZLIB REQUIRED)
find_package(miniz CONFIG REQUIRED)

# zstd — SealDice V105 日志上传（Parquet 页压缩用 zstd）
find_package(zstd CONFIG REQUIRED)
if(TARGET zstd::libzstd_shared)
    set(DICE_ZSTD_TARGET zstd::libzstd_shared)
elseif(TARGET zstd::libzstd_static)
    set(DICE_ZSTD_TARGET zstd::libzstd_static)
else()
    set(DICE_ZSTD_TARGET zstd::libzstd)
endif()

# quickjs-ng — embeddable JS engine for the JS (SealDice-compatible) mod subsystem
find_package(qjs CONFIG REQUIRED)

# Lua — embeddable engine for the original Dice! Lua mod subsystem (C#6)
find_package(Lua REQUIRED)
# MD4C — pinned CommonMark/GFM parser used for structural Markdown-to-text
# downgrade on adapters which only support plain text.
add_library(dice-md4c STATIC third_party/md4c/md4c.c)
add_library(dice-image-resources STATIC
    src/service/image_reference.cpp
    src/service/image_resource_service.cpp
    src/service/image_resource_api.cpp
    src/service/image_archive.cpp
    src/service/deck_package.cpp
    src/core/deck/deck_document.cpp
    src/service/image_transcode.cpp
    src/storage/gb18030_decode.cpp
)
target_include_directories(dice-image-resources PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(dice-image-resources PUBLIC nlohmann_json::nlohmann_json
    yaml-cpp::yaml-cpp OpenSSL::Crypto Drogon::Drogon miniz::miniz unofficial::sqlite3::sqlite3
    catofficial::core)
if(MSVC)
    target_compile_options(dice-image-resources PRIVATE /utf-8 /bigobj)
    target_compile_definitions(dice-image-resources PUBLIC WIN32_LEAN_AND_MEAN NOMINMAX)
endif()
if(WIN32)
    target_link_libraries(dice-image-resources PUBLIC windowscodecs ole32 uuid)
endif()
if(NOT WIN32)
    target_link_libraries(dice-image-resources PUBLIC Iconv::Iconv)
endif()
target_include_directories(dice-md4c PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/md4c
)
set_target_properties(dice-md4c PROPERTIES C_STANDARD 99 C_STANDARD_REQUIRED ON)

# Shared operating-system/OpenSSL entropy for dice engines and the MCP roller.
add_library(dice-secure-random STATIC src/common/secure_random.cpp)
target_link_libraries(dice-secure-random PUBLIC OpenSSL::Crypto)
if(MSVC)
    target_compile_options(dice-secure-random PRIVATE /utf-8)
endif()
if(WIN32)
    target_link_libraries(dice-secure-random PUBLIC bcrypt)
endif()
# onedice-cpp-lib — sibling dice-string engine project
set(ONEDICE_BUILD_EXAMPLE OFF CACHE BOOL "" FORCE)
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../../onedice-cpp-lib
                 ${CMAKE_BINARY_DIR}/onedice-cpp-lib)

# dicescript-c-lib — sibling C99 DiceScript compatibility engine
set(DICESCRIPT_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(DICESCRIPT_BUILD_EXAMPLE OFF CACHE BOOL "" FORCE)
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../../dicescript-c-lib
                 ${CMAKE_BINARY_DIR}/dicescript-c-lib)

# CatOfficial — sibling QQ official bot protocol layer (Gateway / Webhook / message format).
# Linked PUBLIC through dice-image-resources so every target including the adapters sees it.
# When CatOfficial is a subdirectory it must stay a header-only protocol layer, even if
# CMAKE_SYSTEM_NAME is Android (the APK target lives in this repo).
set(CATOFFICIAL_BUILD_APP OFF CACHE BOOL "" FORCE)
set(CATOFFICIAL_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(CATOFFICIAL_BUILD_ANDROID OFF CACHE BOOL "" FORCE)
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../../CatOfficial
                 ${CMAKE_BINARY_DIR}/CatOfficial)

# ─── Source Files ────────────────────────────────────────────

set(SOURCES
    src/main.cpp
    src/common/version.cpp
    src/common/logger.cpp
    src/common/markdown.cpp
    src/common/markdown_md4c.cpp
    src/common/hot_reload.cpp
    src/common/subprocess.cpp
    src/common/libcurl_http.cpp
    src/service/update_service.cpp
    src/service/update_archive.cpp
    src/service/backup_archive.cpp
    src/service/openopq_runtime.cpp
    src/service/network_info_service.cpp
    src/service/storage_service.cpp
    src/service/feedback_service.cpp
    src/service/cloud_card_service.cpp
    src/service/live_log_service.cpp
    src/service/identity_email_service.cpp
    src/service/notice_api.cpp
    src/service/mcp_service.cpp
    src/config/config_manager.cpp
    src/storage/database.cpp
    src/storage/migration.cpp
    src/storage/legacy_importer.cpp
    src/core/dice/dice_expression.cpp
    src/common/template_preview_context.cpp
    src/core/dice/dice_engine.cpp
    src/core/reply/reply_matcher.cpp
    src/core/reply/reply_manager.cpp
    src/core/character/card_store.cpp
    src/core/rule_pack.cpp
    src/core/deck/card_deck.cpp
    src/core/mod/js_plugin_manager.cpp
    src/core/mod/lua_plugin_manager.cpp
    src/core/causal/causal_rule_manager.cpp
    src/core/causal/cooldown_manager.cpp
    src/core/causal/counter_store.cpp
    src/core/persona/persona_manager.cpp
    src/message/cq_code.cpp
    src/platform/system_info.cpp
    src/platform/host_metrics.cpp
    src/i18n/i18n.cpp
    src/i18n/locale_resolver.cpp
)

# ─── Version / build-number generation ───────────────────────
# Generates build/generated/version_build.cpp with the next build number.
# The source counter is committed only after the executable links successfully.

set(VERSION_BUILD_SOURCE ${CMAKE_BINARY_DIR}/generated/version_build.cpp)
# The same number, as plain macros, for the Windows VERSIONINFO resources.
set(VERSION_BUILD_HEADER ${CMAKE_BINARY_DIR}/generated/version_build.h)
set(VERSION_BUILD_PENDING ${CMAKE_BINARY_DIR}/generated/version_build.pending)
# Legacy baseline for local builds. Published builds use the fixed version
# metadata resolved by CI. Local builds bump only their build-directory counter.
set(VERSION_COUNTER_FILE ${CMAKE_CURRENT_SOURCE_DIR}/build_counter.txt)
set(VERSION_LOCAL_COUNTER ${CMAKE_BINARY_DIR}/generated/build_counter.txt)
set(BUMP_SCRIPT ${CMAKE_CURRENT_SOURCE_DIR}/cmake/bump_build.cmake)
set(DICENEXT_BUILD_VERSION "${PROJECT_VERSION}")
set(DICENEXT_BUILD_CHANNEL "legacy-beta")
set(DICENEXT_FIXED_BUILD "")
if(NOT DICENEXT_PRERELEASE)
    set(DICENEXT_BUILD_CHANNEL "stable")
endif()
if(DEFINED ENV{DICENEXT_RELEASE_VERSION})
    set(DICENEXT_BUILD_VERSION "$ENV{DICENEXT_RELEASE_VERSION}")
    set(DICENEXT_BUILD_CHANNEL "$ENV{DICENEXT_RELEASE_CHANNEL}")
    set(DICENEXT_FIXED_BUILD "$ENV{DICENEXT_RELEASE_BUILD}")
    if(NOT DICENEXT_BUILD_VERSION MATCHES "^[0-9]+\\.[0-9]+\\.[0-9]+$" OR
       NOT DICENEXT_BUILD_CHANNEL MATCHES "^(stable|legacy-beta|beta|pre)$" OR
       NOT DICENEXT_FIXED_BUILD MATCHES "^[0-9]+$")
        message(FATAL_ERROR "Invalid CI release version metadata")
    endif()
endif()
set(DICENEXT_BUILD_PRERELEASE ON)
if(DICENEXT_BUILD_CHANNEL STREQUAL "stable")
    set(DICENEXT_BUILD_PRERELEASE OFF)
endif()
file(MAKE_DIRECTORY ${CMAKE_BINARY_DIR}/generated)
set_source_files_properties(${VERSION_BUILD_SOURCE} PROPERTIES GENERATED TRUE)
set_source_files_properties(${VERSION_BUILD_HEADER} PROPERTIES GENERATED TRUE)

# Generate the tentative next number before every build without changing the
# persistent counter. A failed compile therefore does not consume a number.
add_custom_target(prepare_version ALL
    COMMAND ${CMAKE_COMMAND}
    -DMODE=PREPARE -DVERSION=${DICENEXT_BUILD_VERSION} -DOUT=${VERSION_BUILD_SOURCE}
    -DCHANNEL=${DICENEXT_BUILD_CHANNEL} -DFIXED_BUILD=${DICENEXT_FIXED_BUILD}
    -DOUTHDR=${VERSION_BUILD_HEADER} -DPENDING=${VERSION_BUILD_PENDING}
    -DCOUNTER=${VERSION_COUNTER_FILE} -DLOCAL_COUNTER=${VERSION_LOCAL_COUNTER}
    -P ${BUMP_SCRIPT}
    BYPRODUCTS ${VERSION_BUILD_SOURCE} ${VERSION_BUILD_HEADER} ${VERSION_BUILD_PENDING}
               ${VERSION_LOCAL_COUNTER}
    COMMENT "Preparing Dice!Next build number")

# ─── Executable Target ───────────────────────────────────────

# Stage the target triplet's curl CLI with its matching runtime dependencies.
# Android ships libcurl only; the CLI tool is a desktop packaging concern.
if(NOT ANDROID)
    set(DICE_CURL_ROOT "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}")
    set(DICE_CURL_TOOLS "${DICE_CURL_ROOT}/tools/curl")
    set(DICE_CURL_FILES "${DICE_CURL_TOOLS}/curl${CMAKE_EXECUTABLE_SUFFIX}")
    if(NOT EXISTS "${DICE_CURL_FILES}")
        message(FATAL_ERROR "Install the target vcpkg curl[tool,non-http,ssl] dependency before configuring.")
    endif()
    if(WIN32)
        file(GLOB curl_dlls "${DICE_CURL_TOOLS}/*.dll")
        list(APPEND DICE_CURL_FILES ${curl_dlls})
    endif()
    list(APPEND DICE_CURL_FILES "${DICE_CURL_ROOT}/share/curl/copyright")
    function(dicenext_stage_curl target)
        set(dir "$<TARGET_FILE_DIR:${target}>/lib/curl")
        add_custom_command(TARGET ${target} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E make_directory "${dir}"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different ${DICE_CURL_FILES} "${dir}"
            VERBATIM)
    endfunction()
endif()

if(ANDROID)
    add_library(dice-next SHARED ${SOURCES} src/android_jni.cpp ${VERSION_BUILD_SOURCE})
    set(DICENEXT_CORE_TARGET dice-next)
    target_compile_definitions(dice-next PRIVATE DICENEXT_ANDROID=1)
    target_link_libraries(dice-next PRIVATE android log)
    find_package(c-ares CONFIG REQUIRED)
    target_link_libraries(dice-next PRIVATE c-ares::cares dl)
    target_link_options(dice-next PRIVATE -Wl,-z,max-page-size=16384)
    add_library(dnexecwrap SHARED src/android_execwrap.c)
    target_link_libraries(dnexecwrap PRIVATE dl)
    target_link_options(dnexecwrap PRIVATE -Wl,-z,max-page-size=16384)
    add_dependencies(dice-next dnexecwrap)
else()
    add_executable(dice-next-server ${SOURCES} ${VERSION_BUILD_SOURCE})
    set(DICENEXT_CORE_TARGET dice-next-server)
endif()
if(NOT WIN32)
    target_link_libraries(${DICENEXT_CORE_TARGET} PRIVATE Iconv::Iconv)
endif()
if(NOT ANDROID)
    dicenext_stage_curl(${DICENEXT_CORE_TARGET})
endif()
dicenext_compile_parallelism(${DICENEXT_CORE_TARGET})
add_dependencies(${DICENEXT_CORE_TARGET} prepare_version)
# Keep the build value in a generated .cpp rather than a generated header.
# Visual Studio reliably recompiles a source file produced by a dependency
# target, whereas its include scanner can miss generated headers.  This keeps
# the exe's .bot banner in sync with the build number committed after linking.
add_custom_command(TARGET ${DICENEXT_CORE_TARGET} POST_BUILD
    COMMAND ${CMAKE_COMMAND}
        -DMODE=COMMIT -DVERSION=${DICENEXT_BUILD_VERSION}
        -DCOUNTER=${VERSION_COUNTER_FILE} -DLOCAL_COUNTER=${VERSION_LOCAL_COUNTER}
        -DPENDING=${VERSION_BUILD_PENDING}
        -P ${BUMP_SCRIPT}
    COMMENT "Recording successful Dice!Next build number")

target_include_directories(${DICENEXT_CORE_TARGET} PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_BINARY_DIR}/generated
)

target_compile_definitions(${DICENEXT_CORE_TARGET} PRIVATE
    DICE_VERSION_STRING="${DICENEXT_BUILD_VERSION}"
    DICE_RELEASE_CHANNEL="${DICENEXT_BUILD_CHANNEL}"
    DICE_PRERELEASE=$<BOOL:${DICENEXT_BUILD_PRERELEASE}>
)

target_link_libraries(${DICENEXT_CORE_TARGET} PRIVATE
    dice-secure-random
    CURL::libcurl
    Drogon::Drogon
    OpenSSL::Crypto
    OpenSSL::SSL
    nlohmann_json::nlohmann_json
    sqlite_orm::sqlite_orm
    spdlog::spdlog
    yaml-cpp
    ZLIB::ZLIB
    ${DICE_ZSTD_TARGET}
    onedice::onedice
    dicescript::dicescript
    qjs
    dice-md4c
    dice-image-resources
    ${LUA_LIBRARIES}
)

target_include_directories(${DICENEXT_CORE_TARGET} PRIVATE ${LUA_INCLUDE_DIR})

# ─── Platform-specific settings ──────────────────────────────

if(APPLE)
    target_link_libraries(${DICENEXT_CORE_TARGET} PRIVATE "-framework IOKit" "-framework CoreFoundation")
    # The menu bar icon. AppKit itself is loaded at run time, see the file.
    enable_language(OBJCXX)
    target_sources(${DICENEXT_CORE_TARGET} PRIVATE src/platform/tray_mac.mm)
    set_source_files_properties(src/platform/tray_mac.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    set_target_properties(${DICENEXT_CORE_TARGET} PROPERTIES OBJCXX_STANDARD 20 OBJCXX_STANDARD_REQUIRED ON)
    target_link_libraries(${DICENEXT_CORE_TARGET} PRIVATE "-framework Foundation" objc)
elseif(UNIX AND NOT ANDROID)
    target_sources(${DICENEXT_CORE_TARGET} PRIVATE src/platform/tray_linux.cpp)
    target_link_libraries(${DICENEXT_CORE_TARGET} PRIVATE ${CMAKE_DL_LIBS})
endif()
if(UNIX AND NOT ANDROID)
    target_sources(${DICENEXT_CORE_TARGET} PRIVATE src/platform/tray_posix.cpp)
endif()

if(WIN32)
    # The package manager intentionally has no third-party DLL dependency. It
    # starts dice-next-core.exe with the package-local lib/ directory on PATH.
    add_executable(dice-next-launcher src/platform/launcher_win.cpp)
    set_target_properties(dice-next-launcher PROPERTIES OUTPUT_NAME "dice-next")
    # The manager must run before lib/ is added to PATH, so do not make it
    # depend on the package's MSVC runtime DLLs.
    set_property(TARGET dice-next-launcher PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    target_link_libraries(dice-next-launcher PRIVATE shell32 user32)
    target_compile_options(dice-next-launcher PRIVATE /W4 /utf-8)
    # Icon plus VERSIONINFO. Without version metadata Windows shows the manager
    # as an unnamed publisher-less binary, which reputation-based scanners treat
    # as a risk signal on top of the package being unsigned.
    target_sources(dice-next-launcher PRIVATE
        src/resources/app.rc
        src/resources/version_launcher.rc)
    add_dependencies(dice-next-launcher prepare_version)
    target_include_directories(dice-next-launcher PRIVATE ${CMAKE_BINARY_DIR}/generated)

    # Windows: link additional system libraries for ReadDirectoryChangesW
    target_link_libraries(${DICENEXT_CORE_TARGET} PRIVATE
        ws2_32
        crypt32
        iphlpapi
        pdh
    )
    # Application icon resource. Edition selects the logo: stable | dev.
    # Override with: cmake -DDICE_EDITION=dev ...  (default stable)
    set(DICE_EDITION "stable" CACHE STRING "Build edition (stable|dev) — selects the app/tray icon")
    set(_dice_ico "${CMAKE_CURRENT_SOURCE_DIR}/src/resources/app-${DICE_EDITION}.ico")
    if(NOT EXISTS "${_dice_ico}")
        set(_dice_ico "${CMAKE_CURRENT_SOURCE_DIR}/src/resources/app-stable.ico")
    endif()
    # Copy the chosen edition icon to app.ico (what app.rc embeds). Reconfigure
    # re-copies when DICE_EDITION changes.
    configure_file("${_dice_ico}" "${CMAKE_CURRENT_SOURCE_DIR}/src/resources/app.ico" COPYONLY)
    message(STATUS "Dice!Next edition: ${DICE_EDITION} (icon: ${_dice_ico})")
    target_sources(${DICENEXT_CORE_TARGET} PRIVATE
        src/resources/app.rc
        src/resources/version_core.rc)
endif()

if(UNIX AND NOT ANDROID)
    add_executable(dice-next-launcher src/platform/launcher_posix.cpp)
    set_target_properties(dice-next-launcher PROPERTIES OUTPUT_NAME "dice-next")
    target_link_libraries(dice-next-launcher PRIVATE nlohmann_json::nlohmann_json)
    target_compile_options(dice-next-launcher PRIVATE -Wall -Wextra -Wpedantic)
    add_executable(dice-next-update-test-core EXCLUDE_FROM_ALL ../tools/posix-update-test-core.cpp)
    target_link_libraries(dice-next-update-test-core PRIVATE nlohmann_json::nlohmann_json)
endif()

if(UNIX AND NOT APPLE)
    # Linux: no extra libs needed for inotify (kernel API)
endif()

# ─── Compiler Warnings ───────────────────────────────────────

if(MSVC)
    # /bigobj: main.cpp pulls in many header-only units (drogon + quickjs + all api
    # handlers) and exceeds the default object section limit (C1128).
    target_compile_options(${DICENEXT_CORE_TARGET} PRIVATE /W4 /utf-8 /bigobj)
else()
    target_compile_options(${DICENEXT_CORE_TARGET} PRIVATE -Wall -Wextra -Wpedantic)
endif()

# ─── Install ─────────────────────────────────────────────────
install(TARGETS ${DICENEXT_CORE_TARGET} DESTINATION bin)
if(NOT ANDROID)
    install(PROGRAMS ${DICE_CURL_FILES} DESTINATION bin/lib/curl)
endif()

# ─── Tests ───────────────────────────────────────────────────
include(CTest)
if(BUILD_TESTING)
    add_subdirectory(tests)
endif()

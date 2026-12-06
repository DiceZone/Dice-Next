# Derived from microsoft/vcpkg's brotli port at the project's pinned baseline.
# Keep other dependencies unchanged; only backport the upstream decoder fix.
vcpkg_from_github(
    OUT_SOURCE_PATH SOURCE_PATH
    REPO google/brotli
    REF v${VERSION}
    SHA512 f94542afd2ecd96cc41fd21a805a3da314281ae558c10650f3e6d9ca732b8425bba8fde312823f0a564c7de3993bdaab5b43378edab65ebb798cefb6fd702256
    HEAD_REF master
    PATCHES
        install.patch
        pkgconfig.patch
        block-switch-security.patch
)

# 2026-12-07 macOS（x64-osx，macos-15-intel）上 vcpkg 显示补丁已套用，装出来的
# decode.h 却没有改动，DiceNext 配置时的 Brotli 安全检查因此失败。这里确认源码真的
# 带上了修复；没有就用 patch(1) 再套一次，仍然没有则中止，绝不产出未修复的包。
function(brotli_block_switch_fix_present out)
    file(READ "${SOURCE_PATH}/c/include/brotli/decode.h" header)
    file(READ "${SOURCE_PATH}/c/dec/decode.c" source)
    if(header MATCHES "BLOCK_SWITCH, -17" AND source MATCHES "BROTLI_DECODER_ERROR_FORMAT_BLOCK_SWITCH")
        set(${out} TRUE PARENT_SCOPE)
    else()
        set(${out} FALSE PARENT_SCOPE)
    endif()
endfunction()
brotli_block_switch_fix_present(fixed)
if(NOT fixed)
    message(WARNING "block-switch-security.patch was reported as applied but the sources are unchanged; applying it with patch(1).")
    find_program(PATCH_TOOL patch PATHS "$ENV{ProgramFiles}/Git/usr/bin" REQUIRED)
    execute_process(
        COMMAND "${PATCH_TOOL}" -p1 --forward --input "${CMAKE_CURRENT_LIST_DIR}/block-switch-security.patch"
        WORKING_DIRECTORY "${SOURCE_PATH}"
        OUTPUT_VARIABLE patch_output
        ERROR_VARIABLE patch_output)
    brotli_block_switch_fix_present(fixed)
    if(NOT fixed)
        message(FATAL_ERROR "Could not apply the CVE-2026-111497 fix to Brotli.\n${patch_output}")
    endif()
endif()

vcpkg_cmake_configure(
    SOURCE_PATH "${SOURCE_PATH}"
    OPTIONS -DBROTLI_DISABLE_TESTS=ON
)
vcpkg_cmake_install()
vcpkg_copy_pdbs()
vcpkg_fixup_pkgconfig()
vcpkg_cmake_config_fixup(CONFIG_PATH share/unofficial-brotli PACKAGE_NAME unofficial-brotli)

file(REMOVE_RECURSE "${CURRENT_PACKAGES_DIR}/debug/tools" "${CURRENT_PACKAGES_DIR}/debug/share")
file(REMOVE_RECURSE "${CURRENT_PACKAGES_DIR}/share/man")

if(VCPKG_TARGET_IS_EMSCRIPTEN)
    set(TOOL_SUFFIX ".js")
endif()
vcpkg_copy_tools(TOOL_NAMES "brotli${TOOL_SUFFIX}" SEARCH_DIR "${CURRENT_PACKAGES_DIR}/tools/brotli")
file(INSTALL "${CMAKE_CURRENT_LIST_DIR}/usage" DESTINATION "${CURRENT_PACKAGES_DIR}/share/${PORT}")
vcpkg_install_copyright(FILE_LIST "${SOURCE_PATH}/LICENSE")

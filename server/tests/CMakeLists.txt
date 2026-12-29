cmake_minimum_required(VERSION 3.20)

# ─── Test Executable ──────────────────────────────────────────
# Build: cmake --build build --target dice-next-tests --config Release
# Run:   ./build/tests/Release/dice-next-tests.exe

set(TEST_SOURCES
    # Test framework + test cases
    test_main.cpp
    test_logger.cpp
    test_network_info.cpp
    test_storage_service.cpp
    test_system_info.cpp
    test_runtime_reliability.cpp
    test_bounded_regex.cpp
    test_brotli_security.cpp
    test_script_execution_windows_macros.cpp
    test_startup_guard.cpp
    test_app_host_win.cpp
    test_tray_settings.cpp
    test_webui_legacy.cpp
    test_external_webui_access.cpp
    test_cooldown_manager.cpp
    test_counter_store.cpp
    test_log_usage.cpp
    test_log_preview.cpp
    test_sso_auth.cpp
    test_mcp.cpp
    test_notice_rules.cpp
    test_notice_accounts.cpp
    test_onebot_login_wait.cpp
    test_game_session_list.cpp
    test_image_resources.cpp
    test_image_resource_documents.cpp
    test_image_send.cpp
    test_chat_persistence.cpp
    test_chat_recent.cpp
    test_outgoing_tracker.cpp
    test_diagnostics_bundle.cpp
    test_causal_rule_manager.cpp
    test_help_entry_filter.cpp
    test_help_catalog.cpp
    test_legacy_templates.cpp
    test_lua_event_bridge.cpp
    test_auto_cleanup.cpp
    test_legacy_punish.cpp
    test_config_manager.cpp
    test_bot_info.cpp
    test_message_break.cpp
    test_ai_settings.cpp
    test_knowledge_base.cpp
    test_persona_manager.cpp
    test_i18n_persona.cpp
    test_outcome_replies.cpp
    test_feedback.cpp
    test_template_preview_context.cpp
    test_sample_template.cpp
    test_presentation_style.cpp
    test_card_sheet_format.cpp
    test_rule_pack.cpp
    test_import_v2.cpp
    test_legacy_import_release.cpp
    test_seal_import.cpp
    test_group_account_scoping.cpp
    test_group_lifecycle.cpp
    test_sender_role.cpp
    test_master_delivery.cpp
    test_backup_service.cpp
    test_timezone.cpp
    test_js_plugin_reload.cpp
    test_dice_expression.cpp
    test_dice_engine_concurrency.cpp
    test_coc7r.cpp
    test_expression_fallback.cpp
    test_roll_command_parser.cpp
    test_update_service.cpp
    test_libcurl_http.cpp
    test_posix_update.cpp
    test_check_roll_override.cpp
    test_markdown.cpp
    test_outbound_payload.cpp
    test_heart_debounce.cpp
    test_cloud_cards.cpp
    test_cloud_card_diff.cpp
    test_cloudban.cpp
    test_command_prefix_policy.cpp
    test_command_shortcuts.cpp
    test_me_command.cpp
    test_system_update_command.cpp
    test_playground_reply.cpp
    test_nickname_command.cpp
    test_log_bot_off.cpp
    test_log_nickname.cpp
    test_log_command_info.cpp
    test_reply_manager.cpp
    test_legacy_clock_command.cpp
    test_legacy_command_arguments.cpp
    test_legacy_command_behaviour.cpp
    test_legacy_parity.cpp
    test_other_dice_parity.cpp
    test_legacy_model.cpp
    test_friend_approval_policy.cpp
    test_sensitive_word_filter.cpp
    test_builtin_decks.cpp
    test_qq_media_index.cpp
    test_qq_official_adapter.cpp
    test_qq_official_names.cpp
    test_qq_official_protocol.cpp
    test_qq_official_webhook.cpp
    test_identity_email.cpp
    test_milky_adapter.cpp
    test_adapter_manager_start.cpp
    test_request_event_dedupe.cpp
    test_openopq_runtime.cpp

    # Project source files needed by tests
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/causal/cooldown_manager.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/causal/counter_store.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/causal/causal_rule_manager.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/message/cq_code.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/persona/persona_manager.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/i18n/i18n.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/storage/database.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/config/config_manager.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/common/logger.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/common/hot_reload.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/common/version.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/common/subprocess.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/common/libcurl_http.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/service/update_service.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/service/update_archive.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/service/backup_archive.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/service/openopq_runtime.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/service/network_info_service.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/service/storage_service.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/service/feedback_service.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/service/mcp_service.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/service/cloud_card_service.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/service/live_log_service.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/service/identity_email_service.cpp
    ${VERSION_BUILD_SOURCE}
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/common/markdown.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/common/markdown_md4c.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/i18n/locale_resolver.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/reply/reply_manager.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/reply/reply_matcher.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/dice/dice_expression.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/common/template_preview_context.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/dice/dice_engine.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/character/card_store.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/rule_pack.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/deck/card_deck.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/platform/system_info.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/platform/host_metrics.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/mod/js_plugin_manager.cpp
)

add_executable(dice-next-tests ${TEST_SOURCES})
dicenext_stage_curl(dice-next-tests)
if(NOT WIN32)
    target_link_libraries(dice-next-tests PRIVATE Iconv::Iconv)
endif()
target_compile_definitions(dice-next-tests PRIVATE
    DICE_VERSION_STRING="${PROJECT_VERSION}"
    DICE_PRERELEASE=$<BOOL:${DICENEXT_PRERELEASE}>
)
dicenext_compile_parallelism(dice-next-tests)
dicenext_precompile_headers(dice-next-tests)
add_dependencies(dice-next-tests prepare_version)

# Explicitly set the linker language (needed when sources are outside the dir)
set_target_properties(dice-next-tests PROPERTIES LINKER_LANGUAGE CXX)

target_include_directories(dice-next-tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/..
    ${CMAKE_CURRENT_SOURCE_DIR}/../src
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_BINARY_DIR}/generated
)

# Link against the same dependencies as the main server
target_link_libraries(dice-next-tests PRIVATE
    CURL::libcurl
    dice-secure-random
    OpenSSL::Crypto
    # qq_gateway_socket.h 是 header-only 的 TLS 客户端，直接用 libssl。测试一旦
    # 构造 QQOfficialAdapter，这些符号就会落进测试的目标文件里，和服务端一样需要
    # 显式连 OpenSSL::SSL——靠 Drogon 传递过来在部分三元组上并不成立。
    OpenSSL::SSL
    Drogon::Drogon
    unofficial::brotli::brotlidec
    nlohmann_json::nlohmann_json
    sqlite_orm::sqlite_orm
    spdlog::spdlog
    qjs
    onedice::onedice
    dicescript::dicescript
    dice-md4c
    dice-image-resources
    yaml-cpp::yaml-cpp
    ZLIB::ZLIB
    ${DICE_ZSTD_TARGET}
)

if(WIN32)
    target_link_libraries(dice-next-tests PRIVATE iphlpapi pdh)
elseif(APPLE)
    target_link_libraries(dice-next-tests PRIVATE "-framework IOKit" "-framework CoreFoundation")
endif()

# Keep the real Lua runtime tests in a separate executable: test_import_v2.cpp
# deliberately defines a lightweight LuaPluginManager stub for importer-only tests.
add_executable(dice-next-lua-tests
    test_main.cpp
    test_lua_plugin_compat.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/mod/lua_plugin_manager.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/common/logger.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/common/subprocess.cpp
)
target_include_directories(dice-next-lua-tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/..
    ${CMAKE_CURRENT_SOURCE_DIR}/../src
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${LUA_INCLUDE_DIR}
)
target_link_libraries(dice-next-lua-tests PRIVATE
    dice-image-resources
    qjs
    Drogon::Drogon
    nlohmann_json::nlohmann_json
    spdlog::spdlog
    yaml-cpp::yaml-cpp
    unofficial::sqlite3::sqlite3
    sqlite_orm::sqlite_orm
    ${LUA_LIBRARIES}
)
add_dependencies(dice-next-tests dice-next-lua-tests)
dicenext_compile_parallelism(dice-next-lua-tests)
dicenext_precompile_headers(dice-next-lua-tests)
# MSVC needs /bigobj for large test files with many includes
if(MSVC)
    target_compile_options(dice-next-tests PRIVATE /utf-8 /bigobj)
    target_compile_options(dice-next-lua-tests PRIVATE /utf-8 /bigobj)
else()
    target_compile_options(dice-next-tests PRIVATE -Wall -Wextra -Wpedantic)
    target_compile_options(dice-next-lua-tests PRIVATE -Wall -Wextra -Wpedantic)
endif()

# ─── CTest Integration ───────────────────────────────────────
# Build only on request; this preview has no bot, credentials or database.
add_executable(dice-next-reply-preview EXCLUDE_FROM_ALL
    ${CMAKE_CURRENT_SOURCE_DIR}/../../tools/reply-preview.cpp
    ../src/i18n/i18n.cpp
    ../src/common/markdown.cpp
    ../src/common/markdown_md4c.cpp
    ../src/common/template_preview_context.cpp
    ../src/core/dice/dice_expression.cpp
)
target_include_directories(dice-next-reply-preview PRIVATE ../src)
target_link_libraries(dice-next-reply-preview PRIVATE
    nlohmann_json::nlohmann_json spdlog::spdlog dice-md4c)
if(MSVC)
    target_compile_options(dice-next-reply-preview PRIVATE /utf-8 /bigobj)
endif()

enable_testing()
add_executable(dice-next-image-resource-tests EXCLUDE_FROM_ALL test_main.cpp test_image_resources.cpp)
target_link_libraries(dice-next-image-resource-tests PRIVATE dice-image-resources)
if(MSVC)
    target_compile_options(dice-next-image-resource-tests PRIVATE /utf-8 /bigobj)
endif()
add_test(NAME dice_next_tests COMMAND dice-next-tests)
add_test(NAME dice_next_lua_tests COMMAND dice-next-lua-tests)

# Transport tests run in a separate, loopback-only process, not the real bot.
find_program(DICENEXT_MCP_NODE NAMES node)
option(DICENEXT_MCP_INTEROP "Run official MCP SDK/Inspector HTTPS integration tests" OFF)
if(DICENEXT_MCP_INTEROP AND NOT DICENEXT_MCP_NODE)
    message(FATAL_ERROR "MCP interop tests require Node.js and npm ci in tools/mcp-interop")
endif()
if(DICENEXT_MCP_NODE)
    add_executable(dice-next-mcp-probe EXCLUDE_FROM_ALL
        mcp_http_probe.cpp
        ../src/service/mcp_service.cpp
        ../src/config/config_manager.cpp
        ../src/common/logger.cpp
        ../src/core/dice/dice_expression.cpp
    )
    target_include_directories(dice-next-mcp-probe PRIVATE ../src)
    target_link_libraries(dice-next-mcp-probe PRIVATE dice-secure-random Drogon::Drogon OpenSSL::Crypto
        nlohmann_json::nlohmann_json spdlog::spdlog unofficial::sqlite3::sqlite3)
    if(MSVC)
        target_compile_options(dice-next-mcp-probe PRIVATE /utf-8 /bigobj)
        target_compile_definitions(dice-next-mcp-probe PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
    endif()
    add_dependencies(dice-next-tests dice-next-mcp-probe)
    add_test(NAME dice_next_mcp_http COMMAND ${DICENEXT_MCP_NODE}
        ${CMAKE_CURRENT_SOURCE_DIR}/../../tools/test-mcp-http.mjs $<TARGET_FILE:dice-next-mcp-probe>)
    set_tests_properties(dice_next_mcp_http PROPERTIES TIMEOUT 45)
    if(DICENEXT_MCP_INTEROP)
        if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../../tools/mcp-interop/node_modules/@modelcontextprotocol/inspector/package.json")
            message(FATAL_ERROR "Run npm ci --ignore-scripts in tools/mcp-interop before enabling MCP interop tests")
        endif()
        add_test(NAME dice_next_mcp_interop COMMAND ${DICENEXT_MCP_NODE}
            ${CMAKE_CURRENT_SOURCE_DIR}/../../tools/mcp-interop/test-interop.mjs $<TARGET_FILE:dice-next-mcp-probe>)
        set_tests_properties(dice_next_mcp_interop PROPERTIES TIMEOUT 90)
    endif()
endif()

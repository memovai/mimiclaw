idf_component_register(
    SRCS
        "mimi.c"
        "heuge/heuge.c"
        "heuge/build.c"
        "heuge/search.c"
        "heuge/fit_tool.c"
        "heuge/http.c"
        "heuge/adapter.c"
        "bus/message_bus.c"
        "wifi/wifi_manager.c"
        "channels/telegram/telegram_bot.c"
        "channels/feishu/feishu_bot.c"
        "llm/llm_proxy.c"
        "agent/agent_loop.c"
        "agent/context_builder.c"
        "memory/memory_store.c"
        "memory/profile_store.c"
        "memory/mem_level.c"
        "memory/event_log.c"
        "tools/tool_memory.c"
        "memory/session_mgr.c"
        "gateway/ws_server.c"
        "cli/serial_cli.c"
        "cli/cli_search.c"
        "cli/skill_version.c"
        "cli/offline_skill.c"
        "proxy/http_proxy.c"
        "clock/clock_service.c"
        "cron/cron_service.c"
        "heartbeat/heartbeat.c"
        "tools/tool_registry.c"
        "tools/tool_plan.c"
        "tools/tool_cron.c"
        "tools/tool_web_search.c"
        "tools/tool_get_time.c"
        "tools/tool_files.c"
        "tools/data/dataproc_tools.c"
        "tools/tool_gpio.c"
        "tools/gpio_policy.c"
        "tools/tool_lua.c"
        "tools/lua_mod_gpio.c"
        "tools/lua_mod_tool.c"
        "skills/skill_loader.c"
        "onboard/config_fields.c"
        "onboard/device_pair.c"
        "onboard/wifi_onboard.c"
    INCLUDE_DIRS
        "."
    REQUIRES
        bootloader_support esp_hw_support nvs_flash mbedtls esp_wifi esp_netif esp_http_client esp_http_server
        esp_https_ota esp_event json spiffs console vfs app_update esp-tls
        esp_timer esp_websocket_client esp_driver_gpio lua
)

if(CONFIG_MIMI_BENCHMARK)
    target_sources(${COMPONENT_LIB} PRIVATE "experiment_probe.c")
    target_compile_definitions(${COMPONENT_LIB} PRIVATE MIMI_MEMORY_EXPERIMENTS=1)
else()
    target_sources(${COMPONENT_LIB} PRIVATE "gateway/activity.c")
    target_add_binary_data(${COMPONENT_LIB} "gateway/activity.html" TEXT)
endif()

set(heuge_root "${CMAKE_CURRENT_LIST_DIR}/../heuge")
file(GLOB heuge_sources CONFIGURE_DEPENDS "${heuge_root}/models/*/manifest.json"
     "${heuge_root}/models/*/model.lua")
set(heuge_header "${CMAKE_CURRENT_BINARY_DIR}/heuge_models.inc")
add_custom_command(OUTPUT "${heuge_header}"
    COMMAND "${PYTHON}" "${heuge_root}/pack.py" "${heuge_root}/models" "${heuge_header}"
    DEPENDS "${heuge_root}/pack.py" ${heuge_sources} VERBATIM)
target_sources(${COMPONENT_LIB} PRIVATE "${heuge_header}")
target_include_directories(${COMPONENT_LIB} PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")

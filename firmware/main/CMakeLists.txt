idf_component_register(SRCS "tools.cpp" "web_search.cpp" "maintenance.cpp" "main.cpp" "audio.cpp" "voice.cpp" "network.cpp" "realtime.cpp" "volume.cpp" "diagnostics.cpp"
    EMBED_TXTFILES "speaker.md"
    PRIV_REQUIRES esp_driver_i2c esp_driver_gpio esp_driver_i2s esp_driver_rmt esp_psram spi_flash
                  esp_wifi esp_event esp_netif mbedtls esp_timer nvs_flash esp_partition
                  esp_http_client app_update bootloader_support esp-tls lwip)
if(NOT CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE OR NOT CONFIG_ESP_TLS_PSK_VERIFICATION)
    message(FATAL_ERROR "Use a fresh SDKCONFIG with rollback and ESP-TLS PSK enabled")
endif()
target_compile_options(${COMPONENT_LIB} PRIVATE -std=c++20 -Wall -Wextra -Werror)
option(SPEAKER_TRACE_ASR "Request separately billed input transcription for diagnostic hints" OFF)
option(SPEAKER_WAKE_TEST "Run only local wake detection without networking" OFF)
if(SPEAKER_WAKE_TEST)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE SPEAKER_WAKE_TEST=1)
endif()
if(SPEAKER_TRACE_ASR)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE SPEAKER_TRACE_ASR=1)
endif()

# The factory partition table has no model partition. Keep both models inside
# the OTA application so updating voice never touches XiaoZhi's assets.
idf_component_get_property(sr_dir espressif__esp-sr COMPONENT_DIR)
if(NOT CONFIG_SR_WN_WN9_JARVIS_TTS)
    message(FATAL_ERROR "Jarvis requires CONFIG_SR_WN_WN9_JARVIS_TTS. For an older sdkconfig, use a fresh build directory and SDKCONFIG from sdkconfig.defaults.")
endif()
idf_build_get_property(out BUILD_DIR)
idf_build_get_property(python PYTHON)
set(bundle "${out}/srmodels/srmodels.bin")
add_custom_command(OUTPUT "${bundle}"
    COMMAND "${python}" "${sr_dir}/model/movemodel.py" -d1 "${SDKCONFIG}" -d2 "${sr_dir}" -d3 "${out}"
    DEPENDS "${SDKCONFIG}" "${sr_dir}/model/movemodel.py" "${PROJECT_DIR}/dependencies.lock"
    VERBATIM)
target_add_binary_data(${COMPONENT_LIB} "${bundle}" BINARY ALIGN 16)

idf_component_register(
    SRCS "app_main.c" "bt_init.c" "bt_scan.c" "a2d_source.c" "hfp_ag.c" "wifi_link.c" "audio_fetch.c" "oled_display.c" "app_mode.c" "keys.c" "rec_upload.c" "headset_setup.c" "opus_decode.c"
    INCLUDE_DIRS "."
    REQUIRES bt esp_wifi esp_http_client nvs_flash esp_timer esp_coex esp_lcd driver esp_audio_codec
)

# 把测试 PCM 编进固件，供 flash 数据源对照实验使用（绕过 HTTP/WiFi）
target_add_binary_data(${COMPONENT_TARGET} "test_44100.raw" BINARY)

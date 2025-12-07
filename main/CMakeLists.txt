idf_component_register(
    SRCS "main.c" "app_httpd.c"  # 源文件列表
    INCLUDE_DIRS "."             # 头文件目录
    REQUIRES esp_http_server esp32-camera driver esp_http_client esp_wifi  esp_timer nvs_flash
)

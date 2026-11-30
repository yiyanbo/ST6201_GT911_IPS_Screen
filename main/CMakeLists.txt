# 五层单向依赖（自上而下）：应用层 -> 抽象层 -> 中间层 -> 板级外设层 -> 片上外设层
# 目录即分层，上层只能调用下层接口：
#   application/ : main.c  app_boot  app_ui  app_led  app_menu  app_right_panel  app_settings
#   abstraction/ : ui_layer  ui_drawer  ui_button  lcd_panel  touch_input
#                  gnss_hud  gnss_clock（叠加层组件，建立在 ui_layer 之上）
#   middleware/  : framebuffer  gfx  assets  lcd_text  nmea_parser  heart_layer
#                  radio_service（BLE/WiFi 生命周期 + AP 扫描）  ble_profile（BLE 身份与广播）
#                  wifi_config（凭证 NVS 持久化）
#                  time_service（时间基准/来源优先级/PPS 锁定）  sntp_client（网络授时）
#                  weather_client（Open-Meteo 天气 + Nominatim 反向地理编码）
#                  font_gbk（GBK 点阵字库：flash font 分区 mmap + 查形）
#                  navscreen_server（SoftAP+TCP 收手机整帧，v1 与 WiFi STA 互斥）
#   application/ : main.c  app_boot  app_ui  app_led  app_menu  app_right_panel  app_settings
#                  navscreen_page（推帧显示页：整帧独占模式）
#   board/       : lcd_st6201（+ init_table）  lcd_swspi  gt911
#                  bno055（宏开关，当前不参与编译）  icm42670（当前生效）
#                  gnss_atgm336h  gnss_pps  ws2812  board_pins.h
#   resources/   : 生成的资源头（static const 大数组，只允许 middleware/assets.c 与
#                  相关实现包含，避免 flash 出现多份 255KB 拷贝）
idf_component_register(
    SRCS
        application/main.c
        application/app_boot.c application/app_ui.c application/app_led.c
        application/app_menu.c application/app_right_panel.c application/app_settings.c
        application/navscreen_page.c
        application/tasks_boot.c application/app_lvgl_demo.c
        application/page_main.c
        application/page_drawer_left.c application/page_drawer_right.c
        application/page_settings.c application/page_status.c
        application/page_wifi.c application/page_wifi_pwd.c
        application/page_imu.c application/app_alarm.c application/app_unlock_ui.c
        application/app_ota_ui.c
        application/lcd_page_selftest.c
        abstraction/ui_layer.c abstraction/ui_drawer.c abstraction/ui_button.c
        abstraction/lcd_panel.c abstraction/touch_input.c
        abstraction/lcd_panel_selftest.c
        abstraction/gnss_hud.c abstraction/gnss_clock.c
        abstraction/lvgl_port.c abstraction/lv_theme_app.c
        abstraction/lv_font_gbk.c
        abstraction/ui_router.c
        middleware/framebuffer.c middleware/gfx.c middleware/assets.c
        middleware/lcd_text.c middleware/nmea_parser.c middleware/heart_layer.c
        middleware/radio_service.c middleware/ble_profile.c middleware/wifi_config.c
        middleware/key_provider.c middleware/unlock_service.c middleware/unlock_ble.c
        middleware/ota_service.c
        middleware/assets_store.c
        middleware/time_service.c middleware/sntp_client.c middleware/weather_client.c
        middleware/navscreen_server.c
        middleware/ipc_bus.c
        middleware/font_gbk.c
        middleware/attitude.c
        middleware/geo_fence.c
        middleware/telemetry_service.c
        board/lcd_st6201.c board/lcd_swspi.c board/gt911.c board/bno055.c
        board/icm42670.c board/icm42670_bitbang.c
        board/gnss_atgm336h.c board/gnss_pps.c board/ws2812.c
    INCLUDE_DIRS
        .               # app_config.h / Kconfig.projbuild（编译开关集中地）
        application
        abstraction
        middleware
        board
        resources
    REQUIRES            esp_driver_rmt esp_timer heap esp_driver_spi esp_driver_ledc esp_driver_gpio esp_driver_i2c esp_driver_uart
                        nvs_flash esp_wifi esp_netif esp_event bt lwip
                        esp_http_client mbedtls esp_partition app_update esp_app_format
                        lvgl__lvgl
    PRIV_REQUIRES       # optional, list the private requirements
)

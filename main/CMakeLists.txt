idf_component_register(SRCS "main.c" "led/led.c" "lcd/lcd.c" "lcd/image.c" "lcd/dvp.c" "wifi/wifi.c" "i2s_pcm/audio.c" "esp_xiaozhi_chat_app.c"
                             "esp_xiaozhi_chat_display.c" "camera_preview.c"
                       PRIV_REQUIRES spi_flash
                       INCLUDE_DIRS "."
                       REQUIRES esp_driver_gpio
                       REQUIRES esp_driver_i2c
                       REQUIRES esp_driver_i2s
                       REQUIRES esp_driver_ledc
                       REQUIRES esp_driver_tsens
                       REQUIRES esp_lcd
                       REQUIRES esp_wifi nvs_flash
                       REQUIRES esp_http_server
                       REQUIRES mqtt  esp_netif
                       REQUIRES esp_xiaozhi
                       EMBED_FILES "canon.pcm")

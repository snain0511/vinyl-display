idf_component_register(
                        SRCS  "main.c"
                              "EXIO/TCA9554PWR.c"
                              "LCD_Driver/ST7701S.c"
                              "LCD_Driver/Vinyl_Panel.c"
                              "LVGL_Driver/LVGL_Driver.c"
                              "I2C_Driver/I2C_Driver.c"
                              "PCF85063/PCF85063.c"
                              "QMI8658/QMI8658.c"
                              "SD_Card/SD_MMC.c"
                              "Vinyl_UI/Vinyl_UI.c"
                              # Vinyl_Frames.c — the pre-rendered rotation cache,
                              # superseded by the LovyanGFX record (continuous
                              # angle, no per-step storage). Left on disk, out of
                              # the build, until the new path is signed off on
                              # hardware; delete both files then.
                              "Vinyl_UI/Vinyl_Record.cpp"
                              "Touch_Driver/GT911.c"
                              "Net/Vinyl_Net.c"
                              "Button_Driver/multi_button.c"
                              "Button_Driver/Button_Driver.c"
                              "Buzzer/Buzzer.c"
                              "BAT_Driver/BAT_Driver.c"

                        INCLUDE_DIRS "./EXIO"
                                     "./LCD_Driver"
                                     "./LVGL_Driver"
                                     "./I2C_Driver"
                                     "./PCF85063"
                                     "./QMI8658"
                                     "./SD_Card"
                                     "./Vinyl_UI"
                                     "./Touch_Driver"
                                     "./Net"
                                     "./Buzzer"
                                     "./BAT_Driver"
                                     "./Button_Driver"
                                     "."

                        # Declared explicitly. The demo relied on these arriving
                        # transitively through LVGL_Example.c / Wireless.c, both
                        # of which are no longer built — without this the RGB
                        # panel and WebSocket headers go missing.
                        REQUIRES esp_lcd
                                 esp_driver_gpio
                                 esp_driver_spi
                                 esp_driver_i2c
                                 esp_driver_ledc
                                 esp_timer
                                 esp_wifi
                                 esp_netif
                                 esp_event
                                 esp_http_server
                                 nvs_flash
                                 json
                                 fatfs
                                 esp_driver_sdmmc
                                 sdmmc
                                 esp_adc
                                 spi_flash
                                 lvgl__lvgl
                                 m5stack__m5gfx
                                 espressif__mdns
                        )

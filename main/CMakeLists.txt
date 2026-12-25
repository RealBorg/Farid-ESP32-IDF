idf_component_register(SRCS "main.c" "observations.c" "usb.c" "tracks.c" "track_file.c" "block.c" "power.c" "settings.c" "receiver.c" "clock_service.c" "network.c" "clock_report.c" "ip_client.c" "pages.c" "screen.c" "astro.c" "display.c" "stream.c" "radio.c"
    PRIV_REQUIRES esp_driver_tsens esp_driver_usb_serial_jtag esp_rom esp_partition esp_hw_support vfs esp_adc esp_pm json esp_driver_spi esp_driver_i2c timing esp_driver_uart esp_driver_gpio esp_driver_mcpwm esp_timer
                  esp_wifi esp_event esp_netif nvs_flash esp_psram esp_http_server lwip)

# A full flash installs a fresh filesystem using the selected partition table.
# app-flash deliberately excludes this image and preserves persistent data.
set(empty_tracks "${CMAKE_CURRENT_BINARY_DIR}/empty_tracks")
file(MAKE_DIRECTORY "${empty_tracks}")
littlefs_create_partition_image(tracks "${empty_tracks}" FLASH_IN_PROJECT)

# Generate a UTC identifier at build time, including incremental app builds.
set(version_header "${CMAKE_CURRENT_BINARY_DIR}/farid_version.h")
add_custom_target(farid_timestamp
    COMMAND ${CMAKE_COMMAND} -DOUTPUT=${version_header} -P ${CMAKE_CURRENT_SOURCE_DIR}/timestamp.cmake
    BYPRODUCTS ${version_header}
    VERBATIM)
add_dependencies(${COMPONENT_LIB} farid_timestamp)
target_include_directories(${COMPONENT_LIB} PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")

cmake_minimum_required(VERSION 3.13)

set(PICO_BOARD pico2_w CACHE STRING "Board type")
include(pico_sdk_import.cmake)

project(drainage_logger C CXX ASM)
set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)

pico_sdk_init()

add_executable(drainage_logger
    src/main.cpp
    src/pulse_counter.cpp
    src/rtc_manager.cpp
    src/runtime_config.cpp
    src/serial_cli.cpp
    src/storage.cpp
    src/wifi_manager.cpp
    src/api_client.cpp
    src/logger_service.cpp
)

pico_generate_pio_header(drainage_logger
    ${CMAKE_CURRENT_LIST_DIR}/src/pulse_sampler.pio
)

target_include_directories(drainage_logger PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/include
)

target_compile_options(drainage_logger PRIVATE
    -Wall -Wextra -Werror=return-type
)

target_compile_definitions(drainage_logger PRIVATE
    PICO_STACK_SIZE=0x1000
    PICO_CORE1_STACK_SIZE=0x1000
)

target_link_libraries(drainage_logger
    pico_stdlib
    pico_multicore
    pico_sync
    pico_flash
    pico_aon_timer
    pico_cyw43_arch_lwip_threadsafe_background
    pico_lwip_mbedtls
    pico_mbedtls
    hardware_pio
    hardware_dma
    hardware_gpio
    hardware_i2c
    hardware_watchdog
    hardware_timer
)

pico_enable_stdio_usb(drainage_logger 1)
pico_enable_stdio_uart(drainage_logger 0)
pico_add_extra_outputs(drainage_logger)

add_executable(rtc_pin_finder
    src/rtc_pin_finder_main.cpp
)

target_include_directories(rtc_pin_finder PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/include
)

target_compile_options(rtc_pin_finder PRIVATE
    -Wall -Wextra -Werror=return-type
)

target_compile_definitions(rtc_pin_finder PRIVATE
    PICO_STACK_SIZE=0x1000
)

target_link_libraries(rtc_pin_finder
    pico_stdlib
    hardware_gpio
    hardware_timer
)

pico_enable_stdio_usb(rtc_pin_finder 1)
pico_enable_stdio_uart(rtc_pin_finder 0)
pico_add_extra_outputs(rtc_pin_finder)

add_executable(lysimeter_signal_analyzer
    src/lysimeter_signal_analyzer_main.cpp
    src/signal_analyzer.cpp
    src/pulse_counter.cpp
)

pico_generate_pio_header(lysimeter_signal_analyzer
    ${CMAKE_CURRENT_LIST_DIR}/src/pulse_sampler.pio
)

target_include_directories(lysimeter_signal_analyzer PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/include
)

target_compile_options(lysimeter_signal_analyzer PRIVATE
    -Wall -Wextra -Werror=return-type
)

target_compile_definitions(lysimeter_signal_analyzer PRIVATE
    PICO_STACK_SIZE=0x1000
    PICO_CORE1_STACK_SIZE=0x1000
)

target_link_libraries(lysimeter_signal_analyzer
    pico_stdlib
    pico_multicore
    pico_sync
    pico_flash
    hardware_pio
    hardware_dma
    hardware_gpio
    hardware_timer
)

pico_enable_stdio_usb(lysimeter_signal_analyzer 1)
pico_enable_stdio_uart(lysimeter_signal_analyzer 0)
pico_add_extra_outputs(lysimeter_signal_analyzer)

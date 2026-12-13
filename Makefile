BUILD_DIR  ?= build
TEST_DIR   ?= build-test
PICO_BOARD ?= pico2_w
JOBS       ?= $(shell nproc 2>/dev/null || echo 4)
CXX        ?= g++

.PHONY: all configure build clean flash test

all: build

configure:
	@test -n "$$PICO_SDK_PATH" || (echo "Error: PICO_SDK_PATH is not set" && exit 1)
	cmake -B $(BUILD_DIR) -G Ninja -DPICO_BOARD=$(PICO_BOARD)

build: configure
	cmake --build $(BUILD_DIR) -j$(JOBS)
	@echo "UF2s generated at $(BUILD_DIR)/drainage_logger.uf2, $(BUILD_DIR)/rtc_pin_finder.uf2, and $(BUILD_DIR)/lysimeter_signal_analyzer.uf2"

flash: build
	picotool load -f $(BUILD_DIR)/drainage_logger.uf2

test:
	mkdir -p $(TEST_DIR)
	$(CXX) -std=c++17 -O2 -Wall -Wextra -Werror -DHOST_TEST \
		-Iinclude -Itests/pico_stubs \
		src/pulse_counter.cpp \
		src/signal_analyzer.cpp \
		src/rtc_manager.cpp \
		src/runtime_config.cpp \
		src/serial_cli.cpp \
		src/storage.cpp \
		src/logger_service.cpp \
		tests/host_test.cpp \
		-o $(TEST_DIR)/host_test
	./$(TEST_DIR)/host_test

clean:
	rm -rf $(BUILD_DIR) $(TEST_DIR)

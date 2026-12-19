BUILD_DIR ?= build
BUILD_TYPE ?= Release
HOST ?= 127.0.0.1
PORT ?= 4242
WORLD ?= world.yaml
NAME ?=

.PHONY: all install-deps build run-server run-client run-client-gui test lint clean re

all: build

install-deps:
	@command -v cmake >/dev/null || { echo "Error: cmake is required"; exit 1; }
	@command -v git >/dev/null || { echo "Error: git is required"; exit 1; }
	cmake -S . -B $(BUILD_DIR) -DCMAKE_BUILD_TYPE=$(BUILD_TYPE)

$(BUILD_DIR)/Makefile: CMakeLists.txt
	$(MAKE) install-deps

build: $(BUILD_DIR)/Makefile
	cmake --build $(BUILD_DIR) --parallel

run-server: build
	./$(BUILD_DIR)/bin/tap-server --host $(HOST) --port $(PORT) --world $(WORLD)

run-client: build
	./$(BUILD_DIR)/bin/tap-cli --host $(HOST) --port $(PORT) $(if $(NAME),--name $(NAME))

run-client-gui: build
	./$(BUILD_DIR)/bin/tap-gui --host $(HOST) --port $(PORT) $(if $(NAME),--name $(NAME))

test: build
	ctest --test-dir $(BUILD_DIR) --output-on-failure

lint: $(BUILD_DIR)/Makefile
	cmake --build $(BUILD_DIR) --clean-first --parallel
	@command -v clang-format >/dev/null || { echo "Error: clang-format is required"; exit 1; }
	clang-format --dry-run --Werror common/*.cpp common/*.hpp server/*.cpp server/*.hpp \
		cli/*.cpp gui/*.cpp tests/*.cpp

clean:
	rm -rf $(BUILD_DIR)

re: clean build

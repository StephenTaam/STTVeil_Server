BUILD_DIR ?= build
CMAKE ?= cmake

.PHONY: all configure test clean release sanitize

all: configure
	$(CMAKE) --build $(BUILD_DIR) --parallel

configure:
	$(CMAKE) -S . -B $(BUILD_DIR) -DCMAKE_BUILD_TYPE=Debug -DSTTVEIL_BUILD_TESTS=ON

test: all
	ctest --test-dir $(BUILD_DIR) --output-on-failure

release:
	$(CMAKE) -S . -B $(BUILD_DIR)-release -DCMAKE_BUILD_TYPE=Release -DSTTVEIL_BUILD_TESTS=ON
	$(CMAKE) --build $(BUILD_DIR)-release --parallel
	ctest --test-dir $(BUILD_DIR)-release --output-on-failure

sanitize:
	$(CMAKE) -S . -B $(BUILD_DIR)-sanitize -DCMAKE_BUILD_TYPE=Debug -DSTTVEIL_BUILD_TESTS=ON -DSTTVEIL_BUILD_STTNET_TESTS=OFF -DSTTVEIL_ENABLE_SANITIZERS=ON
	$(CMAKE) --build $(BUILD_DIR)-sanitize --parallel
	ctest --test-dir $(BUILD_DIR)-sanitize --output-on-failure

clean:
	rm -rf $(BUILD_DIR) $(BUILD_DIR)-release $(BUILD_DIR)-sanitize

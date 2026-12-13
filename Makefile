BUILD_DIR ?= build

.PHONY: all clean payloads loader

all:
	cmake -B $(BUILD_DIR)
	cmake --build $(BUILD_DIR)

payloads:
	cmake -B $(BUILD_DIR)
	cmake --build $(BUILD_DIR) --target payloads

loader:
	cmake -B $(BUILD_DIR)
	cmake --build $(BUILD_DIR) --target openc6_loader

clean:
	rm -rf $(BUILD_DIR)

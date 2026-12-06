BUILD ?= build

.PHONY: build test list info xcframework clean

build:
	cmake -S . -B $(BUILD) -DCMAKE_BUILD_TYPE=Release
	cmake --build $(BUILD)

test: build
	ctest --test-dir $(BUILD) --output-on-failure

list: build
	./$(BUILD)/c11-ios-list

info: build
	./$(BUILD)/c11-ios-info

xcframework:
	./scripts/make-xcframework.sh

clean:
	rm -rf $(BUILD)

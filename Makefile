BUILD_DIR ?= build
CMAKE ?= cmake
CTEST ?= ctest
PYTHON ?= python3
JOBS ?= 4

.PHONY: all configure build test bench docs links check clean

all: build

configure:
	$(CMAKE) -S . -B $(BUILD_DIR) -G Ninja \
		-DCMAKE_BUILD_TYPE=RelWithDebInfo \
		-DCHRONOS_BUILD_BENCH=ON

build: configure
	$(CMAKE) --build $(BUILD_DIR) -j $(JOBS)

test: build
	$(CTEST) --test-dir $(BUILD_DIR) --output-on-failure

bench: build
	./$(BUILD_DIR)/chronos_bench

docs:
	mkdocs build --strict

links:
	$(PYTHON) scripts/check_links.py

check: test links docs

clean:
	rm -rf $(BUILD_DIR) site

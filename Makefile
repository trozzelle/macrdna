CC ?= clang
CXX ?= clang++
MACOS_MIN_VERSION ?= 15.0
MACOS_MIN_FLAG := -mmacosx-version-min=$(MACOS_MIN_VERSION)
MACOSX_DEPLOYMENT_TARGET ?= $(MACOS_MIN_VERSION)
export MACOSX_DEPLOYMENT_TARGET

MACRDNA_VERSION ?= 0.1.0
MACRDNA_BUILD_ID := $(shell git describe --always --dirty 2>/dev/null || echo nogit)
BUILD_ID_FLAG := -DMACRDNA_VERSION=\"$(MACRDNA_VERSION)\" -DMACRDNA_BUILD_ID=\"$(MACRDNA_BUILD_ID)\"

MLG_DIR ?= third_party/mac_linuxgpu
LINUX_DIR := $(MLG_DIR)/third_party/linux
MLG_LIB := $(MLG_DIR)/build-macrdna/libmacamgdu-macrdna.a
MLG_INC := $(MLG_DIR)/linuxu/headers
HSA_INC := $(MLG_DIR)/hsa/third_party/hsa/include
HSA_PUB := $(MLG_DIR)/hsa/include
HSA_SRC := $(MLG_DIR)/hsa/src
AMDGPU_INC := $(MLG_DIR)/dext/amdgpu

CFLAGS := $(MACOS_MIN_FLAG) -O2 -g -Wall -Wextra -Werror -std=gnu11 $(BUILD_ID_FLAG) -Isrc -I$(MLG_INC)
CXXFLAGS := $(MACOS_MIN_FLAG) -O2 -g -Wall -Wextra -Werror -std=c++20 $(BUILD_ID_FLAG) -Isrc -I$(MLG_INC) -I$(HSA_INC) -I$(HSA_SRC) -I$(AMDGPU_INC)
LDFLAGS := -framework IOKit -framework CoreFoundation -lpthread

MOD_CFLAGS := $(MACOS_MIN_FLAG) -std=gnu11 -Wall -Wextra -Werror -O2 -g $(BUILD_ID_FLAG) -Isrc

ASAN_DIR := build/asan
ASAN_CFLAGS := $(MACOS_MIN_FLAG) -std=gnu11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer $(BUILD_ID_FLAG) -Isrc
ASAN_CXXFLAGS := $(MACOS_MIN_FLAG) -std=c++20 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer $(BUILD_ID_FLAG) -Isrc

.PHONY: all lib-macrdna clean test test-asan

all: lib-macrdna

$(MLG_DIR)/Makefile:
	@bash scripts/fetch-mac-linuxgpu.sh

$(MLG_LIB): $(MLG_DIR)/Makefile mk/macrdna_lib.mk
	@if [ ! -d "$(LINUX_DIR)/drivers/gpu/drm/amd" ]; then \
		bash $(MLG_DIR)/scripts/bootstrap.sh; \
	fi
	$(MAKE) -C $(MLG_DIR) -f ../../mk/macrdna_lib.mk MACOS_MIN_VERSION=$(MACOS_MIN_VERSION) -j $$(sysctl -n hw.ncpu) lib-macrdna

lib-macrdna: $(MLG_LIB)

build/macrdna_slab_pool.o: src/macrdna_slab_pool.c src/macrdna_slab_pool.h
	@mkdir -p build
	$(CC) $(MOD_CFLAGS) -c src/macrdna_slab_pool.c -o $@

build/macrdna_bar_trap.o: src/macrdna_bar_trap.c src/macrdna_bar_trap.h
	@mkdir -p build
	$(CC) $(MOD_CFLAGS) -c src/macrdna_bar_trap.c -o $@

build/macrdna_firmware.o: src/macrdna_firmware.c src/macrdna_firmware.h
	@mkdir -p build
	$(CC) $(MOD_CFLAGS) -c src/macrdna_firmware.c -o $@

build/macrdna_kfd_sysfs.o: src/macrdna_kfd_sysfs.c src/macrdna_kfd_sysfs.h src/macrdna_wire.h
	@mkdir -p build
	$(CC) $(MOD_CFLAGS) -c src/macrdna_kfd_sysfs.c -o $@

build/macrdna_wire.o: src/macrdna_wire.c src/macrdna_wire.h
	@mkdir -p build
	$(CC) $(MOD_CFLAGS) -c src/macrdna_wire.c -o $@

build/tinygpu_select.o: src/tinygpu_select.c src/tinygpu_select.h
	@mkdir -p build
	$(CC) $(MOD_CFLAGS) -c src/tinygpu_select.c -o $@

build/tinygpu_bridge.o: src/tinygpu_bridge.c src/tinygpu_bridge.h src/tinygpu_select.h src/macrdna_slab_pool.h src/macrdna_bar_trap.h
	@mkdir -p build
	$(CC) $(CFLAGS) -c src/tinygpu_bridge.c -o $@

$(ASAN_DIR)/test_macrdna_slab_pool: tests/test_macrdna_slab_pool.c src/macrdna_slab_pool.c src/macrdna_slab_pool.h
	@mkdir -p $(ASAN_DIR)
	$(CC) $(ASAN_CFLAGS) tests/test_macrdna_slab_pool.c src/macrdna_slab_pool.c -lpthread -o $@

$(ASAN_DIR)/test_macrdna_bar_trap: tests/test_macrdna_bar_trap.c src/macrdna_bar_trap.c src/macrdna_bar_trap.h
	@mkdir -p $(ASAN_DIR)
	$(CC) $(ASAN_CFLAGS) tests/test_macrdna_bar_trap.c src/macrdna_bar_trap.c -lpthread -o $@

$(ASAN_DIR)/test_macrdna_firmware: tests/test_macrdna_firmware.c src/macrdna_firmware.c src/macrdna_firmware.h
	@mkdir -p $(ASAN_DIR)
	$(CC) $(ASAN_CFLAGS) tests/test_macrdna_firmware.c src/macrdna_firmware.c -o $@

$(ASAN_DIR)/test_macrdna_kfd_sysfs: tests/test_macrdna_kfd_sysfs.c src/macrdna_kfd_sysfs.c src/macrdna_kfd_sysfs.h src/macrdna_wire.h
	@mkdir -p $(ASAN_DIR)
	$(CC) $(ASAN_CFLAGS) tests/test_macrdna_kfd_sysfs.c src/macrdna_kfd_sysfs.c -o $@

$(ASAN_DIR)/test_macrdna_wire: tests/test_macrdna_wire.c src/macrdna_wire.c src/macrdna_wire.h
	@mkdir -p $(ASAN_DIR)
	$(CC) $(ASAN_CFLAGS) tests/test_macrdna_wire.c src/macrdna_wire.c -lpthread -o $@

$(ASAN_DIR)/test_tinygpu_bridge_select: tests/test_tinygpu_bridge_select.c src/tinygpu_select.c src/tinygpu_select.h
	@mkdir -p $(ASAN_DIR)
	$(CC) $(ASAN_CFLAGS) tests/test_tinygpu_bridge_select.c src/tinygpu_select.c -lpthread -o $@

ASAN_TEST_BINS := \
	$(ASAN_DIR)/test_macrdna_slab_pool \
	$(ASAN_DIR)/test_macrdna_bar_trap \
	$(ASAN_DIR)/test_macrdna_firmware \
	$(ASAN_DIR)/test_macrdna_kfd_sysfs \
	$(ASAN_DIR)/test_macrdna_wire \
	$(ASAN_DIR)/test_tinygpu_bridge_select

test-asan: $(ASAN_TEST_BINS)
	@for bin in $(ASAN_TEST_BINS); do \
		echo "==> $$bin"; \
		./$$bin; \
	done

test: test-asan

clean:
	rm -rf build

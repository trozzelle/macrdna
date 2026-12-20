CC ?= clang
CXX ?= clang++
MACOS_MIN_VERSION ?= 15.0
MACOS_MIN_FLAG := -mmacosx-version-min=$(MACOS_MIN_VERSION)
MACOS_HEADERPAD_FLAG := -Wl,-headerpad_max_install_names
MACOSX_DEPLOYMENT_TARGET ?= $(MACOS_MIN_VERSION)
export MACOSX_DEPLOYMENT_TARGET

MACRDNA_GIT_VERSION := $(shell git describe --tags --always 2>/dev/null | sed -E 's/^v([0-9])/\1/')
_MACRDNA_DEFAULT_VERSION := $(if $(MACRDNA_GIT_VERSION),$(MACRDNA_GIT_VERSION),0.1.0-dev)
_MACRDNA_DEFAULT_BUILD_ID := $(shell git describe --always --dirty 2>/dev/null || echo nogit)
ifeq ($(origin MACRDNA_VERSION),undefined)
MACRDNA_VERSION := $(_MACRDNA_DEFAULT_VERSION)
endif
ifeq ($(origin MACRDNA_BUILD_ID),undefined)
MACRDNA_BUILD_ID := $(_MACRDNA_DEFAULT_BUILD_ID)
endif

_MACRDNA_VER_OK_CHARS := 0 1 2 3 4 5 6 7 8 9 a b c d e f g h i j k l m n o p q r s t u v w x y z A B C D E F G H I J K L M N O P Q R S T U V W X Y Z . _ + -
_MACRDNA_COMMA := ,
# Pure-Make recursive allowlist stripper (no $(eval), no shell invocation).
_macrdna_strip_ok = $(if $(2),$(call _macrdna_strip_ok,$(subst $(firstword $(2)),,$(1)),$(wordlist 2,$(words $(2)),$(2))),$(1))
define _macrdna_validate_token
$(if $(findstring $$,$(value $(1)))$(findstring $(_MACRDNA_COMMA),$(value $(1))),$(error Invalid $(1): allowed characters are [0-9A-Za-z._+-]))$(if $(filter 1,$(words $($(1)))),,$(error Invalid $(1): must be a single non-empty token))$(if $(subst $(strip $($(1))),,$($(1))),$(error Invalid $(1): whitespace and newlines are not allowed))$(if $(call _macrdna_strip_ok,$($(1)),$(_MACRDNA_VER_OK_CHARS)),$(error Invalid $(1) '$($(1))': allowed characters are [0-9A-Za-z._+-]))
endef
$(strip $(call _macrdna_validate_token,MACRDNA_VERSION))
$(strip $(call _macrdna_validate_token,MACRDNA_BUILD_ID))

BUILD_ID_FLAG := -DMACRDNA_VERSION=\"$(MACRDNA_VERSION)\" -DMACRDNA_VERSION_STRING=\"$(MACRDNA_VERSION)\" -DMACRDNA_BUILD_ID=\"$(MACRDNA_BUILD_ID)\"
MACRDNA_VERSION_STAMP := build/version.stamp

MLG_DIR ?= third_party/mac_linuxgpu
MLG_PATCHES := $(sort $(wildcard patches/mac_linuxgpu/*.patch))
MLG_STAGE_DIR := build/mac_linuxgpu-src
MLG_BUILD_DIR := $(if $(MLG_PATCHES),$(MLG_STAGE_DIR),$(MLG_DIR))
LINUX_DIR := $(MLG_DIR)/third_party/linux
MLG_LIB := $(MLG_BUILD_DIR)/build-macrdna/libmacamgdu-macrdna.a
MLG_LINUX_READY := $(MLG_DIR)/build-macrdna/.mlg-linux-ready
MLG_STAGE_READY := $(MLG_STAGE_DIR)/.patch-stamp
MLG_INC := $(MLG_BUILD_DIR)/linuxu/headers
HSA_INC := $(MLG_DIR)/hsa/third_party/hsa/include
HSA_PUB := $(MLG_DIR)/hsa/include
HSA_SRC := $(MLG_DIR)/hsa/src
AMDGPU_INC := $(MLG_DIR)/dext/amdgpu

DEPFLAGS := -MMD -MP
STRICT_C_WARN := -Wall -Wextra -Werror -Wshadow -Wformat=2 -Wstrict-prototypes -Wundef
STRICT_CXX_WARN := -Wall -Wextra -Werror -Wshadow -Wformat=2 -Wundef

CFLAGS := $(MACOS_MIN_FLAG) -O2 -g $(STRICT_C_WARN) -std=gnu11 -Isrc -I$(MLG_INC)
CXXFLAGS := $(MACOS_MIN_FLAG) -O2 -g $(STRICT_CXX_WARN) -std=c++20 -Isrc -I$(MLG_INC) -I$(HSA_INC) -I$(HSA_SRC) -I$(AMDGPU_INC)
LDFLAGS := -framework IOKit -framework CoreFoundation -lpthread

MOD_CFLAGS := $(MACOS_MIN_FLAG) -std=gnu11 $(STRICT_C_WARN) -O2 -g -Isrc
# libhsa-runtime64.dylib backed by macrdnad (zero-SIP)
HSA_OUT_DIR := build/hsa
HSA_OBJ_DIR := build/hsa/obj
HSA_DYLIB := $(HSA_OUT_DIR)/libhsa-runtime64.0.1.0.dylib
HSA_RT_SRCS := \
	runtime.cpp gpu_signals.cpp gpu_signal_service.cpp memory.cpp \
	bar_writes.cpp queues.cpp power.cpp device_init.cpp isa.cpp \
	isa_target.cpp signal_kernels.cpp code_object.cpp code_heap.cpp \
	executable.cpp virtual_memory.cpp host_services.cpp host_window.cpp \
	allocation_census.cpp ipc_memory.cpp ipc_signal.cpp \
	platform_extensions.cpp transport_fake.cpp
HSA_RT_OBJS := $(addprefix $(HSA_OBJ_DIR)/,$(HSA_RT_SRCS:.cpp=.o)) \
	$(HSA_OBJ_DIR)/transport_macrdna.o \
	$(HSA_OBJ_DIR)/macrdna_wire.o \
	$(HSA_OBJ_DIR)/macrdna_bar_trap.o
# Xcode 16.x libc++ gates C++20 std::stop_token behind -fexperimental-library.
HSA_STOP_TOKEN_FLAG = $(shell printf '\043include <stop_token>\nstd::stop_token t;\n' | $(CXX) $(MACOS_MIN_FLAG) -std=c++20 -x c++ -fsyntax-only - >/dev/null 2>&1 || printf -- '-fexperimental-library')
HSA_RT_CXXFLAGS := $(MACOS_MIN_FLAG) -std=c++20 -O2 -g -fPIC -fvisibility=hidden -fvisibility-inlines-hidden \
	-Wall -Wextra -Werror -DHSA_EXPORT \
	-Isrc -I$(HSA_PUB) -I$(HSA_INC) -I$(HSA_SRC) -I$(MLG_DIR)/host -I$(MLG_DIR)/dext/sources
HSA_RT_CFLAGS := $(MACOS_MIN_FLAG) -std=gnu11 -O2 -g -fPIC -fvisibility=hidden $(STRICT_C_WARN) -Isrc

# libmlg_drm + libdrm_mlg backed by macrdnad (zero-SIP)
LIBDRM_MLG := build/libdrm-mlg
MLG_DRM_OBJ_DIR := build/libmlg_drm
MLG_DRM_CFLAGS := $(MACOS_MIN_FLAG) -std=gnu11 -Wall -Wextra -Werror -O2 -g -fPIC -DMLG_LX_CLIENT_BUILD \
	-Isrc \
	-I$(MLG_BUILD_DIR)/host \
	-I$(MLG_BUILD_DIR)/libmlg_drm/include \
	-I$(MLG_BUILD_DIR)/libmlg_drm/compat \
	-I$(MLG_BUILD_DIR)/libmlg_drm/src \
	-I$(LINUX_DIR)/include/uapi \
	-idirafter $(MLG_INC)


MLG_DRM_OBJS := \
	$(MLG_DRM_OBJ_DIR)/mlg_drm.o \
	$(MLG_DRM_OBJ_DIR)/mlg_transport_macrdna.o \
	$(MLG_DRM_OBJ_DIR)/macrdna_wire.o \
	$(MLG_DRM_OBJ_DIR)/macrdna_bar_trap.o \
	$(MLG_DRM_OBJ_DIR)/macrdna_kfd_sysfs.o \
	$(MLG_DRM_OBJ_DIR)/lx_frame.o \
	$(MLG_DRM_OBJ_DIR)/lx_describe.o

LIBDRM_MLG_SRCS := \
	$(MLG_BUILD_DIR)/libmlg_drm/libdrm/src/amdgpu.c \
	$(MLG_BUILD_DIR)/libmlg_drm/libdrm/src/drm_file.c \
	$(MLG_BUILD_DIR)/libmlg_drm/libdrm/src/drm_mlg_display.c \
	$(MLG_BUILD_DIR)/libmlg_drm/libdrm/src/drm_sync.c \
	$(MLG_BUILD_DIR)/libmlg_drm/libdrm/src/xf86drm.c \
	$(MLG_BUILD_DIR)/libmlg_drm/libdrm/src/xf86drmMode.c
LIBDRM_MLG_OBJS := $(addprefix $(LIBDRM_MLG)/obj/,$(notdir $(LIBDRM_MLG_SRCS:.c=.o)))

# Files populated by scripts/fetch-mac-linuxgpu.sh and mac_linuxgpu/scripts/bootstrap.sh
# so cold-checkout parallel builds resolve prerequisites before third_party/mac_linuxgpu exists.
MLG_FETCHED_SRCS := \
	$(addprefix $(HSA_SRC)/,$(HSA_RT_SRCS)) \
	$(MLG_DIR)/libmlg_drm/src/mlg_drm.c \
	$(MLG_DIR)/linuxu/src/amdgpu-rt/lx_frame.c \
	$(MLG_DIR)/linuxu/src/amdgpu-rt/lx_describe.c \
	$(MLG_DIR)/linuxu/headers/rt/lx_abi.h \
	$(MLG_DIR)/libmlg_drm/compat/linux/ioctl.h \
	$(MLG_DIR)/libmlg_drm/compat/linux/types.h \
	$(MLG_DIR)/libmlg_drm/compat/asm/ioctl.h \
	$(addprefix $(MLG_DIR)/libmlg_drm/libdrm/src/,amdgpu.c drm_file.c drm_mlg_display.c drm_sync.c xf86drm.c xf86drmMode.c)
MLG_LINUX_UAPI_SRCS := \
	$(addprefix $(LINUX_DIR)/include/uapi/drm/,drm.h drm_mode.h drm_fourcc.h amdgpu_drm.h) \
	$(addprefix $(LINUX_DIR)/include/uapi/linux/,kfd_ioctl.h kfd_sysfs.h sync_file.h bits.h const.h)
LIBDRM_MLG_UAPI := drm.h drm_mode.h drm_fourcc.h amdgpu_drm.h
LIBDRM_MLG_VERSION := 2.4.133
MACRDNA_UAPI_DIR := $(LIBDRM_MLG)/include/macrdna-uapi
MACRDNA_UAPI_HEADERS := \
	$(addprefix $(MACRDNA_UAPI_DIR)/drm/,$(LIBDRM_MLG_UAPI)) \
	$(addprefix $(MACRDNA_UAPI_DIR)/linux/,kfd_ioctl.h kfd_sysfs.h sync_file.h bits.h const.h ioctl.h types.h) \
	$(MACRDNA_UAPI_DIR)/asm/ioctl.h
LIBDRM_MLG_HEADERS := \
	$(addprefix $(LIBDRM_MLG)/include/libdrm/,$(LIBDRM_MLG_UAPI) linux/bits.h linux/const.h) \
	$(LIBDRM_MLG)/include/rt/lx_abi.h \
	$(MACRDNA_UAPI_HEADERS)

LIBDRM_MLG_CFLAGS := $(MACOS_MIN_FLAG) -std=c11 -Wall -Wextra -Werror -O2 -g -fPIC \
	-I$(MLG_BUILD_DIR)/libmlg_drm/libdrm/include \
	-I$(MLG_BUILD_DIR)/libmlg_drm/libdrm/src \
	-I$(MLG_BUILD_DIR)/libmlg_drm/include \
	-I$(LIBDRM_MLG)/include/libdrm \
	-I$(LIBDRM_MLG)/include

# libmacrdna_metal.dylib (zero-copy Metal <-> AMD DART slab fabric; Metal + Foundation only)
METAL_OUT_DIR := build/metal
METAL_DYLIB := $(METAL_OUT_DIR)/libmacrdna_metal.dylib

# libmacrdna_wsi_metal.dylib (zero-copy CAMetalLayer presenter over libmacrdna_metal)
WSI_METAL_OUT_DIR := build/wsi-metal
WSI_METAL_DYLIB := $(WSI_METAL_OUT_DIR)/libmacrdna_wsi_metal.dylib
WSI_METAL_SRC_DIR := src/wsi_metal
WSI_METAL_FRAMEWORKS := -framework Metal -framework QuartzCore -framework Foundation

# Offline ASan test build settings
ASAN_DIR := build/asan
ASAN_CFLAGS := $(MACOS_MIN_FLAG) -std=gnu11 $(STRICT_C_WARN) -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer -Isrc
ASAN_CXXFLAGS := $(MACOS_MIN_FLAG) -std=c++20 $(STRICT_CXX_WARN) -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer -Isrc
ASAN_METAL_DYLIB := $(ASAN_DIR)/libmacrdna_metal.dylib
ASAN_WSI_METAL_DYLIB := $(ASAN_DIR)/libmacrdna_wsi_metal.dylib

.PHONY: FORCE all lib-macrdna macrdna macrdnad macrdna-probe macrdna-stat libmlg-drm libdrm-mlg hsa metal wsi-metal display-agent \
	libdrm-mlg-x86_64 metal-x86_64 wsi-metal-x86_64 test-wire-abi-cross-arch test-client-x86_64 test-mirror-x86_64 hip rocm-sysroot radv radv-universal firmware \
	install dist test-drm test-kfd-lx test-hsa test-hip test-metal-dual test-macrdna-install test test-asan test-asan-bins coverage fuzz \
	lint lint-sh lint-py lint-ci lint-docs format format-check clean

all: macrdna macrdnad macrdna-probe macrdna-stat libdrm-mlg metal display-agent

$(MLG_DIR)/Makefile:
	@bash scripts/fetch-mac-linuxgpu.sh

$(MLG_LINUX_READY): $(MLG_DIR)/Makefile
	@mkdir -p $(dir $@)
	@if [ ! -d "$(LINUX_DIR)/drivers/gpu/drm/amd" ]; then \
		bash $(MLG_DIR)/scripts/bootstrap.sh; \
	fi
	@touch $@

$(MLG_FETCHED_SRCS): | $(MLG_DIR)/Makefile
	@test -f $@

$(MLG_LINUX_UAPI_SRCS): | $(MLG_LINUX_READY)
	@test -f $@

$(MLG_STAGE_READY): $(MLG_LINUX_READY) $(MLG_PATCHES) scripts/stage-mac-linuxgpu.sh FORCE
	@bash scripts/stage-mac-linuxgpu.sh "$(MLG_DIR)" "$(MLG_STAGE_DIR)" patches/mac_linuxgpu

ifneq ($(MLG_PATCHES),)
MLG_STAGED_SRCS := \
	$(MLG_STAGE_DIR)/libmlg_drm/src/mlg_drm.c \
	$(MLG_STAGE_DIR)/libmlg_drm/include/mlg_drm.h \
	$(MLG_STAGE_DIR)/libmlg_drm/src/mlg_transport.h \
	$(MLG_STAGE_DIR)/linuxu/src/amdgpu-rt/lx_frame.c \
	$(MLG_STAGE_DIR)/linuxu/src/amdgpu-rt/lx_describe.c \
	$(MLG_STAGE_DIR)/linuxu/headers/rt/lx_abi.h \
	$(MLG_STAGE_DIR)/linuxu/headers/rt/lx_files.h \
	$(MLG_STAGE_DIR)/libmlg_drm/compat/mlg_uapi.h \
	$(MLG_STAGE_DIR)/libmlg_drm/compat/linux/ioctl.h \
	$(MLG_STAGE_DIR)/libmlg_drm/compat/linux/types.h \
	$(MLG_STAGE_DIR)/libmlg_drm/compat/asm/ioctl.h \
	$(LIBDRM_MLG_SRCS) \
	$(addprefix $(MLG_STAGE_DIR)/libmlg_drm/libdrm/include/,xf86drm.h xf86drmMode.h libsync.h amdgpu.h)
$(MLG_STAGED_SRCS): $(MLG_STAGE_READY)
	@test -f $@
endif

$(MLG_LIB): $(MLG_DIR)/Makefile mk/macrdna_lib.mk $(if $(MLG_PATCHES),$(MLG_STAGE_READY),) | $(MLG_LINUX_READY)
	$(MAKE) -C $(MLG_BUILD_DIR) -f $(abspath mk/macrdna_lib.mk) CC="$(CC)" MACOS_MIN_VERSION=$(MACOS_MIN_VERSION) $(if $(filter -j%,$(MAKEFLAGS))$(findstring --jobserver,$(MAKEFLAGS)),,-j $$(sysctl -n hw.ncpu)) lib-macrdna

$(MACRDNA_VERSION_STAMP): FORCE
	@mkdir -p $(dir $@)
	@if ! printf '%s\n%s\n' '$(MACRDNA_VERSION)' '$(MACRDNA_BUILD_ID)' | cmp -s - $@ 2>/dev/null; then \
		max_m=0; \
		for f in $@ build/macrdnad.o build/macrdnad $(CLI_OBJ_DIR)/macrdna_main.o $(CLI_OBJ_DIR)/macrdna_paths.o build/macrdna $(ASAN_DIR)/cli_macrdna_paths.o $(ASAN_DIR)/test_macrdna_cli $(ASAN_DIR)/test_macrdna_gpu_cli $(ASAN_DIR)/test_macrdna_power_cli; do \
			if [ -e "$$f" ]; then \
				m=$$(/usr/bin/stat -f %m "$$f" 2>/dev/null || echo 0); \
				[ "$$m" -gt "$$max_m" ] && max_m=$$m; \
			fi; \
		done; \
		n=0; \
		while [ "$$n" -lt 15 ] && [ "$$(date +%s)" -le "$$max_m" ]; do \
			sleep 0.1; \
			n=$$((n + 1)); \
		done; \
		printf '%s\n%s\n' '$(MACRDNA_VERSION)' '$(MACRDNA_BUILD_ID)' > $@; \
	fi
lib-macrdna: $(MLG_LIB)
macrdnad: build/macrdnad
macrdna-probe: build/macrdna-probe
macrdna-stat: build/macrdna-stat
macrdna: build/macrdna

install:
	@bash scripts/install-prefix.sh

dist:
	@bash scripts/install-prefix.sh --dist-dir build/dist
rocm-sysroot:
	@bash scripts/fetch-rocm-sysroot.sh

hip: libdrm-mlg
	@bash scripts/build-hip.sh

radv: libdrm-mlg metal wsi-metal
	@bash scripts/build-radv.sh

radv-universal: libdrm-mlg metal wsi-metal libdrm-mlg-x86_64 metal-x86_64 wsi-metal-x86_64
	@bash scripts/build-radv.sh --universal

firmware:
	@bash scripts/fetch-firmware.sh --locked
libmlg-drm: $(MLG_DRM_OBJ_DIR)/libmlg_drm.dylib
libdrm-mlg: $(LIBDRM_MLG)/lib/libdrm_mlg.dylib
hsa: $(HSA_DYLIB)
metal: $(METAL_DYLIB)
wsi-metal: $(WSI_METAL_DYLIB)
libdrm-mlg-x86_64: | $(MLG_LINUX_READY) $(if $(MLG_PATCHES),$(MLG_STAGE_READY),)
	@$(MAKE) CC="$(CC) -arch x86_64" CXX="$(CXX) -arch x86_64" \
		LIBDRM_MLG=build/x86_64/libdrm-mlg MLG_DRM_OBJ_DIR=build/x86_64/libmlg_drm libdrm-mlg
metal-x86_64:
	@$(MAKE) CC="$(CC) -arch x86_64" CXX="$(CXX) -arch x86_64" \
		METAL_OUT_DIR=build/x86_64/metal metal
wsi-metal-x86_64: metal-x86_64
	@$(MAKE) CC="$(CC) -arch x86_64" CXX="$(CXX) -arch x86_64" \
		METAL_OUT_DIR=build/x86_64/metal WSI_METAL_OUT_DIR=build/x86_64/wsi-metal wsi-metal

# Wire v2, Linux-file RPC and Linux UAPI layouts are pinned with compile-time asserts, so building the
# test for both architectures proves they match even where Rosetta 2 cannot run the x86_64 binary. The UAPI
# headers come from the fetched mac_linuxgpu tree, the ones libmlg_drm builds against.
WIRE_ABI_CFLAGS := $(MACOS_MIN_FLAG) -std=gnu11 -Wall -Wextra -Werror -Isrc \
	-I$(MLG_BUILD_DIR)/libmlg_drm/compat -I$(LINUX_DIR)/include/uapi -idirafter $(MLG_INC)

test-wire-abi-cross-arch: tests/test_macrdna_wire_abi.c src/macrdna_wire.h | $(MLG_LINUX_READY) $(if $(MLG_PATCHES),$(MLG_STAGE_READY),)
	@mkdir -p build/abi
	$(CC) -arch arm64 $(WIRE_ABI_CFLAGS) tests/test_macrdna_wire_abi.c -o build/abi/wire_abi_arm64
	$(CC) -arch x86_64 $(WIRE_ABI_CFLAGS) tests/test_macrdna_wire_abi.c -o build/abi/wire_abi_x86_64
	./build/abi/wire_abi_arm64 > build/abi/arm64.txt
	@if arch -x86_64 /usr/bin/true >/dev/null 2>&1; then \
		./build/abi/wire_abi_x86_64 > build/abi/x86_64.txt && \
		diff -u build/abi/arm64.txt build/abi/x86_64.txt && \
		echo "PASS: test-wire-abi-cross-arch (arm64 == x86_64)"; \
	else \
		echo "SKIP: Rosetta 2 unavailable; compile-time static_asserts verified both arches"; \
	fi
display-agent: build/macrdna-display-agent
test-drm: build/test_macrdna_drm
test-kfd-lx: build/test_macrdna_kfd_lx
test-hsa: build/test_macrdna_hsa
test-hip: build/test_macrdna_hip
test-metal-dual: build/test_macrdna_metal_dual

# Core object rules
build/macrdna_slab_pool.o: src/macrdna_slab_pool.c src/macrdna_slab_pool.h
	@mkdir -p build
	$(CC) $(MOD_CFLAGS) $(DEPFLAGS) -c src/macrdna_slab_pool.c -o $@

build/macrdna_bar_trap.o: src/macrdna_bar_trap.c src/macrdna_bar_trap.h
	@mkdir -p build
	$(CC) $(MOD_CFLAGS) $(DEPFLAGS) -c src/macrdna_bar_trap.c -o $@

build/macrdna_firmware.o: src/macrdna_firmware.c src/macrdna_firmware.h
	@mkdir -p build
	$(CC) $(MOD_CFLAGS) $(DEPFLAGS) -c src/macrdna_firmware.c -o $@

build/macrdna_kfd_sysfs.o: src/macrdna_kfd_sysfs.c src/macrdna_kfd_sysfs.h src/macrdna_wire.h
	@mkdir -p build
	$(CC) $(MOD_CFLAGS) $(DEPFLAGS) -c src/macrdna_kfd_sysfs.c -o $@

build/macrdna_wire.o: src/macrdna_wire.c src/macrdna_wire.h src/macrdna_client_page.h
	@mkdir -p build
	$(CC) $(MOD_CFLAGS) $(DEPFLAGS) -c src/macrdna_wire.c -o $@

build/tinygpu_select.o: src/tinygpu_select.c src/tinygpu_select.h
	@mkdir -p build
	$(CC) $(MOD_CFLAGS) $(DEPFLAGS) -c src/tinygpu_select.c -o $@

build/tinygpu_bridge.o: src/tinygpu_bridge.c src/tinygpu_bridge.h src/tinygpu_select.h src/macrdna_slab_pool.h src/macrdna_bar_trap.h | $(MLG_DIR)/Makefile $(if $(MLG_PATCHES),$(MLG_STAGE_READY),)
	@mkdir -p build
	$(CC) $(CFLAGS) $(DEPFLAGS) -c src/tinygpu_bridge.c -o $@

build/macrdna_recovery_gate.o: src/macrdna_recovery_gate.c src/macrdna_recovery_gate.h
	@mkdir -p build
	$(CC) $(MOD_CFLAGS) $(DEPFLAGS) -c src/macrdna_recovery_gate.c -o $@

build/macrdna_gpu_host.o: src/macrdna_gpu_host.c src/macrdna_gpu_host.h src/macrdna_firmware.h src/macrdna_recovery_gate.h src/tinygpu_bridge.h | $(MLG_DIR)/Makefile $(if $(MLG_PATCHES),$(MLG_STAGE_READY),)
	@mkdir -p build
	$(CC) $(CFLAGS) $(DEPFLAGS) -c src/macrdna_gpu_host.c -o $@

build/macrdna_power_config.o: src/macrdna_power_config.c src/macrdna_power_config.h src/macrdna_wire.h
	@mkdir -p build
	$(CC) $(MOD_CFLAGS) $(DEPFLAGS) -c src/macrdna_power_config.c -o $@

build/macrdna_mirror_arm64.o: src/macrdna_mirror.c src/macrdna_mirror.h
	@mkdir -p build
	$(CC) -arch arm64 $(MOD_CFLAGS) -fPIC $(DEPFLAGS) -c src/macrdna_mirror.c -o $@

build/macrdna_mirror_x86_64.o: src/macrdna_mirror.c src/macrdna_mirror.h
	@mkdir -p build
	$(CC) -arch x86_64 $(MOD_CFLAGS) -fPIC $(DEPFLAGS) -c src/macrdna_mirror.c -o $@

build/libmacrdna_mirror.a: build/macrdna_mirror_arm64.o build/macrdna_mirror_x86_64.o
	@mkdir -p build
	@rm -f build/libmacrdna_mirror_arm64.a build/libmacrdna_mirror_x86_64.a $@
	ar rcs build/libmacrdna_mirror_arm64.a build/macrdna_mirror_arm64.o
	ar rcs build/libmacrdna_mirror_x86_64.a build/macrdna_mirror_x86_64.o
	lipo -create build/libmacrdna_mirror_arm64.a build/libmacrdna_mirror_x86_64.a -output $@
	@rm -f build/libmacrdna_mirror_arm64.a build/libmacrdna_mirror_x86_64.a

build/macrdnad_power.o: src/macrdnad_power.c src/macrdnad_power.h src/macrdna_power_config.h src/macrdna_wire.h
	@mkdir -p build
	$(CC) $(MOD_CFLAGS) $(DEPFLAGS) -c src/macrdnad_power.c -o $@

build/macrdnad_power_hw.o: src/macrdnad_power_hw.c src/macrdnad_power.h src/macrdna_wire.h
	@mkdir -p build
	$(CC) $(MOD_CFLAGS) $(DEPFLAGS) -c src/macrdnad_power_hw.c -o $@

build/macrdnad_gaming.o: src/macrdnad_gaming.c src/macrdnad_gaming.h src/macrdna_slab_pool.h
	@mkdir -p build
	$(CC) $(MOD_CFLAGS) $(DEPFLAGS) -c src/macrdnad_gaming.c -o $@

build/macrdna_fault_journal.o: src/macrdna_fault_journal.c src/macrdna_fault_journal.h
	@mkdir -p build
	$(CC) $(MOD_CFLAGS) $(DEPFLAGS) -c src/macrdna_fault_journal.c -o $@

build/macrdnad_display.o: src/macrdnad_display.c src/macrdnad_display.h src/macrdna_wire.h
	@mkdir -p build
	$(CC) $(MOD_CFLAGS) $(DEPFLAGS) -c src/macrdnad_display.c -o $@

build/macrdnad_display_hw.o: src/macrdnad_display_hw.c src/macrdnad_display.h src/macrdna_wire.h src/tinygpu_bridge.h | $(MLG_DIR)/Makefile $(if $(MLG_PATCHES),$(MLG_STAGE_READY),)
	@mkdir -p build
	$(CC) $(CFLAGS) $(DEPFLAGS) -c src/macrdnad_display_hw.c -o $@

build/macrdnad_device.o: src/macrdnad_device.c src/macrdnad_device.h src/macrdna_kfd_sysfs.h src/macrdna_wire.h src/tinygpu_bridge.h | $(MLG_DIR)/Makefile $(if $(MLG_PATCHES),$(MLG_STAGE_READY),)
	@mkdir -p build
	$(CC) $(CFLAGS) $(DEPFLAGS) -c src/macrdnad_device.c -o $@

build/macrdnad_hsa.o: src/macrdnad_hsa.cpp src/macrdnad_hsa.h src/macrdnad_device.h src/macrdna_kfd_sysfs.h src/macrdna_wire.h src/tinygpu_bridge.h | $(MLG_DIR)/Makefile $(if $(MLG_PATCHES),$(MLG_STAGE_READY),)
	@mkdir -p build
	$(CXX) $(CXXFLAGS) $(DEPFLAGS) -c src/macrdnad_hsa.cpp -o $@

build/macrdnad.o: src/macrdnad.c src/macrdna_fault_journal.h src/macrdna_gpu_host.h src/macrdna_kfd_sysfs.h src/macrdna_recovery_gate.h src/macrdna_slab_pool.h src/macrdna_wire.h src/macrdnad_device.h src/macrdnad_display.h src/macrdnad_gaming.h src/macrdnad_hsa.h src/macrdna_power_config.h src/macrdnad_power.h src/tinygpu_bridge.h $(MACRDNA_VERSION_STAMP) | $(MLG_DIR)/Makefile $(if $(MLG_PATCHES),$(MLG_STAGE_READY),)
	@mkdir -p build
	$(CC) $(CFLAGS) $(BUILD_ID_FLAG) $(DEPFLAGS) -c src/macrdnad.c -o $@

# Core daemon, probe, and stat binaries
build/macrdnad: build/macrdnad.o build/macrdna_fault_journal.o build/macrdna_power_config.o build/macrdnad_power.o build/macrdnad_power_hw.o build/macrdnad_display.o build/macrdnad_display_hw.o build/macrdnad_gaming.o build/macrdnad_device.o build/macrdnad_hsa.o build/macrdna_gpu_host.o build/macrdna_recovery_gate.o build/macrdna_firmware.o build/macrdna_kfd_sysfs.o build/macrdna_wire.o build/macrdna_bar_trap.o build/macrdna_slab_pool.o build/tinygpu_select.o build/tinygpu_bridge.o $(MLG_LIB)
	@mkdir -p build
	$(CXX) $(MACOS_MIN_FLAG) $(MACOS_HEADERPAD_FLAG) build/macrdnad.o build/macrdna_fault_journal.o build/macrdna_power_config.o build/macrdnad_power.o build/macrdnad_power_hw.o build/macrdnad_display.o build/macrdnad_display_hw.o build/macrdnad_gaming.o build/macrdnad_device.o build/macrdnad_hsa.o build/macrdna_gpu_host.o build/macrdna_recovery_gate.o build/macrdna_firmware.o build/macrdna_kfd_sysfs.o build/macrdna_wire.o build/macrdna_bar_trap.o build/macrdna_slab_pool.o build/tinygpu_select.o build/tinygpu_bridge.o $(MLG_LIB) $(LDFLAGS) -o $@
	@echo "Built $@"

build/macrdna-probe: src/macrdna_probe.c src/macrdna_gpu_host.h src/tinygpu_bridge.h build/macrdna_gpu_host.o build/macrdna_recovery_gate.o build/macrdna_firmware.o build/tinygpu_select.o build/tinygpu_bridge.o build/macrdna_slab_pool.o build/macrdna_bar_trap.o $(MLG_LIB)
	@mkdir -p build
	$(CC) $(CFLAGS) $(MACOS_HEADERPAD_FLAG) src/macrdna_probe.c build/macrdna_gpu_host.o build/macrdna_recovery_gate.o build/macrdna_firmware.o build/tinygpu_select.o build/tinygpu_bridge.o build/macrdna_slab_pool.o build/macrdna_bar_trap.o $(MLG_LIB) $(LDFLAGS) -o $@
	@echo "Built $@"

build/macrdna-stat: src/macrdna_stat.c build/macrdna_wire.o src/macrdna_wire.h
	@mkdir -p build
	$(CC) $(MOD_CFLAGS) $(MACOS_HEADERPAD_FLAG) src/macrdna_stat.c build/macrdna_wire.o -lpthread -o $@
	@echo "Built $@"

# Path 2: libhsa-runtime64.dylib
$(HSA_OBJ_DIR)/%.o: $(HSA_SRC)/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(HSA_RT_CXXFLAGS) $(HSA_STOP_TOKEN_FLAG) $(DEPFLAGS) -c $< -o $@

$(HSA_OBJ_DIR)/transport_macrdna.o: src/transport_macrdna.cpp src/macrdna_wire.h src/macrdna_bar_trap.h | $(MLG_DIR)/Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(HSA_RT_CXXFLAGS) $(HSA_STOP_TOKEN_FLAG) $(DEPFLAGS) -c $< -o $@

$(HSA_OBJ_DIR)/macrdna_wire.o: src/macrdna_wire.c src/macrdna_wire.h src/macrdna_client_page.h
	@mkdir -p $(dir $@)
	$(CC) $(HSA_RT_CFLAGS) $(DEPFLAGS) -c $< -o $@

$(HSA_OBJ_DIR)/macrdna_bar_trap.o: src/macrdna_bar_trap.c src/macrdna_bar_trap.h
	@mkdir -p $(dir $@)
	$(CC) $(HSA_RT_CFLAGS) $(DEPFLAGS) -c $< -o $@

$(HSA_DYLIB): $(HSA_RT_OBJS)
	@mkdir -p $(HSA_OUT_DIR)
	$(CXX) $(MACOS_MIN_FLAG) $(MACOS_HEADERPAD_FLAG) $(HSA_STOP_TOKEN_FLAG) -dynamiclib -install_name @rpath/libhsa-runtime64.1.dylib $(HSA_RT_OBJS) \
		-compatibility_version 1.0 -current_version 0.1.0 -lpthread -o $@
	ln -sf libhsa-runtime64.0.1.0.dylib $(HSA_OUT_DIR)/libhsa-runtime64.1.dylib
	ln -sf libhsa-runtime64.1.dylib $(HSA_OUT_DIR)/libhsa-runtime64.dylib
	codesign --force --sign - $@ 2>/dev/null || true
	@echo "Built $@ (zero-SIP macrdnad HSA runtime)"

# Path 1: libmlg_drm.dylib + libdrm_mlg.dylib
# libmlg_drm rounds its mmap() lengths with getpagesize(). macrdna_client_page.h makes that answer the host's
# 16 KiB page, which an x86_64 client under Rosetta 2 would get as 4 KiB, without touching third_party.
$(MLG_DRM_OBJ_DIR)/mlg_drm.o: $(MLG_BUILD_DIR)/libmlg_drm/src/mlg_drm.c $(if $(MLG_PATCHES),$(MLG_STAGE_DIR)/libmlg_drm/include/mlg_drm.h $(MLG_STAGE_DIR)/libmlg_drm/src/mlg_transport.h,) src/macrdna_client_page.h | $(MLG_LINUX_READY)
	@mkdir -p $(dir $@)
	$(CC) $(MLG_DRM_CFLAGS) $(DEPFLAGS) -include src/macrdna_client_page.h -c $< -o $@

$(MLG_DRM_OBJ_DIR)/mlg_transport_macrdna.o: src/mlg_transport_macrdna.c $(if $(MLG_PATCHES),$(MLG_STAGE_DIR)/libmlg_drm/include/mlg_drm.h $(MLG_STAGE_DIR)/libmlg_drm/src/mlg_transport.h $(MLG_STAGE_DIR)/linuxu/headers/rt/lx_abi.h,) src/macrdna_wire.h src/macrdna_bar_trap.h src/macrdna_kfd_sysfs.h src/macrdna_mlg_ext.h src/macrdna_client_page.h | $(MLG_LINUX_READY)
	@mkdir -p $(dir $@)
	$(CC) $(MLG_DRM_CFLAGS) $(DEPFLAGS) -c $< -o $@

$(MLG_DRM_OBJ_DIR)/macrdna_wire.o: src/macrdna_wire.c src/macrdna_wire.h src/macrdna_client_page.h
	@mkdir -p $(dir $@)
	$(CC) $(MOD_CFLAGS) -fPIC -fvisibility=hidden $(DEPFLAGS) -c $< -o $@

$(MLG_DRM_OBJ_DIR)/macrdna_bar_trap.o: src/macrdna_bar_trap.c src/macrdna_bar_trap.h
	@mkdir -p $(dir $@)
	$(CC) $(MOD_CFLAGS) -fPIC -fvisibility=hidden $(DEPFLAGS) -c $< -o $@

$(MLG_DRM_OBJ_DIR)/macrdna_kfd_sysfs.o: src/macrdna_kfd_sysfs.c src/macrdna_kfd_sysfs.h src/macrdna_wire.h
	@mkdir -p $(dir $@)
	$(CC) $(MOD_CFLAGS) -fPIC -fvisibility=hidden $(DEPFLAGS) -c $< -o $@

$(MLG_DRM_OBJ_DIR)/lx_frame.o: $(MLG_BUILD_DIR)/linuxu/src/amdgpu-rt/lx_frame.c | $(MLG_LINUX_READY)
	@mkdir -p $(dir $@)
	$(CC) $(MLG_DRM_CFLAGS) $(DEPFLAGS) -c $< -o $@

$(MLG_DRM_OBJ_DIR)/lx_describe.o: $(MLG_BUILD_DIR)/linuxu/src/amdgpu-rt/lx_describe.c | $(MLG_LINUX_READY)
	@mkdir -p $(dir $@)
	$(CC) $(MLG_DRM_CFLAGS) $(DEPFLAGS) -c $< -o $@

$(MLG_DRM_OBJ_DIR)/libmlg_drm.dylib: $(MLG_DRM_OBJS) | $(MLG_DIR)/Makefile $(if $(MLG_PATCHES),$(MLG_STAGE_READY),)
	@rm -f $(MLG_DRM_OBJ_DIR)/libmlg_drm.a
	ar rcs $(MLG_DRM_OBJ_DIR)/libmlg_drm.a $(MLG_DRM_OBJS)
	@abi=$$(sed -n 's/^#define MLG_LX_ABI[[:space:]]*\([0-9][0-9]*\)$$/\1/p' $(MLG_INC)/rt/lx_abi.h 2>/dev/null); \
	abi=$${abi:-1}; \
	$(CC) $(MACOS_MIN_FLAG) $(MACOS_HEADERPAD_FLAG) -dynamiclib -install_name @rpath/libmlg_drm.dylib $(MLG_DRM_OBJS) \
		-compatibility_version "$$abi.0" -current_version "$$abi.0" \
		-lpthread -o $@ && \
	echo "Built $@ (ABI $$abi, zero-SIP macrdnad transport)"

$(LIBDRM_MLG)/include/libdrm/%.h: $(LINUX_DIR)/include/uapi/drm/%.h
	@mkdir -p $(dir $@)
	sed -E -e 's/([[:space:](])(__user|__force|__iomem)[[:space:]]/\1/g' $< > $@

$(LIBDRM_MLG)/include/libdrm/linux/%.h: $(LINUX_DIR)/include/uapi/linux/%.h
	@mkdir -p $(dir $@)
	cp $< $@

$(LIBDRM_MLG)/include/rt/lx_abi.h: $(MLG_INC)/rt/lx_abi.h
	@mkdir -p $(dir $@)
	cp $< $@

$(MACRDNA_UAPI_DIR)/drm/%.h: $(LINUX_DIR)/include/uapi/drm/%.h
	@mkdir -p $(dir $@)
	sed -E -e 's/([[:space:](])(__user|__force|__iomem)[[:space:]]/\1/g' $< > $@

$(MACRDNA_UAPI_DIR)/linux/kfd_%.h: $(LINUX_DIR)/include/uapi/linux/kfd_%.h
	@mkdir -p $(dir $@)
	sed -E -e 's/([[:space:](])(__user|__force|__iomem)[[:space:]]/\1/g' $< > $@

$(MACRDNA_UAPI_DIR)/linux/sync_file.h: $(LINUX_DIR)/include/uapi/linux/sync_file.h
	@mkdir -p $(dir $@)
	sed -E -e 's/([[:space:](])(__user|__force|__iomem)[[:space:]]/\1/g' $< > $@

$(MACRDNA_UAPI_DIR)/linux/bits.h: $(LINUX_DIR)/include/uapi/linux/bits.h
	@mkdir -p $(dir $@)
	cp $< $@

$(MACRDNA_UAPI_DIR)/linux/const.h: $(LINUX_DIR)/include/uapi/linux/const.h
	@mkdir -p $(dir $@)
	cp $< $@

$(MACRDNA_UAPI_DIR)/linux/ioctl.h: $(MLG_BUILD_DIR)/libmlg_drm/compat/linux/ioctl.h
	@mkdir -p $(dir $@)
	cp $< $@

$(MACRDNA_UAPI_DIR)/linux/types.h: $(MLG_BUILD_DIR)/libmlg_drm/compat/linux/types.h
	@mkdir -p $(dir $@)
	cp $< $@

$(MACRDNA_UAPI_DIR)/asm/ioctl.h: $(MLG_BUILD_DIR)/libmlg_drm/compat/asm/ioctl.h
	@mkdir -p $(dir $@)
	cp $< $@

$(LIBDRM_MLG)/obj/%.o: $(MLG_BUILD_DIR)/libmlg_drm/libdrm/src/%.c $(LIBDRM_MLG_HEADERS)
	@mkdir -p $(dir $@)
	$(CC) $(LIBDRM_MLG_CFLAGS) $(DEPFLAGS) -c $< -o $@

$(LIBDRM_MLG)/lib/libdrm_mlg.dylib: $(MLG_DRM_OBJ_DIR)/libmlg_drm.dylib $(LIBDRM_MLG_HEADERS) $(LIBDRM_MLG_OBJS) src/macrdna_mlg_ext.h \
		$(if $(MLG_PATCHES),$(addprefix $(MLG_STAGE_DIR)/libmlg_drm/libdrm/include/,xf86drm.h xf86drmMode.h libsync.h amdgpu.h) $(MLG_STAGE_DIR)/libmlg_drm/include/mlg_drm.h,)
	@mkdir -p $(LIBDRM_MLG)/lib/pkgconfig $(LIBDRM_MLG)/include/libdrm
	cp $(MLG_DRM_OBJ_DIR)/libmlg_drm.dylib $(LIBDRM_MLG)/lib/
	$(CC) $(MACOS_MIN_FLAG) $(MACOS_HEADERPAD_FLAG) -dynamiclib -install_name @rpath/libdrm_mlg.dylib $(LIBDRM_MLG_OBJS) \
		-L$(LIBDRM_MLG)/lib -lmlg_drm -Wl,-rpath,@loader_path -framework CoreGraphics \
		-o $@
	cp $(MLG_BUILD_DIR)/libmlg_drm/libdrm/include/xf86drm.h $(LIBDRM_MLG)/include/
	cp $(MLG_BUILD_DIR)/libmlg_drm/libdrm/include/xf86drmMode.h $(LIBDRM_MLG)/include/
	cp $(MLG_BUILD_DIR)/libmlg_drm/libdrm/include/libsync.h $(LIBDRM_MLG)/include/libdrm/
	cp $(MLG_BUILD_DIR)/libmlg_drm/libdrm/include/amdgpu.h $(LIBDRM_MLG)/include/libdrm/
	cp $(MLG_BUILD_DIR)/libmlg_drm/include/mlg_drm.h $(LIBDRM_MLG)/include/
	cp src/macrdna_mlg_ext.h $(LIBDRM_MLG)/include/
	@root=$$(cd $(LIBDRM_MLG) && pwd); \
	printf 'prefix=%s\nlibdir=$${prefix}/lib\nincludedir=$${prefix}/include\n\nName: libdrm\nDescription: libdrm for macrdna (libmlg_drm over macrdnad)\nVersion: $(LIBDRM_MLG_VERSION)\nLibs: -L$${libdir} -ldrm_mlg -lmlg_drm\nCflags: -I$${includedir} -I$${includedir}/libdrm\n' "$$root" \
		> $(LIBDRM_MLG)/lib/pkgconfig/libdrm.pc; \
	printf 'prefix=%s\nlibdir=$${prefix}/lib\nincludedir=$${prefix}/include\n\nName: libdrm_amdgpu\nDescription: libdrm_amdgpu for macrdna (libmlg_drm over macrdnad)\nVersion: $(LIBDRM_MLG_VERSION)\nRequires: libdrm\nLibs: -L$${libdir} -ldrm_mlg -lmlg_drm\nCflags: -I$${includedir} -I$${includedir}/libdrm\n' "$$root" \
		> $(LIBDRM_MLG)/lib/pkgconfig/libdrm_amdgpu.pc
	@echo "Built $@ + pkg-config ($(LIBDRM_MLG))"

# Zero-copy Metal <-> AMD fabric
$(METAL_OUT_DIR)/macrdna_metal_ring.o: src/macrdna_metal_ring.c src/macrdna_metal_ring.h
	@mkdir -p $(METAL_OUT_DIR)
	$(CC) $(MOD_CFLAGS) -fPIC $(DEPFLAGS) -c src/macrdna_metal_ring.c -o $@

$(METAL_OUT_DIR)/macrdna_metal.o: src/macrdna_metal.mm src/macrdna_metal.h src/macrdna_metal_ring.h
	@mkdir -p $(METAL_OUT_DIR)
	$(CXX) $(MACOS_MIN_FLAG) -ObjC++ -fno-objc-arc -std=c++20 $(STRICT_CXX_WARN) -fPIC -O2 -g -Isrc $(DEPFLAGS) -c src/macrdna_metal.mm -o $@

$(METAL_DYLIB): $(METAL_OUT_DIR)/macrdna_metal.o $(METAL_OUT_DIR)/macrdna_metal_ring.o
	@mkdir -p $(METAL_OUT_DIR)
	$(CXX) $(MACOS_MIN_FLAG) $(MACOS_HEADERPAD_FLAG) -dynamiclib -install_name @rpath/libmacrdna_metal.dylib \
		$(METAL_OUT_DIR)/macrdna_metal.o $(METAL_OUT_DIR)/macrdna_metal_ring.o \
		-framework Metal -framework Foundation -o $@
	@echo "Built $@"

# Opt-in desktop mirroring agent (CGVirtualDisplay + ScreenCaptureKit -> Metal -> DART slab surfaces)
DISPLAY_AGENT_DIR := src/display_agent
DISPLAY_AGENT_OBJ_DIR := build/display_agent
DISPLAY_AGENT_HDRS := $(DISPLAY_AGENT_DIR)/macrdna_display_client.h $(DISPLAY_AGENT_DIR)/macrdna_display_blit.h \
	$(DISPLAY_AGENT_DIR)/CGVirtualDisplayPrivate.h src/macrdna_metal.h src/macrdna_metal_ring.h src/macrdna_wire.h
DISPLAY_AGENT_OBJCXXFLAGS := $(MACOS_MIN_FLAG) -ObjC++ -fno-objc-arc -std=c++20 -Wall -Wextra -Werror -O2 -g -Isrc -I$(DISPLAY_AGENT_DIR)

$(DISPLAY_AGENT_OBJ_DIR)/macrdna_display_client.o: $(DISPLAY_AGENT_DIR)/macrdna_display_client.c $(DISPLAY_AGENT_HDRS)
	@mkdir -p $(DISPLAY_AGENT_OBJ_DIR)
	$(CC) $(MOD_CFLAGS) -I$(DISPLAY_AGENT_DIR) -c $< -o $@

$(DISPLAY_AGENT_OBJ_DIR)/macrdna_display_agent.o: $(DISPLAY_AGENT_DIR)/macrdna_display_agent.mm $(DISPLAY_AGENT_HDRS)
	@mkdir -p $(DISPLAY_AGENT_OBJ_DIR)
	$(CXX) $(DISPLAY_AGENT_OBJCXXFLAGS) -c $< -o $@

build/macrdna-display-agent: $(DISPLAY_AGENT_OBJ_DIR)/macrdna_display_agent.o $(DISPLAY_AGENT_OBJ_DIR)/macrdna_display_client.o build/macrdna_wire.o $(METAL_DYLIB)
	@mkdir -p build
	$(CXX) $(MACOS_MIN_FLAG) $(MACOS_HEADERPAD_FLAG) $(DISPLAY_AGENT_OBJ_DIR)/macrdna_display_agent.o $(DISPLAY_AGENT_OBJ_DIR)/macrdna_display_client.o build/macrdna_wire.o \
		-L$(METAL_OUT_DIR) -lmacrdna_metal -Wl,-rpath,@executable_path/metal \
		-framework CoreGraphics -framework Metal -framework ScreenCaptureKit -framework CoreVideo \
		-framework CoreMedia -framework IOSurface -framework Foundation -lpthread -o $@
	@echo "Built $@"

# Live hardware smoke tests
build/test_macrdna_drm: src/test_macrdna_drm.c $(LIBDRM_MLG)/lib/libdrm_mlg.dylib
	@mkdir -p build
	$(CC) $(MACOS_MIN_FLAG) -std=gnu11 -Wall -Wextra -O2 -g \
		-I$(LIBDRM_MLG)/include -I$(LIBDRM_MLG)/include/libdrm \
		src/test_macrdna_drm.c \
		-L$(LIBDRM_MLG)/lib -ldrm_mlg -lmlg_drm \
		-Wl,-rpath,@executable_path/libdrm-mlg/lib -lpthread -o $@

build/test_macrdna_kfd_lx: src/test_macrdna_kfd_lx.c $(LIBDRM_MLG)/lib/libdrm_mlg.dylib | $(MLG_DIR)/Makefile
	@mkdir -p build
	$(CC) $(MACOS_MIN_FLAG) -std=gnu11 -Wall -Wextra -O2 -g \
		-I$(LIBDRM_MLG)/include -I$(MACRDNA_UAPI_DIR) -I$(HSA_INC) \
		src/test_macrdna_kfd_lx.c \
		-L$(LIBDRM_MLG)/lib -lmlg_drm \
		-Wl,-rpath,@executable_path/libdrm-mlg/lib -lpthread -o $@

build/test_macrdna_hsa: src/test_macrdna_hsa.cpp $(HSA_DYLIB)
	@mkdir -p build
	$(CXX) $(MACOS_MIN_FLAG) -std=c++20 -O2 -g -Wall -Wextra -I$(HSA_PUB) -I$(HSA_INC) \
		src/test_macrdna_hsa.cpp -L$(HSA_OUT_DIR) -lhsa-runtime64 \
		-Wl,-rpath,@executable_path/hsa -lpthread -o $@

build/test_macrdna_hip: src/test_macrdna_hip.c
	@mkdir -p build
	$(CC) $(MOD_CFLAGS) src/test_macrdna_hip.c -o $@

$(WSI_METAL_OUT_DIR)/macrdna_wsi_metal.o: $(WSI_METAL_SRC_DIR)/macrdna_wsi_metal.mm $(WSI_METAL_SRC_DIR)/macrdna_wsi_metal.h $(WSI_METAL_SRC_DIR)/macrdna_wsi_shm.h src/macrdna_metal.h src/macrdna_metal_ring.h
	@mkdir -p $(WSI_METAL_OUT_DIR)
	$(CXX) $(MACOS_MIN_FLAG) -ObjC++ -fno-objc-arc -std=c++20 -Wall -Wextra -Werror -fPIC -O2 -g -Isrc -I$(WSI_METAL_SRC_DIR) -c $(WSI_METAL_SRC_DIR)/macrdna_wsi_metal.mm -o $@

$(WSI_METAL_DYLIB): $(WSI_METAL_OUT_DIR)/macrdna_wsi_metal.o $(METAL_DYLIB)
	@mkdir -p $(WSI_METAL_OUT_DIR)
	$(CXX) $(MACOS_MIN_FLAG) $(MACOS_HEADERPAD_FLAG) -dynamiclib -install_name @rpath/libmacrdna_wsi_metal.dylib \
		$(WSI_METAL_OUT_DIR)/macrdna_wsi_metal.o \
		-L$(METAL_OUT_DIR) -lmacrdna_metal \
		-Wl,-rpath,@loader_path -Wl,-rpath,@loader_path/../metal \
		$(WSI_METAL_FRAMEWORKS) -o $@

build/test_macrdna_metal_dual: src/test_macrdna_metal_dual.c $(METAL_DYLIB) src/macrdna_metal.h src/macrdna_metal_ring.h src/macrdna_metal_hip.h src/macrdna_metal_hsa.h
	@mkdir -p build
	$(CC) $(MOD_CFLAGS) src/test_macrdna_metal_dual.c -L$(METAL_OUT_DIR) -lmacrdna_metal \
		-Wl,-rpath,@executable_path/metal -lpthread -o $@

# Offline ASan unit test binaries
$(ASAN_DIR)/test_macrdna_slab_pool: tests/test_macrdna_slab_pool.c src/macrdna_slab_pool.c src/macrdna_slab_pool.h
	@mkdir -p $(ASAN_DIR)
	$(CC) $(ASAN_CFLAGS) tests/test_macrdna_slab_pool.c src/macrdna_slab_pool.c -lpthread -o $@

$(ASAN_DIR)/test_macrdna_mirror: tests/test_macrdna_mirror.c src/macrdna_mirror.c src/macrdna_mirror.h
	@mkdir -p $(ASAN_DIR)
	$(CC) $(ASAN_CFLAGS) tests/test_macrdna_mirror.c src/macrdna_mirror.c -o $@

test-mirror-x86_64: tests/test_macrdna_mirror.c src/macrdna_mirror.c src/macrdna_mirror.h
	@mkdir -p $(X86_64_TEST_DIR)
	$(CC) $(X86_64_TEST_CFLAGS) $(STRICT_C_WARN) tests/test_macrdna_mirror.c src/macrdna_mirror.c -o $(X86_64_TEST_DIR)/test_macrdna_mirror
	@if arch -x86_64 /usr/bin/true >/dev/null 2>&1; then \
		echo "==> x86_64 test_macrdna_mirror"; \
		./$(X86_64_TEST_DIR)/test_macrdna_mirror || exit 1; \
	else \
		echo "SKIP: Rosetta 2 unavailable; x86_64 test_macrdna_mirror compiled but not run"; \
	fi

$(ASAN_DIR)/test_macrdna_bar_trap: tests/test_macrdna_bar_trap.c src/macrdna_bar_trap.c src/macrdna_bar_trap.h
	@mkdir -p $(ASAN_DIR)
	$(CC) $(ASAN_CFLAGS) tests/test_macrdna_bar_trap.c src/macrdna_bar_trap.c -lpthread -o $@

$(ASAN_DIR)/test_macrdna_firmware: tests/test_macrdna_firmware.c src/macrdna_firmware.c src/macrdna_firmware.h
	@mkdir -p $(ASAN_DIR)
	$(CC) $(ASAN_CFLAGS) tests/test_macrdna_firmware.c src/macrdna_firmware.c -o $@

$(ASAN_DIR)/test_macrdna_kfd_sysfs: tests/test_macrdna_kfd_sysfs.c src/macrdna_kfd_sysfs.c src/macrdna_kfd_sysfs.h src/macrdna_wire.h
	@mkdir -p $(ASAN_DIR)
	$(CC) $(ASAN_CFLAGS) tests/test_macrdna_kfd_sysfs.c src/macrdna_kfd_sysfs.c -o $@
$(ASAN_DIR)/test_macrdna_discover: tests/test_macrdna_discover.c src/macrdna_discover.h
	@mkdir -p $(ASAN_DIR)
	$(CC) $(ASAN_CFLAGS) tests/test_macrdna_discover.c -o $@

$(ASAN_DIR)/test_macrdna_wire: tests/test_macrdna_wire.c src/macrdna_wire.c src/macrdna_wire.h src/macrdna_client_page.h
	@mkdir -p $(ASAN_DIR)
	$(CC) $(ASAN_CFLAGS) tests/test_macrdna_wire.c src/macrdna_wire.c -lpthread -o $@

$(ASAN_DIR)/test_tinygpu_bridge_select: tests/test_tinygpu_bridge_select.c src/tinygpu_select.c src/tinygpu_select.h
	@mkdir -p $(ASAN_DIR)
	$(CC) $(ASAN_CFLAGS) tests/test_tinygpu_bridge_select.c src/tinygpu_select.c -lpthread -o $@

$(ASAN_DIR)/test_macrdna_power: tests/test_macrdna_power.c src/macrdna_power_config.c src/macrdnad_power.c src/macrdna_wire.c src/macrdna_power_config.h src/macrdnad_power.h src/macrdna_wire.h src/macrdna_client_page.h
	@mkdir -p $(ASAN_DIR)
	$(CC) $(ASAN_CFLAGS) tests/test_macrdna_power.c src/macrdna_power_config.c src/macrdnad_power.c src/macrdna_wire.c -lpthread -o $@

# The client mapping suites build libmlg_drm's own sources, with macrdna_client_page.h as libmlg_drm.dylib
# does, against the macrdna transport: the gaming DRM suite over a mock libmlg_drm transport, the client
# mmap suite over a mock macrdnad.
MLG_CLIENT_TEST_FLAGS := -DMLG_LX_CLIENT_BUILD -include src/macrdna_client_page.h \
	-I$(MLG_BUILD_DIR)/libmlg_drm/include \
	-I$(MLG_BUILD_DIR)/libmlg_drm/compat \
	-I$(MLG_BUILD_DIR)/libmlg_drm/src \
	-I$(LINUX_DIR)/include/uapi \
	-idirafter $(MLG_INC)
MLG_CLIENT_TEST_SRCS := \
	src/mlg_transport_macrdna.c src/macrdna_wire.c src/macrdna_bar_trap.c src/macrdna_kfd_sysfs.c \
	$(MLG_BUILD_DIR)/libmlg_drm/src/mlg_drm.c \
	$(MLG_BUILD_DIR)/linuxu/src/amdgpu-rt/lx_frame.c \
	$(MLG_BUILD_DIR)/linuxu/src/amdgpu-rt/lx_describe.c
MLG_CLIENT_TEST_HDRS := src/macrdna_client_page.h src/macrdna_mlg_ext.h src/macrdna_wire.h \
	src/macrdna_bar_trap.h src/macrdna_kfd_sysfs.h \
	$(if $(MLG_PATCHES),$(MLG_STAGE_DIR)/libmlg_drm/include/mlg_drm.h $(MLG_STAGE_DIR)/libmlg_drm/src/mlg_transport.h $(MLG_STAGE_DIR)/linuxu/headers/rt/lx_abi.h,)
MLG_CLIENT_ASAN_CFLAGS := $(ASAN_CFLAGS) $(MLG_CLIENT_TEST_FLAGS)

# Gaming DRM suite: the AMDGPU_INFO budget clamps, plus macrdna_mlg_sync_file_watch() driven through
# libmlg_drm's own sources and a mock transport (the macrdna transport is linked for its extensions;
# its default transport is never opened).
GAMING_DRM_ASAN_SRCS := tests/test_macrdna_gaming_drm.c \
	src/macrdnad_gaming.c src/macrdna_slab_pool.c $(MLG_CLIENT_TEST_SRCS)

$(ASAN_DIR)/test_macrdna_gaming_drm: $(GAMING_DRM_ASAN_SRCS) src/macrdnad_gaming.h src/macrdna_slab_pool.h $(MLG_CLIENT_TEST_HDRS) | $(MLG_LINUX_READY) $(if $(MLG_PATCHES),$(MLG_STAGE_READY),)
	@mkdir -p $(ASAN_DIR)
	$(CC) $(MLG_CLIENT_ASAN_CFLAGS) $(GAMING_DRM_ASAN_SRCS) -lpthread -o $@

$(ASAN_DIR)/test_macrdna_fault_journal: tests/test_macrdna_fault_journal.c src/macrdna_fault_journal.c src/macrdna_fault_journal.h $(MLG_CLIENT_TEST_HDRS) | $(MLG_LINUX_READY) $(if $(MLG_PATCHES),$(MLG_STAGE_READY),)
	@mkdir -p $(ASAN_DIR)
	$(CC) $(MLG_CLIENT_ASAN_CFLAGS) tests/test_macrdna_fault_journal.c src/macrdna_fault_journal.c -lpthread -o $@

# Client mmap suite: 16 KiB lengths and addresses through libmlg_drm and the macrdna transport, against a
# mock macrdnad on a private socket.
$(ASAN_DIR)/test_macrdna_client_mmap: tests/test_macrdna_client_mmap.c $(MLG_CLIENT_TEST_SRCS) $(MLG_CLIENT_TEST_HDRS) | $(MLG_LINUX_READY) $(if $(MLG_PATCHES),$(MLG_STAGE_READY),)
	@mkdir -p $(ASAN_DIR)
	$(CC) $(MLG_CLIENT_ASAN_CFLAGS) tests/test_macrdna_client_mmap.c $(MLG_CLIENT_TEST_SRCS) -lpthread -o $@

# Fire-and-forget CS pipelining & error-latching suite over socketpair/Unix socket.
$(ASAN_DIR)/test_macrdna_cs_batch: tests/test_macrdna_cs_batch.c $(MLG_CLIENT_TEST_SRCS) $(MLG_CLIENT_TEST_HDRS) | $(MLG_LINUX_READY) $(if $(MLG_PATCHES),$(MLG_STAGE_READY),)
	@mkdir -p $(ASAN_DIR)
	$(CC) $(MLG_CLIENT_ASAN_CFLAGS) tests/test_macrdna_cs_batch.c $(MLG_CLIENT_TEST_SRCS) -lpthread -o $@

# The client mapping contract only shows in a process with 4 KiB pages, which Rosetta 2 gives an x86_64
# binary. The suites that pin it are built as x86_64 as well, with UBSan (the native ASan runs cover the same
# sources), and run where Rosetta 2 is installed.
X86_64_TEST_DIR := build/x86_64/tests
X86_64_TEST_CFLAGS := -arch x86_64 $(MACOS_MIN_FLAG) -std=gnu11 -Wall -Wextra -Werror -O1 -g \
	-fsanitize=undefined -fno-omit-frame-pointer -Isrc

test-client-x86_64: $(MLG_CLIENT_TEST_HDRS) | $(MLG_LINUX_READY) $(if $(MLG_PATCHES),$(MLG_STAGE_READY),)
	@mkdir -p $(X86_64_TEST_DIR)
	$(CC) $(X86_64_TEST_CFLAGS) tests/test_macrdna_wire.c src/macrdna_wire.c -lpthread -o $(X86_64_TEST_DIR)/test_macrdna_wire
	$(CC) $(X86_64_TEST_CFLAGS) tests/test_macrdna_bar_trap.c src/macrdna_bar_trap.c -lpthread -o $(X86_64_TEST_DIR)/test_macrdna_bar_trap
	$(CC) $(X86_64_TEST_CFLAGS) $(MLG_CLIENT_TEST_FLAGS) tests/test_macrdna_client_mmap.c $(MLG_CLIENT_TEST_SRCS) -lpthread -o $(X86_64_TEST_DIR)/test_macrdna_client_mmap
	@if arch -x86_64 /usr/bin/true >/dev/null 2>&1; then \
		for t in test_macrdna_wire test_macrdna_bar_trap test_macrdna_client_mmap; do \
			echo "==> x86_64 $$t"; \
			./$(X86_64_TEST_DIR)/$$t || exit 1; \
		done; \
	else \
		echo "SKIP: Rosetta 2 unavailable; x86_64 client suites compiled but not run"; \
	fi

$(ASAN_DIR)/test_macrdna_display_wire: tests/test_macrdna_display_wire.c src/macrdnad_display.c src/macrdna_wire.c src/macrdnad_display.h src/macrdna_wire.h
	@mkdir -p $(ASAN_DIR)
	$(CC) $(ASAN_CFLAGS) tests/test_macrdna_display_wire.c src/macrdnad_display.c src/macrdna_wire.c -lpthread -o $@

# This test includes the dispatcher source (it sets the surface id counter): a prerequisite,
# not a link input.
$(ASAN_DIR)/test_macrdna_display_surfaces: tests/test_macrdna_display_surfaces.c src/macrdnad_display.c src/macrdna_wire.c src/macrdna_slab_pool.c src/macrdnad_display.h src/macrdna_wire.h src/macrdna_slab_pool.h
	@mkdir -p $(ASAN_DIR)
	$(CC) $(ASAN_CFLAGS) tests/test_macrdna_display_surfaces.c src/macrdna_wire.c src/macrdna_slab_pool.c -lpthread -o $@

$(ASAN_DIR)/macrdna_metal_ring.o: src/macrdna_metal_ring.c src/macrdna_metal_ring.h
	@mkdir -p $(ASAN_DIR)
	$(CC) $(ASAN_CFLAGS) -fPIC $(DEPFLAGS) -c src/macrdna_metal_ring.c -o $@

$(ASAN_DIR)/macrdna_metal.o: src/macrdna_metal.mm src/macrdna_metal.h src/macrdna_metal_ring.h
	@mkdir -p $(ASAN_DIR)
	$(CXX) $(ASAN_CXXFLAGS) -ObjC++ -fno-objc-arc -fPIC $(DEPFLAGS) -c src/macrdna_metal.mm -o $@

$(ASAN_METAL_DYLIB): $(ASAN_DIR)/macrdna_metal.o $(ASAN_DIR)/macrdna_metal_ring.o
	@mkdir -p $(ASAN_DIR)
	$(CXX) $(ASAN_CXXFLAGS) -dynamiclib -install_name @rpath/libmacrdna_metal.dylib \
		$(ASAN_DIR)/macrdna_metal.o $(ASAN_DIR)/macrdna_metal_ring.o \
		-framework Metal -framework Foundation -o $@

$(ASAN_DIR)/test_macrdna_metal_ring: tests/test_macrdna_metal_ring.c src/macrdna_metal_ring.c src/macrdna_metal_ring.h
	@mkdir -p $(ASAN_DIR)
	$(CC) $(ASAN_CFLAGS) tests/test_macrdna_metal_ring.c src/macrdna_metal_ring.c -lpthread -o $@

$(ASAN_DIR)/test_macrdna_metal_offline: tests/test_macrdna_metal_offline.c $(ASAN_METAL_DYLIB) src/macrdna_metal.h src/macrdna_metal_ring.h
	@mkdir -p $(ASAN_DIR)
	$(CC) $(ASAN_CFLAGS) tests/test_macrdna_metal_offline.c -L$(ASAN_DIR) -lmacrdna_metal \
		-Wl,-rpath,@executable_path -lpthread -o $@

$(ASAN_DIR)/test_macrdna_metal_adapters: tests/test_macrdna_metal_adapters.c $(ASAN_METAL_DYLIB) src/macrdna_metal.h src/macrdna_metal_ring.h src/macrdna_metal_hip.h src/macrdna_metal_hsa.h
	@mkdir -p $(ASAN_DIR)
	$(CC) $(ASAN_CFLAGS) tests/test_macrdna_metal_adapters.c -L$(ASAN_DIR) -lmacrdna_metal \
		-Wl,-rpath,@executable_path -lpthread -o $@

$(ASAN_DIR)/macrdna_wsi_metal.o: $(WSI_METAL_SRC_DIR)/macrdna_wsi_metal.mm $(WSI_METAL_SRC_DIR)/macrdna_wsi_metal.h $(WSI_METAL_SRC_DIR)/macrdna_wsi_shm.h src/macrdna_metal.h src/macrdna_metal_ring.h
	@mkdir -p $(ASAN_DIR)
	$(CXX) $(ASAN_CXXFLAGS) -ObjC++ -fno-objc-arc -fPIC -I$(WSI_METAL_SRC_DIR) -c $(WSI_METAL_SRC_DIR)/macrdna_wsi_metal.mm -o $@

$(ASAN_WSI_METAL_DYLIB): $(ASAN_DIR)/macrdna_wsi_metal.o $(ASAN_METAL_DYLIB)
	@mkdir -p $(ASAN_DIR)
	$(CXX) $(ASAN_CXXFLAGS) -dynamiclib -install_name @rpath/libmacrdna_wsi_metal.dylib \
		$(ASAN_DIR)/macrdna_wsi_metal.o \
		-L$(ASAN_DIR) -lmacrdna_metal -Wl,-rpath,@loader_path \
		$(WSI_METAL_FRAMEWORKS) -o $@

$(ASAN_DIR)/test_macrdna_wsi_metal: tests/test_macrdna_wsi_metal.mm $(ASAN_WSI_METAL_DYLIB) $(WSI_METAL_SRC_DIR)/macrdna_wsi_metal.h $(WSI_METAL_SRC_DIR)/macrdna_wsi_shm.h
	@mkdir -p $(ASAN_DIR)
	$(CXX) $(ASAN_CXXFLAGS) -ObjC++ -fno-objc-arc -I$(WSI_METAL_SRC_DIR) tests/test_macrdna_wsi_metal.mm \
		-L$(ASAN_DIR) -lmacrdna_wsi_metal -Wl,-rpath,@executable_path \
		-framework Metal -framework QuartzCore -framework Foundation -lpthread -o $@

# Display agent offline test: real Metal dirty-rect blit + display client against the daemon's surface handlers
$(ASAN_DIR)/macrdna_display_client.o: $(DISPLAY_AGENT_DIR)/macrdna_display_client.c $(DISPLAY_AGENT_HDRS)
	@mkdir -p $(ASAN_DIR)
	$(CC) $(ASAN_CFLAGS) -I$(DISPLAY_AGENT_DIR) -c $< -o $@

$(ASAN_DIR)/macrdna_slab_pool.o: src/macrdna_slab_pool.c src/macrdna_slab_pool.h
	@mkdir -p $(ASAN_DIR)
	$(CC) $(ASAN_CFLAGS) -c src/macrdna_slab_pool.c -o $@

$(ASAN_DIR)/test_macrdna_recovery_gate: tests/test_macrdna_recovery_gate.c src/macrdna_recovery_gate.c src/macrdna_recovery_gate.h
	@mkdir -p $(ASAN_DIR)
	$(CC) $(ASAN_CFLAGS) tests/test_macrdna_recovery_gate.c src/macrdna_recovery_gate.c -lpthread -o $@

$(ASAN_DIR)/macrdna_display_agent_blit.o: $(DISPLAY_AGENT_DIR)/macrdna_display_agent.mm $(DISPLAY_AGENT_HDRS)
	@mkdir -p $(ASAN_DIR)
	$(CXX) $(ASAN_CXXFLAGS) -ObjC++ -fno-objc-arc -I$(DISPLAY_AGENT_DIR) -DMACRDNA_DISPLAY_AGENT_NO_MAIN -c $< -o $@

$(ASAN_DIR)/test_macrdna_display_agent_offline: tests/test_macrdna_display_agent_offline.mm $(ASAN_DIR)/macrdna_display_agent_blit.o $(ASAN_DIR)/macrdna_display_client.o $(ASAN_DIR)/macrdnad_display.o $(ASAN_DIR)/macrdna_slab_pool.o $(ASAN_DIR)/macrdna_wire.o $(ASAN_METAL_DYLIB) $(DISPLAY_AGENT_HDRS) src/macrdnad_display.h src/macrdna_slab_pool.h
	@mkdir -p $(ASAN_DIR)
	$(CXX) $(ASAN_CXXFLAGS) -ObjC++ -fno-objc-arc -I$(DISPLAY_AGENT_DIR) tests/test_macrdna_display_agent_offline.mm \
		$(ASAN_DIR)/macrdna_display_agent_blit.o $(ASAN_DIR)/macrdna_display_client.o $(ASAN_DIR)/macrdnad_display.o \
		$(ASAN_DIR)/macrdna_slab_pool.o $(ASAN_DIR)/macrdna_wire.o \
		-L$(ASAN_DIR) -lmacrdna_metal -Wl,-rpath,@executable_path \
		-framework IOSurface -framework CoreFoundation -framework Metal -framework Foundation -lpthread -o $@

# Slim native C++20 macrdna CLI
CLI_CXXFLAGS := $(MACOS_MIN_FLAG) -std=c++20 -O2 -g $(STRICT_CXX_WARN) -Isrc
CLI_OBJ_DIR := build/cli
CLI_LIB_SRCS := \
	src/cli/json.cpp \
	src/cli/macrdna_paths.cpp \
	src/cli/macrdna_daemon_check.cpp \
	src/cli/macrdna_display.cpp \
	src/cli/macrdna_doctor.cpp \
	src/cli/macrdna_power.cpp \
	src/cli/macrdna_service.cpp \
	src/cli/macrdna_setup.cpp \
	src/cli/macrdna_uninstall.cpp \
	src/cli/macrdna_gpu_state.cpp \
	src/cli/macrdna_gpu.cpp \
	src/cli/macrdna_runtime.cpp \
	src/cli/macrdna_hipcc.cpp \
	src/cli/macrdna_sdk.cpp \
	src/cli/macrdna_app.cpp
CLI_LIB_OBJS := $(patsubst src/cli/%.cpp,$(CLI_OBJ_DIR)/%.o,$(CLI_LIB_SRCS))

$(CLI_OBJ_DIR)/macrdna_main.o: src/cli/macrdna_main.cpp $(MACRDNA_VERSION_STAMP)
	@mkdir -p $(CLI_OBJ_DIR)
	$(CXX) $(CLI_CXXFLAGS) $(BUILD_ID_FLAG) -MMD -MP -c $< -o $@

$(CLI_OBJ_DIR)/macrdna_paths.o: src/cli/macrdna_paths.cpp $(MACRDNA_VERSION_STAMP)
	@mkdir -p $(CLI_OBJ_DIR)
	$(CXX) $(CLI_CXXFLAGS) $(BUILD_ID_FLAG) -MMD -MP -c $< -o $@

$(CLI_OBJ_DIR)/%.o: src/cli/%.cpp
	@mkdir -p $(CLI_OBJ_DIR)
	$(CXX) $(CLI_CXXFLAGS) -MMD -MP -c $< -o $@

build/macrdna: $(CLI_OBJ_DIR)/macrdna_main.o $(CLI_LIB_OBJS) build/macrdna_wire.o build/macrdna_power_config.o
	@mkdir -p build
	$(CXX) $(MACOS_MIN_FLAG) $(MACOS_HEADERPAD_FLAG) $(CLI_OBJ_DIR)/macrdna_main.o $(CLI_LIB_OBJS) build/macrdna_wire.o build/macrdna_power_config.o -lpthread -o $@
	@echo "Built $@"

$(ASAN_DIR)/cli_macrdna_paths.o: src/cli/macrdna_paths.cpp $(MACRDNA_VERSION_STAMP)
	@mkdir -p $(ASAN_DIR)
	$(CXX) $(ASAN_CXXFLAGS) $(BUILD_ID_FLAG) -MMD -MP -c $< -o $@

$(ASAN_DIR)/cli_%.o: src/cli/%.cpp
	@mkdir -p $(ASAN_DIR)
	$(CXX) $(ASAN_CXXFLAGS) -MMD -MP -c $< -o $@

-include $(wildcard build/*.d $(HSA_OBJ_DIR)/*.d $(MLG_DRM_OBJ_DIR)/*.d $(LIBDRM_MLG)/obj/*.d $(METAL_OUT_DIR)/*.d $(CLI_OBJ_DIR)/*.d $(ASAN_DIR)/*.d)

ASAN_CLI_OBJS := $(patsubst src/cli/%.cpp,$(ASAN_DIR)/cli_%.o,$(CLI_LIB_SRCS))

$(ASAN_DIR)/macrdna_wire.o: src/macrdna_wire.c src/macrdna_wire.h src/macrdna_client_page.h
	@mkdir -p $(ASAN_DIR)
	$(CC) $(ASAN_CFLAGS) $(DEPFLAGS) -c src/macrdna_wire.c -o $@

$(ASAN_DIR)/macrdna_power_config.o: src/macrdna_power_config.c src/macrdna_power_config.h src/macrdna_wire.h
	@mkdir -p $(ASAN_DIR)
	$(CC) $(ASAN_CFLAGS) $(DEPFLAGS) -c src/macrdna_power_config.c -o $@

$(ASAN_DIR)/test_macrdna_cli: tests/test_macrdna_cli.cpp $(ASAN_CLI_OBJS) $(ASAN_DIR)/macrdna_wire.o $(ASAN_DIR)/macrdna_power_config.o
	@mkdir -p $(ASAN_DIR)
	$(CXX) $(ASAN_CXXFLAGS) tests/test_macrdna_cli.cpp $(ASAN_CLI_OBJS) $(ASAN_DIR)/macrdna_wire.o $(ASAN_DIR)/macrdna_power_config.o -lpthread -o $@

$(ASAN_DIR)/test_macrdna_gpu_state: tests/test_macrdna_gpu_state.cpp $(ASAN_DIR)/cli_json.o $(ASAN_DIR)/cli_macrdna_gpu_state.o
	@mkdir -p $(ASAN_DIR)
	$(CXX) $(ASAN_CXXFLAGS) tests/test_macrdna_gpu_state.cpp $(ASAN_DIR)/cli_json.o $(ASAN_DIR)/cli_macrdna_gpu_state.o -lpthread -o $@

$(ASAN_DIR)/test_macrdna_gpu_cli: tests/test_macrdna_gpu_cli.cpp $(ASAN_CLI_OBJS) $(ASAN_DIR)/macrdna_wire.o $(ASAN_DIR)/macrdna_power_config.o
	@mkdir -p $(ASAN_DIR)
	$(CXX) $(ASAN_CXXFLAGS) tests/test_macrdna_gpu_cli.cpp $(ASAN_CLI_OBJS) $(ASAN_DIR)/macrdna_wire.o $(ASAN_DIR)/macrdna_power_config.o -lpthread -o $@
$(ASAN_DIR)/macrdnad_power.o: src/macrdnad_power.c src/macrdnad_power.h src/macrdna_power_config.h src/macrdna_wire.h
	@mkdir -p $(ASAN_DIR)
	$(CC) $(ASAN_CFLAGS) $(DEPFLAGS) -c src/macrdnad_power.c -o $@

$(ASAN_DIR)/test_macrdna_power_cli: tests/test_macrdna_power_cli.cpp $(ASAN_CLI_OBJS) $(ASAN_DIR)/macrdna_wire.o $(ASAN_DIR)/macrdna_power_config.o $(ASAN_DIR)/macrdnad_power.o
	@mkdir -p $(ASAN_DIR)
	$(CXX) $(ASAN_CXXFLAGS) tests/test_macrdna_power_cli.cpp $(ASAN_CLI_OBJS) $(ASAN_DIR)/macrdna_wire.o $(ASAN_DIR)/macrdna_power_config.o $(ASAN_DIR)/macrdnad_power.o -lpthread -o $@

$(ASAN_DIR)/macrdnad_display.o: src/macrdnad_display.c src/macrdnad_display.h src/macrdna_wire.h
	@mkdir -p $(ASAN_DIR)
	$(CC) $(ASAN_CFLAGS) -c src/macrdnad_display.c -o $@

$(ASAN_DIR)/test_macrdna_display_cli: tests/test_macrdna_display_cli.cpp $(ASAN_CLI_OBJS) $(ASAN_DIR)/macrdna_wire.o $(ASAN_DIR)/macrdna_power_config.o $(ASAN_DIR)/macrdnad_display.o
	@mkdir -p $(ASAN_DIR)
	$(CXX) $(ASAN_CXXFLAGS) tests/test_macrdna_display_cli.cpp $(ASAN_CLI_OBJS) $(ASAN_DIR)/macrdna_wire.o $(ASAN_DIR)/macrdna_power_config.o $(ASAN_DIR)/macrdnad_display.o -lpthread -o $@

ASAN_TEST_BINS := \
	$(ASAN_DIR)/test_macrdna_mirror \
	$(ASAN_DIR)/test_macrdna_slab_pool \
	$(ASAN_DIR)/test_macrdna_recovery_gate \
	$(ASAN_DIR)/test_macrdna_bar_trap \
	$(ASAN_DIR)/test_macrdna_firmware \
	$(ASAN_DIR)/test_macrdna_display_surfaces \
	$(ASAN_DIR)/test_macrdna_kfd_sysfs \
	$(ASAN_DIR)/test_macrdna_discover \
	$(ASAN_DIR)/test_macrdna_wire \
	$(ASAN_DIR)/test_tinygpu_bridge_select \
	$(ASAN_DIR)/test_macrdna_power \
	$(ASAN_DIR)/test_macrdna_gaming_drm \
	$(ASAN_DIR)/test_macrdna_fault_journal \
	$(ASAN_DIR)/test_macrdna_client_mmap \
	$(ASAN_DIR)/test_macrdna_cs_batch \
	$(ASAN_DIR)/test_macrdna_display_wire \
	$(ASAN_DIR)/test_macrdna_metal_ring \
	$(ASAN_DIR)/test_macrdna_metal_offline \
	$(ASAN_DIR)/test_macrdna_metal_adapters \
	$(ASAN_DIR)/test_macrdna_wsi_metal \
	$(ASAN_DIR)/test_macrdna_display_agent_offline \
	$(ASAN_DIR)/test_macrdna_cli \
	$(ASAN_DIR)/test_macrdna_gpu_state \
	$(ASAN_DIR)/test_macrdna_gpu_cli \
	$(ASAN_DIR)/test_macrdna_display_cli \
	$(ASAN_DIR)/test_macrdna_power_cli

test-asan-bins: $(ASAN_TEST_BINS)

test-asan: $(ASAN_TEST_BINS) build/libmacrdna_mirror.a test-wire-abi-cross-arch test-client-x86_64 test-mirror-x86_64
	@for bin in $(ASAN_TEST_BINS); do \
		echo "==> $$bin"; \
		./$$bin || exit 1; \
	done
	@echo "==> tests/test_macrdna_hipcc.sh"
	@bash tests/test_macrdna_hipcc.sh

test-macrdna-install:
	@bash tests/test_macrdna_install.sh

test: test-asan
COV_DIR := build/cov
COV_FLAGS := -fprofile-instr-generate -fcoverage-mapping
LLVM_PROFDATA ?= $(or $(shell xcrun --find llvm-profdata 2>/dev/null),$(shell command -v llvm-profdata 2>/dev/null),llvm-profdata)
LLVM_COV ?= $(or $(shell xcrun --find llvm-cov 2>/dev/null),$(shell command -v llvm-cov 2>/dev/null),llvm-cov)

coverage:
	@command -v "$(LLVM_PROFDATA)" >/dev/null 2>&1 || { echo "error: llvm-profdata not found" >&2; exit 1; }
	@command -v "$(LLVM_COV)" >/dev/null 2>&1 || { echo "error: llvm-cov not found" >&2; exit 1; }
	@rm -rf "$(COV_DIR)"
	@$(MAKE) --no-print-directory \
		ASAN_DIR="$(COV_DIR)" \
		ASAN_CFLAGS="$(MACOS_MIN_FLAG) -std=gnu11 $(STRICT_C_WARN) -O0 -g $(COV_FLAGS) -Isrc" \
		ASAN_CXXFLAGS="$(MACOS_MIN_FLAG) -std=c++20 $(STRICT_CXX_WARN) -O0 -g $(COV_FLAGS) -Isrc" \
		test-asan-bins
	@for bin in $(patsubst $(ASAN_DIR)/%,$(COV_DIR)/%,$(ASAN_TEST_BINS)); do \
		echo "==> $$bin"; \
		LLVM_PROFILE_FILE="$(COV_DIR)/prof-%p-%m.profraw" ./$$bin || exit 1; \
	done
	@"$(LLVM_PROFDATA)" merge -sparse "$(COV_DIR)"/*.profraw -o "$(COV_DIR)/coverage.profdata"
	@objs=""; \
	first=""; \
	for obj in $(patsubst $(ASAN_DIR)/%,$(COV_DIR)/%,$(ASAN_TEST_BINS)) $(COV_DIR)/libmacrdna_metal.dylib; do \
		if [ -z "$$first" ]; then first="$$obj"; else objs="$$objs -object $$obj"; fi; \
	done; \
	"$(LLVM_COV)" report "$$first" $$objs \
		-instr-profile="$(COV_DIR)/coverage.profdata" \
		-ignore-filename-regex='(^|/)tests/'

clean:
	rm -rf build

# ---------------------------------------------------------------------------
# Linting and formatting
# ---------------------------------------------------------------------------

SHELLCHECK ?= shellcheck
ACTIONLINT ?= actionlint
RUFF ?= ruff
LYCHEE ?= lychee
CLANG_FORMAT ?= $(or $(shell command -v clang-format 2>/dev/null),$(firstword $(wildcard /opt/homebrew/opt/llvm@22/bin/clang-format /opt/homebrew/opt/llvm/bin/clang-format /usr/local/opt/llvm@22/bin/clang-format /usr/local/opt/llvm/bin/clang-format)),clang-format)
GIT_CLANG_FORMAT ?= $(or $(shell command -v git-clang-format 2>/dev/null),$(firstword $(wildcard /opt/homebrew/opt/llvm@22/bin/git-clang-format /opt/homebrew/opt/llvm/bin/git-clang-format /usr/local/opt/llvm@22/bin/git-clang-format /usr/local/opt/llvm/bin/git-clang-format)),git-clang-format)
FORMAT_BASE ?=
FORMAT_ALL ?= 0

LINT_SH_FILES := install.sh $(sort $(wildcard scripts/*.sh tests/*.sh recipes/*/*.sh))
LINT_PY_FILES := scripts/macrdna_discover.py
FORMAT_CPP_PATHS := src tests
FORMAT_CPP_EXTS := c,h,cpp,hpp,cc,mm,m

lint-sh:
	@command -v "$(SHELLCHECK)" >/dev/null 2>&1 || { echo "error: shellcheck not found (brew install shellcheck)" >&2; exit 1; }
	@echo "==> shellcheck ($(words $(LINT_SH_FILES)) scripts)"
	@"$(SHELLCHECK)" $(LINT_SH_FILES)

lint-py:
	@command -v "$(RUFF)" >/dev/null 2>&1 || { echo "error: ruff not found (brew install ruff)" >&2; exit 1; }
	@echo "==> ruff ($(LINT_PY_FILES))"
	@"$(RUFF)" check $(LINT_PY_FILES)
	@"$(RUFF)" format --check $(LINT_PY_FILES)

lint-ci:
	@command -v "$(ACTIONLINT)" >/dev/null 2>&1 || { echo "error: actionlint not found (brew install actionlint)" >&2; exit 1; }
	@echo "==> actionlint"
	@"$(ACTIONLINT)"

lint-docs:
	@command -v "$(LYCHEE)" >/dev/null 2>&1 || { echo "error: lychee not found (brew install lychee)" >&2; exit 1; }
	@echo "==> lychee (markdown links)"
	@git ls-files -- '*.md' | xargs "$(LYCHEE)" --offline --no-progress --include-fragments
lint: lint-sh lint-py lint-ci lint-docs

format:
	@command -v "$(CLANG_FORMAT)" >/dev/null 2>&1 || { echo "error: clang-format not found (brew install llvm@22 or clang-format)" >&2; exit 1; }
	@if [ "$(FORMAT_ALL)" = "1" ]; then \
		files=$$(git ls-files -- $(FORMAT_CPP_PATHS) | grep -E '\.(c|h|cpp|hpp|cc|mm|m)$$'); \
		[ -z "$$files" ] || printf '%s\n' "$$files" | xargs "$(CLANG_FORMAT)" -i; \
	else \
		command -v "$(GIT_CLANG_FORMAT)" >/dev/null 2>&1 || { echo "error: git-clang-format not found (brew install llvm@22 or clang-format)" >&2; exit 1; }; \
		ref="$(FORMAT_BASE)"; \
		if [ -z "$$ref" ]; then \
			if git rev-parse --verify origin/main >/dev/null 2>&1; then ref="origin/main"; \
			elif git rev-parse --verify main >/dev/null 2>&1; then ref="main"; \
			else ref="HEAD~1"; fi; \
		fi; \
		base=$$(git merge-base HEAD "$$ref" 2>/dev/null || echo "$$ref"); \
		if ! git rev-parse --verify "$$base^{commit}" >/dev/null 2>&1; then \
			echo "==> git-clang-format skipped (base ref '$$base' unavailable)"; \
		else \
			rc=0; \
			"$(GIT_CLANG_FORMAT)" --binary "$(CLANG_FORMAT)" --force --extensions "$(FORMAT_CPP_EXTS)" "$$base" -- $(FORMAT_CPP_PATHS) || rc=$$?; \
			[ $$rc -eq 0 ] || [ $$rc -eq 1 ] || exit $$rc; \
		fi; \
	fi
	@if command -v "$(RUFF)" >/dev/null 2>&1; then \
		"$(RUFF)" format $(LINT_PY_FILES); \
	fi

format-check:
	@command -v "$(CLANG_FORMAT)" >/dev/null 2>&1 || { echo "error: clang-format not found (brew install llvm@22 or clang-format)" >&2; exit 1; }
	@if [ "$(FORMAT_ALL)" = "1" ]; then \
		files=$$(git ls-files -- $(FORMAT_CPP_PATHS) | grep -E '\.(c|h|cpp|hpp|cc|mm|m)$$'); \
		[ -z "$$files" ] || printf '%s\n' "$$files" | xargs "$(CLANG_FORMAT)" --dry-run --Werror; \
	else \
		command -v "$(GIT_CLANG_FORMAT)" >/dev/null 2>&1 || { echo "error: git-clang-format not found (brew install llvm@22 or clang-format)" >&2; exit 1; }; \
		ref="$(FORMAT_BASE)"; \
		if [ -z "$$ref" ]; then \
			if git rev-parse --verify origin/main >/dev/null 2>&1; then ref="origin/main"; \
			elif git rev-parse --verify main >/dev/null 2>&1; then ref="main"; \
			else ref="HEAD~1"; fi; \
		fi; \
		base=$$(git merge-base HEAD "$$ref" 2>/dev/null || echo "$$ref"); \
		if ! git rev-parse --verify "$$base^{commit}" >/dev/null 2>&1; then \
			echo "==> git-clang-format skipped (base ref '$$base' unavailable)"; \
		else \
			echo "==> git-clang-format --diff $$base"; \
			out=$$("$(GIT_CLANG_FORMAT)" --binary "$(CLANG_FORMAT)" --diff --extensions "$(FORMAT_CPP_EXTS)" "$$base" -- $(FORMAT_CPP_PATHS)); \
			rc=$$?; \
			if [ $$rc -ne 0 ] || printf '%s\n' "$$out" | grep -q '^diff --git '; then \
				printf '%s\n' "$$out"; \
				echo "error: C/C++ formatting mismatch; run 'make format' to fix" >&2; \
				exit 1; \
			fi; \
		fi; \
	fi
	@command -v "$(RUFF)" >/dev/null 2>&1 || { echo "error: ruff not found (brew install ruff)" >&2; exit 1; }
	@echo "==> ruff format --check ($(LINT_PY_FILES))"
	@"$(RUFF)" format --check $(LINT_PY_FILES)

# ---------------------------------------------------------------------------
# Fuzzing (libFuzzer + ASan/UBSan)
# ---------------------------------------------------------------------------

FUZZ_DIR := build/fuzz
FUZZ_SECONDS ?= 10
FUZZ_UNAME_S := $(shell uname -s)
FUZZ_CC ?= $(or $(firstword $(wildcard /opt/homebrew/opt/llvm@22/bin/clang /opt/homebrew/opt/llvm/bin/clang /usr/local/opt/llvm@22/bin/clang /usr/local/opt/llvm/bin/clang)),clang)
FUZZ_CXX ?= $(or $(firstword $(wildcard /opt/homebrew/opt/llvm@22/bin/clang++ /opt/homebrew/opt/llvm/bin/clang++ /usr/local/opt/llvm@22/bin/clang++ /usr/local/opt/llvm/bin/clang++)),clang++)
FUZZ_OS_FLAGS := $(if $(filter Darwin,$(FUZZ_UNAME_S)),$(MACOS_MIN_FLAG),-D_GNU_SOURCE)
FUZZ_CFLAGS := $(FUZZ_OS_FLAGS) -std=gnu11 $(STRICT_C_WARN) -O1 -g -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer -Isrc
FUZZ_CXXFLAGS := $(FUZZ_OS_FLAGS) -std=c++20 $(STRICT_CXX_WARN) -O1 -g -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer -Isrc
FUZZ_BINS := $(FUZZ_DIR)/fuzz_wire $(FUZZ_DIR)/fuzz_power_config $(FUZZ_DIR)/fuzz_cli_json
ifeq ($(FUZZ_UNAME_S),Darwin)
FUZZ_BINS += $(FUZZ_DIR)/fuzz_bar_trap
endif

$(FUZZ_DIR)/fuzz_wire: tests/fuzz/fuzz_wire.c src/macrdna_wire.c src/macrdna_wire.h
	@mkdir -p $(FUZZ_DIR)
	$(FUZZ_CC) $(FUZZ_CFLAGS) tests/fuzz/fuzz_wire.c src/macrdna_wire.c -lpthread -o $@

$(FUZZ_DIR)/fuzz_bar_trap: tests/fuzz/fuzz_bar_trap.c src/macrdna_bar_trap.c src/macrdna_bar_trap.h
	@mkdir -p $(FUZZ_DIR)
	$(FUZZ_CC) $(FUZZ_CFLAGS) tests/fuzz/fuzz_bar_trap.c src/macrdna_bar_trap.c -lpthread -o $@

$(FUZZ_DIR)/fuzz_power_config: tests/fuzz/fuzz_power_config.c src/macrdna_power_config.c src/macrdna_power_config.h src/macrdna_wire.h
	@mkdir -p $(FUZZ_DIR)
	$(FUZZ_CC) $(FUZZ_CFLAGS) tests/fuzz/fuzz_power_config.c src/macrdna_power_config.c -o $@

$(FUZZ_DIR)/fuzz_cli_json: tests/fuzz/fuzz_cli_json.cpp src/cli/json.cpp src/cli/json.h
	@mkdir -p $(FUZZ_DIR)
	$(FUZZ_CXX) $(FUZZ_CXXFLAGS) tests/fuzz/fuzz_cli_json.cpp src/cli/json.cpp -o $@

fuzz: $(FUZZ_BINS)
	@for bin in $(FUZZ_BINS); do \
		echo "==> $$bin (-max_total_time=$(FUZZ_SECONDS))"; \
		./$$bin -max_total_time=$(FUZZ_SECONDS) -artifact_prefix="$(FUZZ_DIR)/" -print_final_stats=1 || exit 1; \
	done

EMBED_FIRMWARE := 0
include Makefile

MACOS_MIN_VERSION ?= 15.0

MACRDNA_BUILD := build-macrdna
MACRDNA_DRIVER_OBJS := $(call upstream_objs,$(MACRDNA_BUILD))
MACRDNA_LINUXU_SRCS := $(filter-out \
	linuxu/src/shims/dext_alloc.c \
	linuxu/src/shims/dext_errno.c \
	linuxu/src/shims/dext_stdio.c \
	linuxu/src/shims/dext_sync.c \
	linuxu/src/shims/dext_threads.c \
	linuxu/src/shims/dext_time.c,$(LINUXU_SRCS))
MACRDNA_LINUXU_OBJS := $(addprefix $(MACRDNA_BUILD)/linuxu/,$(MACRDNA_LINUXU_SRCS:linuxu/src/%.c=%.o)) \
	$(addprefix $(MACRDNA_BUILD)/linuxu/,$(addsuffix .o,$(HELPER_OBJ_NAMES))) \
	$(MACRDNA_BUILD)/gen/fw_rodata_generated.o
MACRDNA_LIB := $(MACRDNA_BUILD)/libmacamgdu-macrdna.a

MACRDNA_CFLAGS := $(KERNEL_OPTFLAGS) -std=gnu11 -D__KERNEL__ \
	-DCONFIG_DRM_FBDEV_OVERALLOC=0 -DLINUXU_DEXT_DK=1 \
	-include linux/autoconf.h -ftrivial-auto-var-init=zero \
	-w -MMD -MP -Wno-incompatible-function-pointer-types \
	-include rt/device_string.h -mstrict-align \
	-mmacosx-version-min=$(MACOS_MIN_VERSION)

$(MACRDNA_DRIVER_OBJS) $(MACRDNA_LINUXU_OBJS): linuxu/headers/rt/device_string.h
$(eval $(call compile_rules,$(MACRDNA_BUILD),MACRDNA_CFLAGS))
$(foreach h,$(UPSTREAM_HELPERS),$(eval $(call helper_rule,$(MACRDNA_BUILD),MACRDNA_CFLAGS,$(word 1,$(subst :, ,$(h))),$(word 2,$(subst :, ,$(h))))))

$(MACRDNA_BUILD)/driver/amdgpu/gmc_v12_0.o: MACRDNA_CFLAGS += -Damdgpu_gmc_gart_location=rt_amdgpu_gmc_gart_location
$(MACRDNA_BUILD)/driver/display/dmub/src/dmub_srv.o: MACRDNA_CFLAGS += -include rt/dmub_inbox.h
$(MACRDNA_BUILD)/driver/display/dmub/src/dmub_srv.o: linuxu/headers/rt/dmub_inbox.h
$(addprefix $(MACRDNA_BUILD)/driver/,$(FOLDED_ASSERT_OBJECTS)): MACRDNA_CFLAGS += -O2 -fno-strict-aliasing
$(MACRDNA_BUILD)/linuxu/shims/kfifo.o: MACRDNA_CFLAGS += -include linux/kernel.h -include linux/bug.h
$(MACRDNA_BUILD)/linuxu/shims/sort.o: MACRDNA_CFLAGS += -include linux/compiler.h -include linux/preempt.h

$(MACRDNA_BUILD)/gen/fw_rodata_generated.o: $(FW_GEN) linuxu/src/fw/fw_rodata.h
	@mkdir -p $(dir $@)
	$(CC) $(MACRDNA_CFLAGS) $(INCPATHS) -Ilinuxu/src -c $< -o $@

lib-macrdna: $(MACRDNA_DRIVER_OBJS) $(MACRDNA_LINUXU_OBJS)
	@mkdir -p $(MACRDNA_BUILD)
	@rm -f $(MACRDNA_LIB).tmp
	@ar rcs $(MACRDNA_LIB).tmp $(MACRDNA_DRIVER_OBJS) $(MACRDNA_LINUXU_OBJS)
	@mv $(MACRDNA_LIB).tmp $(MACRDNA_LIB)
	@echo "lib-macrdna: OK ($$(du -h $(MACRDNA_LIB) | cut -f1))"

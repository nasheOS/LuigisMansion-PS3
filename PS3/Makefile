# LuigisMansion PS3 (Cell SDK 475) build. Run under msys64 bash in this folder:
#   CELL_SDK=/C/usr/local/cell make
# Produces lm_ps3.self (fake-signable with make_fself for CFW/HEN; see README.md).
# The VS2012/ProDG project (LuigisMansionPS3.vcxproj) builds the same sources.

CELL_SDK ?= /C/usr/local/cell
CELL_MK_DIR ?= $(CELL_SDK)/samples/mk
include $(CELL_MK_DIR)/sdk.makedef.mk
include $(CELL_MK_DIR)/sdk.makedef-cg.mk

ROOT := ..
SMS_STAGE ?= $(ROOT)/Reference/sms-xenon-languages/sms-xenon-source

# --- sources -----------------------------------------------------------------
PPU_SRCS := \
	$(ROOT)/Source/ps3/main_ps3.cpp \
	$(ROOT)/Source/ps3/audio_ps3.cpp \
	$(ROOT)/Source/ps3/lm_gx_platform_ps3.cpp \
	$(ROOT)/Source/ps3/lm_language_ps3.cpp \
	$(ROOT)/Source/ps3/fiber_ps3.c \
	$(ROOT)/Source/runtime/boot.cpp \
	$(ROOT)/Source/runtime/log.cpp \
	$(ROOT)/Source/runtime/mmio.cpp \
	$(ROOT)/Source/runtime/ppc_runtime.cpp \
	$(ROOT)/Source/runtime/prof.cpp \
	$(ROOT)/Source/hle/hle_aram.cpp \
	$(ROOT)/Source/hle/hle_audio.cpp \
	$(ROOT)/Source/hle/hle_card.cpp \
	$(ROOT)/Source/hle/hle_card_pad.cpp \
	$(ROOT)/Source/hle/hle_dvd.cpp \
	$(ROOT)/Source/hle/hle_fasttest.cpp \
	$(ROOT)/Source/hle/hle_gx.cpp \
	$(ROOT)/Source/hle/hle_os.cpp \
	$(ROOT)/Source/hle/hle_perf.cpp \
	$(ROOT)/Source/hle/hle_thread.cpp \
	$(ROOT)/Source/hle/hle_util.cpp \
	$(ROOT)/Source/hle/hle_vi.cpp \
	$(ROOT)/Source/hle/hle_widescreen.cpp \
	$(ROOT)/Source/gx/present.cpp \
	$(ROOT)/Source/gx/lm_gx_glue.cpp \
	$(ROOT)/Source/gxrsx/rsx_gx_render.cpp \
	$(ROOT)/Source/gxrsx/rsx_gx_vertices.cpp \
	$(ROOT)/Source/gxrsx/rsx_gx_tex.cpp \
	$(ROOT)/Source/thirdparty/sms_gx/platform/gx/src/gx_api.cpp \
	$(ROOT)/Source/thirdparty/sms_gx/platform/gx/src/gx_fifo.cpp \
	$(ROOT)/Source/thirdparty/sms_gx/platform/gx/src/gx_vert.cpp \
	$(ROOT)/Source/thirdparty/sms_gx/xenon/gx/xe_gx_codec.cpp \
	$(ROOT)/Source/thirdparty/sms_audio/dsp_mixer.cpp

# Recompiled game code (Tools/recomp output): Builds/gen/*.cpp when present, else the stub tables.
GEN_SRCS := $(wildcard $(ROOT)/Builds/gen/*.cpp)
ifeq ($(GEN_SRCS),)
GEN_SRCS := stub/lm_table_stub.cpp
$(warning Builds/gen not found: linking the stub tables (boot will stop at the entry call). \
See README.md to generate the real code from your disc.)
endif
PPU_SRCS += $(GEN_SRCS)

PPU_TARGET := lm_ps3.elf

VER := $(shell head -1 $(ROOT)/VERSION.txt 2>/dev/null || echo dev)
GCC_PPU_CXXFLAGS += -DLM_PS3 -DTARGET_PC -DGEKKO -DLM_VERSION="\"$(VER)-ps3\"" \
	-mfused-madd \
	-I$(ROOT)/Source/ps3/shim \
	-I$(ROOT)/Source/thirdparty/sms_gx/platform/gx/include \
	-I$(ROOT)/Source/thirdparty/sms_gx/platform/gx/port_include \
	-I$(SMS_STAGE)/src/port_include \
	-I$(SMS_STAGE)/decomp/libs/dolphin/include \
	-I$(SMS_STAGE)/src \
	-I$(ROOT)/Source/thirdparty/sms_gx/platform/gx/src \
	-I$(ROOT)/Source/runtime \
	-I$(ROOT)/Source/gxrsx \
	-I$(ROOT)/Source
GCC_PPU_CFLAGS += -DLM_PS3

PPU_LIBS += $(CELL_TARGET_PATH)/ppu/lib/libgcm_cmd.a \
			$(CELL_TARGET_PATH)/ppu/lib/libgcm_sys_stub.a
PPU_LDLIBS += -lsysmodule_stub -lsysutil_stub -lio_stub -laudio_stub -lrtc_stub -lfs_stub -lm
PPU_LDFLAGS += -Wl,--strip-unused

# --- shaders (offline sce-cgc + objcopy binary embedding) --------------------
SHADER_BINS := lm_vs.vpo blit_vs.vpo blit_fp.fpo clear_fp.fpo depthpack_fp.fpo \
	lm_fp1_0.fpo lm_fp2_0.fpo lm_fp3_0.fpo lm_fp4_0.fpo lm_fp6_0.fpo lm_fp8_0.fpo \
	lm_fp1_1.fpo lm_fp2_1.fpo lm_fp3_1.fpo lm_fp4_1.fpo
SHADER_OBJS := $(addprefix $(OBJS_DIR)/shaders/,$(SHADER_BINS:.fpo=.o))
SHADER_OBJS := $(SHADER_OBJS:.vpo=.o)

$(OBJS_DIR)/shaders/shaders.stamp: $(ROOT)/Source/gxrsx/shaders/lm_fp.cg $(ROOT)/Source/gxrsx/shaders/lm_vs.cg \
		$(ROOT)/Source/gxrsx/shaders/blit_vs.cg $(ROOT)/Source/gxrsx/shaders/blit_fp.cg \
		$(ROOT)/Source/gxrsx/shaders/clear_fp.cg $(ROOT)/Source/gxrsx/shaders/depthpack_fp.cg \
		build_shaders.sh
	@mkdir -p $(dir $@)
	bash build_shaders.sh $(OBJS_DIR)/shaders $(CELL_SDK)
	@touch $@

$(SHADER_OBJS): $(OBJS_DIR)/shaders/shaders.stamp

# The fiber context switch (uppercase .S: the mk files only pattern %.s): preprocessed asm.
FIBER_ASM_OBJ := $(OBJS_DIR)/fiber_switch.ppu.o
$(FIBER_ASM_OBJ): $(ROOT)/Source/ps3/fiber_switch.S
	@mkdir -p $(dir $@)
	$(PPU_CCAS) -c $(PPU_ASFLAGS) $< -o $@

include $(CELL_MK_DIR)/sdk.target.mk

PPU_OBJS += $(SHADER_OBJS) $(FIBER_ASM_OBJ)
# The elf rule's prerequisites were fixed at include time; depend on the extra objects explicitly.
$(PPU_TARGET): $(SHADER_OBJS) $(FIBER_ASM_OBJ)

clean-local: ppu-clean ppu-prx-clean spu-clean cg-clean $(MK_TARGET_CLEAN) user-clean clean-objs
	rm -rf $(OBJS_DIR)/shaders

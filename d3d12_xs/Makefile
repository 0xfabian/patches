MODULE_CFLAGS += $(shell pkg-config --cflags vulkan)
MODULE_LDLIBS += $(shell pkg-config --libs vulkan) -ldl

GLSLANG ?= glslangValidator
PYTHON ?= python3

include ../common.mk

$(BUILD_DIR)/replacement_vs.spv: shaders/replacement.vert shaders/replacement_common.glsl
	@mkdir -p $(@D)
	@printf "  GLSL     %s\n" "$<"
	@$(GLSLANG) --quiet -V --target-env vulkan1.3 -Ishaders -o $@ $<

$(BUILD_DIR)/replacement_ps.spv: shaders/replacement.frag shaders/replacement_common.glsl
	@mkdir -p $(@D)
	@printf "  GLSL     %s\n" "$<"
	@$(GLSLANG) --quiet -V --target-env vulkan1.3 -Ishaders -o $@ $<

$(BUILD_DIR)/replacement_cs.spv: shaders/skinning.comp
	@mkdir -p $(@D)
	@printf "  GLSL     %s\n" "$<"
	@$(GLSLANG) --quiet -V --target-env vulkan1.1 -o $@ $<

$(BUILD_DIR)/replacement_shaders.h: $(addprefix $(BUILD_DIR)/replacement_,$(addsuffix .spv,vs ps cs))
	@$(PYTHON) -c 'from pathlib import Path; import struct; print("\n".join("static const uint32_t replacement_"+s+"[]={"+",".join(hex(x[0]) for x in struct.iter_unpack("<I",Path("build/replacement_"+s+".spv").read_bytes()))+"};" for s in ("vs","ps","cs")))' > $@.tmp
	@mv $@.tmp $@

$(BUILD_DIR)/d3d12_xs.o: $(BUILD_DIR)/replacement_shaders.h

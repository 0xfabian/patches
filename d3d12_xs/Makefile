MODULE_CFLAGS += $(shell pkg-config --cflags vulkan)
MODULE_LDLIBS += $(shell pkg-config --libs vulkan) -ldl
GLSLANG ?= glslangValidator
PYTHON ?= python3

include ../common.mk

$(BUILD_DIR)/replacement_vs.spv: shaders/replacement.vert shaders/replacement_common.glsl shaders/geometry_normal.glsl
	@mkdir -p $(@D)
	@printf "  GLSL     %s\n" "$<"
	@$(GLSLANG) --quiet -V --target-env vulkan1.3 -Ishaders -o $@ $<

$(BUILD_DIR)/replacement_ps.spv: shaders/replacement.frag shaders/replacement_common.glsl shaders/geometry_normal.glsl
	@mkdir -p $(@D)
	@printf "  GLSL     %s\n" "$<"
	@$(GLSLANG) --quiet -V --target-env vulkan1.3 -Ishaders -o $@ $<

$(BUILD_DIR)/replacement_cs.spv: shaders/skinning.comp shaders/geometry_normal.glsl
	@mkdir -p $(@D)
	@printf "  GLSL     %s\n" "$<"
	@$(GLSLANG) --quiet -V --target-env vulkan1.1 -Ishaders -o $@ $<

# Embed each shader separately so the graphics and compute code do not
# have to rebuild when an unrelated shader changes.
$(BUILD_DIR)/replacement_%.h: $(BUILD_DIR)/replacement_%.spv
	@printf "  SPIRV    %s\n" "$<"
	@$(PYTHON) -c 'from pathlib import Path; import struct, sys; data = Path(sys.argv[1]).read_bytes(); print("static const uint32_t replacement_"+sys.argv[2]+"[]={"+",".join(hex(x[0]) for x in struct.iter_unpack("<I", data))+"};")' "$<" "$*" > $@.tmp
	@mv $@.tmp $@

$(BUILD_DIR)/vulkan/device.o: $(BUILD_DIR)/replacement_vs.h $(BUILD_DIR)/replacement_ps.h
$(BUILD_DIR)/debug/skinning.o: $(BUILD_DIR)/replacement_cs.h

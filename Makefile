CC ?= cc
CFLAGS ?= -O3 -g -march=native -mtune=native

CFLAGS += -std=c11 -Wall -Wextra -Wpedantic -Wformat=2 \
          -Wshadow -Wstrict-prototypes -fPIC -pthread
CFLAGS += -mtls-dialect=gnu2

CPPFLAGS += -isystem ../loader/include
LDFLAGS += -shared -pthread
LDLIBS += -lm

SOURCES := $(filter-out src/game_file.c src/xgamesave.c src/bcpack.c,$(wildcard src/*.c))
MODULES := $(patsubst src/%.c,%.so,$(SOURCES))

.PHONY: all debug clean

all: $(MODULES)

debug:
	$(MAKE) clean
	$(MAKE) CFLAGS='$(CFLAGS) -O0 -g3' all

%.so: src/%.c ../loader/include/iat_patch.h \
              ../loader/include/pe_abi.h \
              ../loader/include/host.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $< $(LDLIBS)

clean:
	rm -f *.so
	rm -rf build

synch.so xcrdapi.so: src/game_path.h
sysinfo.so processthreads.so: src/win32_error.h

# Preserve the original synch.so export/handle registry, without textual .inc inclusion.
synch.so: src/synch.c src/game_file.c src/xgamesave.c \
          src/game_file.h src/win32_error.h \
          src/xgamesave.h src/xgame.h src/xuser.h \
          src/guest_thread.h \
          sysinfo.so \
          ../loader/include/iat_patch.h \
          ../loader/include/pe_abi.h \
          ../loader/include/host.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ \
		src/synch.c src/game_file.c src/xgamesave.c \
		-L. -Wl,-rpath,'$$ORIGIN' -l:sysinfo.so $(LDLIBS)

# Modules using the shared Win32 last-error state.
processthreads.so: sysinfo.so
processthreads.so: LDLIBS += -L. -Wl,-rpath,'$$ORIGIN' -l:sysinfo.so
$(MODULES): src/patch_diagnostics.h

# SDL3 window backend
window.so: CPPFLAGS += $(shell pkg-config --cflags sdl3)
window.so: LDLIBS += $(shell pkg-config --libs sdl3)

# D3D12 graphics backend
d3d12_xs.so: CPPFLAGS += $(shell pkg-config --cflags vulkan)
d3d12_xs.so: LDLIBS += $(shell pkg-config --libs vulkan) -ldl

crt_stdio.so crt_time.so: CFLAGS += -Wno-format-nonliteral

# DirectStorage backend with integrated BCPack decoder.
xcrdapi.so: LDLIBS += -lz -luring
xcrdapi.so: src/xcrdapi.c src/bcpack.c src/bcpack.h \
            src/game_path.h \
            ../loader/include/iat_patch.h \
            ../loader/include/pe_abi.h \
            ../loader/include/host.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ \
		src/xcrdapi.c src/bcpack.c $(LDLIBS)

LIBREMPEG_DIR ?= $(HOME)/librempeg

bink2scarlett.so: CPPFLAGS += -I$(LIBREMPEG_DIR)
bink2scarlett.so: LDFLAGS += -Wl,-Bsymbolic

bink2scarlett.so: LDLIBS += \
    -Wl,--start-group \
    $(LIBREMPEG_DIR)/libavformat/libavformat.a \
    $(LIBREMPEG_DIR)/libavcodec/libavcodec.a \
    $(LIBREMPEG_DIR)/libavutil/libavutil.a \
    -Wl,--end-group \
    -lm -lz -pthread -ldl

# Direct SPIR-V compilation. No DXBC/DXIL or vkd3d dependency.
GLSLANG ?= glslangValidator
PYTHON ?= python3

build/replacement_vs.spv: shaders/replacement.vert shaders/replacement_common.glsl
	mkdir -p build
	$(GLSLANG) -V --target-env vulkan1.3 -Ishaders -o $@ $<

build/replacement_ps.spv: shaders/replacement.frag shaders/replacement_common.glsl
	mkdir -p build
	$(GLSLANG) -V --target-env vulkan1.3 -Ishaders -o $@ $<

build/replacement_cs.spv: shaders/skinning.comp
	mkdir -p build
	$(GLSLANG) -V --target-env vulkan1.1 -o $@ $<

build/replacement_shaders.h: build/replacement_vs.spv build/replacement_ps.spv build/replacement_cs.spv
	$(PYTHON) -c 'from pathlib import Path; import struct; print("\n".join("static const uint32_t replacement_"+s+"[]={"+",".join(hex(x[0]) for x in struct.iter_unpack("<I",Path("build/replacement_"+s+".spv").read_bytes()))+"};" for s in ("vs","ps","cs")))' > $@.tmp
	mv $@.tmp $@

d3d12_xs.so: src/d3d12_xs.c build/replacement_shaders.h ../loader/include/iat_patch.h ../loader/include/pe_abi.h ../loader/include/host.h
	$(CC) $(CPPFLAGS) -Ibuild $(CFLAGS) $(LDFLAGS) -o $@ src/d3d12_xs.c $(LDLIBS)

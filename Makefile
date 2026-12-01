CC ?= cc
CFLAGS ?= -O2 -g

CFLAGS += -std=c11 -Wall -Wextra -Wpedantic -Wformat=2 \
          -Wshadow -Wstrict-prototypes -fPIC -pthread

CPPFLAGS += -isystem ../loader/include
LDFLAGS += -shared -pthread
LDLIBS += -lm

SOURCES := $(filter-out src/game_file.c src/xgamesave.c,$(wildcard src/*.c))
MODULES := $(patsubst src/%.c,%.so,$(SOURCES))

.PHONY: all debug clean

all: $(MODULES)

debug:
	$(MAKE) clean
	$(MAKE) CFLAGS='$(CFLAGS) -O0 -g3 -DENABLE_LOGGING' all

%.so: src/%.c ../loader/include/iat_patch.h \
              ../loader/include/pe_abi.h \
              ../loader/include/host.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $< $(LDLIBS)

clean:
	rm -f *.so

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
d3d12_xs.so: CPPFLAGS += $(shell pkg-config --cflags libvkd3d libvkd3d-utils | sed 's/-I/-isystem /g')
d3d12_xs.so: LDLIBS += $(shell pkg-config --libs libvkd3d libvkd3d-utils)

crt_stdio.so crt_time.so: CFLAGS += -Wno-format-nonliteral

xcrdapi.so: LDLIBS += -lz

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

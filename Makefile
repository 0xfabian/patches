CC ?= cc
CFLAGS ?= -O2 -g

CFLAGS += -std=c11 -Wall -Wextra -Wpedantic -Wformat=2 \
          -Wshadow -Wstrict-prototypes -fPIC -pthread

CPPFLAGS += -isystem ../loader/include
LDFLAGS += -shared -pthread
LDLIBS += -lm

SOURCES := $(wildcard src/*.c)
MODULES := $(patsubst src/%.c,%.so,$(SOURCES))

.PHONY: all clean

all: $(MODULES)

%.so: src/%.c ../loader/include/iat_patch.h \
              ../loader/include/pe_abi.h \
              ../loader/include/host.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $< $(LDLIBS)

clean:
	rm -f *.so

sysinfo.so synch.so xcrdapi.so: src/game_path.h
synch.so: src/game_file.inc

# SDL3 window backend
window.so: CPPFLAGS += $(shell pkg-config --cflags sdl3)
window.so: LDLIBS += $(shell pkg-config --libs sdl3)

# D3D12 graphics backend
d3d12_xs.so: CPPFLAGS += $(shell pkg-config --cflags libvkd3d libvkd3d-utils | sed 's/-I/-isystem /g')
d3d12_xs.so: LDLIBS += $(shell pkg-config --libs libvkd3d libvkd3d-utils)

crt_stdio.so: CFLAGS += -Wno-format-nonliteral

xcrdapi.so: LDLIBS += -lz

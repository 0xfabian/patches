CC ?= cc
CFLAGS ?= -O2 -g
CFLAGS += -std=c11 -Wall -Wextra -Wpedantic -Wformat=2 -Wshadow -Wstrict-prototypes -fPIC -pthread
CPPFLAGS += -isystem ../loader/include
LDFLAGS += -shared -pthread -lm

SOURCES := $(wildcard src/*.c)
MODULES := $(patsubst src/%.c,%.so,$(SOURCES))

.PHONY: all clean

all: $(MODULES)

%.so: src/%.c ../loader/include/iat_patch.h ../loader/include/pe_abi.h ../loader/include/host.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $< $(LDLIBS)

clean:
	rm -f $(MODULES)

sysinfo.so synch.so xcrdapi.so: src/game_path.h
synch.so: src/game_file.inc

window.so: CPPFLAGS += $(shell pkg-config --cflags sdl3)
window.so: LDLIBS += $(shell pkg-config --libs sdl3)

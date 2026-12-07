LIBREMPEG_DIR ?= $(HOME)/librempeg
MODULE_CFLAGS += -I$(LIBREMPEG_DIR) $(shell pkg-config --cflags sdl3)
MODULE_LDFLAGS += -Wl,-Bsymbolic
MODULE_LDLIBS += -Wl,--start-group \
    $(LIBREMPEG_DIR)/libavformat/libavformat.a \
    $(LIBREMPEG_DIR)/libavcodec/libavcodec.a \
    $(LIBREMPEG_DIR)/libavutil/libavutil.a \
    -Wl,--end-group -lm -lz -pthread -ldl

include ../common.mk

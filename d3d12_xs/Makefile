MODULE_CFLAGS += -iquote $(CURDIR)/include
MODULE_CFLAGS += $(shell pkg-config --cflags vulkan)
MODULE_LDLIBS += $(shell pkg-config --libs vulkan)

include ../common.mk

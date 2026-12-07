PATCH_ROOT := $(abspath $(dir $(lastword $(MAKEFILE_LIST))))
MODULE_PATH := $(patsubst $(PATCH_ROOT)/%,%,$(CURDIR))
MODULE := $(subst /,-,$(MODULE_PATH))

TARGET := $(MODULE).so
SOURCE_DIR := src
BUILD_DIR := build
LIB_DIR := $(PATCH_ROOT)/lib

LOADER_INCLUDE ?= $(PATCH_ROOT)/../loader/include

include $(PATCH_ROOT)/dependencies.mk

REQUIRES := $(deps_$(MODULE_PATH))
DEP_LIBS := $(addprefix $(LIB_DIR)/,$(addsuffix .so,$(subst /,-,$(REQUIRES))))
REL_LIB := $(if $(findstring /,$(MODULE_PATH)),../../lib,../lib)

CC ?= cc
CFLAGS ?= -O3 -g -march=native -mtune=native
DEBUG ?= 0

ifeq ($(DEBUG),1)
    OPT_FLAGS := $(filter-out -O% -g%,$(CFLAGS)) -O0 -g3 -DLOG_VERBOSE
else
    OPT_FLAGS := $(CFLAGS)
endif

COMPILE_FLAGS := $(OPT_FLAGS) -std=c11 -Wall -Wextra -Wpedantic -Wformat=2 \
                 -Wshadow -Wstrict-prototypes -fPIC -pthread -mtls-dialect=gnu2 \
                 -isystem $(LOADER_INCLUDE) -I$(PATCH_ROOT)/include -Iinclude -I$(BUILD_DIR) \
                 -DLOG_MODULE='"$(MODULE)"' $(MODULE_CFLAGS)

LINK_FLAGS := $(LDFLAGS) -shared -pthread -Wl,-soname,$(TARGET) \
              -Wl,-rpath,'$$ORIGIN:$$ORIGIN/$(REL_LIB)' $(MODULE_LDFLAGS)

LINK_LIBS := $(addprefix -l:,$(notdir $(DEP_LIBS))) $(MODULE_LDLIBS) $(LDLIBS) -lm

SOURCES := $(sort $(shell find $(SOURCE_DIR) -type f -name '*.c'))
HEADERS := $(sort $(shell find $(SOURCE_DIR) -type f -name '*.h'; if [ -d include ]; then find include -type f -name '*.h'; fi))
LOADER_HEADERS := $(wildcard $(LOADER_INCLUDE)/*.h)
BUILD_RULES := Makefile $(PATCH_ROOT)/common.mk $(PATCH_ROOT)/dependencies.mk
OBJECTS := $(patsubst $(SOURCE_DIR)/%.c,$(BUILD_DIR)/%.o,$(SOURCES))
DEPS := $(OBJECTS:.o=.d)
MODE := $(BUILD_DIR)/.mode-$(DEBUG)

.DEFAULT_GOAL := all
.PHONY: all install debug clean format format-check dependencies
.DELETE_ON_ERROR:

all: $(TARGET)

ifneq ($(strip $(REQUIRES)),)
ifneq ($(DEPS_READY),1)
dependencies:
	@$(MAKE) --no-print-directory -C $(PATCH_ROOT) $(REQUIRES)

$(DEP_LIBS): | dependencies
	@test -f $@
endif
endif

$(TARGET): $(OBJECTS) $(DEP_LIBS) $(BUILD_RULES)
	@printf "  LD       %s\n" "$(MODULE)/$@"
	@$(CC) $(LINK_FLAGS) -o $@ $(OBJECTS) -L$(LIB_DIR) $(LINK_LIBS)
	@printf "  SUCCESS  %s\n" "$@"

$(MODE):
	@mkdir -p $(@D)
	@rm -f $(BUILD_DIR)/.mode-*
	@touch $@

$(BUILD_DIR)/%.o: $(SOURCE_DIR)/%.c $(MODE) $(LOADER_HEADERS) $(BUILD_RULES)
	@mkdir -p $(@D)
	@printf "  CC       %s/%s\n" "$(MODULE)" "$<"
	@$(CC) $(COMPILE_FLAGS) -MMD -MP -c $< -o $@

install: $(TARGET)
	@mkdir -p $(LIB_DIR)
	@cmp -s $(TARGET) $(LIB_DIR)/$(TARGET) || { \
		cp $(TARGET) $(LIB_DIR)/$(TARGET).tmp && \
		mv -f $(LIB_DIR)/$(TARGET).tmp $(LIB_DIR)/$(TARGET); \
	}

debug:
	@$(MAKE) --no-print-directory DEBUG=1 all

clean:
	@printf "  CLEAN    %s\n" "$(MODULE)"
	@rm -rf $(BUILD_DIR) $(TARGET) $(LIB_DIR)/$(TARGET)

format:
	@set -e; for file in $(SOURCES) $(HEADERS); do \
		printf "  FORMAT   %s\n" "$(MODULE_PATH)/$$file"; \
		clang-format -i "$$file"; \
	done

format-check:
	@set -e; for file in $(SOURCES) $(HEADERS); do \
		printf "  CHECK    %s\n" "$(MODULE_PATH)/$$file"; \
		clang-format --dry-run --Werror "$$file"; \
	done

-include $(DEPS)

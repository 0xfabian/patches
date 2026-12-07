MODULES := $(sort $(patsubst %/Makefile,%,$(wildcard */Makefile */*/Makefile)))

HEADERS := $(sort $(shell find include -type f -name '*.h'))

include dependencies.mk

.DEFAULT_GOAL := all
.PHONY: all debug clean format format-check $(MODULES)

all: $(MODULES)

$(foreach module,$(MODULES),$(eval $(module): $(deps_$(module))))

$(MODULES):
	@$(MAKE) --no-print-directory -C $@ DEPS_READY=1 install

debug:
	@$(MAKE) --no-print-directory DEBUG=1 all

clean:
	@set -e; for module in $(MODULES); do \
		$(MAKE) --no-print-directory -C $$module clean; \
	done
	@rm -rf lib

format:
	@set -e; for file in $(HEADERS); do \
		printf "  FORMAT   %s\n" "$$file"; \
		clang-format -i "$$file"; \
	done
	@set -e; for module in $(MODULES); do \
		$(MAKE) --no-print-directory -C $$module $@; \
	done

format-check:
	@set -e; for file in $(HEADERS); do \
		printf "  CHECK    %s\n" "$$file"; \
		clang-format --dry-run --Werror "$$file"; \
	done
	@set -e; for module in $(MODULES); do \
		$(MAKE) --no-print-directory -C $$module $@; \
	done

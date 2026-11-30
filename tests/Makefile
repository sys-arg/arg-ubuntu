CC = gcc
PYTHON ?= python3
CFLAGS ?= -std=c11 -Wall -Wextra

# Register standalone tests by naming them test_*.c or test_pty_*.py.
# Add any extra objects as target prerequisites and as target-specific LDLIBS
# when libraries are needed. The product Makefile stays independent.
C_TESTS := $(patsubst tests/%.c,tests/.build/%,$(sort $(wildcard tests/test_*.c)))
PTY_TESTS := $(sort $(wildcard tests/test_pty_*.py))

.PHONY: test test-c test-pty product clean
test: test-c test-pty

# This standalone fixture test compiles the module in its test translation unit.
tests/.build/test_cgroup_manager: CPPFLAGS += $(shell pkg-config --cflags libsystemd)
tests/.build/test_cgroup_manager: LDLIBS += $(shell pkg-config --libs libsystemd)

test-c: $(C_TESTS)
	@set -e; for test in $(C_TESTS); do echo "$$test"; "$$test"; done

test-pty: product
	@set -e; for test in $(PTY_TESTS); do echo "$$test"; $(PYTHON) "$$test"; done

product:
	$(MAKE) arg

tests/.build/%: tests/%.c tests/Makefile | tests/.build
	$(CC) $(CPPFLAGS) -Iinclude $(CFLAGS) -MMD -MP -o $@ $< $(filter %.o,$^) $(LDFLAGS) $(LDLIBS)

tests/.build:
	mkdir -p $@

-include $(C_TESTS:%=%.d)

clean:
	$(RM) -r tests/.build

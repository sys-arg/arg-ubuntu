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

# Launch tests use real fork/exec and /proc with isolated systemd/Registry peers.
tests/.build/test_program_launch: include/process_manager.h include/session_manager.h src/process_manager.c src/session_manager.c
tests/.build/test_program_launch: LDFLAGS += -Wl,--wrap=stat,--wrap=faccessat,--wrap=execve,--wrap=fork,--wrap=setsid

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

tests/.build/test_arg_metrics: tests/.build/metrics.o
tests/.build/test_monitor: tests/.build/monitor.o tests/.build/metrics.o

tests/.build/metrics.o tests/.build/monitor.o: tests/.build/%.o: src/%.c tests/Makefile | tests/.build
	$(CC) $(CPPFLAGS) -Iinclude $(CFLAGS) -MMD -MP -c $< -o $@

-include tests/.build/metrics.d tests/.build/monitor.d

tests/.build/test_state_io: tests/.build/state_io.o

tests/.build/state_io.o: src/state_io.c tests/Makefile | tests/.build
	$(CC) $(CPPFLAGS) -Iinclude $(CFLAGS) -MMD -MP -c $< -o $@

-include tests/.build/state_io.d

tests/.build/test_application_registry: tests/.build/application_registry.o tests/.build/state_io.o
tests/.build/test_application_registry: LDLIBS += $(shell pkg-config --libs libsystemd json-c) -pthread
tests/.build/test_application_registry: LDFLAGS += -Wl,--wrap=open,--wrap=__open_2,--wrap=openat,--wrap=fstat,--wrap=fstatat,--wrap=calloc,--wrap=getcwd,--wrap=pread
tests/.build/test_application_registry: LDFLAGS += -Wl,--wrap=sd_bus_new,--wrap=sd_bus_set_address,--wrap=sd_bus_set_bus_client,--wrap=sd_bus_start
tests/.build/test_application_registry: LDFLAGS += -Wl,--wrap=sd_bus_set_method_call_timeout,--wrap=sd_bus_call_method_async,--wrap=sd_bus_process,--wrap=sd_bus_wait,--wrap=sd_bus_unref
tests/.build/test_application_registry: LDFLAGS += -Wl,--wrap=sd_bus_message_get_error,--wrap=sd_bus_message_read
tests/.build/application_registry.o: CPPFLAGS += $(shell pkg-config --cflags libsystemd json-c)
tests/.build/application_registry.o: src/application_registry.c tests/Makefile | tests/.build
	$(CC) $(CPPFLAGS) -Iinclude $(CFLAGS) -MMD -MP -c $< -o $@

-include tests/.build/application_registry.d

# Explicit real-user integration helper; never run automatically in test-c.
tests/.build/verify_program_launch: tests/.build/process_manager.o tests/.build/session_manager.o tests/.build/application_registry.o tests/.build/state_io.o tests/.build/cgroup_manager.o tests/.build/resource_controller.o tests/.build/policy_manager.o tests/.build/logger.o
tests/.build/verify_program_launch: LDLIBS += $(shell pkg-config --libs libsystemd json-c) -pthread
# Reuse Controller's common recipes when present in the dev merge candidate.
LAUNCH_OBJECTS := $(filter-out $(CONTROLLER_TEST_MODULES),process_manager session_manager cgroup_manager resource_controller policy_manager logger)
$(addprefix tests/.build/,$(addsuffix .o,$(LAUNCH_OBJECTS))): tests/.build/%.o: src/%.c tests/Makefile | tests/.build
	$(CC) $(CPPFLAGS) -Iinclude $(shell pkg-config --cflags libsystemd json-c) $(CFLAGS) -MMD -MP -c $< -o $@
-include $(addprefix tests/.build/,$(addsuffix .d,$(LAUNCH_OBJECTS)))

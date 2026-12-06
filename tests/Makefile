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
tests/.build/test_cgroup_manager: LDFLAGS += -Wl,--wrap=write

tests/.build/test_app_scope: src/app_scope.c include/app_scope.h src/cgroup_manager_internal.h
tests/.build/test_app_scope: LDFLAGS += -Wl,--wrap=open,--wrap=syscall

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

CONTROLLER_TEST_MODULES := controller cgroup_manager resource_controller policy_manager logger
CONTROLLER_TEST_OBJECTS := $(CONTROLLER_TEST_MODULES:%=tests/.build/%.o)
CONTROLLER_TUI_MODULES := tui layout menu theme screens screens_run screens_setup screens_weight \
	screens_monitor screens_stop screens_exit help
CONTROLLER_TUI_OBJECTS := $(CONTROLLER_TUI_MODULES:%=tests/.build/%.o)
CONTROLLER_TEST_WRAPS := arg_state_io_open arg_state_io_close arg_state_lock \
	arg_cgroup_open arg_cgroup_close arg_cgroup_observe arg_cgroup_sample arg_cgroup_confirm_absence \
	arg_resource_create arg_resource_destroy arg_resource_apply arg_resource_prepare \
	arg_resource_get arg_monitor_sample pthread_cond_wait pthread_cond_signal \
	arg_registry_create arg_registry_destroy arg_registry_begin arg_registry_collect \
	arg_registry_publish arg_registry_status arg_registry_current_view \
	arg_registry_ready_path arg_registry_dependencies arg_registry_find calloc clock_gettime
tests/.build/test_controller: $(CONTROLLER_TEST_OBJECTS) $(CONTROLLER_TUI_OBJECTS) tests/.build/state_io.o \
	tests/.build/monitor.o tests/.build/metrics.o tests/.build/application_registry.o
tests/.build/test_controller: LDLIBS += -pthread $(shell pkg-config --libs libsystemd json-c ncursesw) \
	$(CONTROLLER_TEST_WRAPS:%=-Wl,--wrap=%)
$(CONTROLLER_TEST_OBJECTS): CPPFLAGS += $(shell pkg-config --cflags libsystemd) -pthread

$(CONTROLLER_TUI_OBJECTS): CPPFLAGS += $(shell pkg-config --cflags ncursesw)
test-pty: tests/.build/test_controller

$(CONTROLLER_TEST_OBJECTS) $(CONTROLLER_TUI_OBJECTS) tests/.build/metrics.o tests/.build/monitor.o: tests/.build/%.o: src/%.c tests/Makefile | tests/.build
	$(CC) $(CPPFLAGS) -Iinclude $(CFLAGS) -MMD -MP -c $< -o $@

-include $(CONTROLLER_TEST_OBJECTS:.o=.d) $(CONTROLLER_TUI_OBJECTS:.o=.d) tests/.build/metrics.d tests/.build/monitor.d

tests/.build/test_state_io: tests/.build/state_io.o
tests/.build/test_state_manager: tests/.build/state_manager.o
tests/.build/test_lifecycle_manager: tests/.build/state_manager.o
tests/.build/test_lifecycle_manager: LDFLAGS += -Wl,--wrap=clock_gettime,--wrap=calloc,--wrap=syscall
tests/.build/test_lifecycle_manager: src/lifecycle_manager.c include/lifecycle_manager.h src/cgroup_manager_internal.h
tests/.build/test_lifecycle_process: tests/.build/state_manager.o
tests/.build/test_lifecycle_process: LDFLAGS += -Wl,--wrap=stat,--wrap=faccessat,--wrap=execve,--wrap=fork,--wrap=setsid

tests/.build/state_io.o: src/state_io.c tests/Makefile | tests/.build
	$(CC) $(CPPFLAGS) -Iinclude $(CFLAGS) -MMD -MP -c $< -o $@

tests/.build/state_manager.o: src/state_manager.c include/state_manager.h tests/Makefile | tests/.build
	$(CC) $(CPPFLAGS) -Iinclude $(CFLAGS) -MMD -MP -c $< -o $@

-include tests/.build/state_io.d
-include tests/.build/state_manager.d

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

# Opt-in integration tree with #17 and #20 sources, not automatic test-c.
tests/.build/lifecycle_window_script.h: tests/integration/close_lifecycle_window.py | tests/.build
	$(PYTHON) -c 'import json,pathlib; print("static const char lifecycle_window_script[] = " + json.dumps(pathlib.Path("$<").read_text()) + ";")' > $@

LIFECYCLE_VERIFY_SOURCES := src/lifecycle_manager.c src/state_manager.c src/app_scope.c src/process_manager.c src/session_manager.c src/application_registry.c src/cgroup_manager.c src/resource_controller.c src/state_io.c src/policy_manager.c src/logger.c
tests/.build/verify_lifecycle: tests/verify_lifecycle.c $(LIFECYCLE_VERIFY_SOURCES) tests/.build/lifecycle_window_script.h $(wildcard include/*.h) src/cgroup_manager_internal.h | tests/.build
	$(CC) $(CPPFLAGS) -Iinclude -Itests/.build $(shell pkg-config --cflags libsystemd json-c) $(CFLAGS) $(filter %.c,$^) $(LDFLAGS) $(shell pkg-config --libs libsystemd json-c) -pthread -o $@
# Explicit real-user integration helper; never run automatically in test-c.
tests/.build/verify_program_launch: tests/.build/process_manager.o tests/.build/session_manager.o tests/.build/application_registry.o tests/.build/state_io.o tests/.build/cgroup_manager.o tests/.build/resource_controller.o tests/.build/policy_manager.o tests/.build/logger.o
tests/.build/verify_program_launch: LDLIBS += $(shell pkg-config --libs libsystemd json-c) -pthread
# Reuse Controller's common recipes when present in the dev merge candidate.
LAUNCH_OBJECTS := $(filter-out $(CONTROLLER_TEST_MODULES),process_manager session_manager cgroup_manager resource_controller policy_manager logger)
$(addprefix tests/.build/,$(addsuffix .o,$(LAUNCH_OBJECTS))): tests/.build/%.o: src/%.c tests/Makefile | tests/.build
	$(CC) $(CPPFLAGS) -Iinclude $(shell pkg-config --cflags libsystemd json-c) $(CFLAGS) -MMD -MP -c $< -o $@
-include $(addprefix tests/.build/,$(addsuffix .d,$(LAUNCH_OBJECTS)))
# Opt-in #17 + #20 integration tree only. Base dev does not yet contain #17;
# see verify_app_scope.c. This helper is never part of automatic test-c.
APP_SCOPE_VERIFY_SOURCES := src/app_scope.c src/process_manager.c src/session_manager.c src/application_registry.c src/cgroup_manager.c src/resource_controller.c src/state_io.c src/policy_manager.c src/logger.c
tests/.build/verify_app_scope: tests/verify_app_scope.c $(APP_SCOPE_VERIFY_SOURCES) $(wildcard include/*.h) src/cgroup_manager_internal.h | tests/.build
	$(CC) $(CPPFLAGS) -Iinclude $(shell pkg-config --cflags libsystemd json-c) $(CFLAGS) $(filter %.c,$^) $(LDFLAGS) $(shell pkg-config --libs libsystemd json-c) -pthread -o $@

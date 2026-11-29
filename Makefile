CC = gcc
PKG_CONFIG ?= pkg-config
PACKAGES := libsystemd ncursesw libarchive libcurl openssl json-c
CFLAGS ?= -std=c11 -Wall -Wextra
SOURCES := $(sort $(wildcard src/*.c))
OBJECTS := $(SOURCES:src/%.c=build/%.o)

ifneq ($(MAKECMDGOALS),clean)
ifeq ($(shell $(PKG_CONFIG) --exists $(PACKAGES) && echo yes),)
$(error Missing pkg-config dependencies. Required modules are $(PACKAGES))
endif
PACKAGE_CFLAGS := $(shell $(PKG_CONFIG) --cflags $(PACKAGES))
PACKAGE_LIBS := $(shell $(PKG_CONFIG) --libs $(PACKAGES))
endif

.PHONY: all clean
all: arg

arg: $(OBJECTS) Makefile
	$(CC) $(LDFLAGS) -o $@ $(OBJECTS) $(PACKAGE_LIBS) $(LDLIBS) -pthread

build/%.o: src/%.c Makefile | build
	$(CC) $(CPPFLAGS) -Iinclude $(PACKAGE_CFLAGS) $(CFLAGS) -pthread -MMD -MP -c $< -o $@

build:
	mkdir -p $@

-include $(OBJECTS:.o=.d)

clean:
	$(RM) -r arg build

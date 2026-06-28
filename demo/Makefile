# PHMAS Demo VM - Makefile
# Multi-platform VM with Mark-Sweep GC built on PHMAS

CC      := gcc
CFLAGS  := -std=gnu11 -Wall -Wextra -Wpedantic -O2 -g
LDFLAGS := -lpthread

# Platform detection
UNAME_S := $(shell uname -s 2>/dev/null || echo Windows)
ifeq ($(UNAME_S),Linux)
	CFLAGS += -DPLATFORM_LINUX
endif
ifeq ($(UNAME_S),Darwin)
	CFLAGS += -DPLATFORM_MACOS
endif
ifneq ($(findstring MINGW,$(UNAME_S)),)
	CFLAGS += -DPLATFORM_WINDOWS
endif

# PHMAS include path (parent directory)
PHMAS_DIR := ..

# Platform-specific PHMAS library to avoid WSL/Windows conflicts.
# Falls back to generic libphmas.a when platform-specific lib not found.
ifeq ($(UNAME_S),Linux)
    PHMAS_LIB_LNX := $(PHMAS_DIR)/libphmas_linux.a
    PHMAS_LIB_GEN := $(PHMAS_DIR)/libphmas.a
    PHMAS_LIB := $(if $(wildcard $(PHMAS_LIB_LNX)),$(PHMAS_LIB_LNX),$(PHMAS_LIB_GEN))
else ifeq ($(UNAME_S),Darwin)
    PHMAS_LIB_MAC := $(PHMAS_DIR)/libphmas_macos.a
    PHMAS_LIB_GEN := $(PHMAS_DIR)/libphmas.a
    PHMAS_LIB := $(if $(wildcard $(PHMAS_LIB_MAC)),$(PHMAS_LIB_MAC),$(PHMAS_LIB_GEN))
else
    PHMAS_LIB_WIN := $(PHMAS_DIR)/libphmas_win.a
    PHMAS_LIB_GEN := $(PHMAS_DIR)/libphmas.a
    PHMAS_LIB := $(if $(wildcard $(PHMAS_LIB_WIN)),$(PHMAS_LIB_WIN),$(PHMAS_LIB_GEN))
endif

CFLAGS += -I$(PHMAS_DIR)/include -I.

# Source files
PAL_SRC  := pal/pal_win32.c pal/pal_posix.c
GC_SRC   := gc/gc.c gc/gc_alloc.c gc/gc_mark.c gc/gc_sweep.c gc/gc_stats.c
VM_SRC   := vm/vm.c vm/lexer.c vm/parser.c vm/dispatch.c vm/thread.c \
            vm/natives.c vm/objects.c vm/error.c vm/vm_bytecode.c
TEST_SRC := tests/test_runner.c tests/pal_tests.c tests/gc_tests.c \
            tests/vm_tests.c tests/concurrent_tests.c tests/stress_tests.c \
            tests/precedence_tests.c tests/acceptance_tests.c

ALL_SRC  := $(PAL_SRC) $(GC_SRC) $(VM_SRC)
ALL_OBJ  := $(ALL_SRC:.c=.o)

# CLI source
CLI_SRC := main.c

# Targets
.PHONY: all clean test test-pal test-gc test-vm test-all pds

all: libdemo.a pds

# Static library
libdemo.a: $(ALL_OBJ)
	ar rcs $@ $^

# CLI binary — standalone .pds interpreter
pds: $(ALL_OBJ) $(CLI_SRC)
	$(CC) $(CFLAGS) -o $@ $(ALL_OBJ) $(CLI_SRC) $(PHMAS_LIB) $(LDFLAGS) -lm

# PAL objects
pal/%.o: pal/%.c pal/pal.h
	$(CC) $(CFLAGS) -c -o $@ $<

# GC objects
gc/%.o: gc/%.c gc/gc.h gc/gc_internal.h
	$(CC) $(CFLAGS) -c -o $@ $<

# VM objects
vm/%.o: vm/%.c vm/vm.h vm/value.h vm/opcodes.h vm/compiler.h
	$(CC) $(CFLAGS) -c -o $@ $<

# Test runner
test_runner: $(ALL_OBJ) $(TEST_SRC)
	$(CC) $(CFLAGS) -o $@ $(ALL_OBJ) $(TEST_SRC) $(PHMAS_LIB) $(LDFLAGS) -lm

test: test_runner
	./test_runner

test-pal: $(ALL_OBJ) tests/pal_tests.c tests/test_runner.c
	$(CC) $(CFLAGS) -DTEST_PAL_ONLY -o test_pal $(ALL_OBJ) tests/pal_tests.c tests/test_runner.c $(PHMAS_LIB) $(LDFLAGS) -lm
	./test_pal

test-gc: $(ALL_OBJ) tests/gc_tests.c tests/test_runner.c
	$(CC) $(CFLAGS) -DTEST_GC_ONLY -o test_gc $(ALL_OBJ) tests/gc_tests.c tests/test_runner.c $(PHMAS_LIB) $(LDFLAGS) -lm
	./test_gc

test-vm: $(ALL_OBJ) tests/vm_tests.c tests/test_runner.c
	$(CC) $(CFLAGS) -DTEST_VM_ONLY -o test_vm $(ALL_OBJ) tests/vm_tests.c tests/test_runner.c $(PHMAS_LIB) $(LDFLAGS) -lm
	./test_vm

test-all: test-pal test-gc test-vm test

clean:
	rm -f $(ALL_OBJ) test_runner test_pal test_gc test_vm pds libdemo.a

CC ?= cc
PYTHON ?= python3
PUNOS_CC ?= $(CC)
PUNOS_DIR ?=

SOURCES := server broker brouk json websocket memory
HOST_OBJECTS := $(addprefix build/host/,$(addsuffix .o,$(SOURCES)))
PUNOS_OBJECTS := $(addprefix build/punos/,$(addsuffix .o,$(SOURCES)))
WARNINGS := -std=c11 -Wall -Wextra -Wpedantic -Werror
PUNOS_RUNTIME := $(PUNOS_DIR)/System/NativeRuntime
PUNOS_CRT := $(PUNOS_RUNTIME)/CRT/build
PUNOS_SYSCALL := $(PUNOS_RUNTIME)/SyscallWrappers
PUNOS_START := $(PUNOS_CRT)/crt0.o
PUNOS_LIBS := $(PUNOS_CRT)/libpunos_crt.a $(PUNOS_SYSCALL)/build/libpunos_syscall.a
PUNOS_CC_INCLUDES = $(shell $(PUNOS_CC) -print-file-name=include)

.PHONY: all punos check clean check-punos-dir
all: build/netbro
punos: build/netbro-punos
check: build/netbro
	$(PYTHON) tests/integration.py $<

build/netbro: $(HOST_OBJECTS)
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@

build/host/%.o: src/%.c Makefile
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) -D_POSIX_C_SOURCE=200809L $(WARNINGS) $(CFLAGS) -MMD -MP -c $< -o $@

check-punos-dir:
	@test -n "$(PUNOS_DIR)" && test -f "$(PUNOS_SYSCALL)/include/punos/syscall/syscall.h" || \
	    { echo 'Set PUNOS_DIR to the root of a PUNos checkout.' >&2; exit 1; }

build/netbro-punos: $(PUNOS_START) $(PUNOS_OBJECTS) $(PUNOS_LIBS) | check-punos-dir
	$(PUNOS_CC) -m64 -nostdlib -static -no-pie -Wl,-e,_start $(PUNOS_LDFLAGS) \
	    $^ -o $@

$(PUNOS_START) $(PUNOS_LIBS): | check-punos-dir
	@echo 'Build the PUNos CRT and SyscallWrappers before linking NetBro.' >&2
	@exit 1

build/punos/%.o: src/%.c Makefile | check-punos-dir
	@mkdir -p $(@D)
	$(PUNOS_CC) $(PUNOS_CPPFLAGS) -DNETBRO_PUNOS -I"$(PUNOS_SYSCALL)/include" \
	    -m64 -nostdinc -isystem "$(PUNOS_CC_INCLUDES)" -ffreestanding -fno-builtin \
	    -fno-stack-protector -fno-pic $(WARNINGS) $(PUNOS_CFLAGS) -MMD -MP -c $< -o $@

clean:
	rm -rf build

-include $(HOST_OBJECTS:.o=.d) $(PUNOS_OBJECTS:.o=.d)

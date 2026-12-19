# mpsh — Xonsh-inspired hybrid POSIX shell built in C on top of MicroPython
# Leaves micropython/ untouched and compiles cleanly out-of-tree.

BUILD ?= build
PROG ?= mpsh

include micropython/py/mkenv.mk

# Module configuration (no missing submodules like berkeley-db or mbedtls required)
MICROPY_USE_READLINE = 1
MICROPY_PY_BTREE = 0
MICROPY_PY_THREAD = 1
MICROPY_PY_THREAD_GIL = 0
MICROPY_PY_TERMIOS = 1
MICROPY_PY_SOCKET = 1
MICROPY_PY_FFI = 1
MICROPY_PY_SSL = 0
MICROPY_PY_JNI = 0
MICROPY_ROM_TEXT_COMPRESSION = 1
MICROPY_VFS_FAT = 0
MICROPY_VFS_LFS1 = 0
MICROPY_VFS_LFS2 = 0
FROZEN_MANIFEST =

vpath %.h src
QSTR_DEFS += $(TOP)/ports/unix/qstrdefsport.h src/qstrdefsport.h
QSTR_GLOBAL_DEPENDENCIES += src/mpconfigport.h src/mpconfigvariant.h

UNAME_S := $(shell uname -s)

include $(TOP)/py/py.mk
include $(TOP)/extmod/extmod.mk

# Put -Isrc BEFORE -I$(TOP)/ports/unix so our mpconfigport.h/mpconfigvariant.h take precedence,
# while still reusing mphalport.h and stack_size.h from ports/unix.
INC += -Isrc
INC += -I$(TOP)/ports/unix
INC += -I$(TOP)
INC += -I$(BUILD)

CWARN = -Wall -Werror
CWARN += -Wextra -Wno-unused-parameter -Wpointer-arith -Wdouble-promotion -Wfloat-conversion
CFLAGS += $(INC) $(CWARN) -std=gnu99 -DUNIX $(COPT) $(CFLAGS_EXTRA)
CFLAGS += -D_FILE_OFFSET_BITS=64 -D_TIME_BITS=64

DEBUG_INFO = -ggdb3
ifdef DEBUG
COPT ?= -Og
CFLAGS += $(DEBUG_INFO)
else
COPT ?= -O2
COPT += -DNDEBUG
CFLAGS += $(DEBUG_INFO)
CFLAGS += -U _FORTIFY_SOURCE
endif

COPT += -fdata-sections -ffunction-sections

ifeq ($(UNAME_S),Darwin)
CC = clang
LDFLAGS_ARCH = -Wl,-dead_strip
else
LDFLAGS_ARCH = -Wl,--gc-sections
endif
LDFLAGS += $(LDFLAGS_MOD) $(LDFLAGS_ARCH) -lm -lpthread $(LDFLAGS_EXTRA)

ifeq ($(MICROPY_USE_READLINE),1)
INC += -I$(TOP)/shared/readline
CFLAGS += -DMICROPY_USE_READLINE=1
SHARED_SRC_C_EXTRA += readline/readline.c
endif
ifeq ($(MICROPY_PY_TERMIOS),1)
CFLAGS += -DMICROPY_PY_TERMIOS=1
endif
ifeq ($(MICROPY_PY_SOCKET),1)
CFLAGS += -DMICROPY_PY_SOCKET=1
endif
ifeq ($(MICROPY_PY_THREAD),1)
CFLAGS += -DMICROPY_PY_THREAD=1 -DMICROPY_PY_THREAD_GIL=0
endif
ifeq ($(MICROPY_PY_FFI),1)
LIBFFI_CFLAGS := $(shell pkg-config --cflags libffi 2>/dev/null)
LIBFFI_LDFLAGS := $(shell pkg-config --libs libffi 2>/dev/null)
ifeq ($(UNAME_S),Linux)
LIBFFI_LDFLAGS += -ldl
endif
CFLAGS += $(LIBFFI_CFLAGS) -DMICROPY_PY_FFI=1
LDFLAGS += $(LIBFFI_LDFLAGS)
endif

MPSH_SRC_C = \
	src/main.c \
	src/xonsh_rt.c \
	src/jobs.c \
	src/transpile.c \
	src/source_bash.c

UNIX_PORT_SRC_C = $(addprefix ports/unix/,\
	gccollect.c \
	unix_mphal.c \
	mpthreadport.c \
	alloc.c \
	modtermios.c \
	modsocket.c \
	modffi.c \
	)

SHARED_SRC_C += $(addprefix shared/,\
	runtime/gchelper_generic.c \
	runtime/pyexec.c \
	timeutils/timeutils.c \
	$(SHARED_SRC_C_EXTRA) \
	)

OBJ = $(PY_O)
OBJ += $(addprefix $(BUILD)/, $(MPSH_SRC_C:.c=.o))
OBJ += $(addprefix $(BUILD)/, $(UNIX_PORT_SRC_C:.c=.o))
OBJ += $(addprefix $(BUILD)/, $(SHARED_SRC_C:.c=.o))

SRC_QSTR += $(MPSH_SRC_C) $(UNIX_PORT_SRC_C) $(SHARED_SRC_C)

all: $(PROG)

$(PROG): $(BUILD)/$(PROG)
	$(ECHO) "CP $< $@"
	$(Q)$(CP) $< $@

include $(TOP)/py/mkrules.mk

.PHONY: test clean-all
test: $(PROG)
	./tests/run_tests.sh

clean-all: clean
	$(Q)$(RM) -f $(PROG)

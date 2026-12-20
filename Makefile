# mpsh — Xonsh-inspired hybrid POSIX shell built in C on top of MicroPython
# Leaves micropython/ untouched and compiles cleanly out-of-tree.

UNAME_S := $(shell uname -s)
ifeq ($(UNAME_S),Darwin)
TARGET_OS ?= macos
else ifneq (,$(findstring MINGW,$(UNAME_S))$(findstring MSYS,$(UNAME_S))$(findstring CYGWIN,$(UNAME_S)))
TARGET_OS ?= windows
else
TARGET_OS ?= linux
endif

BUILD ?= build
ifeq ($(TARGET_OS),windows)
PROG ?= mpsh.exe
else
PROG ?= mpsh
endif
OUT_BIN ?= $(PROG)

include micropython/py/mkenv.mk

# Module configuration (no missing submodules like berkeley-db or mbedtls required)
MICROPY_USE_READLINE = 1
MICROPY_PY_BTREE = 0
MICROPY_PY_THREAD_GIL = 0
ifeq ($(TARGET_OS),windows)
MICROPY_PY_THREAD ?= 0
MICROPY_PY_TERMIOS ?= 0
MICROPY_PY_SOCKET ?= 0
MICROPY_PY_FFI ?= 0
else
MICROPY_PY_THREAD ?= 1
MICROPY_PY_TERMIOS ?= 1
MICROPY_PY_SOCKET ?= 1
MICROPY_PY_FFI ?= 1
endif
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

include $(TOP)/py/py.mk
include $(TOP)/extmod/extmod.mk

# Put -Isrc BEFORE port include dirs so our mpconfigport.h/mpconfigvariant.h take precedence,
# while still reusing port headers (windows_mphal.h / unix mphalport.h / stack_size.h).
INC += -Isrc
ifeq ($(TARGET_OS),windows)
INC += -I$(TOP)/ports/windows
endif
INC += -I$(TOP)/ports/unix
INC += -I$(TOP)
INC += -I$(BUILD)

CWARN = -Wall -Werror
CWARN += -Wextra -Wno-unused-parameter -Wpointer-arith -Wdouble-promotion -Wfloat-conversion
CFLAGS += $(INC) $(CWARN) -std=gnu99 -DUNIX $(COPT) $(CFLAGS_EXTRA)
CFLAGS += -D_FILE_OFFSET_BITS=64 -D_TIME_BITS=64
ifeq ($(TARGET_OS),windows)
CFLAGS += -D__USE_MINGW_ANSI_STDIO=1
endif

DEBUG_INFO = -ggdb3
ifdef DEBUG
COPT ?= -Og
CFLAGS += $(DEBUG_INFO)
else
COPT ?= -O2
COPT += -DNDEBUG
ifndef NO_DEBUG_INFO
CFLAGS += $(DEBUG_INFO)
endif
CFLAGS += -U _FORTIFY_SOURCE
endif

COPT += -fdata-sections -ffunction-sections

ifeq ($(TARGET_OS),macos)
ifeq ($(origin CC),default)
CC = clang
endif
LDFLAGS_ARCH = -Wl,-dead_strip
LDFLAGS += $(LDFLAGS_MOD) $(LDFLAGS_ARCH) -lm -lpthread $(LDFLAGS_EXTRA)
else ifeq ($(TARGET_OS),windows)
LDFLAGS_ARCH = -Wl,--gc-sections
LDFLAGS += $(LDFLAGS_MOD) $(LDFLAGS_ARCH) -lm -lbcrypt $(LDFLAGS_EXTRA)
LIBS += -lws2_32 -lbcrypt
else
LDFLAGS_ARCH = -Wl,--gc-sections
LDFLAGS += $(LDFLAGS_MOD) $(LDFLAGS_ARCH) -lm -lpthread $(LDFLAGS_EXTRA)
endif

ifeq ($(MICROPY_USE_READLINE),1)
INC += -I$(TOP)/shared/readline
CFLAGS += -DMICROPY_USE_READLINE=1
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
LIBFFI_CFLAGS ?= $(shell pkg-config --cflags libffi 2>/dev/null)
LIBFFI_LDFLAGS ?= $(shell pkg-config --libs libffi 2>/dev/null)
ifeq ($(TARGET_OS),linux)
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
	src/source_bash.c \
	src/complete.c \
	src/readline_mpsh.c

ifeq ($(TARGET_OS),windows)
PORT_SRC_C = \
	ports/unix/gccollect.c \
	ports/windows/windows_mphal.c \
	ports/windows/realpath.c \
	ports/windows/init.c \
	ports/windows/fmode.c
else
PORT_SRC_C = $(addprefix ports/unix/,\
	gccollect.c \
	unix_mphal.c \
	mpthreadport.c \
	alloc.c \
	modtermios.c \
	modsocket.c \
	modffi.c \
	)
endif

SHARED_SRC_C += $(addprefix shared/,\
	runtime/gchelper_generic.c \
	runtime/pyexec.c \
	timeutils/timeutils.c \
	$(SHARED_SRC_C_EXTRA) \
	)

OBJ = $(PY_O)
OBJ += $(addprefix $(BUILD)/, $(MPSH_SRC_C:.c=.o))
OBJ += $(addprefix $(BUILD)/, $(PORT_SRC_C:.c=.o))
OBJ += $(addprefix $(BUILD)/, $(SHARED_SRC_C:.c=.o))

SRC_QSTR += $(MPSH_SRC_C) $(PORT_SRC_C) $(SHARED_SRC_C)

all: $(OUT_BIN)

ifneq ($(abspath $(OUT_BIN)),$(abspath $(BUILD)/$(PROG)))
$(OUT_BIN): $(BUILD)/$(PROG)
	$(ECHO) "CP $< $@"
	$(Q)$(CP) $< $@
endif

include $(TOP)/py/mkrules.mk

.PHONY: test release clean-all
test: $(OUT_BIN)
	./tests/run_tests.sh

release:
	./scripts/build_releases.sh

clean-all: clean
	$(Q)$(RM) -f $(OUT_BIN)

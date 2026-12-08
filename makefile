# Minimal GNU make build of libcubiomes.a for cubiomes-viewer (qmake PRE_LINK).
# Usage: make -f makefile [release|debug|native] CC=... CFLAGS=...
# Sources mirror CMakeLists.txt (everything except tests and xradv.c); no CMake needed.

ARFLAGS = cr
override CFLAGS += -Wall -Wextra -fwrapv

ifeq ($(OS),Windows_NT)
	override CFLAGS += -D_WIN32
else
	override CFLAGS += -fPIC
endif

SRCS := $(filter-out tests.c xradv.c,$(wildcard *.c)) \
	$(wildcard features/*.c) \
	$(wildcard loot/*.c) \
	$(wildcard loot/cjson/*.c) \
	$(wildcard loot/loot_tables/*.c) \
	$(wildcard loot/loot_tables/*/*.c) \
	$(wildcard loot/loot_tables/*/*/*.c)
OBJS := $(SRCS:.c=.o)

.PHONY : all debug release native libcubiomes clean

all: release

debug: override CFLAGS += -DDEBUG -O0 -ggdb3
debug: libcubiomes
release: override CFLAGS += -O3 -DNDEBUG
release: libcubiomes
native: override CFLAGS += -O3 -DNDEBUG -march=native -ffast-math
native: libcubiomes

libcubiomes: libcubiomes.a

# On Windows the command line limit is too short for ~113 objects, so use a
# response file (GNU ar). On Unix (Linux/macOS) pass $(OBJS) directly so
# BSD ar on macOS works too.
libcubiomes.a: $(OBJS)
ifeq ($(OS),Windows_NT)
	$(file >cubiomes.objs,$(OBJS))
	$(AR) $(ARFLAGS) $@ @cubiomes.objs
else
	$(AR) $(ARFLAGS) $@ $(OBJS)
endif

%.o: %.c
	$(CC) -c $(CFLAGS) $< -o $@

clean:
	$(RM) $(OBJS) libcubiomes.a cubiomes.objs

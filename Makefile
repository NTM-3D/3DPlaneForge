VERSION := $(shell sed -n 's/^\#define PF_VER_MAJOR *//p' src/version.h).$(shell sed -n 's/^\#define PF_VER_MINOR *//p' src/version.h)$(shell sed -n 's/^\#define PF_VER_PATCH *\([1-9]\)/.\1/p' src/version.h)

ifeq ($(OS),Windows_NT)
  BIN   := 3DPlaneForge_v$(VERSION).exe
  RCOBJ := src/version_rc.o
else
  BIN   := 3dplaneforge
  RCOBJ :=
endif

RM := rm -f

CC     ?= gcc
CFLAGS ?= -O2 -std=c11 -Wall -Wextra
SRCS   := src/annexb.c src/ofmd.c src/ofs.c src/mvc.c src/progress.c src/jval.c src/pjson.c src/pfio.c src/udf.c src/bdmv.c src/m2ts.c src/tswrite.c src/isofs.c src/main.c
OBJS   := $(SRCS:.c=.o)

all: $(BIN)

$(BIN): $(OBJS) $(RCOBJ)
	$(CC) $(CFLAGS) -o $@ $(OBJS) $(RCOBJ)

src/%.o: src/%.c $(wildcard src/*.h)
	$(CC) $(CFLAGS) -c -o $@ $<

src/version_rc.o: src/version.rc src/version.h
	windres src/version.rc -O coff -o $@

clean:
	-$(RM) $(OBJS) $(RCOBJ) $(BIN) 3dplaneforge.exe 3dplaneforge

.PHONY: all clean

# Regression tests, run by hand:   make -C test check
# Sanitizers:                      make -C test check SANITIZER=address,undefined
# Against another checkout:        make -C test check CORE_DIR=/some/tree

CORE_DIR ?= ..
CC       ?= gcc

NEED_BPP                 = 16
NEED_BLIP                = 1
NEED_STEREO_SOUND        = 1
FRONTEND_SUPPORTS_RGB565 = 1

include $(CORE_DIR)/Makefile.common

ifeq ($(OS),Windows_NT)
EXE := .exe
endif

CFLAGS ?= -O1 -g
FLAGS  += $(INCFLAGS) -D__LIBRETRO__ -DMEDNAFEN_VERSION_NUMERIC=931 -DINLINE=inline

ifneq ($(SANITIZER),)
FLAGS  += -fsanitize=$(SANITIZER) -fno-sanitize-recover=$(SANITIZER)
endif

TESTS := cpu_test$(EXE) core_test$(EXE)

all: $(TESTS)

cpu_test$(EXE): cpu_test.c $(CORE_DIR)/mednafen/wswan/v30mz.c
	$(CC) $(CFLAGS) $(FLAGS) -o $@ $^

core_test$(EXE): core_test.c $(SOURCES_C)
	$(CC) $(CFLAGS) $(FLAGS) -o $@ $^

check: $(TESTS)
	./cpu_test$(EXE)
	./core_test$(EXE)

clean:
	rm -f $(TESTS)

.PHONY: all check clean

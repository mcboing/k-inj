#   k-inj. GPL-3.0-or-later, see LICENSE.
#
#   make                      release build (stripped)
#   make debug                debug build (symbols, no strip)
#   make test PS5_HOST=<ip>   send to the console's elfldr on port 9021

PS5_HOST ?= ps5
PS5_PORT ?= 9021

ifdef PS5_PAYLOAD_SDK
    include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk
else
    $(error PS5_PAYLOAD_SDK is undefined)
endif

VERSION := 1.1.0-alpha
ELF     := k-inj.elf
SRCS    := src/main.c src/guard.c src/log.c src/util.c src/kits.c src/sha256.c src/watcher.c src/web.c src/measure.c src/parts.c src/backup.c src/ident.c src/dyn.c src/procmods.c src/needs.c src/loaded.c src/storage.c src/klogbuf.c src/runlog.c src/mask.c src/report.c
HDRS    := src/kl.h web/index.html $(wildcard vendor/*/*.sprx)

CFLAGS  := -O2 -Wall -Wextra -Werror -std=gnu11 -DKL_VERSION=\"$(VERSION)\"
LDLIBS  := -lkernel_sys -lSceSystemService

all: $(ELF)

$(ELF): $(SRCS) $(HDRS)
	$(CC) $(CFLAGS) -Wl,-s -o $@ $(SRCS) $(LDLIBS)

debug: $(SRCS) $(HDRS)
	$(CC) $(CFLAGS) -g -o k-inj-debug.elf $(SRCS) $(LDLIBS)

clean:
	rm -f $(ELF) k-inj-debug.elf

test: $(ELF)
	$(PS5_DEPLOY) -h $(PS5_HOST) -p $(PS5_PORT) $^

.PHONY: all debug clean test

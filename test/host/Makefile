# Host build of the control page against a fake console tree under $(ROOT).
ROOT ?= /tmp/kinj-host
CC   ?= cc
DEFS := -DTEST_ROOT='"$(ROOT)"' -DKL_ROOT='"$(ROOT)/data/k-inj"' \
        -DKL_APPMETA='"$(ROOT)/user/appmeta"' \
        -DKL_USER_APP='"$(ROOT)/user/app"' -DKL_PREFIX='"$(ROOT)"' -DKL_HOST_MSGBUF -DMNAMELEN=1024 -DMFSNAMELEN=16
CFLAGS := -O1 -g -Wall -Wextra -Werror -Wno-format-truncation -std=gnu11 -I../../src -I../.. $(DEFS)

kinj-host: Makefile main.c stubs.c measure_stub.c ../../src/parts.c ../../src/backup.c ../../src/web.c ../../src/kits.c ../../src/sha256.c ../../src/dyn.c ../../src/needs.c ../../src/loaded.c ../../src/storage.c procmods_stub.c ../../web/index.html ../../src/kl.h
	cd ../.. && $(CC) $(CFLAGS:-I../../src=-Isrc) -o test/host/kinj-host test/host/main.c test/host/stubs.c test/host/measure_stub.c src/web.c src/kits.c src/sha256.c src/parts.c src/backup.c src/ident.c src/dyn.c src/needs.c src/loaded.c src/storage.c src/klogbuf.c src/runlog.c src/mask.c src/report.c test/host/procmods_stub.c -lpthread

clean:
	rm -f kinj-host

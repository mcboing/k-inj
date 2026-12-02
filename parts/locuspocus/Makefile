# SPDX-License-Identifier: GPL-3.0-or-later
# LocusPocus: PlayGo emulator for Unreal dumps, as a replacement
# libScePlayGo.sprx for a k-inj kit.
SDK     ?= /opt/ps5-payload-sdk
CC      := clang-18
LD      := ld.lld-18
CFLAGS  := -target x86_64-sie-ps5 -fPIC -O2 -std=gnu11 -Wall -Wextra -Werror \
           -ffreestanding -fno-builtin -fno-stack-protector -fasynchronous-unwind-tables \
           -fvisibility=hidden -isystem $(SDK)/target/include
OUT     := out

.PHONY: all test clean
all: $(OUT)/libScePlayGo.sprx

$(OUT)/%.o: src/%.c src/sce.h | $(OUT)
	$(CC) $(CFLAGS) -c -o $@ $<

$(OUT)/libkernel_stub.so: $(OUT)/kernel_stub.o
	$(LD) -shared -soname=libkernel.prx -o $@ $<

$(OUT)/locuspocus.so: $(OUT)/locuspocus.o $(OUT)/param.o $(OUT)/libkernel_stub.so tools/prx.ld
	$(LD) -shared -soname=libScePlayGo -rpath=libkernel --hash-style=sysv --eh-frame-hdr --build-id=sha1 -z max-page-size=0x4000 \
	    -z noexecstack --no-undefined -init=lp_init -fini=lp_fini -T tools/prx.ld -o $@ $(OUT)/locuspocus.o $(OUT)/param.o $(OUT)/libkernel_stub.so

$(OUT)/libScePlayGo.prx: $(OUT)/locuspocus.so tools/mkprx.py
	python3 -I tools/mkprx.py $< $@ --module libScePlayGo --import-module libkernel --label LocusPocus \
	    --build-path "LocusPocus/out/$(VERSION)/libScePlayGo.prx"

# the game's loader (rtld self_load_shared_object) only takes SELF files: plain ELF gave error 46
$(OUT)/libScePlayGo.sprx: $(OUT)/libScePlayGo.prx tools/mkself.py
	python3 -I tools/mkself.py $< $@
	sha256sum $@

$(OUT):
	mkdir -p $@

test:
	$(MAKE) -C test/host

clean:
	rm -rf $(OUT)

# tester package: dist/LocusPocus-<version>/ + zip, with SHA-256 sums
VERSION := $(shell sed -n 's/^#define LP_VERSION "\(.*\)"/\1/p' src/locuspocus.c)
DIST    := dist/LocusPocus-$(VERSION)
dist: $(OUT)/libScePlayGo.sprx
	rm -rf $(DIST) && mkdir -p $(DIST)
	cp $(OUT)/libScePlayGo.sprx README.md $(DIST)/
	cd $(DIST) && sha256sum libScePlayGo.sprx > SHA256SUMS
	cd dist && rm -f LocusPocus-$(VERSION).zip && python3 -I -m zipfile -c LocusPocus-$(VERSION).zip LocusPocus-$(VERSION)
	cd dist && sha256sum LocusPocus-$(VERSION).zip

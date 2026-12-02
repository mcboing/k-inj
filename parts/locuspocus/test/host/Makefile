# SPDX-License-Identifier: GPL-3.0-or-later
# locuspocus host tests (internal). Fake /app0 trees go to /tmp/locuspocus-host-app0.
ROOT ?= /tmp/locuspocus-host-app0
SRC  := ../../src/locuspocus.c host_test.c
FLAGS := -std=gnu11 -Wall -Wextra -Werror -g -DLP_HOST -DLP_APP0=\"$(ROOT)\" -I../../src

all: run

lp-host: $(SRC) ../../src/sce.h
	clang-18 $(FLAGS) -O2 -o $@ $(SRC)
lp-asan: $(SRC) ../../src/sce.h
	clang-18 $(FLAGS) -O1 -fsanitize=address,undefined -fno-omit-frame-pointer -o $@ $(SRC)

run: lp-host lp-asan
	./lp-host
	ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=halt_on_error=1 ./lp-asan > /dev/null && echo "asan/ubsan: clean"

clean:
	rm -f lp-host lp-asan

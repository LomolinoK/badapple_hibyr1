# badapple_r1 - Bad Apple player for the HiBy R1 Pro
#
# Targets:
#   make          - cross build for the player (static MIPS32r2 binary)
#   make sim      - host simulator (dumps PPM frames and sim_out.pcm,
#                   no hardware needed)
#   make test     - resampler unit test (host)
#   make clean
#
# The player is built with the Bootlin mips32el toolchain (glibc, stable):
#   https://toolchains.bootlin.com
# It is the only supported toolchain: the prebuilt binary is built with it,
# and binaries from other cross-compilers are not tested on the device.
#
# Usage (after unpacking the toolchain), either:
#   make TOOLCHAIN_DIR=/path/to/mips32el--glibc--stable-2024.05-1
# or:
#   export PATH=/path/to/mips32el--glibc--stable-2024.05-1/bin:$PATH
#   make
# (make sim / make test / make clean need no cross compiler at all.)

TOOLCHAIN_DIR ?=
CROSS ?= mipsel-buildroot-linux-gnu-

# targets requested on the command line (default: all)
GOALS := $(if $(MAKECMDGOALS),$(MAKECMDGOALS),all)

# let make find the compiler inside the unpacked toolchain
ifneq ($(TOOLCHAIN_DIR),)
  PATH := $(TOOLCHAIN_DIR)/bin:$(PATH)
  export PATH
endif

# a clear hint instead of "make: mipsel-buildroot-linux-gnu-gcc: No such file or directory"
ifneq (,$(filter all badapple_r1,$(GOALS)))
  ifeq ($(shell command -v $(CROSS)gcc 2>/dev/null),)
    $(error Cross compiler "$(CROSS)gcc" not found.               This project builds with the Bootlin mips32el toolchain only.               1. Download mips32el--glibc--stable-2024.05-1.tar.xz from               https://toolchains.bootlin.com/downloads/releases/toolchains/mips32el/tarballs/               2. Unpack it.               3. Run: make TOOLCHAIN_DIR=/path/to/mips32el--glibc--stable-2024.05-1               (or add its bin/ directory to PATH). See README.md, "Build the player".)
  endif
  $(info Using cross compiler: $(CROSS)gcc)
endif

CC     := $(CROSS)gcc
STRIP  := $(CROSS)strip
CFLAGS ?= -O2 -march=mips32r2 -static -Wall
LDLIBS  = -lpthread -lm

all: badapple_r1

badapple_r1: badapple_r1.c
	$(CC) $(CFLAGS) -o $@ $< $(LDLIBS)
	$(STRIP) $@

sim: badapple_r1.c
	gcc -DBA_HOST_SIM -O2 -Wall -o badapple_sim $< -lpthread -lm

test: badapple_r1.c
	gcc -DBA_RS_UNITTEST -O2 -Wall -Wno-unused-function -Wno-unused-variable -o rs_test $< -lm
	./rs_test

clean:
	rm -f badapple_r1 badapple_sim rs_test badapple.log

.PHONY: all sim test clean

# sbpipe - build the driver, the two deliberately buggy variants and the tests.
#   make            build everything
#   make clean      remove build products
# kernel objects are listed in Kbuild

KDIR ?= /lib/modules/$(shell uname -r)/build
PWD  := $(shell pwd)

# Ubuntu kernels are built with "x86_64-linux-gnu-gcc"; using the same name
# avoids kbuild's "the compiler differs from the one used to build the kernel".
KCC ?= $(shell command -v x86_64-linux-gnu-gcc 2>/dev/null)
ifneq ($(KCC),)
KMAKE_CC := CC=$(KCC)
endif

CFLAGS_TEST := -O2 -Wall -Wextra -Werror -pthread

all: modules tests

modules:
	$(MAKE) -C $(KDIR) M=$(PWD) $(KMAKE_CC) W=1 modules

tests: tests/sbtest

tests/sbtest: tests/sbtest.c
	$(CC) $(CFLAGS_TEST) -o $@ $<

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean
	rm -f tests/sbtest

.PHONY: all modules tests clean

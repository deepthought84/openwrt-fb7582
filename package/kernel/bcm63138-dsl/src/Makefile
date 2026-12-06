# Out-of-tree build:  make KDIR=/path/to/kernel ARCH=arm CROSS_COMPILE=arm-linux-gnueabi- [BACKEND=avm]
KDIR ?= /lib/modules/$(shell uname -r)/build
BACKEND ?= mainline

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) BACKEND=$(BACKEND) modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean
	rm -f test/test_proto

# userspace tests of the protocol logic (no kernel needed)
test: test/test_proto
	./test/test_proto $(FW)

test/test_proto: test/test_proto.c dsl_proto.c dsl_proto.h
	$(CC) -Wall -Wextra -O2 -o $@ test/test_proto.c dsl_proto.c

.PHONY: all clean test

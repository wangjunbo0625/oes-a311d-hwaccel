obj-m += oes_venc_m2m.o

KERNELDIR ?= /lib/modules/$(shell uname -r)/build
PWD := $(shell pwd)

CC ?= gcc
CFLAGS_C := -O2 -Wall -Wextra -Wno-unused-parameter

all: module user

module:
	$(MAKE) -C $(KERNELDIR) M=$(PWD) modules

user: oes-vencd t_amd t_m2m

oes-vencd: oes-vencd.c oes_amvenc.c oes_lut.c venc_abi.h oes_amvenc.h oes_lut.h
	$(CC) $(CFLAGS_C) -o $@ oes-vencd.c oes_amvenc.c oes_lut.c

t_amd: t_amd.c oes_amvenc.c oes_lut.c venc_abi.h oes_amvenc.h oes_lut.h
	$(CC) $(CFLAGS_C) -o $@ t_amd.c oes_amvenc.c oes_lut.c

t_m2m: t_m2m.c
	$(CC) $(CFLAGS_C) -o $@ t_m2m.c

clean:
	$(MAKE) -C $(KERNELDIR) M=$(PWD) clean
	rm -f oes-vencd t_amd t_m2m

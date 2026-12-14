PSPSDK := $(shell psp-config --pspsdk-path)
TARGET=pcsampler
OBJS=main.o
BUILD_PRX=1
PRX_EXPORTS=exports.exp
USE_KERNEL_LIBS=1
USE_KERNEL_LIBC=1
CFLAGS=-O2 -G0 -Wall
LIBS=
include $(PSPSDK)/lib/build.mak

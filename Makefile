# Celeste 64 for Dreamcast (KallistiOS)
#   source /opt/toolchains/dc/kos/environ.sh
#   make            -> celeste64.elf
#   tools/build_dc.sh -> celeste64.cdi (with cd_root/)

TARGET = celeste64.elf
SRCS := $(wildcard source/*.cpp)
OBJS := $(SRCS:.cpp=.o)

KOS_CPPSTD := -std=gnu++20
KOS_CFLAGS += -O3 -ffast-math -fno-math-errno -Wall -Wno-unused-function
KOS_CPPFLAGS += -fno-rtti -fno-exceptions
ifdef BENCH
KOS_CFLAGS += -DBENCH
endif
ifdef AUTOPLAY
KOS_CFLAGS += -DAUTOPLAY
endif

all: $(TARGET)

include $(KOS_BASE)/Makefile.rules

$(TARGET): $(OBJS)
	kos-c++ -o $(TARGET) $(OBJS) -lm

clean:
	-rm -f $(TARGET) $(OBJS) source/*.d celeste64.cdi

.PHONY: all clean

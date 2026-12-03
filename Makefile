APP_NAME ?= powertuner
CROSS_COMPILE ?= $(shell ls /opt/*/bin/*-gcc 2>/dev/null | head -n1 | sed 's/gcc$$//')
CC      = $(CROSS_COMPILE)gcc
STRIP   = $(CROSS_COMPILE)strip
SYSROOT ?= $(shell $(CC) -print-sysroot)

CFLAGS  = -std=c99 -O2 -Wall -Wextra -Wno-unused-parameter -pthread -D_REENTRANT \
          -D_FORTIFY_SOURCE=2 -fstack-protector-strong -Werror=format-security \
          -I$(SYSROOT)/usr/include/SDL2 $(EXTRA_CFLAGS)

LIBS    = -lSDL2_ttf -lSDL2 -lm -lpthread

SRCS    = src/main.c src/pmic.c src/platform.c src/ui_gfx.c src/osd_render.c
HDRS    = src/pmic.h src/platform.h src/ui_gfx.h src/osd_render.h

.PHONY: all clean

all: $(APP_NAME)

$(APP_NAME): $(SRCS) $(HDRS)
	$(CC) $(CFLAGS) $(SRCS) -o $@ $(LDFLAGS) $(LIBS)
	$(STRIP) $@

clean:
	rm -f $(APP_NAME)

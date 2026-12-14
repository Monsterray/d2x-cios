# devkitARM path
DEVKITARM ?=	/opt/devkitARM

# Prefix
PREFIX	=	$(DEVKITARM)/bin/arm-eabi-

# Executables
CC	=	$(PREFIX)gcc
LD	=	$(PREFIX)gcc
STRIP	=	../stripios

# Strip address
SADDR	=	0x13700000

# Committer date for reproducible builds
SOURCE_DATE_EPOCH ?= $(shell git log -1 --pretty=%ct)
ifdef SOURCE_DATE_EPOCH
	BUILD_DATE ?= $(shell LC_ALL=C date -u -d "@$(SOURCE_DATE_EPOCH)" "+'%b %e %Y'" 2>/dev/null || LC_ALL=C date -u -r "$(SOURCE_DATE_EPOCH)" "+'%b %e %Y'" 2>/dev/null || LC_ALL=C date -u "+'%b %e %Y'")
	BUILD_TIME ?= $(shell LC_ALL=C date -u -d "@$(SOURCE_DATE_EPOCH)" "+'%H:%M:%S'" 2>/dev/null || LC_ALL=C date -u -r "$(SOURCE_DATE_EPOCH)" "+'%H:%M:%S'" 2>/dev/null || LC_ALL=C date -u "+'%H:%M:%S'")
else
	BUILD_DATE ?= $(shell date "+'%b %e %Y'")
	BUILD_TIME ?= $(shell date "+'%H:%M:%S'")
endif

# Flags
ARCH	=	-mcpu=arm926ej-s -mthumb -mthumb-interwork -mbig-endian
CFLAGS	=	$(ARCH) -I. -I../cios-lib -ffreestanding -fno-builtin -ffunction-sections -fomit-frame-pointer -Os -fno-tree-loop-optimize -Wall -Wno-builtin-macro-redefined -D__TIME__=\"$(BUILD_TIME)\" -D__DATE__=\"$(BUILD_DATE)\"
CFLAGS	+=	$(EXTRA_CFLAGS)
# SD high speed is on in every build (docs/sd-high-speed.md); -DSDIO_NO_HIGH_SPEED turns it off.
# cios-lib, fat-module and mload-module must all agree, so each Makefile has this block.
ifeq ($(findstring -DSDIO_NO_HIGH_SPEED,$(EXTRA_CFLAGS)),)
CFLAGS	+=	-DSDIO_HIGH_SPEED
endif
LDFLAGS	=	$(ARCH) -nostartfiles -nostdlib -Wl,-T,link.ld,-Map,$(TARGET).map -Wl,--gc-sections -Wl,-static

# Libraries
LIBS	=	../cios-lib/cios-lib.a

# Target
TARGET	=	mload-module

# Objects
OBJS	=	debug.o		\
		detect.o	\
		elf.o		\
		gecko.o		\
		gpio.o		\
		main.o		\
		patches.o	\
		sdload.o	\
		start.o		\
		swi.o		\
		swi_asm.o	\
		tid.o

# Debug builds (-DD2X_DEBUG): the debug area, /dev/d2xdbg and the watchdog
# (d2xdbg.h). d2xdbg_ident.h names the build; it is rewritten only when the
# name changes, so the object's dependencies stay right.
ifneq ($(findstring -DD2X_DEBUG,$(EXTRA_CFLAGS)),)
OBJS	+=	dbg.o		\
		dbg_core.o
D2X_IDENT ?= unknown
$(shell printf '#define D2X_IDENT "%s"\n' '$(D2X_IDENT)' > d2xdbg_ident.h.new; \
	cmp -s d2xdbg_ident.h.new d2xdbg_ident.h || mv d2xdbg_ident.h.new d2xdbg_ident.h; rm -f d2xdbg_ident.h.new)
endif


$(TARGET).elf: $(OBJS) $(LIBS)
	@printf ' LD\t%s\n' $@
	@$(LD) $(LDFLAGS) $(OBJS) $(LIBS) -lgcc -o $@.orig
	@$(STRIP) $@.orig $@ strip $(SADDR)

%.o: %.s
	@printf ' CC\t%s\n' $@
	@$(CC) $(CFLAGS) -MMD -MP -D_LANGUAGE_ASSEMBLY -c -x assembler-with-cpp -o $@ $<

%.o: %.c
	@printf ' CC\t%s\n' $@
	@$(CC) $(CFLAGS) -MMD -MP -c -o $@ $<

clean:
	@echo "Cleaning..."
	@rm -f $(OBJS) $(OBJS:.o=.d) $(TARGET).elf $(TARGET).elf.orig $(TARGET).map

# Rebuild an object when a header or an #included .c file changes (-MMD
# writes each object's dependencies to a .d file), or when this Makefile does.
$(OBJS): Makefile
-include $(OBJS:.o=.d)

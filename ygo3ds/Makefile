#---------------------------------------------------------------------------------
.SUFFIXES:
#---------------------------------------------------------------------------------

# The Yu-Gi-Oh! Capsule Monster Coliseum port's 3DS app. Built from
# "3DS Files/Makefile" (the NFSHP2 port's), without its citro3d wraps and
# shaders. This directory's path has no space in it, so plain `make` works;
# tools/build_ygo_cia.sh builds the .3dsx and the CIA from WSL.
ifeq ($(strip $(DEVKITARM)),)
$(error "Please set DEVKITARM in your environment. export DEVKITARM=<path to>devkitARM")
endif

TOPDIR ?= $(CURDIR)
include $(DEVKITARM)/3ds_rules

#---------------------------------------------------------------------------------
# TARGET is the name of the output
# BUILD is the directory where object files & intermediate files will be placed
# SOURCES is a list of directories containing source code
# DATA is a list of directories containing data files
# INCLUDES is a list of directories containing header files
# ROMFS is the directory which contains the RomFS, relative to the Makefile
# APP_TITLE/APP_DESCRIPTION/APP_AUTHOR are stored in the SMDH file
#---------------------------------------------------------------------------------
TARGET		:=	YGO-CMC-3DS
BUILD		:=	build
SOURCES		:=	source
DATA		:=	data
INCLUDES	:=	include
# No ROMFS: the CIA ships with no game data. The disc's files live on the
# SD card in sdmc:/YGOCMC/ (see source/main.c, tools/ygo_make_card.py).
ROMFS		:=

APP_TITLE		:= Yu-Gi-Oh! Capsule Monster Coliseum
APP_DESCRIPTION	:= $(APP_TITLE)
APP_AUTHOR		:= Octoblimp
# makerom's -ver packs it as major << 10 | minor << 4 | micro.
APP_VERSION_MAJOR	:= 0
APP_VERSION_MINOR	:= 0
APP_VERSION_MICRO	:= 1

# HOME Menu banner, its sound and the icon. meta/ygo/ is for real art if it
# is ever made; without it the CIA gets the original placeholders in meta/.
ifneq ($(wildcard meta/ygo/banner.png),)
ifneq ($(wildcard meta/ygo/banner.wav),)
BANNER_ART	:= -i meta/ygo/banner.png -a meta/ygo/banner.wav
ICON		:= meta/ygo/icon.png
endif
endif
ifeq ($(BANNER_ART),)
BANNER_ART	:= -i meta/banner.png -a meta/silence.wav
endif
BANNER_ICON	:= $(if $(ICON),$(ICON),meta/icon.png)

#---------------------------------------------------------------------------------
# options for code generation
#---------------------------------------------------------------------------------
ARCH	:=	-march=armv6k -mtune=mpcore -mfloat-abi=hard -mtp=soft

CFLAGS	:=	-g -Wall -O2 -mword-relocations \
			-ffunction-sections -fno-strict-aliasing \
			$(ARCH)

CFLAGS	+=	$(INCLUDE) -D__3DS__ \
			-DYGO_VERSION=\"$(APP_VERSION_MAJOR).$(APP_VERSION_MINOR).$(APP_VERSION_MICRO)\"

CXXFLAGS	:= $(CFLAGS) -fno-rtti -fno-exceptions -std=gnu++11

ASFLAGS	:=	-g $(ARCH)
LDFLAGS	=	-specs=3dsx.specs -g $(ARCH) -Wl,-Map,$(notdir $*.map)

LIBS	:= -lctru -lm

# The recompiled game (platform/3ds-ygo -> build-ygo/3ds/libygo.a): linked
# when it has been built; without it the app is the title-screen viewer.
YGO_LIB	?= $(abspath $(TOPDIR)/../build-ygo/3ds/libygo.a)
ifneq ($(wildcard $(YGO_LIB)),)
CFLAGS	+=	-DYGO_HAVE_GAME -I$(TOPDIR)/../platform/3ds-ygo
LIBS	:= $(YGO_LIB) -lcitro3d -lctru -lm
# libctru's panics (svcBreak, e.g. a full GPU command buffer) are logged
# first by __wrap_svcBreak (platform/3ds-ygo/game3ds.c)
LDFLAGS	+=	-Wl,--wrap=svcBreak
# the game's hot functions next to each other (docs/ygo/perf.md); YGO_ORDER=
# links them in the order of their addresses
YGO_ORDER ?= $(wildcard $(dir $(YGO_LIB))order.ld)
ifneq ($(YGO_ORDER),)
LDFLAGS	+=	-Wl,--section-ordering-file,$(YGO_ORDER)
endif
endif

#---------------------------------------------------------------------------------
# list of directories containing libraries, this must be the top level containing
# include and lib
#---------------------------------------------------------------------------------
LIBDIRS	:= $(CTRULIB) $(PORTLIBS)

#---------------------------------------------------------------------------------
# no real need to edit anything past this point unless you need to add additional
# rules for different file extensions
#---------------------------------------------------------------------------------
ifneq ($(BUILD),$(notdir $(CURDIR)))
#---------------------------------------------------------------------------------

export OUTPUT	:=	$(CURDIR)/$(TARGET)
export TOPDIR	:=	$(CURDIR)

export VPATH	:=	$(foreach dir,$(SOURCES),$(CURDIR)/$(dir)) \
			$(foreach dir,$(DATA),$(CURDIR)/$(dir))

export DEPSDIR	:=	$(CURDIR)/$(BUILD)

CFILES		:=	$(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.c)))
CPPFILES	:=	$(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.cpp)))
SFILES		:=	$(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.s)))
BINFILES	:=	$(foreach dir,$(DATA),$(notdir $(wildcard $(dir)/*.*)))

#---------------------------------------------------------------------------------
ifeq ($(strip $(CPPFILES)),)
#---------------------------------------------------------------------------------
	export LD	:=	$(CC)
#---------------------------------------------------------------------------------
else
#---------------------------------------------------------------------------------
	export LD	:=	$(CXX)
#---------------------------------------------------------------------------------
endif
#---------------------------------------------------------------------------------

export OFILES_SOURCES 	:=	$(CPPFILES:.cpp=.o) $(CFILES:.c=.o) $(SFILES:.s=.o)

export OFILES_BIN	:=	$(addsuffix .o,$(BINFILES))

export OFILES := $(OFILES_BIN) $(OFILES_SOURCES)

export HFILES	:=	$(addsuffix .h,$(subst .,_,$(BINFILES)))

export INCLUDE	:=	$(foreach dir,$(INCLUDES),-I$(CURDIR)/$(dir)) \
			$(foreach dir,$(LIBDIRS),-I$(dir)/include) \
			-I$(CURDIR)/$(BUILD)

export LIBPATHS	:=	$(foreach dir,$(LIBDIRS),-L$(dir)/lib)

export _3DSXDEPS	:=	$(if $(NO_SMDH),,$(OUTPUT).smdh)

export APP_ICON := $(TOPDIR)/$(BANNER_ICON)

ifeq ($(strip $(NO_SMDH)),)
	export _3DSXFLAGS += --smdh=$(CURDIR)/$(TARGET).smdh
endif

ifneq ($(ROMFS),)
	export _3DSXFLAGS += --romfs=$(CURDIR)/$(ROMFS)
endif

.PHONY: all objs clean cia

#---------------------------------------------------------------------------------
all: $(BUILD) $(DEPSDIR)
	@$(MAKE) --no-print-directory -C "$(BUILD)" -f "$(CURDIR)/Makefile"

# only the app's objects, not linked (tools/ygo_builder_pack.py)
objs: $(BUILD) $(DEPSDIR)
	@$(MAKE) --no-print-directory -C "$(BUILD)" -f "$(CURDIR)/Makefile" objs

$(BUILD):
	@mkdir -p "$@"

ifneq ($(DEPSDIR),$(BUILD))
$(DEPSDIR):
	@mkdir -p "$@"
endif

#---------------------------------------------------------------------------------
# CIA packaging. makerom/bannertool are the prebuilt binaries in
# tools/3ds-bin, shared with the NFSHP2 port. Needs meta/ygo/banner.png,
# banner.wav and icon.png, or the placeholders meta/banner.png,
# meta/icon.png and meta/silence.wav, plus meta/app.rsf.
#---------------------------------------------------------------------------------
MAKEROM		:= $(TOPDIR)/../tools/3ds-bin/makerom.exe
BANNERTOOL	:= $(TOPDIR)/../tools/3ds-bin/bannertool.exe

cia: all
	@"$(BANNERTOOL)" makebanner $(BANNER_ART) -o meta/banner.bnr
	@"$(BANNERTOOL)" makesmdh -s "$(APP_TITLE)" -l "$(APP_DESCRIPTION)" -p "$(APP_AUTHOR)" -i $(BANNER_ICON) -o meta/icon.icn
	@"$(MAKEROM)" -f cia -o "$(TARGET).cia" -DAPP_ENCRYPTED=false -target t \
		-ver $$(( ($(APP_VERSION_MAJOR) << 10) | ($(APP_VERSION_MINOR) << 4) | $(APP_VERSION_MICRO) )) \
		-elf "$(BUILD)/$(TARGET).elf" -icon meta/icon.icn -banner meta/banner.bnr \
		-rsf meta/app.rsf
	@echo built ... $(TARGET).cia

#---------------------------------------------------------------------------------
clean:
	@echo clean ...
	@rm -fr "$(BUILD)" "$(TARGET).3dsx" "$(OUTPUT).smdh" "$(TARGET).cia" meta/banner.bnr meta/icon.icn

#---------------------------------------------------------------------------------
else
#---------------------------------------------------------------------------------
# main targets
#---------------------------------------------------------------------------------
# The link's output stays in build with the objects; only the .3dsx, .smdh
# and .cia land beside the Makefile.
ELFFILE	:=	$(CURDIR)/$(TARGET).elf

$(OUTPUT).3dsx	:	$(ELFFILE) $(_3DSXDEPS)
	$(SILENTCMD)3dsxtool $< $@ $(_3DSXFLAGS)
	$(SILENTMSG) built ... $(notdir $@)

.PHONY: objs
objs: $(OFILES)

$(OFILES_SOURCES) : $(HFILES)

$(ELFFILE)	:	$(OFILES) $(wildcard $(YGO_LIB))

#---------------------------------------------------------------------------------
# you need a rule like this for each extension you use as binary data
#---------------------------------------------------------------------------------
%.bin.o	%_bin.h :	%.bin
#---------------------------------------------------------------------------------
	@echo $(notdir $<)
	@$(bin2o)

-include $(DEPSDIR)/*.d

#---------------------------------------------------------------------------------------
endif
#---------------------------------------------------------------------------------------

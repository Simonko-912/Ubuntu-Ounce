#---------------------------------------------------------------------------------
# ubuntu-ounce-probe for Switch 2 (kaiHEN). Checks that Linux aarch64 ELF images
# map and run natively, the technique the ubuntu-ounce loader rests on.
# Built with devkitPro devkitA64 and the Switch 2 devkit (ounce-devkit).
#
#   make            builds ubuntu-ounce-probe.nro (build.sh puts the romfs in place first)
#   make clean
#---------------------------------------------------------------------------------
.SUFFIXES:

ifeq ($(strip $(DEVKITPRO)),)
$(error "Please set DEVKITPRO in your environment. export DEVKITPRO=<path to>/devkitpro")
endif

TOPDIR ?= $(CURDIR)
include $(DEVKITPRO)/libounce/switch2_rules

TARGET		:=	ubuntu-ounce-probe
BUILD		:=	build
SOURCES		:=	source
DATA		:=
INCLUDES	:=	source ../loader/src
ROMFS		:=	romfs
APP_TITLE	:=	ubuntu-ounce probe
APP_AUTHOR	:=	ubuntu-ounce
APP_VERSION	:=	0.1.0

SHARED		:=	../loader/src
SHARED_C	:=	image.c minireloc.c arena.c backend_nx.c
SHARED_S	:=	entry.S

DEVKIT_VERSION	:=	$(shell tr '\n' ' ' < $(DEVKITPRO)/ounce-devkit-version.txt 2>/dev/null)
DEFINES		:=	-DARCHOUNCE_DEVKIT="\"$(strip $(DEVKIT_VERSION))\""

ARCH	:=	$(SWITCH2_CPU) -mtp=soft -fPIE

CFLAGS	:=	-std=gnu11 -g -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers \
			-O2 -ffunction-sections $(ARCH) $(DEFINES)
CFLAGS	+=	$(INCLUDE) -D__SWITCH__
CXXFLAGS	:= $(CFLAGS) -fno-rtti -fno-exceptions
ASFLAGS	:=	-g $(ARCH) $(INCLUDE)
LDFLAGS	=	-specs=$(LIBNX)/switch.specs -g $(ARCH) -Wl,-Map,$(notdir $*.map)

LIBS	:=	-lkaihen -lnx -lm
LIBDIRS	:=	$(PORTLIBS) $(LIBNX)

ifneq ($(BUILD),$(notdir $(CURDIR)))

export OUTPUT	:=	$(CURDIR)/$(TARGET)
export TOPDIR	:=	$(CURDIR)
export VPATH	:=	$(foreach dir,$(SOURCES),$(CURDIR)/$(dir)) $(CURDIR)/$(SHARED)
export DEPSDIR	:=	$(CURDIR)/$(BUILD)

CFILES		:=	$(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.c))) $(SHARED_C)
SFILES		:=	$(SHARED_S)
export LD	:=	$(CC)
export OFILES	:=	$(CFILES:.c=.o) $(SFILES:.S=.o)
export INCLUDE	:=	$(foreach dir,$(INCLUDES),-I$(CURDIR)/$(dir)) \
			$(foreach dir,$(LIBDIRS),-I$(dir)/include) \
			-I$(CURDIR)/$(BUILD)
export LIBPATHS	:=	$(foreach dir,$(LIBDIRS),-L$(dir)/lib)

export APP_ICON := $(LIBNX)/default_icon.jpg
export NROFLAGS += --icon=$(APP_ICON) --nacp=$(CURDIR)/$(TARGET).nacp --romfsdir=$(CURDIR)/$(ROMFS)

.PHONY: $(BUILD) clean all

all: $(BUILD)

$(BUILD):
	@[ -d $@ ] || mkdir -p $@
	@$(MAKE) --no-print-directory -C $(BUILD) -f $(CURDIR)/Makefile

clean:
	@echo clean ...
	@rm -fr $(BUILD) $(TARGET).nro $(TARGET).nacp $(TARGET).elf

else

.PHONY:	all
DEPENDS	:=	$(OFILES:.o=.d)

all	:	$(OUTPUT).nro
# The SVC audit (tools/check_svc.py, from cordial-switch2) runs before
# elf2nro: an ELF that can reach an SVC kaiHEN forbids gets no NRO.
TOOLS	:=	$(TOPDIR)/../tools
$(OUTPUT).nro	:	$(OUTPUT).elf $(OUTPUT).nacp $(TOOLS)/check_svc.py $(TOOLS)/svc_allowlist.txt
	@rm -f $@
	@python3 -I $(TOOLS)/check_svc.py $<
	@elf2nro $< $@ $(NROFLAGS)
	@echo built ... $(notdir $@)
$(OUTPUT).elf	:	$(OFILES) $(LIBNX)/lib/libounce.a

-include $(DEPENDS)

endif

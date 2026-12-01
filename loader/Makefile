#---------------------------------------------------------------------------------
# ubuntu-ounce for Switch 2 (kaiHEN): Ubuntu programs, natively, under
# a Linux system call layer (see ../README.md).
# Built with devkitPro devkitA64 and the Switch 2 devkit (ounce-devkit).
#
#   make            builds ubuntu-ounce.nro
#   make AO_GPU=0   the same without the GPU (see AO_GPU below)
#   make clean
#---------------------------------------------------------------------------------
.SUFFIXES:

ifeq ($(strip $(DEVKITPRO)),)
$(error "Please set DEVKITPRO in your environment. export DEVKITPRO=<path to>/devkitpro")
endif

TOPDIR ?= $(CURDIR)
include $(DEVKITPRO)/libounce/switch2_rules

TARGET		:=	ubuntu-ounce
BUILD		:=	build
SOURCES		:=	nx
DATA		:=
# ../gpu: the ABI the guest Vulkan driver shares with the loader (ao_gpu_abi.h)
INCLUDES	:=	nx src ../gpu

APP_TITLE	:=	Ubuntu (ubuntu-ounce)
APP_AUTHOR	:=	ubuntu-ounce
# The homebrew menu shows the same version as the log: nx/main.c's VERSION.
APP_VERSION	:=	$(shell sed -n 's/^\#define VERSION "\(.*\)"/\1/p' $(TOPDIR)/nx/main.c)

# The GPU: OunceVK, the devkit's Vulkan driver (Mesa's NVK), is linked in
# and stays off unless ubuntu-ounce.cfg says gpu=1 (src/gpu_nx.c). AO_GPU=0
# builds an NRO without it: gpu_nx.c and -lvulkan are left out, and the
# hooks' weak defaults answer the guest driver with ENOSYS. An NRO with it
# must carry OunceVK's licences (Mesa's MIT notice and zlib's): the build
# copies them to licenses/ouncevk/ beside the NRO, and a release puts them
# in sdmc:/switch/ubuntu-ounce/licenses/.
AO_GPU		?=	1
GPU_SKIP	:=	$(if $(filter 0,$(AO_GPU)),gpu_nx.c)

SHARED		:=	src
# Every src/*.c but the PC-only ones (*_host.c) and the probe's minireloc.c:
# a new module needs no change here. AO_SKIP="a.c b.c" leaves files out.
SHARED_C	:=	$(filter-out %_host.c minireloc.c $(AO_SKIP) $(GPU_SKIP),$(notdir $(wildcard $(SHARED)/*.c)))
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

ifeq ($(AO_GPU),0)
LIBS	:=	-lkaihen -lnx -lm
else
# libvulkan.a is INPUT(-louncevk -lstdc++ -lm); switch2_rules puts the
# Switch 2 portlibs first, so -lvulkan is OunceVK (not switch-mesa).
LIBS	:=	-lvulkan -lkaihen -lnx -lm
endif
LIBDIRS	:=	$(PORTLIBS) $(LIBNX)
GPU_LICENSES	:=	$(PORTLIBS_SWITCH2)/share/licenses/ouncevk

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
export NROFLAGS += --icon=$(APP_ICON) --nacp=$(CURDIR)/$(TARGET).nacp

.PHONY: $(BUILD) clean all

all: $(BUILD)

$(BUILD):
	@[ -d $@ ] || mkdir -p $@
	@$(MAKE) --no-print-directory -C $(BUILD) -f $(CURDIR)/Makefile

clean:
	@echo clean ...
	@rm -fr $(BUILD) $(TARGET).nro $(TARGET).nacp $(TARGET).elf licenses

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
ifneq ($(AO_GPU),0)
	@mkdir -p $(TOPDIR)/licenses/ouncevk
	@cp $(GPU_LICENSES)/* $(TOPDIR)/licenses/ouncevk/
	@echo "OunceVK's licences ... licenses/ouncevk (they go with the NRO)"
else
	@rm -rf $(TOPDIR)/licenses/ouncevk
endif
# AO_GPU as the ELF was last linked: when it changes no object file does,
# so this stamp makes the ELF link again.
GPU_STAMP	:=	gpu-$(AO_GPU).stamp
$(GPU_STAMP):
	@rm -f gpu-*.stamp
	@touch $@
$(OUTPUT).elf	:	$(OFILES) $(LIBNX)/lib/libounce.a $(GPU_STAMP)
# The .nacp carries APP_VERSION, read from nx/main.c's VERSION: rebuild it
# when that file changes (the devkit's rule only looks at the Makefiles),
# or a new version shows the old number in the homebrew menu.
$(OUTPUT).nacp	:	$(TOPDIR)/nx/main.c

-include $(DEPENDS)

endif

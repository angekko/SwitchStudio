.SUFFIXES:

ifeq ($(strip $(DEVKITPRO)),)
$(error "Please set DEVKITPRO in your environment.")
endif

TOPDIR ?= $(CURDIR)
include $(DEVKITPRO)/libnx/switch_rules

TARGET      := sys-studio
BUILD       := build
VO          := ../vendor/vo-aacenc
SOURCES     := source ../common ../common/codec $(VO)/aacenc/src $(VO)/aacenc/basic_op
INCLUDES    := source ../common ../common/codec $(VO)/common/include $(VO)/aacenc/inc $(VO)/aacenc/basic_op
CONFIG_JSON := config.json

ARCH    := -march=armv8-a+crc+crypto -mtune=cortex-a57 -mtp=soft -fPIE
CFLAGS  := -Wall -Wextra -O2 -ffunction-sections -fdata-sections $(ARCH) $(DEFINES) $(INCLUDE) -D__SWITCH__
CXXFLAGS:= $(CFLAGS) -fno-rtti -fno-exceptions
ASFLAGS := $(ARCH)
LDFLAGS := -specs=$(DEVKITPRO)/libnx/switch.specs $(ARCH) -Wl,--gc-sections -Wl,-Map,$(notdir $*.map)
LIBS    := -lnx
LIBDIRS := $(PORTLIBS) $(LIBNX)

ifneq ($(BUILD),$(notdir $(CURDIR)))

export OUTPUT   := $(CURDIR)/$(TARGET)
export TOPDIR   := $(CURDIR)
export VPATH    := $(foreach dir,$(SOURCES),$(CURDIR)/$(dir))
export DEPSDIR  := $(CURDIR)/$(BUILD)

CFILES      := $(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.c)))
CPPFILES    := $(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.cpp)))
export OFILES_BIN :=
export OFILES_SRC := $(CPPFILES:.cpp=.o) $(CFILES:.c=.o)
export OFILES     := $(OFILES_BIN) $(OFILES_SRC)
export HFILES     :=
export INCLUDE    := $(foreach dir,$(INCLUDES),-I$(CURDIR)/$(dir)) \
                     $(foreach dir,$(LIBDIRS),-I$(dir)/include) \
                     -I$(CURDIR)/$(BUILD)
export LIBPATHS   := $(foreach dir,$(LIBDIRS),-L$(dir)/lib)
export CONFIG_JSON_FILE := $(CURDIR)/$(CONFIG_JSON)
export LD         := $(CC)

.PHONY: $(BUILD) clean all

all: $(BUILD)

$(BUILD):
	@[ -d $@ ] || mkdir -p $@
	@$(MAKE) --no-print-directory -C $(BUILD) -f $(CURDIR)/Makefile

clean:
	@rm -fr $(BUILD) $(TARGET).elf $(TARGET).nso $(TARGET).nsp exefs_out

else

VO_FILES := $(wildcard $(TOPDIR)/$(VO)/aacenc/src/*.c $(TOPDIR)/$(VO)/aacenc/basic_op/*.c)
$(notdir $(VO_FILES:.c=.o)): CFLAGS += -D__unused= -fwrapv -fno-strict-aliasing

DEPENDS := $(OFILES:.o=.d)

.PHONY: all

all: $(OUTPUT).nsp

$(OUTPUT).nsp: $(OUTPUT).elf $(CONFIG_JSON_FILE)
	@mkdir -p $(TOPDIR)/exefs_out
	@elf2nso $(OUTPUT).elf $(TOPDIR)/exefs_out/main
	@npdmtool $(CONFIG_JSON_FILE) $(TOPDIR)/exefs_out/main.npdm
	@build_pfs0 $(TOPDIR)/exefs_out $(OUTPUT).nsp
	@echo "Built $(OUTPUT).nsp successfully!"

$(OUTPUT).elf: $(OFILES)

-include $(DEPENDS)

endif

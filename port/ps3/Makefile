.SUFFIXES:
.DEFAULT_GOAL := all

PS3DEV ?= /usr/local/ps3dev
PSL1GHT ?= $(PS3DEV)
export PS3DEV PSL1GHT

PS3_PORT_DIR := $(abspath $(dir $(lastword $(MAKEFILE_LIST))))
ROOT := $(abspath $(PS3_PORT_DIR)/../..)
BUILD_DIR := $(ROOT)/port/build/ps3

# PSL1GHT sample-style output and intermediate variables.
TARGET := bt3
BUILD := $(BUILD_DIR)/psl1ght
OUTPUT := $(BUILD_DIR)/$(TARGET)
BUILDDIR := $(BUILD)

# Package identity (the content ID must match between the EBOOT and the PKG).
TITLE := Dragon Ball Z: Budokai Tenkaichi 3
APPID := BT3P00001
CONTENTID := UP0001-$(APPID)_00-0000000000000000

EBOOT := $(BUILD_DIR)/EBOOT.BIN

include $(PSL1GHT)/ppu_rules

.PHONY: all clean force-rebuild
all: $(OUTPUT).self $(EBOOT)

# The custom source translator emits OUTPUT.elf and the data sidecar.
# Re-run it because the generator does not yet emit complete Make dependencies.
$(OUTPUT).elf: force-rebuild
	cd $(ROOT) && bash port/ps3/build.sh

# ppu_rules supplies the standard %.self: %.elf strip/sprxlinker/make_self pipeline.
# The installed EBOOT is the NPDRM SELF the package signature expects (the tool warns about renaming it);
# make_self_npdrm reads the stripped, sprxlinker'd ELF that %.self left in $(BUILDDIR).
$(EBOOT): $(OUTPUT).self
	$(SELF_NPDRM) $(BUILDDIR)/$(TARGET).elf $@ $(CONTENTID)

force-rebuild:

clean:
	rm -rf $(ROOT)/port/build
